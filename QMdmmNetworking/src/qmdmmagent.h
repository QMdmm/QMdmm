// SPDX-License-Identifier: AGPL-3.0-or-later

#ifndef QMDMMAGENT_H
#define QMDMMAGENT_H

#include "qmdmmnetworkingglobal.h"

#include <QMdmmData>
#include <QMdmmProtocol>

#include <QHash>
#include <QJsonValue>
#include <QList>
#include <QObject>

QMDMM_EXPORT_NAME(QMdmmAgent)

namespace QMdmmNetworking {

#ifndef DOXYGEN
namespace p {
struct AgentP;
}
#endif

#ifndef DOXYGEN
namespace v0 {
#endif

class Socket;

class QMDMMNETWORKING_EXPORT Agent final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString screenName READ screenName WRITE setScreenName NOTIFY screenNameChanged FINAL)
    Q_PROPERTY(QMdmmCore::Data::AgentState state READ state WRITE setState NOTIFY stateChanged FINAL)

public:
    Q_DISABLE_COPY_MOVE(Agent)

    explicit Agent(const QString &name, QObject *parent = nullptr);
    ~Agent() override;

    // properties
    [[nodiscard]] QString screenName() const;
    void setScreenName(const QString &name);

    [[nodiscard]] QMdmmCore::Data::AgentState state() const;
    void setState(const QMdmmCore::Data::AgentState &state);

    // The managed flag (StateMaskTrust) is read out of `state` rather than being a property of its
    // own: it has no NOTIFY of its own to give, and it travels as part of the state -- declared by
    // the operation side through setManaged, and applied here only when the server's own report of
    // the state arrives (see setManaged) -- so it cannot be described by a plain change signal.
    //
    // The flag this reads is the value the server last reported. setManaged sends a declaration
    // without touching `state`, so an operation side that has to act on its own declaration before
    // the report lands keeps that declared value itself. The readers are spread out and not all
    // through this accessor, and the state mask is what the card that draws the flag tests; what
    // the flag means is settled by all of them together, so a change to it has to be checked
    // against every reader -- the one added later is exactly what reading this declaration will
    // not turn up.
    [[nodiscard]] bool managed() const;
    void setManaged(bool managed);

    void notifyConfiguration();
    void notifyAgentStateChange(const QString &playerName, const QMdmmCore::Data::AgentState &agentState);
    void notifyPlayerAdd(const QString &playerName, const QString &screenName, const QMdmmCore::Data::AgentState &agentState);
    void notifyPlayerRemove(const QString &playerName);
    void notifyGameStart();
    void notifyRoundStart();
    void notifyRockPaperScissors(const QHash<QString, QMdmmCore::Data::RockPaperScissors> &replies);
    void notifyActionOrder(const QStringList &result);
    void notifyAction(const QString &playerName, QMdmmCore::Data::Action action, const QString &toPlayer, int toPlace);
    void notifyRoundOver();
    void notifyUpgrade(const QHash<QString, QList<QMdmmCore::Data::UpgradeItem>> &upgrades);
    void notifyGameOver(const QStringList &playerNames);
    void notifySpeak(const QString &playerName, const QString &content);

    void requestRockPaperScissors(const QStringList &playerNames, int strivedOrder);
    void requestActionOrder(const QList<int> &remainedOrders, int maximumOrder, int selectionNum);
    void requestAction(int currentOrder);
    void requestUpgrade(int remainingTimes);

    void rockPaperScissors(QMdmmCore::Data::RockPaperScissors rps);
    void actionOrder(const QList<int> &order);
    void action(QMdmmCore::Data::Action act, const QString &toPlayer, int toPlace);
    void upgrade(const QList<QMdmmCore::Data::UpgradeItem> &items);

    void giveUpRequest();

    void speak(const QString &content);

signals:
    void screenNameChanged(const QString &, QPrivateSignal);
    // The state the server reported, applied through setState: this is what the operation side
    // reads (see Client::agentStateChanged).
    void stateChanged(QMdmmCore::Data::AgentState, QPrivateSignal);
    // A declaration the operation side made through setManaged: carries the state it asked for,
    // while the agent's own state stays as the server last reported it until the report arrives on
    // stateChanged. This is what the client puts on the wire as NotifyStateChange; applying the
    // server's report never comes back here, so it cannot turn into a second declaration.
    void stateDeclared(QMdmmCore::Data::AgentState, QPrivateSignal);

    void configurationNotified(QPrivateSignal);
    void agentStateChangeNotified(const QString &playerName, const QMdmmCore::Data::AgentState &agentState, QPrivateSignal);
    void playerAddNotified(const QString &playerName, const QString &screenName, const QMdmmCore::Data::AgentState &agentState, QPrivateSignal);
    void playerRemoveNotified(const QString &playerName, QPrivateSignal);
    void gameStartNotified(QPrivateSignal);
    void roundStartNotified(QPrivateSignal);
    void rockPaperScissorsNotified(const QHash<QString, QMdmmCore::Data::RockPaperScissors> &replies, QPrivateSignal);
    void actionOrderNotified(const QStringList &result, QPrivateSignal);
    void actionNotified(const QString &playerName, QMdmmCore::Data::Action action, const QString &toPlayer, int toPlace, QPrivateSignal);
    void roundOverNotified(QPrivateSignal);
    void upgradeNotified(const QHash<QString, QList<QMdmmCore::Data::UpgradeItem>> &upgrades, QPrivateSignal);
    void gameOverNotified(const QStringList &playerNames, QPrivateSignal);
    void speakNotified(const QString &playerName, const QString &content, QPrivateSignal);

    void rockPaperScissorsRequested(const QStringList &playerNames, int strivedOrder, QPrivateSignal);
    void actionOrderRequested(const QList<int> &remainedOrders, int maximumOrder, int selectionNum, QPrivateSignal);
    void actionRequested(int currentOrder, QPrivateSignal);
    void upgradeRequested(int remainingTimes, QPrivateSignal);

    void replyRockPaperScissors(QMdmmCore::Data::RockPaperScissors rps, QPrivateSignal);
    void replyActionOrder(const QList<int> &order, QPrivateSignal);
    void replyAction(QMdmmCore::Data::Action act, const QString &toPlayer, int toPlace, QPrivateSignal);
    void replyUpgrade(const QList<QMdmmCore::Data::UpgradeItem> &items, QPrivateSignal);

    void requestGivenUp(QPrivateSignal);

    void spoken(const QString &content, QPrivateSignal);

#ifndef DOXYGEN
private:
    const std::unique_ptr<p::AgentP> d;
#endif
};

#ifndef DOXYGEN
} // namespace v0
inline namespace v1 {
using v0::Agent;
}
#endif
} // namespace QMdmmNetworking

#endif
