// SPDX-License-Identifier: AGPL-3.0-or-later

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>

#include <algorithm>
#include <array>
#include <cstdint>

#ifdef Q_OS_MACOS
#include <unistd.h>
#endif

// NOLINTBEGIN
// Exempt from clang-tidy by policy; see AGENTS.md.

using namespace Qt::StringLiterals;

namespace {

// Everything a user sees after running the program once. The two streams are kept as bytes: what
// this suite is about is that the snapshot arrives unaltered, and a round trip through a QString
// would be a place where that could stop being true.
struct RunResult
{
    QProcess::ExitStatus exitStatus = QProcess::CrashExit;
    int exitCode = -1;
    QByteArray standardOutput;
    QByteArray standardError;
};

// What a ctl run may take to finish, in milliseconds. Each run made here ends on its own: --help
// and a rejected command line exit after reading the configuration, and a status run ends at
// its own deadline or as soon as the plane answers or refuses. The wait covers that exit.
// Readings: the runs take 0.015 s to 0.13 s here; the runner suite line is 5.30 s on
// ubuntu-26.04-arm Release up to 10.84 s on windows-latest Debug (run 51404444314).
constexpr int ctlRunExitWithinMs = 60000;

// What the ctl executable is given to start, in milliseconds. The wait covers the program
// coming up before it reads its command line. The readings above apply: the runs take 0.015 s
// to 0.13 s here, and the runner suite line is 5.30 s on ubuntu-26.04-arm Release up to 10.84 s
// on windows-latest Debug (run 51404444314).
constexpr int ctlStartWithinMs = 60000;

// The configuration directory the runs that were not given one of their own are pointed at, in
// place of the real one.
//
// On Linux the service actions read and write the unit under the user's configuration directory,
// so a case that installed a unit into the real one would leave it behind on whatever machine the
// suite ran on. Each process keeps one scratch directory for those runs; the cases that write or
// remove a unit give the run a fresh temporary one each.
QString scratchConfigHome()
{
    static const QString home = [] {
        const QString path = QDir::tempPath() + u"/tst_qmdmmctl-xdg-"_s + QString::number(QCoreApplication::applicationPid());
        QDir(path).removeRecursively();
        QDir().mkpath(path);
        return path;
    }();
    return home;
}

// What a run is given: the caller's own environment, with the configuration directory replaced.
QProcessEnvironment ctlEnvironment(const QString &configHome)
{
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    environment.insert(u"XDG_CONFIG_HOME"_s, configHome);
    return environment;
}

RunResult runCtl(const QStringList &arguments, const QProcessEnvironment &environment = ctlEnvironment(scratchConfigHome()))
{
    QProcess process;
    process.setProcessEnvironment(environment);
    process.start(QString::fromLatin1(QMDMMCTL_EXECUTABLE), arguments);
    if (!process.waitForStarted(ctlStartWithinMs))
        qFatal("the executable under test did not start");
    if (!process.waitForFinished(ctlRunExitWithinMs))
        qFatal("the executable under test did not finish");

    RunResult result;
    result.exitStatus = process.exitStatus();
    result.exitCode = process.exitCode();
    result.standardOutput = process.readAllStandardOutput();
    result.standardError = process.readAllStandardError();
    return result;
}

#ifdef Q_OS_LINUX
// Where install writes the unit under a configuration directory, and where uninstall and the
// manager actions look for it.
QString unitPathUnder(const QString &configHome)
{
    return configHome + u"/systemd/user/qmdmm-server.service"_s;
}
#endif

#ifdef Q_OS_MACOS
// What a macOS run is given: the caller's own environment, with the home directory replaced so
// that `install` writes its plist under a temporary directory rather than the real LaunchAgents
// directory of whoever runs the suite.
QProcessEnvironment macCtlEnvironment(const QString &home)
{
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    environment.insert(u"HOME"_s, home);
    return environment;
}

// Where install writes the plist under a home directory, and where uninstall and the manager
// actions look for it.
QString agentPlistPathUnder(const QString &home)
{
    return home + u"/Library/LaunchAgents/me.fsu0413.QMdmmServer.plist"_s;
}
#endif

// Whether a run that came back a success complained about anything of its own.
//
// Emptiness is deliberately not what this asks for. A Debug build of this project is instrumented
// -- `--coverage` arrives through QMdmm6::Core's interface flags -- and an instrumented process may
// write notes of its own to stderr as it exits, such as a profile file from an older build of
// itself that it could not merge. Those notes describe the build rather than this program, and
// holding a case to an empty stream would make it fail in the coverage cell for a reason that has
// nothing to do with what it checks. What the program owes a caller on a run that worked is that
// none of its own failure lines appeared, and they are specific enough to ask for by name.
bool saidSomethingWentWrong(const QByteArray &standardError)
{
    return standardError.contains("nothing answered") || standardError.contains("ended before its header block did") || standardError.contains("rather than the snapshot")
        || standardError.contains("did not finish") || standardError.contains("this program holds") || standardError.contains("is not the snapshot");
}

// The most of an answer the program holds, written out here rather than linked in from it.
//
// The program's own constant is a line of its source and not something this target can call, so
// the number appears twice; the case below is what would notice the two drifting apart, because it
// asks the program how much it had taken in and compares that with this.
constexpr qsizetype heldAnswerSize = static_cast<qsizetype>(1024) * 1024;

// How long the run in answerThatNeverEnds_exitsOneWithinTheDeadline() may go on after the last byte
// the stand-in plane sends, before the case reads it as one that restarted its clock on every read
// rather than keeping one over the exchange.
//
// This is not a claim about how fast a machine is: the two endings are seconds apart -- a run with
// one clock over the exchange gives up half a second past that byte, and one that restarted its
// clock on it goes on for another five -- so the bound sits in that gap. Measured from the byte,
// what it covers is the program's own wait plus the way out of it; the launch and the connect are
// behind the byte and do not enter, which is what the older reading taken from the start of the run
// could not say.
//
// Readings: on the machine this was written on the run ends 506 ms past the byte at worst of nine
// runs (500 to 506, 2026-11-20). No per-case figure is published for a CI runner -- ctest prints
// one line per suite, and the slowest cell of run 48058348968 (windows Debug) reads 10.46 s for
// the whole suite it belongs to, which no case in it can cost more than -- so 2500 ms is five
// times the local reading, and half of the five seconds of restarted clock it has to stay inside.
constexpr int giveUpAfterTheLastByteMs = 2500;

// How much of an answer the program says it had taken in when it gave up, read out of the reason it
// wrote. Nothing else a caller can see carries that number: the streams say a run failed and why,
// and this is the one place the size of what was held shows up outside the program.
//
// A reason without the number reads as -1, which no case can mistake for a size that arrived.
std::int64_t bytesInTheReason(const QByteArray &standardError)
{
    static const QRegularExpression reason(u"reached (\\d+) bytes"_s);
    const QRegularExpressionMatch match = reason.match(QString::fromLocal8Bit(standardError));
    if (!match.hasMatch())
        return -1;
    return static_cast<std::int64_t>(match.captured(1).toLongLong());
}

// Every way a run can end without a snapshot, as one list: the words the program puts on stderr,
// and the clause doc/command-line.md tells a reader about it.
//
// That list is copied out three times, and only a reader has ever kept the copies together -- the
// six `*failure =` messages in main.cpp, the six reasons `saidSomethingWentWrong` asks for here,
// and the six clauses of the page's own paragraph. A seventh way could be added to the program with
// the page and this suite both still green, which is what the case at the end of this file is for.
//
// The two columns are written differently on purpose. The first is a fragment of the message, short
// enough to be a substring of exactly one of them; the second is the page's phrasing, kept verbatim
// because the case looks for it there and a paraphrase would read as the page having lost it.
struct EndingWithoutASnapshot
{
    const char *reason;
    const char *clause;
};

const std::array<EndingWithoutASnapshot, 6> &endingsWithoutASnapshot()
{
    // clang-format off
    static const std::array<EndingWithoutASnapshot, 6> rows {{
        {.reason = "nothing answered",                  .clause = "a port with nothing listening"},
        {.reason = "ended before its header block did", .clause = "an answer that ends before its headers do"},
        {.reason = "rather than the snapshot",          .clause = "a `404` from the control plane"},
        {.reason = "did not finish",                    .clause = "an answer that does not finish within five seconds"},
        {.reason = "this program holds",                .clause = "an answer that reaches past the 1 MiB this program holds"},
        {.reason = "is not the snapshot",               .clause = "a `200` whose body is not the snapshot"},
    }};
    // clang-format on
    return rows;
}

// The actions of the `service` table in the program's source, in the order they are written there.
//
// Read out of the source rather than written down here: an extra list would be one more copy of the
// same names to keep together by hand, and the cases below exist so that adding an action to one
// copy without the other turns the suite red.
QStringList serviceActionsInSource()
{
    QFile source(QString::fromLatin1(QMDMMCTL_SOURCE));
    if (!source.open(QIODevice::ReadOnly))
        qFatal("could not open %s: %s", qPrintable(source.fileName()), qPrintable(source.errorString()));

    static const QRegularExpression actionEntry(u"\\{\\.name = \"([a-z]+)\", \\.takesTheParameters = (?:true|false)\\}"_s);

    QStringList actions;
    QRegularExpressionMatchIterator matches = actionEntry.globalMatch(QString::fromLocal8Bit(source.readAll()));
    while (matches.hasNext())
        actions.append(matches.next().captured(1));
    return actions;
}

std::uint16_t freePort()
{
    QTcpServer reservation;
    if (!reservation.listen(QHostAddress::Any, 0))
        qFatal("this case could not reserve a port of its own");

    const std::uint16_t port = reservation.serverPort();
    reservation.close();
    return port;
}

// How long the run is given to knock on a stand-in plane before a case reads it as one that never
// started.
//
// The knock is the first thing the run does, and every case that stands a plane in place waits for
// it before it can say anything about an answer, so this is the one wait in the file that covers the
// program starting. It is a fallback rather than a reading of how slow a machine may be: what it has to survive is a
// run being loaded and reaching a loopback port, which no cell has taken anywhere near this long to
// do, and what it has to prevent is a case that hangs instead of failing.
//
// Readings: on the machine this was written on the knock arrives in well under a second. No
// per-case figure is published for a CI runner -- ctest prints one line per suite, and the slowest
// cell of run 48058348968 (windows Debug) reads 10.46 s for the whole suite that holds most of
// these cases -- so fifteen seconds sits above what any cell has given that whole suite, and well
// over ten times the local reading.
constexpr int theRunKnocksWithinMs = 15000;

// What the stand-in waits for the run's request bytes, in milliseconds. The knock is the request
// the run sends as soon as it is up; the cases that use the stand-in take 0.015 s to 0.13 s
// here, and the runner suite line is 5.30 s on ubuntu-26.04-arm Release up to 10.84 s on
// windows-latest Debug (run 51404444314).
constexpr int requestArrivesWithinMs = 5000;

// A stand-in for the control plane: it answers one connection with the bytes a case hands it.
//
// The answers worth checking here are the ones a real server never produces -- a body that never
// ends, a body that is not the snapshot, a body that keeps growing -- so the far end has to be
// something other than the server. It does not look at the request: none of these cases turn on
// what the program asks for. It is taken out of the socket before the answer is written all the
// same, for the reason given at answerAndClose().
class StandInPlane
{
public:
    StandInPlane()
    {
        if (!m_server.listen(QHostAddress::LocalHost, 0))
            qFatal("this case could not put a stand-in control plane in place");
    }

