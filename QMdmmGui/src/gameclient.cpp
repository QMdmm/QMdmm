// SPDX-License-Identifier: AGPL-3.0-or-later

#include "gameclient.h"

#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QJsonObject>
#include <QProcess>
#include <QStandardPaths>
#include <QVariantMap>

#include <QMdmmAgent>
#include <QMdmmLogicConfiguration>
#include <QMdmmSessionConfiguration>

using namespace Qt::StringLiterals;

// Bridge between the QML GUI and the networking / core engine: owns the human
// Client, the QMdmmServer process a local game runs on, and the QMdmmBot
// processes that fill the other seats (so a single user can fill a room and
// actually play a full match), and exposes a QML-friendly view of the
// synchronized Room model.

namespace {
// The local socket a local game's server listens on, handed out by QMdmmGameClient::
// serverSocketName. It is the server's own default (ServerConfiguration::defaults), and a name
// with no "://" in it is how the networking layer is told to reach a local socket
// (SocketP::typeByConnectAddr). The server below is never told which name to listen on, so this
// is a second copy of the server's own name -- and the GUI test is what holds the two together.
constexpr char LOCAL_SOCKET_NAME[] = "QMdmm";

// The sizes the scene draws text at, in the units main.qml lays the scene out in (see the note
// on their accessors in the header). Body text is a label or a paragraph; a button's own text
// is larger than that, and the element that shows it scales it down further where the label
// would not fit.
constexpr int BodyFontPixelSize = 22;
constexpr int ButtonFontPixelSize = 40;

// How long a program a local game runs gets to appear and to go away again before the bridge
// stops waiting for it. The server is what the game is played on and the bots are what fill its
// seats, so the two of them are watched over the same clock.
constexpr int ProcessStartTimeoutMs = 5000;
constexpr int ProcessShutdownTimeoutMs = 5000;

// The beat a record is played at when it carries no pace of its own, in milliseconds per packet,
// handed out by QMdmmGameClient::setRecordSpeed. A record written with the instant of each packet
// carries one, and is played at the distances between them rather than at this (see
// QMdmmNetworking::Client::nextReplayInterval); a record written before that says nothing about when
// its packets were played, so somebody has to choose a beat for it, and this is one a round can be
// followed at. The speeds the window offers are divisions of it.
constexpr int RecordPaceMs = 100;

// The two programs a local game runs as child processes, named the way the build tree and the
// packages lay them out. The number in each name is the Qt major version, as in the target
// names; the executable it points at may carry a version suffix of its own.
constexpr char SERVER_PROGRAM[] = "QMdmmServer6";
constexpr char BOT_PROGRAM[] = "QMdmmBot6";

// A process a local game started has no business outliving the game it belongs to: it is asked to
// go, and the bridge waits for it to be gone rather than leaving it to the next game, which would
// find the local socket name taken by it.
void stopProcess(QProcess *process)
{
    if (process == nullptr)
        return;

    if (process->state() != QProcess::NotRunning) {
        process->terminate();
        if (!process->waitForFinished(ProcessShutdownTimeoutMs))
            process->kill();
        process->waitForFinished(ProcessShutdownTimeoutMs);
    }

    delete process;
}
} // namespace

QMdmmGameClient::QMdmmGameClient(QObject *parent)
    : QObject(parent)
    , m_human(nullptr)
    , m_serverProcess(nullptr)
    , m_childrenAreStopping(false)
    , m_room(nullptr)
    , m_state(GameState::Start)
    , m_connectionState(ConnectionState::Disconnected)
    , m_playerCount(3)
    , m_recordOpen(false)
    , m_recordPaused(false)
    , m_recordSpeed(1)
    , m_managedDeclared(false)
{
}

QMdmmGameClient::~QMdmmGameClient()
{
    reset();
}

void QMdmmGameClient::reset()
{
    stopBots();

    // The room mirror is given up, and said to be gone, before the client that owns the room is
    // taken away: the view holds the players the room owns, so a room that dies under a card
    // leaves that card reading players that no longer exist -- which takes the process down. The
    // player list cannot change once the mirror is gone, so this is the one announcement of it.
    m_room = nullptr;
    emit playersChanged();

    delete m_human;
    m_human = nullptr;

    // A record went with the client that held it, so there is no pace left to drive. Said before
    // the rest of the teardown rather than after it: what reads this is a menu, and a menu entry
    // for a replay that is already gone is the state this is here to avoid.
    if (m_recordOpen) {
        m_recordOpen = false;
        m_recordPaused = false;
        emit recordOpenChanged();
    }

    stopLocalServer();

    m_localName.clear();
    m_localScreen.clear();
    m_screenNames.clear();
    m_agentStates.clear();
    m_managedDeclared = false;
    m_chat.clear();
    m_logicConfiguration.clear();

    // Nothing is connected once the client is gone, and nothing is being retried either: whoever
    // asked for it is about to say what comes next (startLocalGame / connectOnline move it to
    // Connecting, disconnectAll leaves it here).
    setConnectionState(ConnectionState::Disconnected);

    emit agentStatesChanged();
    emit chatLogChanged();
    emit logicConfigurationChanged();
    emit requestTimeoutSecondsChanged();
}

