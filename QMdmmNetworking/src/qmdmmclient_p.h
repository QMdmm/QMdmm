// SPDX-License-Identifier: AGPL-3.0-or-later

#ifndef QMDMMCLIENT_P
#define QMDMMCLIENT_P

#include "qmdmmclient.h"

#include "qmdmmagent.h"
#include "qmdmmsocket.h"

#include <QMdmmProtocol>
#include <QMdmmRoom>

#include <QElapsedTimer>
#include <QLocalSocket>
#include <QPointer>
#include <QTcpSocket>
#include <QTimer>

#include <cstdint>
#include <memory>
#include <optional>

// NOLINTBEGIN(misc-non-private-member-variables-in-classes): This is private header

namespace QMdmmNetworking {

namespace p {

class TranscriptWriterP;

// Named here and defined in qmdmmtranscript_p.h, which only the implementation includes.
enum class RecordDirection : std::uint8_t;

class QMDMMNETWORKING_PRIVATE_EXPORT ClientP final : public QObject
{
    Q_OBJECT

public:
    // The protocol dispatch tables are returned from accessors rather than declared as static
    // data members: building them allocates, and a failure must reach the caller instead of
    // terminating the process during static initialization (cert-err58-cpp).
    static const QHash<QMdmmCore::Protocol::RequestId, void (ClientP::*)(const QJsonValue &)> &requestCallbacks();
    static const QHash<QMdmmCore::Protocol::NotifyId, void (ClientP::*)(const QJsonValue &)> &notifyCallbacks();

    Q_DISABLE_COPY_MOVE(ClientP)

    ClientP(ClientConfiguration clientConfiguration, Client *q);
    // Out of line, in the translation unit that has the record's writer: what this class holds of
    // it is a pointer, and a destructor the compiler writes here would need the whole type.
    ~ClientP() override;

    // Create and register this client's own Agent (name = the client's objectName), so the
    // operation side (GUI / Bot) always has an Agent to drive.
    void initSelfAgent();

    // Build this client's room from a record of a game, feeding each packet in it to the handler
    // the wire would have fed. Refused on a client that is connected or has already replayed one.
    bool replay(const QString &filePath);

    // The same, taken one packet at a time: the record is read and held here, nothing is fed, and
    // the packets are handed over by stepReplay() or by the pacer setReplayInterval() starts.
    // Refused on the same clients replay() refuses: one on a connection, and one that holds a
    // record already.
    bool beginReplay(const QString &filePath);
    void setReplayInterval(int milliseconds);
    void setReplaySpeed(int speed);
    bool stepReplay();
    [[nodiscard]] bool replayFinished() const;
    [[nodiscard]] bool replayEndsWithTheGameOver() const;
    [[nodiscard]] int nextReplayInterval() const;

    Client *q;
    ClientConfiguration clientConfiguration;
    QPointer<Socket> socket;
    QMdmmCore::Room *room;
    // Mirror agents for every player the client knows about (the client's own agent is keyed by
    // the client's objectName, the others by their player name). `selfAgent` is a stable handle
    // to the client's own agent -- stable even if the operation side renames the client (which
    // would otherwise desynchronize the objectName key), and the target every incoming notify is
    // routed to.
    QHash<QString, Agent *> agents;
    Agent *selfAgent;

    QTimer *heartbeatTimer;
    QTimer *pongDeadline;
    QTimer *reconnectTimer;
    // The clock of a stepwise replay, single-shot and re-armed after every packet so that a new
    // interval takes effect from the next one rather than after a whole old one. Named for the
    // reason the heartbeat and the pong deadline above are: a test that changes a client's timers
    // has to say which one it means. Interval 0 is not a fast pacer but no pacer at all -- the
    // packets are then the caller's to hand over (see stepReplay).
    QTimer *replayPacer;
    int replayInterval;
    // How many times faster than the record's own pace the replay plays. It divides the distances
    // the record's instants spell out: the pace above is the caller's clock, and a caller asking for
    // a faster playback is asking for the game's own to go by quicker, not for that clock to change.
    int replaySpeed;
    QString host;
    int reconnectAttempts;
    bool reconnectInProgress;
    // Whether a connection is currently up (connectSocket succeeded and no disconnect happened
    // yet). Backs Client::isConnected(); tracked explicitly because the QPointer<Socket> stays
    // non-null until deleteLater() is processed, so it cannot be used for a synchronous query.
    bool connected;

