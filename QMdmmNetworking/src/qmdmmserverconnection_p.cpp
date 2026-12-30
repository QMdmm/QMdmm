// SPDX-License-Identifier: AGPL-3.0-or-later

#include "qmdmmserverconnection_p.h"
#include "qmdmmtranscript_p.h"

#include <QMdmmCoreGlobal>
#include <QMdmmProtocol>

#include <QDateTime>
#include <QJsonArray>
#include <QRandomGenerator>
#include <QTimer>

#include <cmath>
#include <cstdint>
#include <limits>

using namespace Qt::StringLiterals;

namespace QMdmmNetworking {
namespace p {

bool parseAgentState(const QJsonValue &v, QMdmmCore::Data::AgentState *out)
{
    if (!v.isDouble())
        return false;

    const double d = v.toDouble();
    if (d != std::floor(d) || d < 0.0 || d > static_cast<double>(std::numeric_limits<std::uint8_t>::max()))
        return false;

    *out = QMdmmCore::Data::AgentState(static_cast<QMdmmCore::Data::AgentStateEnum>(static_cast<std::uint8_t>(d)));
    return true;
}

const QHash<QMdmmCore::Protocol::NotifyId, void (ServerConnectionP::*)(const QJsonValue &)> &ServerConnectionP::notifyCallbacks()
{
    static const QHash<QMdmmCore::Protocol::NotifyId, void (ServerConnectionP::*)(const QJsonValue &)> callbacks {
        std::make_pair(QMdmmCore::Protocol::NotifySpeak, &ServerConnectionP::receiveSpeak),
        std::make_pair(QMdmmCore::Protocol::NotifyStateChange, &ServerConnectionP::receiveStateChange),
    };
    return callbacks;
}

const QHash<QMdmmCore::Protocol::RequestId, void (ServerConnectionP::*)(const QJsonValue &)> &ServerConnectionP::replyCallbacks()
{
    static const QHash<QMdmmCore::Protocol::RequestId, void (ServerConnectionP::*)(const QJsonValue &)> callbacks {
        std::make_pair(QMdmmCore::Protocol::RequestRockPaperScissors, &ServerConnectionP::decodeRockPaperScissorsReply),
        std::make_pair(QMdmmCore::Protocol::RequestActionOrder, &ServerConnectionP::decodeActionOrderReply),
        std::make_pair(QMdmmCore::Protocol::RequestAction, &ServerConnectionP::decodeActionReply),
        std::make_pair(QMdmmCore::Protocol::RequestUpgrade, &ServerConnectionP::decodeUpgradeReply),
    };
    return callbacks;
}

const QHash<QMdmmCore::Protocol::RequestId, void (ServerConnectionP::*)()> &ServerConnectionP::defaultReplyCallbacks()
{
    static const QHash<QMdmmCore::Protocol::RequestId, void (ServerConnectionP::*)()> callbacks {
        std::make_pair(QMdmmCore::Protocol::RequestRockPaperScissors, &ServerConnectionP::defaultReplyRockPaperScissors),
        std::make_pair(QMdmmCore::Protocol::RequestActionOrder, &ServerConnectionP::defaultReplyActionOrder),
        std::make_pair(QMdmmCore::Protocol::RequestAction, &ServerConnectionP::defaultReplyAction),
        std::make_pair(QMdmmCore::Protocol::RequestUpgrade, &ServerConnectionP::defaultReplyUpgrade),
    };
    return callbacks;
}

// Extra tolerance in seconds added on top of ServerConfiguration::requestTimeout for the
// request timer. The timer only backstops abnormal cases (D-020): a healthy client replies
// or gives up on its own; if it does neither within requestTimeout + grace, the server
// treats the timeout as a disconnect (see ServerConnectionP::requestTimeout). A
// requestTimeout of 0 means "no timeout" and leaves the timer unarmed entirely, so this
// grace only applies to non-zero values (feedback 86).
int ServerConnectionP::requestTimeoutGracePeriod = 60;

namespace {

// Where the record of this connection's game is kept, and what it is called.
//
// The directory is the records one (see recordsDirectory): a game's packets are data the run
// produced, not something an operator configures, and one file per connection there is what makes
// each file a single view of the game. The name is the one a record of a view is given everywhere
// (see recordFileName); the view is the player this connection signed in as.
//
// The record begins with the configuration the room hands this player on joining, not at the
// game's start: the room sends that configuration to each player before it tells anyone the game
// has begun, including the player whose arrival filled it. So the instant in the name is the one
// the file's own first line was written at, not the one the room filled at.
QString transcriptFilePath(const QString &playerName)
{
    const QString directory = recordsDirectory();
    return directory + u'/' + recordFileName(playerName);
}

} // namespace

ServerConnectionP::ServerConnectionP(Agent *agent, const QMdmmCore::LogicConfiguration &logicConfiguration, const QMdmmCore::SessionConfiguration &sessionConfiguration,
                                     QObject *parent)
    : QObject(parent)
    , agent(agent)
    , conf(logicConfiguration)
    , sessionConf(sessionConfiguration)
    , currentRequest(QMdmmCore::Protocol::RequestInvalid)
    , requestTimeoutEnabled(sessionConfiguration.requestTimeout() > 0)
    , requestTimer(new QTimer(this))
    , heartbeatDeadline(new QTimer(this))
    , recordState(RecordState::Recording)
{
    // The record of the game this connection carries. Both directions are written from a single
    // place each: the down-link through emitPacket, which is how a packet this connection produces
    // leaves it, and the up-link through packetReceived. One place per direction is what makes the
    // file complete without any other code having to know it exists. The record hangs on the
    // production side rather than on the sendPacket signal so that the catch-up, which re-sends
    // events the peer already missed, does not write them into the file a second time.

    // The interval only matters when the timer is armed at all: at 0 it is never started, so the
    // value set here goes unused.
    requestTimer->setInterval((sessionConfiguration.requestTimeout() + requestTimeoutGracePeriod) * 1000);
    requestTimer->setSingleShot(true);
    // Named for the same reason the deadline below is: a reader that wants this timer can ask for
    // it by name. Taking it as whatever is left once the silence deadline is set aside works only
    // while the class owns exactly two timers, and starts naming the wrong one the day a third
    // arrives -- the interval it then changes and the armed state it then reads belong to a timer
    // nobody meant.
    requestTimer->setObjectName(u"request"_s);
    connect(requestTimer, &QTimer::timeout, this, &ServerConnectionP::requestTimeout);

    heartbeatDeadline->setInterval(heartbeatSilenceTimeout * 1000);
    heartbeatDeadline->setSingleShot(true);
    // Named so a reader of the connection's timers can tell the two apart without knowing the
    // request timeout this one happened to be built with.
    heartbeatDeadline->setObjectName(u"heartbeatDeadline"_s);
    connect(heartbeatDeadline, &QTimer::timeout, this, &ServerConnectionP::peerWentSilent);

    // Wire the Agent's notification signals to this connection's encode-and-send slots. The
    // Agent forwards a notifyXxx() call as the corresponding xxxNotified signal; this connection
    // turns the strong-typed notification back into a wire packet and sends it.
    connect(agent, &Agent::configurationNotified, this, &ServerConnectionP::sendConfigurationNotified);
    connect(agent, &Agent::agentStateChangeNotified, this, &ServerConnectionP::sendAgentStateChangeNotified);
    connect(agent, &Agent::playerAddNotified, this, &ServerConnectionP::sendPlayerAddNotified);
    connect(agent, &Agent::playerRemoveNotified, this, &ServerConnectionP::sendPlayerRemoveNotified);
    connect(agent, &Agent::gameStartNotified, this, &ServerConnectionP::sendGameStartNotified);
    connect(agent, &Agent::roundStartNotified, this, &ServerConnectionP::sendRoundStartNotified);
    connect(agent, &Agent::rockPaperScissorsNotified, this, &ServerConnectionP::sendRockPaperScissorsNotified);
    connect(agent, &Agent::actionOrderNotified, this, &ServerConnectionP::sendActionOrderNotified);
    connect(agent, &Agent::actionNotified, this, &ServerConnectionP::sendActionNotified);
    connect(agent, &Agent::roundOverNotified, this, &ServerConnectionP::sendRoundOverNotified);
    connect(agent, &Agent::upgradeNotified, this, &ServerConnectionP::sendUpgradeNotified);
    connect(agent, &Agent::gameOverNotified, this, &ServerConnectionP::sendGameOverNotified);
    connect(agent, &Agent::speakNotified, this, &ServerConnectionP::sendSpeakNotified);

    // Wire the Agent's request signals to this connection's encode-and-send slots. The Agent
    // forwards a requestXxx() call as the corresponding xxxRequested signal; this connection turns
    // the strong-typed request back into a wire packet and sends it.
    connect(agent, &Agent::rockPaperScissorsRequested, this, &ServerConnectionP::sendRockPaperScissorsRequested);
    connect(agent, &Agent::actionOrderRequested, this, &ServerConnectionP::sendActionOrderRequested);
    connect(agent, &Agent::actionRequested, this, &ServerConnectionP::sendActionRequested);
    connect(agent, &Agent::upgradeRequested, this, &ServerConnectionP::sendUpgradeRequested);
}

ServerConnectionP::~ServerConnectionP()
{
    // The record ends where the connection does. A game that ended puts its own last line in the
    // file and closes it there (see recordPacket); this is the other way a record can end -- the
    // connection went away while the game was still going, or the room ended without broadcasting a
    // verdict (a game all of whose players dropped ends silently, see LogicRunnerP::agentDisconnected).
    // Either way the file keeps the lines it had and gains none after them, and the state is moved
    // on with the close so that a packet produced while the connection is being torn down cannot be
    // appended to a record that has already ended. The record is not marked otherwise: what it holds
    // is what went over the wire, and saying more in it would be putting words in the game's mouth.
    if (recordState == RecordState::Recording) {
        if (transcript != nullptr)
            transcript->close();
        recordState = RecordState::Abandoned;
    }
}

void ServerConnectionP::setSocket(Socket *_socket)
{
    if (socket != nullptr)
        socket->deleteLater();

    socket = _socket;
    if (socket != nullptr) {
        connect(socket, &Socket::packetReceived, this, &ServerConnectionP::packetReceived);
        // The socket drop is handled by onSocketDisconnected, which translates it into an
        // Agent event (see there). The room only ever deals with agents, never sockets.
        connect(socket, &Socket::socketDisconnected, this, &ServerConnectionP::onSocketDisconnected);
        connect(this, &ServerConnectionP::sendPacket, socket, &Socket::sendPacket);

        // A socket is bound when the peer signs in (or signs in again after a drop), so binding one
        // is the moment the peer last spoke as far as this connection is concerned: the silence
        // deadline starts over from here.
        heartbeatDeadline->start(heartbeatSilenceTimeout * 1000);
    }
}

QString ServerConnectionP::recordFilePath() const
{
    return transcript != nullptr ? transcript->filePath() : QString();
}

void ServerConnectionP::onSocketDisconnected()
{
    // Translate the socket drop into an Agent event (D-018: the socket is digested at the
    // server/wire layer, and the room only ever sees agents). Clean up the socket, mark the
    // agent offline, auto-reply any in-flight request so the logic keeps advancing, then emit
    // the disconnect as an agent event -- the room then decides whether to drop the agent
    // (not full) or preserve its seat for a reconnect (full).
    if (socket != nullptr) {
        socket->deleteLater();
        socket = nullptr;
    }

    // The deadline is about a peer that is holding a socket; with no socket there is nothing left
    // to give up on. A reconnect arms it again through setSocket(). Lines written from here on are
    // produced for a seat nobody is listening to yet, and are what the catch-up has to hand over
    // (see replayMissedNotifies); the record keeps them all the same, and where the catch-up starts
    // is the peer's own count rather than anything noted here.
    heartbeatDeadline->stop();

    QMdmmCore::Data::AgentState state = agent->state();
    state.setFlag(QMdmmCore::Data::StateMaskOnline, false).setFlag(QMdmmCore::Data::StateMaskTrust, false);
    agent->setState(state);

    // If there is an active request, answer it with the default reply so the logic is not left
    // waiting on the gone player. executeDefaultReply handles the no-active-request case as a
    // no-op (the not-full case, where the game has not started yet).
    executeDefaultReply();

    emit agentDisconnected(agent);
}

void ServerConnectionP::addRequest(QMdmmCore::Protocol::RequestId requestId, const QJsonValue &value)
{
    currentRequest = requestId;
    currentRequestValue = value;

    if (socket != nullptr) {
        emitPacket(QMdmmCore::Packet(QMdmmCore::Protocol::TypeRequest, requestId, value));
        // With no timeout configured the request stays open until the client answers; the logic
        // keeps waiting rather than treating silence as a disconnect (feedback 86).
        if (requestTimeoutEnabled)
            requestTimer->start();
    } else {
        // No socket: the request cannot go over the wire, so the connection answers it itself
        // with the default reply. This reply must be *asynchronous*, never synchronous -- the
        // request/reply flow is event-driven by design:
        // 1. addRequest is reached from a sendXxxRequested slot triggered by the Agent's
        //    xxxRequested signal (i.e. from inside LogicRunnerP's request handler). Doing the
        //    default reply synchronously there re-enters the request handler and stalls the
        //    event loop with the reply's work.
        // 2. The reply is designed to be delivered asynchronously; a synchronous reply would
        //    reach the logic side before the request handler returns, breaking the ordering.
        QTimer::singleShot(0, Qt::CoarseTimer, this, &ServerConnectionP::executeDefaultReply);
    }
}

void ServerConnectionP::decodeRockPaperScissorsReply(const QJsonValue &value)
{
    // A statically checkable invalid value (wrong JSON type, out-of-range enum, oversized array)
    // is an abnormal case (D-025): drop the connection *and* answer the in-flight request with its
    // default reply so the logic is not left waiting on a misbehaving client (D-030 decode-layer
    // full defense). socket->setError records the protocol error and disconnects the transport,
    // which walks socketDisconnected -> onSocketDisconnected -> agentDisconnected.
    //
    // The default reply must be emitted explicitly here (defaultReplyRockPaperScissors) and not
    // left to the disconnect path: packetReceived clears currentRequest *before* invoking this
    // decode callback, so the executeDefaultReply() reached via setError -> onSocketDisconnected
    // is a no-op. Do not let both fire (only reachable if the currentRequest clearing is
    // reordered), or the request would receive two default replies.
// NOLINTBEGIN(cppcoreguidelines-avoid-do-while)
#define PROTOCOLERROR                                  \
    do {                                               \
        socket->setError({Socket::ProtocolError, {}}); \
        defaultReplyRockPaperScissors();               \
        return;                                        \
    } while (0)

    if (!value.isDouble())
        PROTOCOLERROR;

    QMdmmCore::Data::RockPaperScissors rps = static_cast<QMdmmCore::Data::RockPaperScissors>(value.toInt());
    switch (rps) {
    case QMdmmCore::Data::Rock:
    case QMdmmCore::Data::Paper:
    case QMdmmCore::Data::Scissors:
        break;
    default:
        PROTOCOLERROR;
    }

    agent->rockPaperScissors(rps);

#undef PROTOCOLERROR
    // NOLINTEND(cppcoreguidelines-avoid-do-while)
}

void ServerConnectionP::decodeActionOrderReply(const QJsonValue &value)
{
    // Same implicit contract as decodeRockPaperScissorsReply: the disconnect path triggered by
    // setError runs executeDefaultReply as a no-op (currentRequest is already cleared), so the
    // default reply must be emitted explicitly here.
// NOLINTBEGIN(cppcoreguidelines-avoid-do-while)
#define PROTOCOLERROR                                  \
    do {                                               \
        socket->setError({Socket::ProtocolError, {}}); \
        defaultReplyActionOrder();                     \
        return;                                        \
    } while (0)

    if (!value.isArray())
        PROTOCOLERROR;

    QJsonArray arr = value.toArray();

    // The reply carries at most one entry per requested selection (0 = yield that opportunity,
    // 1..maximumOrder = strive for an order). An oversized array is an abnormal case (D-025 /
    // D-030: statically checkable invalid value -> drop the connection).
    const int selectionNum = currentRequestValue.toObject().value(u"selectionNum"_s).toInt();
    if (arr.size() > selectionNum)
        PROTOCOLERROR;

    QList<int> ao;
    for (QJsonArray::const_iterator it = arr.constBegin(); it != arr.constEnd(); ++it) {
        if (!it->isDouble())
            PROTOCOLERROR;
        ao << it->toInt();
    }

    agent->actionOrder(ao);

#undef PROTOCOLERROR
    // NOLINTEND(cppcoreguidelines-avoid-do-while)
}

void ServerConnectionP::decodeActionReply(const QJsonValue &value)
{
    // Same implicit contract as decodeRockPaperScissorsReply: the disconnect path triggered by
    // setError runs executeDefaultReply as a no-op (currentRequest is already cleared), so the
    // default reply must be emitted explicitly here.
// NOLINTBEGIN(cppcoreguidelines-avoid-do-while)
#define PROTOCOLERROR                                  \
    do {                                               \
        socket->setError({Socket::ProtocolError, {}}); \
        defaultReplyAction();                          \
        return;                                        \
    } while (0)

    if (!value.isObject())
        PROTOCOLERROR;

    QJsonObject arr = value.toObject();

    if (!arr.contains(u"action"_s))
        PROTOCOLERROR;
    QJsonValue vaction = arr.value(u"action"_s);
    if (!vaction.isDouble())
        PROTOCOLERROR;
    QMdmmCore::Data::Action act = static_cast<QMdmmCore::Data::Action>(vaction.toInt());
    switch (act) {
    case QMdmmCore::Data::DoNothing:
    case QMdmmCore::Data::BuyKnife:
    case QMdmmCore::Data::BuyHorse:
    case QMdmmCore::Data::Slash:
    case QMdmmCore::Data::Kick:
    case QMdmmCore::Data::Move:
    case QMdmmCore::Data::LetMove:
        break;
    default:
        PROTOCOLERROR;
    }

    QString toPlayer;
    switch (act) {
    case QMdmmCore::Data::Slash:
    case QMdmmCore::Data::Kick:
    case QMdmmCore::Data::LetMove: {
        if (!arr.contains(u"toPlayer"_s))
            PROTOCOLERROR;
        QJsonValue vtoPlayer = arr.value(u"toPlayer"_s);
        if (!vtoPlayer.isString())
            PROTOCOLERROR;
        toPlayer = vtoPlayer.toString();
        break;
    }
    default:
        break;
    }

    int toPlace = 0;
    switch (act) {
    case QMdmmCore::Data::Move:
    case QMdmmCore::Data::LetMove: {
        if (!arr.contains(u"toPlace"_s))
            PROTOCOLERROR;
        QJsonValue vtoPlace = arr.value(u"toPlace"_s);
        if (!vtoPlace.isDouble())
            PROTOCOLERROR;
        toPlace = vtoPlace.toInt();
        break;
    }
    default:
        break;
    }

    agent->action(act, toPlayer, toPlace);

#undef PROTOCOLERROR
    // NOLINTEND(cppcoreguidelines-avoid-do-while)
}

void ServerConnectionP::decodeUpgradeReply(const QJsonValue &value)
{
    // Same implicit contract as decodeRockPaperScissorsReply: the disconnect path triggered by
    // setError runs executeDefaultReply as a no-op (currentRequest is already cleared), so the
    // default reply must be emitted explicitly here.
// NOLINTBEGIN(cppcoreguidelines-avoid-do-while)
#define PROTOCOLERROR                                  \
    do {                                               \
        socket->setError({Socket::ProtocolError, {}}); \
        defaultReplyUpgrade();                         \
        return;                                        \
    } while (0)

    if (!value.isArray())
        PROTOCOLERROR;

    QJsonArray arr = value.toArray();

    // The reply may upgrade at most once per remaining upgrade opportunity; an oversized array is
    // an abnormal case (D-025 / D-030: statically checkable invalid value -> drop the connection).
    const int remainingTimes = currentRequestValue.toInt(1);
    if (arr.size() > remainingTimes)
        PROTOCOLERROR;

    QList<QMdmmCore::Data::UpgradeItem> ups;
    for (QJsonArray::const_iterator it = arr.constBegin(); it != arr.constEnd(); ++it) {
        if (!it->isDouble())
            PROTOCOLERROR;
        QMdmmCore::Data::UpgradeItem up = static_cast<QMdmmCore::Data::UpgradeItem>(it->toInt());
        switch (up) {
        case QMdmmCore::Data::UpgradeKnife:
        case QMdmmCore::Data::UpgradeHorse:
        case QMdmmCore::Data::UpgradeMaxHp:
            break;
        default:
            PROTOCOLERROR;
        }
        ups << up;
    }

    agent->upgrade(ups);

#undef PROTOCOLERROR
    // NOLINTEND(cppcoreguidelines-avoid-do-while)
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ServerConnectionP::defaultReplyRockPaperScissors()
{
    agent->rockPaperScissors(static_cast<QMdmmCore::Data::RockPaperScissors>(QRandomGenerator::global()->generate() % 3));
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ServerConnectionP::defaultReplyActionOrder()
{
    QJsonObject ob = currentRequestValue.toObject();
    QJsonArray arr = ob.value(u"remainedOrders"_s).toArray();
    int num = ob.value(u"selectionNum"_s).toInt();
    QList<int> ao;
    ao.reserve(num);
    while ((num--) != 0)
        ao.append(arr.takeAt(0).toInt());

    agent->actionOrder(ao);
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ServerConnectionP::defaultReplyAction()
{
    agent->action(QMdmmCore::Data::DoNothing, {}, 0);
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ServerConnectionP::defaultReplyUpgrade()
{
    // The default reply must not leave the upgrade phase stuck: any list that fails
    // Logic::upgradeFeasible is replaced by a feasible fallback (D-036) that still advances
    // the phase. The
    // connection cannot build a feasible list because it has no access to each stat's
    // remaining-upgrade count (that state lives in the Logic thread's Room, not in the wire
    // layer). It therefore deliberately sends an empty list -- an infeasible reply -- and lets
    // Logic's fallback take over: upgradeReply auto-spends the absent (disconnected / timed
    // out) player's upgrade point for them, knife damage first (see Logic::upgradeReply). The
    // old code filled every point into UpgradeMaxHp, which upgradeFeasible rejects once that
    // stat is maxed out (reachable in later rounds), permanently stalling the upgrade phase.
    agent->upgrade({});
}

void ServerConnectionP::packetReceived(const QMdmmCore::Packet &packet)
{
    if (socket == nullptr)
        return;

    // Recorded before the packet is judged, the same way the deadline below is restarted before
    // it: what the record holds is what the connection carried, including a packet that is about
    // to get the peer dropped for it.
    recordPacket(packet, RecordDirection::In);

    // Whatever the packet is -- a ping the connection does not handle itself, a reply, a notify --
    // a packet is the peer proving it is still there, which is the whole of what the silence
    // deadline asks. It is restarted before the packet is judged, so a peer that sends something
    // unusable is dropped for the packet rather than for the silence that follows it.
    heartbeatDeadline->start(heartbeatSilenceTimeout * 1000);

    if (packet.type() == QMdmmCore::Protocol::TypeNotify) {
        // A notify addressed to the agent (speak) is decoded and handed to the Agent.
        if ((packet.notifyId() & QMdmmCore::Protocol::NotifyToAgentMask) != 0) {
            void (ServerConnectionP::*call)(const QJsonValue &) = notifyCallbacks().value(packet.notifyId(), nullptr);
            if (call != nullptr)
                (this->*call)(packet.value());
            else
                socket->setError({.code = Socket::ProtocolError, .errorString = {}});
            return;
        }

        // A notify addressed to the server (ping / sign-in) is handled by ServerP, which is also
        // connected to this socket's packetReceived; this connection leaves it alone.
        if ((packet.notifyId() & QMdmmCore::Protocol::NotifyToServerMask) != 0)
            return;

        // Anything else is an abnormal notify (a server/agent-bound notify echoed back, or an
        // invalid notify id): drop the connection and answer any in-flight request with its
        // default reply so the logic is not left waiting on a misbehaving client (D-025).
        socket->setError({.code = Socket::ProtocolError, .errorString = {}});
        executeDefaultReply();
        return;
    }

    if (packet.type() == QMdmmCore::Protocol::TypeReply) {
        if (currentRequest == packet.requestId()) {
            requestTimer->stop();
            // A null reply value is the protocol's "give up" marker (every legal reply value is
            // non-null), so it means the client has no answer and the default reply applies. Note
            // executeDefaultReply reads currentRequest before clearing it, so it must be called
            // *before* resetting currentRequest below.
            if (packet.value().isNull()) {
                executeDefaultReply();
            } else {
                currentRequest = QMdmmCore::Protocol::RequestInvalid;
                void (ServerConnectionP::*call)(const QJsonValue &) = replyCallbacks().value(packet.requestId(), nullptr);
                if (call != nullptr)
                    (this->*call)(packet.value());
                else
                    socket->setError({.code = Socket::ProtocolError, .errorString = {}});
            }
            return;
        }

        // A reply that does not match the in-flight request is an ordering mismatch: drop the
        // connection and answer the in-flight request with its default reply (D-025).
        socket->setError({.code = Socket::ProtocolError, .errorString = {}});
        executeDefaultReply();
        return;
    }

    // A request or an invalid/unknown packet type from the client is abnormal: requests only
    // originate from the Logic. Drop the connection and answer any in-flight request (D-025).
    socket->setError({.code = Socket::ProtocolError, .errorString = {}});
    executeDefaultReply();
}

void ServerConnectionP::sendRockPaperScissorsRequested(const QStringList &playerNames, int strivedOrder)
{
    QJsonObject ob;
    ob.insert(u"playerNames"_s, QJsonArray::fromStringList(playerNames));
    ob.insert(u"strivedOrder"_s, strivedOrder);
    addRequest(QMdmmCore::Protocol::RequestRockPaperScissors, ob);
}

void ServerConnectionP::sendActionOrderRequested(const QList<int> &remainedOrders, int maximumOrder, int selectionNum)
{
    QJsonObject ob;
    QJsonArray arr;
    for (int remainedOrder : std::as_const(remainedOrders))
        arr.append(remainedOrder);
    ob.insert(u"remainedOrders"_s, arr);
    ob.insert(u"maximumOrder"_s, maximumOrder);
    ob.insert(u"selectionNum"_s, selectionNum);
    addRequest(QMdmmCore::Protocol::RequestActionOrder, ob);
}

void ServerConnectionP::sendActionRequested(int currentOrder)
{
    addRequest(QMdmmCore::Protocol::RequestAction, currentOrder);
}

void ServerConnectionP::sendUpgradeRequested(int remainingTimes)
{
    addRequest(QMdmmCore::Protocol::RequestUpgrade, remainingTimes);
}

void ServerConnectionP::sendConfigurationNotified()
{
    // The pair, not one flat object: the rules and the session settings have no key in common
    // today, and a field added to either side later would land on top of the other one's if they
    // were written side by side. Each type keeps reading its own object whole, and the reader that
    // receives this needs the payload whole -- half of it leaves it with nothing it can commit.
    QJsonObject ob;
    ob.insert(u"logic"_s, conf);
    ob.insert(u"session"_s, sessionConf);
    emitPacket(QMdmmCore::Packet(QMdmmCore::Protocol::NotifyConfiguration, ob));
}

void ServerConnectionP::sendAgentStateChangeNotified(const QString &playerName, const QMdmmCore::Data::AgentState &agentState)
{
    QJsonObject ob;
    ob.insert(u"playerName"_s, playerName);
    ob.insert(u"agentState"_s, static_cast<int>(agentState.toInt()));
    emitPacket(QMdmmCore::Packet(QMdmmCore::Protocol::NotifyAgentStateChanged, ob));
}

void ServerConnectionP::sendPlayerAddNotified(const QString &playerName, const QString &screenName, const QMdmmCore::Data::AgentState &agentState)
{
    QJsonObject ob;
    ob.insert(u"playerName"_s, playerName);
    ob.insert(u"screenName"_s, screenName);
    ob.insert(u"agentState"_s, static_cast<int>(agentState.toInt()));
    emitPacket(QMdmmCore::Packet(QMdmmCore::Protocol::NotifyPlayerAdded, ob));
}

void ServerConnectionP::sendPlayerRemoveNotified(const QString &playerName)
{
    QJsonObject ob;
    ob.insert(u"playerName"_s, playerName);
    emitPacket(QMdmmCore::Packet(QMdmmCore::Protocol::NotifyPlayerRemoved, ob));
}

void ServerConnectionP::sendGameStartNotified()
{
    emitPacket(QMdmmCore::Packet(QMdmmCore::Protocol::NotifyGameStart, {}));
}

void ServerConnectionP::sendRoundStartNotified()
{
    emitPacket(QMdmmCore::Packet(QMdmmCore::Protocol::NotifyRoundStart, {}));
}

void ServerConnectionP::sendRockPaperScissorsNotified(const QHash<QString, QMdmmCore::Data::RockPaperScissors> &replies)
{
    QJsonObject ob;
    for (QHash<QString, QMdmmCore::Data::RockPaperScissors>::const_iterator it = replies.constBegin(); it != replies.constEnd(); ++it)
        ob.insert(it.key(), static_cast<int>(it.value()));
    QMdmmCore::Packet packet(QMdmmCore::Protocol::NotifyRockPaperScissors, ob);
    emitPacket(packet);
}

void ServerConnectionP::sendActionOrderNotified(const QStringList &result)
{
    QJsonArray arr;
    for (const QString &playerName : result)
        arr.append(playerName);
    QMdmmCore::Packet packet(QMdmmCore::Protocol::NotifyActionOrder, arr);
    emitPacket(packet);
}

void ServerConnectionP::sendActionNotified(const QString &playerName, QMdmmCore::Data::Action action, const QString &toPlayer, int toPlace)
{
    QJsonObject ob;
    ob.insert(u"playerName"_s, playerName);
    ob.insert(u"action"_s, static_cast<int>(action));

    switch (action) {
    case QMdmmCore::Data::Slash:
    case QMdmmCore::Data::Kick:
    case QMdmmCore::Data::LetMove:
        ob.insert(u"toPlayer"_s, toPlayer);
        break;
    default:
        break;
    }

    switch (action) {
    case QMdmmCore::Data::Move:
    case QMdmmCore::Data::LetMove:
        ob.insert(u"toPlace"_s, toPlace);
        break;
    default:
        break;
    }

    QMdmmCore::Packet packet(QMdmmCore::Protocol::NotifyAction, ob);
    emitPacket(packet);
}

void ServerConnectionP::sendRoundOverNotified()
{
    emitPacket(QMdmmCore::Packet(QMdmmCore::Protocol::NotifyRoundOver, {}));
}

void ServerConnectionP::sendUpgradeNotified(const QHash<QString, QList<QMdmmCore::Data::UpgradeItem>> &upgrades)
{
    QJsonObject ob;
    for (QHash<QString, QList<QMdmmCore::Data::UpgradeItem>>::const_iterator it = upgrades.constBegin(); it != upgrades.constEnd(); ++it) {
        QJsonArray arr;
        for (QMdmmCore::Data::UpgradeItem up : std::as_const(it.value()))
            arr.append(static_cast<int>(up));
        ob.insert(it.key(), arr);
    }
    QMdmmCore::Packet packet(QMdmmCore::Protocol::NotifyUpgrade, ob);
    emitPacket(packet);
}

void ServerConnectionP::replayMissedNotifies(int receivedNotifyCount) const
{
    // The catch-up is read out of the record this connection wrote, line by line: the notifications
    // are in there because they were produced once, when this connection broadcast them (see
    // recordPacket), and the file is the only place that production is still held. Straight onto the
    // socket, not through emitPacket: what happens here is a transmission of what the connection
    // produced earlier, not another production, and a record that took a line per transmission would
    // end up holding them twice over.
    //
    // Which lines the peer missed: it reports how many of these notifications it was handed in the
    // generation of its seat that is current, so the answer is everything after those. A generation
    // begins at a configuration line, and the count is measured from one of those -- this end reads
    // its own record from the last configuration line in it, which is the line the peer's count
    // starts at. Counting from the file's first line instead would be right only while a seat never
    // changes hands: a player dropped from a room that was not full comes back as a new player, and
    // its own record of the game goes on in the file it has been writing all along, so its count
    // would run from a configuration line that is not in this file at all. Only a generation's own
    // lines are counted, and the ones before it are left out of the arithmetic rather than skipped.
    if (socket == nullptr)
        return;
    if (receivedNotifyCount < 0) {
        // ServerP::signIn turns a negative count away before it reaches this, so the catch-up asked
        // for by a sign-in never carries one: what this line is for is a caller that hands one over
        // anyway -- a count that is not a count is said out loud here, rather than taken for a
        // catch-up that has nothing to do, which is what the same early return would look like.
        qWarning().noquote() << u"the catch-up for "_s + agent->objectName() + u" is not made: the count it reports, "_s + QString::number(receivedNotifyCount)
                + u", is not a count of notifications"_s;
        return;
    }
    if (transcript == nullptr)
        return;

    // The file the writer opened, asked for rather than spelled again: a record's name carries the
    // instant its first line was written at, so a name made here would point at a file that does not
    // exist.
    TranscriptReaderP reader(transcript->filePath(), RecordRead::Growing);
    QList<RecordLine> lines;
    RecordLine line;
    while (reader.nextLine(line))
        lines.append(line);
    if (!reader.errorString().isEmpty()) {
        qWarning().noquote() << u"the catch-up for "_s + agent->objectName() + u" reads no record: "_s + reader.errorString();
        return;
    }

    // The lines the peer's count is about, in the order they were written: the down-link, a notify,
    // and one of those that came from an agent -- the properties the client counted as it received
    // them. Which lines those are is the record reader's to judge (see handedOverPacket).
    QList<QMdmmCore::Packet> handedOver;
    // Where the generation the peer's count is about begins: the last configuration line this
    // record holds, which is the one the peer's count starts at. A re-sent configuration is a line
    // of the same record and of the same seat, so it moves this along with the peer's own count --
    // the two stay on the same line without either end having to say which generation it is on.
    qsizetype generationStart = 0;
    for (const RecordLine &recordLine : lines) {
        QMdmmCore::Packet packet;
        if (!handedOverPacket(recordLine, &packet))
            continue;
        if (packet.notifyId() == QMdmmCore::Protocol::NotifyConfiguration)
            generationStart = handedOver.size();
        handedOver.append(packet);
    }

    // The line the peer's count leaves it at: a peer that has been handed `n` of this generation's
    // lines is waiting for the next one after them. A count that ends exactly at the end of what
    // the record holds is a peer that has nothing left to be given here. One that reaches past that
    // end is the two ends disagreeing about the count or the generation: left to return on the same
    // line, that disagreement would read the same as the peer being caught up.
    const qsizetype firstNotHad = generationStart + static_cast<qsizetype>(receivedNotifyCount);
    if (firstNotHad > handedOver.size()) {
        qWarning().noquote() << u"the catch-up for "_s + agent->objectName() + u" is not made: the count it reports, "_s + QString::number(receivedNotifyCount)
                + u", reaches past the record, which starts its generation at "_s + QString::number(generationStart) + u" and holds "_s + QString::number(handedOver.size())
                + u" handed-over lines"_s;
        return;
    }
    if (firstNotHad == handedOver.size())
        return;

    for (qsizetype i = firstNotHad; i < handedOver.size(); ++i)
        emit socket->sendPacket(handedOver.at(i));
}

void ServerConnectionP::reconnect(Socket *_socket, int receivedNotifyCount)
{
    // Rebind the socket. setSocket is safe because onSocketDisconnected already set the old
    // socket to nullptr before this point, so nothing gets double-deleted.
    setSocket(_socket);

    // Precise catch-up: replay what the client missed. The client reported how many
    // notifications from agents of the current generation it has been handed
    // (receivedNotifyCount) -- the lines counted from the last configuration line of this
    // record -- so the replay starts at that configuration line's place in the handed-over
    // sequence plus the reported count and continues in the order the lines were written. See
    // replayMissedNotifies.
    replayMissedNotifies(receivedNotifyCount);
}

void ServerConnectionP::sendGameOverNotified(const QStringList &playerNames)
{
    emitPacket(QMdmmCore::Packet(QMdmmCore::Protocol::NotifyGameOver, QJsonArray::fromStringList(playerNames)));
}

void ServerConnectionP::sendSpeakNotified(const QString &playerName, const QString &content)
{
    QJsonObject ob;
    ob.insert(u"playerName"_s, playerName);
    ob.insert(u"content"_s, content);
    emitPacket(QMdmmCore::Packet(QMdmmCore::Protocol::NotifySpoken, ob));
}

void ServerConnectionP::emitPacket(const QMdmmCore::Packet &packet)
{
    recordPacket(packet, RecordDirection::Out);

    // Recording is the whole of what a packet produced with no socket bound does here; putting it
    // on the wire is for a connection that still has one. The broadcast that tells every seat its
    // state changed is what reaches this with no socket: a seat whose socket just went away is
    // still a seat of the room, and its own disconnect is reported to it like to the others. The
    // socket it held is on its way out (and during a teardown is already inside its destructor),
    // so sending there would write into a socket no longer open at best.
    if (socket != nullptr)
        emit sendPacket(packet);
}

void ServerConnectionP::recordPacket(const QMdmmCore::Packet &packet, RecordDirection direction)
{
    if (recordState != RecordState::Recording)
        return;

    // No socket is not a reason to leave the packet out. What this seat was produced in the game is
    // the record's subject, and a packet produced while the peer is away is precisely what the
    // catch-up hands it on reconnect (see replayMissedNotifies) -- dropping it here would leave
    // that part of the game in no file at all. The up-link side cannot arrive here without a socket:
    // its own caller has already turned away.
    if (!transcript)
        transcript = std::make_unique<TranscriptWriterP>(transcriptFilePath(agent->objectName()));

    if (!transcript->append(packet.serialize(), direction)) {
        // Nothing is retried after a refusal: a file that cannot be written is not a reason to stop
        // playing, and the reason has been reported once here rather than once per packet.
        recordState = RecordState::Refused;
        qWarning().noquote() << u"the record of "_s + agent->objectName() + u" stops here: "_s + transcript->errorString();
        return;
    }

    // The game over is the last thing the record holds, so the file is closed when that line is in
    // it rather than when the connection goes away: the two are not the same moment, and a
    // connection that outlives its game would otherwise leave a record that looks unfinished.
    if (packet.type() == QMdmmCore::Protocol::TypeNotify && packet.notifyId() == QMdmmCore::Protocol::NotifyGameOver) {
        transcript->close();
        recordState = RecordState::Complete;
    }
}

void ServerConnectionP::requestTimeout()
{
    // A silent client is gone: setError() disconnects the socket, which walks the
    // disconnect path (onSocketDisconnected marks the agent offline and lets the room preserve
    // the seat or drop the agent). The default reply is issued right away so the logic is not
    // left waiting on the gone player.
    if (socket != nullptr)
        socket->setError({.code = Socket::ProtocolError, .errorString = {}});
    executeDefaultReply();
}

void ServerConnectionP::peerWentSilent()
{
    // The peer has sent nothing for as long as the deadline allows, so it is treated as gone: the
    // same disconnect path the request timer takes (onSocketDisconnected marks the agent offline and
    // lets the room preserve the seat or drop the agent), with the reason recorded on the socket so
    // the drop is not mistaken for a request that timed out. A request that happens to be waiting is
    // answered here as well, since its own timer may be longer than this deadline or, with
    // requestTimeout 0, not armed at all.
    if (socket != nullptr) {
        socket->setError({.code = Socket::ProtocolError, .errorString = u"the peer has sent nothing for %1 second(s)"_s.arg(heartbeatSilenceTimeout)});
    }
    executeDefaultReply();
}

void ServerConnectionP::executeDefaultReply()
{
    if (currentRequest != QMdmmCore::Protocol::RequestInvalid) {
        void (ServerConnectionP::*call)() = defaultReplyCallbacks().value(currentRequest, nullptr);
        currentRequest = QMdmmCore::Protocol::RequestInvalid;
        if (call != nullptr)
            (this->*call)();
    }
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ServerConnectionP::receiveSpeak(const QJsonValue &value)
{
    // The value is the Base64-encoded content sent by Client::notifySpeak. The server forwards it
    // verbatim (it does not decode); the receiving client decodes it in ClientP::notifySpoken.
    agent->speak(value.toString());
}

// NOLINTNEXTLINE(readability-make-member-function-const)
void ServerConnectionP::receiveStateChange(const QJsonValue &value)
{
    // The runtime counterpart of the state a sign-in carries: the player's own client declares the
    // state it holds for itself while the connection is up, and the whole of it is applied here --
    // the Trust flag among the rest, not on its own. The connection's agent is the seat this socket
    // signed in as, so the declaration is applied to it directly. The value is read the way a
    // sign-in reads it: a whole number from 0 to 255, with a value the field cannot hold turned
    // away with a reason that names the field. A payload that is not an object is a protocol error
    // with no message of its own.
    if (!value.isObject()) {
        socket->setError({.code = Socket::ProtocolError, .errorString = {}});
        return;
    }

    QMdmmCore::Data::AgentState agentState = QMdmmCore::Data::StateOffline;
    if (!parseAgentState(value.toObject().value(u"agentState"_s), &agentState)) {
        socket->setError({.code = Socket::ProtocolError, .errorString = u"agentState is not a whole number from 0 to 255"_s});
        return;
    }

    agent->setState(agentState);
}
} // namespace p
} // namespace QMdmmNetworking