void QMdmmGameClient::stopBots()
{
    // Taking the bots down is this bridge's own doing, not a bot that went away on its own: the
    // watch is told so for the length of it (see watchChildProcess), or every game that ends --
    // and every game replaced by the next one -- would report its own bots as failures.
    m_childrenAreStopping = true;
    const QList<QProcess *> bots = m_bots;
    m_bots.clear();
    for (QProcess *bot : bots)
        stopProcess(bot);
    m_childrenAreStopping = false;
}

void QMdmmGameClient::stopLocalServer()
{
    // Same as the bots above, for the server: a game ending is not a server failing.
    m_childrenAreStopping = true;
    stopProcess(m_serverProcess);
    m_serverProcess = nullptr;
    m_childrenAreStopping = false;
}

void QMdmmGameClient::watchChildProcess(QProcess *process, const QString &failure, bool leavesAfterItsMatch)
{
    // A program a local game runs is wanted for as long as the game lasts: the server is what the
    // game is played on and the bots are what fill its seats, so one that is gone has taken the
    // floor out from under a game the view is still showing. Saying so is what the strip is for,
    // and it is the same strip the notices that the bot or the local server program was not found
    // land on (see startLocalGame / addBot). A bot's share of that is one match rather than the
    // whole game; the finished() handler below is where a server's lifetime and a bot's are told
    // apart.
    //
    // A program that never started is not watched: whoever started it reports that itself (the
    // waitForStarted right after each start()), and there is nothing left to watch. Everything
    // else a program can do short of that ends in finished() -- a normal exit, a crash, a signal.
    connect(process, &QProcess::errorOccurred, this, [this, failure](QProcess::ProcessError error) {
        if (m_childrenAreStopping || error == QProcess::FailedToStart)
            return;
        setStatusMessage(failure);
    });
    connect(process, &QProcess::finished, this, [this, failure, leavesAfterItsMatch](int exitCode, QProcess::ExitStatus exitStatus) {
        if (m_childrenAreStopping)
            return;
        // A bot's run is one match (see QMdmmBot/src/main.cpp), and it leaves with code 0 in two
        // cases: when the match it was started for ends, and when it is asked to stop -- its
        // signal handler says so on stderr and leaves with 0 as well. So a bot leaving with 0
        // reads as "played out, or told to stop" and never as a seat that failed. Everything else
        // either program can do -- a crash, a signal it did not handle, any other code -- is still
        // said, and so is any way of leaving at all for the server, which serves every match
        // rather than one of them.
        if (leavesAfterItsMatch && exitStatus == QProcess::NormalExit && exitCode == 0)
            return;
        setStatusMessage(failure);
    });
}

QVariantList QMdmmGameClient::players() const
{
    QVariantList ret;
    if (m_room == nullptr)
        return ret;
    const QList<QMdmmCore::Player *> ps = m_room->players();
    ret.reserve(ps.size());
    for (QMdmmCore::Player *p : ps)
        ret.append(QVariant::fromValue(static_cast<QObject *>(p)));
    return ret;
}

QString QMdmmGameClient::gameState() const
{
    switch (m_state) {
    case GameState::Start:
        return u"start"_s;
    case GameState::Lobby:
        return u"lobby"_s;
    case GameState::Playing:
        return u"playing"_s;
    case GameState::GameOver:
        return u"gameover"_s;
    }
    return u"start"_s;
}

QString QMdmmGameClient::connectionState() const
{
    switch (m_connectionState) {
    case ConnectionState::Disconnected:
        return u"disconnected"_s;
    case ConnectionState::Connecting:
        return u"connecting"_s;
    case ConnectionState::Connected:
        return u"connected"_s;
    }
    return u"disconnected"_s;
}

QString QMdmmGameClient::localName() const
{
    return m_localName;
}

QVariantList QMdmmGameClient::chatLog() const
{
    return m_chat;
}

QVariantMap QMdmmGameClient::agentStates() const
{
    QVariantMap ret;
    for (QHash<QString, QMdmmCore::Data::AgentState>::const_iterator it = m_agentStates.constBegin(); it != m_agentStates.constEnd(); ++it)
        ret.insert(it.key(), static_cast<int>(it.value()));
    return ret;
}

QVariantMap QMdmmGameClient::logicConfiguration() const
{
    return m_logicConfiguration;
}

QString QMdmmGameClient::statusMessage() const
{
    return m_status;
}

int QMdmmGameClient::playerCount() const
{
    return m_playerCount;
}

void QMdmmGameClient::setPlayerCount(int n)
{
    n = qBound(1, n, 6);
    if (n == m_playerCount)
        return;
    m_playerCount = n;
    emit playerCountChanged();
}

QString QMdmmGameClient::serverProgram() const
{
    return m_serverProgram;
}

QString QMdmmGameClient::botProgram() const
{
    return m_botProgram;
}

void QMdmmGameClient::setProgramPaths(const QString &serverProgram, const QString &botProgram)
{
    const QString server = locateProgram(QString::fromLatin1(SERVER_PROGRAM), serverProgram);
    const QString bot = locateProgram(QString::fromLatin1(BOT_PROGRAM), botProgram);
    if (server == m_serverProgram && bot == m_botProgram)
        return;
    m_serverProgram = server;
    m_botProgram = bot;
    emit programPathsChanged();
}

QString QMdmmGameClient::serverSocketName()
{
    return QString::fromLatin1(LOCAL_SOCKET_NAME);
}

