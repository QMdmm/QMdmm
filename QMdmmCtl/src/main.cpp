// SPDX-License-Identifier: AGPL-3.0-or-later

#include <QMdmmGlobal>

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QProcess>
#include <QStandardPaths>
#include <QTcpSocket>

#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>

#ifdef Q_OS_MACOS
#include <unistd.h>
#endif

using namespace Qt::StringLiterals;

namespace {

// How long the whole exchange gets: one connect, one request line, one answer. The control plane
// answers one short request per connection and closes, and it is reached over the loopback
// interface -- one connect, one request line and one answer there are nowhere near five seconds,
// which is what this number rests on, and it is short enough that a run pointed at nothing does
// not hang.
//
// Not "longer than what the far end does": that side arms its own five seconds against a connection
// that has not asked anything yet (`controlRequestTimeout` in `qmdmmserver_p.cpp`), the same 5000
// ms this holds. The two look ordered only because they start at different points -- this one
// before the connection is attempted, that one once the connection is accepted -- so against a peer
// that never speaks this clock always runs out first and the far end's drop never gets to happen.
// Written as a size relation, the sentence would send the next reader to move one of the two, and
// setting that side to three seconds would make it true by accident and hide that these two numbers
// have never had an order to keep.
//
// It is one deadline for the exchange and not one per read: a peer that drips a byte at a time
// would never run out of reads, and a run any peer can keep waiting for as long as it likes is a
// run whose caller has no bound to lean on.
constexpr int answerTimeout = 5000;

// The most of an answer this program will hold. The snapshot is a few hundred bytes and grows with
// the number of rooms rather than with anything the peer chooses; an answer past this is a peer
// that is sending rather than answering, and how far the buffer behind it would grow is its choice
// rather than this program's.
//
// Reads are cut to what is left of this bound, so the buffer cannot outgrow it while an answer is
// still being taken in: one byte past the bound is read on purpose, and is all that is needed to
// see that the answer went past it.
constexpr qsizetype answerSizeLimit = static_cast<qsizetype>(1024) * 1024;

// What a rejected run ends with: the same 3 the two long-running programs use for a configuration
// they will not run with. A caller has to be able to tell "the arguments were refused" apart from
// "the arguments were fine and no answer came".
constexpr int exitRejectedRun = 3;

// What a run ends with when the question could not be put, or the answer was not the snapshot.
// Non-zero, because nothing was read -- and distinct from 3, which is decided before anything is
// asked.
constexpr int exitNoAnswer = 1;

QString helpText()
{
    QString text = uR"(Usage: QMdmmCtl6 <command> [options]

Commands:
  status                             Print the server's status snapshot, byte for byte as
                                     the control plane serves it.
  service <action>                   Install, uninstall, start, stop, enable or disable a
                                     server as a service of the platform's own manager. The
                                     actions are install, uninstall, start, stop, enable and
                                     disable: install is the one that takes the parameters
                                     below, and the rest read them back from the description
                                     it writes.

Options:
  -p, --control-port <port>          The port the server's control plane listens on, i.e. the
                                     value that server was given with --control-port. Taken by
                                     status and by service install; the other actions read it
                                     back from the description.
  -h, --help                         Print this table and exit.
  -v, --version                      Print the version and exit.

The control plane is off on a server that was not given a port for it, so there is no default
to fall back to: status always needs --control-port.

)"_s;

    // What a service action does on this platform: one paragraph for the build whose platform
    // half is in the tree, and the refusal for every other one.
#ifdef Q_OS_LINUX
    text += uR"(A service action hands the server to systemd --user: install writes a systemd user
unit for the server beside this program and the port it was given, uninstall removes that file
again, and the other actions ask systemd --user to start, stop, enable or disable the unit.
)"_s;
#elif defined(Q_OS_MACOS)
    text += uR"(A service action hands the server to launchd as a LaunchAgent: install writes a
LaunchAgent plist for the server beside this program and the port it was given under
~/Library/LaunchAgents, uninstall removes that file again, and the other actions ask launchctl
to load, unload, enable or disable the agent.
)"_s;
#elif defined(Q_OS_WIN)
    text += uR"(A service action hands the server to the Windows service manager through WinSW:
install writes a WinSW configuration for the server beside this program and the port it was
given and has the WinSW wrapper beside this program register the service, uninstall asks the
wrapper to remove it again and removes the configuration, start and stop ask the wrapper to
start or stop it, and enable and disable set with sc whether the service starts on boot.
)"_s;
#else
    text += uR"(A service action is read and checked and then refused: this build writes no
description for a service manager to start the program from, so nothing is installed, started or
enabled through one yet.
)"_s;
#endif
    return text;
}

