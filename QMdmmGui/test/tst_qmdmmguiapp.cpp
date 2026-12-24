// SPDX-License-Identifier: AGPL-3.0-or-later

#include <QAction>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMenu>
#include <QMenuBar>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSettings>
#include <QSize>
#include <QStringList>
#include <QTemporaryDir>
#include <QTest>
#include <QUrl>

#include <cstdint>

#include <QMdmmLogicConfiguration>
#include <QMdmmProtocol>
#include <QMdmmSessionConfiguration>
#include <QMdmmSettings>

#include "gameclient.h"
#include "mainwindow.h"

// NOLINTBEGIN
// Exempt from clang-tidy by policy; see AGENTS.md.

using namespace Qt::StringLiterals;

namespace {

// The places in @p path where an element that draws text opens without naming the size it draws
// at, and the openings this scan cannot read at all, as "path:line"; an unreadable file is
// reported in the same list, because a file the scan could not read would otherwise pass for one
// with nothing to report.
//
// The block an opening line starts is read to its matching closing brace by indentation: a line
// that is exactly a closing brace at the opening line's own depth ends it. A text opened and
// closed on one line is not read that way, so each opening the pattern finds is held against the
// lines this scan read and one found anywhere else is reported at its own line.
QStringList textsWithoutASize(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
        return {path + u": could not be read"_s};

    const QStringList lines = QString::fromUtf8(file.readAll()).split(u'\n');

    const QRegularExpression opening(uR"(^(\s*)(?:Text|TextInput)\s*\{\s*$)"_s);
    const QRegularExpression anyOpening(uR"(\b(?:Text|TextInput)\s*\{)"_s);

    QStringList problems;
    QList<int> readLines;
    for (int i = 0; i < lines.size(); ++i) {
        const QRegularExpressionMatch match = opening.match(lines.at(i));
        if (!match.hasMatch())
            continue;

        readLines.append(i);
        const int depth = match.captured(1).size();
        bool sized = false;
        for (int j = i + 1; j < lines.size(); ++j) {
            const QString &line = lines.at(j);
            if (line.trimmed() == u"}"_s && line.size() - line.trimmed().size() <= depth)
                break;
            if (line.contains(u"font.pixelSize"_s)) {
                sized = true;
                break;
            }
        }

        if (!sized)
            problems.append(path + u':' + QString::number(i + 1));
    }

    const QString text = lines.join(u'\n');
    QRegularExpressionMatchIterator it = anyOpening.globalMatch(text);
    while (it.hasNext()) {
        const QRegularExpressionMatch match = it.next();
        const int line = static_cast<int>(text.left(match.capturedStart()).count(u'\n'));
        if (!readLines.contains(line))
            problems.append(path + u':' + QString::number(line + 1));
    }

    return problems;
}

// Everything a run of the executable under test left behind.
struct RunResult
{
    QProcess::ExitStatus exitStatus = QProcess::CrashExit;
    int exitCode = -1;
    QString standardOutput;
    QString standardError;
};
// Runs the executable under test with @p arguments and collects what it printed.
//
// The runs made here end on their own: the usage prints and exits, and a probe run leaves
// once the window is up (see main). So a run that outlives the timeout means the program
// stopped ending where it is expected to -- it read the command line and stayed in its
// window, which never returns on its own. The helper kills it and fails rather than
// reporting a result of its own.
//
// The platform plugin is named rather than inherited. QApplication needs one before
// main() reaches the parser, and the cases have to run both on a machine with no
// display (the CI runners) and on one with a display (a developer's machine, where
// the inherited value is the real one and a window would come up).
//
// @p extraEnvironment is laid over that environment for a run that asks the program to
// say more than it normally would on its stderr, or that needs Qt to write its log there on
// Windows (see the startup case for the QML import trace and the stderr override). A switch
// for a Qt log channel goes in together with QT_ASSUME_STDERR_HAS_CONSOLE, or the extra
// lines never reach this side on Windows.
RunResult runGui(const QStringList &arguments, int timeoutMs = 60000, const QProcessEnvironment &extraEnvironment = {})
{
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    environment.insert(u"QT_QPA_PLATFORM"_s, u"offscreen"_s);
    for (const QString &name : extraEnvironment.keys())
        environment.insert(name, extraEnvironment.value(name));

    QProcess process;
    process.setProcessEnvironment(environment);
    process.start(QString::fromLatin1(QMDMMGUI_EXECUTABLE), arguments);

    if (!process.waitForStarted(timeoutMs))
        qFatal("the executable under test did not start");

    if (!process.waitForFinished(timeoutMs)) {
        process.kill();
        process.waitForFinished();
        qFatal("the executable under test did not exit; it probably went on to its window");
    }

    RunResult result;
    result.exitStatus = process.exitStatus();
    result.exitCode = process.exitCode();
    result.standardOutput = QString::fromLocal8Bit(process.readAllStandardOutput());
    result.standardError = QString::fromLocal8Bit(process.readAllStandardError());
    return result;
}

// The name a record of a game is written under: the instant it began, then the player whose view it
// is, percent-encoded, then the suffix (see QMdmmNetworking::Client::viewOfRecord, which is the
// reading of it). Spelled out here rather than asked of the code that writes it: a case that took
// the name from the writer would go on passing for a reader that had stopped agreeing with it.
QString recordPathFor(const QString &directory, const QString &view)
{
    const QString stamp = u"20261201-030000-000"_s;
    return QDir(directory).filePath(stamp + u'-' + QString::fromLatin1(QUrl::toPercentEncoding(view)) + u".txt"_s);
}

// A game as a record holds it: the rules the room hands a joining player, each seat as it joined, the
// start and the verdict, one packet per line. Nothing in those lines says which seat the file is
// being watched from -- a room broadcasts to everyone, so one game reads the same in either seat's
// record, and the name the file is written under is what tells them apart.
//
// @p chatLines packets of speech are put between the start and the verdict, which is what a match
// that went on for a while holds. A record is played a packet per beat (see
// QMdmmGameClient::openRecord), so a record with more of them is one a speed has room to show on.
QByteArray recordOfAGame(const QString &view, const QString &other, int chatLines = 0)
{
    // The rules and the session settings travel as one payload, each under its own member, so a
    // record opens with the pair rather than with the rules alone.
    QJsonObject configuration;
    configuration.insert(u"logic"_s, QJsonObject(QMdmmCore::LogicConfiguration::defaults()));
    configuration.insert(u"session"_s, QJsonObject(QMdmmCore::SessionConfiguration::defaults()));
    const QMdmmCore::Packet configurationPacket {QMdmmCore::Protocol::NotifyConfiguration, configuration};
    const QMdmmCore::Packet firstSeat {QMdmmCore::Protocol::NotifyPlayerAdded, QJsonObject {{u"playerName"_s, view}, {u"screenName"_s, u"Alice"_s}, {u"agentState"_s, 0}}};
    const QMdmmCore::Packet secondSeat {QMdmmCore::Protocol::NotifyPlayerAdded, QJsonObject {{u"playerName"_s, other}, {u"screenName"_s, u"Bob"_s}, {u"agentState"_s, 0}}};
    const QMdmmCore::Packet start {QMdmmCore::Protocol::NotifyGameStart, QJsonObject {}};
    const QMdmmCore::Packet spoken {QMdmmCore::Protocol::NotifySpoken, QJsonObject {{u"playerName"_s, view}, {u"content"_s, u"aGVsbG8="_s}}};
    const QMdmmCore::Packet verdict {QMdmmCore::Protocol::NotifyGameOver, QJsonArray {view}};

    QByteArray lines;
    for (const QMdmmCore::Packet &packet : {configurationPacket, firstSeat, secondSeat, start}) {
        lines += packet.serialize();
        lines += '\n';
    }
    for (int i = 0; i < chatLines; ++i) {
        lines += spoken.serialize();
        lines += '\n';
    }
    lines += verdict.serialize();
    lines += '\n';
    return lines;
}

// The same game as a record of it holds, with the instant of each packet in front of it: the shape
// this tree writes, and the one a replay reads its pace off (see
// QMdmmNetworking::Client::nextReplayInterval). @p instant is given to every line, so the game is one
// whose packets went over the wire inside a single millisecond.
QByteArray recordOfAGameWithInstants(const QByteArray &bare, std::int64_t instant)
{
    QByteArray stamped;
    for (const QByteArray &line : bare.split('\n')) {
        if (line.isEmpty())
            continue;
        QJsonObject envelope;
        envelope.insert(u"d"_s, u">"_s);
        envelope.insert(u"t"_s, qint64(instant));
        envelope.insert(u"p"_s, QJsonDocument::fromJson(line).object());
        stamped += QJsonDocument(envelope).toJson(QJsonDocument::Compact);
        stamped += '\n';
    }
    return stamped;
}

// Writes @p contents at @p path, and says whether it did.
bool writeFile(const QString &path, const QByteArray &contents)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    return file.write(contents) == contents.size();
}