int QMdmmGameClient::stateMaskOnline() const
{
    return static_cast<int>(QMdmmCore::Data::StateMaskOnline);
}

int QMdmmGameClient::stateMaskBot() const
{
    return static_cast<int>(QMdmmCore::Data::StateMaskBot);
}

int QMdmmGameClient::stateMaskTrust() const
{
    return static_cast<int>(QMdmmCore::Data::StateMaskTrust);
}

int QMdmmGameClient::fontSizeBody() const
{
    return BodyFontPixelSize;
}

int QMdmmGameClient::fontSizeButton() const
{
    return ButtonFontPixelSize;
}

int QMdmmGameClient::requestTimeoutSeconds() const
{
    if (m_room == nullptr)
        return QMdmmCore::SessionConfiguration::defaults().requestTimeout();
    return m_room->sessionConfiguration().requestTimeout();
}

QString QMdmmGameClient::locateProgram(const QString &programName, const QString &explicitPath)
{
    // A path given on the command line is the one the user asked for, whether or not there is
    // anything at it: reporting a path that leads nowhere is the job of whatever starts the
    // program.
    if (!explicitPath.isEmpty())
        return explicitPath;

    // Otherwise look next to this program. That is where both installed layouts keep the
    // three of them: the bundle carries the command line programs next to this one, and the
    // plain shape puts all three in one bin/. A build tree keeps them in one bin/ too, but on
    // macOS the bundle puts this program three levels down inside it, so the second candidate
    // covers that shape. The lookup is left to QStandardPaths rather than done by hand, so
    // that each name is tried with the suffix the platform runs and taken only if it is
    // executable.
    const QDir dir(QCoreApplication::applicationDirPath());
    const QDir above(dir.filePath(u"../../../"_s));
    const QStringList candidates {
        dir.absolutePath(),
        above.absolutePath(),
    };
    for (const QString &candidate : candidates) {
        const QString found = QStandardPaths::findExecutable(programName, {candidate});
        if (found.isEmpty())
            continue;
        // TODO: a program found this way, unlike one named on the command line, has not been
        // vouched for by the user; verify its signature before starting it.
        return found;
    }

    return {};
}

void QMdmmGameClient::setGameState(GameState s)
{
    if (s == m_state)
        return;
    m_state = s;
    emit gameStateChanged();
}

void QMdmmGameClient::setConnectionState(ConnectionState s)
{
    if (s == m_connectionState)
        return;
    m_connectionState = s;
    emit connectionStateChanged();
}

void QMdmmGameClient::setStatusMessage(const QString &msg)
{
    if (msg == m_status)
        return;
    m_status = msg;
    emit statusMessageChanged(msg);
}

void QMdmmGameClient::setLogicConfiguration(const QMdmmCore::LogicConfiguration &conf)
{
    // Read the rules through the getters rather than off the stored object: a rule the server
    // left out is answered from LogicConfiguration::defaults(), which is the same answer the
    // engine plays by -- so the view can never disagree with the match.
    QVariantMap rules;
    rules.insert(u"initialKnifeDamage"_s, conf.initialKnifeDamage());
    rules.insert(u"maximumKnifeDamage"_s, conf.maximumKnifeDamage());
    rules.insert(u"initialHorseDamage"_s, conf.initialHorseDamage());
    rules.insert(u"maximumHorseDamage"_s, conf.maximumHorseDamage());
    rules.insert(u"initialMaxHp"_s, conf.initialMaxHp());
    rules.insert(u"maximumMaxHp"_s, conf.maximumMaxHp());
    rules.insert(u"punishHpModifier"_s, conf.punishHpModifier());
    rules.insert(u"punishHpRoundStrategy"_s, static_cast<int>(conf.punishHpRoundStrategy()));
    rules.insert(u"zeroHpAsDead"_s, conf.zeroHpAsDead());
    rules.insert(u"enableLetMove"_s, conf.enableLetMove());
    rules.insert(u"canBuyOnlyInInitialCity"_s, conf.canBuyOnlyInInitialCity());

    if (rules == m_logicConfiguration)
        return;

    m_logicConfiguration = rules;
    emit logicConfigurationChanged();
}

QMdmmCore::Player *QMdmmGameClient::localPlayer() const
{
    if (m_room == nullptr || m_localName.isEmpty())
        return nullptr;
    return m_room->player(m_localName);
}

QString QMdmmGameClient::screenName(const QString &playerName) const
{
    return m_screenNames.value(playerName, playerName);
}

bool QMdmmGameClient::isYou(const QString &playerName) const
{
    return playerName == m_localName;
}

QString QMdmmGameClient::placeName(int place) const
{
    if (place == QMdmmCore::Data::Village)
        return tr("Village");
    return tr("City %1").arg(place);
}