    std::uint16_t port() const
    {
        return m_server.serverPort();
    }

    // Waits for the run to knock and hands back the connection it made; the plane owns it.
    QTcpSocket *accept(int timeoutMs)
    {
        if (!m_server.waitForNewConnection(timeoutMs))
            qFatal("the run never knocked on the stand-in control plane");
        return m_server.nextPendingConnection();
    }

private:
    QTcpServer m_server;
};

// An answer built the way the plane builds one, under the status line a case names: the headers it
// closes with, and a body of the length it declares.
QByteArray answerWithStatus(const QByteArray &statusLine, const QByteArray &body)
{
    QByteArray answer = statusLine + "\r\nContent-Type: application/json\r\nContent-Length: ";
    answer += QByteArray::number(static_cast<std::int64_t>(body.size()));
    answer += "\r\nConnection: close\r\n\r\n";
    answer += body;
    return answer;
}

QByteArray answerWith(const QByteArray &body)
{
    return answerWithStatus("HTTP/1.0 200 OK", body);
}

// What the stand-in's socket is given to put its answer on the wire, in milliseconds, and what
// it is given to finish closing afterwards. Both are loopback work on a connection the run
// already opened; the cases that use the stand-in take 0.015 s to 0.13 s here, and the runner
// suite line is 5.30 s on ubuntu-26.04-arm Release up to 10.84 s on windows-latest Debug (run
// 51404444314).
constexpr int answerWrittenWithinMs = 5000;
constexpr int answerCloseWithinMs = 5000;

// Answers, closes, and waits for the close to have happened.
//
// Both halves are carried out by this side's socket rather than by the program under test, and a
// socket needs its events to drain what was written and to finish closing. A case that skipped the
// wait would have its answer left in this process and would be read as a peer that went quiet
// instead of one that answered and left -- which is a different thing being tested.
//
// The request is taken out of the socket first, and the answer is waited for rather than only
// handed over: a close that leaves received bytes unread is answered with a reset, and Windows
// sends that reset without first putting the answer on the wire -- the run then reads a connection
// that ended with nothing on it and reports an answer that ended before its header block did,
// which is exactly the reading a case about the content of an answer must not be looking at.
void answerAndClose(QTcpSocket *connection, const QByteArray &answer)
{
    if (connection->bytesAvailable() == 0 && !connection->waitForReadyRead(requestArrivesWithinMs))
        qFatal("the run never asked the stand-in control plane anything");
    connection->readAll();

    connection->write(answer);
    connection->flush();
    if (connection->bytesToWrite() > 0 && !connection->waitForBytesWritten(answerWrittenWithinMs))
        qFatal("the stand-in could not put its answer on the wire");
    connection->disconnectFromHost();

    if (connection->state() != QAbstractSocket::UnconnectedState && !connection->waitForDisconnected(answerCloseWithinMs))
        qFatal("the stand-in could not close its side of the connection");
}

// Starts the program under test against a stand-in plane, so a case only has to say what the far
// end answers.
void startCtlAgainst(QProcess &process, std::uint16_t port)
{
    process.start(QString::fromLatin1(QMDMMCTL_EXECUTABLE), {u"status"_s, u"--control-port"_s, QString::number(port)});
    if (!process.waitForStarted(ctlStartWithinMs))
        qFatal("the executable under test did not start");
}

// What a run that reports no snapshot is given to leave, in milliseconds. The run writes its
// reason to stderr and exits 1; the wait covers that exit. Readings: the cases that call this
// take 0.015 s to 0.033 s here, and the runner suite line is 5.30 s on ubuntu-26.04-arm Release
// up to 10.84 s on windows-latest Debug (run 51404444314).
constexpr int refusalExitWithinMs = 60000;

// Everything the program owes a caller whose answer was not a snapshot: the exit status carries the
// failure, nothing that could be read as a snapshot lands on stdout, and the reason on stderr is the
// one this case is about -- each of them is a different bound or a different check, and a case that
// only asked for "some reason" would pass on whichever of them happened to fire.
void checkNoSnapshotWasReported(QProcess &process, const QByteArray &reason)
{
    // A run that is already over needs no waiting: the status it left behind is the one to read.
    if (process.state() != QProcess::NotRunning && !process.waitForFinished(refusalExitWithinMs))
        qFatal("the run did not finish");

    const QByteArray standardOutput = process.readAllStandardOutput();
    const QByteArray standardError = process.readAllStandardError();

    QCOMPARE(process.exitStatus(), QProcess::NormalExit);
    QCOMPARE(process.exitCode(), 1);
    QVERIFY2(standardOutput.isEmpty(), qPrintable(QString::fromLocal8Bit(standardOutput)));
    QVERIFY2(standardError.contains(reason), qPrintable(QString::fromLocal8Bit(standardError)));
}

// What one connect attempt to the control plane may take, in milliseconds, and what one read of
// its answer may take. The attempt is a loopback handshake against a listener the run has
// already been given time to reach: a refused attempt comes back at once, and the retry loop
// around it is bounded at 15 s. The read sits in a loop bounded at 10 s of its own.
//
// Readings: the case that asks the plane takes about 0.12 s here
// (status_printsWhatTheControlPlaneServesByteForByte); the runner suite line is 5.30 s on
// ubuntu-26.04-arm Release up to 10.84 s on windows-latest Debug (run 51404444314), so a
// thousand milliseconds per attempt is many times the local cost.
constexpr int controlPlaneConnectWithinMs = 1000;

// The wait for the answer bytes of one read once the connection is made; the loop around it
// bounds the whole exchange at 10 s. The readings above apply.
constexpr int controlPlaneAnswerWithinMs = 1000;

// One HTTP/1.0 exchange with the control plane, tried again while the run has not reached its
// listener yet. What the wait is made of is the answer, not the connection: Qt reports a connection
// to a loopback port with nothing listening as one that was made (peer port 0, no peer address), so
// an attempt is only counted as reaching the run when the port this case asked for comes back as
// the peer's.
QByteArray askControlPlane(QProcess &process, std::uint16_t port, const QByteArray &request, QString *diagnosis)
{
    QElapsedTimer timer;
    timer.start();

    bool reached = false;
    while (timer.elapsed() < 15000) {
        if (process.state() == QProcess::NotRunning) {
            *diagnosis = u"the run exited before it answered: "_s + QString::fromLocal8Bit(process.readAllStandardError());
            return {};
        }

        QTcpSocket socket;
        socket.connectToHost(QHostAddress::LocalHost, port);
        const bool connected = socket.waitForConnected(controlPlaneConnectWithinMs) && socket.peerPort() == port;
        reached = reached || connected;

        if (connected) {
            socket.write(request);
            socket.flush();

            // The plane serves one answer per connection and then closes, so the end of the stream
            // is what says the answer is complete; the bound inside keeps a run that holds the
            // connection open from turning into a case that never finishes.
            QByteArray answer;
            QElapsedTimer answerTimer;
            answerTimer.start();
            while (socket.state() == QAbstractSocket::ConnectedState && answerTimer.elapsed() < 10000) {
                if (socket.waitForReadyRead(controlPlaneAnswerWithinMs))
                    answer += socket.readAll();
            }
            answer += socket.readAll();
            socket.disconnectFromHost();

            if (!answer.isEmpty())
                return answer;
        }

        QTest::qWait(50);
    }

    *diagnosis = reached ? u"the control plane answered nothing on 127.0.0.1:%1"_s.arg(int(port)) : u"the run never listened on 127.0.0.1:%1"_s.arg(int(port));
    return {};
}

// What stopRun() waits after asking a run to stop, in milliseconds. The comment above says why
// the bound owes no readings of a machine: the child ends on its own, and this is a fallback for
// one that has stopped stopping.
constexpr int stopGraceWithinMs = 15000;

// A run that is asked to stop ends on its own: on POSIX the request is a signal whose handler the
// run's own poll turns into closing the listeners and exiting, a tick later; elsewhere there is no
// such request a console run can read, so the run is killed outright. Either way the child ends on
// its own rather than on the clock, so fifteen seconds is many times what a stop costs and owes no
// readings of a machine -- it is a fallback for a run that has stopped stopping, and the kill on
// the next line is what ends that one rather than leaving the suite to hang on it.
void stopRun(QProcess &process)
{
#ifdef Q_OS_UNIX
    process.terminate();
#else
    process.kill();
#endif

    if (!process.waitForFinished(stopGraceWithinMs)) {
        process.kill();
        process.waitForFinished();
    }
}

} // namespace