// The entry of @p menu that reads @p text, or nullptr when it has none. A case drives the window
// through these rather than through the bridge behind it: what is being held is that the entries are
// wired to the bridge, and a call made past them would pass for a window whose menus do nothing.
QAction *entryOf(QMenu *menu, const QString &text)
{
    const QList<QAction *> entries = menu->actions();
    for (QAction *entry : entries) {
        if (entry->text() == text)
            return entry;
    }
    return nullptr;
}

// How long a stopped record is left alone before it is read again: a few beats of the pace a record
// starts at (see QMdmmGameClient::openRecord), which is long enough that one still running would
// have moved on. The length does not track the machine -- a slower runner cannot make a stopped
// record move -- so it owes no reading from a runner.
constexpr int RecordStoppedForMs = 300;

// How long each replay wait gets for its record to play out. A record played at the pace a record
// starts at carries more packets than a short one and is over in about a second and a half on
// this machine; a runner publishes one line for the whole suite and no per-case time, and that
// line reads 3.79 s (ubuntu-latest Release) to 5.71 s (macos-latest MinSizeRel) in run 50346190677,
// which is what each case sits inside. Fifteen seconds is ten times the local reading and above
// what the whole suite has cost anywhere. theWindow_drivesThePaceOfARecord waits this long for a
// record it plays to reach its verdict, and theWindow_playsARecordAtThePaceItWasWritten waits
// this long for each of its windows to reach that verdict; a wait that expires fails its case by
// name before the suite's own bound is reached (see CMakeLists.txt, whose bound also covers the
// start and exit timeouts of runGui). What the cases assert is which of the two finishes first,
// not how long either took.
constexpr int RecordPlaysWithinMs = 15000;

} // namespace