void QMdmmGameClient::wireClient(QMdmmNetworking::Client *client)
{
    // The client's own agent is the controller the operation side drives: incoming requests
    // arrive on it as xxxRequested signals, notifications as xxxNotified signals, and replies /
    // speech are sent back through the same agent.
    QMdmmNetworking::Agent *agent = client->agent();

    // request signals -> re-emit for QML, unless the player is managed and the request is given up
    // on its behalf instead (see requestIsForTheHuman)
    connect(agent, &QMdmmNetworking::Agent::rockPaperScissorsRequested, this, [this](const QStringList &playerNames, int strivedOrder) {
        if (requestIsForTheHuman())
            emit requestRockPaperScissors(playerNames, strivedOrder);
    });
    connect(agent, &QMdmmNetworking::Agent::actionOrderRequested, this, [this](const QList<int> &remainedOrders, int maximumOrder, int selectionNum) {
        if (requestIsForTheHuman())
            emit requestActionOrder(remainedOrders, maximumOrder, selectionNum);
    });
    connect(agent, &QMdmmNetworking::Agent::actionRequested, this, [this](int currentOrder) {
        if (requestIsForTheHuman())
            emit requestAction(currentOrder);
    });
    connect(agent, &QMdmmNetworking::Agent::upgradeRequested, this, [this](int remainingTimes) {
        if (requestIsForTheHuman())
            emit requestUpgrade(remainingTimes);
    });

    // notify signals -> re-emit (and keep the local view in sync)
    connect(agent, &QMdmmNetworking::Agent::configurationNotified, this, [this]() {
        if (m_room != nullptr) {
            setLogicConfiguration(m_room->logicConfiguration());
            emit requestTimeoutSecondsChanged();
        }
    });
    // A player joining is also the one moment a card needs more than the state: the display name
    // travels with the initial state here, and the room's own signals follow. The state map is
    // written again by the client's state signal below, with the same value.
    connect(agent, &QMdmmNetworking::Agent::playerAddNotified, this, [this](const QString &playerName, const QString &screenName, const QMdmmCore::Data::AgentState &agentState) {
        m_screenNames.insert(playerName, screenName);
        m_agentStates.insert(playerName, agentState);
        emit agentStatesChanged();
        emit playerAdded(playerName, screenName, static_cast<int>(agentState));
        emit playersChanged();
    });
    connect(agent, &QMdmmNetworking::Agent::playerRemoveNotified, this, [this](const QString &playerName) {
        m_screenNames.remove(playerName);
        m_agentStates.remove(playerName);
        emit agentStatesChanged();
        emit playerRemoved(playerName);
        emit playersChanged();
    });
    connect(agent, &QMdmmNetworking::Agent::gameStartNotified, this, [this]() {
        setGameState(GameState::Playing);
        emit gameStart();
    });
    connect(agent, &QMdmmNetworking::Agent::roundStartNotified, this, [this]() { emit roundStart(); });
    connect(agent, &QMdmmNetworking::Agent::roundOverNotified, this, [this]() { emit roundOver(); });
    connect(agent, &QMdmmNetworking::Agent::rockPaperScissorsNotified, this, [this](const QHash<QString, QMdmmCore::Data::RockPaperScissors> &replies) {
        QVariantMap m;
        for (QHash<QString, QMdmmCore::Data::RockPaperScissors>::const_iterator it = replies.constBegin(); it != replies.constEnd(); ++it)
            m.insert(it.key(), static_cast<int>(it.value()));
        emit rpsResult(m);
    });
    connect(agent, &QMdmmNetworking::Agent::actionOrderNotified, this, [this](const QStringList &result) {
        QVariantMap m;
        for (int i = 0; i < result.size(); ++i)
            m.insert(QString::number(i + 1), result.at(i));
        emit actionOrderResult(m);
    });
    connect(agent, &QMdmmNetworking::Agent::actionNotified, this, [this](const QString &playerName, QMdmmCore::Data::Action action, const QString &toPlayer, int toPlace) {
        emit actionResult(playerName, static_cast<int>(action), toPlayer, toPlace);
    });
    connect(agent, &QMdmmNetworking::Agent::upgradeNotified, this, [this](const QHash<QString, QList<QMdmmCore::Data::UpgradeItem>> &upgrades) {
        QVariantMap m;
        for (QHash<QString, QList<QMdmmCore::Data::UpgradeItem>>::const_iterator it = upgrades.constBegin(); it != upgrades.constEnd(); ++it) {
            QVariantList l;
            l.reserve(it.value().size());
            for (QMdmmCore::Data::UpgradeItem u : it.value())
                l.append(static_cast<int>(u));
            m.insert(it.key(), l);
        }
        emit upgradeResult(m);
    });
    connect(agent, &QMdmmNetworking::Agent::gameOverNotified, this, [this](const QStringList &winners) {
        setGameState(GameState::GameOver);
        emit gameOver(winners);
    });
    connect(agent, &QMdmmNetworking::Agent::speakNotified, this, [this](const QString &playerName, const QString &content) {
        QVariantMap entry;
        entry.insert(u"name"_s, playerName);
        entry.insert(u"screen"_s, screenName(playerName));
        entry.insert(u"content"_s, content);
        // Bounded like the match log the scene keeps: a long match would otherwise grow the chat
        // log without end. The oldest line goes first, so the page shows the latest talk.
        m_chat.append(entry);
        while (m_chat.size() > 200)
            m_chat.removeFirst();
        emit chatLogChanged();
    });
    // A connection that was lost or refused, reported as soon as it is known, and the give-up
    // notice that follows it once the automatic reconnect has spent its retries, arrive here,
    // and what the screen says for either is this module's own wording: what they carry
    // is English out of somebody else's catalogue -- "Connection refused" and the like from Qt,
    // "Reconnect failed" from the client -- and none of that was ever extracted into the
    // translations this program ships. So the reason goes to the log, where English is what a
    // reader of a log wants and where it is still there to be looked at, and the screen gets a
    // line that can be translated. The lost connection and the reconnect that has spent its
    // retries are different things to say, so each gets its own line: that the connection is
    // gone, and that it is not coming back on its own.
    //
    // Not while this bridge is running a server of its own. A local game points its client at the
    // socket in the same breath as spawning the server, so the first attempt is refused there by
    // design and the client retries on its own (see startLocalGame): a line shown then would be
    // an error on the screen of a game that is starting up normally, and a line logged then would
    // be the same false alarm in a place that keeps it longer. So the log keeps the same rule as
    // the screen and says nothing either. A local game that really does lose its server is still
    // reported: on the strip by this bridge's own watch of that process, and in the log by the
    // give-up notice, which is where retries having run out is written.
    connect(client, &QMdmmNetworking::Client::socketConnectionLost, this, [this](const QString &errorString) {
        // The client is retrying on its own from here, so the connection is being made again rather
        // than gone -- a local game's drop included, which is why this is read before the guard
        // below decides whether the drop is also said on the screen.
        setConnectionState(ConnectionState::Connecting);
        if (m_serverProcess != nullptr)
            return;
        qWarning("the connection to the server was lost: %s", qUtf8Printable(errorString));
        emit errorOccurred(tr("The server could not be reached, or the connection to it was lost"));
    });
    // This one arrives only when the automatic reconnect has given up -- it has spent its retries,
    // or found the host unconnectable at all -- rather than on an attempt a retry may still
    // rescue, so it is a failure whichever kind of game it is in, and it is written to the log and
    // the screen alike, a local game included.
    connect(client, &QMdmmNetworking::Client::socketErrorDisconnected, this, [this](const QString &errorString) {
        qWarning("the retries ran out: %s", qUtf8Printable(errorString));
        setStatusMessage(tr("Disconnected"));
        setConnectionState(ConnectionState::Disconnected);
        emit errorOccurred(tr("The connection to the server could not be restored"));
    });
    // The handshake is through and this side has signed in -- on a first connection exactly as on
    // one the client retried its way back to (see Client::socketReconnectSucceeded). It is the only
    // notice that says the connection is really up: the socket connecting and the sign-in packet
    // leaving are both earlier than the server having answered, and gameState moves to Lobby before
    // any of that has started.
    connect(client, &QMdmmNetworking::Client::socketReconnectSucceeded, this, [this]() { setConnectionState(ConnectionState::Connected); });

    // The state map the player cards read follows one channel for every player, this one included:
    // the state the server reports (a drop, a reconnect, the flag it applied). A declaration made
    // here (see setManaged) reaches this map through that report as well, and the shadow this
    // side keeps of its own declaration is settled from it too: the server owns the state, so a
    // flag it turns back off ends up off here. The other writers are the room signals that report
    // a player appearing or leaving -- playerAddNotified and playerRemoveNotified above -- and
    // they carry the same values at those moments.
    connect(client, &QMdmmNetworking::Client::agentStateChanged, this, [this](const QString &playerName, const QMdmmCore::Data::AgentState &agentState) {
        m_agentStates.insert(playerName, agentState);
        if (playerName == m_localName)
            m_managedDeclared = agentState.testFlag(QMdmmCore::Data::StateMaskTrust);
        emit agentStatesChanged();
    });
}

