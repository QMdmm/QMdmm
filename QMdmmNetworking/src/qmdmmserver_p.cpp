// SPDX-License-Identifier: AGPL-3.0-or-later

#include "qmdmmserver_p.h"

#include "qmdmmagent.h"
#include "qmdmmserverconnection_p.h"
#include "qmdmmsocket.h"
#include "qmdmmtranscript_p.h"

#include <QMdmmProtocol>

#include <QDebug>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>

using namespace Qt::StringLiterals;

namespace QMdmmNetworking {
namespace p {

namespace {

// Reads an agentState a peer declares, in a sign-in or in a state change. The type is a flag set
// over std::uint8_t, so every whole number from 0 to 255 is a legal value -- 0x19 is Online with
// Bot and Trust together -- and only the width and wholeness of the number are checked, never the
// named members. toInt() answers 0 for a value it cannot read, which is StateOffline, so a
// fraction, a negative or a number past the byte is turned away instead of becoming a state.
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

// How often the observers' records are read for lines appended since the last read. The timer
// wakes this read once per interval and hands over the lines the records gained since the
// previous wake; how soon after a line is appended it goes out is left to the timer and the event
// loop.
constexpr int observerFollowIntervalMs = 100;

} // namespace

const QHash<QMdmmCore::Protocol::NotifyId, void (ServerP::*)(Socket *, const QJsonValue &)> &ServerP::notifyCallbacks()
{
    static const QHash<QMdmmCore::Protocol::NotifyId, void (ServerP::*)(Socket *, const QJsonValue &)> callbacks {
        std::make_pair(QMdmmCore::Protocol::NotifyPingServer, &ServerP::pingServer),
        std::make_pair(QMdmmCore::Protocol::NotifySignIn, &ServerP::signIn),
        std::make_pair(QMdmmCore::Protocol::NotifyStateChange, &ServerP::stateChange),
        std::make_pair(QMdmmCore::Protocol::NotifyObserve, &ServerP::observe),
    };
    return callbacks;
}

ServerP::ServerP(ServerConfiguration serverConfiguration_, QMdmmCore::LogicConfiguration logicConfiguration, Server *q)
    : QObject(q)
    , serverConfiguration(std::move(serverConfiguration_))
    , logicConfiguration(std::move(logicConfiguration))
    , q(q)
    , t(nullptr)
    , l(nullptr)
    , w(nullptr)
    , c(nullptr)
    , current(nullptr)
    , observerFollow(new QTimer(this))
{
    // What a client is told about the session is a projection of the server's own configuration:
    // the same keys, under the type the wire carries them in. Spelled out here rather than in
    // the send path so that one place decides what a client is told, and so that a value that never
    // reaches a client -- the ports, the packet size, the room limit -- has nowhere to be written
    // by mistake. Nothing is clamped on the way out: the receiving side parses this with the bounds
    // a configuration file is held to, so a session built in code is expected to keep them.
    sessionConfiguration.setRequestTimeout(serverConfiguration.requestTimeout());
    sessionConfiguration.setSignInTimeout(serverConfiguration.signInTimeout());
    sessionConfiguration.setPlayerNumPerRoom(serverConfiguration.playerNumPerRoom());

    observerFollow->setInterval(observerFollowIntervalMs);
    observerFollow->setObjectName(u"observerFollow"_s);
    connect(observerFollow, &QTimer::timeout, this, &ServerP::followObservers);

    // Tcp
    if (serverConfiguration.tcpEnabled()) {
        t = new QTcpServer(this);

        // Qt post-6.4: new pendingConnectionAvailable signal, emitted after connection is added to pending connection queue
        // instead of the connection is established (Pre 6.3 behavior)
        connect(t, &QTcpServer::pendingConnectionAvailable, this, &ServerP::tcpServerNewConnection);
    }

    // Local
    if (serverConfiguration.localEnabled()) {
        l = new QLocalServer(this);
        l->setSocketOptions(QLocalServer::WorldAccessOption);
        connect(l, &QLocalServer::newConnection, this, &ServerP::localServerNewConnection);
    }

    // WebSocket
    if (serverConfiguration.websocketEnabled()) {
        w = new QWebSocketServer(serverConfiguration.websocketName(), QWebSocketServer::NonSecureMode, this);
        connect(w, &QWebSocketServer::newConnection, this, &ServerP::websocketServerNewConnection);
    }

    // Control plane. Unlike the transports above it is not created from an on/off flag: a port of
    // its own is what asks for it, and 0 -- the default -- is not a port.
    if (serverConfiguration.controlPort() != 0) {
        c = new QTcpServer(this);
        connect(c, &QTcpServer::newConnection, this, &ServerP::controlServerNewConnection);
    }
}

void ServerP::pingServer(Socket *socket, const QJsonValue &packetValue)
{
    emit socket->sendPacket(QMdmmCore::Packet(QMdmmCore::Protocol::NotifyPongServer, packetValue));
}

void ServerP::signIn(Socket *socket, const QJsonValue &packetValue)
{
    // NOLINTBEGIN(cppcoreguidelines-avoid-do-while,cppcoreguidelines-macro-usage)
    do {
        if (!packetValue.isObject())
            break;

        QJsonObject ob = packetValue.toObject();

        // NOLINTBEGIN(bugprone-macro-parentheses)

        // no do .. while (0) here since I'd like 'break' to exit outside this block
        // where "socket->setError(...)" should be done
#define CONF(member, check, convert)               \
    {                                              \
        if (!ob.contains(u"" #member ""_s))        \
            break;                                 \
        QJsonValue v = ob.value(u"" #member ""_s); \
        if (!v.check())                            \
            break;                                 \
        member = convert();                        \
    }

        // NOLINTEND(bugprone-macro-parentheses)

        QString playerName;
        CONF(playerName, isString, v.toString);

        QString screenName;
        CONF(screenName, isString, v.toString);

        // The state a sign-in declares is a flag set over std::uint8_t: every whole number from
        // 0 to 255 is a legal combination, and whether the named flags make sense together is not
        // this handler's to judge. A value the field cannot hold is turned away with a reason that
        // names it rather than left to toInt(), which would read it as StateOffline.
        if (!ob.contains(u"agentState"_s))
            break;

        QMdmmCore::Data::AgentState agentState = QMdmmCore::Data::StateOffline;
        if (!parseAgentState(ob.value(u"agentState"_s), &agentState)) {
            socket->setError({.code = Socket::ProtocolError, .errorString = u"agentState is not a whole number from 0 to 255"_s});
            return;
        }

#undef CONF

        // The client reports how many notifications from agents of the current generation it has
        // been handed -- the lines counted from the last configuration line of its record -- so
        // the server can replay from that configuration line's place in the handed-over sequence
        // plus the reported count (precise catch-up). A fresh sign-in omits the field and
        // defaults to 0 -- harmless, since a seat that has just joined has no record to catch up
        // on.
        //
        // A count is a whole, non-negative number of notifications that fits an int, and it is held
        // to the same reading the configuration pages use (ServerConfiguration::deserialize,
        // LogicConfiguration::deserialize and SessionConfiguration::deserialize): toInt() answers 0
        // for a value it cannot read, and 0 here is the request for the whole generation, so a
        // fraction, a negative or a number past the range of an int would re-send notifications the
        // peer has already applied -- with nothing on either end saying the number was not
        // understood. Such a sign-in is turned away here instead: the field is the peer's own
        // account of what it was handed, and this is where it is parsed.
        const auto parseNonNegativeInt = [](const QJsonValue &v, int *out) {
            if (!v.isDouble())
                return false;

            const double d = v.toDouble();
            if (d != std::floor(d) || d < 0.0 || d > static_cast<double>(std::numeric_limits<int>::max()))
                return false;

            *out = static_cast<int>(d);
            return true;
        };

        int receivedNotifyCount = 0;
        if (ob.contains(u"receivedNotifyCount"_s)) {
            const QJsonValue vreceivedNotifyCount = ob.value(u"receivedNotifyCount"_s);
            if (!parseNonNegativeInt(vreceivedNotifyCount, &receivedNotifyCount)) {
                socket->setError({.code = Socket::ProtocolError, .errorString = u"receivedNotifyCount is not a whole non-negative count of notifications"_s});
                return;
            }
        }

        // A connection that already observes keeps watching: the handshake is taken in place of a
        // sign-in, not on top of it. An observer that could sign in afterwards would be a seat in
        // one room while the end of the game it watched closed its connection.
        if (observers.contains(socket)) {
            socket->setError({.code = Socket::ProtocolError, .errorString = u"the connection is already an observer"_s});
            return;
        }

        // Reconnect path: a reconnecting player may live in ANY room, not just `current`. `current`
        // only tracks the room currently recruiting players; full rooms keep running in the
        // background and are deleted later on gameOver. So scan every LogicRunner child for the
        // offline agent and reconnect it in whichever room it is found. A still-online duplicate
        // name falls through to addAgent below, which rejects it as a spurious "new player" error.
        const QList<LogicRunner *> runners = findChildren<LogicRunner *>();
        for (LogicRunner *runner : runners) {
            Agent *existing = runner->agent(playerName);
            if (existing == nullptr || existing->state().testFlag(QMdmmCore::Data::StateMaskOnline))
                continue;

            // D-018: the socket is digested at the wire layer and the room only deals with agents,
            // so a reconnect is split across the two. Find the agent's wire plumbing, rebind the
            // socket + replay the missed notifies on it, then restore the agent's state +
            // snapshot on the logic side.
            p::ServerConnectionP *conn = existing->findChild<p::ServerConnectionP *>();
            if (conn == nullptr) {
                // A local agent has no wire; a sign-in over the wire cannot reconnect it.
                socket->setError({.code = Socket::ProtocolError, .errorString = {}});
                return;
            }

            conn->reconnect(socket, receivedNotifyCount);
            if (runner->reconnectAgent(existing) != nullptr)
                return;

            socket->setError({.code = Socket::ProtocolError, .errorString = {}});
            return;
        }

        if (current == nullptr || current->full()) {
            // A new room is what this sign-in is asking for, so it is the one place a room bound can
            // hold: the rooms that exist right now are the ones the reconnect scan above walked and
            // nothing has been built since. Refusing here rather than in addAgent keeps the count
            // the operator configured and the count the server holds the same number -- a room that
            // was built and refused a player would still be a room.
            const int maximumRooms = serverConfiguration.maximumRooms();
            if (maximumRooms > 0 && runners.size() >= maximumRooms) {
                socket->setError({.code = Socket::ProtocolError, .errorString = u"the server is running %1 room(s), its maximum"_s.arg(maximumRooms)});
                return;
            }

            current = new LogicRunner(logicConfiguration, serverConfiguration.playerNumPerRoom(), this);
            connect(current, &LogicRunner::gameOver, this, &ServerP::logicRunnerGameOver);
        }

        // Assemble the agent on the operation side (network path): create the agent (identity +
        // controller) and its wire plumbing (ServerConnectionP), bind the socket, then register the
        // whole thing with the room via addAgent. The ServerConnectionP is a child of the agent so
        // it travels with it; it reports socket drops as an Agent event the room listens to.
        Agent *agent = new Agent(playerName, current);
        agent->setScreenName(screenName);
        agent->setState(agentState);
        p::ServerConnectionP *conn = new p::ServerConnectionP(agent, logicConfiguration, sessionConfiguration, agent);
        conn->setSocket(socket);

        if (current->addAgent(agent) == nullptr)
            break;

        return;
    } while (false);

    socket->setError({.code = Socket::ProtocolError, .errorString = {}});
    // NOLINTEND(cppcoreguidelines-avoid-do-while,cppcoreguidelines-macro-usage)
}

void ServerP::stateChange(Socket *socket, const QJsonValue &packetValue)
{
    // The runtime counterpart of the state a sign-in carries: the player's own client declares the
    // state it holds for itself while the connection is up, and the whole of it is applied here --
    // the Trust flag among the rest, not on its own. The socket identifies the player, so a
    // socket-bound agent's wire plumbing is what gets looked up (the connection is a child of its
    // agent, D-018); a socket that has not signed in has neither a connection nor an agent to
    // update. The value is read the way a sign-in reads it: a whole number from 0 to 255, with a
    // value the field cannot hold turned away with a reason that names the field.
    if (packetValue.isObject()) {
        QMdmmCore::Data::AgentState agentState = QMdmmCore::Data::StateOffline;
        if (!parseAgentState(packetValue.toObject().value(u"agentState"_s), &agentState)) {
            socket->setError({.code = Socket::ProtocolError, .errorString = u"agentState is not a whole number from 0 to 255"_s});
            return;
        }

        for (p::ServerConnectionP *connection : findChildren<p::ServerConnectionP *>()) {
            if (connection->socket != socket)
                continue;

            connection->agent->setState(agentState);
            return;
        }
    }

    socket->setError({.code = Socket::ProtocolError, .errorString = {}});
}

void ServerP::observe(Socket *socket, const QJsonValue &packetValue)
{
    // An observer is a connection, not a seat: nothing is added to any room and no Agent is built
    // for it. The handshake settles whether this connection may watch and which seat's view it
    // watches, and leaves the connection up; the view itself is what the socket is sent afterwards.
    // Refusals use the same ProtocolError the server raises for any peer it cannot use, and never a
    // notify of their own.
    const auto refuse = [socket](const QString &reason) { socket->setError({.code = Socket::ProtocolError, .errorString = reason}); };

    if (!packetValue.isObject()) {
        refuse(u"observe needs an object naming observerName and playerName"_s);
        return;
    }

    const QJsonObject ob = packetValue.toObject();
    const QJsonValue observerNameValue = ob.value(u"observerName"_s);
    const QJsonValue playerNameValue = ob.value(u"playerName"_s);
    if (!observerNameValue.isString()) {
        refuse(u"observerName is missing or not a string"_s);
        return;
    }
    if (!playerNameValue.isString()) {
        refuse(u"playerName is missing or not a string"_s);
        return;
    }

    const QString observerName = observerNameValue.toString();
    const QString playerName = playerNameValue.toString();

    // A connection that already carries a seat keeps that seat: observing is what a connection asks
    // for instead of signing in, not something it does on top of being a player.
    for (const p::ServerConnectionP *connection : findChildren<p::ServerConnectionP *>()) {
        if (connection->socket == socket) {
            refuse(u"the connection is already a player's"_s);
            return;
        }
    }

    // The seat named is the view. It has to be sitting in a room whose game has started -- a full
    // room -- and whose game is not over: a room still recruiting has no game to show, and one
    // whose game is over is waiting to be deleted or already gone. A live player name identifies
    // one seat of the server, so a running room that seats the name is the one found.
    LogicRunner *room = nullptr;
    for (LogicRunner *runner : findChildren<LogicRunner *>()) {
        if (finishedRooms.contains(runner) || !runner->full())
            continue;
        if (runner->agent(playerName) == nullptr)
            continue;

        room = runner;
        break;
    }

    if (room == nullptr) {
        refuse(u"no game in progress seats the player named"_s);
        return;
    }

    const Agent *anchorAgent = room->agent(playerName);
    ServerConnectionP *anchor = anchorAgent != nullptr ? anchorAgent->findChild<ServerConnectionP *>() : nullptr;
    if (anchor == nullptr) {
        refuse(u"the seat named has no connection whose record could be its view"_s);
        return;
    }

    // The view is the anchor's record: the seat was handed its configuration on joining, so a game
    // in progress has a record to read from its first line. A growing reader from that line onward
    // is what the observer is handed, polled by followObservers.
    const QString recordPath = anchor->recordFilePath();
    if (recordPath.isEmpty()) {
        refuse(u"the seat named has no record to watch yet"_s);
        return;
    }
    std::shared_ptr<TranscriptReaderP> reader = std::make_shared<TranscriptReaderP>(recordPath, RecordRead::Growing);
    if (!reader->errorString().isEmpty()) {
        refuse(u"the record of the seat named cannot be read: "_s + reader->errorString());
        return;
    }

    if (!observers.contains(socket)) {
        connect(socket, &QObject::destroyed, this, [this, socket] { forgetObserver(socket); });
        // A peer that closes its connection ends its view there; the entry is not kept for a
        // socket nothing can go out on.
        connect(socket, &Socket::socketDisconnected, this, [this, socket] { forgetObserver(socket); });

        // The silence deadline a signed-in connection carries (see ServerConnectionP): an observer
        // has no connection object of its own to own that timer, so the server keeps the same one
        // on the socket. Every packet the observer sends starts it over (see socketPacketReceived).
        QTimer *silenceDeadline = new QTimer(socket);
        silenceDeadline->setInterval(heartbeatSilenceTimeout * 1000);
        silenceDeadline->setSingleShot(true);
        silenceDeadline->setObjectName(u"observerSilenceDeadline"_s);
        connect(silenceDeadline, &QTimer::timeout, socket,
                [socket] { socket->setError({.code = Socket::ProtocolError, .errorString = u"the peer has sent nothing for %1 second(s)"_s.arg(heartbeatSilenceTimeout)}); });
        silenceDeadline->start();
    }

    observers.insert(socket, Observer {.socket = socket, .observerName = observerName, .playerName = playerName, .runner = room, .anchor = anchor, .reader = std::move(reader)});
    if (!observerFollow->isActive())
        observerFollow->start();
}

// Hands one observer the lines its anchor's record appended since that observer's last turn. A
// line is put on the observer's socket as soon as it is read, so an observer that reads slowly
// falls behind in its socket buffer rather than holding up the room (the stream has no
// backpressure of its own). A reader that cannot go on -- the file unreadable, or a line no record
// line can be made of -- warns, drops the entry and closes the connection.
void ServerP::followObserver(Socket *socket)
{
    const QHash<Socket *, Observer>::const_iterator found = observers.constFind(socket);
    if (found == observers.constEnd())
        return;

    // Copied out of the entry before anything is sent: a send that drops the socket erases the
    // entry, and a reference into it would not survive that.
    const QString playerName = found.value().playerName;
    const QString observerName = found.value().observerName;
    const QPointer<Socket> guardedSocket = found.value().socket;
    const std::shared_ptr<TranscriptReaderP> reader = found.value().reader;
    if (reader == nullptr)
        return;

    if (!reader->readMore()) {
        qWarning().noquote() << u"the view of "_s + playerName + u" for "_s + observerName + u" stops here: "_s + reader->errorString();
        forgetObserver(socket);
        if (guardedSocket != nullptr)
            guardedSocket->disconnectFromHost();
        return;
    }

    RecordLine line;
    while (reader->nextLine(line)) {
        QMdmmCore::Packet packet;
        if (!handedOverPacket(line, &packet))
            continue;
        // A previous send may have dropped this observer: with the entry gone, the rest of its
        // lines have nowhere to go, and the reader goes with the entry.
        if (!observers.contains(socket) || guardedSocket == nullptr)
            break;
        emit guardedSocket->sendPacket(packet);
    }

    if (!reader->errorString().isEmpty()) {
        qWarning().noquote() << u"the view of "_s + playerName + u" for "_s + observerName + u" stops here: "_s + reader->errorString();
        forgetObserver(socket);
        if (guardedSocket != nullptr)
            guardedSocket->disconnectFromHost();
    }
}

// Hands every observer the lines its anchor's record appended since the last turn. Called on the
// follow timer.
void ServerP::followObservers()
{
    // The keys are taken first because handing a line over puts it on the wire, and a socket that
    // fails there drops out of the table while this loop is running.
    const QList<Socket *> sockets = observers.keys();
    for (Socket *socket : sockets)
        followObserver(socket);

    if (observers.isEmpty() && observerFollow->isActive())
        observerFollow->stop();
}

void ServerP::forgetObserver(Socket *socket)
{
    observers.remove(socket);
    if (observers.isEmpty())
        observerFollow->stop();
}

void ServerP::introduceSocket(Socket *socket) // NOLINT(readability-make-member-function-const)
{
    connect(socket, &Socket::packetReceived, this, &ServerP::socketPacketReceived);

    // One packet is one line, so a peer that never ends a line must not be allowed to make this
    // process grow: the socket is bounded by the configured packet size and gives up on such a peer.
    socket->setMaximumPacketSize(serverConfiguration.maximumPacketSize());

    QJsonObject ob;
    ob.insert(u"versionNumber"_s, QMdmmCore::Global::version().toString());
    ob.insert(u"protocolVersion"_s, QMdmmCore::Protocol::version());
    QMdmmCore::Packet packet(QMdmmCore::Protocol::NotifyVersion, ob);
    emit socket->sendPacket(packet);

    // A peer that connects and never signs in is not a player yet, so nothing else in this server
    // would ever notice it: left to itself, the connection (and the memory behind it) is held for
    // as long as the peer cares to keep the socket open. The deadline is armed here -- the one
    // place every transport's accepted socket passes through -- and judged when it fires: a socket
    // that has become an agent's wire in the meantime has signed in and is left alone. That is the
    // end of this deadline's business, not of the peer's: what watches a signed-in player that goes
    // quiet is the connection's own silence deadline, not the request timer, which is free to wait
    // on a reply for as long as the configuration says.
    const int signInTimeout = serverConfiguration.signInTimeout();
    QTimer *deadline = new QTimer(socket);
    deadline->setSingleShot(true);
    connect(deadline, &QTimer::timeout, socket, [this, socket, deadline, signInTimeout] {
        deadline->deleteLater();

        // signIn() builds the connection object that makes a socket an agent's wire. It is a
        // descendant of this server, and the socket it was handed is the one this deadline
        // watches, so the presence of that pair is exactly "this socket signed in".
        for (const p::ServerConnectionP *connection : findChildren<p::ServerConnectionP *>()) {
            if (connection->socket == socket)
                return;
        }

        // An accepted observer has answered the handshake too: the deadline is for a peer that has
        // said nothing, not for one that has said what it is here for.
        if (observers.contains(socket))
            return;

        socket->setError({.code = Socket::ProtocolError, .errorString = u"the peer did not sign in within %1 second(s)"_s.arg(signInTimeout)});
    });
    deadline->start(signInTimeout * 1000);
}

QJsonObject ServerP::status() const
{
    int rooms = 0;
    int games = 0;
    int players = 0;

    // A room is a LogicRunner. Every runner is visited, not just `current`: a full room keeps
    // running in the background while `current` moves on to the next recruiter (see signIn above).
    // A room whose game has started is exactly a full one -- both addAgent() and agentDisconnected()
    // switch on full() to tell "the game is running" from "still recruiting".
    QList<LogicRunner *> runners = findChildren<LogicRunner *>();

    // The per-room entries are ordered by room id, not by whatever order the children happen to be
    // in: the snapshot is something a caller can diff between readings, and a list that reshuffles
    // when a room is built would make that impossible.
    std::ranges::sort(runners, [](const LogicRunner *left, const LogicRunner *right) { return left->id() < right->id(); });

    QJsonArray roomList;
    for (const LogicRunner *runner : runners) {
        ++rooms;

        if (runner->full())
            ++games;

        // The agents are children of the runner (signIn parents a network agent to its runner, and
        // a local agent follows the same shape), so a runner's own subtree holds the room's players.
        // Counted the same way as the top-level total -- online only -- so the entries add up to it.
        int roomPlayers = 0;
        const QList<Agent *> agents = runner->findChildren<Agent *>();
        for (const Agent *agent : agents) {
            if (agent->state().testFlag(QMdmmCore::Data::StateMaskOnline))
                ++roomPlayers;
        }
        players += roomPlayers;

        QJsonObject room;
        // The id is unsigned, and QJsonValue has no unsigned constructor: passing it through
        // qint64 keeps every 32-bit id exact and leaves the constructor overload unambiguous.
        room.insert(u"id"_s, static_cast<qint64>(runner->id()));
        room.insert(u"players"_s, roomPlayers);
        room.insert(u"rounds"_s, runner->roundCount());
        roomList.append(room);
    }

    QJsonObject ob;
    ob.insert(u"rooms"_s, rooms);
    ob.insert(u"games"_s, games);
    ob.insert(u"players"_s, players);
    ob.insert(u"roomList"_s, roomList);
    return ob;
}

void ServerP::tcpServerNewConnection()
{
    while (t->hasPendingConnections()) {
        QTcpSocket *socket = t->nextPendingConnection();
        Socket *mdmmSocket = new Socket(socket, this);
        introduceSocket(mdmmSocket);
    }
}

void ServerP::localServerNewConnection()
{
    while (l->hasPendingConnections()) {
        QLocalSocket *socket = l->nextPendingConnection();
        Socket *mdmmSocket = new Socket(socket, this);
        introduceSocket(mdmmSocket);
    }
}

void ServerP::websocketServerNewConnection()
{
    while (w->hasPendingConnections()) {
        QWebSocket *socket = w->nextPendingConnection();
        Socket *mdmmSocket = new Socket(socket, this);
        introduceSocket(mdmmSocket);
    }
}

namespace {

// How much of a request the control plane reads before giving up on it. A GET carries no body and
// the request line is the whole of what this plane looks at, so anything past this is a peer that
// is not asking a question: it is dropped rather than buffered without bound.
constexpr qsizetype controlRequestSizeLimit = 8192;

// How long a control-plane connection gets to deliver its request. This plane answers one short
// request per connection and closes, so a peer that connects and then says nothing has nothing to
// ask -- and the exit above is one such a peer never reaches, whatever it holds back. Without a
// deadline it keeps the socket, the buffer behind it and this server's memory for as long as it
// cares to, which is a resource bound every other accepted socket in this server has (the sign-in
// deadline, the request timer) and this one did not.
//
// Fixed rather than configured: what it bounds is not a policy an operator tunes but a peer that
// has not spoken at all, and it never cuts a request that has arrived -- the answer closes the
// connection on its own. Five seconds is orders of magnitude more than a loopback client needs to
// write a request line.
constexpr int controlRequestTimeout = 5;

// One HTTP/1.0 response, header and body together. HTTP/1.0 with no keep-alive means a connection
// carries exactly one exchange and then closes, which is what lets the caller be a bare client
// that negotiates nothing. The length is what lets it read the body without guessing where it ends.
QByteArray controlResponse(const QByteArray &statusLine, const QByteArray &contentType, const QByteArray &body)
{
    QByteArray response;
    response += "HTTP/1.0 "_ba;
    response += statusLine;
    response += "\r\nContent-Type: "_ba;
    response += contentType;
    response += "\r\nContent-Length: "_ba;
    response += QByteArray::number(static_cast<qlonglong>(body.size()));
    response += "\r\nConnection: close\r\n\r\n"_ba;
    response += body;
    return response;
}

} // namespace

void ServerP::controlServerNewConnection()
{
    while (c->hasPendingConnections())
        serveControlRequest(c->nextPendingConnection());
}

void ServerP::serveControlRequest(QTcpSocket *socket)
{
    // Both of these are shared with the lambda below rather than owned by it: a request arrives in
    // as many pieces as the socket cares to deliver it in, so what has been read so far, and
    // whether it has been answered, have to outlive any single delivery.
    std::shared_ptr<QByteArray> received = std::make_shared<QByteArray>();
    std::shared_ptr<bool> answered = std::make_shared<bool>(false);

    // Armed at accept rather than at the first byte: what this bounds is a connection that has not
    // asked anything yet, so waiting for the peer to speak would miss exactly the peer it is for.
    // It is a child of the socket, so it goes away with it.
    QTimer *deadline = new QTimer(socket);
    deadline->setSingleShot(true);
    connect(deadline, &QTimer::timeout, socket, [socket] { socket->disconnectFromHost(); });
    deadline->start(controlRequestTimeout * 1000);

    connect(socket, &QTcpSocket::readyRead, socket, [this, socket, received, answered, deadline] {
        if (*answered)
            return;

        received->append(socket->readAll());

        // The request ends at the blank line that closes its header block. Waiting for that is
        // what keeps a request split across several reads from being answered twice.
        const qsizetype headerEnd = received->indexOf("\r\n\r\n"_ba);
        if (headerEnd < 0) {
            if (received->size() > controlRequestSizeLimit)
                socket->disconnectFromHost();
            return;
        }

        *answered = true;

        // The request arrived in time: what ends this connection from here is the answer, not the
        // clock, so the deadline stops where the request stops.
        deadline->stop();

        // Only the request line is read -- "GET /status HTTP/1.0". The two words it must carry are
        // the whole of what this plane serves, and a request that does not have them in that shape
        // is answered as a miss rather than guessed at.
        const QList<QByteArray> requestLine = received->left(headerEnd).split('\n').value(0).trimmed().split(' ');
        const bool asksForTheSnapshot = requestLine.size() >= 2 && requestLine.at(0) == "GET"_ba && requestLine.at(1) == "/status"_ba;

        if (asksForTheSnapshot) {
            const QByteArray body = QJsonDocument(status()).toJson(QJsonDocument::Compact);
            socket->write(controlResponse("200 OK"_ba, "application/json"_ba, body));
        } else {
            socket->write(controlResponse("404 Not Found"_ba, "text/plain"_ba, "no such resource\n"_ba));
        }

        // Closing is what tells the caller the answer is complete: there is no chunking and no
        // keep-alive here for a caller to negotiate.
        socket->disconnectFromHost();
    });

    connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
}

void ServerP::socketPacketReceived(const QMdmmCore::Packet &packet)
{
    Socket *socket = qobject_cast<Socket *>(sender());

    if (socket == nullptr)
        return;

    // An observer's silence deadline starts over with every packet it sends, as a signed-in
    // connection's does (see ServerConnectionP): the deadline is about silence, not about a
    // particular kind of traffic.
    if (observers.contains(socket)) {
        if (QTimer *deadline = socket->findChild<QTimer *>(u"observerSilenceDeadline"_s); deadline != nullptr)
            deadline->start();
    }

    if (packet.type() == QMdmmCore::Protocol::TypeNotify) {
        if ((packet.notifyId() & QMdmmCore::Protocol::NotifyToServerMask) != 0) {
            // These packages should be processed in Server
            void (ServerP::*call)(Socket *, const QJsonValue &) = notifyCallbacks().value(packet.notifyId(), nullptr);
            if (call != nullptr)
                (this->*call)(socket, packet.value());
            else
                socket->setError({.code = Socket::ProtocolError, .errorString = {}});
        }
    }
}

void ServerP::logicRunnerGameOver()
{
    if (LogicRunner *runner = qobject_cast<LogicRunner *>(sender()); runner != nullptr) {
        if (current == runner)
            current = nullptr;

        // The game the observers of this room were watching is over, which is the end of their
        // stream: they are closed the ordinary way, no error recorded -- no packet was at fault.
        // The record of each seat they follow was closed with its game over line (see
        // ServerConnectionP::recordPacket), which the follow timer may not have reached yet. The
        // lines appended since the last poll are handed over first: closed here in the same turn
        // that line was written, the connection would never carry the end of the game.
        QList<Socket *> closing;
        for (QHash<Socket *, Observer>::const_iterator it = observers.constBegin(); it != observers.constEnd(); ++it) {
            if (it.value().runner == runner)
                closing.append(it.value().socket.data());
        }
        for (Socket *socket : std::as_const(closing)) {
            if (socket != nullptr)
                followObserver(socket);
            forgetObserver(socket);
            if (socket != nullptr)
                socket->disconnectFromHost();
        }

        // The runner is deleted through the event loop after this slot returns, so an observe that
        // arrives before that deletion still finds it among the children; remembering the room keeps
        // that window from handing out a view of a game that has already ended.
        finishedRooms.insert(runner);
        connect(runner, &QObject::destroyed, this, [this, runner] { finishedRooms.remove(runner); });

        runner->deleteLater();
    }
}

} // namespace p
} // namespace QMdmmNetworking