// The command line and the window are the two things the smoke test next to this file
// cannot reach: that one drives the QML scenes, while main() and MainWindow's
// constructor only run in the program itself. MainWindow is compiled into this target
// the way QMdmmGameClient is (both live in the executable, not in a library, so there
// is nothing to link against); main() is covered by running the built executable and
// reading what a user can observe from the outside -- the exit code and the two
// streams -- the way the command-line cases of QMdmmBot and QMdmmServer do.
//
// The window is built here rather than run: a run of this program -- bundles included --
// gets as far as its event loop and stays there, so a case that started one and then
// killed it would observe the window only up to the kill, and a killed process reports
// no coverage. Building the window directly is what reaches the constructor on a run
// that ends by itself.
//
// The QML the window puts in its view is not in this target: the module's resources
// belong to the executable, so the view comes up with nothing to load. What the case
// pins is the window the constructor builds -- its title, its content widget and the two
// paths it hands to the client -- while what the scenes paint is the smoke test's own
// subject. What the startup has to say about the view is a reading of its own, and it is
// taken from a run of the program: the --qmdmminternal-probe switch ends such a run once the
// window is up (see main), and the log it leaves behind is what
// theStartup_reachesTheViewWithoutWarningsFromTheBindings reads.
class tst_QMdmmGuiApp : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();

    void help_printsTheUsageAndExitsZero();
    void theWindow_handsTheGivenProgramPathsToTheClient();
    void theWindow_opensAtTheSizeTheLastRunWasClosedAt();
    void theStartup_reachesTheViewWithoutWarningsFromTheBindings();
    void theScene_givesEveryTextItsSize();
    void theWindow_offersItsRecordEntry();
    void theWindow_showsTheSeatItsRecordWasWrittenFrom();
    void theWindow_drivesThePaceOfARecord();
    void theWindow_playsARecordAtThePaceItWasWritten();
    void theWindow_saysWhetherARecordEndedWithTheGame();

private:
    // The home this process resolves, which is where a window that is closed leaves its size.
    // See initTestCase.
    QTemporaryDir home;
};

// Settings resolves the home directory once, when the first settings object of this process is
// built, and the per-user file it writes is fixed there. A closed window keeps its size in that
// file, so the home moves before any case builds a window; nothing here touches settings before
// this hook has returned. The runs of the executable started from the other cases inherit the
// environment and write into the same temporary home.
//
// Whether the home can be moved is the platform's answer rather than this file's: Windows takes
// the profile directory out of the process token before it looks at the environment, so the
// temporary home never becomes the one settings resolves there -- which is why the case that
// reads the file back names the keys it changes and puts them back rather than relying on an
// empty file.
void tst_QMdmmGuiApp::initTestCase()
{
    QVERIFY(home.isValid());
    qputenv("HOME", home.path().toLocal8Bit());

#ifndef Q_OS_WIN
    QCOMPARE(QDir::homePath(), home.path());
#endif
}

void tst_QMdmmGuiApp::help_printsTheUsageAndExitsZero()
{
    const RunResult result = runGui({u"-h"_s});

    QVERIFY(result.exitStatus == QProcess::NormalExit);
    QCOMPARE(result.exitCode, 0);

    QVERIFY(result.standardOutput.contains(u"QMdmm client"_s));
    // Both paths a local game needs are options of this program and of no other: they
    // are what the client starts the server and the bots of such a game from.
    QVERIFY(result.standardOutput.contains(u"--server"_s));
    QVERIFY(result.standardOutput.contains(u"--bot"_s));
}

// The two values from the command line reach the client in the constructor and nowhere
// else, and the client hands them on -- unexamined -- to the server and the bots of the
// first local game asked for. Locating them (and reporting one that leads nowhere when
// that game does come) is the client's own case, so what this one pins is the handover:
// a path that leads nowhere is passed through as the path the user asked for.
void tst_QMdmmGuiApp::theWindow_handsTheGivenProgramPathsToTheClient()
{
    const QString serverProgram = u"/a/server/that/does/not/exist"_s;
    const QString botProgram = u"/a/bot/that/does/not/exist"_s;

    MainWindow window(serverProgram, botProgram);

    QCOMPARE(window.windowTitle(), u"QMdmm"_s);

    // The scene is the window's content -- without it there is nothing to show.
    QVERIFY(window.centralWidget() != nullptr);

    const QMdmmGameClient *game = window.findChild<QMdmmGameClient *>();
    QVERIFY(game != nullptr);
    QCOMPARE(game->serverProgram(), serverProgram);
    QCOMPARE(game->botProgram(), botProgram);
}