// The one way this program gives up.
//
// The reason goes to stderr and nowhere else. The two long-running programs also repeat it through
// qWarning(), because their message handler is already writing a log file and that is how the same
// line reaches both places; this program installs no handler and keeps no log, so a qWarning() here
// would only print the same line on the same stream a second time.
[[noreturn]] void giveUp(const QString &message, int exitCode)
{
    std::cerr << qPrintable(message) << '\n' << std::flush;
    std::exit(exitCode);
}

[[noreturn]] void reject(const QString &message)
{
    giveUp(message, exitRejectedRun);
}

// The actions `service` has, and which of them carries the parameters.
//
// `install` is the one: what it is given is what the description is written from, and from then on
// the port lives in that file rather than on a command line. The rest are told nothing -- a `start`
// that could also be given a port would leave the same thing in two places, and it is the one in the
// file that the manager starts the program with -- so each of them turns down a `--control-port` of
// its own.
//
// A table rather than a chain of comparisons: the actions a run may name are then one list, read by
// the lookup below rather than repeated beside it.
struct ServiceAction
{
    const char *name;
    bool takesTheParameters;
};

// clang-format off
constexpr std::array serviceActions {
    ServiceAction {.name = "install", .takesTheParameters = true},
    ServiceAction {.name = "uninstall", .takesTheParameters = false},
    ServiceAction {.name = "start", .takesTheParameters = false},
    ServiceAction {.name = "stop", .takesTheParameters = false},
    ServiceAction {.name = "enable", .takesTheParameters = false},
    ServiceAction {.name = "disable", .takesTheParameters = false},
};
// clang-format on

// The action of that name, or nothing if the run named something else.
const ServiceAction *serviceActionNamed(const QString &name)
{
    for (const ServiceAction &action : serviceActions) {
        if (name == QLatin1String(action.name))
            return &action;
    }
    return nullptr;
}

#if !defined(Q_OS_LINUX) && !defined(Q_OS_MACOS) && !defined(Q_OS_WIN)
// The form a service description takes on the platform this was built for.
//
// Named rather than counted or guessed: what is missing is a different file on each platform, and a
// reader who is told which one to look for can tell whether it is still missing. The Linux, macOS
// and Windows halves are in the tree (see their sections below), so this naming is the refusal's
// and is compiled out there.
constexpr const char *descriptionThisPlatformTakes()
{
    return "a description in that platform's own form";
}

// Where an action ends for now, and why it ends by refusing rather than by reporting success.
//
// The service half of this program is a description file that says how the platform's own manager is
// to start the program, and the one call that hands it over. On this platform neither is in the
// tree -- each platform's description belongs to the piece of work that owns that platform, and
// this build is one whose half has not landed -- and this program forks nothing, watches nothing
// and retries nothing of its own, so an action that has been read and checked has nowhere to go.
//
// It therefore ends here, with the reason on stderr and nothing on stdout: a run that printed
// nothing and exited 0 would be a caller believing a service had been installed, started or
// stopped. The description is named in the reason, because which one is missing is what a reader
// has to know to tell whether it is still missing.
//
// `uninstall` with nothing installed ends the same way, and that is not a shortcut: with no
// description to look for, this build cannot tell a service that was never installed from one it
// cannot see, so it says what is missing rather than reporting that something was taken away.
[[noreturn]] void stopWhereThePlatformHalfWouldBegin(const QString &what)
{
    reject(
        u"service %1: this build writes no service description -- %2 is the form this platform takes -- so nothing was changed and no service manager was asked to do anything."_s
            .arg(what, QString::fromLatin1(descriptionThisPlatformTakes())));
}
#endif

#if defined(Q_OS_LINUX) || defined(Q_OS_MACOS) || defined(Q_OS_WIN)
// What a service action ends with once it went as far as writing the file or asking the manager
// and that did not work out. Distinct from 3, which is the status of a run turned back before
// anything was written or asked.
constexpr int exitServiceNotDone = 1;

// What one call to the platform's service manager is given to be started and to finish, in
// milliseconds. The call is one request to the manager; a manager that has not answered within
// this is one this program stops waiting for rather than leaving its caller to hang on, and the
// reason goes to stderr like every other failure here.
constexpr int managerCallWithinMs = 30000;

// Hands one request to the platform's service manager and reads back how it went.
//
// `called` is how the call reads in a reason, and `program` with `arguments` is what is run. The
// manager's own streams are passed straight through: what it says about a service is what names
// the reason it would not act on it, and repeating it here would only be a second rendering. One
// call, awaited, and the status it gave back decides whether this run ends with 0 or reports the
// refusal on stderr.
void askServiceManager(const QString &actionName, const QString &called, const QString &program, const QStringList &arguments)
{
    QProcess manager;
    manager.setProcessChannelMode(QProcess::ForwardedChannels);
    manager.start(program, arguments);

    if (!manager.waitForStarted(managerCallWithinMs))
        giveUp(u"service %1: %2 could not be started: %3"_s.arg(actionName, called, manager.errorString()), exitServiceNotDone);

    if (!manager.waitForFinished(managerCallWithinMs)) {
        manager.kill();
        manager.waitForFinished();
        giveUp(u"service %1: %2 did not finish within %3 ms"_s.arg(actionName, called).arg(managerCallWithinMs), exitServiceNotDone);
    }

    if (manager.exitStatus() != QProcess::NormalExit || manager.exitCode() != 0)
        giveUp(u"service %1: %2 ended with status %3"_s.arg(actionName, called).arg(manager.exitCode()), exitServiceNotDone);
}
#endif