void QMdmmGameClient::addBot(const QString &name)
{
    // A seat other than the human's is held by a QMdmmBot process of its own -- the same program
    // a player would start by hand -- pointed at the room's local socket and told what to call
    // itself. Which style it plays is left to the program's own default rather than spelled out
    // here, so a bot seat is exactly what a bot started by hand is.
    //
    // Filling the seats is the first moment that program is wanted, so it is the first moment a
    // missing one is worth reporting (see setProgramPaths). Reporting it here rather than before
    // the game is what leaves the rest of the game standing when a seat cannot be filled. A
    // program that was never found is not started at all; one that was named but leads nowhere is
    // the failure start() reports below.
    if (m_botProgram.isEmpty()) {
        setStatusMessage(tr("The bot program was not found, so the seat cannot be filled"));
        return;
    }

    QProcess *bot = new QProcess(this);
    bot->setProgram(m_botProgram);
    bot->setArguments({u"--host"_s, serverSocketName(), u"--name"_s, name});
    watchChildProcess(bot, tr("A bot stopped"), /* leavesAfterItsMatch = */ true);
    bot->start();
    if (!bot->waitForStarted(ProcessStartTimeoutMs)) {
        setStatusMessage(tr("Failed to start a bot"));
        delete bot;
        return;
    }

    m_bots.append(bot);
}