// A window opens at the size the last one was closed at, and that size outlives the run in the
// per-user configuration. What that is easy to get wrong does not show on the screen: the
// settings setter fills an in-memory instance while the save call is what reaches the file, and
// a window with nothing stored has to open at the default rather than at whatever size the
// widget happens to take.
void tst_QMdmmGuiApp::theWindow_opensAtTheSizeTheLastRunWasClosedAt()
{
    // Where the per-user file lives is fixed by the first settings object this process builds;
    // the plain QSettings below has to name the same file the window writes, so one is built
    // here to fix it.
    {
        const QMdmmCore::Settings settings;
    }

    QSettings stored(QSettings::IniFormat, QSettings::UserScope, u"Fsu0413.me"_s, u"QMdmm"_s);

    // Whatever size the client was last closed at on this machine belongs to whoever ran it
    // here, and this case is about to replace it; the values are put back at the end.
    const QVariant widthBefore = stored.value(u"gui/window-width"_s);
    const QVariant heightBefore = stored.value(u"gui/window-height"_s);

    // From nothing stored, which is where a run that has never been closed starts. The keys are
    // removed rather than the file, since a platform whose home does not follow the environment
    // resolves a real one (see initTestCase) and that file is not this case's to discard.
    stored.remove(u"gui/window-width"_s);
    stored.remove(u"gui/window-height"_s);
    stored.sync();

    {
        MainWindow window(u""_s, u""_s);
        QCOMPARE(window.size(), QSize(1280, 800));

        window.resize(1440, 900);
        QVERIFY(window.close());
    }

    // Read back through this instance rather than the settings object the window wrote
    // through: what is being asserted is what reached the file, and a setter whose save call is
    // missing leaves it without a size while a run of the client would still open at the one
    // that was in memory.
    stored.sync();
    QCOMPARE(stored.value(u"gui/window-width"_s).toInt(), 1440);
    QCOMPARE(stored.value(u"gui/window-height"_s).toInt(), 900);

    // The next run picks the size up where the last one left it.
    MainWindow window(u""_s, u""_s);
    QCOMPARE(window.size(), QSize(1440, 900));

    // The floor the window may not be dragged below.
    window.resize(200, 100);
    QCOMPARE(window.size(), QSize(1024, 700));

    if (widthBefore.isValid())
        stored.setValue(u"gui/window-width"_s, widthBefore);
    else
        stored.remove(u"gui/window-width"_s);

    if (heightBefore.isValid())
        stored.setValue(u"gui/window-height"_s, heightBefore);
    else
        stored.remove(u"gui/window-height"_s);

    stored.sync();
}

// The view is handed its context properties before its source, and MainWindow's own comment
// carries the reason: the scene binds to them while it builds, so a property set afterwards is
// one the compiled bindings never saw. What that ordering is worth shows up on the log of a
// run and nowhere else -- out of order, the scene says "game is not defined" once per read and
// a line per handler in a Connections element whose target never matched a signal. The window
// still comes up either way, so a run that reads the screen alone sees nothing wrong.
//
// The probe run's log has a second half: the program leaves the event loop and the window
// comes down, which is where the same bindings meet the same objects for the last time. Both
// halves are read here -- the case is about what a whole run says, not about one end of it.
void tst_QMdmmGuiApp::theStartup_reachesTheViewWithoutWarningsFromTheBindings()
{
    // A quiet log is what a run that built nothing leaves behind as much as one that
    // built the scene, so the run is asked to trace its QML imports: QML_IMPORT_TRACE is
    // the engine's own debug channel, and the line naming this program's scene is
    // written while the document's imports are read, which only happens once main.qml
    // was loaded from the resource the program ships. What the rest of the case reads
    // is the log for complaints, with a run that got as far as the view behind them.
    //
    // On Windows this program is a GUI-subsystem executable, and there Qt's handler gives a
    // line to the debugger instead of stderr whenever no console is attached -- which is the
    // shape a process started by another one has. QT_ASSUME_STDERR_HAS_CONSOLE is the override
    // Qt documents for a parent that reads the child's stderr and presents it itself: without
    // it standardError is empty on that platform, the absence checks pass for the wrong
    // reason, and the trace line never arrives. With it the log is read the same way
    // everywhere; macOS is the platform that cannot tell, so the variable is the whole guard
    // for this reading on Windows.
    QProcessEnvironment trace;
    trace.insert(u"QML_IMPORT_TRACE"_s, u"1"_s);
    trace.insert(u"QT_ASSUME_STDERR_HAS_CONSOLE"_s, u"1"_s);
    const RunResult result = runGui({u"--qmdmminternal-probe"_s}, 60000, trace);

    QVERIFY(result.exitStatus == QProcess::NormalExit);
    QCOMPARE(result.exitCode, 0);

    QVERIFY2(result.standardError.contains(u"addLibraryImport: qrc:/qt/qml/QMdmm/Gui/qml/main.qml"_s), qPrintable(result.standardError));

    // The run has to have got as far as the view. Its source is one of this program's own
    // resources, so a URL that does not resolve is a log line of its own -- and a log without
    // warnings then only says that nothing was built.
    QVERIFY2(!result.standardError.contains(u"No such file or directory"_s), qPrintable(result.standardError));

    QVERIFY2(!result.standardError.contains(u"ReferenceError"_s), qPrintable(result.standardError));
    QVERIFY2(!result.standardError.contains(u"no signal of the target matches"_s), qPrintable(result.standardError));

    // The other end of the same log. The scene reads "game" through a context property and
    // the client behind it is a child of the window, so the two are taken down together at
    // the end of the run; children go in the order they were added, and out of order the
    // scene outlived that object and reported every binding it still held as a read of
    // null. MainWindow's destructor carries the reason for the order it uses. Kept here
    // because the order is not readable off the code -- it is one line, and what it does
    // shows up on the log of a run like this one.
    QVERIFY2(!result.standardError.contains(u"TypeError"_s), qPrintable(result.standardError));
}