class tst_QMdmmCtl : public QObject
{
    Q_OBJECT

private slots:
    void help_printsTheTableAndExitsZero();
    void helpNamesEveryServiceAction();
    void pageNamesEveryServiceAction();
    void theServiceActions_areRecognisedAndRefused_data();
    void theServiceActions_areRecognisedAndRefused();
    void installWithoutItsParameter_isRefused();
    void anActionThatTakesNoParameters_refusesTheOnesItWasGiven();
    void status_printsWhatTheControlPlaneServesByteForByte();
    void status_exitsNonZeroWhenNothingAnswers();
    void answerThatNeverEnds_exitsOneWithinTheDeadline();
    void answerThatKeepsGrowing_isGivenUpOn();
    void anAnswerPastTheBound_isGivenUpOnWithoutAGuess();
    void answersThatAreNotTheSnapshot_exitOne_data();
    void answersThatAreNotTheSnapshot_exitOne();
    void answersThatStopShortOfTheSnapshot_exitOne_data();
    void answersThatStopShortOfTheSnapshot_exitOne();
    void rejectedCommandLines_exitThree_data();
    void rejectedCommandLines_exitThree();
    void everyEndingWithoutASnapshot_isDocumentedAndRecognised();
#ifdef Q_OS_LINUX
    void linuxService_installWritesAUnitForThisProgramAndItsPort();
    void linuxService_uninstallRemovesTheUnitItWrote();
    void linuxService_managerActions_refuseWithNoServiceInstalled_data();
    void linuxService_managerActions_refuseWithNoServiceInstalled();
    void linuxService_managerActionsAskDaemonReloadWithoutAUnitThenTheAction();
    void linuxService_managerActionFailureEndsWithStatusOneAndTheReasonOnStderr();
#endif
#ifdef Q_OS_MACOS
    void macService_installWritesAPlistForThisProgramAndItsPort();
    void macService_uninstallRemovesThePlistItWrote();
    void macService_managerActions_refuseWithNoServiceInstalled_data();
    void macService_managerActions_refuseWithNoServiceInstalled();
    void macService_managerActionsAskLaunchctlForTheAgent();
    void macService_managerActionFailureEndsWithStatusOneAndTheReasonOnStderr();
#endif
#ifdef Q_OS_WIN
    void windowsService_installWritesAWinSWConfigurationBesideThisProgram();
    void windowsService_uninstallWithNothingInstalled_isRefused();
    void windowsService_managerActions_refuseWithNoServiceInstalled_data();
    void windowsService_managerActions_refuseWithNoServiceInstalled();
    void windowsService_managerActionsFailWhenTheManagerCannotBeAsked_data();
    void windowsService_managerActionsFailWhenTheManagerCannotBeAsked();
#endif
};

void tst_QMdmmCtl::help_printsTheTableAndExitsZero()
{
    const RunResult result = runCtl({u"--help"_s});

    QCOMPARE(result.exitStatus, QProcess::NormalExit);
    QCOMPARE(result.exitCode, 0);
    QVERIFY(result.standardOutput.contains("Usage: QMdmmCtl6"));
    QVERIFY(result.standardOutput.contains("--control-port"));
}

// The actions `service` takes are what a caller reads off this table, so every one of them has to be
// there -- and the list of them is read out of the program rather than written down here, because an
// extra copy would be one more thing to keep together by hand.
//
// The names are asked for as words: the table's prose also says "installed" and "started", so a name
// looked for as a fragment would be found in a sentence that never listed it.
void tst_QMdmmCtl::helpNamesEveryServiceAction()
{
    const QStringList actions = serviceActionsInSource();
    QVERIFY2(!actions.isEmpty(), "no service action was read out of the program's source");

    const RunResult result = runCtl({u"--help"_s});
    QCOMPARE(result.exitStatus, QProcess::NormalExit);
    QCOMPARE(result.exitCode, 0);

    const QString table = QString::fromLatin1(result.standardOutput);
    for (const QString &action : actions) {
        const QRegularExpression asAWord(u"\\b%1\\b"_s.arg(action));
        QVERIFY2(asAWord.match(table).hasMatch(), qPrintable(u"--help does not name the service action '%1'"_s.arg(action)));
    }
}

// The page lists the actions `service` takes; that list and the table in the program hold the same
// names. `helpNamesEveryServiceAction()` holds the table to `--help`; this case holds it to the
// `### service` subsection of doc/command-line.md, so adding an action to the table without listing
// it on the page -- or listing one on the page the program does not take -- turns the suite red.
//
// Only that subsection of the page's `## QMdmmCtl` section is read, so that neither the rest of the
// tool's section nor the server's section below it can answer for the action list. The page is read
// as text the way `everyEndingWithoutASnapshot_isDocumentedAndRecognised()` reads it: it is not a
// build input.
void tst_QMdmmCtl::pageNamesEveryServiceAction()
{
    const QStringList actions = serviceActionsInSource();
    QVERIFY2(!actions.isEmpty(), "no service action was read out of the program's source");

    QFile page(QString::fromLatin1(QMDMM_COMMAND_LINE_DOC));
    QVERIFY2(page.open(QIODevice::ReadOnly), qPrintable(page.fileName() + u": "_s + page.errorString()));

    QString section;
    bool inTool = false;
    bool inService = false;
    bool foundService = false;
    const QStringList lines = QString::fromUtf8(page.readAll()).split(u'\n');
    for (const QString &line : lines) {
        if (line.startsWith(u"## ")) {
            if (inService)
                break;
            inTool = line.trimmed() == u"## QMdmmCtl"_s;
            continue;
        }
        if (line.startsWith(u"### ")) {
            if (inService)
                break;
            inService = inTool && line.trimmed() == u"### service"_s;
            foundService = foundService || inService;
            continue;
        }
        if (inService)
            section += line + u'\n';
    }

    QVERIFY2(foundService, "the page has no '### service' subsection under '## QMdmmCtl'");
    QVERIFY2(!section.trimmed().isEmpty(), "the page's service section came out empty");

    // Every action in the table is named on the page as a word: the section's prose also says
    // "installed", "started" and the like, so a name looked for as a fragment would be found in a
    // sentence that never listed it.
    for (const QString &action : actions) {
        const QRegularExpression asAWord(u"\\b%1\\b"_s.arg(action));
        QVERIFY2(asAWord.match(section).hasMatch(), qPrintable(u"the page's service section does not name the service action '%1'"_s.arg(action)));
    }

    // And the other way round: the action names the page lists are the ones the table holds, with
    // no extra one the program would refuse as unknown. Only the places in the subsection that
    // list actions are read: the opening paragraph, the sentence that says what `service <action>`
    // does and names the actions, and a bullet item's opening term before the ` -- ` that
    // introduces its explanation. The rest of the section is explanatory prose, where backticks
    // name the platform's own things -- `systemd`, `launchctl`, a WinSW configuration -- that are
    // not actions and must not read as ones the page claims the program takes. `service` and
    // `status` are QMdmmCtl commands rather than actions, so they are left out wherever a
    // sentence names them.
    static const QRegularExpression backtickedWord(u"`([a-z]+)`"_s);
    QStringList documented;
    auto readListedWords = [&documented](const QString &text) {
        QRegularExpressionMatchIterator matches = backtickedWord.globalMatch(text);
        while (matches.hasNext()) {
            const QString word = matches.next().captured(1);
            if (word == u"service"_s || word == u"status"_s)
                continue;
            if (!documented.contains(word))
                documented.append(word);
        }
    };

    const QStringList sectionLines = section.split(u'\n');

    // The opening paragraph: the first run of non-blank lines in the subsection.
    QString openingParagraph;
    for (const QString &line : sectionLines) {
        if (line.trimmed().isEmpty()) {
            if (!openingParagraph.isEmpty())
                break;
            continue;
        }
        openingParagraph += line + u' ';
    }
    QVERIFY2(!openingParagraph.isEmpty(), "the page's service section has no opening paragraph to read");
    readListedWords(openingParagraph);

    // A bullet item opens with the action it stands for, before the ` -- ` of its explanation.
    for (const QString &line : sectionLines) {
        if (!line.startsWith(u"- "))
            continue;
        const qsizetype explanation = line.indexOf(u" -- "_s);
        readListedWords(explanation >= 0 ? line.left(explanation) : line);
    }

    QStringList extras;
    for (const QString &documentedAction : documented) {
        if (!actions.contains(documentedAction))
            extras.append(documentedAction);
    }
    QVERIFY2(extras.isEmpty(), qPrintable(u"the page lists service actions the program does not take: %1"_s.arg(extras.join(u", "_s))));

    QStringList missing;
    for (const QString &action : actions) {
        if (!documented.contains(action))
            missing.append(action);
    }
    QVERIFY2(missing.isEmpty(), qPrintable(u"the page does not list the service actions the program takes: %1"_s.arg(missing.join(u", "_s))));
}

// An action `service` names is read, checked and then refused, and it is refused for the reason that
// is in the way rather than as an unknown word: on a platform whose half is not in the tree yet the
// description a manager would be told how to start the program from does not exist, so nothing is
// installed, started, stopped, enabled or disabled. (The Linux, macOS and Windows halves are in the
// tree; the cases whose names begin with linuxService, macService and windowsService cover them,
// and this case does not apply there.)
//
// The status is 3 rather than 0 for that reason, and it is what tells this apart from an action that
// was carried out: a run that printed nothing and came back a success would be a caller believing a
// service had been installed or stopped. The row is checked for the reason rather than for the
// status alone, because an unknown action leaves with 3 as well -- what separates the two is the
// sentence, not the code.
void tst_QMdmmCtl::theServiceActions_areRecognisedAndRefused_data()
{
    QTest::addColumn<QStringList>("arguments");

    // `install` is the action that carries the parameters, so it is given one: without it the run is
    // refused for the missing parameter instead, which is a case of its own below.
    QTest::newRow("install") << QStringList {u"service"_s, u"install"_s, u"--control-port"_s, u"7000"_s};
    QTest::newRow("uninstall") << QStringList {u"service"_s, u"uninstall"_s};
    QTest::newRow("start") << QStringList {u"service"_s, u"start"_s};
    QTest::newRow("stop") << QStringList {u"service"_s, u"stop"_s};
    QTest::newRow("enable") << QStringList {u"service"_s, u"enable"_s};
    QTest::newRow("disable") << QStringList {u"service"_s, u"disable"_s};
}

void tst_QMdmmCtl::theServiceActions_areRecognisedAndRefused()
{
#ifdef Q_OS_LINUX
    QSKIP("the Linux half writes and removes a unit; see the linuxService cases");
#endif
#ifdef Q_OS_MACOS
    QSKIP("the macOS half writes and removes a plist; see the macService cases");
#endif
#ifdef Q_OS_WIN
    QSKIP("the Windows half writes and removes a WinSW configuration; see the windowsService cases");
#endif
    QFETCH(QStringList, arguments);

    const RunResult result = runCtl(arguments);

    QCOMPARE(result.exitStatus, QProcess::NormalExit);
    QCOMPARE(result.exitCode, 3);
    QVERIFY2(result.standardOutput.isEmpty(), qPrintable(QString::fromLocal8Bit(result.standardOutput)));

    const QString reason = QString::fromLocal8Bit(result.standardError);
    QVERIFY2(reason.contains(u"no service description"_s), qPrintable(reason));
    QVERIFY2(!reason.contains(u"Unknown service action"_s), qPrintable(reason));

    // And the action's own name is in the reason, so a run that answered about some other action
    // would not pass here.
    QVERIFY2(reason.contains(arguments.at(1)), qPrintable(reason));

    // `install` is the one that was given a parameter, and the value it was given is carried to
    // where the description would be written from -- the reason names it, which is where a caller can
    // see that the parameter was read at all.
    if (arguments.at(1) == u"install"_s)
        QVERIFY2(reason.contains(u"--control-port 7000"_s), qPrintable(reason));
}

