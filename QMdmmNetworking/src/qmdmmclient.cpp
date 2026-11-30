// SPDX-License-Identifier: AGPL-3.0-or-later

#include "qmdmmclient.h"
#include "qmdmmclient_p.h"
#include "qmdmmtranscript_p.h"

#include <QMdmmRoom>

#include <QDateTime>
#include <QFileInfo>
#include <QJsonArray>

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
qint64 Client::roundTripTime() const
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
 * one is handed to the same handler a packet arriving over a connection reaches, so the room comes
 * out as the game left it and the operation side sees the game's own notifications as they are
 * replayed. No socket takes part -- the record is the whole of the game -- and no server is
 * needed.
 *
 * A client that is connected cannot take one, and neither can a client that has already taken one:
 * a connection and a record would be two games feeding the one room, and a second record would
 * land on the room the first one built. Another record wants another client.
 *
 * The file is parsed whole before any of it is fed, so a record that turns out to be damaged
 * leaves the room as it was instead of landing half a game in it. Requests are fed as well,
 * although a replay answers none of them: only a notify moves state (see @c doc/protocol.md), and
 * feeding the rest is what makes a record enough on its own. What a replay leaves out is the
 * traffic of the connection rather than of the game -- this end's own replies, declarations,
 * speech and pings, and the server's version notice and pongs: the answers carry no state, the
 * declarations are already in the file as the broadcasts they produced, and a pong answers a ping
 * no replay sends.
 *
 * Which seat the game is watched from is not something the record holds -- its lines are the whole
 * room's packets -- so it is not something a replay can set either; see @c viewOfRecord for where
 * that is written instead.
 */
bool Client::replay(const QString &filePath)
{
    return d->replay(filePath);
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
 * @brief emitted when the client re-establishes the connection and re-signed in after a disconnect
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
 * Every player in the room is covered, this client's own agent included, and so is every source of
 * the change: the agent state broadcast the server owns and sends, and the operation side's own
 * declaration as it is made (see @c Agent::setManaged) -- the latter arrives here at once rather
 * than at the next broadcast, which is what lets the operation side show what it has just asked
 * for. Distinct from @c Agent::agentStateChangeNotified, the mirror agents' own notify, which is
 * not relayed out of this module.
 */

#ifndef DOXYGEN
} // namespace v0
#endif
} // namespace QMdmmNetworking