// A text that names no size of its own is drawn at whatever the application's font says, and the
// startup used to name one there. The texts that left their size out -- a button's label, the
// lines that say what a field is for, the paragraph of the about popup -- came out at that one
// size, larger than the text around them and larger than the boxes they sat in, and nothing on
// screen said which texts those were. The sizes are the bridge's now (see
// QMdmmGameClient::fontSizeBody and fontSizeButton), so what is left to hold is that no element
// goes back to a size nobody named. The scene is read as text here because the shape being
// guarded is a property of the source; the elements themselves only show up on a screen with
// somebody looking at it.
void tst_QMdmmGuiApp::theScene_givesEveryTextItsSize()
{
    const QDir scene(QString::fromLatin1(QMDMMGUI_QML_DIR));
    QStringList files;
    QDirIterator it(scene.absolutePath(), {u"*.qml"_s}, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext())
        files.append(it.next());
    files.sort();

    // The directory comes from the build system rather than from this file, and a scan of nothing
    // reads as a scan that found nothing wrong. The walk reaches into subdirectories as well: a
    // scene file moved under one is still a scene file the scan has to read.
    QVERIFY2(!files.isEmpty(), qPrintable(scene.absolutePath()));

    QStringList problems;
    for (const QString &file : files)
        problems += textsWithoutASize(file);

    QVERIFY2(problems.isEmpty(), qPrintable(problems.join(u'\n')));
}

// Opening a record is the window's own entry rather than a button of the scene -- what it opens is
// not part of a game, and the scene is the game. The dialog behind the entry cannot be driven from
// here (it is modal, and a case that opened one would wait for a user), so what is held is that the
// entry is there: a File menu, and the one action in it.
//
// Driving a record is the other menu, and it is there only while a record is open: a window that is
// showing a game has no playback to stop, step or speed up.
void tst_QMdmmGuiApp::theWindow_offersItsRecordEntry()
{
    MainWindow window(u""_s, u""_s);

    QMenuBar *bar = window.menuBar();
    QVERIFY(bar != nullptr);

    const QList<QAction *> menus = bar->actions();
    QCOMPARE(menus.size(), 2);
    QCOMPARE(menus.at(0)->text(), u"&File"_s);
    QCOMPARE(menus.at(1)->text(), u"&Playback"_s);
    QVERIFY(menus.at(0)->menu() != nullptr);
    QVERIFY(menus.at(1)->menu() != nullptr);

    const QList<QAction *> entries = menus.at(0)->menu()->actions();
    QCOMPARE(entries.size(), 1);
    QCOMPARE(entries.constFirst()->text(), u"Open record..."_s);

    const QList<QAction *> playback = menus.at(1)->menu()->actions();
    QCOMPARE(playback.at(0)->text(), u"Pause"_s);
    QCOMPARE(playback.at(1)->text(), u"Continue"_s);
    QCOMPARE(playback.at(2)->text(), u"Step forward"_s);
    QCOMPARE(playback.at(3)->text(), u"Speed"_s);
    QVERIFY(playback.at(3)->menu() != nullptr);
    QCOMPARE(playback.at(3)->menu()->actions().size(), 3);

    // A window nobody has opened a record in has nothing for those entries to drive.
    QVERIFY(menus.at(0)->isVisible());
    QVERIFY(!menus.at(1)->isVisible());
}