#if defined(Q_OS_MACOS) || defined(Q_OS_WIN)
// The text of a string element of an XML description -- a plist or a WinSW configuration.
//
// Both formats carry text between XML delimiters, so a character that starts an entity or opens or
// closes a tag -- `&`, `<`, `>` -- is escaped rather than written through: a directory name may
// contain any of them. The Linux unit is plain text and names no directory in an XML element, so
// the helper is compiled where an XML description is written.
QString xmlText(QString text)
{
    text.replace(u'&', u"&amp;"_s);
    text.replace(u'<', u"&lt;"_s);
    text.replace(u'>', u"&gt;"_s);
    return text;
}
#endif

#ifdef Q_OS_LINUX
// The Linux half of `service`: a systemd user unit and the calls that hand it to systemd --user.
//
// The unit file is the whole of what this program writes. `install` writes it and `uninstall`
// removes it; the actions that ask the manager something -- start, stop, enable and disable -- hand
// it one request each and end with the answer that call gave back. Nothing here forks or watches
// anything: systemd is what runs the server, restarts nothing, and is told what to do in the
// unit's own words.

// The name of the unit file.
//
// Written down once: install writes this file, uninstall removes it, and every call to the manager
// names the same unit. A user unit lives under the user's configuration directory, in the
// `systemd/user` subdirectory, so a run given an XDG_CONFIG_HOME of its own touches nothing outside
// it.
constexpr const char *linuxUnitName = "qmdmm-server.service";

QString linuxUnitDirectory()
{
    return QStandardPaths::writableLocation(QStandardPaths::ConfigLocation) + u"/systemd/user"_s;
}

QString linuxUnitPath()
{
    return linuxUnitDirectory() + u"/"_s + QLatin1String(linuxUnitName);
}

// The server this program names in the unit: the program of that name sitting beside this one.
//
// Resolved when install runs rather than baked in at build time as a prefix. The programs are
// installed into one directory and stay together when that tree is moved, which is the same shape
// the configuration and runtime directories are derived from at run time; a path written into the
// unit at build time would name the tree this program was built in rather than the one it runs
// from.
QString linuxServerPath()
{
    return QDir(QCoreApplication::applicationDirPath()).absoluteFilePath(u"QMdmmServer6"_s);
}

// What the unit file holds: a simple service that runs the server with the port install was given.
//
// The executable is quoted so that a directory whose name holds a space survives the parse. The
// file says nothing about restarting the program: systemd's own default for a unit without
// `Restart=` is not to restart it, and this program's part is not to add a policy of its own.
QByteArray linuxUnitText(std::uint16_t port)
{
    QString text;
    text += u"[Unit]\n"_s;
    text += u"Description=QMdmm server\n"_s;
    text += u"\n"_s;
    text += u"[Service]\n"_s;
    text += u"Type=simple\n"_s;
    text += u"ExecStart=\"%1\" --control-port %2\n"_s.arg(linuxServerPath()).arg(static_cast<int>(port));
    text += u"\n"_s;
    text += u"[Install]\n"_s;
    text += u"WantedBy=default.target\n"_s;
    return text.toUtf8();
}

// Hands one request to systemd --user and reads back how it went.
//
// `arguments` is what follows `systemctl --user`: daemon-reload takes no unit name, while the
// action asked for takes the unit as its operand.
void askUserManager(const QString &actionName, const QStringList &arguments)
{
    const QString called = u"systemctl --user "_s + arguments.join(u' ');
    askServiceManager(actionName, called, u"systemctl"_s, QStringList {u"--user"_s} + arguments);
}