void QMdmmGameClient::startLocalGame(const QString &playerName)
{
    reset();

    // A local game runs on a server of its own -- a QMdmmServer process, the same program a
    // player would start by hand. Asking for a local game is the first moment that program is
    // wanted, so it is the first moment a missing one is worth reporting (see setProgramPaths).
    // A missing bot program is reported at the seat it would fill instead (see addBot).
    if (m_serverProgram.isEmpty()) {
        setStatusMessage(tr("The local server program was not found, so a local game cannot be started"));
        return;
    }

    // The room has the size the player asked for; everything else is the server's own defaults,
    // and so are its transports -- the local socket the clients below use is one of them.
    m_serverProcess = new QProcess(this);
    m_serverProcess->setProgram(m_serverProgram);
    m_serverProcess->setArguments({u"--players"_s, QString::number(m_playerCount)});
    watchChildProcess(m_serverProcess, tr("The local server stopped"));
    m_serverProcess->start();
    if (!m_serverProcess->waitForStarted(ProcessStartTimeoutMs)) {
        setStatusMessage(tr("Failed to start the local server"));
        stopLocalServer();
        return;
    }

    QMdmmNetworking::ClientConfiguration hc;
    hc.setScreenName(playerName.isEmpty() ? u"You"_s : playerName);
    m_human = new QMdmmNetworking::Client(hc, this);
    m_localName = m_human->objectName();
    m_localScreen = hc.screenName();
    m_room = m_human->room();
    wireClient(m_human);
    // A first connection that arrives before the server is listening is not a failure to act on:
    // the client retries on its own, so the clients may be pointed at the socket right away.
    m_human->connectToHost(serverSocketName(), QMdmmCore::Data::StateOnline);

    emit localNameChanged();
    setGameState(GameState::Lobby);
    setConnectionState(ConnectionState::Connecting);
    setStatusMessage(tr("Connected to local server, waiting for other players..."));

    // Filling a seat can fail on its own, and that failure is the last word on the strip: it is
    // reported after this point on purpose, so that a seat left empty is not talked over by the
    // line above.
    for (int i = 1; i < m_playerCount; ++i)
        addBot(u"Bot %1"_s.arg(i));
}

void QMdmmGameClient::connectOnline(const QString &host, const QString &playerName)
{
    reset();

    QMdmmNetworking::ClientConfiguration hc;
    hc.setScreenName(playerName.isEmpty() ? u"You"_s : playerName);
    m_human = new QMdmmNetworking::Client(hc, this);
    m_localName = m_human->objectName();
    m_localScreen = hc.screenName();
    m_room = m_human->room();
    wireClient(m_human);

    // The address is handed to the client as it is: which transport it names is the networking
    // layer's call (SocketP::typeByConnectAddr), and an address with no scheme names a local
    // socket. Writing a scheme in here would be a second, competing reading of the same string --
    // and the one that turns a local socket name into a hostname to look up.
    m_human->connectToHost(host.trimmed(), QMdmmCore::Data::StateOnline);

    emit localNameChanged();
    setGameState(GameState::Lobby);
    setConnectionState(ConnectionState::Connecting);
    setStatusMessage(tr("Connecting to server..."));
}

void QMdmmGameClient::disconnectAll()
{
    reset();
    setGameState(GameState::Start);
    setStatusMessage(tr("Disconnected"));
}

bool QMdmmGameClient::openRecord(const QString &filePath)
{
    reset();
    // What was on screen belonged to whatever was open before, and that is gone with the client. A
    // record that turns out to be one this window cannot show leaves it here, on the scene a run
    // starts on, rather than on the last game's.
    setGameState(GameState::Start);

    // Whose seat this window is, before the record is read: a record's lines are the whole room's
    // packets, and none of them says which of the seats is the one it was watched from (see
    // Client::viewOfRecord). Without it the scene would come up with no card marked as the player's
    // own, which reads as a game nobody is sitting in rather than as the view it is.
    const QString view = QMdmmNetworking::Client::viewOfRecord(filePath);
    if (view.isEmpty()) {
        setStatusMessage(tr("That file is not the record of a game, so there is nothing to show"));
        return false;
    }

    QMdmmNetworking::ClientConfiguration hc;
    m_human = new QMdmmNetworking::Client(hc, this);
    // Not the client's own objectName, which is a name this end would have signed in under: the
    // client never signs in for a record, and the seat is the one the record was written from. The
    // display name of that seat is not set here either -- it arrives with the record, as the
    // announcement the room made when the player joined.
    m_localName = view;
    m_room = m_human->room();
    wireClient(m_human);

    emit localNameChanged();

    // The state the scene needs while the record is read line by line: the notifications in it move
    // the bridge the same way the wire does, so the game start and the end of the match are reported
    // as they are replayed. What the scene ends on is where the game did.
    setGameState(GameState::Lobby);

    // The record is played rather than shown whole, and the beat is set before the record is taken
    // so that the first packet waits for it like every other (see pauseRecord). A record that turns
    // out to be unreadable leaves nothing to drive: beginReplay's refusal is the same one replay's
    // is, and the teardown below says the pace is gone again.
    //
    // The beat is the fallback: a record written with the instant of each packet plays at the
    // distances between them, and the speed divides those (see Client::setReplaySpeed). The pace and
    // the speed are both handed over before the record is taken, so the first wait is the one this
    // window asked for.
    m_recordOpen = true;
    m_recordPaused = false;
    emit recordOpenChanged();
    m_human->setReplaySpeed(m_recordSpeed);
    m_human->setReplayInterval(RecordPaceMs / m_recordSpeed);

    if (!m_human->beginReplay(filePath)) {
        // A record that could not be read whole is not a game to show half of: the room it left
        // behind is given up with the client, and the window goes back to where it started.
        reset();
        setGameState(GameState::Start);
        setStatusMessage(tr("The record could not be replayed"));
        return false;
    }

    // A record that stops before the game did is shown as far as it goes, not as a whole game: its
    // packets are what the file holds, and the status line says whether this window is showing a
    // game that ended or one that never got there.
    if (m_human->replayEndsWithTheGameOver())
        setStatusMessage(tr("Showing a recorded game"));
    else
        setStatusMessage(tr("Showing a record that stops before the game ended"));
    return true;
}