// A record is a game's packets, one per line (see QMdmmNetworking::Client::replay), and the seat it
// was watched from is in its name rather than in its lines (see Client::viewOfRecord). The window
// takes the file and fills the scene with the game it holds, that seat marked as the player's own --
// which is the whole of what "watch a game from one side" means here: one window per record, and no
// switching inside a window.
//
// The scene is not loaded in this target (see the note above the class), so what each window ends
// on is read off the bridge behind it, which is the object the scene binds to.
void tst_QMdmmGuiApp::theWindow_showsTheSeatItsRecordWasWrittenFrom()
{
    const QString seatA = u"Seat A"_s;
    const QString seatB = u"Seat B"_s;

    QTemporaryDir directory;
    QVERIFY(directory.isValid());

    const QByteArray game = recordOfAGame(seatA, seatB);
    const QString recordA = recordPathFor(directory.path(), seatA);
    const QString recordB = recordPathFor(directory.path(), seatB);
    QVERIFY2(writeFile(recordA, game), qPrintable(recordA));
    QVERIFY2(writeFile(recordB, game), qPrintable(recordB));

    // A window over each record of the one game.
    MainWindow firstWindow(u""_s, u""_s);
    MainWindow secondWindow(u""_s, u""_s);

    auto *first = firstWindow.findChild<QMdmmGameClient *>();
    QVERIFY(first != nullptr);
    auto *second = secondWindow.findChild<QMdmmGameClient *>();
    QVERIFY(second != nullptr);

    QVERIFY(first->openRecord(recordA));
    QVERIFY(second->openRecord(recordB));

    // Each window is the seat its own record was written from, and the other seat's card is not the
    // player's own. A reading that took the seat from anywhere but the name would have every window
    // answering the same one.
    QCOMPARE(first->localName(), seatA);
    QCOMPARE(second->localName(), seatB);

    QCOMPARE(first->isYou(seatA), true);
    QCOMPARE(first->isYou(seatB), false);
    QCOMPARE(second->isYou(seatA), false);
    QCOMPARE(second->isYou(seatB), true);

    // A window plays a record rather than showing it all at once (see QMdmmGameClient::openRecord),
    // so where the game ends is reached by handing it the rest of the packets rather than by waiting
    // for a beat to carry each of them in.
    for (QMdmmGameClient *window : {first, second}) {
        window->pauseRecord();
        while (window->stepRecord()) {
        }
    }

    // A window shows the game the record holds: the same seats, the display names the record
    // announced, and the verdict it ends on -- what differs between the windows is which seat is
    // theirs.
    for (QMdmmGameClient *window : {first, second}) {
        QCOMPARE(window->gameState(), u"gameover"_s);
        QCOMPARE(window->players().size(), qsizetype(2));
        QCOMPARE(window->screenName(seatA), u"Alice"_s);
        QCOMPARE(window->screenName(seatB), u"Bob"_s);
    }

    // A file whose name does not say whose view it is leaves the window where it was: there is no
    // seat to show the game from, and a window with no seat marked would read as a game nobody is
    // sitting in.
    const QString nameless = directory.filePath(u"a-game.txt"_s);
    QVERIFY2(writeFile(nameless, game), qPrintable(nameless));
    QVERIFY(!second->openRecord(nameless));
    QVERIFY(second->localName().isEmpty());
    QCOMPARE(second->gameState(), u"start"_s);

    // And a record whose lines are not packets is refused as a whole rather than shown as far as it
    // reads: the room it would leave half-built is not a game.
    const QString damaged = recordPathFor(directory.path(), u"Damaged"_s);
    QVERIFY2(writeFile(damaged, QByteArrayLiteral("this line is not a packet\n")), qPrintable(damaged));
    QVERIFY(!second->openRecord(damaged));
    QVERIFY(second->localName().isEmpty());
    QCOMPARE(second->gameState(), u"start"_s);
}