// Carries out a service action on Linux.
//
// `installs` is the action the parameters belong to. The unit file is the whole of what this
// program writes: install writes it, uninstall removes it, and the actions that ask the manager
// look for it first -- with none there is no unit by that name to hand over, so they are
// refused before anything is asked. What goes to the manager is the unit name and never a path of
// this program's own: a unit under another name is not something a user manager would find under
// the name asked for.
int runLinuxService(const QString &actionName, bool installs, std::uint16_t port)
{
    const QString unitPath = linuxUnitPath();

    if (installs) {
        const QString unitDirectory = linuxUnitDirectory();
        if (!QDir().mkpath(unitDirectory))
            giveUp(u"service install: could not create %1."_s.arg(unitDirectory), exitServiceNotDone);

        QFile unit(unitPath);
        if (!unit.open(QIODevice::WriteOnly | QIODevice::Truncate))
            giveUp(u"service install: could not write %1: %2"_s.arg(unitPath, unit.errorString()), exitServiceNotDone);

        const QByteArray text = linuxUnitText(port);
        if (unit.write(text) != text.size() || !unit.flush())
            giveUp(u"service install: could not write %1: %2"_s.arg(unitPath, unit.errorString()), exitServiceNotDone);
        unit.close();

        std::cout << qPrintable(u"installed %1"_s.arg(unitPath)) << '\n' << std::flush;
        return 0;
    }

    if (!QFile::exists(unitPath))
        reject(u"service %1: no service is installed -- nothing at %2."_s.arg(actionName, unitPath));

    if (actionName == u"uninstall"_s) {
        if (!QFile::remove(unitPath))
            giveUp(u"service uninstall: could not remove %1."_s.arg(unitPath), exitServiceNotDone);

        std::cout << qPrintable(u"uninstalled %1"_s.arg(unitPath)) << '\n' << std::flush;
        return 0;
    }

    // start, stop, enable and disable: the manager is asked to read its unit files again so that
    // the unit install wrote is one it knows, and then for the action named. daemon-reload takes
    // no unit name, so that call hands over its verb alone; the action call names the unit too.
    askUserManager(actionName, QStringList {u"daemon-reload"_s});
    askUserManager(actionName, QStringList {actionName, QLatin1String(linuxUnitName)});
    return 0;
}
#endif

#ifdef Q_OS_MACOS
// The macOS half of `service`: a LaunchAgent plist and the calls that hand it to launchd.
//
// The plist is the whole of what this program writes. `install` writes it and `uninstall` removes
// it; the actions that ask launchd something -- start, stop, enable and disable -- hand it one
// request each and end with the answer that call gave back. Nothing here forks or watches
// anything: launchd is what runs the server, restarts nothing, and is told what to do in the
// plist's own words.

// The label the agent is known by, and the name its plist carries.
//
// Written down once: install writes the file of this name, uninstall removes it, and the calls that
// name the agent all name this label. A user LaunchAgent lives under the user's home directory, in
// the `Library/LaunchAgents` subdirectory, so a run given a HOME of its own touches nothing outside
// it.
constexpr const char *macosAgentLabel = "me.fsu0413.QMdmmServer";

QString macosAgentDirectory()
{
    return QDir::homePath() + u"/Library/LaunchAgents"_s;
}

QString macosAgentPath()
{
    return macosAgentDirectory() + u"/"_s + QLatin1String(macosAgentLabel) + u".plist"_s;
}

// The server this program names in the plist: the program of that name sitting beside this one.
//
// Resolved when install runs rather than baked in at build time as a prefix. The plain install
// shape keeps the programs together in `bin/`, and the bundle shape keeps them together in
// `QMdmm6.app/Contents/MacOS`, so in both shapes the server is the sibling of the ctl executable
// that ran `install` and stays beside it when the tree is moved.
QString macosServerPath()
{
    return QDir(QCoreApplication::applicationDirPath()).absoluteFilePath(u"QMdmmServer6"_s);
}

// What the plist holds: an agent that runs the server with the port install was given, started
// when launchd loads it.
//
// RunAtLoad is what makes `start` start the server: loading the agent is what runs its program.
// The plist says nothing about restarting the server -- there is no KeepAlive in it -- for the same
// reason the Linux unit names no Restart=: this program's part is not to add a policy of its own.
QByteArray macosAgentText(std::uint16_t port)
{
    QString text;
    text += u"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"_s;
    text += u"<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"_s;
    text += u"<plist version=\"1.0\">\n"_s;
    text += u"<dict>\n"_s;
    text += u"    <key>Label</key>\n"_s;
    text += u"    <string>%1</string>\n"_s.arg(QLatin1String(macosAgentLabel));
    text += u"    <key>ProgramArguments</key>\n"_s;
    text += u"    <array>\n"_s;
    text += u"        <string>%1</string>\n"_s.arg(xmlText(macosServerPath()));
    text += u"        <string>--control-port</string>\n"_s;
    text += u"        <string>%1</string>\n"_s.arg(static_cast<int>(port));
    text += u"    </array>\n"_s;
    text += u"    <key>RunAtLoad</key>\n"_s;
    text += u"    <true/>\n"_s;
    text += u"</dict>\n"_s;
    text += u"</plist>\n"_s;
    return text.toUtf8();
}

