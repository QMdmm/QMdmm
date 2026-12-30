// SPDX-License-Identifier: AGPL-3.0-or-later

#include "qmdmmclient_p.h"
#include "qmdmmclient.h"
#include "qmdmmtranscript_p.h"

#include <QMdmmCoreGlobal>
#include <QMdmmLogicConfiguration>
#include <QMdmmPlayer>
#include <QMdmmSessionConfiguration>

#include <QDateTime>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QScopeGuard>

#include <algorithm>
#include <cstdint>
#include <limits>

using namespace Qt::StringLiterals;

namespace QMdmmNetworking {
namespace p {

namespace {
// Automatic reconnect policy: exponential backoff (500ms, 1s, 2s, 4s, 8s) with a
// finite number of attempts. After the last attempt fails the client stays
// disconnected and the upper layer must call connectToHost again.
constexpr int ReconnectBaseIntervalMs = 500;
constexpr int ReconnectMaxIntervalMs = 8000;
constexpr int MaxReconnectAttempts = 5;

// Where this end's record of a game is kept.
//
// The directory is the records one, under a directory of its own: the point of a record kept on this
// side is that it is this end's account of the game, and the two ends of a game played on one machine
// would otherwise be writing into the same directory (see recordsDirectory). The name is the one a
// record of a view is given everywhere (see recordFileName) -- the instant it began and the player
// whose view it is, which is what tells this file from the server's file of the same game.
QString transcriptFilePath(const QString &viewerName)
{
    const QString directory = recordsDirectory() + u"/client"_s;
    QDir().mkpath(directory);

    return directory + u'/' + recordFileName(viewerName);
}
} // namespace

const QHash<QMdmmCore::Protocol::RequestId, void (ClientP::*)(const QJsonValue &)> &ClientP::requestCallbacks()
{
    static const QHash<QMdmmCore::Protocol::RequestId, void (ClientP::*)(const QJsonValue &)> callbacks {
        std::make_pair(QMdmmCore::Protocol::RequestRockPaperScissors, &ClientP::requestRockPaperScissors),
        std::make_pair(QMdmmCore::Protocol::RequestActionOrder, &ClientP::requestActionOrder),
        std::make_pair(QMdmmCore::Protocol::RequestAction, &ClientP::requestAction),
        std::make_pair(QMdmmCore::Protocol::RequestUpgrade, &ClientP::requestUpgrade),
    };
    return callbacks;
}

const QHash<QMdmmCore::Protocol::NotifyId, void (ClientP::*)(const QJsonValue &)> &ClientP::notifyCallbacks()
{
    static const QHash<QMdmmCore::Protocol::NotifyId, void (ClientP::*)(const QJsonValue &)> callbacks {
        // from Server
        std::make_pair(QMdmmCore::Protocol::NotifyPongServer, &ClientP::notifyPongServer),
        std::make_pair(QMdmmCore::Protocol::NotifyVersion, &ClientP::notifyVersion),

        // from Agent
        std::make_pair(QMdmmCore::Protocol::NotifyConfiguration, &ClientP::notifyConfiguration),
        std::make_pair(QMdmmCore::Protocol::NotifyAgentStateChanged, &ClientP::notifyAgentStateChanged),
        std::make_pair(QMdmmCore::Protocol::NotifyPlayerAdded, &ClientP::notifyPlayerAdded),
        std::make_pair(QMdmmCore::Protocol::NotifyPlayerRemoved, &ClientP::notifyPlayerRemoved),
        std::make_pair(QMdmmCore::Protocol::NotifyGameStart, &ClientP::notifyGameStart),
        std::make_pair(QMdmmCore::Protocol::NotifyRoundStart, &ClientP::notifyRoundStart),
        std::make_pair(QMdmmCore::Protocol::NotifyRockPaperScissors, &ClientP::notifyRockPaperScissors),
        std::make_pair(QMdmmCore::Protocol::NotifyActionOrder, &ClientP::notifyActionOrder),
        std::make_pair(QMdmmCore::Protocol::NotifyAction, &ClientP::notifyAction),
        std::make_pair(QMdmmCore::Protocol::NotifyRoundOver, &ClientP::notifyRoundOver),
        std::make_pair(QMdmmCore::Protocol::NotifyUpgrade, &ClientP::notifyUpgrade),
        std::make_pair(QMdmmCore::Protocol::NotifyGameOver, &ClientP::notifyGameOver),
        std::make_pair(QMdmmCore::Protocol::NotifySpoken, &ClientP::notifySpoken),
    };
    return callbacks;
}

ClientP::ClientP(ClientConfiguration clientConfiguration, Client *q)
    : QObject(q)
    , q(q)
    , clientConfiguration(std::move(clientConfiguration))
    , socket(nullptr)
    , room(new QMdmmCore::Room(QMdmmCore::LogicConfiguration(), this))
    , selfAgent(nullptr)
    , heartbeatTimer(new QTimer(this))
    , pongDeadline(new QTimer(this))
    , reconnectTimer(new QTimer(this))
    , replayPacer(new QTimer(this))
    , replayInterval(0)
    , replaySpeed(1)
    , reconnectAttempts(0)
    , reconnectInProgress(false)
    , connected(false)
    , roundTripTime(-1)
    , newestAnsweredPing(-1)
    , currentRequest(QMdmmCore::Protocol::RequestInvalid)
    , initialState(QMdmmCore::Data::StateOffline)
    , receivedNotifyCount(0)
    , replayIndex(0)
    , recordState(RecordState::Recording)
    , replayed(false)
    , endsWithTheGameOver(false)
{
    // The heartbeat interval is written in three places and this is the only one a change is made
    // in: the server drops a signed-in peer after three of these (heartbeatSilenceTimeout, 90
    // seconds, in qmdmmserverconnection_p.cpp), and doc/protocol.md says the same in its "Silence
    // and the heartbeat" section. Neither of those follows this number on its own, so changing it
    // here quietly turns the ratio into two or four -- and the ratio is the whole guard against
    // dropping a client that is merely busy. The client's own silence deadline below is the fourth
    // place the interval reaches and the only one that follows it by itself: it is three of it,
    // spelled as such instead of as a second number to keep in step.
    constexpr int heartbeatInterval = 30000;
    heartbeatTimer->setInterval(heartbeatInterval);
    heartbeatTimer->setSingleShot(false);
    // Named for the reason the pong deadline below is: a reader that has to change this timer's
    // schedule in a test should say which timer it means, rather than pick out the one that
    // repeats. The day another one repeats, that pick is silently the wrong timer, and the case
    // fails as if the client were wrong.
    heartbeatTimer->setObjectName(u"heartbeat"_s);
    connect(heartbeatTimer, &QTimer::timeout, this, &ClientP::heartbeatTimeout);

    // The same rule, in the direction the server does not watch: a peer whose event loop is stuck
    // still has a kernel that acknowledges, so a connection can look up while nothing behind it
    // answers. The deadline is armed with the connection and restarted by every pong; no answer
    // across a whole one of these deadlines is a connection this client no longer has. A window
    // whose pings never had a full interval to be answered in is not that -- it gets another round
    // instead of a verdict, so a peer that is really silent is given up on one deadline late at
    // worst (see pongDeadlinePassed). Named so that a reader of the client's timers can tell it
    // apart from the heartbeat's repeat and the reconnect timer's backoff without knowing either
    // interval.
    pongDeadline->setInterval(3 * heartbeatInterval);
    pongDeadline->setSingleShot(true);
    pongDeadline->setObjectName(u"pongDeadline"_s);
    connect(pongDeadline, &QTimer::timeout, this, &ClientP::pongDeadlinePassed);

    reconnectTimer->setSingleShot(true);
    connect(reconnectTimer, &QTimer::timeout, this, &ClientP::reconnectTimeout);

    // The pacer of a stepwise replay. Single-shot and re-armed by its own slot: a repeating timer
    // whose interval is changed mid-flight restarts on the new one immediately, which would move
    // the next packet closer than the caller asked for.
    //
    // Precise, unlike the timers above it: what this one holds is the pace of a replay, and a pace
    // is a promise that the next packet does not arrive before the instant the record gives it. A
    // QTimer is a coarse timer by default and a coarse timer may wake up to 5% sooner than the
    // interval it was given -- CI cells read 392, 393 and 394 ms for a distance of 400 -- so the
    // promise only holds on a precise one. A replay waits hundreds of milliseconds per packet,
    // where the extra wakeup costs nothing worth counting.
    replayPacer->setSingleShot(true);
    replayPacer->setTimerType(Qt::PreciseTimer);
    replayPacer->setObjectName(u"replayPacer"_s);
    connect(replayPacer, &QTimer::timeout, this, &ClientP::replayPacerTimeout);
}

ClientP::~ClientP() = default;

void ClientP::initSelfAgent()
{
    // The client pre-creates its own Agent so the operation side (GUI / Bot) always has an
    // Agent to drive, symmetric to the server side where the operation side creates the agent
    // and hands it to LogicRunner. Its name is the client's objectName, which is also what
    // signIn reports as playerName, so the server's notifyPlayerAdded for ourselves updates this
    // Agent in place.
    Agent *self = new Agent(q->objectName(), this);
    self->setScreenName(clientConfiguration.screenName());
    agents.insert(q->objectName(), self);
    selfAgent = self;

    // Wire the client's own agent's reply / speech signals to the encode-and-send slots below. The
    // operation side drives the Agent's bare-verb methods (rockPaperScissors / actionOrder / action
    // / upgrade) and speak / setManaged, which forward as the replyXxx / spoken / stateChanged
    // signals; this client turns them back into wire packets. Mirrors the server side, where
    // ServerConnectionP wires the Agent's xxxRequested / xxxNotified signals.
    connect(self, &Agent::replyRockPaperScissors, this, &ClientP::sendRockPaperScissorsReply);
    connect(self, &Agent::replyActionOrder, this, &ClientP::sendActionOrderReply);
    connect(self, &Agent::replyAction, this, &ClientP::sendActionReply);
    connect(self, &Agent::replyUpgrade, this, &ClientP::sendUpgradeReply);
    connect(self, &Agent::spoken, this, &ClientP::sendSpeak);
    connect(self, &Agent::requestGivenUp, this, &ClientP::sendRequestGivenUp);
    connect(self, &Agent::stateChanged, this, &ClientP::sendAgentStateChanged);

    // The same signal is what carries the state out to the operation side, which reads every
    // agent's state through the client's one signal rather than through a mirror's own notify (see
    // Client::agentStateChanged). The two connections are independent: the one above tells the
    // server, this one tells the operation side -- so a state the server sent is reported out here
    // as well, and a declaration the operation side has just made is seen at once instead of at
    // the next broadcast. The agent is a child of this object, so the capture cannot outlive it.
    connect(self, &Agent::stateChanged, this,
            [this, self](const QMdmmCore::Data::AgentState &agentState) { emit q->agentStateChanged(self->objectName(), agentState, Client::QPrivateSignal()); });
}

// Qt documentation only mentioned "auto" here
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage)
#define ONERRPRINTJSON(value)                                                     \
    auto onRet_ [[maybe_unused]] = qScopeGuard([this, value, func = __func__]() { \
        if (socket != nullptr)                                                    \
            socket->setError({Socket::ProtocolError, {}});                        \
        QByteArray json(QJsonDocument({value}).toJson(QJsonDocument::Indented));  \
        qDebug("%s fails with Json value: %s", func, json.constData());           \
    });

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::requestRockPaperScissors(const QJsonValue &value)
{
    ONERRPRINTJSON(value);

    if (!value.isObject())
        return;
    QJsonObject ob = value.toObject();

    if (!ob.contains(u"playerNames"_s))
        return;
    QJsonValue vplayerNames = ob.value(u"playerNames"_s);
    if (!vplayerNames.isArray())
        return;
    QJsonArray vaplayerNames = vplayerNames.toArray();
    QStringList playerNames;
    for (const QJsonValueRef &vplayerName : vaplayerNames) {
        if (!vplayerName.isString())
            return;
        playerNames << vplayerName.toString();
    }

    if (!ob.contains(u"strivedOrder"_s))
        return;
    QJsonValue vstrivedOrder = ob.value(u"strivedOrder"_s);
    if (!vstrivedOrder.isDouble())
        return;
    int strivedOrder = vstrivedOrder.toInt();

    selfAgent->requestRockPaperScissors(playerNames, strivedOrder);
    onRet_.dismiss();
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::requestActionOrder(const QJsonValue &value)
{
    ONERRPRINTJSON(value);

    if (!value.isObject())
        return;
    QJsonObject ob = value.toObject();

    if (!ob.contains(u"remainedOrders"_s))
        return;
    QJsonValue vremainedOrders = ob.value(u"remainedOrders"_s);
    if (!vremainedOrders.isArray())
        return;
    QJsonArray varemainedOrders = vremainedOrders.toArray();
    QList<int> remainedOrders;
    for (const QJsonValueRef &vremainedOrder : varemainedOrders) {
        if (!vremainedOrder.isDouble())
            return;
        remainedOrders << vremainedOrder.toInt();
    }

    if (!ob.contains(u"maximumOrder"_s))
        return;
    QJsonValue vmaximumOrder = ob.value(u"maximumOrder"_s);
    if (!vmaximumOrder.isDouble())
        return;
    int maximumOrder = vmaximumOrder.toInt();

    if (!ob.contains(u"selectionNum"_s))
        return;
    QJsonValue vselectionNum = ob.value(u"selectionNum"_s);
    if (!vselectionNum.isDouble())
        return;
    int selectionNum = vselectionNum.toInt();

    selfAgent->requestActionOrder(remainedOrders, maximumOrder, selectionNum);
    onRet_.dismiss();
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::requestAction(const QJsonValue &value)
{
    ONERRPRINTJSON(value);

    if (!value.isDouble())
        return;
    int currentOrder = value.toInt();

    selfAgent->requestAction(currentOrder);
    onRet_.dismiss();
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::requestUpgrade(const QJsonValue &value)
{
    ONERRPRINTJSON(value);

    if (!value.isDouble())
        return;
    int remainedTimes = value.toInt();

    selfAgent->requestUpgrade(remainedTimes);
    onRet_.dismiss();
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::notifyPongServer(const QJsonValue &value)
{
    ONERRPRINTJSON(value);

    bool ok = false;
    std::int64_t pongTime = value.toVariant().toLongLong(&ok);
    if (!ok) {
        socket->setError({.code = Socket::ProtocolError, .errorString = {}});
        return;
    }

    std::int64_t currentTime = QDateTime::currentMSecsSinceEpoch();
    std::int64_t elapsed = currentTime - pongTime;

    // The pong echoes the timestamp this client put in its ping (ServerP::pingServer sends the
    // packet's value back untouched), so the difference is a round trip measured with this client's
    // clock alone -- no clock on the other side takes part in it. It is the reading
    // Client::roundTripTime() reports, and it is the only thing a stuck server cannot produce:
    // the answer restarts the deadline, so a peer that stops answering is found by its absence.
    //
    // That echoed stamp is also the identity of the ping being answered, and the answers need not
    // arrive in the order their pings were sent: a pong that was late enough can land after the
    // answer to a newer ping, and it would then put its own older, larger round trip in place of a
    // newer one. The pings are thirty seconds apart and nothing on the way back promises to keep
    // that spacing, so the case is the ordering of the two stamps rather than the timing of the
    // network. The same stamp twice is the same answer, not a newer one: a repeated answer would
    // lengthen the reading by however late the repeat arrived. So only an answer whose stamp is
    // past the one this reading came from replaces it; the deadline is restarted either way,
    // because a stale answer is stale as a measurement and still current as proof of life.
    if (newestAnsweredPing < 0 || pongTime > newestAnsweredPing) {
        roundTripTime = elapsed;
        newestAnsweredPing = pongTime;
    }
    armPongDeadline();

    onRet_.dismiss();
}

void ClientP::notifyVersion(const QJsonValue &value)
{
    ONERRPRINTJSON(value);

    if (!value.isObject())
        return;
    QJsonObject ob = value.toObject();

    if (!ob.contains(u"versionNumber"_s))
        return;
    QJsonValue vversionNumber = ob.value(u"versionNumber"_s);
    if (!vversionNumber.isString())
        return;
    QString versionNumber = vversionNumber.toString();

    if (!ob.contains(u"protocolVersion"_s))
        return;
    QJsonValue vprotocolVersion = ob.value(u"protocolVersion"_s);
    if (!vprotocolVersion.isDouble())
        return;
    int protocolVersion = vprotocolVersion.toInt();

    if (protocolVersion != QMdmmCore::Protocol::version()) {
        // The wire protocol is incompatible: this is not a transient connection failure, so
        // disconnect cleanly instead of falling into the auto-reconnect loop (which would hit
        // the same mismatch again forever) or silently aborting the sign-in and leaving the
        // client in a connected-but-never-signed-in state.
        onRet_.dismiss();
        q->disconnectFromHost();
        return;
    }

    if (QVersionNumber::fromString(versionNumber) != QMdmmCore::Global::version()) {
        // The client version differs, but the wire protocol is compatible, so the handshake can
        // proceed. Only the mismatch itself is reported, so that a server running a different
        // build of the same protocol is visible in the log rather than silent. The wording and
        // the log level of this line are an interface: tst_qmdmmnetworking.cpp asserts the line
        // by name, so changing either makes that test fail.
        qWarning() << "ClientP::notifyVersion: the server reports version" << versionNumber << "while this build is" << QMdmmCore::Global::version().toString()
                   << "; the wire protocol is compatible, so the handshake proceeds.";
    }

    // sign in process
    QJsonObject signInOb;
    signInOb.insert(u"playerName"_s, q->objectName());
    signInOb.insert(u"screenName"_s, clientConfiguration.screenName());
    signInOb.insert(u"agentState"_s, static_cast<int>(initialState));
    // Report how many notifications from agents of the current generation this client has been
    // handed -- the lines counted from the last configuration line it received -- so the server
    // can replay from that line's place plus the reported count (see
    // ServerConnectionP::replayMissedNotifies). On a fresh sign-in nothing has been handed over
    // yet and there is no record to catch up on, so the zero needs no special case on either
    // side.
    signInOb.insert(u"receivedNotifyCount"_s, receivedNotifyCount);
    emit socket->sendPacket(QMdmmCore::Packet(QMdmmCore::Protocol::NotifySignIn, signInOb));

    // The connection is back and we re-signed in. Stop the retry loop and tell
    // the upper layer the client is back online.
    if (reconnectInProgress) {
        reconnectInProgress = false;
        reconnectTimer->stop();
        emit q->socketReconnectSucceeded(Client::QPrivateSignal());
    }

    onRet_.dismiss();
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::notifyConfiguration(const QJsonValue &value)
{
    ONERRPRINTJSON(value);

    // The payload is a pair -- the rules under "logic", the session settings under "session" -- and
    // each half is read by the type that knows its keys. Reading the whole object as rules is what
    // this receiver used to do: that parser skips the keys it does not know and answers the rest
    // from defaults, so a payload carrying the pair would be accepted as a room playing by default
    // rules, silently, while the server played by the ones it configured.
    const QJsonObject ob = value.toObject();

    QMdmmCore::LogicConfiguration conf;
    if (!conf.deserialize(ob.value(u"logic"_s)))
        return;

    QMdmmCore::SessionConfiguration sessionConf;
    if (!sessionConf.deserialize(ob.value(u"session"_s)))
        return;

    // Nothing is committed until the payload has been read whole: one half unreadable leaves the
    // mirror as it was rather than half-updated, and the guard above reports the packet as a
    // protocol error.
    room->setLogicConfiguration(conf);
    room->setSessionConfiguration(sessionConf);
    // Route it out to the operation side like every other notification: the mirror room now
    // holds the rules, but reading them off the room is not the same as learning that they are
    // there. The signal carries no payload by design -- the rules are read from the mirror.
    selfAgent->notifyConfiguration();
    onRet_.dismiss();
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::notifyAgentStateChanged(const QJsonValue &value)
{
    ONERRPRINTJSON(value);

    if (!value.isObject())
        return;

    QJsonObject ob = value.toObject();
    if (!ob.contains(u"playerName"_s))
        return;
    if (!ob.contains(u"agentState"_s))
        return;

    QJsonValue vplayerName = ob.value(u"playerName"_s);
    if (!vplayerName.isString())
        return;
    QString playerName = vplayerName.toString();

    if (!agents.contains(playerName))
        return;
    Agent *agent = agents.value(playerName);

    QJsonValue vagentState = ob.value(u"agentState"_s);
    if (!vagentState.isDouble())
        return;
    QMdmmCore::Data::AgentState agentState = QMdmmCore::Data::AgentState(static_cast<QMdmmCore::Data::AgentState::Int>(vagentState.toInt()));

    // Update the mirror agent's state (the "data" half): the update emits stateChanged, and that is
    // what the operation side observes, through the client's own signal (see
    // Client::agentStateChanged). The route to selfAgent below is kept for symmetry with how
    // notifyPlayerAdd / notifyPlayerRemove / notifyAction / notifySpeak route to selfAgent, and
    // with the server's agentStateChanged broadcast -- the GUI reads the state off the client's
    // signal now, not off this one.
    //
    // A broadcast about this client's own agent is not applied: the server reports a change to
    // every player in the room (see LogicRunnerP::agentStateChanged), the declaring client among
    // them, while the client's state already holds the value it declared. Applying it here would
    // mean adopting a value this client itself put on the wire, which is exactly the loop the
    // routing rule closes. Note that this is a property of where the change came from, not of when
    // the two sockets happen to be read.
    if (agent != selfAgent) {
        agent->setState(agentState);
        selfAgent->notifyAgentStateChange(playerName, agentState);
    }
    onRet_.dismiss();
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::notifyPlayerAdded(const QJsonValue &value)
{
    ONERRPRINTJSON(value);

    if (!value.isObject())
        return;

    QJsonObject ob = value.toObject();
    if (!ob.contains(u"playerName"_s))
        return;
    if (!ob.contains(u"screenName"_s))
        return;
    if (!ob.contains(u"agentState"_s))
        return;

    QJsonValue vplayerName = ob.value(u"playerName"_s);
    if (!vplayerName.isString())
        return;
    QString playerName = vplayerName.toString();

    QJsonValue vscreenName = ob.value(u"screenName"_s);
    if (!vscreenName.isString())
        return;
    QString screenName = vscreenName.toString();

    QJsonValue vagentState = ob.value(u"agentState"_s);
    if (!vagentState.isDouble())
        return;
    QMdmmCore::Data::AgentState agentState = QMdmmCore::Data::AgentState(static_cast<QMdmmCore::Data::AgentState::Int>(vagentState.toInt()));

    // The client pre-creates its own Agent on construction (keyed by the client's objectName).
    // When the server reports ourselves back (sign-in confirm / state snapshot), update that
    // Agent in place and add ourselves to the room mirror, instead of treating it as a duplicate.
    if (Agent *agent = agents.value(playerName, nullptr); agent != nullptr) {
        if (playerName == q->objectName()) {
            room->addPlayer(playerName);
            agent->setScreenName(screenName);
            agent->setState(agentState);
            selfAgent->notifyPlayerAdd(playerName, screenName, agentState);
        }
        // A duplicate notifyPlayerAdded for another already-tracked player (a reconnect state
        // snapshot) is benign and must not be treated as a protocol error.
        onRet_.dismiss();
        return;
    }

    if (room->addPlayer(playerName) == nullptr)
        return;

    Agent *agent = new Agent(playerName, this);
    agent->setScreenName(screenName);
    agent->setState(agentState);
    agents.insert(playerName, agent);

    // Armed only now, after the registration above, and on purpose: the state adopted just above
    // reached the operation side as part of the notifyPlayerAdd below, and a connection in place
    // before it would announce the mirror before it is in the room. From here on the mirror's
    // changes are this client's to report out (see Client::agentStateChanged). The agent is a child
    // of this object and lives until it is removed from the room, so the capture cannot outlive it.
    connect(agent, &Agent::stateChanged, this,
            [this, agent](const QMdmmCore::Data::AgentState &agentState) { emit q->agentStateChanged(agent->objectName(), agentState, Client::QPrivateSignal()); });

    selfAgent->notifyPlayerAdd(playerName, screenName, agentState);
    onRet_.dismiss();
}

void ClientP::notifyPlayerRemoved(const QJsonValue &value)
{
    ONERRPRINTJSON(value);

    if (!value.isObject())
        return;
    QJsonObject ob = value.toObject();

    if (!ob.contains(u"playerName"_s))
        return;
    QJsonValue vplayerName = ob.value(u"playerName"_s);
    if (!vplayerName.isString())
        return;
    QString playerName = vplayerName.toString();
    if (!agents.contains(playerName))
        return;

    if (!room->removePlayer(playerName))
        return;

    selfAgent->notifyPlayerRemove(playerName);

    Agent *agent = agents.take(playerName);
    delete agent;

    onRet_.dismiss();
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::notifyGameStart(const QJsonValue &value [[maybe_unused]])
{
    selfAgent->notifyGameStart();
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::notifyRoundStart(const QJsonValue &value [[maybe_unused]])
{
    // Mirror the server: reset each player's per-round state (place, hp, items)
    // so the client's local room model stays consistent with the authority.
    // Without this, players would stay at the default Village place and every
    // place-dependent action (BuyKnife/Move/Slash/...) would fail locally.
    room->prepareForRoundStart();
    selfAgent->notifyRoundStart();
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::notifyRockPaperScissors(const QJsonValue &value)
{
    ONERRPRINTJSON(value);

    if (!value.isObject())
        return;
    QJsonObject ob = value.toObject();

    QHash<QString, QMdmmCore::Data::RockPaperScissors> replies;
    for (QJsonObject::const_iterator it = ob.constBegin(); it != ob.constEnd(); ++it) {
        QString playerName = it.key();
        if (!agents.contains(playerName))
            return;
        QJsonValue vrps = it.value();
        if (!vrps.isDouble())
            return;
        QMdmmCore::Data::RockPaperScissors rps = static_cast<QMdmmCore::Data::RockPaperScissors>(vrps.toInt());
        switch (rps) {
        case QMdmmCore::Data::Rock:
        case QMdmmCore::Data::Paper:
        case QMdmmCore::Data::Scissors:
            break;
        default:
            return;
        }
        replies.insert(playerName, rps);
    }

    selfAgent->notifyRockPaperScissors(replies);
    onRet_.dismiss();
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::notifyActionOrder(const QJsonValue &value)
{
    ONERRPRINTJSON(value);

    if (!value.isArray())
        return;
    QJsonArray arr = value.toArray();

    QStringList result;
    for (const QJsonValueRef &val : arr) {
        if (!val.isString())
            return;
        QString playerName = val.toString();
        if (!agents.contains(playerName))
            return;
        result << playerName;
    }

    selfAgent->notifyActionOrder(result);
    onRet_.dismiss();
}

// NOLINTNEXTLINE(readability-make-member-function-const,readability-function-cognitive-complexity)
void ClientP::notifyAction(const QJsonValue &value)
{
    ONERRPRINTJSON(value);

    if (!value.isObject())
        return;
    QJsonObject ob = value.toObject();

    if (!ob.contains(u"playerName"_s))
        return;
    QJsonValue vplayerName = ob.value(u"playerName"_s);
    if (!vplayerName.isString())
        return;
    QString playerName = vplayerName.toString();
    if (!agents.contains(playerName))
        return;

    if (!ob.contains(u"action"_s))
        return;
    QJsonValue vaction = ob.value(u"action"_s);
    if (!vaction.isDouble())
        return;
    QMdmmCore::Data::Action action = static_cast<QMdmmCore::Data::Action>(vaction.toInt());
    switch (action) {
    case QMdmmCore::Data::DoNothing:
    case QMdmmCore::Data::BuyKnife:
    case QMdmmCore::Data::BuyHorse:
    case QMdmmCore::Data::Slash:
    case QMdmmCore::Data::Kick:
    case QMdmmCore::Data::Move:
    case QMdmmCore::Data::LetMove:
        break;
    default:
        return;
    }

    QString toPlayer;
    int toPlace = -1;

    switch (action) {
    case QMdmmCore::Data::Slash:
    case QMdmmCore::Data::Kick:
    case QMdmmCore::Data::LetMove: {
        if (!ob.contains(u"toPlayer"_s))
            return;
        QJsonValue vtoPlayer = ob.value(u"toPlayer"_s);
        if (!vtoPlayer.isString())
            return;
        toPlayer = vtoPlayer.toString();
        if (!agents.contains(toPlayer))
            return;

        break;
    }
    default:
        break;
    }

    switch (action) {
    case QMdmmCore::Data::Move:
    case QMdmmCore::Data::LetMove: {
        if (!ob.contains(u"toPlace"_s))
            return;
        QJsonValue vtoPlace = ob.value(u"toPlace"_s);
        if (!vtoPlace.isDouble())
            return;
        toPlace = vtoPlace.toInt();
        if ((toPlace < 0) || (toPlace > agents.count()))
            return;

        break;
    }
    default:
        break;
    }

    selfAgent->notifyAction(playerName, action, toPlayer, toPlace);

    // This replyed action should always be success, since it is judged in Server
    // So if it fails, forcefully set the client as error, so it can disconnect the socket
    bool success = applyAction(playerName, action, toPlayer, toPlace);
    if (success)
        onRet_.dismiss();
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::notifyRoundOver(const QJsonValue &value [[maybe_unused]])
{
    selfAgent->notifyRoundOver();
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::notifyUpgrade(const QJsonValue &value)
{
    ONERRPRINTJSON(value);

    if (!value.isObject())
        return;
    QJsonObject ob = value.toObject();

    QHash<QString, QList<QMdmmCore::Data::UpgradeItem>> replies;
    for (QJsonObject::const_iterator it = ob.constBegin(); it != ob.constEnd(); ++it) {
        QString playerName = it.key();
        if (!agents.contains(playerName))
            return;
        QJsonValue vupgrades = it.value();
        if (!vupgrades.isArray())
            return;
        QJsonArray vaupgrades = vupgrades.toArray();
        QList<QMdmmCore::Data::UpgradeItem> upgrades;
        for (const QJsonValueRef &vupgrade : vaupgrades) {
            if (!vupgrade.isDouble())
                return;
            QMdmmCore::Data::UpgradeItem upgrade = static_cast<QMdmmCore::Data::UpgradeItem>(vupgrade.toInt());
            switch (upgrade) {
            case QMdmmCore::Data::UpgradeKnife:
            case QMdmmCore::Data::UpgradeHorse:
            case QMdmmCore::Data::UpgradeMaxHp:
                break;
            default:
                return;
            }
            upgrades << upgrade;
        }
        replies.insert(playerName, upgrades);
    }

    selfAgent->notifyUpgrade(replies);

    // This replyed upgrade should always be success, since it is judged in Server
    // So if it fails, forcefully set the client as error, so it can disconnect the socket
    bool success = applyUpgrade(replies);
    if (success)
        onRet_.dismiss();
}

void ClientP::notifyGameOver(const QJsonValue &value)
{
    ONERRPRINTJSON(value);

    // Game is over, all other requests / replies are not processed anymore.
    // No longer receives anything from server and disconnects socket here seems reasonable.
    // All other things (agents, room, players inside room) can be cleaned up during Client instance destruction

    if (socket != nullptr) {
        // The connection ends here instead of in handleSocketGone(): that path is a peer that went
        // away, this one is the client hanging up after the last hand. Both end the same
        // connection, so both give up everything that was measuring it -- the pings, the deadline
        // their answers were awaited under, the window that deadline judges, and the reading those
        // answers produced. A reading left over from the game just played is not a reading of any
        // live connection.
        heartbeatTimer->stop();
        pongDeadline->stop();
        connected = false;
        roundTripTime = -1;
        newestAnsweredPing = -1;
        pongWindow.invalidate();
        disconnect(socket);
        socket->disconnect(this);

        socket->deleteLater();
    }

    if (!value.isArray())
        return;
    QJsonArray arr = value.toArray();

    QStringList winners;
    for (const QJsonValueRef &vwinner : arr) {
        if (!vwinner.isString())
            return;
        QString winner = vwinner.toString();
        // Only trust winners we actually know about; ignore unknown names.
        if (!agents.contains(winner))
            continue;
        winners << winner;
    }

    selfAgent->notifyGameOver(winners);
    onRet_.dismiss();
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::notifySpoken(const QJsonValue &value)
{
    ONERRPRINTJSON(value);

    if (!value.isObject())
        return;
    QJsonObject ob = value.toObject();

    if (!ob.contains(u"playerName"_s))
        return;
    QJsonValue vplayerName = ob.value(u"playerName"_s);
    if (!vplayerName.isString())
        return;
    QString playerName = vplayerName.toString();
    if (!agents.contains(playerName))
        return;

    if (!ob.contains(u"content"_s))
        return;
    QJsonValue vContent = ob.value(u"content"_s);
    if (!vContent.isString())
        return;
    QString content = QString::fromUtf8(QByteArray::fromBase64(vContent.toString().toLatin1()));

    selfAgent->notifySpeak(playerName, content);
    onRet_.dismiss();
}

// NOLINTNEXTLINE(readability-make-member-function-const)
bool ClientP::applyAction(const QString &playerName, QMdmmCore::Data::Action action, const QString &toPlayer, int toPlace)
{
    QMdmmCore::Player *from = room->player(playerName);
    switch (action) {
    case QMdmmCore::Data::DoNothing: {
        return from->doNothing();
    }
    case QMdmmCore::Data::BuyKnife: {
        return from->buyKnife();
    }
    case QMdmmCore::Data::BuyHorse: {
        return from->buyHorse();
    }
    case QMdmmCore::Data::Slash: {
        QMdmmCore::Player *to = room->player(toPlayer);
        return from->slash(to);
    }
    case QMdmmCore::Data::Kick: {
        QMdmmCore::Player *to = room->player(toPlayer);
        return from->kick(to);
    }
    case QMdmmCore::Data::Move: {
        return from->move(toPlace);
    }
    case QMdmmCore::Data::LetMove: {
        QMdmmCore::Player *to = room->player(toPlayer);
        return from->letMove(to, toPlace);
    }
    default:
        break;
    }

    return false;
}

// NOLINTNEXTLINE(readability-make-member-function-const)
bool ClientP::applyUpgrade(const QHash<QString, QList<QMdmmCore::Data::UpgradeItem>> &upgrades)
{
    bool ret = true;

    for (QHash<QString, QList<QMdmmCore::Data::UpgradeItem>>::const_iterator it = upgrades.constBegin(); it != upgrades.constEnd(); ++it) {
        QMdmmCore::Player *up = room->player(it.key());
        const QList<QMdmmCore::Data::UpgradeItem> &items = it.value();
        for (QMdmmCore::Data::UpgradeItem item : std::as_const(items)) {
            bool success = false;
            switch (item) {
            case QMdmmCore::Data::UpgradeKnife:
                success = up->upgradeKnife();
                break;
            case QMdmmCore::Data::UpgradeHorse:
                success = up->upgradeHorse();
                break;
            case QMdmmCore::Data::UpgradeMaxHp:
                success = up->upgradeMaxHp();
                break;
            default:
                break;
            }
            ret = ret && success;
        }
    }

    return ret;
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::sendRockPaperScissorsReply(QMdmmCore::Data::RockPaperScissors rps)
{
    if (socket != nullptr && currentRequest == QMdmmCore::Protocol::RequestRockPaperScissors) {
        currentRequest = QMdmmCore::Protocol::RequestInvalid;
        emit socket->sendPacket(QMdmmCore::Packet(QMdmmCore::Protocol::TypeReply, QMdmmCore::Protocol::RequestRockPaperScissors, static_cast<int>(rps)));
    }
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::sendActionOrderReply(const QList<int> &order)
{
    if (socket != nullptr && currentRequest == QMdmmCore::Protocol::RequestActionOrder) {
        currentRequest = QMdmmCore::Protocol::RequestInvalid;
        QJsonArray arr;
        for (int a : std::as_const(order))
            arr.append(a);

        emit socket->sendPacket(QMdmmCore::Packet(QMdmmCore::Protocol::TypeReply, QMdmmCore::Protocol::RequestActionOrder, arr));
    }
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::sendActionReply(QMdmmCore::Data::Action act, const QString &toPlayer, int toPlace)
{
    if (socket != nullptr && currentRequest == QMdmmCore::Protocol::RequestAction) {
        currentRequest = QMdmmCore::Protocol::RequestInvalid;
        QJsonObject ob;
        ob.insert(u"action"_s, static_cast<int>(act));
        ob.insert(u"toPlayer"_s, toPlayer);
        ob.insert(u"toPlace"_s, toPlace);

        emit socket->sendPacket(QMdmmCore::Packet(QMdmmCore::Protocol::TypeReply, QMdmmCore::Protocol::RequestAction, ob));
    }
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::sendUpgradeReply(const QList<QMdmmCore::Data::UpgradeItem> &items)
{
    if (socket != nullptr && currentRequest == QMdmmCore::Protocol::RequestUpgrade) {
        currentRequest = QMdmmCore::Protocol::RequestInvalid;
        QJsonArray arr;
        for (QMdmmCore::Data::UpgradeItem it : std::as_const(items))
            arr.append(static_cast<int>(it));

        emit socket->sendPacket(QMdmmCore::Packet(QMdmmCore::Protocol::TypeReply, QMdmmCore::Protocol::RequestUpgrade, arr));
    }
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::sendSpeak(const QString &content)
{
    // Although JSON is native UTF-8 we decided to use Base64 anyway.
    // This can make our request / response all in one line.
    if (socket != nullptr)
        emit socket->sendPacket(QMdmmCore::Packet(QMdmmCore::Protocol::NotifySpeak, QString::fromLatin1(content.toUtf8().toBase64())));
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::sendRequestGivenUp()
{
    // Give up on the current request: send a null-valued reply carrying the *current* request
    // id, then stop tracking the request locally. Null is the protocol's "give up" marker --
    // every legal reply value is non-null (RPS=int / actionOrder=array / action=object /
    // upgrade=array), so null is unambiguous. The request id must be captured before resetting
    // currentRequest: resetting it first made the reply carry RequestInvalid, which the server's
    // `currentRequest == packet.requestId()` check dropped, so the give-up never reached it (D-020).
    if (socket != nullptr && currentRequest != QMdmmCore::Protocol::RequestInvalid) {
        QMdmmCore::Protocol::RequestId requestId = currentRequest;
        currentRequest = QMdmmCore::Protocol::RequestInvalid;
        emit socket->sendPacket(QMdmmCore::Packet(QMdmmCore::Protocol::TypeReply, requestId, QJsonValue(QJsonValue::Null)));
    }
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::sendAgentStateChanged(QMdmmCore::Data::AgentState state)
{
    // Declare this player's state to the server, which owns the agent state: the client's own view
    // of itself goes out as it stands, and the server applies it in full. Driven by the agent's
    // state signal, which the operation side's own flips and the server's state snapshots both
    // reach; a snapshot carries a value the client's state already holds (it was just applied), so
    // the declaration it produces repeats a value the server has -- the server's own "only an
    // actual change" guard settles it there. Nothing oscillates: the server reports the change to
    // every player in the room (see LogicRunnerP::agentStateChanged), the declaring client among
    // them, and the client still ignores the broadcast about its own agent (see
    // notifyAgentStateChanged), so a declaration cannot come back to its author as news and be
    // declared again. The player is identified by the socket, hence no name in the payload.
    if (socket != nullptr) {
        QJsonObject ob;
        ob.insert(u"agentState"_s, static_cast<int>(state.toInt()));
        emit socket->sendPacket(QMdmmCore::Packet(QMdmmCore::Protocol::NotifyStateChange, ob));
    }
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::socketPacketReceived(const QMdmmCore::Packet &packet)
{
    if (socket == nullptr)
        return;

    // Recorded before the packet is judged, the same way the server's side records it: what the
    // record holds is what this connection carried, including a packet that is about to get the
    // server dropped for it.
    recordPacket(packet, RecordDirection::In);

    if (packet.type() == QMdmmCore::Protocol::TypeRequest) {
        currentRequest = packet.requestId();
        void (ClientP::*call)(const QJsonValue &) = requestCallbacks().value(packet.requestId(), nullptr);
        if (call != nullptr)
            (this->*call)(packet.value());
        else
            socket->setError({.code = Socket::ProtocolError, .errorString = {}});
        return;
    }

    if (packet.type() == QMdmmCore::Protocol::TypeNotify) {
        // Counted here, at the entry every notification from an agent passes through, and before
        // the handler is picked: what the count is about is the record -- the line the peer has
        // been handed -- and a payload the handler then turns away was still a line of that record.
        // Counting inside the handlers would leave the number short for every unusable line, and
        // the catch-up would hand that line over again on top of the ones it is for.
        if ((packet.notifyId() & QMdmmCore::Protocol::NotifyFromAgentMask) != 0) {
            // A configuration is where a generation of this seat begins, and the count is measured
            // from one: the server reads it against its own record from the last configuration line
            // there (see ServerConnectionP::replayMissedNotifies). A player dropped from a room that
            // was not full comes back as a new player, with a record of its own on the server side,
            // while this end's record is the file it has been writing all along -- and a count
            // that went on over that boundary would have the catch-up skip past every line of the
            // new generation. Counting the configuration line itself as the generation's first line
            // keeps both ends' arithmetic on the same footing.
            //
            // A reconnect re-sends the configuration as well, on a seat that has not changed hands.
            // Clearing the count there costs nothing: the server's record gains that same line, and
            // its next reading begins at it, so both ends move together.
            if (packet.notifyId() == QMdmmCore::Protocol::NotifyConfiguration)
                receivedNotifyCount = 0;
            ++receivedNotifyCount;
        }

        // A notify from the server (pong / version) or from an agent (broadcast) is decoded and
        // handed to the Agent.
        if (((packet.notifyId() & QMdmmCore::Protocol::NotifyFromServerMask) != 0) || ((packet.notifyId() & QMdmmCore::Protocol::NotifyFromAgentMask) != 0)) {
            void (ClientP::*call)(const QJsonValue &) = notifyCallbacks().value(packet.notifyId(), nullptr);
            if (call != nullptr)
                (this->*call)(packet.value());
            else
                socket->setError({.code = Socket::ProtocolError, .errorString = {}});
            return;
        }

        // A client-bound notify echoed back (or an invalid notify id) is abnormal: drop the
        // connection (D-025). The client is the replying side, so it has no "default reply" of its
        // own -- a drop is all there is to do; the existing reconnect path takes over from here.
        socket->setError({.code = Socket::ProtocolError, .errorString = {}});
        return;
    }

    // A reply or an invalid/unknown packet type from the server is abnormal: replies only
    // originate from the client (D-025).
    socket->setError({.code = Socket::ProtocolError, .errorString = {}});
}

void ClientP::recordPacket(const QMdmmCore::Packet &packet, RecordDirection direction)
{
    if (recordState != RecordState::Recording)
        return;

    if (transcript == nullptr) {
        // The record begins at the configuration the room hands this player on joining, not at the
        // connection: the version notice and the sign-in that answers it are the two ends talking
        // before there is a game, and a replay of this file would start by signing in again. The
        // room sends that configuration ahead of everything else it tells a joining player --
        // before the notices about who is in the room and before the game start (LogicRunner adds
        // an agent by handing it the configuration, then announcing it, then starting the game) --
        // so this line opens the game in both directions, and it is the line the server's own
        // record of this view opens at.
        if (packet.type() != QMdmmCore::Protocol::TypeNotify || packet.notifyId() != QMdmmCore::Protocol::NotifyConfiguration)
            return;

        transcript = std::make_unique<TranscriptWriterP>(transcriptFilePath(q->objectName()));
    }

    if (!transcript->append(packet.serialize(), direction)) {
        // Nothing is retried after a refusal: a file that cannot be written is not a reason to stop
        // playing, and the reason has been reported once here rather than once per packet.
        recordState = RecordState::Refused;
        qWarning().noquote() << u"the record of "_s + q->objectName() + u" stops here: "_s + transcript->errorString();
        return;
    }

    // The game over is the last thing the record holds, so the file is closed when that line is in
    // it rather than when the connection goes away. On this side the two are all but the same
    // moment -- the game over is what tears the connection down -- but the record's end is a fact
    // about the game, and it is kept where the packets are written rather than where the teardown
    // happens to be.
    if (packet.type() == QMdmmCore::Protocol::TypeNotify && packet.notifyId() == QMdmmCore::Protocol::NotifyGameOver) {
        transcript->close();
        recordState = RecordState::Complete;
    }
}

bool ClientP::replay(const QString &filePath)
{
    if (!takeRecord(filePath))
        return false;

    // The whole record before this returns: this is the entry for a caller that wants the room
    // rebuilt and nothing else, so the pacer takes no part in it.
    replayPacer->stop();
    while (!replayFinished()) {
        if (!feedOneRecordedPacket())
            return false;
    }
    return true;
}

bool ClientP::beginReplay(const QString &filePath)
{
    if (!takeRecord(filePath))
        return false;

    // A pace set before the record was taken is honoured from here on; with none set the packets
    // wait for stepReplay(). What the first wait is: the pace, because the record says nothing
    // about when the game began relative to itself -- the first line's own instant is the program's
    // uptime, not a distance.
    if (replayInterval > 0 && !replayFinished())
        replayPacer->start(nextReplayInterval());
    return true;
}

void ClientP::setReplayInterval(int milliseconds)
{
    replayInterval = milliseconds > 0 ? milliseconds : 0;
    replayPacer->stop();

    // Nothing to pace before a record is taken or after it is spent, and a pace of zero is not a
    // fast one but no pacing at all: the pacer is asked for the next packet only while there is
    // one to ask for and an interval to wait.
    if (replayInterval > 0 && !replayFinished())
        replayPacer->start(nextReplayInterval());
}

void ClientP::setReplaySpeed(int speed)
{
    // A speed is a divisor, so nothing at or below zero is one: an unasked-for speed is the pace the
    // game was written at. It takes effect from the next packet, because the wait of a packet is
    // read when that packet is armed rather than when the speed is set.
    replaySpeed = speed > 0 ? speed : 1;
}

int ClientP::nextReplayInterval() const
{
    if (replayFinished())
        return 0;

    // A record written with an envelope carries the instant each packet went over the wire, and the
    // wait before a packet is then the distance to the one before it: the game is played at the pace
    // it was played at, which is a reading off the file rather than a beat the caller picked. The
    // first packet has no packet before it, so it waits the pace.
    //
    // Two lines stamped the same millisecond are two packets in one instant, and no wait between them
    // is the right one: zero is a wait of no time here, not the pacer being off (that is a pace of
    // zero, and a pace of zero never gets as far as asking). A whole number of milliseconds divided
    // by a speed lands on zero the same way, for gaps shorter than the speed.
    const qsizetype next = replayIndex;
    if (next > 0 && next < replayMilliseconds.size()) {
        const std::optional<std::int64_t> previousInstant = replayMilliseconds.at(next - 1);
        const std::optional<std::int64_t> nextInstant = replayMilliseconds.at(next);
        if (previousInstant.has_value() && nextInstant.has_value()) {
            const std::int64_t distance = *nextInstant - *previousInstant;
            // A clock that went backwards would give a negative distance, and a timer takes a
            // negative wait as no wait at all rather than as the end of the record. An instant is a
            // count of milliseconds, so a distance past what a timer's own count holds is clamped
            // rather than truncated into a shorter wait.
            if (distance <= 0)
                return 0;
            const std::int64_t scaled = distance / replaySpeed;
            return scaled > std::numeric_limits<int>::max() ? std::numeric_limits<int>::max() : static_cast<int>(scaled);
        }
    }

    return replayInterval;
}

bool ClientP::stepReplay()
{
    return feedOneRecordedPacket();
}

bool ClientP::replayFinished() const
{
    return replayIndex >= replayPackets.size();
}

bool ClientP::replayEndsWithTheGameOver() const
{
    return endsWithTheGameOver;
}

void ClientP::replayPacerTimeout()
{
    if (!feedOneRecordedPacket())
        return;

    // Re-armed from the packet just fed rather than left as a repeating timer: the wait read here is
    // the one for the packet next in line, which is the record's own distance when it was written
    // with instants and the pace when it was not. A record whose last packet has just gone in stops
    // the pacer instead of waking up for nothing, and a pace of zero stops it by itself and then
    // never gets here.
    if (replayInterval > 0 && !replayFinished())
        replayPacer->start(nextReplayInterval());
}

bool ClientP::takeRecord(const QString &filePath)
{
    // One room holds one game, and a record is fed into the same handlers the wire feeds: a client
    // that is on the wire would end up with two games building its room, and a client that already
    // holds a replayed one would have the second applied on top of the first.
    if (socket != nullptr) {
        qWarning().noquote() << u"ClientP::replay: "_s + q->objectName() + u" is connected, so it cannot replay a record"_s;
        return false;
    }
    if (replayed) {
        qWarning().noquote() << u"ClientP::replay: "_s + q->objectName() + u" already holds a replayed game"_s;
        return false;
    }

    // Sealed: a record this end opens is a game that ended, and the bytes a writer killed between a
    // packet and its newline leaves behind spell a packet that never became a line of that game.
    TranscriptReaderP record(filePath, RecordRead::Sealed);
    if (!record.errorString().isEmpty()) {
        qWarning().noquote() << u"ClientP::replay: cannot read "_s + filePath + u": "_s + record.errorString();
        return false;
    }

    // Parsed whole before any of it is fed: a file whose lines are not all packets has to leave
    // the room as it was rather than land the lines ahead of the bad one in it. The instant of each
    // line is kept beside it, because the pace of the playback is read off these rather than chosen
    // (see nextReplayInterval); a line written before records carried one leaves none.
    QList<QMdmmCore::Packet> packets;
    QList<std::optional<std::int64_t>> milliseconds;
    RecordLine line;
    qsizetype lineNumber = 0;
    while (record.nextLine(line)) {
        ++lineNumber;
        const QMdmmCore::Packet packet = QMdmmCore::Packet::fromJson(line.packet);
        QString errorString;
        if (packet.hasError(&errorString)) {
            qWarning().noquote() << u"ClientP::replay: line "_s + QString::number(lineNumber) + u" of "_s + filePath + u" is not a packet: "_s + errorString;
            return false;
        }
        // The configuration is the line a writer opens a record with, and this receiver reads it as
        // the pair the room sends -- the rules under "logic", the session settings under "session"
        // (see notifyConfiguration). A record written before that pair holds the rules in the flat
        // shape instead, which the rules parser takes as a payload whose unknown keys are skipped
        // and whose rest comes from defaults: fed through, it would replay the game to its end by
        // rules nobody set. Nothing down that path would say so either, because a replay has no
        // socket to report a protocol error on, so the shape is refused where the record is taken.
        if (packet.type() == QMdmmCore::Protocol::TypeNotify && packet.notifyId() == QMdmmCore::Protocol::NotifyConfiguration) {
            const QJsonObject configuration = packet.value().toObject();
            if (!configuration.value(u"logic"_s).isObject() || !configuration.value(u"session"_s).isObject()) {
                qWarning().noquote() << u"ClientP::replay: line "_s + QString::number(lineNumber) + u" of "_s + filePath
                        + u" holds the rules in the flat shape, so the record was written before the configuration became a pair"_s;
                return false;
            }
        }
        packets << packet;
        milliseconds << line.milliseconds;
    }

    // The loop above ends on the end of the file or on a line the reader could not make a record
    // line of, and only a line it could not place leaves a reason behind.
    if (!record.errorString().isEmpty()) {
        qWarning().noquote() << u"ClientP::replay: cannot read "_s + filePath + u": "_s + record.errorString();
        return false;
    }

    // The record of a game closes with the game's own end: a writer puts the game over in the file
    // as its last line and closes it there. A record whose last line is anything else is one the
    // game never reached -- it was cut short, or the room ended without a verdict (a game all of
    // whose players dropped ends silently, see LogicRunnerP::agentDisconnected) -- so it still
    // replays what it holds, but it is not a whole game and the caller can say so rather than
    // present a game that never ended as one that did.
    endsWithTheGameOver
        = !packets.isEmpty() && packets.constLast().type() == QMdmmCore::Protocol::TypeNotify && packets.constLast().notifyId() == QMdmmCore::Protocol::NotifyGameOver;

    replayPackets = std::move(packets);
    replayMilliseconds = std::move(milliseconds);
    replayIndex = 0;
    replayPath = filePath;
    replayed = true;
    return true;
}

bool ClientP::feedOneRecordedPacket()
{
    if (replayFinished())
        return false;

    const QMdmmCore::Packet &packet = replayPackets.at(replayIndex);
    ++replayIndex;

    switch (packet.type()) {
    case QMdmmCore::Protocol::TypeNotify: {
        // Only the notifies the room broadcasts are the game. Everything else a record holds is
        // the connection's own traffic: the version notice and the pong, which the server speaks
        // for itself (a replay has no handshake to make, and a pong echoes the stamp of a ping it
        // never sent -- reading it would put a round trip together out of the original client's
        // clock and this one's), and this end's own declarations, speech and pings, which are
        // up-link lines of the same file.
        if ((packet.notifyId() & QMdmmCore::Protocol::NotifyFromAgentMask) == 0)
            break;

        void (ClientP::*call)(const QJsonValue &) = notifyCallbacks().value(packet.notifyId(), nullptr);
        if (call == nullptr) {
            qWarning().noquote() << u"ClientP::replay: line "_s + QString::number(replayIndex) + u" of "_s + replayPath + u" is a notify this client has no handler for"_s;
            replayPacer->stop();
            return false;
        }
        (this->*call)(packet.value());
        break;
    }
    case QMdmmCore::Protocol::TypeRequest: {
        // Read for what it is, then passed over rather than handed over. A request is the server
        // asking this seat to decide, and a replay has no seat to ask: the game these lines come
        // from is over, and there is no socket here for an answer to go out on. Handing one over
        // would put the operation side's question pages up over a finished game -- one page, with
        // its own deadline, for every request the record holds. Nothing is lost by passing it
        // over: a request moves no state (doc/protocol.md), so the room comes out the same either
        // way.
        //
        // A request id this client has no handler for is still reported: a record holding a line
        // the client cannot place is a record this client cannot vouch for, handed over or not.
        if (!requestCallbacks().contains(packet.requestId())) {
            qWarning().noquote() << u"ClientP::replay: line "_s + QString::number(replayIndex) + u" of "_s + replayPath + u" is a request this client has no handler for"_s;
            replayPacer->stop();
            return false;
        }
        break;
    }
    case QMdmmCore::Protocol::TypeReply:
        // This end's own answers, the up-link lines of its record. The game they answered is in the
        // file as the notify that came of it, and a reply moves no state.
        break;
    default:
        qWarning().noquote() << u"ClientP::replay: line "_s + QString::number(replayIndex) + u" of "_s + replayPath + u" is neither a request, a reply nor a notify"_s;
        replayPacer->stop();
        return false;
    }

    if (replayFinished())
        replayPacer->stop();
    return true;
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::socketErrorOccurred(const Socket::Error &error)
{
    handleSocketGone(error.errorString);
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::socketDisconnected()
{
    handleSocketGone(u"Disconnected"_s);
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::handleSocketGone(const QString &errorString)
{
    if (socket == nullptr)
        return;

    // The heartbeat belongs to the connection it pings: disarm it together with the socket, so a
    // disconnected client stops pinging and can never address a socket that is going away.
    // connectSocket() re-arms it once there is a connection again. The pong deadline goes with it,
    // and so do the window that deadline judges and the reading it was measuring.
    heartbeatTimer->stop();
    pongDeadline->stop();
    connected = false;
    roundTripTime = -1;
    newestAnsweredPing = -1;
    pongWindow.invalidate();

    // Detach first so a second signal from the same socket (error + disconnected
    // often fire back to back) can't re-enter this handler.
    socket->disconnect(this);
    socket->deleteLater();

    // Only notify the upper layer once per disconnect episode. Retries that fail
    // again keep the client in the "disconnected" state without spamming.
    if (!reconnectInProgress) {
        reconnectInProgress = true;
        reconnectAttempts = 0;
        emit q->socketConnectionLost(errorString, Client::QPrivateSignal());
    }

    scheduleReconnect();
}

// NOLINTNEXTLINE(readability-make-member-function-const)
bool ClientP::connectSocket()
{
    // The client's objectName is its playerName and is registered as the self Agent's key in
    // initSelfAgent(). It must not change afterwards: guard the invariant so a rename during
    // the client's lifetime is caught in debug builds, instead of silently desynchronizing the
    // agents key from the sign-in playerName.
    Q_ASSERT(q->objectName() == selfAgent->objectName());

    socket = new Socket(this);
    connect(socket, &Socket::socketDisconnected, this, &ClientP::socketDisconnected);
    connect(socket, &Socket::socketErrorOccurred, this, &ClientP::socketErrorOccurred);
    connect(socket, &Socket::packetReceived, this, &ClientP::socketPacketReceived);
    // The up-link half of this client's record of the game: the send slots put their packets out
    // through this one signal rather than writing to the socket themselves, so a connection here
    // is the whole of what leaves this end. A client that reconnects mid-game gets a new socket and
    // therefore this connection again, and goes on writing into the same record: the record is of
    // the game, not of the connection. The direction is bound here rather than left to the
    // recorder: this signal is the way out, and what arrives by `Socket::packetReceived` goes the
    // other way.
    connect(socket, &Socket::sendPacket, this, [this](const QMdmmCore::Packet &packet) { recordPacket(packet, RecordDirection::Out); });
    if (socket->connectToHost(host)) {
        connected = true;
        // Arm the heartbeat: while the client has a connection, NotifyPingServer goes out every
        // heartbeat interval, which is what lets a server tell an idle player from a gone one.
        heartbeatTimer->start();
        // And the deadline those pings are answered within: a server that never answers the first
        // one is as gone as one that stops answering later, so the clock starts here rather than
        // at the first pong.
        armPongDeadline();
        return true;
    }

    // The host does not map to a known transport. Drop the socketless wrapper so
    // socket stays null and the caller can report the failure.
    connected = false;
    socket->disconnect(this);
    socket->deleteLater();
    return false;
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::scheduleReconnect()
{
    if (reconnectAttempts >= MaxReconnectAttempts) {
        // Out of retries: stay disconnected and let the upper layer decide.
        reconnectInProgress = false;
        reconnectTimer->stop();
        emit q->socketErrorDisconnected(u"Reconnect failed"_s, Client::QPrivateSignal());
        return;
    }

    const int interval = ReconnectBaseIntervalMs * static_cast<int>(1U << std::min(static_cast<unsigned int>(reconnectAttempts), 4U));
    reconnectTimer->start(std::min(interval, ReconnectMaxIntervalMs));
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::reconnectTimeout()
{
    ++reconnectAttempts;
    if (connectSocket())
        return;

    // The saved host is not connectable (invalid transport). No point retrying.
    reconnectInProgress = false;
    reconnectTimer->stop();
    emit q->socketErrorDisconnected(u"Reconnect failed"_s, Client::QPrivateSignal());
}

void ClientP::armPongDeadline()
{
    // A pong, or a new connection, is the start of a window: the pings that follow are the questions
    // the deadline will be judging. Whatever the previous window sent is not part of it.
    pongWindow.invalidate();
    pongDeadline->start();
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::heartbeatTimeout()
{
    if (socket == nullptr)
        return;

    // The stamp below goes out to the server and comes back on the pong, so it is the wall clock:
    // it is half of the reading, not a duration measured here. The window's age is read off its own
    // clock instead, and that one is elapsed time (see pongWindow).
    const qint64 sentAt = QDateTime::currentMSecsSinceEpoch();
    if (!pongWindow.isValid())
        pongWindow.start();
    emit socket->sendPacket(QMdmmCore::Packet(QMdmmCore::Protocol::NotifyPingServer, sentAt));
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ClientP::pongDeadlinePassed()
{
    // Nothing has been read back for three heartbeat intervals -- but an answer can only be missing
    // if a question was left standing, and this deadline is the only thing here that can tell the
    // two apart. A peer that is a live process no longer serving is the case it exists for: the
    // socket is still open, which is exactly what a kernel acknowledges while nothing behind it
    // answers. The other case has the same shape from the inside and the opposite cause: a client
    // whose own event loop was away for longer than the deadline -- a modal dialog, a long
    // synchronous call, a machine that was suspended -- comes back with both timers overdue, the
    // heartbeat sends a ping on the way back and the deadline runs out right behind it, before
    // anything could have answered. Reporting that as "the server stopped answering" is a wrong
    // answer to the one question this path exists to answer, and the error string is all a reader
    // gets to tell them apart. A modal dialog and a long synchronous call hold wherever the
    // process itself keeps running, because the clock the window is read off advances through
    // them either way. A suspended machine is the one whose answer depends on that clock: whether
    // it runs while the machine is suspended is a property of the platform's implementation, and
    // it has not been measured here. Where it runs, the window comes back overdue as described;
    // where it stops, a window opened before the suspension comes back younger than the absence,
    // and this path is not reached at all.
    //
    // So the window is judged only once one of its pings has had a whole heartbeat interval to be
    // answered in. One that has not is a client that never really asked: it gets another window
    // rather than a verdict. A server that is really silent takes the connection on the expiry
    // after that, and one that is alive answers the ping the heartbeat just sent and restarts the
    // deadline before it can run out again.
    //
    // What is judged is what has been read, not what has arrived. A client that was away with an
    // answer already in the socket buffer comes back to a deadline that runs out with the pong in
    // hand and no read that has taken it off the socket, and from here that cannot be told apart
    // from a server that never answered. Whether the pending bytes or the overdue timer is
    // dispatched first is not specified on either platform, so that one window can still be judged
    // as silence; a fix would have to ask the socket whether anything is waiting there before it
    // calls the question unanswered.
    //
    // The age of the window is read off an elapsed-time clock, and so is the deadline it is read
    // against. The wall clock the ping carries would answer this question too, and would answer it
    // wrongly after an adjustment: set back by an interval, it makes a window that has been open
    // for a while look younger than it is, and the verdict arrives once the clock has caught up.
    if (pongWindow.isValid() && pongWindow.hasExpired(heartbeatTimer->interval())) {
        handleSocketGone(u"the server stopped answering pings"_s);
        return;
    }

    armPongDeadline();
}

} // namespace p
} // namespace QMdmmNetworking
