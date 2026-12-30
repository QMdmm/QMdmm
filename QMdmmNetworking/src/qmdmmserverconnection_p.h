// SPDX-License-Identifier: AGPL-3.0-or-later

#ifndef QMDMMNETWORKING_QMDMMSERVERCONNECTION_P_H
#define QMDMMNETWORKING_QMDMMSERVERCONNECTION_P_H

#include "qmdmmagent.h"
#include "qmdmmsocket.h"

#include <QMdmmLogicConfiguration>
#include <QMdmmSessionConfiguration>

#include <QPointer>
#include <QTimer>

#include <cstdint>
#include <memory>

namespace QMdmmNetworking {
namespace p {

class TranscriptWriterP;

// Named here and defined in qmdmmtranscript_p.h, which only the implementation includes.
enum class RecordDirection : std::uint8_t;

// Reads an agentState a peer declares, in a sign-in or in a state change. The type is a flag set
// over std::uint8_t, so every whole number from 0 to 255 is a legal value -- 0x19 is Online with
// Bot and Trust together -- and only the width and wholeness of the number are checked, never the
// named members. toInt() answers 0 for a value it cannot read, which is StateOffline, so a
// fraction, a negative or a number past the byte is turned away instead of becoming a state.
// Declared here because both readers sit on this side of the wire: the sign-in on ServerP and the
// state declaration on ServerConnectionP, and the rule is one rule.
bool parseAgentState(const QJsonValue &v, QMdmmCore::Data::AgentState *out);

// How long a signed-in peer -- or an observer, which has no ServerConnectionP of its own -- may
// stay silent before the server gives up on it. A client sends NotifyPingServer every 30 seconds
// for as long as it holds a connection (ClientP's heartbeat, heartbeatInterval in
// qmdmmclient_p.cpp's constructor), so this is three of those: heartbeatSilenceTimeout =
// 3 * heartbeatInterval (90 s = 3 * 30 s), and one or two missed pings are a busy event loop,
// three is a peer that is no longer there. Fixed rather than configured, for the same reason the
// control plane's deadline is (see qmdmmserver_p.cpp): it bounds a peer's behaviour, not a policy
// an operator tunes, and a dial here alone would be half a dial -- the interval it has to
// outlast is a constant on the client side, which has no key of its own either. That interval,
// this timeout and the "three ping intervals" of doc/protocol.md's "Silence and the heartbeat"
// section are one rule written in three places; the client's line is the one a change is made
// in, and the other two have to follow it.
constexpr int heartbeatSilenceTimeout = 90;

// The server-side plumbing for one connected player: the socket, the request timer, the silence
// deadline, the current request state, the protocol dispatch tables, and the record of the game this
// player's seat was part of. It is a *companion* to an Agent (composition, not inheritance): the
// Agent owns the player identity (name / screen name / state), while the ServerConnectionP owns
// everything tied to the wire. This split lets a socket-less local agent exist later without
// dragging socket machinery into the Agent type.
class QMDMMNETWORKING_PRIVATE_EXPORT ServerConnectionP : public QObject
{
    Q_OBJECT

    // The protocol dispatch tables are returned from accessors rather than declared as static
    // data members: building them allocates, and a failure must reach the caller instead of
    // terminating the process during static initialization (cert-err58-cpp).
    static const QHash<QMdmmCore::Protocol::NotifyId, void (ServerConnectionP::*)(const QJsonValue &)> &notifyCallbacks();
    static const QHash<QMdmmCore::Protocol::RequestId, void (ServerConnectionP::*)(const QJsonValue &)> &replyCallbacks();
    static const QHash<QMdmmCore::Protocol::RequestId, void (ServerConnectionP::*)()> &defaultReplyCallbacks();

    static int requestTimeoutGracePeriod;

public:
    Q_DISABLE_COPY_MOVE(ServerConnectionP)

    ServerConnectionP(Agent *agent, const QMdmmCore::LogicConfiguration &logicConfiguration, const QMdmmCore::SessionConfiguration &sessionConfiguration,
                      QObject *parent = nullptr);
    ~ServerConnectionP() override;