// Carries out a service action on macOS.
//
// `installs` is the action the parameters belong to. The plist is the whole of what this program
// writes: install writes it, uninstall removes it, and the actions that ask launchd look for it
// first -- with none there is no plist to load, so they are refused before anything is asked. What
// goes to launchd is the label under the user's GUI domain (`gui/<uid>`), never a path of this
// program's own for the actions that name an agent; `bootstrap` is the one that takes the plist,
// because that is how launchd learns an agent it has not loaded yet.
int runMacosService(const QString &actionName, bool installs, std::uint16_t port)
{
    const QString plistPath = macosAgentPath();

    if (installs) {
        const QString agentDirectory = macosAgentDirectory();
        if (!QDir().mkpath(agentDirectory))
            giveUp(u"service install: could not create %1."_s.arg(agentDirectory), exitServiceNotDone);

        QFile plist(plistPath);
        if (!plist.open(QIODevice::WriteOnly | QIODevice::Truncate))
            giveUp(u"service install: could not write %1: %2"_s.arg(plistPath, plist.errorString()), exitServiceNotDone);

        const QByteArray text = macosAgentText(port);
        if (plist.write(text) != text.size() || !plist.flush())
            giveUp(u"service install: could not write %1: %2"_s.arg(plistPath, plist.errorString()), exitServiceNotDone);
        plist.close();

        std::cout << qPrintable(u"installed %1"_s.arg(plistPath)) << '\n' << std::flush;
        return 0;
    }

    if (!QFile::exists(plistPath))
        reject(u"service %1: no service is installed -- nothing at %2."_s.arg(actionName, plistPath));

    if (actionName == u"uninstall"_s) {
        if (!QFile::remove(plistPath))
            giveUp(u"service uninstall: could not remove %1."_s.arg(plistPath), exitServiceNotDone);

        std::cout << qPrintable(u"uninstalled %1"_s.arg(plistPath)) << '\n' << std::flush;
        return 0;
    }

    // The agent lives in the user's GUI domain, which is named by the user's id. start loads the
    // plist that install wrote, which starts the server because the plist says RunAtLoad; stop
    // unloads the agent by its label; enable and disable hand launchd the same label under their
    // own verb.
    const QString domain = u"gui/"_s + QString::number(static_cast<std::uint64_t>(getuid()));
    const QString agent = domain + u"/"_s + QLatin1String(macosAgentLabel);

    if (actionName == u"start"_s) {
        askServiceManager(actionName, u"launchctl bootstrap %1 %2"_s.arg(domain, plistPath), u"launchctl"_s, QStringList {u"bootstrap"_s, domain, plistPath});
    } else if (actionName == u"stop"_s) {
        askServiceManager(actionName, u"launchctl bootout %1"_s.arg(agent), u"launchctl"_s, QStringList {u"bootout"_s, agent});
    } else {
        askServiceManager(actionName, u"launchctl %1 %2"_s.arg(actionName, agent), u"launchctl"_s, QStringList {actionName, agent});
    }
    return 0;
}
#endif

#ifdef Q_OS_WIN
// The Windows half of `service`: a WinSW configuration and the calls that hand the server to the
// Windows service manager through WinSW.
//
// The configuration is the whole of what this program writes. WinSW is the wrapper the service
// manager starts, and it is neither part of this tree nor of a build: a WinSW executable renamed
// `qmdmm-server.exe` sits beside this program, discovers the configuration of the same name beside
// itself, and is asked to register the service, remove it again, start it and stop it. Whether the
// service starts on boot is the start mode the service manager holds, which enable and disable set
// through `sc`. Nothing here forks or watches anything: WinSW is what runs the server, and the
// service manager is what starts it.

// The id the service is known by, and the name both the configuration and the wrapper beside this
// program carry.
//
// Written down once: install writes the configuration of this name, uninstall removes it, the
// wrapper reads it because it carries the same name, and the wrapper calls name the service by it.
constexpr const char *windowsServiceId = "qmdmm-server";

// The directory the configuration and the wrapper live in: the one this program sits in, where the
// server sits too.
QString windowsServiceDirectory()
{
    return QCoreApplication::applicationDirPath();
}

QString windowsDescriptionPath()
{
    return windowsServiceDirectory() + u"/"_s + QLatin1String(windowsServiceId) + u".xml"_s;
}

// Where the WinSW wrapper is looked for. WinSW discovers its configuration by its own name, so the
// wrapper beside this program carries the service id and the name of the configuration as well.
QString windowsWrapperPath()
{
    return windowsServiceDirectory() + u"/"_s + QLatin1String(windowsServiceId) + u".exe"_s;
}

// The server this program names in the configuration: the program of that name sitting beside this
// one. Resolved when install runs rather than baked in at build time as a prefix, the same as the
// other halves: a tree that was moved after it was built still names where it is now.
QString windowsServerPath()
{
    return QDir(windowsServiceDirectory()).absoluteFilePath(u"QMdmmServer6.exe"_s);
}