    // Round trip of the last ping that came back, in milliseconds, or -1 while no measurement
    // exists for the current connection. Backs Client::roundTripTime().
    std::int64_t roundTripTime;
    // The timestamp of the ping that reading came from -- the pong echoes it, so it doubles as the
    // identity of the ping being answered. Only an answer whose stamp is past this one is a newer
    // reading: an older stamp is a late answer to an older ping, and the same stamp again is a
    // repeat of the answer already taken. -1 while no answer has been used on this connection: the
    // stamps compared are epoch milliseconds, so -1 is below any of them.
    std::int64_t newestAnsweredPing;
    // How long the window the deadline is judging has been open: started when the first ping of
    // that window goes out, and invalid while no ping has gone out since the deadline was last
    // armed, and once the connection it belonged to has ended. A deadline that runs out says the
    // server did not answer, which is only true of a window in which a question was left standing
    // long enough to be answered, and then only about what has been read rather than what has
    // arrived (see pongDeadlinePassed). An elapsed-time clock rather than a point on the wall
    // clock: the deadline it is read against runs on the monotonic clock too, and an adjustment of
    // the wall clock in between would otherwise make the window look younger than it is and hold
    // the verdict back until the clock caught up.
    QElapsedTimer pongWindow;

    QMdmmCore::Protocol::RequestId currentRequest;
    QMdmmCore::Data::AgentState initialState;

    // How many notifications from agents this client has been handed, counted once per packet at
    // the dispatcher (see socketPacketReceived) rather than in each handler, and counted before the
    // handler judges the payload: the number is of what came over the wire, which is what the
    // server lines its record up against for the catch-up (see
    // ServerConnectionP::replayMissedNotifies). A line the handler turns away is a line the record
    // holds and the client has seen, so leaving it out of the number would put the peer one behind
    // the line it was actually given, and the catch-up would hand that line over again.
    //
    // Counted from the configuration the current generation of this seat begins with: a
    // configuration line clears it before counting itself, so the first line of a generation reads
    // as one. That is what keeps the number on the same footing as the server's reading of its own
    // record, which starts from the last configuration line there -- a player that comes back as a
    // new player after being dropped from a room that was not full begins a new generation, and a
    // count carried over from the one before it would have the catch-up skip past every line the
    // new generation holds.
    int receivedNotifyCount;

    void requestRockPaperScissors(const QJsonValue &value);
    void requestActionOrder(const QJsonValue &value);
    void requestAction(const QJsonValue &value);
    void requestUpgrade(const QJsonValue &value);

    void notifyPongServer(const QJsonValue &value);
    void notifyVersion(const QJsonValue &value);
    void notifyConfiguration(const QJsonValue &value);
    void notifyAgentStateChanged(const QJsonValue &value);
    void notifyPlayerAdded(const QJsonValue &value);
    void notifyPlayerRemoved(const QJsonValue &value);
    void notifyGameStart(const QJsonValue &value);
    void notifyRoundStart(const QJsonValue &value);
    void notifyRockPaperScissors(const QJsonValue &value);
    void notifyActionOrder(const QJsonValue &value);
    void notifyAction(const QJsonValue &value);
    void notifyRoundOver(const QJsonValue &value);
    void notifyUpgrade(const QJsonValue &value);
    void notifyGameOver(const QJsonValue &value);
    void notifySpoken(const QJsonValue &value);

    bool applyAction(const QString &playerName, QMdmmCore::Data::Action action, const QString &toPlayer, int toPlace);
    bool applyUpgrade(const QHash<QString, QList<QMdmmCore::Data::UpgradeItem>> &upgrades);

    bool connectSocket();
    // Restart the pong deadline, opening a fresh window for it to judge.
    void armPongDeadline();
    void handleSocketGone(const QString &errorString);
    void scheduleReconnect();

public slots: // NOLINT(readability-redundant-access-specifiers)
    void socketPacketReceived(const QMdmmCore::Packet &packet);
    void socketErrorOccurred(const Socket::Error &error);
    void socketDisconnected();

    void reconnectTimeout();
    void heartbeatTimeout();
    void pongDeadlinePassed();

