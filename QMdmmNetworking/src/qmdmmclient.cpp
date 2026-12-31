// SPDX-License-Identifier: AGPL-3.0-or-later

#include "qmdmmclient.h"
#include "qmdmmclient_p.h"
#include "qmdmmtranscript_p.h"

#include <QMdmmRoom>

#include <QDateTime>
#include <QFileInfo>
#include <QJsonArray>

#include <cstdint>
#include <random>

using namespace Qt::StringLiterals;

/**
 * @file qmdmmclient.h
 * @brief This is the file where the networking Client is defined.
 */

namespace QMdmmNetworking {

#ifndef DOXYGEN
namespace v0 {
#endif

/**
 * @class ClientConfiguration
 * @ingroup QMdmmNetworking
 * @brief Contains configurations of client
 *
 * The configuration is a @c QVariantMap with well-known keys. Because the class inherits
 * @c QVariantMap, arbitrary keys can be inserted and values are not validated on access; unknown
 * keys are ignored.
 */

/**
 * @property ClientConfiguration::screenName
 * @brief The screen name of the client, default "QMdmm-Fans"
 */

/**
 * @fn ClientConfiguration::screenName() const
 * @brief getter of @c ClientConfiguration::screenName
 * @return @c ClientConfiguration::screenName
 */

/**
 * @fn ClientConfiguration::setScreenName(const QString &screenName)
 * @brief setter of @c ClientConfiguration::screenName
 * @param screenName @c ClientConfiguration::screenName
 */

/**
 * @brief Get default values of configuration
 * @return default configuration
 */
const ClientConfiguration &ClientConfiguration::defaults()
{
    // clang-format off
    static const ClientConfiguration defaultInstance {
        std::make_pair(u"screenName"_s, u"QMdmm-Fans"_s),
    };
    // clang-format on

    return defaultInstance;
}

#define CONVERTTOTYPEQSTRING(v) v.toString() // NOLINT(cppcoreguidelines-macro-usage)
// NOLINTBEGIN(bugprone-macro-parentheses)
#define IMPLEMENTATION_CONFIGURATION(type, valueName, ValueName, convertToType, convertToQVariant) \
    type ClientConfiguration::valueName() const                                                    \
    {                                                                                              \
        if (contains(u"" #valueName ""_s))                                                         \
            return convertToType(value(u"" #valueName ""_s));                                      \
        return convertToType(defaults().value(u"" #valueName ""_s));                               \
    }                                                                                              \
    void ClientConfiguration::set##ValueName(type valueName)                                       \
    {                                                                                              \
        insert(u"" #valueName ""_s, convertToQVariant(valueName));                                 \
    }

#define IMPLEMENTATION_CONFIGURATION2(type, valueName, ValueName, convertToType, convertToQVariant) \
    type ClientConfiguration::valueName() const                                                     \
    {                                                                                               \
        if (contains(u"" #valueName ""_s))                                                          \
            return convertToType(value(u"" #valueName ""_s));                                       \
        return convertToType(defaults().value(u"" #valueName ""_s));                                \
    }                                                                                               \
    void ClientConfiguration::set##ValueName(const type &valueName)                                 \
    {                                                                                               \
        insert(u"" #valueName ""_s, convertToQVariant(valueName));                                  \
    }

IMPLEMENTATION_CONFIGURATION2(QString, screenName, ScreenName, CONVERTTOTYPEQSTRING, )

#undef IMPLEMENTATION_CONFIGURATION2
#undef IMPLEMENTATION_CONFIGURATION
#undef CONVERTTOTYPEQSTRING
// NOLINTEND(bugprone-macro-parentheses)

namespace {
inline QString generateRandomString()
{
    static thread_local std::random_device random1;
    static thread_local std::mt19937 random2(random1());

    QByteArray arr;
    for (int i = 0; i < 30; ++i)
        arr.append(static_cast<char>(random2() % 255));

    return QString::fromLatin1(arr.toBase64(QByteArray::OmitTrailingEquals));
}
} // namespace

/**
 * @class Client
 * @ingroup QMdmmNetworking
 * @brief The client that connects to a server and plays the game.
 *
 * A Client maintains the connection to a server (through a @c Socket) and the local
 * @c Room where the game state is mirrored. It converges to a pure connection: the
 * controller interface (requests / notifications / replies / speech / operation) lives
 * on its own @c Agent (see @c Client::agent()), which a UI or an automated player drives.
 *
 * The client's objectName is its playerName: the constructor assigns a random objectName,
 * the self Agent is registered under that name, and the sign-in reports it to the server as
 * the playerName. playerName is therefore not configurable by design, and the operation
 * side must not rename the client (setObjectName()) while it is connected. Renaming
 * desynchronizes the self Agent's objectName key from the sign-in playerName, so the server
 * ends up tracking a different identity than the one the self Agent drives.
 */

/**
 * @brief ctor.
 * @param clientConfiguration The configuration of the client
 * @param parent QObject parent.
 */
Client::Client(ClientConfiguration clientConfiguration, QObject *parent)
    : QObject(parent)
    , d(new p::ClientP(std::move(clientConfiguration), this))
{
    setObjectName(generateRandomString());
    d->initSelfAgent();
}

/**
 * @brief dtor.
 */
Client::~Client() = default;

/**
 * @brief Connect to a server
 * @param host the host address to connect to (the scheme decides the transport, see @c Socket::connectToHost())
 * @param initialState the initial agent state used when signing in
 * @return @c true if the connection is initiated successfully, @c false otherwise
 */
bool Client::connectToHost(const QString &host, QMdmmCore::Data::AgentState initialState)
{
    if (d->socket != nullptr) {
        d->socket->disconnect(d);
        d->socket->deleteLater();
    }

    // Remember the host so the client can reconnect by itself after a drop. An
    // explicit connectToHost always starts a fresh session: clear any in-flight
    // reconnect state so a manual reconnect and the automatic retry never fight.
    d->host = host;
    d->initialState = initialState;
    d->reconnectAttempts = 0;
    d->reconnectInProgress = false;
    d->reconnectTimer->stop();

    return d->connectSocket();
}

/**
 * @brief Actively disconnect from the server.
 *
 * Stops the automatic reconnect loop and drops the underlying socket without going through the
 * "connection lost" path, so no @c socketConnectionLost / @c socketErrorDisconnected signal is
 * emitted (the caller already knows it disconnected). A later @c connectToHost() reconnects as a
 * fresh session.
 */
void Client::disconnectFromHost()
{
    d->reconnectTimer->stop();
    d->heartbeatTimer->stop();
    d->pongDeadline->stop();
    d->reconnectInProgress = false;
    d->connected = false;
    d->roundTripTime = -1;
    d->newestAnsweredPing = -1;
    d->pongWindow.invalidate();
    d->currentRequest = QMdmmCore::Protocol::RequestInvalid;

    if (d->socket != nullptr) {
        // Detach the socket's signals first so the drop does not enter handleSocketGone and
        // re-arm the reconnect loop.
        d->socket->disconnect(d);
        d->socket->disconnectFromHost();
        d->socket->deleteLater();
    }
}

/**
 * @brief whether the client currently has an active connection
 * @return @c true if a connection is up, @c false otherwise
 *
 * Returns @c true once @c connectToHost() successfully initiates the connection, and @c false
 * after a drop, an error, @c disconnectFromHost() or the server's game-over teardown.
 */
bool Client::isConnected() const
{
    return d->connected;
}

/**
 * @brief how long the last ping took to come back
 * @return the round trip in milliseconds, or @c -1 while nothing has been measured on the current
 * connection
 *
 * The server answers @c NotifyPingServer by echoing its timestamp back unchanged, so this is a
 * measurement taken with this client's own clock alone -- no clock on the other side takes part.
 * The reading is the latest one; it is cleared when the connection goes away, and it stays @c -1
 * for a server that never answers at all, which is what ends that connection instead: a pong
 * deadline restarts with every pong, a window whose pings never had a whole interval to be
 * answered in gets another one rather than a verdict, and so a silent peer is dropped one
 * deadline late at worst (reported through @c socketConnectionLost()).
 */
std::int64_t Client::roundTripTime() const
{
    return d->roundTripTime;
}

/**
 * @brief get the local room where the game state is mirrored
 * @return the local room; never @c nullptr (created on construction as an empty room, before the
 * connection is established)
 */
QMdmmCore::Room *Client::room()
{
    return d->room;
}

/**
 * @brief get the local room where the game state is mirrored (const version)
 * @return the local room; never @c nullptr (created on construction as an empty room, before the
 * connection is established)
 */
const QMdmmCore::Room *Client::room() const
{
    return d->room;
}

/**
 * @brief get this client's own agent
 * @return this client's own agent
 *
 * The client pre-creates its own Agent on construction (symmetric to the server side where the
 * operation side creates the agent and hands it to LogicRunner). The operation side (GUI / Bot)
 * drives the controller interface through it: incoming requests arrive on its xxxRequested
 * signals, and replies / speech are sent back by calling its bare-verb methods
 * (rockPaperScissors / actionOrder / action / upgrade) and speak.
 *
 * The returned pointer is the stable handle stored by initSelfAgent(), not a lookup by
 * objectName(). Renaming the client is forbidden (see the @c Client class doc); the stable
 * handle is defense-in-depth so agent() never detaches even if that invariant is violated.
 */
Agent *Client::agent()
{
    return d->selfAgent;
}

/**
 * @brief get this client's own agent (const version)
 * @return this client's own agent
 */
const Agent *Client::agent() const
{
    return d->selfAgent;
}

/**
 * @brief replay a recorded game into this client
 * @param filePath the file the record of a game is kept in
 * @return @c true if the whole record was replayed, @c false otherwise
 *
 * A record is enough to rebuild the game it holds: every line of the file is a packet, and each
 * one that moves the room is handed to the same handler a packet arriving over a connection
 * reaches, so the room comes out as the game left it and the operation side sees the game's own
 * notifications as they are replayed. No socket takes part -- the record is the whole of the game
 * -- and no server is needed.
 *
 * A client that is connected cannot take one, and neither can a client that has already taken one:
 * a connection and a record would be two games feeding the one room, and a second record would
 * land on the room the first one built. Another record wants another client.
 *
 * The file is parsed whole before any of it is fed, so a record that turns out to be damaged
 * leaves the room as it was instead of landing half a game in it. A configuration line that is not
 * the pair this client reads -- the rules under @c logic, the session settings under @c session --
 * is turned down rather than replayed: a flat payload is the shape a record written before the pair
 * holds, and the parser that took that shape answers what it does not know from defaults, so the
 * game would play to its end by rules nobody set and nothing along the way would say so. What a
 * replay leaves out is the
 * traffic of the connection rather than of the game -- this end's own replies, declarations,
 * speech and pings, and the server's version notice and pongs: the answers carry no state, the
 * declarations are already in the file as the broadcasts they produced, and a pong answers a ping
 * no replay sends. The requests are left out with them: a request is the server asking this seat
 * to decide, and a replay has no seat to ask, so the operation side is not brought up to answer
 * questions about a game that is over. Nothing is lost by that, because only a notify moves state
 * (see @c doc/protocol.md).
 *
 * Which seat the game is watched from is not something the record holds -- its lines are the whole
 * room's packets -- so it is not something a replay can set either; see @c viewOfRecord for where
 * that is written instead.
 *
 * The whole record goes in before this returns. A caller that has to show the game as it plays --
 * or stop it partway -- takes the same record with @c beginReplay instead and hands its packets
 * over itself.
 */
bool Client::replay(const QString &filePath)
{
    return d->replay(filePath);
}

/**
 * @brief take a recorded game to be played one packet at a time
 * @param filePath the file the record of a game is kept in
 * @return @c true if the record was taken, @c false otherwise
 *
 * The same record @c replay takes, held instead of played: the file is read and checked whole, and
 * nothing of it reaches the room until the packets are handed over -- by @c stepReplay one at a
 * time, or by @c setReplayInterval for a pace. A record written with the instant of each packet is
 * at that pace rather than at the one set: the distances between its lines are the game's own (see
 * @c nextReplayInterval). The refusals are @c replay's refusals too: a client
 * on a connection cannot take a record, and a client that has already taken one cannot take a
 * second.
 *
 * A caller that wants the whole game at once calls @c replay rather than this; this is for a
 * caller that shows the game and needs to drive it -- a window with pause, step and speed.
 */
bool Client::beginReplay(const QString &filePath)
{
    return d->beginReplay(filePath);
}

/**
 * @brief set how long a replay waits between one packet and the next
 * @param milliseconds the wait, or 0 to stop playing and leave the packets to the caller
 *
 * A pace of zero is not a fast one: it stops the replay where it has got to, so that packets go
 * in only when @c stepReplay hands them over. That is what pausing is. A pace set before a record
 * is taken (@c beginReplay) is honoured from the first packet.
 *
 * This is the wait of a record that carries none of its own: a record written before the instant of
 * each packet was kept beside it, or one whose lines have no instant. A record that carries them is
 * played at the distances between them instead (see @c nextReplayInterval), and this pace is then
 * what its first packet waits. @c setReplaySpeed divides those distances; it does not touch this
 * pace, which is the caller's clock rather than the game's.
 */
void Client::setReplayInterval(int milliseconds)
{
    d->setReplayInterval(milliseconds);
}

/**
 * @brief set how many times faster than the record's own pace a replay plays
 * @param speed the multiplier; 1 plays the game at the pace it was played at
 *
 * The distances a record's own instants spell out are divided by this, which is what a caller
 * asking for a faster playback is asking for. It takes effect from the next packet, since the wait
 * of a packet is read when that packet is armed. A record whose lines carry no instant has none of
 * these distances and is unaffected by it: the pace of such a record is the caller's to choose (see
 * @c setReplayInterval). A speed of zero or less is read as one, since a divisor has to be one.
 */
void Client::setReplaySpeed(int speed)
{
    d->setReplaySpeed(speed);
}

/**
 * @brief the wait before the packet next in line
 * @return the wait in milliseconds, or 0 when there is nothing left to hand over
 *
 * A record written with the instant of each packet says how long the game took between them, and
 * this is that distance: what the pacer waits before handing the next packet over, and what a
 * caller that drives the playback itself with @c stepReplay waits. A record whose lines carry no
 * instant has no such distances, and the pace @c setReplayInterval set is returned instead -- so a
 * caller that paces a replay outside this class asks this rather than assuming the record holds a
 * timeline.
 *
 * Zero is a wait of no time, not a stopped replay: two packets of a game may go over the wire in
 * the same millisecond, and a paused replay is one whose pace is zero rather than one whose wait is.
 */
int Client::nextReplayInterval() const
{
    return d->nextReplayInterval();
}

/**
 * @brief hand the next packet of the record to this client
 * @return @c true if a packet was handed over, @c false if the record is spent
 *
 * One call, one packet: the room has taken exactly what that packet says by the time this returns,
 * which is what a step of a replay is. A packet the client has no handler for is reported and
 * counts as the end of the record.
 */
bool Client::stepReplay()
{
    return d->stepReplay();
}

/**
 * @brief whether a replay has handed over every packet of its record
 * @return @c true when there is nothing left to hand over
 *
 * True for a client that was never given a record as well, which is the same statement: nothing is
 * left to play.
 */
bool Client::replayFinished() const
{
    return d->replayFinished();
}

/**
 * @brief whether the record a replay took ends where the game ended
 * @return @c true when the last packet of the record is the game over, @c false otherwise
 *
 * A record is written while the game is played, and the game over is the last line of it: that is
 * where the writer closes it. A record whose last line is anything else is one the game never
 * reached -- it was cut short, or the room ended without broadcasting a verdict, which is what
 * happens when every player in it drops. Such a record still replays, because its packets are all
 * there is to show; but it does not hold a whole game, and a caller that shows it can say so
 * rather than present a game that never ended as one that did.
 *
 * A client that has taken no record answers @c false, there being no record of its that ends
 * anywhere.
 */
bool Client::replayEndsWithTheGameOver() const
{
    return d->replayEndsWithTheGameOver();
}

/**
 * @brief the directory the records of games are kept in
 * @return the path of that directory
 *
 * One file per connection is written there by the server, and this end's own record of a game it
 * played goes under @c client/ inside it (see @c replay for what a record holds). The directory is
 * created if it is not there.
 *
 * It is part of the public surface because what deals in records from outside this module -- a
 * program's entry for opening one, the cases that write one to read back -- would otherwise spell the
 * path out itself, and a record that moved would leave them looking in a directory that is empty.
 */
QString Client::recordsDirectory()
{
    return p::recordsDirectory();
}

/**
 * @brief the view a record holds
 * @param filePath the file the record of a game is kept in
 * @return the player whose view the record is, or an empty string when its name is not one this
 * module writes
 *
 * A record's bytes do not say which seat it is the view of: every line is a packet, and the game
 * those packets make is the whole room. The name the file is written under says it (see @c replay and
 * @c recordsDirectory), and this is the reading of it -- an operation side that opens a record needs
 * it to know whose seat the window it fills is.
 *
 * The answer is read off the name alone rather than off the file, so a path that leads nowhere still
 * says which view it would have been.
 */
QString Client::viewOfRecord(const QString &filePath)
{
    return p::recordView(QFileInfo(filePath).fileName());
}

/**
 * @fn Client::socketConnectionLost(const QString &errorString, QPrivateSignal)
 * @brief emitted once when the connection drops and the client starts retrying internally
 * @param errorString the reason the connection dropped
 *
 * This is the "connection lost" notice for the upper layer, distinct from
 * @c socketErrorDisconnected(), which fires only after the automatic reconnect gives up.
 */

/**
 * @fn Client::socketReconnectSucceeded(QPrivateSignal)
 * @brief emitted each time the client completes its handshake and signs in -- on a first
 * connection as well as on every reconnection after a drop
 *
 * The name is the one the signal was added under, when only a reconnection emitted it. The
 * handshake is the same on both paths, so the notice is too: it is the point at which the client
 * has signed in and the connection is really up, and the upper layer reads the connection's
 * current state off here rather than off the socket connecting or the sign-in packet going out.
 */

/**
 * @fn Client::socketErrorDisconnected(const QString &errorString, QPrivateSignal)
 * @brief emitted when the socket encounters an error and gets disconnected
 * @param errorString the error description
 */

/**
 * @fn Client::agentStateChanged(const QString &playerName, QMdmmCore::Data::AgentState agentState, QPrivateSignal)
 * @brief emitted when the state of an agent this client knows about changes
 * @param playerName the player whose state changed; this client's own name for itself
 * @param agentState the new state
 *
 * Every player in the room is covered, this client's own agent included, and the source of the
 * change is the agent state report the server owns and sends (see
 * @c Protocol::NotifyAgentStateChanged): the declaration the operation side makes (see
 * @c Agent::setManaged) travels to the server first, so the state moves -- and arrives here -- when
 * that report comes back. Distinct from @c Agent::agentStateChangeNotified, the mirror agents' own
 * notify, which is not relayed out of this module.
 */

#ifndef DOXYGEN
} // namespace v0
#endif
} // namespace QMdmmNetworking