// What the configuration holds: the service WinSW is to host, running the server with the port
// install was given.
//
// The start mode is Manual, so registering the service does not also make it start on boot: that
// is what enable and disable are for, the same division the Linux unit has between being written
// and being enabled. The configuration says nothing about restarting the server, for the reason
// the Linux unit names no Restart= and the plist carries no KeepAlive.
QByteArray windowsConfigText(std::uint16_t port)
{
    QString text;
    text += u"<service>\n"_s;
    text += u"  <id>%1</id>\n"_s.arg(QLatin1String(windowsServiceId));
    text += u"  <name>QMdmm server</name>\n"_s;
    text += u"  <description>QMdmm server</description>\n"_s;
    text += u"  <executable>%1</executable>\n"_s.arg(xmlText(windowsServerPath()));
    text += u"  <arguments>--control-port %1</arguments>\n"_s.arg(static_cast<int>(port));
    text += u"  <startmode>Manual</startmode>\n"_s;
    text += u"</service>\n"_s;
    return text.toUtf8();
}

// Carries out a service action on Windows.
//
// `installs` is the action the parameters belong to. The configuration is the whole of what this
// program writes: install writes it and then asks the wrapper to register the service, uninstall
// asks the wrapper to remove the service and then removes the configuration, and the actions that
// ask the manager look for the configuration first -- with none there is no service this program
// installed, so they are refused before anything is asked. A wrapper that cannot be started is
// reported like any other failed manager call, and the configuration install wrote stays where it
// was written.
int runWindowsService(const QString &actionName, bool installs, std::uint16_t port)
{
    const QString descriptionPath = windowsDescriptionPath();
    const QString wrapperPath = windowsWrapperPath();
    const QString wrapperCalled = QLatin1String(windowsServiceId) + u".exe"_s;

    if (installs) {
        QFile description(descriptionPath);
        if (!description.open(QIODevice::WriteOnly | QIODevice::Truncate))
            giveUp(u"service install: could not write %1: %2"_s.arg(descriptionPath, description.errorString()), exitServiceNotDone);

        const QByteArray text = windowsConfigText(port);
        if (description.write(text) != text.size() || !description.flush())
            giveUp(u"service install: could not write %1: %2"_s.arg(descriptionPath, description.errorString()), exitServiceNotDone);
        description.close();

        askServiceManager(actionName, wrapperCalled + u" install"_s, wrapperPath, QStringList {u"install"_s});

        std::cout << qPrintable(u"installed %1"_s.arg(descriptionPath)) << '\n' << std::flush;
        return 0;
    }

    if (!QFile::exists(descriptionPath))
        reject(u"service %1: no service is installed -- nothing at %2."_s.arg(actionName, descriptionPath));

    if (actionName == u"uninstall"_s) {
        askServiceManager(actionName, wrapperCalled + u" uninstall"_s, wrapperPath, QStringList {u"uninstall"_s});

        if (!QFile::remove(descriptionPath))
            giveUp(u"service uninstall: could not remove %1."_s.arg(descriptionPath), exitServiceNotDone);

        std::cout << qPrintable(u"uninstalled %1"_s.arg(descriptionPath)) << '\n' << std::flush;
        return 0;
    }

    // start and stop are the wrapper's own verbs: each asks the service manager for the same thing
    // and reports back how the call went.
    if (actionName == u"start"_s || actionName == u"stop"_s) {
        askServiceManager(actionName, wrapperCalled + u" "_s + actionName, wrapperPath, QStringList {actionName});
        return 0;
    }

    // enable and disable are not wrapper verbs: whether a service starts on boot is the start mode
    // the service manager holds for it, which `sc config` sets. `start=` is one word of that
    // command line and the mode another, and they are passed as such.
    const QString startMode = actionName == u"enable"_s ? u"auto"_s : u"demand"_s;
    askServiceManager(actionName, u"sc config %1 start= %2"_s.arg(QLatin1String(windowsServiceId), startMode), u"sc.exe"_s,
                      QStringList {u"config"_s, QLatin1String(windowsServiceId), u"start="_s, startMode});
    return 0;
}
#endif

// The port a run was given, or the refusal a value that is not one gets. `status` and `service
// install` turn down the same values, so the reading is one reading.
std::uint16_t readControlPort(const QString &text)
{
    bool portIsANumber = false;
    const uint port = text.toUInt(&portIsANumber);
    if (!portIsANumber || port == 0 || port > 65535)
        reject(u"--control-port takes a port number, not '%1'."_s.arg(text));

    return static_cast<std::uint16_t>(port);
}

// Whether what came back is the snapshot the control plane serves.
//
// A 200 is not enough on its own: this plane answers what it does not serve with a 404 and its own
// text, but a peer that is not this plane at all is free to answer 200 with nothing behind it, and
// that would be printed as a snapshot and reported as a healthy server to whoever reads the output.
//
// The keys are asked for by name and nothing beyond them: what the program prints is the body
// byte for byte, so a key it does not know about is carried through as it arrived. A body missing
// one of them is a different shape, not a newer one.
bool isTheSnapshot(const QByteArray &body)
{
    QJsonParseError parseError {};
    const QJsonDocument document = QJsonDocument::fromJson(body, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject())
        return false;

    const QJsonObject snapshot = document.object();
    return snapshot.value(u"rooms"_s).isDouble() && snapshot.value(u"games"_s).isDouble() && snapshot.value(u"players"_s).isDouble() && snapshot.value(u"roomList"_s).isArray();
}