// The whole point of the tool: what it prints is the snapshot, unaltered.
//
// The two readings are taken separately -- one by this case over a socket of its own, one by the
// program under test -- because a case that only checked the shape of the output would pass just as
// well on a copy that never asked the server anything. Byte equality with the plane's own body is
// what rules that out, and the snapshot carries nothing that moves between two readings of an idle
// run: the counts are zero and the room list is empty, with no clock and no uptime in it.
void tst_QMdmmCtl::status_printsWhatTheControlPlaneServesByteForByte()
{
    const std::uint16_t controlPort = freePort();

    // The three game transports are turned off: the smallest run that has a snapshot worth reading,
    // and one that opens nothing but the plane this case talks to.
    // What the server under test is given to start, in milliseconds. The wait covers the program
    // coming up; the case then asks the plane it serves. Readings: the case takes about 0.13 s
    // here; the runner suite line is 5.30 s on ubuntu-26.04-arm Release up to 10.84 s on
    // windows-latest Debug (run 51404444314).
    constexpr int serverStartWithinMs = 60000;
    QProcess server;
    server.start(QString::fromLatin1(QMDMMSERVER_EXECUTABLE), {u"-t"_s, u"off"_s, u"-l"_s, u"off"_s, u"-w"_s, u"off"_s, u"--control-port"_s, QString::number(controlPort)});
    if (!server.waitForStarted(serverStartWithinMs))
        qFatal("the server under test did not start");

    const auto stopServer [[maybe_unused]] = qScopeGuard([&server] { stopRun(server); });

    QString diagnosis;
    const QByteArray answer = askControlPlane(server, controlPort, QByteArray("GET /status HTTP/1.0\r\n\r\n"), &diagnosis);
    QVERIFY2(!answer.isEmpty(), qPrintable(diagnosis));
    QVERIFY2(answer.startsWith("HTTP/1.0 200 "), qPrintable(QString::fromLatin1(answer)));

    const qsizetype bodyStart = answer.indexOf("\r\n\r\n");
    QVERIFY2(bodyStart >= 0, qPrintable(QString::fromLatin1(answer)));
    const QByteArray servedBody = answer.mid(bodyStart + 4);

    const RunResult result = runCtl({u"status"_s, u"--control-port"_s, QString::number(controlPort)});

    QCOMPARE(result.exitStatus, QProcess::NormalExit);
    QCOMPARE(result.exitCode, 0);
    QVERIFY2(!saidSomethingWentWrong(result.standardError), qPrintable(QString::fromLocal8Bit(result.standardError)));
    QVERIFY2(result.standardOutput == servedBody,
             qPrintable(u"the program printed '%1' where the control plane served '%2'"_s.arg(QString::fromLocal8Bit(result.standardOutput), QString::fromLatin1(servedBody))));

    // A body that is empty on both sides would satisfy the comparison above, so the reading also
    // has to be a snapshot: the keys the plane promises, and nothing else.
    const QJsonObject snapshot = QJsonDocument::fromJson(result.standardOutput).object();
    QCOMPARE(int(snapshot.size()), 4);
    QCOMPARE(snapshot.value(u"rooms"_s).toInt(), 0);
    QCOMPARE(snapshot.value(u"games"_s).toInt(), 0);
    QCOMPARE(snapshot.value(u"players"_s).toInt(), 0);
    QVERIFY(snapshot.value(u"roomList"_s).isArray());
}

// A server that is not there is not an empty answer: the exit status has to carry the failure, and
// nothing may be mistaken for a snapshot on stdout.
//
// The status is pinned to 1 rather than "not 0": 3 is what the program itself gives a command line
// it will not run with, decided before anything is asked, and 1 is what a run ends at when no
// snapshot came back -- the arm this case is about. 1 does not promise that a question was asked:
// an option Qt's own parser does not know leaves with 1 as well, without anything being asked, so
// the two arms of 1 are told apart by the reason on stderr rather than by the status.
void tst_QMdmmCtl::status_exitsNonZeroWhenNothingAnswers()
{
    const std::uint16_t silentPort = freePort();

    const RunResult result = runCtl({u"status"_s, u"--control-port"_s, QString::number(silentPort)});

    QCOMPARE(result.exitStatus, QProcess::NormalExit);
    QCOMPARE(result.exitCode, 1);
    QVERIFY2(result.standardOutput.isEmpty(), qPrintable(QString::fromLocal8Bit(result.standardOutput)));
    QVERIFY2(result.standardError.contains("nothing answered"), qPrintable(QString::fromLocal8Bit(result.standardError)));
}

// A peer that keeps a byte coming just inside every read never runs out of reads, so the only thing
// that can end this run is a deadline over the whole exchange rather than one per read. What the
// program owes a caller is the same answer as for a peer that said nothing: no snapshot, exit 1 --
// and a reason that says the answer did not finish, not one that reads as if it had ended early.
void tst_QMdmmCtl::answerThatNeverEnds_exitsOneWithinTheDeadline()
{
    StandInPlane plane;

    QProcess process;
    startCtlAgainst(process, plane.port());
    QTcpSocket *connection = plane.accept(theRunKnocksWithinMs);

    // A byte that arrives half a second inside the deadline, and nothing after it: a run that
    // restarted its clock on every read would wait another full five seconds for the next one,
    // while a run with one clock over the exchange gives up half a second after this byte.
    QTest::qWait(4500);
    connection->write("H");
    connection->flush();

    // Timed from the byte rather than from the launch: the two endings this case tells apart are
    // half a second and five seconds past it, and what precedes it -- starting the program and
    // connecting to the stand-in plane -- is time no reading of this program's clock can be about.
    QElapsedTimer sinceTheByte;
    sinceTheByte.start();

    // At most five seconds of the run's own deadline are left at this point, and four and a half of
    // them are already gone, so fifteen is a fallback for collecting a child that did not end rather
    // than a reading of how slow a machine may be. A child that has already gone needs no waiting,
    // and Qt answers a wait on one with a failure rather than a success -- read the other way round,
    // a run that ended before the byte arrived would be reported as one that outlived its deadline.
    //
    // Readings: the case takes about 5.0 s here; the runner suite line is 5.30 s on
    // ubuntu-26.04-arm Release up to 10.84 s on windows-latest Debug (run 51404444314).
    constexpr int deadlineExitWithinMs = 15000;

    if (process.state() != QProcess::NotRunning && !process.waitForFinished(deadlineExitWithinMs))
        qFatal("the run outlived its own deadline");

    QCOMPARE(process.exitStatus(), QProcess::NormalExit);
    QCOMPARE(process.exitCode(), 1);
    QVERIFY2(process.readAllStandardOutput().isEmpty(), "a run that read no snapshot printed something");
    const QByteArray standardError = process.readAllStandardError();
    QVERIFY2(standardError.contains("did not finish"), qPrintable(QString::fromLocal8Bit(standardError)));

    // And it gave up with that byte in hand. Everything above holds just as well for a run whose
    // clock had already run out by the time the byte was written -- a machine slow enough that
    // starting the program and connecting to the stand-in plane ate the rest of the deadline -- and
    // such a run says nothing about what this case is for. The count the reason carries is what
    // separates the two, so it is asked for by name rather than left to be inferred.
    QCOMPARE(bytesInTheReason(standardError), std::int64_t(1));

    // And what bounded it was the deadline over the exchange: restarting the five seconds on every
    // read would have put the end of this run five seconds past that byte rather than half a second
    // past it, and giveUpAfterTheLastByteMs is set between those two endings.
    QVERIFY2(sinceTheByte.elapsed() < giveUpAfterTheLastByteMs, qPrintable(u"the run went on for %1 ms past the last byte"_s.arg(sinceTheByte.elapsed())));
}

// An answer that keeps growing is a peer that is sending rather than answering. The deadline alone
// does not bound what the program holds -- over a loopback connection it can be handed gigabytes
// inside the same five seconds -- so the size of an answer is bounded on its own.
void tst_QMdmmCtl::answerThatKeepsGrowing_isGivenUpOn()
{
    StandInPlane plane;

    QProcess process;
    startCtlAgainst(process, plane.port());
    QTcpSocket *connection = plane.accept(theRunKnocksWithinMs);

    // Well-formed headers, and a body the declared length never contradicts: past the snapshot, the
    // only thing wrong with this answer is how much of it there is.
    connection->write("HTTP/1.0 200 OK\r\nContent-Type: application/json\r\nContent-Length: 1000000000\r\nConnection: close\r\n\r\n");

    const QByteArray chunk(64 * 1024, 'x');
    QElapsedTimer timer;
    timer.start();
    while (process.state() != QProcess::NotRunning) {
        if (connection->state() != QAbstractSocket::ConnectedState)
            break;
        connection->write(chunk);
        connection->flush();
        QVERIFY2(timer.elapsed() <= 30000, "the run kept holding an answer that never ended");
        QTest::qWait(1);
    }

    // The socket this side holds goes away before the child is collected: the run gave up, the
    // connection closed, and the exit status is read once it is there rather than assumed to be.
    //
    // What the run is given to leave after it gave up on the growing answer, in milliseconds.
    // Readings: the case takes about 0.07 s here; the runner suite line is 5.30 s on
    // ubuntu-26.04-arm Release up to 10.84 s on windows-latest Debug (run 51404444314).
    constexpr int growingAnswerExitWithinMs = 60000;

    if (process.state() != QProcess::NotRunning)
        QVERIFY(process.waitForFinished(growingAnswerExitWithinMs));

    QCOMPARE(process.exitStatus(), QProcess::NormalExit);
    QCOMPARE(process.exitCode(), 1);
    const QByteArray standardOutput = process.readAllStandardOutput();
    const QByteArray standardError = process.readAllStandardError();
    QVERIFY2(standardOutput.isEmpty(), qPrintable(QString::fromLocal8Bit(standardOutput)));
    QVERIFY2(standardError.contains("this program holds"), qPrintable(QString::fromLocal8Bit(standardError)));

    // And it gave up at the bound rather than somewhere past it: what the reason reports having
    // taken in is the bound plus the one byte that says the answer went past it. A read that took
    // whatever the socket had buffered would report more than that, by however much had piled up.
    QCOMPARE(bytesInTheReason(standardError), heldAnswerSize + 1);
}