    void setSocket(Socket *_socket);

    // The path of the record this connection writes, or an empty string before its first line has
    // been produced. The name carries the instant the first line was written at, so a reader asks
    // for it here rather than spelling a name of its own (see TranscriptWriterP::filePath()).
    [[nodiscard]] QString recordFilePath() const;

    QPointer<Socket> socket;
    Agent *agent;
    QMdmmCore::LogicConfiguration conf;

    // The half of the configuration a client is told about that is not a rule: how long the server
    // waits for a reply, how long a peer may take to sign in, and how many players a room seats. It
    // goes out in the same notification as the rules (see sendConfigurationNotified), and the
    // request timer below runs on the deadline it carries.
    QMdmmCore::SessionConfiguration sessionConf;

    QMdmmCore::Protocol::RequestId currentRequest;
    QJsonValue currentRequestValue;

    // Whether the request timer is armed at all. A configured requestTimeout of 0 means "no
    // timeout": the server never gives up on a waiting request, so the timer is left unarmed. Any
    // non-zero value is backstopped at requestTimeout + the grace period.
    bool requestTimeoutEnabled;
    QTimer *requestTimer;

    // Watches the connection for silence, and is the one thing that does: the request timer above
    // only runs while a request is waiting for its reply, so a peer that is idle between requests
    // -- which is most of a game -- would otherwise be able to hold its seat forever after pulling
    // the plug. Restarted by every packet the peer sends (a ping, a reply and a notify all count
    // the same: the deadline is about silence, not about a particular kind of traffic), armed when
    // a socket is bound, and judged by peerWentSilent(). Independent of requestTimeout: a value of
    // 0 there turns the request timer off and leaves this one alone, since waiting on a reply
    // forever is a decision about a request, not about a connection that may already be gone.
    QTimer *heartbeatDeadline;

    // The catch-up a peer that comes back is given: every line the record holds after the last
    // notification from an agent the peer says it was handed, put on the wire in the order it was
    // written. The record is the only place that production still exists -- each line was produced
    // once, when this connection broadcast it, and the file holds it (see recordPacket). What the
    // peer reports is how many such notifications it received in the generation of its seat that is
    // current, and that number is read against the record's own order from the last configuration
    // line in it: the lines the peer's count is about are the down-link notify lines, so the n-th of
    // them after that line is the one its count leaves it at. No round has to be located for this,
    // and neither end has to be told which generation it is on -- a generation begins at a
    // configuration line, which both records hold.
    void replayMissedNotifies(int receivedNotifyCount) const;

    // Reconnect on the wire layer (D-018): rebind the socket and replay what the reconnecting client
    // missed. The logic-side half of a reconnect (restore online/trust +
    // state snapshot) lives on LogicRunner::reconnectAgent, which only deals with agents.
    void reconnect(Socket *_socket, int receivedNotifyCount);

    void addRequest(QMdmmCore::Protocol::RequestId requestId, const QJsonValue &value);

    // reply decode callbacks: validate the wire value and hand the strong-typed reply to the Agent
    // (which then forwards it as the corresponding replyXxx signal). These keep only the JSON
    // validation / type conversion, which is the wire's job; the controller logic lives on Agent.
    void decodeRockPaperScissorsReply(const QJsonValue &value);
    void decodeActionOrderReply(const QJsonValue &value);
    void decodeActionReply(const QJsonValue &value);
    void decodeUpgradeReply(const QJsonValue &value);

    void defaultReplyRockPaperScissors();
    void defaultReplyActionOrder();
    void defaultReplyAction();
    void defaultReplyUpgrade();

    // player speech: hand the wire value to the Agent (which then forwards it as the spoken
    // signal). The wire only strips the value; the controller logic lives on Agent.
    void receiveSpeak(const QJsonValue &value);