// One HTTP/1.0 exchange with the control plane, and the body that came back.
//
// The request line is the whole of what that plane looks at, and it answers exactly one request
// per connection and then closes -- so the close is what says the answer is complete, and there is
// nothing to negotiate or to keep alive.
//
// A failed connection is not told apart from an unreachable one here. Qt reports a successful
// connection to a loopback port with nothing listening on this platform as a state that looks made
// (peer port 0, no peer address), so the peer port is read instead: an attempt that ends with the
// port this was asked for is one the far end took, and anything else never got there.
QByteArray fetchSnapshot(std::uint16_t port, QString *failure)
{
    // Started before the connection is attempted: a peer that is slow to accept and one that is
    // slow to answer are the same wait to the caller this belongs to.
    QElapsedTimer deadline;
    deadline.start();
    const auto timeLeft = [&deadline] {
        const qint64 left = answerTimeout - deadline.elapsed();
        return left > 0 ? static_cast<int>(left) : 0;
    };

    QTcpSocket socket;
    socket.connectToHost(QHostAddress::LocalHost, port);
    const bool connected = socket.waitForConnected(timeLeft());
    if (!connected || socket.peerPort() != port) {
        *failure = u"nothing answered on 127.0.0.1:%1; is a server running there with --control-port?"_s.arg(static_cast<int>(port));
        return {};
    }

    socket.write("GET /status HTTP/1.0\r\n\r\n"_ba);
    socket.flush();

    // Only the close ends the loop. Running out of the deadline does not count as an answer that
    // ended: a peer that holds the connection open and says nothing is the one shape a caller
    // cannot tell from a slow answer, so it is reported as no answer rather than parsed as one.
    //
    // What is taken in at one time is cut to what is left of the bound rather than being whatever
    // the socket has buffered: a read that took the lot could put an arbitrarily large piece into
    // the answer before the check below ever saw it, and the bound would then be the point at which
    // this program gives up rather than one it holds to while the answer arrives.
    //
    // The reason reports what had arrived when it gave up, because that is the only reading from
    // outside of how much was held. Over the bound it says nothing about whether the answer would
    // have ended -- this program stops reading at the bound and does not wait to find out.
    //
    // The deadline branch reports the same count for a reason of its own: a run that ran out of
    // time with a piece of the answer in hand and one that ran out before anything arrived end with
    // the same words and the same status, so the count is what separates the two in what the caller
    // is told.
    QByteArray answer;
    for (;;) {
        if (socket.bytesAvailable() > 0) {
            answer += socket.read(answerSizeLimit + 1 - answer.size());
            if (answer.size() > answerSizeLimit) {
                *failure = u"the answer from 127.0.0.1:%1 reached %2 bytes, past the %3 bytes this program holds"_s.arg(static_cast<int>(port))
                               .arg(static_cast<std::int64_t>(answer.size()))
                               .arg(static_cast<std::int64_t>(answerSizeLimit));
                return {};
            }
            continue;
        }
        if (socket.state() == QAbstractSocket::UnconnectedState)
            break;

        // A wait that came back empty is either the far end having closed or the deadline running
        // out, and the two are not the same answer: the close is what says an answer is complete,
        // so the state is read rather than the return value trusted. A deadline of zero is the same
        // statement a moment later, and is not worth a wait of its own.
        const int left = timeLeft();
        if (left == 0 || (!socket.waitForReadyRead(left) && socket.state() != QAbstractSocket::UnconnectedState)) {
            *failure = u"the answer from 127.0.0.1:%1 did not finish within %2 ms, reached %3 bytes"_s.arg(static_cast<int>(port))
                           .arg(answerTimeout)
                           .arg(static_cast<std::int64_t>(answer.size()));
            return {};
        }
    }

    const qsizetype headerEnd = answer.indexOf("\r\n\r\n"_ba);
    if (headerEnd < 0) {
        *failure = u"the answer from 127.0.0.1:%1 ended before its header block did"_s.arg(static_cast<int>(port));
        return {};
    }

    // Only the status line is looked at, and only for the one answer that carries a snapshot: this
    // plane answers a path or a method it does not serve with a 404 and its own text, and passing
    // that on as if it were the snapshot would report a mistyped request as a healthy server.
    const QByteArray statusLine = answer.left(answer.indexOf("\r\n"_ba));
    if (!statusLine.startsWith("HTTP/1.0 200 "_ba)) {
        *failure = u"127.0.0.1:%1 answered '%2' rather than the snapshot"_s.arg(static_cast<int>(port)).arg(QString::fromLatin1(statusLine));
        return {};
    }

    QByteArray body = answer.mid(headerEnd + 4);
    if (!isTheSnapshot(body)) {
        *failure = u"127.0.0.1:%1 answered 200 with something that is not the snapshot"_s.arg(static_cast<int>(port));
        return {};
    }

    return body;
}