// An answer bigger than the bound is given up on whether or not it would have ended.
//
// This peer hands over the whole of its answer in one piece: the only thing wrong with it is its
// size, and nothing about it is still arriving at the moment the program stops. What the program
// says about it must not pretend to know either way -- stopping at the bound is what happens
// instead of finding out -- and it must not read as one of the answers that never ended or one that
// ran out of time, because those two point a reader at a different problem.
void tst_QMdmmCtl::anAnswerPastTheBound_isGivenUpOnWithoutAGuess()
{
    StandInPlane plane;

    QProcess process;
    startCtlAgainst(process, plane.port());
    QTcpSocket *connection = plane.accept(theRunKnocksWithinMs);

    // Honest headers and an honest length: this answer is complete on its own terms, and bigger
    // than the program holds.
    connection->write(answerWith(QByteArray(heldAnswerSize + 64 * 1024, 'x')));
    connection->flush();

    QElapsedTimer timer;
    timer.start();
    while (process.state() != QProcess::NotRunning) {
        QVERIFY2(timer.elapsed() <= 30000, "the run kept holding an answer past its bound");
        QTest::qWait(1);
    }

    QCOMPARE(process.exitStatus(), QProcess::NormalExit);
    QCOMPARE(process.exitCode(), 1);
    const QByteArray standardOutput = process.readAllStandardOutput();
    const QByteArray standardError = process.readAllStandardError();
    QVERIFY2(standardOutput.isEmpty(), qPrintable(QString::fromLocal8Bit(standardOutput)));
    QVERIFY2(standardError.contains("this program holds"), qPrintable(QString::fromLocal8Bit(standardError)));

    const QString reason = QString::fromLocal8Bit(standardError);
    QVERIFY2(!reason.contains(u"without ending"_s) && !reason.contains(u"did not finish"_s), qPrintable(reason));
    QCOMPARE(bytesInTheReason(standardError), heldAnswerSize + 1);
}

// A 200 is not the snapshot. Each of these is an answer the program used to print and report as a
// healthy server: the body carries no snapshot, so a caller reading stdout would take an empty or
// unrelated answer for the state of the world.
void tst_QMdmmCtl::answersThatAreNotTheSnapshot_exitOne_data()
{
    QTest::addColumn<QByteArray>("answer");

    QTest::newRow("emptyBody") << answerWith(QByteArray());
    QTest::newRow("notJson") << answerWith("not the snapshot\n");
    QTest::newRow("noKeys") << answerWith("{}");
}

void tst_QMdmmCtl::answersThatAreNotTheSnapshot_exitOne()
{
    QFETCH(QByteArray, answer);

    StandInPlane plane;

    QProcess process;
    startCtlAgainst(process, plane.port());
    QTcpSocket *connection = plane.accept(theRunKnocksWithinMs);

    // Answered and closed the way the plane itself ends a connection: what these cases are about is
    // the content of the answer, not whether one arrived.
    answerAndClose(connection, answer);

    checkNoSnapshotWasReported(process, "is not the snapshot");
}

// The two ways of stopping short of a snapshot that the case above does not cover, and the two the
// suite had no case for at all: a plane that answers with a status line other than 200, and one
// that closes before its header block is done.
//
// They are read apart from the three above because the reason is a column here -- a caller has to
// be able to tell "this port is something else" from "this answer is not a snapshot", and a case
// that accepted either would pass on whichever check happened to fire first.
void tst_QMdmmCtl::answersThatStopShortOfTheSnapshot_exitOne_data()
{
    QTest::addColumn<QByteArray>("answer");
    QTest::addColumn<QByteArray>("reason");

    // What the control plane answers a path it does not serve: its own text, under a status line
    // that is not the one a snapshot arrives under.
    QTest::newRow("notFound") << answerWithStatus("HTTP/1.0 404 Not Found", "no path here by that name\n") << QByteArray("rather than the snapshot");

    // Headers that were begun and never closed: the exchange ended, so the run has an answer, and
    // what it has is not one it can read a status line out of.
    QTest::newRow("headerThatNeverClosed") << QByteArray("HTTP/1.0 200 OK\r\nContent-Type: application/json\r\n") << QByteArray("ended before its header block did");
}

void tst_QMdmmCtl::answersThatStopShortOfTheSnapshot_exitOne()
{
    QFETCH(QByteArray, answer);
    QFETCH(QByteArray, reason);

    StandInPlane plane;

    QProcess process;
    startCtlAgainst(process, plane.port());
    QTcpSocket *connection = plane.accept(theRunKnocksWithinMs);

    answerAndClose(connection, answer);

    checkNoSnapshotWasReported(process, reason);
}

// Everything the program refuses before it asks anything ends the same way: the reason on stderr,
// nothing on stdout, exit 3. The set is what a caller that scripts this tool has to be able to tell
// apart from a question that was asked and not answered.
void tst_QMdmmCtl::rejectedCommandLines_exitThree_data()
{
    QTest::addColumn<QStringList>("arguments");

    QTest::newRow("noCommand") << QStringList {u"-p"_s, u"7000"_s};
    QTest::newRow("unknownCommand") << QStringList {u"frobnicate"_s};
    QTest::newRow("twoCommands") << QStringList {u"status"_s, u"status"_s};
    QTest::newRow("statusWithoutAPort") << QStringList {u"status"_s};
    QTest::newRow("portIsNotANumber") << QStringList {u"status"_s, u"--control-port"_s, u"not-a-port"_s};
    QTest::newRow("portIsZero") << QStringList {u"status"_s, u"--control-port"_s, u"0"_s};
    QTest::newRow("portIsAboveTheRange") << QStringList {u"status"_s, u"--control-port"_s, u"65536"_s};

    // The service actions: one has to be named, it has to be one the program knows, the parameters
    // belong to `install` alone, and `install` is not much without the one it writes down.
    QTest::newRow("serviceWithoutAnAction") << QStringList {u"service"_s};
    QTest::newRow("twoServiceActions") << QStringList {u"service"_s, u"start"_s, u"stop"_s};
    QTest::newRow("unknownServiceAction") << QStringList {u"service"_s, u"frobnicate"_s};
    QTest::newRow("uninstallWithNothingInstalled") << QStringList {u"service"_s, u"uninstall"_s};
}

void tst_QMdmmCtl::rejectedCommandLines_exitThree()
{
    QFETCH(QStringList, arguments);

    const RunResult result = runCtl(arguments);

    QCOMPARE(result.exitStatus, QProcess::NormalExit);
    QCOMPARE(result.exitCode, 3);
    QVERIFY2(result.standardOutput.isEmpty(), qPrintable(QString::fromLocal8Bit(result.standardOutput)));
    QVERIFY2(!result.standardError.isEmpty(), "a rejected run said nothing about why");
}

// `install` is the action that writes the description, and the port is the one parameter it writes
// into it: a run that was given none would have nothing to put there, and the description it went on
// to write would name a port the caller never chose.
void tst_QMdmmCtl::installWithoutItsParameter_isRefused()
{
    const RunResult result = runCtl({u"service"_s, u"install"_s});

    QCOMPARE(result.exitStatus, QProcess::NormalExit);
    QCOMPARE(result.exitCode, 3);
    QVERIFY2(result.standardOutput.isEmpty(), qPrintable(QString::fromLocal8Bit(result.standardOutput)));

    const QString reason = QString::fromLocal8Bit(result.standardError);
    QVERIFY2(reason.contains(u"needs --control-port"_s), qPrintable(reason));
}

// The parameters belong to `install` alone. An action that took a `--control-port` of its own would
// leave the port in two places -- the command line and the description -- and the description is the
// one a manager starts the program from, so the command line's would be the copy nothing reads.
//
// The reason is what this case is about rather than the exit status: a refusal leaves with 3
// whatever it is about, so the status alone would pass on a run that refused the action for some
// other reason entirely.
void tst_QMdmmCtl::anActionThatTakesNoParameters_refusesTheOnesItWasGiven()
{
    const RunResult result = runCtl({u"service"_s, u"start"_s, u"--control-port"_s, u"7000"_s});

    QCOMPARE(result.exitStatus, QProcess::NormalExit);
    QCOMPARE(result.exitCode, 3);
    QVERIFY2(result.standardOutput.isEmpty(), qPrintable(QString::fromLocal8Bit(result.standardOutput)));

    const QString reason = QString::fromLocal8Bit(result.standardError);
    QVERIFY2(reason.contains(u"takes no --control-port"_s), qPrintable(reason));
}

