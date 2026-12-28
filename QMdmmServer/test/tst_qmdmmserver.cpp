// SPDX-License-Identifier: AGPL-3.0-or-later

#include <QMdmmGlobal>
#include <QMdmmRoom>

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaEnum>
#include <QNetworkInterface>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSet>
#include <QSettings>
#include <QString>
#include <QStringList>
#include <QTcpServer>
#include <QTemporaryDir>
#include <QTest>

#include <array>
#include <cstdint>
#include <optional>

#ifdef Q_OS_UNIX
#include <arpa/inet.h>
#include <cerrno>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

// NOLINTBEGIN
// Exempt from clang-tidy by policy; see AGENTS.md.

using namespace Qt::StringLiterals;

namespace {

// Everything a user sees after running the executable once.
struct RunResult
{
    QProcess::ExitStatus exitStatus = QProcess::CrashExit;
    int exitCode = -1;
    QString standardOutput;
    QString standardError;
};

// The per-user configuration file, at the exact path doc/getting-started.md names. It goes under
// the home a run resolves, so a case hands this the same home it handed the run.
QString perUserConfigurationFile(const QString &home)
{
    return QDir(home).absoluteFilePath(u".QMdmm/Fsu0413.me/QMdmm.ini"_s);
}

// A copy of the current environment with HOME pointed at @p home.
QProcessEnvironment environmentWithHome(const QString &home)
{
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    environment.insert(u"HOME"_s, home);
    return environment;
}

// The home a case that watches the per-user file is to run against, or an empty string when there
// is none to be had here.
//
// A case that watches that file has to write where the run it starts will read. Off CI it does that
// under a home of its own: HOME is pointed at @p scratch, so what the case writes is its own and
// the configuration the machine holds is never touched. On CI there is nothing to protect -- the
// machine is thrown away after the run -- and the cases run against the home the machine already
// has instead, which is the same home the runs started there resolve.
//
// That last part is what the platform whose home does not follow the environment leaves out:
// Windows reads the home off the process token, so the file a run reaches there is the machine's
// own whichever home it was handed. A case with nothing to write under but the user's own file
// comes back empty, and the case that asked skips rather than reach into a configuration someone
// is using.
//
// A case that writes there puts its writing back on the way out (PerUserFileRestore). On CI that is
// not politeness: the file belongs to the machine and the tests that run after this one read it too.
QString perUserCaseHome(QTemporaryDir &scratch)
{
    if (qEnvironmentVariableIsSet("CI"))
        return QDir::homePath();

#ifdef Q_OS_WIN
    Q_UNUSED(scratch)
    return {};
#else
    if (!scratch.isValid())
        return {};
    return scratch.path();
#endif
}

// The environment a per-user case hands the run it starts. On CI the run is meant to reach the
// machine's own home, which is where it already looks, so nothing is pointed anywhere. Off CI the
// home is the case's own and has to be handed over.
QProcessEnvironment perUserCaseEnvironment(const QString &home)
{
    if (qEnvironmentVariableIsSet("CI"))
        return QProcessEnvironment::systemEnvironment();
    return environmentWithHome(home);
}

// The per-user file under the home a case was handed, put back the way the case found it when this
// goes out of scope.
//
// On CI that file is not the case's own: it is the machine's, and more than the run the case starts
// reads it -- tst_qmdmmgui6 starts a real server later in the same ctest run, and that server
// resolves its logic configuration from this very file. So a case that writes there has to take its
// writing back out, or it decides what the GUI reads. It did: the [logic] section the case below
// plants was still in the file when the GUI ran, and its readings came out as the planted values --
// a maximum-maxhp of 10 where that case expected the default 20, and an upgrade list built from it
// with one offer missing. Every Build & test entry in that run went down with it, none of them near
// this file.
//
// Off CI the home is one of the case's own and nothing else can reach the file, but the same guard
// is used there rather than a second shape.
class PerUserFileRestore
{
public:
    explicit PerUserFileRestore(const QString &home)
        : m_path(perUserConfigurationFile(home))
    {
        QFile file(m_path);
        m_existed = file.exists();
        if (m_existed && file.open(QIODevice::ReadOnly))
            m_contents = file.readAll();
    }

