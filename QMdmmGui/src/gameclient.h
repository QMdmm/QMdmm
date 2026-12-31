// SPDX-License-Identifier: AGPL-3.0-or-later

#ifndef QMDMMGUI_GAMECLIENT_H_
#define QMDMMGUI_GAMECLIENT_H_

#include <QHash>
#include <QObject>
#include <QProcess>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>
#include <cstdint>

#include <QMdmmClient>
#include <QMdmmPlayer>
#include <QMdmmRoom>

QMDMM_EXPORT_NAME(QMdmmGameClient)

class QMdmmGameClient : public QObject
{
    Q_OBJECT

    Q_PROPERTY(QVariantList players READ players NOTIFY playersChanged)
    Q_PROPERTY(QString gameState READ gameState NOTIFY gameStateChanged)
    // Where the connection to a server stands right now: "connecting" while a connection is being
    // made or retried, "connected" once the handshake is through and this side has signed in, and
    // "disconnected" when nothing is connected and nothing is being retried. Unlike statusMessage,
    // which the strip keeps as a history of what was said, this is the current state alone -- a
    // page that shows it replaces the old value rather than adding a line to it. The state page in
    // the drawer reads it.
    Q_PROPERTY(QString connectionState READ connectionState NOTIFY connectionStateChanged)
    Q_PROPERTY(QString localName READ localName NOTIFY localNameChanged)
    Q_PROPERTY(QVariantList chatLog READ chatLog NOTIFY chatLogChanged)
    Q_PROPERTY(QVariantMap agentStates READ agentStates NOTIFY agentStatesChanged)
    Q_PROPERTY(QVariantMap logicConfiguration READ logicConfiguration NOTIFY logicConfigurationChanged)
    Q_PROPERTY(QString statusMessage READ statusMessage NOTIFY statusMessageChanged)
    Q_PROPERTY(int playerCount READ playerCount WRITE setPlayerCount NOTIFY playerCountChanged)
    Q_PROPERTY(QString serverProgram READ serverProgram NOTIFY programPathsChanged)
    Q_PROPERTY(QString botProgram READ botProgram NOTIFY programPathsChanged)
    Q_PROPERTY(bool recordOpen READ recordOpen NOTIFY recordOpenChanged)
    Q_PROPERTY(int stateMaskOnline READ stateMaskOnline CONSTANT)
    Q_PROPERTY(int stateMaskBot READ stateMaskBot CONSTANT)
    Q_PROPERTY(int stateMaskTrust READ stateMaskTrust CONSTANT)
    Q_PROPERTY(int fontSizeBody READ fontSizeBody CONSTANT)
    Q_PROPERTY(int fontSizeButton READ fontSizeButton CONSTANT)
    Q_PROPERTY(int requestTimeoutSeconds READ requestTimeoutSeconds NOTIFY requestTimeoutSecondsChanged)

public:
    Q_DISABLE_COPY_MOVE(QMdmmGameClient)

    enum class GameState : std::uint8_t
    {
        Start,
        Lobby,
        Playing,
        GameOver,
    };
    Q_ENUM(GameState)

    // The connection states behind connectionState(). Connected is reached only on the client's
    // socketReconnectSucceeded -- the handshake has completed and this side has signed in -- not
    // when the socket connects or when the sign-in packet leaves; a drop that the client is
    // retrying moves back to Connecting, and Disconnected is where a bridge with no connection and
    // no retries left stands.
    enum class ConnectionState : std::uint8_t
    {
        Disconnected,
        Connecting,
        Connected,
    };
    Q_ENUM(ConnectionState)

    explicit QMdmmGameClient(QObject *parent = nullptr);
    ~QMdmmGameClient() override;

    [[nodiscard]] QVariantList players() const;
    [[nodiscard]] QString gameState() const;
    [[nodiscard]] QString connectionState() const;
    [[nodiscard]] QString localName() const;
    [[nodiscard]] QVariantList chatLog() const;
    [[nodiscard]] QVariantMap agentStates() const;
    [[nodiscard]] QVariantMap logicConfiguration() const;
    [[nodiscard]] QString statusMessage() const;
    [[nodiscard]] int playerCount() const;
    void setPlayerCount(int n);

    // Where the two programs a local game needs live: the server that owns the room and
    // the bot that fills a seat. Both are resolved once, from the path given on the command
    // line if there is one and from next to this program otherwise (see setProgramPaths).
    // An empty path means "not found" -- not an error yet, because nothing needs either
    // program until a local game is asked for.
    [[nodiscard]] QString serverProgram() const;
    [[nodiscard]] QString botProgram() const;
    Q_INVOKABLE void setProgramPaths(const QString &serverProgram, const QString &botProgram);