// The list of endings, held together from all three sides at once.
//
// Each copy drifts on its own: the program can grow a seventh way of giving up, this suite can stop
// recognising one it has, and the page can lose the clause a reader would look the ending up under.
// None of the three changes anything that runs, so nothing else here -- and nothing in the build --
// would notice. That is what this case is for, and it is the reason the table at the top of this
// file exists rather than the three copies being compared as text against each other.
//
// The program and the page are read as text, the way the server's suite reads its own source and
// its page: neither is linked into this target, the six messages are string literals, and the page
// is not a build input at all.
void tst_QMdmmCtl::everyEndingWithoutASnapshot_isDocumentedAndRecognised()
{
    // The program's side. Every place it gives up is one `*failure = u"..."` line, so the count is
    // looked at before the messages are placed: a seventh ending then fails as a seventh ending
    // rather than as one message this case cannot account for.
    QFile source(QString::fromLatin1(QMDMMCTL_SOURCE));
    QVERIFY2(source.open(QIODevice::ReadOnly), qPrintable(source.fileName() + u": "_s + source.errorString()));

    static const QRegularExpression failureLine(u"\\*failure = u\"([^\"]*)\""_s);

    QStringList messages;
    QRegularExpressionMatchIterator matches = failureLine.globalMatch(QString::fromLocal8Bit(source.readAll()));
    while (matches.hasNext())
        messages.append(matches.next().captured(1));

    QVERIFY2(!messages.isEmpty(), "no failure message was read out of the program's source");
    QCOMPARE(int(messages.size()), int(endingsWithoutASnapshot().size()));

    // One message per ending: a message belonging to two of them would leave another message
    // belonging to none, and the count above could still agree.
    for (const QString &message : messages) {
        QStringList claimed;
        for (const EndingWithoutASnapshot &ending : endingsWithoutASnapshot()) {
            const QString reason = QString::fromLatin1(ending.reason);
            if (message.contains(reason))
                claimed.append(reason);
        }

        QString claimMessage = u"the program's message '"_s + message + u"' is claimed by "_s;
        claimMessage += QString::number(claimed.size()) + u" of this suite's reasons, not one: ["_s + claimed.join(u", "_s) + u"]"_s;
        QVERIFY2(claimed.size() == 1, qPrintable(claimMessage));
    }

    // And no ending may be one the program no longer has: every reason has to turn up somewhere in
    // that source, or the suite is asking for a message that is gone.
    for (const EndingWithoutASnapshot &ending : endingsWithoutASnapshot()) {
        const QString reason = QString::fromLatin1(ending.reason);
        const bool anywhere = std::any_of(messages.cbegin(), messages.cend(), [&reason](const QString &message) { return message.contains(reason); });
        QVERIFY2(anywhere, qPrintable(u"no failure message of the program carries '%1'"_s.arg(reason)));
    }

    // The page's side. Only the tool's own section is read, so that the server's section below it
    // -- which documents endings of its own -- cannot answer for this one. The section is joined
    // into a single run of text first: the page wraps its sentences, so a clause would otherwise be
    // found or missed by where a line happens to break.
    QFile page(QString::fromLatin1(QMDMM_COMMAND_LINE_DOC));
    QVERIFY2(page.open(QIODevice::ReadOnly), qPrintable(page.fileName() + u": "_s + page.errorString()));

    QString section;
    bool inSection = false;
    bool foundSection = false;
    const QStringList lines = QString::fromUtf8(page.readAll()).split(u'\n');
    for (const QString &line : lines) {
        if (line.startsWith(u"## ")) {
            if (foundSection)
                break;
            inSection = line.trimmed() == u"## QMdmmCtl"_s;
            foundSection = inSection;
            continue;
        }
        if (inSection)
            section += line + u' ';
    }

    QVERIFY2(foundSection, "the page has no '## QMdmmCtl' section for this case to read");

    static const QRegularExpression whitespace(u"\\s+"_s);
    section.replace(whitespace, u" "_s);
    QVERIFY2(!section.trimmed().isEmpty(), "the tool's section of the page came out empty");

    for (const EndingWithoutASnapshot &ending : endingsWithoutASnapshot()) {
        const QString clause = QString::fromLatin1(ending.clause);

        QString message = u"the page no longer says how a run can end with '"_s + QString::fromLatin1(ending.reason);
        message += u"' -- the clause '"_s + clause + u"' is not in its QMdmmCtl section"_s;
        QVERIFY2(section.contains(clause), qPrintable(message));
    }

    // And this suite's own copy, which is what tells a run that ended this way apart from one that
    // worked: none of the six may have slipped out of what the helper above looks for.
    for (const EndingWithoutASnapshot &ending : endingsWithoutASnapshot()) {
        const QByteArray reason(ending.reason);

        QVERIFY2(saidSomethingWentWrong(reason), qPrintable(u"this suite does not recognise '%1' as a failure"_s.arg(QString::fromLatin1(reason))));
    }
}

#ifdef Q_OS_LINUX
// The Linux half of `service`: `install` writes a systemd user unit under the user's configuration
// directory, and `uninstall` removes that file again.
//
// The cases run against a configuration directory of their own and never let the manager do
// anything, so nothing is registered or started on the machine the suite runs on. What the manager
// makes of the generated unit is asked on a runner in the workflow that owns that question.
void tst_QMdmmCtl::linuxService_installWritesAUnitForThisProgramAndItsPort()
{
    QTemporaryDir configHome;
    QVERIFY(configHome.isValid());

    const RunResult result = runCtl({u"service"_s, u"install"_s, u"--control-port"_s, u"7000"_s}, ctlEnvironment(configHome.path()));

    QCOMPARE(result.exitStatus, QProcess::NormalExit);
    QCOMPARE(result.exitCode, 0);

    const QString unitPath = unitPathUnder(configHome.path());
    QVERIFY2(result.standardOutput.contains(unitPath.toUtf8()), qPrintable(QString::fromLocal8Bit(result.standardOutput)));

    QFile unit(unitPath);
    QVERIFY2(unit.open(QIODevice::ReadOnly), qPrintable(unitPath + u": "_s + unit.errorString()));
    const QString text = QString::fromUtf8(unit.readAll());

    // The unit names the server that sits beside this program. The path is read off the directory
    // the ctl executable was found in when install ran, not off the tree it was built in, so in the
    // build tree it is the directory the built executable is written to.
    const QString serverPath = QFileInfo(QString::fromLatin1(QMDMMCTL_EXECUTABLE)).absolutePath() + u"/QMdmmServer6"_s;
    QVERIFY2(text.contains(u"ExecStart=\""_s + serverPath + u"\" --control-port 7000\n"_s), qPrintable(text));
    QVERIFY2(text.contains(u"Type=simple\n"_s), qPrintable(text));
    QVERIFY2(text.contains(u"WantedBy=default.target\n"_s), qPrintable(text));
}

void tst_QMdmmCtl::linuxService_uninstallRemovesTheUnitItWrote()
{
    QTemporaryDir configHome;
    QVERIFY(configHome.isValid());
    const QProcessEnvironment environment = ctlEnvironment(configHome.path());
    const QString unitPath = unitPathUnder(configHome.path());

    const RunResult installed = runCtl({u"service"_s, u"install"_s, u"--control-port"_s, u"7000"_s}, environment);
    QCOMPARE(installed.exitStatus, QProcess::NormalExit);
    QCOMPARE(installed.exitCode, 0);
    QVERIFY2(QFile::exists(unitPath), qPrintable(unitPath));

    const RunResult removed = runCtl({u"service"_s, u"uninstall"_s}, environment);
    QCOMPARE(removed.exitStatus, QProcess::NormalExit);
    QCOMPARE(removed.exitCode, 0);
    QVERIFY2(removed.standardOutput.contains(unitPath.toUtf8()), qPrintable(QString::fromLocal8Bit(removed.standardOutput)));
    QVERIFY2(!QFile::exists(unitPath), qPrintable(unitPath));

    // A second uninstall has nothing to remove: refused before anything is done, the reason naming
    // the file it looked for.
    const RunResult again = runCtl({u"service"_s, u"uninstall"_s}, environment);
    QCOMPARE(again.exitStatus, QProcess::NormalExit);
    QCOMPARE(again.exitCode, 3);
    QVERIFY2(again.standardOutput.isEmpty(), qPrintable(QString::fromLocal8Bit(again.standardOutput)));
    const QString reason = QString::fromLocal8Bit(again.standardError);
    QVERIFY2(reason.contains(u"no service is installed"_s), qPrintable(reason));
    QVERIFY2(reason.contains(unitPath), qPrintable(reason));
}

// The actions that ask the manager need a unit to ask about. With none installed they are refused
// before anything is asked, the same way for each: status 3, nothing on stdout, and a reason that
// names both the action and the file it looked for.
void tst_QMdmmCtl::linuxService_managerActions_refuseWithNoServiceInstalled_data()
{
    QTest::addColumn<QString>("action");
    QTest::newRow("start") << u"start"_s;
    QTest::newRow("stop") << u"stop"_s;
    QTest::newRow("enable") << u"enable"_s;
    QTest::newRow("disable") << u"disable"_s;
}

void tst_QMdmmCtl::linuxService_managerActions_refuseWithNoServiceInstalled()
{
    QFETCH(QString, action);

    QTemporaryDir configHome;
    QVERIFY(configHome.isValid());

    const RunResult result = runCtl({u"service"_s, action}, ctlEnvironment(configHome.path()));

    QCOMPARE(result.exitStatus, QProcess::NormalExit);
    QCOMPARE(result.exitCode, 3);
    QVERIFY2(result.standardOutput.isEmpty(), qPrintable(QString::fromLocal8Bit(result.standardOutput)));

    const QString reason = QString::fromLocal8Bit(result.standardError);
    QVERIFY2(reason.contains(u"no service is installed"_s), qPrintable(reason));
    QVERIFY2(reason.contains(action), qPrintable(reason));
    QVERIFY2(reason.contains(unitPathUnder(configHome.path())), qPrintable(reason));
}

// A stand-in for `systemctl` on PATH: it appends the arguments of each call to the file named by
// QMDMM_SYSTEMCTL_LOG, lets daemon-reload succeed, and exits with QMDMM_SYSTEMCTL_STATUS for the
// other calls (0 when unset).
//
// With it a case can see what the Linux half asks the user manager for without a user manager on
// the machine the suite runs on.
bool placeStandInSystemctl(const QString &directory, QString *error)
{
    if (!QDir(directory).mkpath(u"bin"_s)) {
        *error = u"could not create "_s + directory + u"/bin"_s;
        return false;
    }

    QFile script(directory + u"/bin/systemctl"_s);
    if (!script.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        *error = script.errorString();
        return false;
    }

    const QByteArray body = "#!/bin/sh\n"
                            "printf '%s\\n' \"$*\" >> \"${QMDMM_SYSTEMCTL_LOG}\"\n"
                            "case \"$2\" in\n"
                            "  daemon-reload) exit 0;;\n"
                            "esac\n"
                            "exit \"${QMDMM_SYSTEMCTL_STATUS:-0}\"\n";
    if (script.write(body) != body.size() || !script.flush()) {
        *error = script.errorString();
        return false;
    }
    script.close();

    if (!script.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner)) {
        *error = u"could not make "_s + script.fileName() + u" executable"_s;
        return false;
    }
    return true;
}

// What a manager action asks `systemctl --user` for: daemon-reload with no unit name (that verb
// takes none), then the action with the unit name as its operand.
void tst_QMdmmCtl::linuxService_managerActionsAskDaemonReloadWithoutAUnitThenTheAction()
{
    QTemporaryDir scratch;
    QVERIFY(scratch.isValid());
    QString error;
    QVERIFY2(placeStandInSystemctl(scratch.path(), &error), qPrintable(error));

    const QString configHome = scratch.path() + u"/config"_s;
    QProcessEnvironment environment = ctlEnvironment(configHome);
    environment.insert(u"PATH"_s, scratch.path() + u"/bin:"_s + environment.value(u"PATH"_s));
    const QString logPath = scratch.path() + u"/calls.txt"_s;
    environment.insert(u"QMDMM_SYSTEMCTL_LOG"_s, logPath);

    const RunResult installed = runCtl({u"service"_s, u"install"_s, u"--control-port"_s, u"7000"_s}, environment);
    QCOMPARE(installed.exitStatus, QProcess::NormalExit);
    QCOMPARE(installed.exitCode, 0);

    const RunResult started = runCtl({u"service"_s, u"start"_s}, environment);
    QCOMPARE(started.exitStatus, QProcess::NormalExit);
    QCOMPARE(started.exitCode, 0);

    QFile log(logPath);
    QVERIFY2(log.open(QIODevice::ReadOnly), qPrintable(logPath + u": "_s + log.errorString()));
    QCOMPARE(QString::fromUtf8(log.readAll()), u"--user daemon-reload\n--user start qmdmm-server.service\n"_s);
}