    ~PerUserFileRestore()
    {
        if (!m_existed) {
            QFile::remove(m_path);
            return;
        }

        QFile file(m_path);
        if (file.open(QIODevice::WriteOnly | QIODevice::Truncate))
            file.write(m_contents);
    }

private:
    const QString m_path;
    bool m_existed = false;
    QByteArray m_contents;
};

// What the server executable is given to start, in milliseconds. A case that starts the run
// waits here for it to come up before it drives it; the wait covers that start. Readings: the
// cases that start a run take 0.12 s to 5.2 s here; the runner suite line is 6.20 s on
// ubuntu-latest Release up to 13.12 s on windows-latest Debug (run 51404444314), so a minute
// covers that whole line.
constexpr int serverStartWithinMs = 60000;

// Runs the executable under test with @p arguments and collects what it printed.
// @p environment replaces the process environment when a case has to steer where the
// run reads and writes.
//
// The runs made here all finish on their own, though not all of them cleanly:
// --help and --show-current-configuration print and exit, -c and -C save and exit
// with the save's own status, and everything the configuration code rejects -- a value
// out of range, a value that cannot be parsed, an option pair that cannot both be
// meant -- goes through configError(), which writes the reason to stderr and exits 3.
// A run that does get past the configuration reaches the server itself, and a server
// that cannot bind a transport it was asked for is refused in that same shape: the
// reason on stderr and status 3. Either way it ends on its own, so a run that outlives
// the timeout means the executable stopped exiting where it is expected to -- the
// helper kills it and fails rather than reporting a half-collected result.
RunResult runServer(const QStringList &arguments, int timeoutMs = 60000, const QProcessEnvironment &environment = QProcessEnvironment::systemEnvironment())
{
    QProcess process;
    process.setProcessEnvironment(environment);
    process.start(QString::fromLatin1(QMDMMSERVER_EXECUTABLE), arguments);

    if (!process.waitForStarted(timeoutMs))
        qFatal("the executable under test did not start");

    if (!process.waitForFinished(timeoutMs)) {
        process.kill();
        process.waitForFinished();
        qFatal("the executable under test did not exit; it probably started listening");
    }

    RunResult result;
    result.exitStatus = process.exitStatus();
    result.exitCode = process.exitCode();
    result.standardOutput = QString::fromLocal8Bit(process.readAllStandardOutput());
    result.standardError = QString::fromLocal8Bit(process.readAllStandardError());
    return result;
}

// The names of the log files the runs opened under @p directory -- each is named after the
// moment it was opened at, so a name a case did not see before the run it started belongs to
// that run. A directory no run has reached yet answers with none.
QSet<QString> logFileNames(const QString &directory)
{
    QSet<QString> names;
    const QStringList entries = QDir(directory).entryList({u"QMdmmServer-*"_s}, QDir::Files);
    for (const QString &entry : entries)
        names.insert(entry);
    return names;
}

// Every letter a short option can be spelled with. The free-slot table in config.cpp is a subset
// of it, so this is what the table has to account for.
QString shortOptionAlphabet()
{
    return u"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"_s;
}

// @p letters as one stable string, for a failure message that names what drifted.
QString sortedLetters(const QSet<QChar> &letters)
{
    QStringList list;
    list.reserve(letters.size());
    for (const QChar letter : letters)
        list.append(QString(letter));
    list.sort();
    return list.join(u", "_s);
}

// @p words as one stable string, for a failure message that names what drifted.
QString sortedWords(QSet<QString> words)
{
    QStringList list(words.constBegin(), words.constEnd());
    list.sort();
    return list.join(u", "_s);
}

// The keys one section of a stored configuration file holds: the words before the '=' on the lines
// that follow that section's header, up to the next header.
//
// The line endings are the platform's rather than this reader's subject, and the two platforms do
// not agree on them -- a run on Windows writes a carriage return in front of every newline, so a
// line read by splitting on '\n' carries one at its end and is equal to neither a header nor a key
// until it is taken off. The split therefore takes the ending apart at the same time, and the case
// below reads the same file with both endings so that the difference is a reading on either
// platform instead of a red entry on one of them.
QSet<QString> storedSectionKeys(const QString &contents, const QString &header)
{
    static const QRegularExpression lineEnding(u"\\r?\\n"_s);

    QSet<QString> keys;
    bool inSection = false;
    const QStringList lines = contents.split(lineEnding);
    for (const QString &line : lines) {
        if (line.startsWith(u'[')) {
            inSection = line == header;
            continue;
        }
        if (!inSection)
            continue;
        const int equals = line.indexOf(u'=');
        if (equals > 0)
            keys.insert(line.left(equals));
    }
    return keys;
}

// The sections of the server's page that list the start-up settings of ServerConfiguration, and
// nothing besides: every row in them is one of that class's keys. `### Game rules` lists settings
// as well, but of another class -- its options are LogicConfiguration's, stored in the `[logic]`
// group -- so it is read into a set of its own rather than into this one, and held against that
// class's keys instead (see `rulesSection` below). The page's remaining sections are left out, and
// not for one reason. `### Stopping` carries no option at all: it is prose about how a run ends
// and which status it ends with. The others carry options that are not settings -- help and
// version, the preset, saving and printing a configuration, the log level, the last of them being
// the one the page itself calls the option with no stored key. A reading of the whole page would
// therefore have to subtract a list of exceptions rather than compare two sets.
const std::array<const char *, 3> settingsSections {{
    "Network transports",
    "Control plane",
    "Room, connections and timeouts",
}};

// The one section of that page which lists settings of LogicConfiguration, and the one section read
// as a table rather than as rows of its own. What a row looks like is why the shapes are read
// apart: a row here opens with a bar and carries a short option, both long spellings of an
// attribute and its value range in the first cell, where a row of the settings sections above opens
// with "- `" and names one option. A reading built on the bullet shape therefore saw none of these
// keys at all -- the page held rows for them and nothing held those rows to anything.
//
// The tables under this heading are not read each other's way: the one headed by `Option` spells an
// option in every row, the one the sentence about `-R` introduces, headed by `Value`, spells a
// rounding and no option at all. Each is read here into a list of its own and held against the
// enumeration it belongs to -- a table of names is a claim about the code whichever list it lands
// in. A further table put under this heading joins whichever reading its first cell fits, so these
// sentences stay true of the columns they name rather than of how many tables the page holds.
constexpr const char *rulesSection = "Game rules";

// The long options @p text names, in the order they appear. A row spells each long name inside
// backticks, so the reading takes the name out of those and stops there: a value list or a range
// inside the same ticks is not part of the name.
QStringList longOptionsOf(const QString &text)
{
    static const QRegularExpression longOption(u"`--([A-Za-z0-9-]+)(?:[^`]*)`"_s);

    QStringList ret;
    QRegularExpressionMatchIterator matches = longOption.globalMatch(text);
    while (matches.hasNext())
        ret.append(matches.next().captured(1));
    return ret;
}

// The rounding a row of the table the `-R` sentence introduces names, or a null string where that
// cell names something else. The whole cell is anchored rather than searched: a row of the option
// table spells its option list in the first cell where a row of this one spells a single word, so a
// cell that carries anything besides that one word belongs among the options.
QString valueNameIn(const QString &cell)
{
    static const QRegularExpression singleWord(u"^`([A-Za-z0-9]+)`$"_s);

    return singleWord.match(cell.trimmed()).captured(1);
}

// What the rows of those sections spell: one entry per row, in file order, and the headings they
// were read under. The headings are part of the reading because a page whose sections were renamed
// would otherwise come back as "the page documents nothing" -- indistinguishable, from the rows
// alone, from a page that lost a row. The rules' section is read on the same terms and kept apart:
// one entry per long spelling the option table carries, in file order, one entry per name the
// rounding table offers, and the heading both were read under.
//
// `everyOptions` is the whole of the program's section rather than those places in it: every row
// under every heading, in file order, whether the row documents a stored setting, a rule or an
// option that is neither -- the help pair, the preset, the ones that save or print a configuration,
// the log level. Those last ones are what the other readings leave out, and leaving them out was
// the point of reading sections at all, so a case that wants the lot reads it from here.
struct DocumentedSettings
{
    QStringList options;
    QSet<QString> sections;
    QStringList ruleOptions;
    QStringList ruleValues;
    QSet<QString> ruleSections;
    QStringList everyOptions;
};

DocumentedSettings documentedSettings(const QString &page)
{
    DocumentedSettings ret;
    bool inServer = false;
    bool inSettings = false;
    bool inRules = false;
    const QStringList lines = page.split(u'\n');
    for (const QString &line : lines) {
        if (line.startsWith(u"## ")) {
            inServer = line.trimmed() == u"## QMdmmServer"_s;
            inSettings = false;
            inRules = false;
            continue;
        }
        if (!inServer)
            continue;
        if (line.startsWith(u"### ")) {
            const QString heading = line.mid(4).trimmed();
            inSettings = false;
            inRules = heading == QString::fromLatin1(rulesSection);
            if (inRules) {
                ret.ruleSections.insert(heading);
                continue;
            }
            for (const char *section : settingsSections) {
                if (heading == QString::fromLatin1(section)) {
                    inSettings = true;
                    ret.sections.insert(heading);
                }
            }
            continue;
        }

        // The rules' tables: the option or the value is the first cell and nothing after the bar
        // that closes it says anything about which one the row is about. The bar-opening check is
        // what separates a row from the prose around the tables; the heading rows and
        // the separator lines are read along with the rows, and neither spells anything -- the
        // headings have no backticked word in that cell, the separators do not open with a bar and a
        // space.
        //
        // Every other section offers its options as one bullet per option, and a row is a row
        // whichever subsection it sits under, so what both shapes spell is collected once here and
        // handed to whichever reading asked for it.
        QStringList rowOptions;
        if (line.startsWith(u"- `")) {
            // A row spells its option list first and its description after a spaced double dash, so
            // the reading stops where the description starts: the description names options of its
            // own -- "--timeout + 60" in the timeout row, "--players=4" in the shorthand row -- that
            // are not what that row documents.
            const qsizetype separator = line.indexOf(u" -- "_s);
            rowOptions = longOptionsOf(separator < 0 ? line : line.left(separator));
            if (inSettings)
                ret.options += rowOptions;
        } else if (inRules && line.startsWith(u"| ")) {
            const qsizetype cellEnd = line.indexOf(u'|', 1);
            if (cellEnd < 0)
                continue;
            const QString firstCell = line.mid(1, cellEnd - 1);
            // The rounding table under this heading names a value in every row and an option in
            // none, so a first cell that holds one backticked word and nothing else belongs to it.
            // A value is not an option and does not go on to the option reading: it is the name of
            // a setting's value, and what holds it is the enumeration behind that setting.
            const QString value = valueNameIn(firstCell);
            if (!value.isNull()) {
                ret.ruleValues.append(value);
                continue;
            }
            rowOptions = longOptionsOf(firstCell);
            ret.ruleOptions += rowOptions;
        } else {
            continue;
        }

        ret.everyOptions += rowOptions;
    }
    return ret;
}

// The long names config.cpp hands the option parser, in file order: what a run actually accepts on
// its command line.
//
// Every other copy of that list is written by hand as well -- the usage text the parser prints, the
// page a reader goes by, the table of stored keys -- and the registrations are the copy the program
// obeys, so this is the one a reading of the others has to be held to. A one-character name is a
// short form -- the digits a room size is spelled with are short forms too -- so only the longer
// ones come back.
QStringList registeredLongOptions(const QString &source)
{
    static const QRegularExpression registration(u"QCommandLineOption\\(QStringList \\{([^}]*)\\}"_s);
    static const QRegularExpression name(u"u\"([^\"]+)\"_s"_s);

    QStringList ret;
    QRegularExpressionMatchIterator registered = registration.globalMatch(source);
    while (registered.hasNext()) {
        const QString names = registered.next().captured(1);
        QRegularExpressionMatchIterator spelled = name.globalMatch(names);
        while (spelled.hasNext()) {
            const QString option = spelled.next().captured(1);
            if (option.size() > 1)
                ret.append(option);
        }
    }
    return ret;
}

// The usage text config.cpp prints, as the raw string literal it is written as: everything between
// the delimiter that opens it and the one that closes it.
//
// This is the copy of the option list a user reads before a run, and it is one of the hand-written
// copies of that list -- the registrations, the stored keys, the page, and this. The readings
// beside this one reach the others; the usage text had no reader at all, so a row it drops or a
// registration nobody printed went unnoticed by every case here while the program told a reader it
// took an option it turns down, or the other way round.
QString usageTextOf(const QString &source)
{
    static const QRegularExpression literal(u"uR\"help\\((.*?)\\)help\"_s"_s, QRegularExpression::DotMatchesEverythingOption);

    return literal.match(source).captured(1);
}

// The rows of the usage text, in file order: the lines that set an option list down at the left
// margin of the list -- two spaces, then the dash that opens the first name on the row.
//
// That indentation is the one thing this reading knows about a row, and so the one thing a row has
// to get wrong to fall out of it. `rowsThatOpenWithAFlag()` counts what it leaves behind.
QStringList usageRows(const QString &usage)
{
    QStringList ret;
    const QStringList lines = usage.split(u'\n');
    for (const QString &line : lines) {
        if (line.startsWith(u"  -"_s))
            ret.append(line);
    }
    return ret;
}

// The long names the usage text offers a run, in file order: the option list of each row, and
// nothing of the description that follows it.
//
// A row spells its names at the left margin and then a run of spaces before its description, so the
// reading stops at that run. Descriptions name options of their own -- the shorthand row sends a
// reader to `--players`, the closing prose to `--slash` and `--maximum-slash` -- and those are not
// what their row offers. A wrapped description continues far enough in that the row shape above
// does not see it, so the names it spells stay with the row above rather than becoming rows.
QStringList usageLongOptions(const QStringList &rows)
{
    static const QRegularExpression longOption(u"--([A-Za-z0-9-]+)"_s);

    QStringList ret;
    for (const QString &line : rows) {
        const qsizetype description = line.indexOf(u"  "_s, 3);
        const QString names = description < 0 ? line : line.left(description);
        QRegularExpressionMatchIterator spelled = longOption.globalMatch(names);
        while (spelled.hasNext())
            ret.append(spelled.next().captured(1));
    }
    return ret;
}

// The lines of the usage text that open with a flag, at whatever indentation: the rows it writes,
// counted without the one shape `usageRows()` knows.
//
// A row indented by anything but those two spaces is a row no longer -- it leaves the rows above,
// and the names on it leave the set the case below compares. That set would then report such an
// option as one registered and never printed, which is a different fault from a row the reading
// could not see; the counts are asked apart, before the set, so that the message names the shape.
//
// A bullet is not one of these: it sets its text off with a space after the dash, where a flag puts
// the name it opens. A description carried onto a line of its own does not open with a flag either;
// one that did would be counted here, which is why the case prints both numbers rather than
// comparing them silently.
qsizetype rowsThatOpenWithAFlag(const QString &usage)
{
    qsizetype ret = 0;
    const QStringList lines = usage.split(u'\n');
    for (const QString &line : lines) {
        const QString trimmed = line.trimmed();
        if (trimmed.startsWith(u'-') && trimmed.size() > 1 && trimmed.at(1) != u' ')
            ++ret;
    }
    return ret;
}

// The level names a program's own help text writes out, in file order: the rows of the "One of:"
// block that follows its --log-level line, each row's name being the word it opens with.
//
// That block is written by hand -- the parser takes the reflected levels (the case below asks it
// for each), so a name added there and not here is one the program takes while its own help text
// says it does not.
QStringList levelNamesInTheUsageText(const QString &source)
{
    static const QRegularExpression option(uR"option(--log-level <level>)option"_s);
    static const QRegularExpression oneOf(uR"oneOf(One of:)oneOf"_s);
    static const QRegularExpression row(uR"row(^ {2,}([A-Za-z]+) {2,}\S.*$)row"_s);

    const qsizetype optionAt = source.indexOf(option);
    if (optionAt < 0)
        return {};

    const qsizetype oneOfAt = source.indexOf(oneOf, optionAt);
    if (oneOfAt < 0)
        return {};

    // The first line is the one "One of:" closes; the rows run from the line after it until one
    // that is not shaped like them, which is the prose that follows the block.
    const QStringList lines = source.mid(oneOfAt).split(u'\n');
    QStringList ret;
    for (qsizetype i = 1; i < lines.size(); ++i) {
        const QRegularExpressionMatch match = row.match(lines.at(i));
        if (!match.hasMatch())
            break;
        ret.append(match.captured(1));
    }
    return ret;
}

// The level names the command-line page lists, one list per section that documents the option: the
// page carries a section per console front end, and each repeats the names in its own prose.
QList<QStringList> levelNamesInThePage(const QString &page)
{
    static const QRegularExpression listed(uR"listed(the values are(.*?):)listed"_s, QRegularExpression::DotMatchesEverythingOption);
    static const QRegularExpression name(uR"name(`([A-Za-z]+)`)name"_s);

    QList<QStringList> ret;
    QRegularExpressionMatchIterator blocks = listed.globalMatch(page);
    while (blocks.hasNext()) {
        QStringList names;
        QRegularExpressionMatchIterator spelled = name.globalMatch(blocks.next().captured(1));
        while (spelled.hasNext())
            names.append(spelled.next().captured(1));
        ret.append(names);
    }
    return ret;
}

// What the programs under the tree root say about the option in their own sources: the files whose
// help text carries it, and the files that could not be read at all. The unreadable ones are kept
// apart because a file the reading never opened would leave the carrying list short with nothing to
// show for it -- the case below would compare a short set and go green on it.
struct ProgramSources
{
    QStringList carryingTheOption;
    QStringList unreadable;
};

// The source files under a module's src/ that carry the option in their help text, in tree order:
// module directory, then file. Found rather than listed, because the set of programs carrying the
// option is a fact about the tree -- a program that writes the option into its own help text after
// this was written is one the case below has to read, and a list in its body would know nothing
// about it. It is the same reading the page side of that case takes of its own sections.
//
// The option is looked for with its value name rather than by its bare name: QMdmmCore's debug
// source names the option in a doxygen comment of its own, and that file is the table's home
// rather than another help text.
ProgramSources programSourcesWhoseHelpCarriesTheLogLevelOption(const QString &root)
{
    static const QString option = u"--log-level <level>"_s;

    ProgramSources ret;
    const QDir tree(root);
    const QStringList modules = tree.entryList({u"QMdmm*"_s}, QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (const QString &module : modules) {
        const QDir sources(tree.filePath(module + u"/src"_s));
        if (!sources.exists())
            continue;

        const QStringList files = sources.entryList({u"*.cpp"_s}, QDir::Files, QDir::Name);
        for (const QString &file : files) {
            const QString path = module + u"/src/"_s + file;
            QFile source(sources.filePath(file));
            if (!source.open(QIODevice::ReadOnly)) {
                ret.unreadable.append(path);
                continue;
            }

            if (QString::fromLocal8Bit(source.readAll()).contains(option))
                ret.carryingTheOption.append(path);
        }
    }
    return ret;
}

// The stored face of ServerConfiguration: one row per key, naming the property the run prints, the
// key the configuration file holds and a value that differs from the default so that a reading
// says which source won. A value is spelled twice because the two faces spell it differently -- the
// file holds a bare word, the printed JSON holds a quoted string where the property is one.
//
// The rows are the subject of cases that pull in opposite directions: each row is walked by
// `storedKeys_reachThePrintedConfiguration` (a row whose key the program does not read leaves the
// printed value at its default, and that case goes red), and the set of rows is held against the
// properties the header declares, the keys a save writes and the rows the page devotes to them by
// `declaredConfigurationKeys_areTheStoredOnes`, `savedConfiguration_carriesEveryStoredKey` and
// `documentedConfigurationKeys_areTheStoredOnes` (a property with no row, a saved key with no row,
// or a documented setting with no key, makes a set differ and a case go red). A key
// an operator has no business tuning cannot simply be left off this table either: the two sets are
// held equal with nothing subtracted on either side, so such a key means teaching these cases an
// exception in the same commit -- which is what the doxygen on ServerConfiguration says, too.
//
// The page lists settings of another class as well, the rules' own keys under `### Game rules`.
// Those stay out of this table and out of the comparisons above -- they are
// LogicConfiguration's keys, not this class's -- and what holds them instead is their own table and
// their own reading of the page (see `storedLogicKeys` and `rulesSection`).
struct StoredServerKey
{
    const char *property;
    const char *key;
    const char *value;
    const char *json;
};

const std::array<StoredServerKey, 13> &storedServerKeys()
{
    // clang-format off
    static const std::array<StoredServerKey, 13> rows {{
        {.property = "tcpEnabled",         .key = "tcp",                 .value = "false",          .json = "false"},
        {.property = "tcpPort",            .key = "tcp-port",            .value = "7001",           .json = "7001"},
        {.property = "localEnabled",       .key = "local",               .value = "false",          .json = "false"},
        {.property = "localSocketName",    .key = "local-name",          .value = "gate-local",     .json = "\"gate-local\""},
        {.property = "websocketEnabled",   .key = "websocket",           .value = "false",          .json = "false"},
        {.property = "websocketName",      .key = "websocket-name",      .value = "gate-websocket", .json = "\"gate-websocket\""},
        {.property = "websocketPort",      .key = "websocket-port",      .value = "7002",           .json = "7002"},
        {.property = "controlPort",        .key = "control-port",        .value = "7003",           .json = "7003"},
        {.property = "playerNumPerRoom",   .key = "players",             .value = "4",              .json = "4"},
        {.property = "requestTimeout",     .key = "timeout",             .value = "30",             .json = "30"},
        {.property = "maximumPacketSize",  .key = "maximum-packet-size", .value = "2048",           .json = "2048"},
        {.property = "signInTimeout",      .key = "sign-in-timeout",     .value = "30",             .json = "30"},
        {.property = "maximumRooms",       .key = "maximum-rooms",       .value = "2",              .json = "2"},
    }};
    // clang-format on
    return rows;
}

// The stored face of LogicConfiguration: the key a configuration file holds each rule under, in
// the `[logic]` group, and, where an option has one, the second long spelling it answers to. The
// spellings differ because the game was renamed around the settings rather than the other way
// round -- the rules speak of slashing and kicking, the code of a knife and a horse -- and both
// are what the page documents, so a spelling is a column here and the stored key stays one key.
//
// This table is held by `savedRules_carryEveryLogicKey` (the keys a run writes, which is the same
// list the case above reads out of `[server]` for the other class) and
// `documentedRuleKeys_areTheStoredOnes` (the rows the page devotes to them). Neither direction
// subtracts anything on its side, so a rule added to the class has to arrive with its key and its
// row in the same commit, and a row added to the page with no rule behind it goes red the other
// way.
struct StoredLogicKey
{
    const char *key;
    const char *alsoSpelled; // nullptr where the option has one spelling
};

const std::array<StoredLogicKey, 11> &storedLogicKeys()
{
    // clang-format off
    static const std::array<StoredLogicKey, 11> rows {{
        {.key = "slash",                        .alsoSpelled = "knife"},
        {.key = "maximum-slash",                .alsoSpelled = "maximum-knife"},
        {.key = "kick",                         .alsoSpelled = "horse"},
        {.key = "maximum-kick",                 .alsoSpelled = "maximum-horse"},
        {.key = "maxhp",                        .alsoSpelled = nullptr},
        {.key = "maximum-maxhp",                .alsoSpelled = nullptr},
        {.key = "punish-hp-modifier",           .alsoSpelled = nullptr},
        {.key = "punish-hp-round-strategy",     .alsoSpelled = nullptr},
        {.key = "zero-hp-as-dead",              .alsoSpelled = nullptr},
        {.key = "enable-let-move",              .alsoSpelled = nullptr},
        {.key = "can-buy-only-in-initial-city", .alsoSpelled = nullptr},
    }};
    // clang-format on
    return rows;
}

// A port on the loopback address that this machine is not using, taken by listening on it and
// handed straight back. A case that needs the run to open a port of its own cannot pick one out of
// the air -- another process may hold it -- so it asks the kernel and then lets it go.
std::uint16_t freePort()
{
    QTcpServer reservation;
    if (!reservation.listen(QHostAddress::Any, 0))
        qFatal("this case could not reserve a port of its own");

    const std::uint16_t port = reservation.serverPort();
    reservation.close();
    return port;
}

// What one connect attempt to the control plane may take, in milliseconds, and what one read of
// its answer may take. The attempt is a loopback handshake against a listener the run has
// already been given time to open: a refused attempt comes back at once, and the retry loop
// around it is bounded at 10 s. The read sits in a loop bounded at 10 s of its own.
//
// Readings: on the machine this was written on the cases that ask the plane take about 0.14 s
// to 0.15 s (onlyStatusOverGet_getsTheSnapshot), 5.2 s for
// controlConnectionThatSaysNothing_isClosed (most of that the run's own silence deadline being
// watched), and 0.15 s for controlPlaneIsOnlyReachableOnLoopback. No per-case runner figure is
// published; the runner suite line is 6.20 s on ubuntu-latest Release up to 13.12 s on
// windows-latest Debug (run 51404444314), so a thousand milliseconds per attempt is many times
// the local cost.
constexpr int controlPlaneConnectWithinMs = 1000;

// The wait for the answer bytes of one read once the connection is made; the loop around it
// bounds the whole exchange at 10 s. The readings above apply.
constexpr int controlPlaneAnswerWithinMs = 1000;

// One HTTP/1.0 exchange with the control plane, tried again while the run has not reached its
// listener yet. A run that is not there yet and a run that is there but says nothing are both
// silent from here, so what the wait is made of is the answer: it is the reading that says the run
// was listening, rather than the connect that carried the request.
//
// A connect on its own would not say that. Qt reports a successful connection to a port with no
// listener on this machine as one that was made -- a ConnectedState with a peer port of 0 and no
// peer address, measured on macOS 27 with Qt 6.12 -- so a wait built on it ends the moment it
// starts, on a run that has still to call listen(). The peer is read instead: an attempt that ends
// with the port as its peer is one the run took, and an attempt to nothing is one it did not.
//
// The bound is 10 s, the same wait the stop-signal case gives the run to reach its listener, and
// the pauses between attempts are what it is made of -- an attempt to nothing comes back at once.
// @p process is watched as well: a run that is refused outright exits instead of listening, and
// the wait then ends with the reason it printed. Which of the two shapes a failure had -- nothing
// listening, or a listener that answered nothing -- and the run's own last words, are left in
// @p diagnosis. Why no answer came back is not: the socket's reason is the same refusal or close
// for both shapes, and the shapes are the ones a reader can act on.
QByteArray askControlPlane(QProcess &process, std::uint16_t port, const QByteArray &request, QString *diagnosis)
{
    QElapsedTimer timer;
    timer.start();

    bool reached = false;
    while (timer.elapsed() < 10000) {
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

            // The plane keeps the connection for exactly one answer, so the end of the stream is
            // what says the answer is complete; the bound inside is there so that a run which holds
            // the connection open comes back as this case failing rather than as one that never
            // finishes.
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

    *diagnosis = reached ? u"the control plane answered nothing on 127.0.0.1:%1"_s.arg(port) : u"the run never listened on 127.0.0.1:%1"_s.arg(port);
    return {};
}

// What stopRun() waits after asking a run to stop, in milliseconds. The request is a signal
// whose handler makes the run close its listeners and exit a tick later; a run that outlasts the
// wait is killed on the next line. This is a fallback for a run that has stopped stopping rather
// than a reading of a machine, so the wait owes no runner reading; the cases that stop a run
// take about 0.12 s here (stopSignal_closesTheListenersAndExitsZero).
constexpr int stopGraceWithinMs = 15000;

// Asks a run of the executable under test to stop, and does not come back while it is still
// there.
//
// The run is asked first, rather than killed outright, so that one whose log is buffered writes
// it out before it goes. What asks it is a stop signal, and that request is POSIX's alone -- the
// handler is installed there only (see the stop-signal case) -- so elsewhere the run is killed,
// the same split the networking suite's corpus case takes. Qt's terminate() would not have moved
// a console run there in any case: it posts WM_CLOSE to the run's top-level windows and to its
// main thread, and a console run has neither a window to close nor a message loop to read the
// request from, so the run would have gone on until the wait behind it ran out.
//
// Either way the wait is bounded well under the 60 s these cases are bounded at, so that a run
// which outlasts it -- one that no longer exits where the case expects it to -- is killed here
// rather than leaving the suite to hang on it.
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

class tst_QMdmmServer : public QObject
{
    Q_OBJECT

private slots:
    void help_printsTheUsageAndExitsZero();
    void freeShortOptions_areTheOnesNoOptionClaims();
    void documentedOptions_areTheRegisteredOnes();
    void logLevelNames_areTheOnesEveryHandWrittenCopyNames();
    void savingToBothInstances_isRejected();
    void savingPerUserConfiguration_writesTheFileUnderHome();
    void savingPerUserConfiguration_reportsASaveThatCannotReachItsHome();
    void v1Presets_reachThePrintedConfiguration();
    void v1Presets_outrankAStoredLogicSection_data();
    void v1Presets_outrankAStoredLogicSection();
    void storedKeys_reachThePrintedConfiguration_data();
    void storedKeys_reachThePrintedConfiguration();
    void declaredConfigurationKeys_areTheStoredOnes();
    void documentedConfigurationKeys_areTheStoredOnes();
    void savedConfiguration_carriesEveryStoredKey();
    void savedRules_carryEveryLogicKey();
    void documentedRuleKeys_areTheStoredOnes();
    void documentedRoundings_areTheEnumOnes();
    void outOfRangeValue_isRejected();
    void crossedPairs_areRejected_data();
    void crossedPairs_areRejected();
    void unknownPunishHpRoundStrategy_isRejected();
    void punishHpRoundStrategySpellings_reachThePrintedConfiguration_data();
    void punishHpRoundStrategySpellings_reachThePrintedConfiguration();
    void unknownArgument_isRejected();
    void unparsableOptionValue_isRejected_data();
    void unparsableOptionValue_isRejected();
    void twoPlayerShorthands_areRejected_data();
    void twoPlayerShorthands_areRejected();
    void playerShorthandWithPlayersOption_isRejected();
    void roomSizeBelowTwo_isRejected();
    void timeoutBelowFloor_isRejected();
    void punishHpModifierBelowFloor_isRejected();
    void switchValues_reachThePrintedConfiguration_data();
    void switchValues_reachThePrintedConfiguration();
    void logLevel_isAcceptedButNotPartOfTheConfiguration();
    void logLevel_decidesHowMuchOfTheLogTheTerminalIsTold();
    void portThatIsAlreadyTaken_makesTheRunGiveUp();
    void stopSignal_closesTheListenersAndExitsZero();
    void onlyStatusOverGet_getsTheSnapshot_data();
    void onlyStatusOverGet_getsTheSnapshot();
    void controlConnectionThatSaysNothing_isClosed();
    void controlPlaneIsOnlyReachableOnLoopback();
};

// --help is the first option a user reaches for, and it is the only one that
// exits 0 on purpose: it prints to stdout and leaves, without going through the
// error path the rejected values take.
void tst_QMdmmServer::help_printsTheUsageAndExitsZero()
{
    const RunResult result = runServer({u"--help"_s});

    QVERIFY(result.exitStatus == QProcess::NormalExit);
    QCOMPARE(result.exitCode, 0);

    QVERIFY(result.standardOutput.contains(u"Usage: QMdmmServer [options]"_s));
    // The usage text is the point of the option, so check that it carries the
    // options too rather than stopping after the first line.
    QVERIFY(result.standardOutput.contains(u"--save-configuration"_s));
    QVERIFY(result.standardOutput.contains(u"--log-level"_s));
}

// config.cpp keeps the letters that are still free in a table above its option list -- a lookup
// table for whoever adds the next option, so that nobody has to walk the usage text looking for a
// slot. Nothing keeps it honest but a reader's attention: register an option and forget the
// table, and the next reader takes a letter that is already spent. This case is that attention
// written down -- the letters the table holds have to be exactly the ones the options in that
// same file do not claim.
//
// Both halves are read out of config.cpp as text, the way QMdmmCore's protocol case reads its
// page: the configuration code is not linked into this target, and the table is a comment.
//
// The usage text is deliberately not the source of truth. It is one more hand-written copy of
// the same list, so a run can register an option and leave it out of that copy -- which is the
// very mistake this case is here to catch -- and the copy would still agree with a stale table.
void tst_QMdmmServer::freeShortOptions_areTheOnesNoOptionClaims()
{
    QFile source(QString::fromLatin1(QMDMMSERVER_CONFIG_SOURCE));
    QVERIFY2(source.open(QIODevice::ReadOnly), qPrintable(source.fileName() + u": "_s + source.errorString()));

    const QString text = QString::fromLocal8Bit(source.readAll());

    // Every option the file registers names its short forms first: QCommandLineOption takes a
    // QStringList, and a one-character entry in it is a short form. An option carrying only a long
    // name is passed over here, which is right -- it claims no letter.
    const QRegularExpression declaredShortForm(u"QCommandLineOption\\(QStringList \\{\\s*u\"([A-Za-z0-9])\""_s);

    QSet<QChar> taken;
    QRegularExpressionMatchIterator declared = declaredShortForm.globalMatch(text);
    while (declared.hasNext())
        taken.insert(declared.next().captured(1).at(0));

    QVERIFY2(!taken.isEmpty(), "no short option was read out of the source");

    // v is the one short form the file does not spell out: addVersionOption() owns it. It is why
    // the table below leaves v out while --version is right there in the usage text.
    if (text.contains(u"addVersionOption()"_s))
        taken.insert(u'v');

    // The table itself: what sits between the #if 0 that keeps it out of the build and the
    // #endif that closes the block.
    const QRegularExpression blockStart(u"^#if 0\\s*$"_s);
    const QRegularExpression blockEnd(u"^#endif\\s*$"_s);

    QSet<QChar> listed;
    bool inBlock = false;
    const QStringList lines = text.split(u'\n');
    for (const QString &line : lines) {
        if (line.contains(blockStart))
            inBlock = true;
        else if (line.contains(blockEnd))
            inBlock = false;
        else if (inBlock) {
            for (const QChar character : line) {
                if (character.isLetterOrNumber())
                    listed.insert(character);
            }
        }
    }

    QVERIFY2(!listed.isEmpty(), "no letter was read out of the table in the source");

    QSet<QChar> expected;
    const QString alphabet = shortOptionAlphabet();
    for (const QChar letter : alphabet) {
        if (!taken.contains(letter))
            expected.insert(letter);
    }

    QString message = u"the free-slot table and the options disagree -- listed but already taken: ["_s + sortedLetters(listed - expected);
    message += u"]; free but not listed: ["_s + sortedLetters(expected - listed) + u"]"_s;
    QVERIFY2(listed == expected, qPrintable(message));
}

// The other copy of the option list, and the one nothing read: what config.cpp registers is what a
// run accepts, and the page is what a reader believes a run accepts. Both are written by hand, so a
// registration can go with the page still offering its option -- a value the documentation asks for
// and the program then turns down as unknown, with every case here green. The gates beside this one
// do not reach it: they hold the page to the stored keys and the keys to the properties, and an
// option that is neither a stored setting nor a rule belongs to nothing. The help pair, the preset,
// the ones that save or print a configuration and the log level are exactly those.
//
// The usage text is read on the same terms and held to the same registrations: it is the copy a
// user meets first, it is written by hand as well, and until this reading it had no reader -- so a
// row could go missing, or an option could be registered and never printed, with everything green.
//
// Each of those copies is read as text -- config.cpp the way the free-slot case above reads it, the
// page the way the `documented...` cases below read it, and the usage text through `usageTextOf()`
// above -- since none of them is linked into this target and the page is not a build input.
void tst_QMdmmServer::documentedOptions_areTheRegisteredOnes()
{
    QFile source(QString::fromLatin1(QMDMMSERVER_CONFIG_SOURCE));
    QVERIFY2(source.open(QIODevice::ReadOnly), qPrintable(source.fileName() + u": "_s + source.errorString()));

    const QString text = QString::fromLocal8Bit(source.readAll());

    QSet<QString> registered;
    for (const QString &option : registeredLongOptions(text))
        registered.insert(option);

    QVERIFY2(!registered.isEmpty(), "no option was read out of the source");

    // Every registration in the file has to be one that reading saw. A registration spelled in a
    // shape it does not know would drop out of both sides when it is also undocumented, so the two
    // counts are held together before either set is compared.
    const qsizetype registrations = text.count(u"addOption("_s);
    const qsizetype readable = text.count(u"QCommandLineOption(QStringList {"_s);
    QString registrationMessage = u"the reading did not see every registration in the source -- addOption calls: %1"_s.arg(registrations);
    registrationMessage += u"; registrations it can read: %1"_s.arg(readable);
    QVERIFY2(registrations == readable, qPrintable(registrationMessage));

    // The version option is Qt's own, so the file does not register it, and the page documents it
    // all the same. It is added here on the same terms as the free-slot case adds its letter.
    if (text.contains(u"addVersionOption()"_s))
        registered.insert(u"version"_s);

    QFile page(QString::fromLatin1(QMDMM_COMMAND_LINE_DOC));
    QVERIFY2(page.open(QIODevice::ReadOnly), qPrintable(page.fileName() + u": "_s + page.errorString()));

    const DocumentedSettings documented = documentedSettings(QString::fromUtf8(page.readAll()));
    QVERIFY2(!documented.everyOptions.isEmpty(), "no option was read out of the page");

    QSet<QString> documentedOptions;
    for (const QString &option : documented.everyOptions)
        documentedOptions.insert(option);

    QString message = u"the documented options and the registered ones disagree -- documented but not registered: ["_s + sortedWords(documentedOptions - registered);
    message += u"]; registered but not documented: ["_s + sortedWords(registered - documentedOptions) + u"]"_s;
    QVERIFY2(documentedOptions == registered, qPrintable(message));

    // The copy this case reads: what the usage text offers. Both directions are held here, so a
    // row that outlives its registration is named as loudly as a registration whose row was never
    // written.
    const QString usage = usageTextOf(text);
    QVERIFY2(!usage.isEmpty(), "the usage text was not found in the source");

    // Every row the text writes has to be one the reading saw. A row in a shape it does not know
    // drops out of both sides below when the names it offers are also unregistered -- so, as with
    // the registrations above, the two counts are held together before either set is compared.
    const QStringList rows = usageRows(usage);
    const qsizetype writtenRows = rowsThatOpenWithAFlag(usage);
    QString rowMessage = u"the reading did not see every row the usage text writes -- lines that open with a flag: %1"_s.arg(writtenRows);
    rowMessage += u"; rows it can read: %1"_s.arg(rows.size());
    QVERIFY2(writtenRows == rows.size(), qPrintable(rowMessage));

    QSet<QString> printed;
    for (const QString &option : usageLongOptions(rows))
        printed.insert(option);

    QVERIFY2(!printed.isEmpty(), "no option was read out of the usage text");

    QString usageMessage = u"the usage text and the registered ones disagree -- printed but not registered: ["_s + sortedWords(printed - registered);
    usageMessage += u"]; registered but not printed: ["_s + sortedWords(registered - printed) + u"]"_s;
    QVERIFY2(printed == registered, qPrintable(usageMessage));
}

// The level names --log-level takes are the enumerators of LogLevel, a Q_ENUM_NS in QMdmmCore's
// debug header, and written out again by hand in the help text of each program that carries the
// option, and in a section of the command-line page per such program. The parser's table is held
// to the enumeration here by asking the parser for every reflected name; the help texts and the
// page cannot be derived that way -- the configuration code of those programs is not linked into
// this target, and the page is not a build input -- so they are read as text and held to the same
// set in both directions, so a name that reaches one place and not the others turns this red and
// is named.
void tst_QMdmmServer::logLevelNames_areTheOnesEveryHandWrittenCopyNames()
{
    const QMetaEnum levels = QMetaEnum::fromType<QMdmmCore::LogLevel>();
    QVERIFY2(levels.isValid(), "LogLevel is not registered with Q_ENUM_NS");

    // The reflected keys are the enumerator names; --log-level takes the same words in lower
    // case and compares them without case. The parser is asked for each reflected name rather
    // than its table read out of the source text, so a name the table no longer takes is
    // reported here as the level it did not answer with.
    QSet<QString> expected;
    for (int i = 0; i < levels.keyCount(); ++i) {
        const QString name = QString::fromLatin1(levels.key(i)).toLower();
        expected.insert(name);

        const std::optional<QMdmmCore::LogLevel> parsed = QMdmmCore::qMdmmDebugLogLevelFromString(name);
        QVERIFY2(parsed.has_value(), qPrintable(u"the parser takes no level named "_s + name));
        QVERIFY2(static_cast<int>(parsed.value()) == levels.value(i), qPrintable(u"the parser reads "_s + name + u" as another level"_s));
    }

    // The help text of each program that carries the option. The bot's file is read here rather
    // than by its own suite because the copies are one fact: one reading holds them to the
    // reflection, and another reading of the same block elsewhere would be another hand copy of
    // the reading.
    const struct HelpText
    {
        const char *path;
        const char *what;
    } helpTexts[] {
        {QMDMMSERVER_CONFIG_SOURCE, "the server's help text"},
        {QMDMMBOT_CONFIG_SOURCE, "the bot's help text"},
    };

    // The list above is held to what the programs themselves carry, so that it cannot go on
    // reading a set of help texts the tree has outgrown: a program that starts writing the option
    // into its own help text makes the sets differ and is named, and one that stops carrying it is
    // named as well. The page side of this case already works that way, by counting its sections
    // apart from the lists it reads.
    const QString root = QString::fromLatin1(QMDMM_SOURCE_ROOT);
    const ProgramSources found = programSourcesWhoseHelpCarriesTheLogLevelOption(root);
    QVERIFY2(found.unreadable.isEmpty(), qPrintable(u"source files the reading could not open: ["_s + found.unreadable.join(u", "_s) + u"]"_s));

    QStringList read;
    for (const HelpText &help : helpTexts)
        read.append(QDir(root).relativeFilePath(QString::fromLatin1(help.path)));

    QSet<QString> carrying;
    for (const QString &file : found.carryingTheOption)
        carrying.insert(file);
    QSet<QString> listed;
    for (const QString &file : read)
        listed.insert(file);

    QString filesMessage
        = u"the programs whose help text carries --log-level and the ones this case reads disagree -- carrying it but not read here: ["_s + sortedWords(carrying - listed);
    filesMessage += u"]; read here but not carrying it: ["_s + sortedWords(listed - carrying) + u"]"_s;
    QVERIFY2(carrying == listed, qPrintable(filesMessage));

    for (const HelpText &help : helpTexts) {
        QFile source(QString::fromLatin1(help.path));
        const QString what = QString::fromLatin1(help.what);
        QVERIFY2(source.open(QIODevice::ReadOnly), qPrintable(what + u" could not be read -- "_s + source.fileName() + u": "_s + source.errorString()));

        const QStringList named = levelNamesInTheUsageText(QString::fromLocal8Bit(source.readAll()));
        QSet<QString> namedSet;
        for (const QString &name : named)
            namedSet.insert(name);

        QString message = what + u" and the reflected levels disagree -- named there but not declared: ["_s + sortedWords(namedSet - expected);
        message += u"]; declared but not named there: ["_s + sortedWords(expected - namedSet) + u"]"_s;
        QVERIFY2(namedSet == expected, qPrintable(message));
    }

    QFile pageFile(QString::fromLatin1(QMDMM_COMMAND_LINE_DOC));
    QVERIFY2(pageFile.open(QIODevice::ReadOnly), qPrintable(pageFile.fileName() + u": "_s + pageFile.errorString()));

    const QString page = QString::fromUtf8(pageFile.readAll());
    const QList<QStringList> lists = levelNamesInThePage(page);

    // Each section that documents the option carries one list, so the sections are counted apart
    // from the lists the reading found: a section whose prose is reshaped so that the reading no
    // longer sees it would otherwise drop out of both sides and leave this green.
    const qsizetype sections = page.count(u"- `--log-level <level>`"_s);
    QString countMessage = u"the reading did not see every section that documents --log-level -- sections: %1"_s.arg(sections);
    countMessage += u"; lists it could read: %1"_s.arg(lists.size());
    QVERIFY2(sections == lists.size(), qPrintable(countMessage));

    for (const QStringList &list : lists) {
        QSet<QString> listed;
        for (const QString &name : list)
            listed.insert(name);

        QString message = u"the page's list of level names and the reflected levels disagree -- listed there but not declared: ["_s + sortedWords(listed - expected);
        message += u"]; declared but not listed there: ["_s + sortedWords(expected - listed) + u"]"_s;
        QVERIFY2(listed == expected, qPrintable(message));
    }
}

// -c and -C name two different destinations for one run's worth of configuration,
// and they are not interchangeable: the two files sit under different prefixes, only
// one of them normally needs elevated rights to write, and a later run reads the
// per-user one before the global one. A run that asks to save both is therefore a
// usage error rather than a case where one of them quietly wins -- picking either
// would write where the user did not ask.
void tst_QMdmmServer::savingToBothInstances_isRejected()
{
    const RunResult result = runServer({u"-c"_s, u"-C"_s});

    QVERIFY(result.exitStatus == QProcess::NormalExit);
    QCOMPARE(result.exitCode, 3);

    QVERIFY(result.standardError.contains(u"save both per-user configuration and global configuration"_s));
}

// -c saves the resolved configuration to the per-user file and exits 0. The file used to be a
// native-format store that ignored HOME; as an INI file it follows HOME, which is what lets this
// case assert on that one file rather than on whatever configuration the machine happens to hold.
//
// It writes the file it watches, so it writes where perUserCaseHome sends it: a home of its own off
// CI, and the machine's own on it. The writing is taken back out on the way out, because on CI that
// file is read by the runs tst_qmdmmgui6 starts as well. The platform whose home does not follow the
// environment is the one place that choice does not exist, and there the case has nothing of its own
// to watch off CI, so it skips.
void tst_QMdmmServer::savingPerUserConfiguration_writesTheFileUnderHome()
{
    QTemporaryDir scratch;
    const QString home = perUserCaseHome(scratch);
    if (home.isEmpty())
        QSKIP("the home does not follow the environment here and this machine is not one to be thrown away; a run would write the machine's own per-user file");

    const PerUserFileRestore restore(home);

    const RunResult result = runServer({u"-c"_s}, 60000, perUserCaseEnvironment(home));

    QVERIFY(result.exitStatus == QProcess::NormalExit);
    QCOMPARE(result.exitCode, 0);

    const QString configurationFile = perUserConfigurationFile(home);
    QVERIFY2(QFile::exists(configurationFile), qPrintable(configurationFile));

    QFile file(configurationFile);
    QVERIFY(file.open(QIODevice::ReadOnly));
    const QString contents = QString::fromUtf8(file.readAll());

    // -c writes the resolved configuration, defaults included, so values that were
    // never named on the command line are in the file as well.
    QVERIFY(contents.contains(u"[server]"_s));
    QVERIFY(contents.contains(u"tcp-port=6366"_s));
    QVERIFY(contents.contains(u"[logic]"_s));
    QVERIFY(contents.contains(u"slash=1"_s));
}

// The other half of what -c promises: the run exits with the save's own
// QSettings::Status, so a save that cannot reach its destination is visible from
// the outside instead of passing as a success. A regular file where the per-user
// directory would go makes the write fail on any account, and the run then exits
// with AccessError rather than 0.
//
// The blocker is what makes this case need more than a home it may write under: the file goes
// where the per-user directory would, and on the machine's own home that place is the user's
// configuration directory, which is not this case's to take away. So unlike its two neighbours
// it always asks for a home of its own -- on CI as well, where it is the platform's ability to
// move the home that is being used rather than a disposable machine. Where the platform has no
// home to offer -- its home does not follow the environment -- the blocker would land beside the
// write instead of in its way, the save would reach the machine's own file, and there would be
// nothing here to assert on. So it skips there.
void tst_QMdmmServer::savingPerUserConfiguration_reportsASaveThatCannotReachItsHome()
{
#ifndef Q_OS_WIN
    QTemporaryDir home;
    QVERIFY(home.isValid());

    QFile blocker(QDir(home.path()).absoluteFilePath(u".QMdmm"_s));
    QVERIFY(blocker.open(QIODevice::WriteOnly));
    blocker.close();

    const RunResult result = runServer({u"-c"_s}, 60000, environmentWithHome(home.path()));

    QVERIFY(result.exitStatus == QProcess::NormalExit);
    QCOMPARE(result.exitCode, static_cast<int>(QSettings::AccessError));

    QVERIFY(!QFile::exists(perUserConfigurationFile(home.path())));
#else
    QSKIP("the home does not follow the environment here, and this case needs a home of its own to bend: the blocker would go where the machine's own per-user directory is");
#endif
}

// -1 selects the v1 presets. Their maximum-maxhp is 7, exactly the floor the
// range checks enforce, so the preset is one edit away from being rejected the
// moment it is selected -- which is how it once broke. --show-current-configuration
// prints the resolved values without saving anything, so it shows the preset
// surviving the range checks and reaching the configuration.
//
// HOME points at a directory of its own so that what is printed comes from the
// preset alone, whatever per-user configuration the machine running the tests
// happens to hold.
void tst_QMdmmServer::v1Presets_reachThePrintedConfiguration()
{
    QTemporaryDir home;
    QVERIFY(home.isValid());

    const RunResult result = runServer({u"-1"_s, u"-d"_s}, 60000, environmentWithHome(home.path()));

    QVERIFY(result.exitStatus == QProcess::NormalExit);
    QCOMPARE(result.exitCode, 0);

    QVERIFY(result.standardOutput.contains(u"\"maximumMaxHp\": 7"_s));
    QVERIFY(result.standardOutput.contains(u"\"initialKnifeDamage\": 1"_s));
    QVERIFY(result.standardOutput.contains(u"\"zeroHpAsDead\": false"_s));
}

// -1 outranks a stored configuration, not only the built-in defaults: while the
// preset is selected a logic value in the per-user file is not read at all. The
// stored server values keep being read, so what the option hides is the stored
// logic section, not the file.
//
// Both rows read a file with the same content and differ only in whether the
// preset is selected, which is what pins the order the logic values resolve in:
// command line, then the preset, then the file, then the defaults. maximum-maxhp
// is stored as 10, neither the default 20 nor the preset's 7, so the printed
// value says which source won; tcp-port is stored as 7777 to show the file
// itself is still read in both rows.
//
// The file both rows read is one the case plants itself, under the home perUserCaseHome sends it: a
// home of its own off CI, and the machine's own on it, where a file being the machine's is the point
// rather than a problem. Where the home does not follow the environment there is nothing to plant
// under off CI -- a run reads the machine's own file whichever home the case asks for -- so the case
// skips rather than read that file and call whatever is in it its own setup. The file is taken back
// out on the way out, the way the case above takes its own writing back out: on CI it is under the
// machine's own home, and the server tst_qmdmmgui6 starts reads it from there, so a planted [logic]
// section left behind there would decide what that test's readings come out as.
void tst_QMdmmServer::v1Presets_outrankAStoredLogicSection_data()
{
    QTest::addColumn<QStringList>("arguments");
    QTest::addColumn<QString>("printed");

    QTest::newRow("with -1 the stored logic is not read") << QStringList {u"-1"_s, u"-d"_s} << u"\"maximumMaxHp\": 7"_s;
    QTest::newRow("without -1 the stored logic wins over the default") << QStringList {u"-d"_s} << u"\"maximumMaxHp\": 10"_s;
}

void tst_QMdmmServer::v1Presets_outrankAStoredLogicSection()
{
    QFETCH(QStringList, arguments);
    QFETCH(QString, printed);

    QTemporaryDir scratch;
    const QString home = perUserCaseHome(scratch);
    if (home.isEmpty())
        QSKIP("the home does not follow the environment here and this machine is not one to be thrown away; the stored file would have to be the machine's own");

    const PerUserFileRestore restore(home);

    // The directory the file goes in. Only the write below needs it, and a case that finds it already
    // there -- the machine's own home on CI, where the case above has written -- is not an error, so
    // what mkpath() returned is not the assertion; the directory being there is.
    const QDir perUserDirectory(QDir(home).absoluteFilePath(u".QMdmm/Fsu0413.me"_s));
    QDir(home).mkpath(u".QMdmm/Fsu0413.me"_s);
    QVERIFY(perUserDirectory.exists());

    QFile file(perUserConfigurationFile(home));
    QVERIFY(file.open(QIODevice::WriteOnly));
    QVERIFY(file.write("[server]\ntcp-port=7777\n\n[logic]\nmaximum-maxhp=10\n") > 0);
    file.close();

    const RunResult result = runServer(arguments, 60000, perUserCaseEnvironment(home));

    QVERIFY(result.exitStatus == QProcess::NormalExit);
    QCOMPARE(result.exitCode, 0);

    QVERIFY(result.standardOutput.contains(u"\"tcpPort\": 7777"_s));
    QVERIFY(result.standardOutput.contains(printed));
}

// The stored face of each key, one row at a time: a file naming one key and nothing else, and the
// printed configuration has to carry that value. The home handling is the same as the case above,
// and for the same reason -- the file is planted, so it has to be one the run will read.
void tst_QMdmmServer::storedKeys_reachThePrintedConfiguration_data()
{
    QTest::addColumn<QString>("line");
    QTest::addColumn<QString>("printed");

    for (const StoredServerKey &row : storedServerKeys()) {
        QTest::newRow(row.key) << QString::fromLatin1(row.key) + u"="_s + QString::fromLatin1(row.value)
                               << u"\""_s + QString::fromLatin1(row.property) + u"\": "_s + QString::fromLatin1(row.json);
    }
}

void tst_QMdmmServer::storedKeys_reachThePrintedConfiguration()
{
    QFETCH(QString, line);
    QFETCH(QString, printed);

    QTemporaryDir scratch;
    const QString home = perUserCaseHome(scratch);
    if (home.isEmpty())
        QSKIP("the home does not follow the environment here and this machine is not one to be thrown away; the stored file would have to be the machine's own");

    const PerUserFileRestore restore(home);

    const QDir perUserDirectory(QDir(home).absoluteFilePath(u".QMdmm/Fsu0413.me"_s));
    QDir(home).mkpath(u".QMdmm/Fsu0413.me"_s);
    QVERIFY(perUserDirectory.exists());

    QFile file(perUserConfigurationFile(home));
    QVERIFY(file.open(QIODevice::WriteOnly));
    QVERIFY(file.write("[server]\n" + line.toUtf8() + "\n") > 0);
    file.close();

    const RunResult result = runServer({u"-d"_s}, 60000, perUserCaseEnvironment(home));

    QVERIFY(result.exitStatus == QProcess::NormalExit);
    QCOMPARE(result.exitCode, 0);
    QVERIFY2(result.standardOutput.contains(printed), qPrintable(u"the run did not print "_s + printed));
}

// The other direction, and the reason the table cannot rot: every property the class declares has to
// be a row above. Declaring a key in ServerConfiguration is all it takes for the key to exist, and a
// key with no option and no stored key is one nobody can reach -- so the declared set and the table
// have to be the same set.
//
// The header is read as text, the way the free-slot case reads config.cpp, and for the same reason:
// the class is in another module and is not linked into this target. Two readings, so that neither a
// property with no row nor a property the pattern fails to see can pass: the properties are declared
// one per line, and the number the pattern finds has to be the number of Q_PROPERTY() blocks in the
// file. The sets are compared before the counts, so that the case that is about a key names the key
// it disagrees about; the counts cover what the sets cannot see, a declaration made twice or one the
// pattern walks past.
void tst_QMdmmServer::declaredConfigurationKeys_areTheStoredOnes()
{
    QFile header(QString::fromLatin1(QMDMMSERVERCONFIGURATION_HEADER));
    QVERIFY2(header.open(QIODevice::ReadOnly), qPrintable(header.fileName() + u": "_s + header.errorString()));

    const QString text = QString::fromLocal8Bit(header.readAll());

    const QRegularExpression declaredProperty(u"Q_PROPERTY\\([^\\n]*?\\bREAD\\s+([A-Za-z_][A-Za-z0-9]*)"_s);

    QSet<QString> declared;
    QRegularExpressionMatchIterator matches = declaredProperty.globalMatch(text);
    while (matches.hasNext())
        declared.insert(matches.next().captured(1));

    QVERIFY2(!declared.isEmpty(), "no property was read out of the header");

    QSet<QString> stored;
    for (const StoredServerKey &row : storedServerKeys())
        stored.insert(QString::fromLatin1(row.property));

    QString message = u"the declared properties and the stored keys disagree -- declared but not stored: ["_s + sortedWords(declared - stored);
    message += u"]; stored but not declared: ["_s + sortedWords(stored - declared) + u"]"_s;
    QVERIFY2(declared == stored, qPrintable(message));

    const qsizetype declaredCount = text.count(u"Q_PROPERTY("_s);
    QVERIFY2(
        declared.size() == declaredCount,
        qPrintable(u"the header declares %1 properties and %2 were read out of it -- a property declared twice, or one whose READ the pattern does not see"_s.arg(declaredCount)
                       .arg(declared.size())));
}

// The third face: the row doc/command-line.md devotes to a setting. The class says a start-up
// setting is reachable three ways -- an option, a stored key, a row -- and the two cases around this
// one hold the first two. The row was the one nothing held: the page could lose the row for a key
// and every case here stayed green, which is the direction a reader notices last, since a key with
// no row is one nobody can find and nothing points at the page from the code.
//
// The page is read as text, the way the header above and config.cpp are read, because it is not a
// build input: nothing in the build would notice it drifting. Only the sections that list settings
// are read, for the reason given at `settingsSections`.
void tst_QMdmmServer::documentedConfigurationKeys_areTheStoredOnes()
{
    QFile page(QString::fromLatin1(QMDMM_COMMAND_LINE_DOC));
    QVERIFY2(page.open(QIODevice::ReadOnly), qPrintable(page.fileName() + u": "_s + page.errorString()));

    const DocumentedSettings documented = documentedSettings(QString::fromUtf8(page.readAll()));

    // The headings are looked at first, so that a renamed section fails as a section the reading did
    // not find rather than as every stored key the page has allegedly stopped documenting.
    QSet<QString> expectedSections;
    for (const char *section : settingsSections)
        expectedSections.insert(QString::fromLatin1(section));

    QString sectionsMessage = u"the page was not read where it was expected to be read -- sections not found: ["_s + sortedWords(expectedSections - documented.sections);
    sectionsMessage += u"]; sections read: ["_s + sortedWords(documented.sections) + u"]"_s;
    QVERIFY2(documented.sections == expectedSections, qPrintable(sectionsMessage));

    // One key spelled by two rows would read as two entries, and the set comparison below could not
    // tell that from the page being right, so the rows as a list are looked at first.
    QStringList rows = documented.options;
    rows.sort();
    QStringList deduplicated = rows;
    deduplicated.removeDuplicates();
    QCOMPARE(deduplicated, rows);

    QSet<QString> documentedKeys;
    for (const QString &option : rows)
        documentedKeys.insert(option);

    QSet<QString> stored;
    for (const StoredServerKey &row : storedServerKeys())
        stored.insert(QString::fromLatin1(row.key));

    QString message = u"the documented settings and the stored keys disagree -- documented but not stored: ["_s + sortedWords(documentedKeys - stored);
    message += u"]; stored but not documented: ["_s + sortedWords(stored - documentedKeys) + u"]"_s;
    QVERIFY2(documentedKeys == stored, qPrintable(message));
}

// The write side: a key the program reads but does not save would be lost the moment a run replays
// its configuration through -c, and a file missing a key reads back as that key's default without
// saying so. One run, one file, and the keys of its [server] section have to be the table's keys --
// both ways, so a key the file carries but no row names is caught here as well.
void tst_QMdmmServer::savedConfiguration_carriesEveryStoredKey()
{
    QTemporaryDir scratch;
    const QString home = perUserCaseHome(scratch);
    if (home.isEmpty())
        QSKIP("the home does not follow the environment here and this machine is not one to be thrown away; a run would write the machine's own per-user file");

    const PerUserFileRestore restore(home);

    const RunResult result = runServer({u"-c"_s}, 60000, perUserCaseEnvironment(home));

    QVERIFY(result.exitStatus == QProcess::NormalExit);
    QCOMPARE(result.exitCode, 0);

    QFile file(perUserConfigurationFile(home));
    QVERIFY(file.open(QIODevice::ReadOnly));
    const QString contents = QString::fromUtf8(file.readAll());

    const QSet<QString> saved = storedSectionKeys(contents, u"[server]"_s);
    QVERIFY2(!saved.isEmpty(), "the saved file has no [server] section");

    // The same reading over the file with the ending this platform does not write, so that the
    // reader is held to both: the run that added this case went red on the Windows entries alone,
    // where the section header was read back as "[server]\r" and the section came out empty.
    //
    // Which ending to build is therefore the one this platform left out: taking the carriage
    // returns off and putting them back on lands on the very bytes the file already had wherever
    // the platform writes them, and the second reading would be the first one again.
    QString otherEnding = contents;
    if (otherEnding.contains(u"\r\n"_s))
        otherEnding.replace(u"\r\n"_s, u"\n"_s);
    else
        otherEnding.replace(u"\n"_s, u"\r\n"_s);
    QVERIFY2(otherEnding != contents, "the second reading has to be over the ending this platform did not write");
    QVERIFY2(storedSectionKeys(otherEnding, u"[server]"_s) == saved, "the reading of the saved file depends on the line endings it was written with");

    QSet<QString> stored;
    for (const StoredServerKey &row : storedServerKeys())
        stored.insert(QString::fromLatin1(row.key));

    QString message = u"the saved keys and the table disagree -- saved but not stored: ["_s + sortedWords(saved - stored);
    message += u"]; stored but not saved: ["_s + sortedWords(stored - saved) + u"]"_s;
    QVERIFY2(saved == stored, qPrintable(message));
}

// The rules' write side, on the same terms as the case above: `-c` prints the resolved
// configuration, and a rule the class holds but the file leaves out would come back as its default
// the moment a run replays that file. The section read is `[logic]`, the group config.cpp takes
// those keys out of.
void tst_QMdmmServer::savedRules_carryEveryLogicKey()
{
    QTemporaryDir scratch;
    const QString home = perUserCaseHome(scratch);
    if (home.isEmpty())
        QSKIP("the home does not follow the environment here and this machine is not one to be thrown away; a run would write the machine's own per-user file");

    const PerUserFileRestore restore(home);

    const RunResult result = runServer({u"-c"_s}, 60000, perUserCaseEnvironment(home));

    QVERIFY(result.exitStatus == QProcess::NormalExit);
    QCOMPARE(result.exitCode, 0);

    QFile file(perUserConfigurationFile(home));
    QVERIFY(file.open(QIODevice::ReadOnly));

    const QSet<QString> saved = storedSectionKeys(QString::fromUtf8(file.readAll()), u"[logic]"_s);
    QVERIFY2(!saved.isEmpty(), "the saved file has no [logic] section");

    QSet<QString> stored;
    for (const StoredLogicKey &row : storedLogicKeys())
        stored.insert(QString::fromLatin1(row.key));

    QString message = u"the rules' saved keys and their table disagree -- saved but not stored: ["_s + sortedWords(saved - stored);
    message += u"]; stored but not saved: ["_s + sortedWords(stored - saved) + u"]"_s;
    QVERIFY2(saved == stored, qPrintable(message));
}

// The rules' third face, and the one that was missing: the row doc/command-line.md devotes to each
// of them. The page carried a row for each of them already, in a table whose first cell names a
// short option, both long spellings and a range -- and no case read it, because it is a table where
// the other sections are rows of their own. The page could therefore lose a row, gain one, or be
// retitled with everything here green; what the reading holds the rows to is the table above, which
// the saved section holds to what a run writes.
void tst_QMdmmServer::documentedRuleKeys_areTheStoredOnes()
{
    QFile page(QString::fromLatin1(QMDMM_COMMAND_LINE_DOC));
    QVERIFY2(page.open(QIODevice::ReadOnly), qPrintable(page.fileName() + u": "_s + page.errorString()));

    const DocumentedSettings documented = documentedSettings(QString::fromUtf8(page.readAll()));

    // The heading is looked at first, so that a retitled section fails as a section the reading did
    // not find rather than as every option the page has allegedly stopped documenting.
    const QSet<QString> expectedSections {QString::fromLatin1(rulesSection)};

    QString sectionsMessage = u"the page was not read where it was expected to be read -- sections not found: ["_s + sortedWords(expectedSections - documented.ruleSections);
    sectionsMessage += u"]; sections read: ["_s + sortedWords(documented.ruleSections) + u"]"_s;
    QVERIFY2(documented.ruleSections == expectedSections, qPrintable(sectionsMessage));

    // One spelling documented twice would read as two entries, and the set comparison below could
    // not tell that from the page being right.
    QStringList rows = documented.ruleOptions;
    rows.sort();
    QStringList deduplicated = rows;
    deduplicated.removeDuplicates();
    QCOMPARE(deduplicated, rows);

    QSet<QString> documentedKeys;
    for (const QString &option : rows)
        documentedKeys.insert(option);

    // Both spellings of an option are documented and only one of them is stored, so the documented
    // side is held against both: a row that stopped naming `--knife` would be a page that no longer
    // tells a reader the option they already know.
    QSet<QString> stored;
    for (const StoredLogicKey &row : storedLogicKeys()) {
        stored.insert(QString::fromLatin1(row.key));
        if (row.alsoSpelled)
            stored.insert(QString::fromLatin1(row.alsoSpelled));
    }

    QString message = u"the rules' documented options and their stored keys disagree -- documented but not stored: ["_s + sortedWords(documentedKeys - stored);
    message += u"]; stored but not documented: ["_s + sortedWords(stored - documentedKeys) + u"]"_s;
    QVERIFY2(documentedKeys == stored, qPrintable(message));
}

// The names the rules' rounding table offers are the values the rounding enumeration declares. The
// case above does not reach them: it reads the rows that spell an option, and this table spells a
// value in every row and an option in none, so a rounding added to the page or renamed in the class
// left both of its sides as they were -- the page went on offering a name the parser has never
// heard of, or stopped offering one it still takes, with every case green.
//
// The enumeration is the side held against the page rather than the parser's own table of names,
// which is another copy of the same list: what a reader of the page is owed is that the names are
// the values, and the other `documented...` cases are held against classes for the same reason. A
// name this case accepts and a run then turns down is a question about that copy.
void tst_QMdmmServer::documentedRoundings_areTheEnumOnes()
{
    QFile page(QString::fromLatin1(QMDMM_COMMAND_LINE_DOC));
    QVERIFY2(page.open(QIODevice::ReadOnly), qPrintable(page.fileName() + u": "_s + page.errorString()));

    const DocumentedSettings documented = documentedSettings(QString::fromUtf8(page.readAll()));

    // The heading is looked at first, for the reason the case above gives: a retitled section
    // otherwise comes back as a reading that found nothing to compare.
    const QSet<QString> expectedSections {QString::fromLatin1(rulesSection)};

    QString sectionsMessage = u"the page was not read where it was expected to be read -- sections not found: ["_s + sortedWords(expectedSections - documented.ruleSections);
    sectionsMessage += u"]; sections read: ["_s + sortedWords(documented.ruleSections) + u"]"_s;
    QVERIFY2(documented.ruleSections == expectedSections, qPrintable(sectionsMessage));

    // One value documented twice would read as two entries, and the set comparison below could not
    // tell that from the page being right.
    QStringList rows = documented.ruleValues;
    rows.sort();
    QStringList deduplicated = rows;
    deduplicated.removeDuplicates();
    QCOMPARE(deduplicated, rows);

    QSet<QString> documentedValues;
    for (const QString &value : rows)
        documentedValues.insert(value);

    const QMetaEnum rounding = QMetaEnum::fromType<QMdmmCore::LogicConfiguration::PunishHpRoundStrategy>();
    QVERIFY(rounding.isValid());

    QSet<QString> declared;
    for (int i = 0; i < rounding.keyCount(); ++i)
        declared.insert(QString::fromLatin1(rounding.key(i)));

    QString message
        = u"the roundings the page offers and the values the enumeration declares disagree -- documented but not declared: ["_s + sortedWords(documentedValues - declared);
    message += u"]; declared but not documented: ["_s + sortedWords(declared - documentedValues) + u"]"_s;
    QVERIFY2(documentedValues == declared, qPrintable(message));
}

// Each value the usage text promises a floor for is judged on its own, after the
// command line and the config file have been merged. 6 is under the floor the
// usage text promises for maximum-maxhp, and the value reaches the check through
// the short form -- both halves of that combination are what this pins down.
//
// HOME is a directory of its own for the same reason as the case above: this is
// a case about a value the command line carries, so nothing else may contribute.
void tst_QMdmmServer::outOfRangeValue_isRejected()
{
    QTemporaryDir home;
    QVERIFY(home.isValid());

    const RunResult result = runServer({u"-1"_s, u"-M"_s, u"6"_s}, 60000, environmentWithHome(home.path()));

    QVERIFY(result.exitStatus == QProcess::NormalExit);
    QCOMPARE(result.exitCode, 3);

    QVERIFY(result.standardError.contains(u"maximum-maxhp must be at least 7"_s));
}

// A pair whose members are each in range but contradict one another is a
// different check from the per-value floors: 15 is a legal maxhp and 7 is a legal
// maximum-maxhp, yet an attribute cannot grow from 15 to 7. Left unrejected this
// pair leaves the attribute with no room to grow at all, which Room::isGameOver()
// reads as "this player is the winner".
//
// One row per pair the check walks. It is a loop over an array, so a row dropped
// from that array puts the self-inflicting configuration back; with a case on every
// pair, that turns this suite red instead of leaving it green.
void tst_QMdmmServer::crossedPairs_areRejected_data()
{
    QTest::addColumn<QStringList>("arguments");
    QTest::addColumn<QString>("message");

    QTest::newRow("slash") << QStringList {u"-s"_s, u"15"_s, u"-S"_s, u"7"_s} << u"slash must not exceed maximum-slash"_s;
    QTest::newRow("kick") << QStringList {u"-k"_s, u"12"_s, u"-K"_s, u"5"_s} << u"kick must not exceed maximum-kick"_s;
    QTest::newRow("maxhp") << QStringList {u"-m"_s, u"15"_s, u"-M"_s, u"7"_s} << u"maxhp must not exceed maximum-maxhp"_s;
}

void tst_QMdmmServer::crossedPairs_areRejected()
{
    QFETCH(QStringList, arguments);
    QFETCH(QString, message);

    const RunResult result = runServer(arguments);

    QVERIFY(result.exitStatus == QProcess::NormalExit);
    QCOMPARE(result.exitCode, 3);

    QVERIFY(result.standardError.contains(message));
}

// An unknown --punish-hp-round-strategy is a typo, not a value to fall back on,
// so it is rejected like every other unparsable value rather than silently
// becoming the default strategy.
void tst_QMdmmServer::unknownPunishHpRoundStrategy_isRejected()
{
    const RunResult result = runServer({u"--punish-hp-round-strategy"_s, u"NoSuchStrategy"_s});

    QVERIFY(result.exitStatus == QProcess::NormalExit);
    QCOMPARE(result.exitCode, 3);

    QVERIFY(result.standardError.contains(u"punish-hp-round-strategy"_s));
    QVERIFY(result.standardError.contains(u"can't be parsed"_s));
}

// The other half of the case above: a strategy the tree does know is taken in any case, which is
// what doc/command-line.md tells a reader. Nothing held that promise -- the only case naming a
// strategy named one that does not exist, so making the match case-sensitive left the tree
// compiling and every case here green while the page had become a lie.
//
// What a row reads is the value the run resolves to, not that it exited zero: a run that fell back
// to the default would exit zero as well. A run given no rule prints no rule at all, so the value
// cannot come from the defaults either, and each row asks for the number the enumeration gives its
// own name -- so a renumbering moves the row with it instead of failing here for a reason that has
// nothing to do with the parser.
//
// The rows are the enumeration's own names, so every name it declares has a reader: the table the
// parser searches is one of the hand-written copies of the same list, and a name dropped from it
// left the page, the enumeration and this suite agreeing with one another and disagreeing with the
// run. The rows below the loop are the casing family, which PlusOne carried on its own; the first
// of them is the page's own spelling, so a row that disagrees says whether the option stopped being
// read at all or only stopped being read in that case.
void tst_QMdmmServer::punishHpRoundStrategySpellings_reachThePrintedConfiguration_data()
{
    QTest::addColumn<QString>("spelling");
    QTest::addColumn<int>("printed");

    const QMetaEnum rounding = QMetaEnum::fromType<QMdmmCore::LogicConfiguration::PunishHpRoundStrategy>();

    for (int i = 0; i < rounding.keyCount(); ++i) {
        const QString name = QString::fromLatin1(rounding.key(i));
        QTest::newRow(qPrintable(name)) << name << rounding.keyToValue(rounding.key(i));
    }

    // -1 for a name the enumeration no longer carries, and no run prints a negative, so a renamed
    // value turns these rows red rather than letting them compare against the wrong number.
    const int plusOne = rounding.keyToValue("PlusOne");
    QTest::newRow("as the page spells it") << u"PlusOne"_s << plusOne;
    QTest::newRow("lower case") << u"plusone"_s << plusOne;
    QTest::newRow("mixed case") << u"PlUsOnE"_s << plusOne;
}

void tst_QMdmmServer::punishHpRoundStrategySpellings_reachThePrintedConfiguration()
{
    QFETCH(QString, spelling);
    QFETCH(int, printed);

    const RunResult result = runServer({u"-R"_s, spelling, u"-d"_s});

    QVERIFY(result.exitStatus == QProcess::NormalExit);
    QCOMPARE(result.exitCode, 0);
    QVERIFY2(result.standardOutput.contains(u"\"punishHpRoundStrategy\": "_s + QString::number(printed)),
             qPrintable(u"-R "_s + spelling + u" printed: "_s + result.standardOutput));
}

// A word that names no option is left over as a positional argument. The run then has
// no way to tell whether the user meant something by it, so it refuses to start with
// the defaults and say nothing -- the message quotes what it could not place.
void tst_QMdmmServer::unknownArgument_isRejected()
{
    const RunResult result = runServer({u"extra"_s});

    QVERIFY(result.exitStatus == QProcess::NormalExit);
    QCOMPARE(result.exitCode, 3);

    QVERIFY(result.standardError.contains(u"Unknown argument: extra"_s));
}

// A value that cannot be read as the type its own option promises is a typo, not a
// value to fall back on: keeping the default silently would leave the user with a
// server configured differently from what they typed. The message names the item and
// says where the value came from, so the same rejection is readable from the command
// line and from a configuration file.
//
// Each row is a different way a value fails to parse: a word where a port number goes,
// a number that does not fit the 16 bits a port is carried in, a word outside the
// family of spellings an on/off switch accepts, and a word that names no log level.
void tst_QMdmmServer::unparsableOptionValue_isRejected_data()
{
    QTest::addColumn<QStringList>("arguments");
    QTest::addColumn<QString>("message");

    QTest::newRow("tcp-port is not a number") << QStringList {u"-p"_s, u"notaport"_s} << u"tcp-port (from command line) can't be parsed"_s;
    QTest::newRow("tcp-port does not fit a uint16") << QStringList {u"-p"_s, u"65536"_s} << u"tcp-port (from command line) can't be parsed"_s;
    QTest::newRow("tcp is not an on/off word") << QStringList {u"-t"_s, u"maybe"_s} << u"tcp (from command line) can't be parsed"_s;
    QTest::newRow("log-level names no level") << QStringList {u"--log-level"_s, u"chatty"_s} << u"log-level (from command line) can't be parsed"_s;
}

void tst_QMdmmServer::unparsableOptionValue_isRejected()
{
    QFETCH(QStringList, arguments);
    QFETCH(QString, message);

    const RunResult result = runServer(arguments);

    QVERIFY(result.exitStatus == QProcess::NormalExit);
    QCOMPARE(result.exitCode, 3);

    QVERIFY(result.standardError.contains(message));
}

// Two player-count shorthands name two different sizes for one run, and there is no
// order that makes either of them right -- taking one would fill a room the user did
// not ask for. The message names both so the clash is visible.
//
// The rows are written in both command-line orders: the shorthands are read off the
// parser rather than off the argument list, so -5 -2 is the same run as -2 -5.
void tst_QMdmmServer::twoPlayerShorthands_areRejected_data()
{
    QTest::addColumn<QStringList>("arguments");
    QTest::addColumn<QString>("message");

    QTest::newRow("2 then 3") << QStringList {u"-2"_s, u"-3"_s} << u"-3 can't be specified along with -2"_s;
    QTest::newRow("5 then 2") << QStringList {u"-5"_s, u"-2"_s} << u"-5 can't be specified along with -2"_s;
}

void tst_QMdmmServer::twoPlayerShorthands_areRejected()
{
    QFETCH(QStringList, arguments);
    QFETCH(QString, message);

    const RunResult result = runServer(arguments);

    QVERIFY(result.exitStatus == QProcess::NormalExit);
    QCOMPARE(result.exitCode, 3);

    QVERIFY(result.standardError.contains(message));
}

// A shorthand and --players are one item written two ways, so a run that gives both
// has to be told that only one of them can count.
void tst_QMdmmServer::playerShorthandWithPlayersOption_isRejected()
{
    const RunResult result = runServer({u"-3"_s, u"-n"_s, u"4"_s});

    QVERIFY(result.exitStatus == QProcess::NormalExit);
    QCOMPARE(result.exitCode, 3);

    QVERIFY(result.standardError.contains(u"-3 can't be specified along with -n / --players"_s));
}

// A room of one has no opponent, so action-order resolution -- a rock-paper-scissors
// round between the players -- cannot be run at all. The floor is 2 and the room size
// is settled before anything else is resolved, so a run that asks for less is turned
// away here rather than starting a room that can never finish.
void tst_QMdmmServer::roomSizeBelowTwo_isRejected()
{
    const RunResult result = runServer({u"-n"_s, u"1"_s});

    QVERIFY(result.exitStatus == QProcess::NormalExit);
    QCOMPARE(result.exitCode, 3);

    QVERIFY(result.standardError.contains(u"players must be at least 2 (got 1)"_s));
}

// The operation timeout is either off (0) or long enough to be usable; a value under
// the floor would cut players off in the middle of a round, so it is rejected rather
// than raised to the floor behind the user's back.
void tst_QMdmmServer::timeoutBelowFloor_isRejected()
{
    const RunResult result = runServer({u"-o"_s, u"5"_s});

    QVERIFY(result.exitStatus == QProcess::NormalExit);
    QCOMPARE(result.exitCode, 3);

    QVERIFY(result.standardError.contains(u"timeout must be 0 or at least 15 (got 5)"_s));
}

// The punish-HP modifier is either off (0) or at least 2; 1 is a value that rounds
// every punishment away to nothing, so it is a typo rather than a setting.
void tst_QMdmmServer::punishHpModifierBelowFloor_isRejected()
{
    const RunResult result = runServer({u"-r"_s, u"1"_s});

    QVERIFY(result.exitStatus == QProcess::NormalExit);
    QCOMPARE(result.exitCode, 3);

    QVERIFY(result.standardError.contains(u"punish-hp-modifier must be 0 or at least 2 (got 1)"_s));
}

// An on/off switch takes a family of spellings, and --show-current-configuration prints
// the resolved configuration without saving anything, which is what lets the effect be
// read off from the outside. Both directions are here because a switch whose reading is
// inverted would still print a well-formed configuration, just the wrong one.
void tst_QMdmmServer::switchValues_reachThePrintedConfiguration_data()
{
    QTest::addColumn<QString>("value");
    QTest::addColumn<QString>("printed");

    QTest::newRow("off") << u"off"_s << u"\"tcpEnabled\": false"_s;
    QTest::newRow("on") << u"on"_s << u"\"tcpEnabled\": true"_s;
}

void tst_QMdmmServer::switchValues_reachThePrintedConfiguration()
{
    QFETCH(QString, value);
    QFETCH(QString, printed);

    const RunResult result = runServer({u"-t"_s, value, u"-d"_s});

    QVERIFY(result.exitStatus == QProcess::NormalExit);
    QCOMPARE(result.exitCode, 0);

    QVERIFY(result.standardOutput.contains(printed));
}

// The level is the one option that is not a configuration item: it says how much of the
// log the terminal is told, which is how a run reports itself rather than what the server
// does. A run therefore accepts it and prints the configuration it would have printed
// without it -- no key for the level, and nothing for -c to write out.
//
// -t on is the positive control: the printed page holds the values a run was given on the
// command line, so an option that had become a setting would be printed beside it. Without
// that half the case would pass on an empty page -- which is what -d prints for a run that
// was given nothing, and would make the assertion below vacuous.
void tst_QMdmmServer::logLevel_isAcceptedButNotPartOfTheConfiguration()
{
    const RunResult result = runServer({u"-t"_s, u"on"_s, u"--log-level"_s, u"warning"_s, u"-d"_s});

    QVERIFY(result.exitStatus == QProcess::NormalExit);
    QCOMPARE(result.exitCode, 0);

    QVERIFY(result.standardOutput.contains(u"\"tcpEnabled\": true"_s));
    QVERIFY(!result.standardOutput.contains(u"log-level"_s));
}

// Accepting the option is not the same as applying it, and nothing above reads the difference:
// the level decides how much of the log the terminal is told, and the file is the record either
// way. What this case needs is one line of a known level that a run reaches after the option has
// been applied -- not one the configuration wrote while it was still being read, which the level
// arrives too late for. The transport error is exactly that: qCritical() from the run itself,
// on the way out of a listen it could not make.
//
// The readings of that one line. With nothing asked for, the terminal is told none of it --
// what it has is the reason the run writes to stderr by hand, which is not the logging path --
// and the file the run opened holds the line. With --log-level critical the same line reaches
// the terminal too. A level that never arrived would leave all of them on the quiet side except
// the stderr line, and the reading about the file would still pass; the loud half is the one
// that holds the wiring, and the quiet half is what keeps the loud one from passing on a run
// that talks whatever it was asked for.
//
// The directory is asked of the module the run asks (Global::runtimeDataDirectory()) rather
// than worked out a second time here: which of the shapes it resolves to depends on how the tree
// was built and installed, and a copy of that rule in a case would part ways with it.
//
// The port is held by this case, the way the case below holds one. A run that could bind would
// sit in its event loop instead of ending, which runServer() fails as a run that stopped exiting
// where it was expected to.
void tst_QMdmmServer::logLevel_decidesHowMuchOfTheLogTheTerminalIsTold()
{
    QTcpServer occupant;
    QVERIFY(occupant.listen(QHostAddress::Any, 0));
    const std::uint16_t port = occupant.serverPort();

    const QString logDirectory = QMdmmCore::Global::runtimeDataDirectory() + u"/log"_s;
    const QSet<QString> before = logFileNames(logDirectory);

    const QStringList arguments = {u"-t"_s, u"on"_s, u"-p"_s, QString::number(port), u"-l"_s, u"off"_s, u"-w"_s, u"off"_s};

    // The copied-out line is delivered by Qt's own handler, and on Windows that handler gives a
    // line to the debugger instead of stderr whenever no console is attached -- which is the shape
    // a process started by another one has. QT_ASSUME_STDERR_HAS_CONSOLE is the override Qt
    // documents for exactly this: a parent process that reads the child's stderr and presents it
    // itself. Without it the readings below that ask what stderr holds would agree with
    // themselves on that platform, the line never being able to arrive at all; with it every
    // platform is read the same way.
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    environment.insert(u"QT_ASSUME_STDERR_HAS_CONSOLE"_s, u"1"_s);

    const RunResult quiet = runServer(arguments, 60000, environment);

    QVERIFY(quiet.exitStatus == QProcess::NormalExit);
    QCOMPARE(quiet.exitCode, 3);
    QVERIFY2(quiet.standardError.contains(u"Unable to listen, exiting."_s), qPrintable(quiet.standardError));
    QVERIFY2(!quiet.standardError.contains(u"Unable to listen on"_s), qPrintable(quiet.standardError));

    // The record keeps what the terminal was not told. Any file the run left behind carries the
    // line; one that does not is somebody else's, and the case is about this run's.
    bool recorded = false;
    const QSet<QString> afterQuiet = logFileNames(logDirectory);
    for (const QString &name : afterQuiet) {
        if (before.contains(name))
            continue;

        QFile logFile(QDir(logDirectory).absoluteFilePath(name));
        if (!logFile.open(QIODevice::ReadOnly))
            continue;

        if (QString::fromUtf8(logFile.readAll()).contains(u"Unable to listen on tcp:"_s))
            recorded = true;
    }
    QVERIFY2(recorded, qPrintable(u"no log file written under %1 carries the line the terminal was not told"_s.arg(logDirectory)));

    const RunResult told = runServer(QStringList(arguments) << u"--log-level"_s << u"critical"_s, 60000, environment);

    QVERIFY(told.exitStatus == QProcess::NormalExit);
    QCOMPARE(told.exitCode, 3);
    QVERIFY2(told.standardError.contains(u"Unable to listen on tcp:"_s), qPrintable(told.standardError));
}

// A run that gets past the configuration reaches the server itself, and a server that
// cannot bind a transport it was asked for is refused rather than staying up
// unreachable. The port cannot be picked by the child alone -- it may already be held
// by another process, which is exactly the case worth pinning -- so this case holds a
// port of its own and hands that port to the child.
//
// The refusal is the one a bad command line gets: the reason on stderr and status 3.
// That status is what tells the run apart from a run that hangs, together with the
// timeout guard in runServer(), which fails this case if the child never exits. The
// reason on stderr is the only line a caller sees: the transport error qCritical()
// reports goes to the log file instead, because QMdmmServer installs a message handler
// that writes there before it builds the server.
void tst_QMdmmServer::portThatIsAlreadyTaken_makesTheRunGiveUp()
{
    QTcpServer occupant;
    QVERIFY(occupant.listen(QHostAddress::Any, 0));
    const std::uint16_t port = occupant.serverPort();

    const RunResult result = runServer({u"-t"_s, u"on"_s, u"-p"_s, QString::number(port), u"-l"_s, u"off"_s, u"-w"_s, u"off"_s});

    QVERIFY(result.exitStatus == QProcess::NormalExit);
    QCOMPARE(result.exitCode, 3);
    QVERIFY2(result.standardError.contains(u"Unable to listen"_s), qPrintable(result.standardError));
}

// A run that is asked to stop -- the signal a supervisor or a terminal sends -- closes its
// listeners, writes down why it stopped, and leaves with a code of its own. Left unwired, the
// signal ends the process the way the kernel does: no record, and nothing beyond the signal
// itself as a code (143).
//
// The peer on the socket is the second half of that: the run closes its own ends on the way
// out, so what the peer reads is an ordinary close rather than a reset. The connection is
// also what says the run got as far as listening, which is past the point its handlers are
// installed at.
//
// That difference is one the wire carries, not one Qt's socket does: a QTcpSocket reports a
// reset and an ordinary close the same way (RemoteHostClosedError, measured on both platforms
// this case runs on), so the peer here is a socket of this case's own and the reading is the
// one the syscall gives back -- the end of the stream, not ECONNRESET. Letting a QTcpSocket
// read it, or asking for peer.error(), would pass just as well on a run that reset instead of
// closing, which is the whole thing this half is here to tell apart.
//
// SIGTERM is a POSIX notion, so this case has nothing to send on Windows and skips there.
void tst_QMdmmServer::stopSignal_closesTheListenersAndExitsZero()
{
#ifndef Q_OS_UNIX
    QSKIP("SIGTERM is POSIX; there is nothing to send on this platform.");
#else
    // The run needs a free port of its own, so this case takes one and hands it back before
    // the run starts -- the reservation the case above makes, read the other way round.
    QTcpServer reservation;
    QVERIFY(reservation.listen(QHostAddress::Any, 0));
    const std::uint16_t port = reservation.serverPort();
    reservation.close();

    QProcess process;
    process.start(QString::fromLatin1(QMDMMSERVER_EXECUTABLE), {u"-t"_s, u"on"_s, u"-p"_s, QString::number(port), u"-l"_s, u"off"_s, u"-w"_s, u"off"_s});
    if (!process.waitForStarted(serverStartWithinMs))
        qFatal("the executable under test did not start");

    // An attempt that is refused means the run is not there yet, which is a wait rather than
    // a failure: it has to reach the loop that accepts this connection. A refused attempt
    // comes back at once, so the pause is what the wait is made of. A refused connect leaves
    // its socket in no shape to be tried again, so each attempt takes a socket of its own.
    int peer = -1;
    const auto closePeer [[maybe_unused]] = qScopeGuard([&peer] {
        if (peer >= 0)
            ::close(peer);
    });
    for (int attempt = 0; attempt < 200 && peer < 0; ++attempt) {
        const int candidate = ::socket(AF_INET, SOCK_STREAM, 0);
        if (candidate < 0)
            qFatal("this case could not open a socket of its own");

        // The read below waits for the end of the stream: a run that neither closes nor resets
        // its ends -- one that hangs on to the socket -- has to come back as this case failing
        // rather than as one that never finishes. The timeout is a property of the socket, so
        // it goes on here, while the socket is still the case's own to set up.
        timeval receiveTimeout {};
        receiveTimeout.tv_sec = 60;
        if (::setsockopt(candidate, SOL_SOCKET, SO_RCVTIMEO, &receiveTimeout, sizeof(receiveTimeout)) != 0) {
            ::close(candidate);
            qFatal("this case could not put a receive timeout on its socket");
        }

        sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_port = htons(port);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

        if (::connect(candidate, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0) {
            peer = candidate;
            break;
        }

        ::close(candidate);
        QTest::qWait(50);
    }
    if (peer < 0) {
        process.kill();
        process.waitForFinished();
        qFatal("the executable under test never started listening");
    }

    process.terminate();

    // What the run is given to leave after the stop signal, in milliseconds. The case takes
    // about 0.12 s here; the runner suite line is 6.20 s on ubuntu-latest Release up to 13.12 s
    // on windows-latest Debug (run 51404444314).
    constexpr int stopSignalExitWithinMs = 60000;

    if (!process.waitForFinished(stopSignalExitWithinMs)) {
        process.kill();
        process.waitForFinished();
        qFatal("the executable under test did not exit on the signal; a run that handles it exits with a code of its own");
    }

    QVERIFY(process.exitStatus() == QProcess::NormalExit);
    QCOMPARE(process.exitCode(), 0);

    const QString standardError = QString::fromLocal8Bit(process.readAllStandardError());
    QVERIFY2(standardError.contains(u"Received a signal to stop"_s), qPrintable(standardError));

    // What the run wrote before stopping -- the version it introduces its sockets with -- is
    // not what this half reads. What it is after is how the stream ends: a close hands that
    // back as a read of zero bytes, and a reset fails the same read with ECONNRESET instead.
    char buffer[4096];
    int readResult = -1;
    do {
        readResult = int(::recv(peer, buffer, sizeof(buffer), 0));
    } while (readResult > 0);

    QVERIFY2(readResult == 0, qPrintable(u"the peer read the stream as %1 bytes with errno %2 rather than as its end"_s.arg(readResult).arg(errno)));
#endif
}

// The control plane is the read-only face of the server's status snapshot: an HTTP GET on
// /status answers with the same snapshot an in-process caller reads from status(). It is
// asked for with a port of its own -- with no option there is no listener at all -- and it binds
// the loopback address, so this case reaches it the way an operator with a plain client would.
//
// The run it talks to listens on the control plane alone: the three game transports are turned
// off, which is the smallest run that has a status worth reading and also keeps this case from
// reaching anything but the plane.
//
// The request is sent again until the run answers it, which is also how this case waits for the run
// to reach its listener -- a run that is not there yet and a plane that says nothing are the same
// silence from here (see the note on askControlPlane).
//
// A path the plane does not serve, and a method it does not serve, are answered as misses rather
// than as the snapshot, so a mistyped path cannot be read as a healthy server.
void tst_QMdmmServer::onlyStatusOverGet_getsTheSnapshot_data()
{
    QTest::addColumn<QByteArray>("request");
    QTest::addColumn<int>("statusCode");

    QTest::newRow("status") << QByteArray("GET /status HTTP/1.0\r\n\r\n") << 200;
    QTest::newRow("unknownPath") << QByteArray("GET /nowhere HTTP/1.0\r\n\r\n") << 404;
    QTest::newRow("methodNotServed") << QByteArray("POST /status HTTP/1.0\r\n\r\n") << 404;
}

void tst_QMdmmServer::onlyStatusOverGet_getsTheSnapshot()
{
    QFETCH(QByteArray, request);
    QFETCH(int, statusCode);

    const std::uint16_t controlPort = freePort();

    QProcess process;
    process.start(QString::fromLatin1(QMDMMSERVER_EXECUTABLE), {u"-t"_s, u"off"_s, u"-l"_s, u"off"_s, u"-w"_s, u"off"_s, u"--control-port"_s, QString::number(controlPort)});
    if (!process.waitForStarted(serverStartWithinMs))
        qFatal("the executable under test did not start");

    const auto stopProcess [[maybe_unused]] = qScopeGuard([&process] { stopRun(process); });

    QString diagnosis;
    const QByteArray answer = askControlPlane(process, controlPort, request, &diagnosis);

    QVERIFY2(!answer.isEmpty(), qPrintable(diagnosis));
    QVERIFY2(answer.startsWith(QByteArray("HTTP/1.0 ") + QByteArray::number(statusCode) + ' '), qPrintable(QString::fromLatin1(answer)));

    if (statusCode != 200)
        return;

    const qsizetype bodyStart = answer.indexOf("\r\n\r\n");
    QVERIFY2(bodyStart >= 0, qPrintable(QString::fromLatin1(answer)));

    // The answer is the snapshot itself: the keys status() promises, and nothing else. This run has
    // nothing going on -- no rooms, no games, nobody signed in -- so the three counts read as zero
    // and the per-room list as empty. A plane that answered with a constant would read the same
    // here, so what these say is the shape of what the plane serves and that an idle run reads as
    // idle; that the numbers are the run's own, and move with it, is what the in-process case in
    // the networking suite watches them do.
    const QJsonObject snapshot = QJsonDocument::fromJson(answer.mid(bodyStart + 4)).object();
    QCOMPARE(int(snapshot.size()), 4);
    QCOMPARE(snapshot.value(u"rooms"_s).toInt(), 0);
    QCOMPARE(snapshot.value(u"games"_s).toInt(), 0);
    QCOMPARE(snapshot.value(u"players"_s).toInt(), 0);
    QVERIFY(snapshot.value(u"roomList"_s).isArray());
    QCOMPARE(snapshot.value(u"roomList"_s).toArray().size(), 0);
}

// A control-plane connection that never asks anything is let go of by the run rather than held.
// This plane answers one request per connection and closes, so its other exit -- a request that
// grows past the size limit -- is one a peer that sends nothing never reaches. Without a deadline
// such a peer keeps the socket, the buffer behind it and the run's memory for as long as it cares
// to, which is a bound every other accepted socket in the run already has.
//
// The silence has to be unambiguous for this case to mean anything, so the plane is known to be
// serving before the connection is opened: the case asks for the snapshot first. A connection to
// a run that had not reached its listener yet fails outright rather than hanging, and a case that
// took that for the deadline firing would pass for the wrong reason -- see the note on
// askControlPlane about a connect that reports success with nothing behind it.
void tst_QMdmmServer::controlConnectionThatSaysNothing_isClosed()
{
    const std::uint16_t controlPort = freePort();

    QProcess process;
    process.start(QString::fromLatin1(QMDMMSERVER_EXECUTABLE), {u"-t"_s, u"off"_s, u"-l"_s, u"off"_s, u"-w"_s, u"off"_s, u"--control-port"_s, QString::number(controlPort)});
    if (!process.waitForStarted(serverStartWithinMs))
        qFatal("the executable under test did not start");

    const auto stopProcess [[maybe_unused]] = qScopeGuard([&process] { stopRun(process); });

    QString diagnosis;
    const QByteArray answer = askControlPlane(process, controlPort, QByteArray("GET /status HTTP/1.0\r\n\r\n"), &diagnosis);
    QVERIFY2(answer.startsWith(QByteArray("HTTP/1.0 200 ")), qPrintable(diagnosis));

    QTcpSocket silent;
    silent.connectToHost(QHostAddress::LocalHost, controlPort);

    // The connect is read against the port it landed on, not against its own success, for the
    // reason askControlPlane spells out: Qt reports a connection to a port with no listener as
    // one that was made, with no peer.
    //
    // What the connect to the silent peer is given, in milliseconds. It is a loopback handshake
    // against a plane known to be serving, so it lands at once; the case takes about 5.2 s here,
    // most of it the run's own silence deadline being watched below. The runner suite line
    // is 6.20 s on ubuntu-latest Release up to 13.12 s on windows-latest Debug (run 51404444314).
    constexpr int silentPeerConnectWithinMs = 5000;

    QVERIFY(silent.waitForConnected(silentPeerConnectWithinMs));
    QCOMPARE(silent.peerPort(), controlPort);
    QCOMPARE(silent.state(), QAbstractSocket::ConnectedState);

    // Nothing is written from here on. The wait is well past the run's own deadline, so a
    // connection still open at the end of it is one the run never let go of. What the silent
    // peer is given to be let go of, in milliseconds: the run's silence deadline on the control
    // plane is 5 s (controlRequestTimeout in qmdmmserver_p.cpp), so this sits well past the
    // deadline it has to outlast. The case takes about 5.1 s here, most of it that deadline
    // being watched; the runner suite line is 6.20 s on ubuntu-latest Release up to 13.12 s on
    // windows-latest Debug (run 51404444314).
    constexpr int silentPeerDisconnectWithinMs = 20000;
    QVERIFY2(silent.waitForDisconnected(silentPeerDisconnectWithinMs), "the control plane held a connection that never asked anything");
    QVERIFY(silent.state() != QAbstractSocket::ConnectedState);

    // And nothing was said to the peer either: what closed the connection is the deadline, not an
    // answer to a request that was never sent.
    QCOMPARE(silent.bytesAvailable(), std::int64_t(0));

    // What ended was the connection, not the run: a run that had gone away would close the socket
    // just as well, so the plane is asked again and has to answer. This is also what says the
    // deadline is per connection rather than a shutdown of the plane.
    QCOMPARE(process.state(), QProcess::Running);
    const QByteArray again = askControlPlane(process, controlPort, QByteArray("GET /status HTTP/1.0\r\n\r\n"), &diagnosis);
    QVERIFY2(again.startsWith(QByteArray("HTTP/1.0 200 ")), qPrintable(diagnosis));
}

// The plane binds the loopback address rather than every address, so the machine's own number is
// not a way in. That claim had only ever been checked by opening the plane and reading a socket
// table by hand -- a check nobody repeats. Here the run is asked over the address the machine has
// besides loopback, and the answer has to be silence.
//
// The address is read off the interface list rather than written down, so what is asked is the
// machine's own number. A host whose only address is loopback (a container without a network, a
// machine with its interfaces down) has nothing to ask, and the case skips rather than pass on a
// check it did not make.
void tst_QMdmmServer::controlPlaneIsOnlyReachableOnLoopback()
{
    QHostAddress elsewhere;
    const QList<QHostAddress> addresses = QNetworkInterface::allAddresses();
    for (const QHostAddress &address : addresses) {
        if (address.isLoopback() || address.protocol() != QAbstractSocket::IPv4Protocol)
            continue;
        elsewhere = address;
        break;
    }

    if (elsewhere.isNull())
        QSKIP("this host has no address besides loopback, so there is no second way in to ask about");

    const std::uint16_t controlPort = freePort();

    QProcess process;
    process.start(QString::fromLatin1(QMDMMSERVER_EXECUTABLE), {u"-t"_s, u"off"_s, u"-l"_s, u"off"_s, u"-w"_s, u"off"_s, u"--control-port"_s, QString::number(controlPort)});
    if (!process.waitForStarted(serverStartWithinMs))
        qFatal("the executable under test did not start");

    const auto stopProcess [[maybe_unused]] = qScopeGuard([&process] { stopRun(process); });

    // The plane is known to be serving before the other address is tried: a run that had not
    // reached its listener yet would be silent on every address, which is the reading this case
    // has to tell apart from a plane that is bound to loopback only.
    QString diagnosis;
    const QByteArray answer = askControlPlane(process, controlPort, QByteArray("GET /status HTTP/1.0\r\n\r\n"), &diagnosis);
    QVERIFY2(answer.startsWith(QByteArray("HTTP/1.0 200 ")), qPrintable(diagnosis));

    QTcpSocket other;
    other.connectToHost(elsewhere, controlPort);

    // Judged on the port the connection landed on, not on whether the connect call reported
    // success: Qt reports a connection to a port with no listener as one that was made, with no
    // peer behind it (see the note on askControlPlane).
    //
    // What the connect to the machine's other address is given, in milliseconds. The address is
    // expected to be refused, so the wait covers a refused attempt; the case takes about 0.15 s
    // here. The runner suite line is 6.20 s on ubuntu-latest Release up to 13.12 s on
    // windows-latest Debug (run 51404444314).
    constexpr int elsewhereConnectWithinMs = 2000;

    const bool reached = other.waitForConnected(elsewhereConnectWithinMs) && other.peerPort() == controlPort;
    QVERIFY2(!reached, qPrintable(u"the control plane answered on %1, which is not the loopback address"_s.arg(elsewhere.toString())));
}

QTEST_GUILESS_MAIN(tst_QMdmmServer)
#include "tst_qmdmmserver.moc"

// NOLINTEND