// A record is played at a beat rather than shown whole (see QMdmmGameClient::openRecord), and the
// playback entries are what a viewer drives that beat with: stop it, go on from where it stopped, or
// move it on by one packet, and how fast it runs. Each of them is held here, the speed on two windows
// playing the same record -- which of the two is over first is a comparison between those two runs,
// not a claim about how fast the machine they ran on is.
void tst_QMdmmGuiApp::theWindow_drivesThePaceOfARecord()
{
    const QString seat = u"Seat A"_s;

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString record = recordPathFor(directory.path(), seat);
    QVERIFY2(writeFile(record, recordOfAGame(seat, u"Seat B"_s)), qPrintable(record));

    MainWindow window(u""_s, u""_s);
    auto *bridge = window.findChild<QMdmmGameClient *>();
    QVERIFY(bridge != nullptr);
    QVERIFY(bridge->openRecord(record));

    // A record is open now, and the entries that drive one are there for it.
    QVERIFY(bridge->recordOpen());
    QMenuBar *bar = window.menuBar();
    QVERIFY(bar != nullptr);
    QVERIFY(bar->actions().at(1)->isVisible());
    QMenu *playback = bar->actions().at(1)->menu();
    QVERIFY(playback != nullptr);

    QAction *pause = entryOf(playback, u"Pause"_s);
    QAction *goOn = entryOf(playback, u"Continue"_s);
    QAction *step = entryOf(playback, u"Step forward"_s);
    QVERIFY(pause != nullptr);
    QVERIFY(goOn != nullptr);
    QVERIFY(step != nullptr);

    // Nothing of the record is in the room yet: the first packet goes in one beat after the record
    // was taken, which is what makes the beat something a viewer can stop.
    QCOMPARE(bridge->players().size(), qsizetype(0));

    pause->trigger();
    QTest::qWait(RecordStoppedForMs);
    QCOMPARE(bridge->players().size(), qsizetype(0));
    QVERIFY(bridge->logicConfiguration().isEmpty());

    // One step, one packet: a record opens with the rules the room hands a joining player, and those
    // land in the configuration rather than in the room.
    step->trigger();
    QVERIFY(!bridge->logicConfiguration().isEmpty());
    QCOMPARE(bridge->players().size(), qsizetype(0));

    // Then the seats as they joined, one each.
    step->trigger();
    QCOMPARE(bridge->players().size(), qsizetype(1));
    QCOMPARE(bridge->localName(), seat);
    step->trigger();
    QCOMPARE(bridge->players().size(), qsizetype(2));

    // Going on from where it stopped plays the rest of the record out, up to the verdict.
    goOn->trigger();
    QTRY_COMPARE_WITH_TIMEOUT(bridge->gameState(), u"gameover"_s, RecordPlaysWithinMs);
    QCOMPARE(bridge->players().size(), qsizetype(2));

    // A step past the last line has nothing to hand over.
    QVERIFY(!bridge->stepRecord());

    // The same game once more, with the chatter a match that went on for a while holds: a beat is
    // per packet, so the difference between two speeds is counted in packets.
    const QString paced = recordPathFor(directory.path(), u"Seat C"_s);
    QVERIFY2(writeFile(paced, recordOfAGame(u"Seat C"_s, u"Seat D"_s, 10)), qPrintable(paced));

    MainWindow slowWindow(u""_s, u""_s);
    MainWindow fastWindow(u""_s, u""_s);
    auto *slow = slowWindow.findChild<QMdmmGameClient *>();
    auto *fast = fastWindow.findChild<QMdmmGameClient *>();
    QVERIFY(slow != nullptr);
    QVERIFY(fast != nullptr);

    QVERIFY(slow->openRecord(paced));
    QVERIFY(fast->openRecord(paced));

    // The speed is asked for before any beat has gone by: the calls here are made one after another,
    // with no event loop running in between, so no packet has been handed over yet.
    QMenu *fastPlayback = fastWindow.menuBar()->actions().at(1)->menu();
    QVERIFY(fastPlayback != nullptr);
    QAction *speed = entryOf(fastPlayback, u"Speed"_s);
    QVERIFY(speed != nullptr);
    QVERIFY(speed->menu() != nullptr);
    QAction *faster = entryOf(speed->menu(), u"4x"_s);
    QVERIFY(faster != nullptr);
    faster->trigger();

    QTRY_COMPARE_WITH_TIMEOUT(fast->gameState(), u"gameover"_s, RecordPlaysWithinMs);
    // A higher speed is not a shorter record: with the fast one played out, the slow one is still in
    // the middle of it.
    QVERIFY(slow->gameState() != u"gameover"_s);

    QTRY_COMPARE_WITH_TIMEOUT(slow->gameState(), u"gameover"_s, RecordPlaysWithinMs);
    QCOMPARE(slow->players().size(), qsizetype(2));
}

// A record written with the instant of each packet is played at it rather than at the beat a record
// without one starts at (see QMdmmNetworking::Client::nextReplayInterval, and openRecord for where
// the pace and the speed are handed over). The game here is one whose packets went over the wire
// inside a single millisecond, so a window reading the record's own pace is done almost as soon as it
// starts while one playing the same game at the beat is still going.
//
// The reading is that comparison between two windows over two records of the same game -- which of
// the two is over first -- rather than a claim about how fast the machine they ran on is, the same
// form the speed half of the pace case above takes.
void tst_QMdmmGuiApp::theWindow_playsARecordAtThePaceItWasWritten()
{
    const QString stampedSeat = u"Seat E"_s;
    const QString bareSeat = u"Seat F"_s;

    QTemporaryDir directory;
    QVERIFY(directory.isValid());

    const QByteArray bare = recordOfAGame(bareSeat, u"Seat G"_s, 10);
    const QString bareRecord = recordPathFor(directory.path(), bareSeat);
    QVERIFY2(writeFile(bareRecord, bare), qPrintable(bareRecord));

    // The same game line for line, with an instant in front of each of them.
    const QString stampedRecord = recordPathFor(directory.path(), stampedSeat);
    QVERIFY2(writeFile(stampedRecord, recordOfAGameWithInstants(recordOfAGame(stampedSeat, u"Seat H"_s, 10), 0)), qPrintable(stampedRecord));

    MainWindow stampedWindow(u""_s, u""_s);
    MainWindow bareWindow(u""_s, u""_s);
    auto *stamped = stampedWindow.findChild<QMdmmGameClient *>();
    auto *bareClient = bareWindow.findChild<QMdmmGameClient *>();
    QVERIFY(stamped != nullptr);
    QVERIFY(bareClient != nullptr);

    QVERIFY(stamped->openRecord(stampedRecord));
    QVERIFY(bareClient->openRecord(bareRecord));

    // Both records are open on the same game; the one whose lines carry instants is over while the
    // one without them is still handing its packets over at the beat.
    QTRY_COMPARE_WITH_TIMEOUT(stamped->gameState(), u"gameover"_s, RecordPlaysWithinMs);
    QVERIFY2(bareClient->gameState() != u"gameover"_s, "the record without instants played out no slower than the one carrying them");
    QCOMPARE(stamped->players().size(), qsizetype(2));

    QTRY_COMPARE_WITH_TIMEOUT(bareClient->gameState(), u"gameover"_s, RecordPlaysWithinMs);
    QCOMPARE(bareClient->players().size(), qsizetype(2));
}