// A manager call that comes back non-zero ends the run with status 1 and a line on stderr naming
// the call and its status; stdout stays empty.
void tst_QMdmmCtl::linuxService_managerActionFailureEndsWithStatusOneAndTheReasonOnStderr()
{
    QTemporaryDir scratch;
    QVERIFY(scratch.isValid());
    QString error;
    QVERIFY2(placeStandInSystemctl(scratch.path(), &error), qPrintable(error));

    const QString configHome = scratch.path() + u"/config"_s;
    QProcessEnvironment environment = ctlEnvironment(configHome);
    environment.insert(u"PATH"_s, scratch.path() + u"/bin:"_s + environment.value(u"PATH"_s));
    environment.insert(u"QMDMM_SYSTEMCTL_LOG"_s, scratch.path() + u"/calls.txt"_s);
    environment.insert(u"QMDMM_SYSTEMCTL_STATUS"_s, u"5"_s);

    const RunResult installed = runCtl({u"service"_s, u"install"_s, u"--control-port"_s, u"7000"_s}, environment);
    QCOMPARE(installed.exitStatus, QProcess::NormalExit);
    QCOMPARE(installed.exitCode, 0);

    const RunResult enabled = runCtl({u"service"_s, u"enable"_s}, environment);
    QCOMPARE(enabled.exitStatus, QProcess::NormalExit);
    QCOMPARE(enabled.exitCode, 1);
    QVERIFY2(enabled.standardOutput.isEmpty(), qPrintable(QString::fromLocal8Bit(enabled.standardOutput)));

    const QString reason = QString::fromLocal8Bit(enabled.standardError);
    QVERIFY2(reason.contains(u"systemctl --user enable qmdmm-server.service ended with status 5"_s), qPrintable(reason));
}
#endif

#ifdef Q_OS_MACOS
// The macOS half of `service`: `install` writes a LaunchAgent plist under the user's home
// directory, and `uninstall` removes that file again.
//
// The cases run against a home directory of their own and never let launchd do anything, so
// nothing is registered or started on the machine the suite runs on. What launchd makes of the
// generated plist is asked on a runner in the workflow that owns that question.
void tst_QMdmmCtl::macService_installWritesAPlistForThisProgramAndItsPort()
{
    QTemporaryDir home;
    QVERIFY(home.isValid());

    const RunResult result = runCtl({u"service"_s, u"install"_s, u"--control-port"_s, u"7000"_s}, macCtlEnvironment(home.path()));

    QCOMPARE(result.exitStatus, QProcess::NormalExit);
    QCOMPARE(result.exitCode, 0);

    const QString plistPath = agentPlistPathUnder(home.path());
    QVERIFY2(result.standardOutput.contains(plistPath.toUtf8()), qPrintable(QString::fromLocal8Bit(result.standardOutput)));

    QFile plist(plistPath);
    QVERIFY2(plist.open(QIODevice::ReadOnly), qPrintable(plistPath + u": "_s + plist.errorString()));
    const QString text = QString::fromUtf8(plist.readAll());

    // The plist names the server that sits beside this program. The path is read off the directory
    // the ctl executable was found in when install ran, not off the tree it was built in, so in the
    // build tree it is the directory the built executable is written to.
    const QString serverPath = QFileInfo(QString::fromLatin1(QMDMMCTL_EXECUTABLE)).absolutePath() + u"/QMdmmServer6"_s;
    QVERIFY2(text.contains(u"<key>Label</key>\n    <string>me.fsu0413.QMdmmServer</string>\n"_s), qPrintable(text));
    QVERIFY2(
        text.contains(
            u"<key>ProgramArguments</key>\n    <array>\n        <string>%1</string>\n        <string>--control-port</string>\n        <string>7000</string>\n    </array>\n"_s.arg(
                serverPath)),
        qPrintable(text));
    QVERIFY2(text.contains(u"<key>RunAtLoad</key>\n    <true/>\n"_s), qPrintable(text));
}

void tst_QMdmmCtl::macService_uninstallRemovesThePlistItWrote()
{
    QTemporaryDir home;
    QVERIFY(home.isValid());
    const QProcessEnvironment environment = macCtlEnvironment(home.path());
    const QString plistPath = agentPlistPathUnder(home.path());

    const RunResult installed = runCtl({u"service"_s, u"install"_s, u"--control-port"_s, u"7000"_s}, environment);
    QCOMPARE(installed.exitStatus, QProcess::NormalExit);
    QCOMPARE(installed.exitCode, 0);
    QVERIFY2(QFile::exists(plistPath), qPrintable(plistPath));

    const RunResult removed = runCtl({u"service"_s, u"uninstall"_s}, environment);
    QCOMPARE(removed.exitStatus, QProcess::NormalExit);
    QCOMPARE(removed.exitCode, 0);
    QVERIFY2(removed.standardOutput.contains(plistPath.toUtf8()), qPrintable(QString::fromLocal8Bit(removed.standardOutput)));
    QVERIFY2(!QFile::exists(plistPath), qPrintable(plistPath));

    // A second uninstall has nothing to remove: refused before anything is done, the reason naming
    // the file it looked for.
    const RunResult again = runCtl({u"service"_s, u"uninstall"_s}, environment);
    QCOMPARE(again.exitStatus, QProcess::NormalExit);
    QCOMPARE(again.exitCode, 3);
    QVERIFY2(again.standardOutput.isEmpty(), qPrintable(QString::fromLocal8Bit(again.standardOutput)));
    const QString reason = QString::fromLocal8Bit(again.standardError);
    QVERIFY2(reason.contains(u"no service is installed"_s), qPrintable(reason));
    QVERIFY2(reason.contains(plistPath), qPrintable(reason));
}

// The actions that ask launchd need a plist to ask about. With none installed they are refused
// before anything is asked, the same way for each: status 3, nothing on stdout, and a reason that
// names both the action and the file it looked for.
void tst_QMdmmCtl::macService_managerActions_refuseWithNoServiceInstalled_data()
{
    QTest::addColumn<QString>("action");
    QTest::newRow("start") << u"start"_s;
    QTest::newRow("stop") << u"stop"_s;
    QTest::newRow("enable") << u"enable"_s;
    QTest::newRow("disable") << u"disable"_s;
}

void tst_QMdmmCtl::macService_managerActions_refuseWithNoServiceInstalled()
{
    QFETCH(QString, action);

    QTemporaryDir home;
    QVERIFY(home.isValid());

    const RunResult result = runCtl({u"service"_s, action}, macCtlEnvironment(home.path()));

    QCOMPARE(result.exitStatus, QProcess::NormalExit);
    QCOMPARE(result.exitCode, 3);
    QVERIFY2(result.standardOutput.isEmpty(), qPrintable(QString::fromLocal8Bit(result.standardOutput)));

    const QString reason = QString::fromLocal8Bit(result.standardError);
    QVERIFY2(reason.contains(u"no service is installed"_s), qPrintable(reason));
    QVERIFY2(reason.contains(action), qPrintable(reason));
    QVERIFY2(reason.contains(agentPlistPathUnder(home.path())), qPrintable(reason));
}

// A stand-in for `launchctl` on PATH: it appends the arguments of each call to the file named by
// QMDMM_LAUNCHCTL_LOG and exits with QMDMM_LAUNCHCTL_STATUS (0 when unset).
//
// With it a case can see what the macOS half asks launchd for without launchd on the machine the
// suite runs on.
bool placeStandInLaunchctl(const QString &directory, QString *error)
{
    if (!QDir(directory).mkpath(u"bin"_s)) {
        *error = u"could not create "_s + directory + u"/bin"_s;
        return false;
    }

    QFile script(directory + u"/bin/launchctl"_s);
    if (!script.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        *error = script.errorString();
        return false;
    }

    const QByteArray body = "#!/bin/sh\n"
                            "printf '%s\\n' \"$*\" >> \"${QMDMM_LAUNCHCTL_LOG}\"\n"
                            "exit \"${QMDMM_LAUNCHCTL_STATUS:-0}\"\n";
    if (script.write(body) != body.size() || !script.flush()) {
        *error = script.errorString();
        return false;
    }
    script.close();

    if (!script.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner)) {
        *error = u"could not make "_s + script.fileName() + u" executable"_s;
        return false;
    }
    return true;
}

// What a manager action asks `launchctl` for: start loads the plist under the user's GUI domain,
// stop unloads the agent by its label, and enable and disable name the same label under their own
// verb.
void tst_QMdmmCtl::macService_managerActionsAskLaunchctlForTheAgent()
{
    QTemporaryDir scratch;
    QVERIFY(scratch.isValid());
    QString error;
    QVERIFY2(placeStandInLaunchctl(scratch.path(), &error), qPrintable(error));

    const QString home = scratch.path() + u"/home"_s;
    QProcessEnvironment environment = macCtlEnvironment(home);
    environment.insert(u"PATH"_s, scratch.path() + u"/bin:"_s + environment.value(u"PATH"_s));
    const QString logPath = scratch.path() + u"/calls.txt"_s;
    environment.insert(u"QMDMM_LAUNCHCTL_LOG"_s, logPath);

    const RunResult installed = runCtl({u"service"_s, u"install"_s, u"--control-port"_s, u"7000"_s}, environment);
    QCOMPARE(installed.exitStatus, QProcess::NormalExit);
    QCOMPARE(installed.exitCode, 0);

    const QStringList actions {u"start"_s, u"stop"_s, u"enable"_s, u"disable"_s};
    for (const QString &action : actions) {
        const RunResult result = runCtl({u"service"_s, action}, environment);
        QCOMPARE(result.exitStatus, QProcess::NormalExit);
        QCOMPARE(result.exitCode, 0);
    }

    const QString domain = u"gui/"_s + QString::number(static_cast<std::uint64_t>(getuid()));
    const QString agent = domain + u"/me.fsu0413.QMdmmServer"_s;
    QFile log(logPath);
    QVERIFY2(log.open(QIODevice::ReadOnly), qPrintable(logPath + u": "_s + log.errorString()));
    const QString expected = u"bootstrap %1 %2\nbootout %3\nenable %3\ndisable %3\n"_s.arg(domain, agentPlistPathUnder(home), agent);
    QCOMPARE(QString::fromUtf8(log.readAll()), expected);
}