void QMdmmGameClient::pauseRecord()
{
    if (m_human == nullptr)
        return;

    // Nothing is handed over while the record is stopped, which is what a pace of zero means to a
    // replay: it is not a fast one (see QMdmmNetworking::Client::setReplayInterval).
    m_recordPaused = true;
    m_human->setReplayInterval(0);
}

void QMdmmGameClient::resumeRecord()
{
    if (m_human == nullptr)
        return;

    m_recordPaused = false;
    m_human->setReplaySpeed(m_recordSpeed);
    m_human->setReplayInterval(RecordPaceMs / m_recordSpeed);
}

bool QMdmmGameClient::stepRecord()
{
    // A step while the record is playing is one packet on top of the pace rather than instead of
    // it: the two are the same hand-over, and a viewer who asks for one asks for the next packet
    // now.
    return m_human != nullptr && m_human->stepReplay();
}

void QMdmmGameClient::setRecordSpeed(int speed)
{
    // The speeds the window offers, and no others: a beat from elsewhere would be one no entry in
    // the menu could stand for.
    if (speed != 1 && speed != 2 && speed != 4)
        return;

    m_recordSpeed = speed;

    // Asked for while the record is stopped, this is the speed it goes on at; asked for while it
    // plays, it takes effect from the next packet. The beat a record without instants waits and the
    // divisor a record with them waits by are set together, so that the two do not fall out of step.
    if (m_recordOpen && !m_recordPaused) {
        m_human->setReplaySpeed(m_recordSpeed);
        m_human->setReplayInterval(RecordPaceMs / m_recordSpeed);
    }
}

bool QMdmmGameClient::recordOpen() const
{
    return m_recordOpen;
}

bool QMdmmGameClient::requestIsForTheHuman()
{
    // A managed (entrusted) player does not answer for itself: the request is given up on its
    // behalf, and the server answers it with the same default reply a timeout gets, so the match
    // keeps moving with nobody at this keyboard. The player still stays connected, and what comes
    // back -- a random throw, DoNothing, the first of the offered action orders -- is broadcast
    // and shown like anyone else's. Only the asking stops.
    //
    // The upgrade point is spent all the same: the default reply there is an empty list, which
    // the logic replaces with its own fallback (D-036) -- every point spent, knife damage first.
    // Entrusting a player hands the choices over; it does not park the player for the round.
    //
    // Taken from what this side last declared rather than from the agent's own flag: the agent is
    // a mirror of the server's state, so it only moves when the server's report comes back, and a
    // request that arrives between the declaration and that report is just as much one to give up
    // on. The shadow follows the server's report as well, so a state the server settles differently
    // wins. See setManaged for the request that is already in flight when the flag goes on.
    if (m_human != nullptr && m_managedDeclared) {
        m_human->agent()->giveUpRequest();
        return false;
    }
    return true;
}

void QMdmmGameClient::replyRps(int rps)
{
    if (m_human != nullptr)
        m_human->agent()->rockPaperScissors(static_cast<QMdmmCore::Data::RockPaperScissors>(rps));
}

void QMdmmGameClient::replyActionOrder(const QVariantList &orders)
{
    if (m_human == nullptr)
        return;
    QList<int> ao;
    ao.reserve(orders.size());
    for (const QVariant &v : orders)
        ao.append(v.toInt());
    m_human->agent()->actionOrder(ao);
}

void QMdmmGameClient::yieldActionOrder(int selectionNum)
{
    // Yield the whole action-order negotiation: reply with a 0 sentinel for every
    // selection requested, telling the server to auto-assign whatever orders are
    // left. The reply must carry exactly `selectionNum` entries (one per selection),
    // and a 0 means "accept the leftover order and stop competing for it".
    if (m_human != nullptr && selectionNum > 0)
        m_human->agent()->actionOrder(QList<int>(selectionNum, 0));
}

void QMdmmGameClient::replyAction(int action, const QString &toPlayer, int toPlace)
{
    if (m_human != nullptr)
        m_human->agent()->action(static_cast<QMdmmCore::Data::Action>(action), toPlayer, toPlace);
}

void QMdmmGameClient::replyUpgrade(const QVariantList &items)
{
    if (m_human == nullptr)
        return;
    QList<QMdmmCore::Data::UpgradeItem> ups;
    ups.reserve(items.size());
    for (const QVariant &v : items)
        ups.append(static_cast<QMdmmCore::Data::UpgradeItem>(v.toInt()));
    m_human->agent()->upgrade(ups);
}

void QMdmmGameClient::speak(const QString &text)
{
    if (m_human != nullptr && !text.isEmpty())
        m_human->agent()->speak(text);
}

void QMdmmGameClient::giveUpRequest()
{
    // Null is the wire's "give up" marker and the agent drops it when no request is in flight (see
    // ClientP::sendRequestGivenUp), so a view that has already lost track of the request can call
    // this without checking anything first.
    if (m_human != nullptr)
        m_human->agent()->giveUpRequest();
}