    // The bits an agent state is made of (Data::AgentState). The state itself reaches the view as
    // a plain number, so the names of its bits are handed over here -- read from the core enum
    // rather than spelled out a second time by the QML that reads the number (see PlayerCard).
    [[nodiscard]] int stateMaskOnline() const;
    [[nodiscard]] int stateMaskBot() const;
    [[nodiscard]] int stateMaskTrust() const;

    // The sizes the scene draws text at. They are in the units main.qml lays the scene out in:
    // that layer is a fixed height of 1024 scaled to the window height, so a size read here is
    // already a fraction of the window's height and nothing multiplies it again.
    //
    // They live here because a size set on the application's font, the way the startup used to,
    // is invisible to the QML that has to fit a text into a box, and one value cannot stand for
    // a label, a paragraph and the text on a button. The bridge is also the object the whole
    // scene already reads: a component loaded straight out of the source tree, as the tests
    // load one, has no module singleton in scope.
    [[nodiscard]] int fontSizeBody() const;
    [[nodiscard]] int fontSizeButton() const;

    // How long the server waits for an answer to a request, in seconds, as the view needs it for the
    // countdown it puts over an open request. Read off the room mirror's session configuration --
    // the value the server sent on joining (see Room::sessionConfiguration) -- rather than written
    // into the QML. A bridge with no room yet, or a mirror that has not been told a session
    // configuration, answers the session configuration's own default. The property is announced
    // when a configuration notification lands and when the room is given up, so the page follows a
    // server configured with another wait; a value of 0 means the server set no limit.
    [[nodiscard]] int requestTimeoutSeconds() const;

    // The socket a local game runs on: the name the server of such a game listens on, and the
    // name this side reaches it over -- the human's own client as well as every bot this side
    // starts (see startLocalGame and addBot). Such a server is started with its own defaults and
    // is never told a name, so the two ends meet only as long as this is the name those defaults
    // carry (ServerConfiguration::defaults). The GUI test compares the two: apart, the two ends
    // would sit on different sockets without a word from anybody, which on screen reads as a
    // local game that never fills up.
    [[nodiscard]] static QString serverSocketName();

    Q_INVOKABLE void startLocalGame(const QString &playerName);
    Q_INVOKABLE void connectOnline(const QString &host, const QString &playerName);
    Q_INVOKABLE void disconnectAll();

    // Show the game a record holds instead of playing one: the window becomes the seat the record is
    // the view of, and the scene follows the game as it is played back rather than landing on the
    // room as the game left it -- see pauseRecord for the pace that runs on. No connection and no
    // server take part (see QMdmmNetworking::Client::beginReplay), so this works with nothing else
    // running.
    //
    // A record whose name does not say whose view it is is refused rather than shown with nobody
    // marked as the player -- the bridge would have no seat to hold (see Client::viewOfRecord) --
    // and so is a record whose lines are not all packets, rather than shown as far as it reads.
    // Either refusal is reported on the strip and leaves the window on the start scene.
    Q_INVOKABLE bool openRecord(const QString &filePath);

    // A record is played rather than shown all at once, and what a viewer asks of that playing is
    // to stop it, to go on from where it stopped, or to move it on by a single packet (see
    // openRecord for what starts one, and QMdmmNetworking::Client::beginReplay for the pace it runs
    // on). None of them does anything while no record is open.
    //
    // The interval between packets is the record's own when it was written with one: a line carries
    // the instant its packet went over the wire, and the distance between two of them is the wait
    // before the second (see QMdmmNetworking::Client::nextReplayInterval). A record written before
    // that carries none, and the pace is then this side's to choose: setRecordSpeed divides it. On
    // either kind of record the speed divides, and a paused record is one that is handed nothing
    // rather than one that is handed slowly. A record that has played out is still open, since the
    // window goes on showing it: an entry asked for then has nothing left to hand over, rather than
    // being gone.
    Q_INVOKABLE void pauseRecord();
    Q_INVOKABLE void resumeRecord();
    Q_INVOKABLE bool stepRecord();
    Q_INVOKABLE void setRecordSpeed(int speed);

    // Whether a record is open. What the window's playback entries hang on: a record is what this
    // window shows instead of a game, and a window showing a game has no pace to drive.
    [[nodiscard]] bool recordOpen() const;

    // Request replies (for the human player)
    Q_INVOKABLE void replyRps(int rps);
    Q_INVOKABLE void replyActionOrder(const QVariantList &orders);
    Q_INVOKABLE void yieldActionOrder(int selectionNum);
    Q_INVOKABLE void replyAction(int action, const QString &toPlayer, int toPlace);
    Q_INVOKABLE void replyUpgrade(const QVariantList &items);
    Q_INVOKABLE void speak(const QString &text);

    // Give up on the request that is open, without answering it: the page that has run out of
    // patience says so this way, and the server reads a null reply as the player stepping back
    // rather than as an answer (see ClientP::sendRequestGivenUp). Nothing happens when no request is
    // in flight, so a page that calls this late is not an error.
    Q_INVOKABLE void giveUpRequest();