// A manager call that comes back non-zero ends the run with status 1 and a line on stderr naming
// the call and its status; stdout stays empty.
void tst_QMdmmCtl::macService_managerActionFailureEndsWithStatusOneAndTheReasonOnStderr()
{
    QTemporaryDir scratch;
    QVERIFY(scratch.isValid());
    QString error;
    QVERIFY2(placeStandInLaunchctl(scratch.path(), &error), qPrintable(error));

    const QString home = scratch.path() + u"/home"_s;
    QProcessEnvironment environment = macCtlEnvironment(home);
    environment.insert(u"PATH"_s, scratch.path() + u"/bin:"_s + environment.value(u"PATH"_s));
    environment.insert(u"QMDMM_LAUNCHCTL_LOG"_s, scratch.path() + u"/calls.txt"_s);
    environment.insert(u"QMDMM_LAUNCHCTL_STATUS"_s, u"5"_s);

    const RunResult installed = runCtl({u"service"_s, u"install"_s, u"--control-port"_s, u"7000"_s}, environment);
    QCOMPARE(installed.exitStatus, QProcess::NormalExit);
    QCOMPARE(installed.exitCode, 0);

    const RunResult started = runCtl({u"service"_s, u"start"_s}, environment);
    QCOMPARE(started.exitStatus, QProcess::NormalExit);
    QCOMPARE(started.exitCode, 1);
    QVERIFY2(started.standardOutput.isEmpty(), qPrintable(QString::fromLocal8Bit(started.standardOutput)));

    const QString domain = u"gui/"_s + QString::number(static_cast<std::uint64_t>(getuid()));
    const QString called = u"launchctl bootstrap %1 %2"_s.arg(domain, agentPlistPathUnder(home));
    const QString reason = QString::fromLocal8Bit(started.standardError);
    QVERIFY2(reason.contains(called + u" ended with status 5"_s), qPrintable(reason));
}
#endif

#ifdef Q_OS_WIN
// The Windows half of `service`: `install` writes a WinSW configuration beside this program, and the
// actions that ask the manager hand the wrapper or `sc` one call each.
//
// The cases run with no WinSW wrapper beside the program and never let the service manager do
// anything, so nothing is registered or started on the machine the suite runs on. What WinSW and
// the service manager make of the generated configuration is asked on a runner in the workflow
// that owns that question.
QString windowsDescriptionPath()
{
    return QFileInfo(QString::fromLatin1(QMDMMCTL_EXECUTABLE)).absolutePath() + u"/qmdmm-server.xml"_s;
}

QString windowsWrapperPath()
{
    return QFileInfo(QString::fromLatin1(QMDMMCTL_EXECUTABLE)).absolutePath() + u"/qmdmm-server.exe"_s;
}

// `install` writes the configuration and then asks the wrapper beside the program to register the
// service. No wrapper sits there in this tree, so the run ends with status 1 and a reason naming
// the call that could not be started -- and the configuration is on disk, which is what lets this
// case read what was written.
void tst_QMdmmCtl::windowsService_installWritesAWinSWConfigurationBesideThisProgram()
{
    if (QFile::exists(windowsWrapperPath()))
        QSKIP("a WinSW wrapper sits beside the executable; this case needs that place empty");

    const QString descriptionPath = windowsDescriptionPath();
    const auto cleanedUp [[maybe_unused]] = qScopeGuard([descriptionPath] { QFile::remove(descriptionPath); });
    QFile::remove(descriptionPath);

    const RunResult result = runCtl({u"service"_s, u"install"_s, u"--control-port"_s, u"7000"_s});

    QCOMPARE(result.exitStatus, QProcess::NormalExit);
    QCOMPARE(result.exitCode, 1);
    QVERIFY2(result.standardOutput.isEmpty(), qPrintable(QString::fromLocal8Bit(result.standardOutput)));
    const QString reason = QString::fromLocal8Bit(result.standardError);
    QVERIFY2(reason.contains(u"qmdmm-server.exe install could not be started"_s), qPrintable(reason));

    QFile description(descriptionPath);
    QVERIFY2(description.open(QIODevice::ReadOnly), qPrintable(descriptionPath + u": "_s + description.errorString()));
    const QString text = QString::fromUtf8(description.readAll());

    // The configuration names the server that sits beside this program. The path is read off the
    // directory the ctl executable was found in when install ran, not off the tree it was built in,
    // so in the build tree it is the directory the built executable is written to.
    const QString serverPath = QFileInfo(QString::fromLatin1(QMDMMCTL_EXECUTABLE)).absolutePath() + u"/QMdmmServer6.exe"_s;
    QVERIFY2(text.contains(u"  <id>qmdmm-server</id>\n"_s), qPrintable(text));
    QVERIFY2(text.contains(u"  <executable>"_s + serverPath + u"</executable>\n"_s), qPrintable(text));
    QVERIFY2(text.contains(u"  <arguments>--control-port 7000</arguments>\n"_s), qPrintable(text));
    QVERIFY2(text.contains(u"  <startmode>Manual</startmode>\n"_s), qPrintable(text));
}

// With no configuration beside the program there is no service this program installed, so
// `uninstall` is refused before anything is asked: status 3, nothing on stdout, and a reason that
// names the file it looked for.
void tst_QMdmmCtl::windowsService_uninstallWithNothingInstalled_isRefused()
{
    const QString descriptionPath = windowsDescriptionPath();
    const auto cleanedUp [[maybe_unused]] = qScopeGuard([descriptionPath] { QFile::remove(descriptionPath); });
    QFile::remove(descriptionPath);

    const RunResult result = runCtl({u"service"_s, u"uninstall"_s});

    QCOMPARE(result.exitStatus, QProcess::NormalExit);
    QCOMPARE(result.exitCode, 3);
    QVERIFY2(result.standardOutput.isEmpty(), qPrintable(QString::fromLocal8Bit(result.standardOutput)));
    const QString reason = QString::fromLocal8Bit(result.standardError);
    QVERIFY2(reason.contains(u"no service is installed"_s), qPrintable(reason));
    QVERIFY2(reason.contains(descriptionPath), qPrintable(reason));
}

// The actions that ask the manager need a configuration to ask about. With none installed they are
// refused before anything is asked, the same way for each: status 3, nothing on stdout, and a
// reason that names both the action and the file it looked for.
void tst_QMdmmCtl::windowsService_managerActions_refuseWithNoServiceInstalled_data()
{
    QTest::addColumn<QString>("action");
    QTest::newRow("start") << u"start"_s;
    QTest::newRow("stop") << u"stop"_s;
    QTest::newRow("enable") << u"enable"_s;
    QTest::newRow("disable") << u"disable"_s;
}

void tst_QMdmmCtl::windowsService_managerActions_refuseWithNoServiceInstalled()
{
    QFETCH(QString, action);

    const QString descriptionPath = windowsDescriptionPath();
    const auto cleanedUp [[maybe_unused]] = qScopeGuard([descriptionPath] { QFile::remove(descriptionPath); });
    QFile::remove(descriptionPath);

    const RunResult result = runCtl({u"service"_s, action});

    QCOMPARE(result.exitStatus, QProcess::NormalExit);
    QCOMPARE(result.exitCode, 3);
    QVERIFY2(result.standardOutput.isEmpty(), qPrintable(QString::fromLocal8Bit(result.standardOutput)));

    const QString reason = QString::fromLocal8Bit(result.standardError);
    QVERIFY2(reason.contains(u"no service is installed"_s), qPrintable(reason));
    QVERIFY2(reason.contains(action), qPrintable(reason));
    QVERIFY2(reason.contains(descriptionPath), qPrintable(reason));
}

// With a configuration present the manager actions go on to ask for something. No wrapper sits
// beside the program in this tree and no service of that id is registered, so each call comes back
// non-zero: start and stop fail to start the wrapper and print nothing, and enable and disable
// reach `sc`, which reports on stdout that the service does not exist. The manager's own output
// passes through, so stdout is empty only where the wrapper could not be started; this program
// adds no line to stdout either way. Each ends the run with status 1 and a line on stderr naming
// the action and the call that failed.
void tst_QMdmmCtl::windowsService_managerActionsFailWhenTheManagerCannotBeAsked_data()
{
    QTest::addColumn<QString>("action");
    QTest::addColumn<QString>("call");
    QTest::addColumn<bool>("managerOutput");
    QTest::newRow("start") << u"start"_s << u"qmdmm-server.exe start"_s << false;
    QTest::newRow("stop") << u"stop"_s << u"qmdmm-server.exe stop"_s << false;
    QTest::newRow("enable") << u"enable"_s << u"sc config qmdmm-server start= auto"_s << true;
    QTest::newRow("disable") << u"disable"_s << u"sc config qmdmm-server start= demand"_s << true;
}

void tst_QMdmmCtl::windowsService_managerActionsFailWhenTheManagerCannotBeAsked()
{
    QFETCH(QString, action);
    QFETCH(QString, call);
    QFETCH(bool, managerOutput);

    const QString descriptionPath = windowsDescriptionPath();
    const auto cleanedUp [[maybe_unused]] = qScopeGuard([descriptionPath] { QFile::remove(descriptionPath); });

    QFile description(descriptionPath);
    QVERIFY2(description.open(QIODevice::WriteOnly | QIODevice::Truncate), qPrintable(descriptionPath + u": "_s + description.errorString()));
    description.write("<service/>\n");
    description.close();

    const RunResult result = runCtl({u"service"_s, action});

    QCOMPARE(result.exitStatus, QProcess::NormalExit);
    QCOMPARE(result.exitCode, 1);
    if (!managerOutput) {
        QVERIFY2(result.standardOutput.isEmpty(), qPrintable(QString::fromLocal8Bit(result.standardOutput)));
    } else {
        QVERIFY2(!QString::fromLocal8Bit(result.standardOutput).contains(u"service %1:"_s.arg(action)), qPrintable(QString::fromLocal8Bit(result.standardOutput)));
    }

    const QString reason = QString::fromLocal8Bit(result.standardError);
    QVERIFY2(reason.contains(u"service %1: %2 "_s.arg(action, call)), qPrintable(reason));
}
#endif

QTEST_GUILESS_MAIN(tst_QMdmmCtl)
#include "tst_qmdmmctl.moc"

// NOLINTEND
