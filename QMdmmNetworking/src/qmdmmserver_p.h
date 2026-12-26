// SPDX-License-Identifier: AGPL-3.0-or-later

#ifndef QMDMMSERVER_P
#define QMDMMSERVER_P

#include "qmdmmlogicrunner.h"
#include "qmdmmserver.h"
#include "qmdmmserverconnection_p.h"
#include "qmdmmsocket.h"

#include <QMdmmPacket>
#include <QMdmmSessionConfiguration>

#include <QHash>
#include <QIODevice>
#include <QJsonObject>
#include <QList>
#include <QLocalServer>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QTcpServer>
#include <QTcpSocket>
#include <QWebSocketServer>

// NOLINTBEGIN(misc-non-private-member-variables-in-classes): This is private header

namespace QMdmmNetworking {
namespace p {

class QMDMMNETWORKING_PRIVATE_EXPORT ServerP final : public QObject
{
    Q_OBJECT

    // The protocol dispatch table is returned from an accessor rather than declared as a static
    // data member: building it allocates, and a failure must reach the caller instead of
    // terminating the process during static initialization (cert-err58-cpp).
    static const QHash<QMdmmCore::Protocol::NotifyId, void (ServerP::*)(Socket *, const QJsonValue &)> &notifyCallbacks();

public:
    ServerP(ServerConfiguration serverConfiguration, QMdmmCore::LogicConfiguration logicConfiguration, Server *q);

    // callbacks
    void pingServer(Socket *socket, const QJsonValue &packetValue);
    void signIn(Socket *socket, const QJsonValue &packetValue);
    void stateChange(Socket *socket, const QJsonValue &packetValue);
    void observe(Socket *socket, const QJsonValue &packetValue);

    void introduceSocket(Socket *socket);

    // The control plane is not a transport: it never becomes a Socket and never carries protocol
    // frames. It reads one HTTP request line and answers with status().
    void serveControlRequest(QTcpSocket *socket);

    [[nodiscard]] QJsonObject status() const;

public slots: // NOLINT(readability-redundant-access-specifiers)
    void tcpServerNewConnection();
    void localServerNewConnection();
    void websocketServerNewConnection();
    void controlServerNewConnection();
    void socketPacketReceived(const QMdmmCore::Packet &packet);

    void logicRunnerGameOver();

public: // NOLINT(readability-redundant-access-specifiers)
    // An accepted observer: a connection that is not a seat and owns no Agent. The name it gave,
    // the seat whose view it asked for, the room that seat was in when the handshake was accepted,
    // and the seat's connection -- whose record is where that view is read from. The entry lives
    // beside the server rather than on the connection: the handshake, the sign-in deadline and the
    // room's end read this table.
    struct Observer
    {
        QPointer<Socket> socket;
        QString observerName;
        QString playerName;
        QPointer<LogicRunner> runner;
        QPointer<ServerConnectionP> anchor;
    };

    // variables
    ServerConfiguration serverConfiguration;
    QMdmmCore::LogicConfiguration logicConfiguration;
    // The settings that are not rules, spelled as the type a client is told about them in.
    // Projected from serverConfiguration once, when the server is built, so every connection hands
    // out the same object and none of them reads the server's own configuration at send time.
    QMdmmCore::SessionConfiguration sessionConfiguration;
    Server *q;
    QTcpServer *t;
    QLocalServer *l;
    QWebSocketServer *w;
    QTcpServer *c;
    LogicRunner *current;
    // Observers keyed by the socket that asked, so one connection is one observer and an observe
    // on a socket already in the table replaces its view rather than adding an entry.
    QHash<Socket *, Observer> observers;
    // Rooms whose game over has been delivered but whose deletion is still waiting in the event
    // loop: an observe that arrives in that window must be turned away -- the game is over.
    QSet<const LogicRunner *> finishedRooms;
};

} // namespace p
} // namespace QMdmmNetworking

// NOLINTEND(misc-non-private-member-variables-in-classes): This is private header

#endif