void QMdmmGameClient::setManaged(bool managed)
{
    // Declared, not flipped here: the agent asks the server for the flag and its own state stays
    // the server's last report until the report of this change comes back (see
    // Agent::setManaged). The shadow this side keeps moves with the declaration, so requests that
    // arrive before that report are answered for as managed ones (see requestIsForTheHuman), and
    // the server settles it either way: the report reaches the same shadow and map, which is how a
    // flag the server turns back off ends up off here too. Nothing to declare while there is no
    // client.
    if (m_human == nullptr)
        return;

    m_managedDeclared = managed;
    m_human->agent()->setManaged(managed);

    // Handing the player over takes in the request that is already in flight, not only the ones
    // after it: give up on it now, so turning the flag on never leaves the match waiting for a
    // decision that this side has stopped making. With nothing in flight the give-up is a no-op
    // (see ClientP::sendRequestGivenUp), and the view is told to take down whatever it shows --
    // an overlay still asking for a request that has just been answered would be asking for a
    // decision that is no longer open.
    if (managed) {
        m_human->agent()->giveUpRequest();
        emit requestWithdrawn();
    }
}

QVariantList QMdmmGameClient::actionListFor(const QMdmmCore::Player *from) const
{
    QVariantList ret;
    if (from == nullptr || m_room == nullptr)
        return ret;

    const auto make = [](QMdmmCore::Data::Action a, const QString &label, const QString &target, int place) {
        QVariantMap m;
        m.insert(u"action"_s, static_cast<int>(a));
        m.insert(u"label"_s, label);
        m.insert(u"target"_s, target);
        m.insert(u"place"_s, place);
        return m;
    };

    if (from->alive())
        ret.append(make(QMdmmCore::Data::DoNothing, tr("Do nothing / rest"), QString(), -1));
    if (from->canBuyKnife())
        ret.append(make(QMdmmCore::Data::BuyKnife, tr("Buy knife"), QString(), -1));
    if (from->canBuyHorse())
        ret.append(make(QMdmmCore::Data::BuyHorse, tr("Buy horse"), QString(), -1));

    // The cities this room has are the seats it fills, and the room mirror is where that count is
    // read. The size handed to a local server says how many players that server is to start with,
    // which is not the size of a room this side joined: a room of five would be missing its last
    // cities, and a room of two entered from a bridge set to six would offer cities that are not
    // there. The engine refuses such a place on its own -- Player::canMove() and canLetMove() ask
    // the room for the cities it has -- so the count is read here for what the screen offers, not
    // for what the engine would accept. The players in the mirror are the seats while a game is
    // being played: one who disconnects then keeps the seat and no removal is sent, while one who
    // leaves before the room is full leaves the mirror and the room together.
    const int seats = static_cast<int>(m_room->players().size());

    const int here = from->place();
    // Move to any adjacent place (Village <-> one city).
    for (int to = 0; to <= seats; ++to) {
        if (to == here)
            continue;
        if (QMdmmCore::Data::isPlaceAdjacent(here, to) && from->canMove(to))
            ret.append(make(QMdmmCore::Data::Move, tr("Move to %1").arg(placeName(to)), QString(), to));
    }

    for (const QMdmmCore::Player *other : m_room->players()) {
        if (other == from || !other->alive())
            continue;
        const QString screen = screenName(other->objectName());
        if (from->canSlash(other))
            ret.append(make(QMdmmCore::Data::Slash, tr("Slash %1").arg(screen), other->objectName(), -1));
        if (from->canKick(other))
            ret.append(make(QMdmmCore::Data::Kick, tr("Kick %1").arg(screen), other->objectName(), -1));
        for (int to = 0; to <= seats; ++to) {
            if (to == other->place())
                continue;
            if (QMdmmCore::Data::isPlaceAdjacent(other->place(), to) && from->canLetMove(other, to))
                ret.append(make(QMdmmCore::Data::LetMove, tr("Move %1 to %2").arg(screen, placeName(to)), other->objectName(), to));
        }
    }
    return ret;
}

QVariantList QMdmmGameClient::getActionOptions() const
{
    return actionListFor(localPlayer());
}

QVariantList QMdmmGameClient::getUpgradeOptions() const
{
    QVariantList ret;
    const QMdmmCore::Player *p = localPlayer();
    if (p == nullptr)
        return ret;

    // What an item still has to give comes with it: a point placed past that is part of a list the
    // core turns down and then spends itself (see Logic::upgradeReply), so the page has to know the
    // bound to keep inside it. `preferred` names the item that page's Default button spends on
    // first, read off the core's own numbering here rather than spelled out by the page.
    auto add = [&](QMdmmCore::Data::UpgradeItem item, const QString &label, int remaining) {
        QVariantMap m;
        m.insert(u"item"_s, static_cast<int>(item));
        m.insert(u"label"_s, label);
        m.insert(u"remaining"_s, remaining);
        m.insert(u"preferred"_s, item == QMdmmCore::Data::UpgradeMaxHp);
        ret.append(m);
    };
    if (p->canUpgradeKnife())
        add(QMdmmCore::Data::UpgradeKnife, tr("Upgrade knife damage"), p->upgradeKnifeRemainingTimes());
    if (p->canUpgradeHorse())
        add(QMdmmCore::Data::UpgradeHorse, tr("Upgrade horse damage"), p->upgradeHorseRemainingTimes());
    if (p->canUpgradeMaxHp())
        add(QMdmmCore::Data::UpgradeMaxHp, tr("Upgrade max HP"), p->upgradeMaxHpRemainingTimes());
    return ret;
}
