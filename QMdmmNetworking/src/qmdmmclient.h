// SPDX-License-Identifier: AGPL-3.0-or-later

#ifndef QMDMMCLIENT_H
#define QMDMMCLIENT_H

#include "qmdmmnetworkingglobal.h"

#include <QMdmmData>
#include <QMdmmRoom>

#include <QMap>
#include <QObject>

#include <cstdint>

QMDMM_EXPORT_NAME(QMdmmClientConfiguration)
QMDMM_EXPORT_NAME(QMdmmClient)

namespace QMdmmNetworking {

#ifndef DOXYGEN
namespace p {
class ClientP;
}
#endif

#ifndef DOXYGEN
namespace v0 {
#endif

class Agent;

struct QMDMMNETWORKING_EXPORT ClientConfiguration final : public QVariantMap
{
    Q_GADGET
    Q_PROPERTY(QString screenName READ screenName WRITE setScreenName DESIGNABLE false FINAL)

public:
    // The enclosing class carries QMDMMNETWORKING_EXPORT, which is what exports this one; MSVC rejects the second marking (C2487).
    static const ClientConfiguration &defaults();

#ifdef Q_MOC_RUN
    Q_INVOKABLE QMdmmClientConfiguration();
    Q_INVOKABLE QMdmmClientConfiguration(const QMdmmClientConfiguration &);
#else
    using QVariantMap::QMap;
#endif

    [[nodiscard]] QString screenName() const;
    void setScreenName(const QString &screenName);

#ifndef DOXYGEN
private:
    using QVariantMap::operator=;
#endif
};

class QMDMMNETWORKING_EXPORT Client final : public QObject
{
    Q_OBJECT

public:
    Q_DISABLE_COPY_MOVE(Client)

    explicit Client(ClientConfiguration clientConfiguration, QObject *parent = nullptr);
    ~Client() override;

    bool connectToHost(const QString &host, QMdmmCore::Data::AgentState initialState);

    void disconnectFromHost();
    [[nodiscard]] bool isConnected() const;

    [[nodiscard]] std::int64_t roundTripTime() const;

    [[nodiscard]] QMdmmCore::Room *room();
    [[nodiscard]] const QMdmmCore::Room *room() const;

    [[nodiscard]] Agent *agent();
    [[nodiscard]] const Agent *agent() const;

    bool replay(const QString &filePath);

    bool beginReplay(const QString &filePath);
    void setReplayInterval(int milliseconds);
    void setReplaySpeed(int speed);
    [[nodiscard]] int nextReplayInterval() const;
    bool stepReplay();
    [[nodiscard]] bool replayFinished() const;
    [[nodiscard]] bool replayEndsWithTheGameOver() const;

    [[nodiscard]] static QString recordsDirectory();

    [[nodiscard]] static QString viewOfRecord(const QString &filePath);

signals:
    void socketConnectionLost(const QString &errorString, QPrivateSignal);

    void socketReconnectSucceeded(QPrivateSignal);

    void socketErrorDisconnected(const QString &errorString, QPrivateSignal);

    // The state of every agent this client knows about -- its own and one mirror per other player
    // in the room -- whenever the server reports a change of it. The client's own agent is a
    // mirror of the server's state like any other: a declaration the operation side makes (see
    // Agent::setManaged) goes to the server, and the report it sends back is what moves the state
    // and arrives here. This is the channel the operation side reads agent states through; the
    // mirror agents' own Agent::agentStateChangeNotified is not what carries them out of the
    // module.
    void agentStateChanged(const QString &playerName, QMdmmCore::Data::AgentState agentState, QPrivateSignal);

#ifndef DOXYGEN
private:
    friend class p::ClientP;
    // ClientP is QObject. QPointer can't be used since it is incomplete here
    p::ClientP *const d;
#endif
};

#ifndef DOXYGEN
} // namespace v0

inline namespace v1 {
using v0::Client;
using v0::ClientConfiguration;
} // namespace v1
#endif
} // namespace QMdmmNetworking

#endif