    // the player's own state declaration: read the value the way a sign-in reads its agentState
    // and apply it to this connection's agent in full; a value that does not read drops the
    // connection with a reason naming the field.
    void receiveStateChange(const QJsonValue &value);

signals:
    void sendPacket(QMdmmCore::Packet packet);
    void agentDisconnected(Agent *agent);

public slots: // NOLINT(readability-redundant-access-specifiers)
    void packetReceived(const QMdmmCore::Packet &packet);
    void onSocketDisconnected();

    // requests (encode + send): these slots listen to the Agent's xxxRequested signals and turn
    // each request into a wire packet. The controller methods themselves (requestXxx) now live on
    // the Agent.
    void sendRockPaperScissorsRequested(const QStringList &playerNames, int strivedOrder);
    void sendActionOrderRequested(const QList<int> &remainedOrders, int maximumOrder, int selectionNum);
    void sendActionRequested(int currentOrder);
    void sendUpgradeRequested(int remainingTimes);

    // notifications (encode + send): these slots listen to the Agent's xxxNotified signals and
    // turn each notification into a wire packet. The controller methods themselves (notifyXxx)
    // now live on the Agent.
    void sendConfigurationNotified();
    void sendAgentStateChangeNotified(const QString &playerName, const QMdmmCore::Data::AgentState &agentState);
    void sendPlayerAddNotified(const QString &playerName, const QString &screenName, const QMdmmCore::Data::AgentState &agentState);
    void sendPlayerRemoveNotified(const QString &playerName);
    void sendGameStartNotified();
    void sendRoundStartNotified();
    void sendRockPaperScissorsNotified(const QHash<QString, QMdmmCore::Data::RockPaperScissors> &replies);
    void sendActionOrderNotified(const QStringList &result);
    void sendActionNotified(const QString &playerName, QMdmmCore::Data::Action action, const QString &toPlayer, int toPlace);
    void sendRoundOverNotified();
    void sendUpgradeNotified(const QHash<QString, QList<QMdmmCore::Data::UpgradeItem>> &upgrades);
    void sendGameOverNotified(const QStringList &playerNames);
    void sendSpeakNotified(const QString &playerName, const QString &content);

    void requestTimeout();
    void executeDefaultReply();

    // The heartbeat deadline ran out: the peer has sent nothing for as long as the deadline
    // allows, so it is not there any more and the connection records that and goes away.
    void peerWentSilent();

private:
    // Where a packet this connection produces leaves it: written to the record, then put on the
    // wire when a socket is bound. The record write and the wire send happen here because the
    // record is of what this connection produced, and a packet the connection merely puts on the
    // wire again has not been produced again -- which is why the catch-up below does not come
    // through here (see replayMissedNotifies). With no socket bound, only the record half happens.
    void emitPacket(const QMdmmCore::Packet &packet);

    // Adds one packet to this player's record of the game: everything this connection produces and
    // everything it receives, in the order they were produced and received, one packet to a line. The
    // file is created by the first packet and closed once the game over has been written into it,
    // after which the record takes nothing more, and it belongs to this connection alone -- the
    // up-link lines in it are the ones this player sent, never another player's. What it holds is
    // what this seat was produced in the game, which is not the same as what reached the peer: a
    // packet produced while the peer was away has no socket to go out on, and the record keeps it
    // all the same, because that production is what the catch-up hands the peer when it comes back
    // and nothing else holds it. The direction is given by the caller: this end knows which way the
    // packet it is handing over was going, and the packet does not say.
    void recordPacket(const QMdmmCore::Packet &packet, RecordDirection direction);

    std::unique_ptr<TranscriptWriterP> transcript;

    // How far the record has got. The writer answers for whether a line can be written; this is
    // the connection's own answer to whether the line still belongs to the game, which the writer
    // cannot give: it reopens the file on the next append, so a packet that arrived while the
    // session was being torn down would be put into a record that already ended.
    enum class RecordState : std::uint8_t
    {
        Recording, // the game is going on and its packets are the record
        Complete, // the game over is in the file and the file is closed
        Abandoned, // the connection went away before the game did; the file is closed where it stopped
        Refused, // the writer turned a line down; the reason was reported once
    };
    RecordState recordState;
};
} // namespace p
} // namespace QMdmmNetworking

#endif