// A record is written while a game is played, and whether it holds the game to its end is where its
// lines stop: the verdict is the last line of a record whose writer saw the game out, while one cut
// short ends on any other packet. QMdmmNetworking::Client::replayEndsWithTheGameOver reads that, and
// the status line a window opens a record on says which of the two it is showing (see
// QMdmmGameClient::openRecord).
//
// What is held here is the status line against that reading rather than the words of either: the
// records are told apart by what the client each window opened them with reads, and the lines have
// to follow it -- two records read the same way open on the same line, and the one read the other
// way opens on a different one.
void tst_QMdmmGuiApp::theWindow_saysWhetherARecordEndedWithTheGame()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());

    const QByteArray endedBytes = recordOfAGame(u"Seat A"_s, u"Seat B"_s);

    // The same game minus its verdict: every packet before it is still a whole line and still
    // replays, so the window opens it as far as it goes.
    const QByteArray stoppedSource = recordOfAGame(u"Seat C"_s, u"Seat D"_s);
    const QByteArray stoppedBytes = stoppedSource.left(stoppedSource.lastIndexOf('\n', stoppedSource.size() - 2) + 1);
    QVERIFY(stoppedBytes.size() < stoppedSource.size());
    QVERIFY(stoppedBytes.endsWith('\n'));

    // Another record that ended, carrying more packets: a window says what the record is, not how
    // many packets went by.
    const QByteArray chatteredBytes = recordOfAGame(u"Seat E"_s, u"Seat F"_s, 2);

    const QString endedPath = recordPathFor(directory.path(), u"Seat A"_s);
    const QString stoppedPath = recordPathFor(directory.path(), u"Seat C"_s);
    const QString chatteredPath = recordPathFor(directory.path(), u"Seat E"_s);
    QVERIFY2(writeFile(endedPath, endedBytes), qPrintable(endedPath));
    QVERIFY2(writeFile(stoppedPath, stoppedBytes), qPrintable(stoppedPath));
    QVERIFY2(writeFile(chatteredPath, chatteredBytes), qPrintable(chatteredPath));

    MainWindow endedWindow(u""_s, u""_s);
    MainWindow stoppedWindow(u""_s, u""_s);
    MainWindow chatteredWindow(u""_s, u""_s);

    auto *endedBridge = endedWindow.findChild<QMdmmGameClient *>();
    auto *stoppedBridge = stoppedWindow.findChild<QMdmmGameClient *>();
    auto *chatteredBridge = chatteredWindow.findChild<QMdmmGameClient *>();
    QVERIFY(endedBridge != nullptr);
    QVERIFY(stoppedBridge != nullptr);
    QVERIFY(chatteredBridge != nullptr);

    QVERIFY(endedBridge->openRecord(endedPath));
    QVERIFY(stoppedBridge->openRecord(stoppedPath));
    QVERIFY(chatteredBridge->openRecord(chatteredPath));

    // The client each window opened its record with: what it reads off the record is what the status
    // line is held against.
    auto *endedClient = endedBridge->findChild<QMdmmNetworking::Client *>();
    auto *stoppedClient = stoppedBridge->findChild<QMdmmNetworking::Client *>();
    auto *chatteredClient = chatteredBridge->findChild<QMdmmNetworking::Client *>();
    QVERIFY(endedClient != nullptr);
    QVERIFY(stoppedClient != nullptr);
    QVERIFY(chatteredClient != nullptr);

    QVERIFY2(endedClient->replayEndsWithTheGameOver(), "a record whose last line is the game over was read as one that stopped before it");
    QVERIFY2(chatteredClient->replayEndsWithTheGameOver(), "a record whose last line is the game over was read as one that stopped before it");
    QVERIFY2(!stoppedClient->replayEndsWithTheGameOver(), "a record without its game over was read as a whole game");

    const QString endedMessage = endedBridge->statusMessage();
    const QString stoppedMessage = stoppedBridge->statusMessage();
    const QString chatteredMessage = chatteredBridge->statusMessage();
    QVERIFY(!endedMessage.isEmpty());
    QVERIFY(!stoppedMessage.isEmpty());
    QCOMPARE(chatteredMessage, endedMessage);
    QVERIFY2(endedMessage != stoppedMessage, "a record that ended and one that stopped before it opened on the same status line");
}

QTEST_MAIN(tst_QMdmmGuiApp)

#include "tst_qmdmmguiapp.moc"

// NOLINTEND