    // The managed flag (Data::StateMaskTrust) of the human's own player -- the one piece of an
    // agent's state that is set from this side rather than only read. A managed player picks
    // nothing: every request is given up on its behalf and the peer answers with its own default
    // reply, so the round goes on and the upgrade point still gets spent (see
    // requestIsForTheHuman).
    Q_INVOKABLE void setManaged(bool managed);

    // Helpers for the action / upgrade UI
    [[nodiscard]] Q_INVOKABLE QVariantList getActionOptions() const;
    [[nodiscard]] Q_INVOKABLE QVariantList getUpgradeOptions() const;

    // Display-name lookups (the Room model only stores the internal player name)
    [[nodiscard]] Q_INVOKABLE QString screenName(const QString &playerName) const;
    [[nodiscard]] Q_INVOKABLE bool isYou(const QString &playerName) const;
    [[nodiscard]] Q_INVOKABLE QString placeName(int place) const;

signals:
    void playersChanged();
    void gameStateChanged();
    void connectionStateChanged();
    void localNameChanged();
    void chatLogChanged();
    void agentStatesChanged();
    void logicConfigurationChanged();
    void statusMessageChanged(const QString &);
    void playerCountChanged();
    void programPathsChanged();
    void recordOpenChanged();
    void requestTimeoutSecondsChanged();

    void requestRockPaperScissors(const QStringList &playerNames, int strivedOrder);
    void requestActionOrder(const QList<int> &remainedOrders, int maximumOrder, int selectionNum);
    void requestAction(int currentOrder);
    void requestUpgrade(int remainingTimes);
    // A request the view is still showing has been given up on the player's behalf, because the
    // player is managed (see setManaged): it is no longer open, so the overlay asking for it has
    // to come down.
    void requestWithdrawn();

    void playerAdded(const QString &playerName, const QString &screenName, int agentState);
    void playerRemoved(const QString &playerName);
    void gameStart();
    void roundStart();
    void roundOver();
    void rpsResult(const QVariantMap &results);
    void actionOrderResult(const QVariantMap &result);
    void actionResult(const QString &playerName, int action, const QString &toPlayer, int toPlace);
    void upgradeResult(const QVariantMap &upgrades);
    void gameOver(const QStringList &winners);
    void spoken(const QString &playerName, const QString &content);
    void errorOccurred(const QString &msg);

private:
    void wireClient(QMdmmNetworking::Client *client);
    void addBot(const QString &name);
    void reset();
    void stopLocalServer();
    void stopBots();
    // Watch a program a local game runs, so that one which goes away is said on the strip rather
    // than leaving a game on screen that has nothing left to play on (see the definition).
    //
    // @p leavesAfterItsMatch is for a program whose whole job is one match: a bot leaves with code
    // 0 when the match it was started for ends, and that is the game finishing rather than the
    // seat failing.
    void watchChildProcess(QProcess *process, const QString &failure, bool leavesAfterItsMatch = false);
    void setGameState(GameState s);
    void setConnectionState(ConnectionState s);
    void setStatusMessage(const QString &msg);
    void setLogicConfiguration(const QMdmmCore::LogicConfiguration &conf);
    [[nodiscard]] bool requestIsForTheHuman();
    [[nodiscard]] QMdmmCore::Player *localPlayer() const;
    QVariantList actionListFor(const QMdmmCore::Player *from) const;
    [[nodiscard]] static QString locateProgram(const QString &programName, const QString &explicitPath);

    QMdmmNetworking::Client *m_human;
    QProcess *m_serverProcess;
    // One QMdmmBot process per seat this side fills, stopped with the game they belong to.
    QList<QProcess *> m_bots;
    // Set for the length of taking those programs down: a process that goes away then is this
    // bridge's own doing rather than a program that failed, and is not reported (see
    // watchChildProcess).
    bool m_childrenAreStopping;
    QMdmmCore::Room *m_room;

    QString m_localName;
    QString m_localScreen;
    GameState m_state;
    ConnectionState m_connectionState;
    QVariantList m_chat;
    QVariantMap m_logicConfiguration;
    QString m_status;
    int m_playerCount;
    // How a record is played (see pauseRecord): whether one is open at all, whether it is running,
    // and the factor the pace it runs at is divided by.
    bool m_recordOpen;
    bool m_recordPaused;
    int m_recordSpeed;
    QString m_serverProgram;
    QString m_botProgram;

    QHash<QString, QString> m_screenNames;
    QHash<QString, QMdmmCore::Data::AgentState> m_agentStates;
    // Whether the human's own player is managed as this side last declared it: the agent's own
    // state is the server's report and only moves when that report comes back, while requests
    // arriving in between have to be given up on once the player has been handed over (see
    // requestIsForTheHuman). Follows both the declaration (setManaged) and the server's report
    // (Client::agentStateChanged).
    bool m_managedDeclared;
};

#endif // QMDMMGUI_GAMECLIENT_H_