    // encode + send the client's own agent's replies / speech to the server. These slots listen to
    // the Agent's replyXxx / spoken signals (the operation side drives the Agent's bare-verb
    // methods / speak, which forward as these signals), and turn them back into wire packets. This
    // mirrors ServerConnectionP's send*Requested / send*Notified slots on the server side.
    void sendRockPaperScissorsReply(QMdmmCore::Data::RockPaperScissors rps);
    void sendActionOrderReply(const QList<int> &order);
    void sendActionReply(QMdmmCore::Data::Action act, const QString &toPlayer, int toPlace);
    void sendUpgradeReply(const QList<QMdmmCore::Data::UpgradeItem> &items);
    void sendSpeak(const QString &content);
    // The operation side gave up on the current request: stop tracking it and send a "give up"
    // reply that triggers the server's default reply logic. Mirrors Agent::giveUpRequest (formerly
    // requestTimeout, moved from Client in D-019).
    void sendRequestGivenUp();
    // The operation side declared a different state for this client's own agent: report the state
    // it carries to the server, which owns the agent state and reports a change of it to the room.
    // Mirrors Agent::setManaged.
    void sendAgentStateChanged(QMdmmCore::Data::AgentState state);

private:
    // Adds one packet to this client's own record of the game: everything it received and
    // everything it sent, in the order they went over the wire, one packet to a line. The record
    // is this player's view and no one else's -- the up-link lines in it are the ones this client
    // sent, never another player's.
    //
    // The file is created by the first packet of the game and closed once the game over has been
    // written into it, after which the record takes nothing more. It begins at the configuration
    // the room hands this player on joining rather than at the connection: the version notice and
    // the sign-in are the two ends talking before there is a game, and a replay would start by
    // signing in again.
    //
    // The direction is given by the caller: this end knows which way the packet it is handing over
    // was going, and the packet does not say.
    void recordPacket(const QMdmmCore::Packet &packet, RecordDirection direction);

    // Read a record whole and hold it, feeding nothing and setting no pace. False leaves the room
    // as it was, because nothing is fed until the file has been parsed to its end.
    bool takeRecord(const QString &filePath);
    // Hand the next packet of a held record to the handler the wire would have fed, and say
    // whether one was handed over: false once the record is spent, and also on a line this client
    // has no handler for (which is reported and stops the pacer). A request line is read to its id
    // and passed over rather than handed over -- a replay has no seat to ask, so the operation
    // side is not brought up to answer questions about a game that is over (see the translation
    // unit).
    bool feedOneRecordedPacket();
    void replayPacerTimeout();

    // The held record and how much of it has been fed, filled in takeRecord. The path is kept
    // beside the packets because a line the client cannot hand over is reported from where it is
    // fed, one packet at a time, rather than from where the file was read.
    QList<QMdmmCore::Packet> replayPackets;
    // The instant each of those packets was written at, where its line carries one: the record's
    // own timeline, kept beside the packets so that the wait before a packet can be read off the
    // file rather than chosen. A line written before the envelope existed carries no instant, and
    // the whole record then has none -- the pace is the caller's.
    QList<std::optional<std::int64_t>> replayMilliseconds;
    qsizetype replayIndex;
    QString replayPath;

    std::unique_ptr<TranscriptWriterP> transcript;

    // How far the record has got. The writer answers for whether a line can be written; this is
    // the client's own answer to whether the line still belongs to the game, which the writer
    // cannot give: it reopens the file on the next append, so a packet that arrived while the
    // session was being torn down would be put into a record that already ended.
    enum class RecordState : std::uint8_t
    {
        Recording, // the game is going on and its packets are the record
        Complete, // the game over is in the file and the file is closed
        Refused, // the writer turned a line down; the reason was reported once
    };
    RecordState recordState;

    // Whether a record has been replayed into this client. A room holds one game at a time, and a
    // second replay would be applied on top of the one already there rather than replace it.
    bool replayed;

    // Whether the record that was taken closes with the game's own end, decided in takeRecord off
    // its last line. A record is written while the game is played and its writer puts the game over
    // in it as the last line, so a record whose last line is something else is one the game did not
    // reach: it was cut short, or the room ended without broadcasting a verdict (a game all of
    // whose players dropped). Backs Client::replayEndsWithTheGameOver().
    bool endsWithTheGameOver;
};
} // namespace p
} // namespace QMdmmNetworking

// NOLINTEND(misc-non-private-member-variables-in-classes): This is private header

#endif