// The body goes out exactly as it arrived, down to the absence of a trailing newline.
//
// What this output is for is being compared with the same answer read any other way -- `curl -s
// 127.0.0.1:<port>/status`, say -- so a newline added here would be the one difference a reader
// would have to explain. The plane's body carries none, and neither does this.
void writeSnapshot(const QByteArray &body)
{
    std::cout.write(body.constData(), static_cast<std::streamsize>(body.size()));
    std::cout << std::flush;
}

} // namespace

int main(int argc, char *argv[])
{
    QCoreApplication a(argc, argv);
    QCoreApplication::setOrganizationName(u"Fsu0413.me"_s);
    QCoreApplication::setApplicationName(u"QMdmmCtl"_s);
    QCoreApplication::setApplicationVersion(QMdmmCore::Global::version().toString());

    QCommandLineParser parser;
    parser.setSingleDashWordOptionMode(QCommandLineParser::ParseAsCompactedShortOptions);

    // parser.addHelpOption() builds a text of its own, and what a user reads here is the table
    // above: the same choice the server's own command line makes.
    parser.addOption(QCommandLineOption(QStringList {u"h"_s, u"help"_s}));
    parser.addVersionOption();
    parser.addOption(QCommandLineOption(QStringList {u"p"_s, u"control-port"_s}, {}, u"port"_s));
    parser.addPositionalArgument(u"command"_s, u"the command to run and, for service, the action it takes"_s);

    parser.process(a);

    if (parser.isSet(u"h"_s)) {
        std::cout << qPrintable(helpText()) << std::flush;
        std::exit(0);
    }

    const QStringList commands = parser.positionalArguments();
    if (commands.isEmpty())
        reject(u"No command given. Run with --help for the list."_s);

    const QString &command = commands.first();
    const QStringList arguments = commands.mid(1);

    if (command == u"status"_s) {
        if (!arguments.isEmpty())
            reject(u"status takes no argument of its own; got: %1. Run with --help for the list."_s.arg(arguments.join(u", "_s)));

        const QString portText = parser.value(u"control-port"_s);
        if (portText.isEmpty())
            reject(u"status needs --control-port: a server without one has no control plane to ask."_s);

        QString failure;
        const QByteArray snapshot = fetchSnapshot(readControlPort(portText), &failure);
        if (!failure.isEmpty())
            giveUp(failure, exitNoAnswer);

        writeSnapshot(snapshot);
        return 0;
    }

    if (command != u"service"_s)
        reject(u"Unknown command: %1. Run with --help for the list."_s.arg(command));

    if (arguments.isEmpty())
        reject(u"service needs an action: install, uninstall, start, stop, enable or disable. Run with --help for the list."_s);
    if (arguments.size() > 1)
        reject(u"One service action at a time; got: %1. Run with --help for the list."_s.arg(arguments.join(u", "_s)));

    const QString &actionName = arguments.first();
    const ServiceAction *action = serviceActionNamed(actionName);
    if (action == nullptr)
        reject(u"Unknown service action: %1. Run with --help for the list."_s.arg(actionName));

    const QString portText = parser.value(u"control-port"_s);

    if (!action->takesTheParameters) {
        if (!portText.isEmpty())
            reject(u"service %1 takes no --control-port: the port a service runs with is the one in its description, which install wrote."_s.arg(actionName));

#ifdef Q_OS_LINUX
        return runLinuxService(actionName, false, 0);
#elif defined(Q_OS_MACOS)
        return runMacosService(actionName, false, 0);
#elif defined(Q_OS_WIN)
        return runWindowsService(actionName, false, 0);
#else
        stopWhereThePlatformHalfWouldBegin(u"%1, which would be carried out through that description"_s.arg(actionName));
#endif
    }

    if (portText.isEmpty())
        reject(u"service install needs --control-port: it is what the description is written from, and it is how status reaches the server afterwards."_s);

#ifdef Q_OS_LINUX
    return runLinuxService(actionName, true, readControlPort(portText));
#elif defined(Q_OS_MACOS)
    return runMacosService(actionName, true, readControlPort(portText));
#elif defined(Q_OS_WIN)
    return runWindowsService(actionName, true, readControlPort(portText));
#else
    stopWhereThePlatformHalfWouldBegin(u"%1 --control-port %2, whose parameters that description would hold"_s.arg(actionName).arg(static_cast<int>(readControlPort(portText))));
#endif
}
