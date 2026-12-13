// SPDX-License-Identifier: AGPL-3.0-or-later

#include <QMdmmGlobal>

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QTcpSocket>

#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>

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
    return uR"(Usage: QMdmmCtl6 <command> [options]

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

A service action is read and checked and then refused: this build writes no description for a
service manager to start the program from, so nothing is installed, started or enabled through
one yet.
)"_s;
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

// The form a service description takes on the platform this was built for.
//
// Named rather than counted or guessed: what is missing is a different file on each platform, and a
// reader who is told which one to look for can tell whether it is still missing.
constexpr const char *descriptionThisPlatformTakes()
{
#ifdef Q_OS_LINUX
    return "a systemd user unit";
#elif defined(Q_OS_MACOS)
    return "a LaunchAgent plist";
#elif defined(Q_OS_WIN)
    return "a WinSW configuration";
#else
    return "a description in that platform's own form";
#endif
}

// Where an action ends for now, and why it ends by refusing rather than by reporting success.
//
// The service half of this program is a description file that says how the platform's own manager is
// to start the program, and the one call that hands it over. Neither is in the tree -- each
// platform's description belongs to the piece of work that owns that platform, and none of them is
// here -- and this program forks nothing, watches nothing and retries nothing of its own, so an
// action that has been read and checked has nowhere to go.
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

        stopWhereThePlatformHalfWouldBegin(u"%1, which would be carried out through that description"_s.arg(actionName));
    }

    if (portText.isEmpty())
        reject(u"service install needs --control-port: it is what the description is written from, and it is how status reaches the server afterwards."_s);

    stopWhereThePlatformHalfWouldBegin(u"%1 --control-port %2, whose parameters that description would hold"_s.arg(actionName).arg(static_cast<int>(readControlPort(portText))));
}
