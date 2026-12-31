// SPDX-License-Identifier: AGPL-3.0-or-later

#include "test.h"

#include "qmdmmtranscript_p.h"

#include <QMdmmAgent>
#include <QMdmmClient>
#include <QMdmmCoreGlobal>
#include <QMdmmData>
#include <QMdmmLogic>
#include <QMdmmLogicConfiguration>
#include <QMdmmLogicRunner>
#include <QMdmmPlayer>
#include <QMdmmProtocol>
#include <QMdmmRoom>
#include <QMdmmServer>
#include <QMdmmSessionConfiguration>
#include <QMdmmSocket>

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaType>
#include <QProcess>
#include <QRegularExpression>
#include <QSet>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QUrl>
#include <QVariant>
#include <QWebSocket>

#include <cstdint>
#include <optional>

// NOLINTBEGIN
// Exempt from clang-tidy by policy; see AGENTS.md.

using namespace QMdmmCore;
using namespace QMdmmNetworking;

using namespace Qt::StringLiterals;

// A recorded game as one Logic needs it: the setup one record carries, and the answers the players
// gave -- kept apart, because they come from different places.
//
// No one file of a game holds the whole game. A record is one connection's packets, so a request
// addressed to one player is in that player's file alone: the action and upgrade requests go to one
// connection each, while the request for rock-paper-scissors goes to every player. What the files do
// say, each for itself, is which answer followed which request, and that is what the answers are
// read as: per player, in the order that player gave them.
struct RecordedGame
{
    struct Answer
    {
        Protocol::RequestId requestId = Protocol::RequestInvalid;
        QJsonValue value;
    };

    // Read off the one file the whole reading is anchored on: the rules, who played, how many rounds
    // began and ended, and what the game over named.
    LogicConfiguration configuration;
    QStringList players;
    int roundsBegan = 0;
    int roundsEnded = 0;
    QStringList winners;

    // The answers one view gave, in the order that view gave them.
    QHash<QString, QList<Answer>> answers;
};

// The lines of a record as the module reads them: each with the packet it holds and, for a line
// written with the envelope this tree puts round the lines it writes, which way that packet was going
// and the instant it was written. A line whose envelope does not hold up leaves nothing, and @p problem says
// why, so that a case reading a file by hand fails on that line rather than on a packet it made up.
QList<QMdmmNetworking::p::RecordLine> recordLinesOf(const QList<QByteArray> &lines, QString *problem)
{
    QList<QMdmmNetworking::p::RecordLine> recordLines;
    for (const QByteArray &line : lines) {
        QMdmmNetworking::p::RecordLine parsed;
        QString errorString;
        if (!QMdmmNetworking::p::parseRecordLine(line, parsed, errorString)) {
            *problem = errorString;
            return {};
        }

        recordLines << parsed;
    }

    return recordLines;
}

// Reads the records at @p paths into @p game. The first path is the one the setup is read from; every
// path contributes its own view's answers.
bool readRecordedGame(const QStringList &paths, RecordedGame *game, QString *problem)
{
    if (paths.isEmpty()) {
        *problem = u"there is no record to replay"_s;
        return false;
    }

    for (qsizetype path = 0; path < paths.size(); ++path) {
        const QString view = Client::viewOfRecord(paths.at(path));
        if (view.isEmpty()) {
            *problem = u"%1 is not named like a record"_s.arg(paths.at(path));
            return false;
        }

        QFile file(paths.at(path));
        if (!file.open(QIODevice::ReadOnly)) {
            *problem = u"%1: %2"_s.arg(paths.at(path), file.errorString());
            return false;
        }
        const QByteArray contents = file.readAll();
        QList<QByteArray> lines = contents.split('\n');
        if (contents.endsWith('\n'))
            lines.removeLast();

        QString recordProblem;
        const QList<QMdmmNetworking::p::RecordLine> recordLines = recordLinesOf(lines, &recordProblem);
        if (!recordProblem.isEmpty()) {
            *problem = u"%1: %2"_s.arg(paths.at(path), recordProblem);
            return false;
        }

        for (const QMdmmNetworking::p::RecordLine &line : recordLines) {
            QString errorString;
            const Packet packet = Packet::fromJson(line.packet);
            if (packet.hasError(&errorString)) {
                *problem = u"%1: %2"_s.arg(paths.at(path), errorString);
                return false;
            }

            if (packet.type() == Protocol::TypeReply) {
                game->answers[view].append({packet.requestId(), packet.value()});
                continue;
            }
            if (packet.type() != Protocol::TypeNotify || path != 0)
                continue;

            switch (packet.notifyId()) {
            case Protocol::NotifyConfiguration: {
                // The same pair the client reads, read the same way: the rules under "logic", the
                // session settings under "session". A record is held to the shape on the wire rather
                // than to whatever the client happens to accept, so a record of one shape is not
                // read as a game of another.
                const QJsonObject pair = packet.value().toObject();
                LogicConfiguration configuration;
                SessionConfiguration session;
                if (!configuration.deserialize(pair.value(u"logic"_s)) || !session.deserialize(pair.value(u"session"_s))) {
                    *problem = u"%1: the configuration in the record is not the pair a game opens with"_s.arg(paths.at(path));
                    return false;
                }
                game->configuration = configuration;
                break;
            }
            case Protocol::NotifyPlayerAdded: {
                const QString name = packet.value().toObject().value(u"playerName"_s).toString();
                if (!game->players.contains(name))
                    game->players << name;
                break;
            }
            case Protocol::NotifyRoundStart:
                ++game->roundsBegan;
                break;
            case Protocol::NotifyRoundOver:
                ++game->roundsEnded;
                break;
            case Protocol::NotifyGameOver: {
                const QJsonArray named = packet.value().toArray();
                game->winners.clear();
                for (qsizetype i = 0; i < named.size(); ++i)
                    game->winners << named.at(i).toString();
                break;
            }
            default:
                break;
            }
        }
    }

    if (game->players.isEmpty()) {
        *problem = u"the record names no players"_s;
        return false;
    }
    return true;
}

// What one replay came to: every result the game reported, in the order it reported them, plus the
// verdict those add up to.
struct Replay
{
    QStringList reading;
    QStringList winners;
    int roundsEnded = 0;
    bool gameOver = false;

    // What the seats were left with. Kept apart from the reading: a record says what each player
    // did, and this is what those actions came to, read off the game rather than off the record.
    QStringList hitPoints;

    // A request the recording could not answer. The game then stops where the answers ran out, which
    // is a reading of the record rather than a failure of the replay -- unless the record was meant
    // to answer it.
    QStringList unanswered;
};

// The hit points of every seat in @p room, named, in name order.
QStringList hitPointsOfEverySeat(const Room *room)
{
    QStringList names = room->playerNames();
    names.sort();

    QStringList seats;
    for (const QString &name : names)
        seats << u"%1 hp=%2"_s.arg(name).arg(room->player(name)->hp());
    return seats;
}

// Feeds a recorded game back into a fresh Logic and reports what came out.
//
// The requests are not walked: Logic asks for each answer as it needs it, and the answer handed back
// is the next one that player gave. What follows is asserted rather than assumed -- the next answer
// must answer the request that asked for it, and a record that has run out of answers is reported
// instead of inventing one.
Replay replayRecordedGame(const RecordedGame &game)
{
    Replay replay;

    Logic logic(game.configuration);

    QHash<QString, qsizetype> given;

    // The next answer @p player gave, held against the request it is answering.
    const auto answer = [&game, &given, &replay](const QString &player, Protocol::RequestId requestId) -> std::optional<QJsonValue> {
        const QList<RecordedGame::Answer> queue = game.answers.value(player);
        qsizetype &cursor = given[player];
        if (cursor >= queue.size()) {
            replay.unanswered << u"%1 gave no answer to request %2"_s.arg(player).arg(static_cast<int>(requestId));
            return {};
        }
        const RecordedGame::Answer &recorded = queue.at(cursor);
        if (recorded.requestId != requestId) {
            replay.unanswered
                << u"%1's next answer is to request %2, but the game asked request %3"_s.arg(player).arg(static_cast<int>(recorded.requestId)).arg(static_cast<int>(requestId));
            return {};
        }
        ++cursor;
        // A reply with no value is the protocol's give-up, and the server answers it with a default.
        // Standing in for the server is not what this replay is, so it says so instead of guessing.
        if (recorded.value.isNull()) {
            replay.unanswered << u"%1 gave up on request %2, which the server answers for"_s.arg(player).arg(static_cast<int>(requestId));
            return {};
        }
        return recorded.value;
    };

    const auto answerRps = [&logic, &answer](const QStringList &players) {
        for (const QString &player : players) {
            const std::optional<QJsonValue> value = answer(player, Protocol::RequestRockPaperScissors);
            if (!value.has_value())
                return;
            logic.rpsReply(player, static_cast<Data::RockPaperScissors>(value->toInt()));
        }
    };

    QObject::connect(&logic, &Logic::requestRpsForAction, &logic, [&answerRps](const QStringList &players) { answerRps(players); });
    QObject::connect(&logic, &Logic::requestRpsForActionOrder, &logic, [&answerRps](const QStringList &players, int) { answerRps(players); });

    QObject::connect(&logic, &Logic::requestActionOrder, &logic, [&logic, &answer](const QString &player, const QList<int> &, int, int) {
        const std::optional<QJsonValue> value = answer(player, Protocol::RequestActionOrder);
        if (!value.has_value())
            return;
        const QJsonArray entries = value->toArray();
        QList<int> orders;
        for (qsizetype i = 0; i < entries.size(); ++i)
            orders << entries.at(i).toInt();
        logic.actionOrderReply(player, orders);
    });

    QObject::connect(&logic, &Logic::requestAction, &logic, [&logic, &answer](const QString &player, int) {
        const std::optional<QJsonValue> value = answer(player, Protocol::RequestAction);
        if (!value.has_value())
            return;
        const QJsonObject reply = value->toObject();
        const auto action = static_cast<Data::Action>(reply.value(u"action"_s).toInt());
        logic.actionReply(player, action, reply.value(u"toPlayer"_s).toString(), reply.value(u"toPlace"_s).toInt());
    });

    QObject::connect(&logic, &Logic::requestUpgrade, &logic, [&logic, &answer](const QString &player, int) {
        const std::optional<QJsonValue> value = answer(player, Protocol::RequestUpgrade);
        if (!value.has_value())
            return;
        const QJsonArray entries = value->toArray();
        QList<Data::UpgradeItem> items;
        for (qsizetype i = 0; i < entries.size(); ++i)
            items << static_cast<Data::UpgradeItem>(entries.at(i).toInt());
        logic.upgradeReply(player, items);
    });

    // The results, as the game reports them. Sorted wherever the source is a hash: the order a hash
    // hands its entries out is not part of what the game came to.
    QObject::connect(&logic, &Logic::rpsResult, &logic, [&replay](const QHash<QString, Data::RockPaperScissors> &replies) {
        QStringList entries;
        for (auto it = replies.constBegin(); it != replies.constEnd(); ++it)
            entries << u"%1=%2"_s.arg(it.key()).arg(static_cast<int>(it.value()));
        entries.sort();
        replay.reading << u"rps: "_s + entries.join(u", "_s);
    });

    QObject::connect(&logic, &Logic::actionOrderResult, &logic, [&replay](const QHash<int, QString> &result) {
        QStringList entries;
        for (auto it = result.constBegin(); it != result.constEnd(); ++it)
            entries << u"%1=%2"_s.arg(it.key()).arg(it.value());
        entries.sort();
        replay.reading << u"order: "_s + entries.join(u", "_s);
    });

    QObject::connect(&logic, &Logic::actionResult, &logic, [&replay](const QString &player, Data::Action action, const QString &toPlayer, int toPlace) {
        replay.reading << u"action: %1 %2 %3 %4"_s.arg(player).arg(static_cast<int>(action)).arg(toPlayer).arg(toPlace);
    });

    QObject::connect(&logic, &Logic::roundOver, &logic, [&replay] {
        ++replay.roundsEnded;
        replay.reading << u"round over"_s;
    });

    QObject::connect(&logic, &Logic::upgradeResult, &logic, [&replay](const QHash<QString, QList<Data::UpgradeItem>> &upgrades) {
        QStringList entries;
        for (auto it = upgrades.constBegin(); it != upgrades.constEnd(); ++it) {
            QStringList items;
            for (Data::UpgradeItem item : it.value())
                items << QString::number(static_cast<int>(item));
            entries << u"%1=[%2]"_s.arg(it.key(), items.join(u" "_s));
        }
        entries.sort();
        replay.reading << u"upgrade: "_s + entries.join(u", "_s);
    });

    QObject::connect(&logic, &Logic::gameOver, &logic, [&replay](const QStringList &winners) {
        replay.gameOver = true;
        replay.winners = winners;
        replay.winners.sort();
        replay.reading << u"game over: "_s + replay.winners.join(u", "_s);
    });

    for (const QString &player : game.players) {
        if (!logic.addPlayer(player)) {
            replay.unanswered << u"%1 could not be seated in a game that has not begun"_s.arg(player);
            return replay;
        }
    }

    // Every round the record says began is begun here; a whole round runs inside one call, because
    // each answer is handed back while the request that asked for it is still on the stack. The last
    // round is the one the game ends on, or the answers run out before it does.
    for (int round = 0; round < game.roundsBegan && !replay.gameOver; ++round) {
        if (!logic.roundStart()) {
            replay.unanswered << u"the game would not begin round %1"_s.arg(round + 1);
            break;
        }
    }

    // Where the hit points are read: Logic plays in a room it holds as a child object, and the room
    // is what its players are in.
    if (const Room *room = logic.findChild<Room *>(); room != nullptr)
        replay.hitPoints = hitPointsOfEverySeat(room);

    return replay;
}

class tst_QMdmmNetworking : public QObject
{
    Q_OBJECT

public:
    Q_INVOKABLE tst_QMdmmNetworking() = default;

private slots:
    void signIn_disconnectInNotFullRoom_removesPlayer();
    void signIn_reconnectsPlayerInNonCurrentRoom();
    void reconnectDoesNotAutoTrust();
    void client_reportsEveryHandshakeAsASignedInConnection();
    void addAgent_registersLocalAgent();
    void client_exposesSelfAgent();
    void localAgent_asyncReplyContract();
    void client_giveUpTriggersServerDefaultReply();
    void client_actionOrderYieldAcceptsAssignment();
    void client_routesAgentStateChangeToSelfAgent();
    void client_reportsAgentStatesThroughOneSignal();
    void client_routesLogicConfigurationToSelfAgent();
    void client_declaresManagedStateToServer();
    void client_appliesABroadcastAboutItsOwnAgent();
    void server_disconnectsOnAbnormalPacket();
    void server_disconnectsOnOutOfRangeReply();
    void server_disconnectsOnOversizedActionOrderReply();
    void server_disconnectsOnOversizedUpgradeReply();
    void client_disconnectsOnAbnormalPacket();
    void client_dropsOnAnUnparseablePacket_data();
    void client_dropsOnAnUnparseablePacket();
    void client_dropsOnAConfigurationThatIsNotAPair_data();
    void client_dropsOnAConfigurationThatIsNotAPair();
    void server_doesNotDropServerBoundNotify();
    void client_disconnectFromHostStopsAutoReconnect();
    void client_sendsHeartbeatPings();
    void client_measuresThePongRoundTrip();
    void client_givesUpWhenThePongsStopComing();
    void client_doesNotBlameTheServerForItsOwnStall();
    void client_clearsTheReadingWhenTheGameEnds();
    void client_keepsTheNewerReadingWhenAnOlderPongArrivesLate();
    void client_keepsTheReadingWhenTheSameAnswerArrivesAgain();
    void client_disconnectsOnProtocolVersionMismatch();
    void client_reportsAVersionNumberMismatchAndSignsIn();
    void server_listenErrorAndClose();
    void server_statusReportsRoomsGamesAndPlayers();
    void server_statusListsEachRoom();
    void client_infeasibleUpgradeReplyDoesNotStall();
    void client_disconnectDuringUpgradeStillAdvances();
    void socket_addressSchemeWhitelist();
    void socket_accessorsReportTheTransportAndAnyError();
    void client_speakReachesTheOtherPlayer();
    void socketError_isRegisteredAsAMetatype();
    void server_requestTimeoutDisconnectsASilentClient();
    void server_zeroRequestTimeoutNeverArmsTheTimer();
    void server_givesUpOnAPeerThatNeverEndsAPacket();
    void server_givesUpOnAnOversizedWebSocketMessage();
    void server_turnsAwayUnusableFramesWithoutDisturbingTheRoom_data();
    void server_turnsAwayUnusableFramesWithoutDisturbingTheRoom();
    void server_signInDeadlineReapsAPeerThatNeverSignsIn();
    void server_roomCapRefusesTheSignInThatWouldBuildOneMoreRoom();
    void server_noRoomCapLetsTheThirdPlayerBuildASecondRoom();
    void server_reapsASignedInPeerThatGoesSilent_data();
    void server_reapsASignedInPeerThatGoesSilent();
    void server_silenceDeadlineStartsOverWithEveryPacket();
    void server_survivesTheCorpusInItsOwnProcess();
    void server_turnsAwayAMalformedAgentStateDeclaration_data();
    void server_turnsAwayAMalformedAgentStateDeclaration();
    void server_acceptsEveryWholeAgentState();
    void sessionConfiguration_answersAsTheServerConfigurationDoes_data();
    void sessionConfiguration_answersAsTheServerConfigurationDoes();
    void server_keepsOneFilePerConnection();
    void server_catchUpHandsOverWhatTheRecordHolds();
    void server_reportsACountPastTheRecord();
    void client_reportsEveryNotifyItWasHanded();
    void client_countsFromTheConfigurationItsGenerationStartsAt();
    void client_keepsItsOwnRecordOfTheGame();
    void client_rebuildsTheGameFromTheNotifiesItRecorded();
    void client_playsARecordOnePacketAtATime();
    void client_playsARecordAtThePaceItWasWritten();
    void logic_reachesTheVerdictTheRecordingHolds();
    void viewOfRecord_readsTheViewOutOfTheName();
    void client_tellsARecordThatStopsEarlyFromOneThatEnds();
    void client_readsACutRecordAsOneThatStopsEarly();
    void client_replayDoesNotPutTheRecordedRequestsToTheWatcher();
    void client_refusesARecordWrittenBeforeTheConfigurationWasAPair();
    void server_recordsAnAbandonedGameWhereItStopped();
    void server_announcesARoundStartForEveryRound();
    void server_acceptsAnObserverOnlyForARunningGame();
    void server_turnsAwayAnObserverWithoutARunningGame();
    void server_observerFollowsTheSeatView();
    void server_reapsAnObserverThatGoesSilent();
    void server_observerGetsTheGameOverLineBeforeItsClose();
    void server_turnsAwayASignInFromAnObserver();
    void server_reobserveReplacesTheObserversView();
    void server_observerFollowsTheSeatAcrossAReconnect();
};

// A room that is not full has not started a game yet: a dropped socket removes the player
// entirely (it can re-join later as a fresh player) rather than preserving the seat for a
// reconnect. Driven end-to-end through the public Server / Client API: p1 and p2 share a
// not-full room, p1 drops, and p2 observes the remove. (p1's own client then auto-reconnects
// and rejoins as a fresh player -- that reconnect path is covered by the reconnect test below
// and the smoke test.)
void tst_QMdmmNetworking::signIn_disconnectInNotFullRoom_removesPlayer()
{
    // The loopback waits in this case each cover a step with a server in the same process; the
    // whole case takes about 0.2 s here in full, so each wait below costs a fraction of that. A
    // runner publishes one line for the whole suite and no per-case time -- in run 50876917976 that
    // line reads 49.40 s (windows-latest Release) to 56.08 s (macos-latest Release) -- so the
    // bounds below are estimates, several times anything the local wait costs.

    // p1's loopback connect and its seat in the not-full room.
    constexpr int p1SignsInWithinMs = 5000;
    // p2's loopback connect and its seat in the room with p1.
    constexpr int p2JoinsTheRoomWithinMs = 5000;
    // The server noticing the aborted socket and telling the remaining player.
    constexpr int p1RemovedWithinMs = 5000;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(3); // 3-person room: two players leave it not-full
    serverConf.setTcpPort(16367);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(60); // bots stay silent without timing out during the test

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16367"_s;

    auto *p1 = new Client(ClientConfiguration(), &server);
    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p1->objectName()) != nullptr, p1SignsInWithinMs);

    auto *p2 = new Client(ClientConfiguration(), &server);
    QVERIFY(p2->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p2->room() != nullptr && p2->room()->player(p1->objectName()) != nullptr, p2JoinsTheRoomWithinMs);

    // p1 and p2 share a not-full room (3-person room, 2 players).
    QVERIFY(p1->room()->player(p2->objectName()) != nullptr);

    // Drop p1's socket. The room is not full, so the server removes p1's agent and broadcasts
    // notifyPlayerRemove to the remaining player (instead of preserving the seat).
    bool p1Removed = false;
    connect(p2->agent(), &Agent::playerRemoveNotified, p2->agent(), [&](const QString &playerName) {
        if (playerName == p1->objectName())
            p1Removed = true;
    });

    QTcpSocket *p1Sock = p1->findChild<QTcpSocket *>();
    QVERIFY(p1Sock != nullptr);
    p1Sock->abort();

    QTRY_VERIFY_WITH_TIMEOUT(p1Removed, p1RemovedWithinMs);
}

// A reconnecting player may live in ANY room, not just `current`. `current` only tracks
// the room currently recruiting; a full room keeps running in the background and is
// deleted only on gameOver. This is the regression test for the findChildren fix: once a
// later sign-in moves `current` to a fresh room, an offline player in the old full room
// must still be reconnected in whichever room it lives. Driven end-to-end through the
// public Server / Client API over a real TCP connection.
void tst_QMdmmNetworking::signIn_reconnectsPlayerInNonCurrentRoom()
{
    // The loopback waits in this case each cover a step with a server in the same process; the
    // whole case takes about 0.7 s here in full, so each wait below costs a fraction of that. A
    // runner publishes one line for the whole suite and no per-case time -- in run 50876917976 that
    // line reads 49.40 s (windows-latest Release) to 56.08 s (macos-latest Release) -- so the
    // bounds below are estimates, several times anything the local wait costs.

    // p1's loopback connect and its seat in room 1.
    constexpr int p1SignsInWithinMs = 5000;
    // p2's loopback connect, filling the room.
    constexpr int p2JoinsTheRoomWithinMs = 5000;
    // p3's loopback connect and its seat in a fresh room 2.
    constexpr int p3BuildsASecondRoomWithinMs = 5000;
    // The dropped client reconnecting on its own after the abort.
    constexpr int reconnectSucceedsWithinMs = 10000;
    // The reconnected client seeing its old room and the player still in it.
    constexpr int reconnectedSeesTheRoomWithinMs = 5000;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16366);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(60); // bots stay silent without timing out during the test

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16366"_s;

    // Sign in one at a time so room assignment is deterministic (p1 -> room 1, p2 fills
    // room 1, p3 -> fresh room 2).
    auto *p1 = new Client(ClientConfiguration(), &server);
    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p1->objectName()) != nullptr, p1SignsInWithinMs);

    auto *p2 = new Client(ClientConfiguration(), &server);
    QVERIFY(p2->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p2->objectName()) != nullptr, p2JoinsTheRoomWithinMs);

    auto *p3 = new Client(ClientConfiguration(), &server);
    QVERIFY(p3->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p3->room() != nullptr && p3->room()->player(p3->objectName()) != nullptr, p3BuildsASecondRoomWithinMs);

    // Drop p1 (in the non-current full room 1); it must reconnect into room 1, not room 2.
    QTcpSocket *p1Sock = p1->findChild<QTcpSocket *>();
    QVERIFY(p1Sock != nullptr);

    bool reconnected = false;
    connect(p1, &Client::socketReconnectSucceeded, p1, [&reconnected]() { reconnected = true; });
    p1Sock->abort();

    QTRY_VERIFY_WITH_TIMEOUT(reconnected, reconnectSucceedsWithinMs);

    // p1 is back in room 1 (it still sees p2), and it was not added as a new player to
    // room 2 (p3's room).
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p2->objectName()) != nullptr, reconnectedSeesTheRoomWithinMs);
    QVERIFY(p3->room() == nullptr || p3->room()->player(p1->objectName()) == nullptr);
}

// D-021 regression: a reconnect restores the player's Online flag but must NOT auto-mark the
// player Trusted. Trust ("managed") is only toggled from the player's own client UI; the server
// must never default a reconnecting player to Trust (the old reconnectAgent set StateMaskTrust on
// reconnect, which is the bug this guards against). p2, still connected in the same full room,
// observes p1's reconnected state via the agentStateChangeNotified broadcast: the drop first
// marks p1 offline (Online cleared), then the reconnect must report it online with Trust clear.
//
// The declaring client is the second half of that guard. The flag is declared while the connection
// is up, so the drop has to withdraw it: p1 goes in managed, drops, and comes back, and it must not
// re-declare the stale Trust its agent mirrored from the earlier report. A client-side echo of the
// stale flag would re-grant Trust on the server -- the same outcome the server-side regression
// above produces, which is why both halves are latched here.
void tst_QMdmmNetworking::reconnectDoesNotAutoTrust()
{
    // The loopback waits in this case each cover a step with a server in the same process; the
    // whole case takes about 0.7 s here in full, so each wait below costs a fraction of that. A
    // runner publishes one line for the whole suite and no per-case time -- in run 50876917976 that
    // line reads 49.40 s (windows-latest Release) to 56.08 s (macos-latest Release) -- so the
    // bounds below are estimates, several times anything the local wait costs.

    // p1's loopback connect and its seat in the full room.
    constexpr int p1SignsInWithinMs = 5000;
    // p2's loopback connect, filling the room.
    constexpr int p2JoinsTheRoomWithinMs = 5000;
    // p1's managed declaration reaching p2 and p1's own agent.
    constexpr int managedDeclarationArrivesWithinMs = 5000;
    // The dropped client reconnecting on its own after the abort.
    constexpr int reconnectSucceedsWithinMs = 10000;
    // p2 seeing the reconnected player online again with Trust clear.
    constexpr int onlineWithoutTrustArrivesWithinMs = 5000;
    // The declaring client's own flag clearing from the snapshot the reconnect resends.
    constexpr int managedFlagClearsWithinMs = 5000;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16363);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(60); // bots stay silent without timing out during the test

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16363"_s;

    auto *p1 = new Client(ClientConfiguration(), &server);
    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p1->objectName()) != nullptr, p1SignsInWithinMs);

    auto *p2 = new Client(ClientConfiguration(), &server);
    QVERIFY(p2->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p2->room() != nullptr && p2->room()->player(p1->objectName()) != nullptr, p2JoinsTheRoomWithinMs);

    // The flag has to really be on the server before the drop, otherwise the reconnect would not
    // have anything stale to withdraw and the guard below would pass for the wrong reason.
    bool p2SawManaged = false;
    connect(p2->agent(), &Agent::agentStateChangeNotified, &server, [&p2SawManaged, p1](const QString &playerName, const Data::AgentState &state) {
        if (playerName == p1->objectName() && state.testFlag(Data::StateMaskTrust))
            p2SawManaged = true;
    });
    p1->agent()->setManaged(true);
    QTRY_VERIFY_WITH_TIMEOUT(p2SawManaged, managedDeclarationArrivesWithinMs);
    // The declaring client's own agent is a mirror of the server's report too, so the flag lands
    // here only once that report comes back -- and it has to land before the drop below.
    QTRY_VERIFY_WITH_TIMEOUT(p1->agent()->managed(), managedDeclarationArrivesWithinMs);

    // p2 observes p1's state broadcasts. The drop reports p1 offline (Online cleared); only the
    // reconnect broadcasts p1 online again, and it must do so with Trust still clear. If the old
    // auto-Trust behavior regressed, no broadcast would ever carry Online-without-Trust and this
    // flag stays false, failing the assertion below.
    bool p1OnlineNotTrusted = false;
    connect(p2->agent(), &Agent::agentStateChangeNotified, &server, [&p1OnlineNotTrusted, p1](const QString &playerName, const Data::AgentState &state) {
        if (playerName == p1->objectName() && state.testFlag(Data::StateMaskOnline) && !state.testFlag(Data::StateMaskTrust))
            p1OnlineNotTrusted = true;
    });

    // The stale-Trust latch: once p1 is seen offline, any later broadcast carrying Trust means the
    // flag came back -- either from the server's own reconnect path or from the client declaring
    // the value it still held locally. Both are D-021 violations and both land here.
    bool p1Dropped = false;
    bool p1TrustedAfterDrop = false;
    connect(p2->agent(), &Agent::agentStateChangeNotified, &server, [&p1Dropped, &p1TrustedAfterDrop, p1](const QString &playerName, const Data::AgentState &state) {
        if (playerName != p1->objectName())
            return;

        if (!state.testFlag(Data::StateMaskOnline))
            p1Dropped = true;
        else if (p1Dropped && state.testFlag(Data::StateMaskTrust))
            p1TrustedAfterDrop = true;
    });

    QTcpSocket *p1Sock = p1->findChild<QTcpSocket *>();
    QVERIFY(p1Sock != nullptr);

    bool reconnected = false;
    connect(p1, &Client::socketReconnectSucceeded, &server, [&reconnected]() { reconnected = true; });
    p1Sock->abort();

    QTRY_VERIFY_WITH_TIMEOUT(reconnected, reconnectSucceedsWithinMs);
    QTRY_VERIFY_WITH_TIMEOUT(p1OnlineNotTrusted, onlineWithoutTrustArrivesWithinMs);

    // The declaring client itself takes the server's word on the way back in: the snapshot the
    // reconnect resends clears the flag its agent mirrored from the earlier report, and it is the
    // snapshot -- not the client's own memory -- that settles it, without the client declaring the
    // cleared state back. Asserting the local flag after the broadcast above also pins the order:
    // the state the client holds is the one the server reported.
    QTRY_VERIFY_WITH_TIMEOUT(!p1->agent()->managed(), managedFlagClearsWithinMs);
    QVERIFY(!p1TrustedAfterDrop);
}

// The signal the reconnection was added for fires on every completed handshake, the first one
// included: socketReconnectSucceeded is what tells the upper layer the client has signed in and
// the connection is really up, and a first connection signs in the same way a reconnection does.
// The counter below is read three times: once right after connectToHost() returned, where the
// first sign-in has to have produced one emission -- the gate that used to hold the emission to
// reconnectInProgress turned this reading into zero -- and once after the socket was aborted, where
// the client's own retry chain brings a second one.
void tst_QMdmmNetworking::client_reportsEveryHandshakeAsASignedInConnection()
{
    // The loopback waits in this case each cover a step with a server in the same process; the
    // whole case takes about 0.7 s here in full, so each wait below costs a fraction of that. A
    // runner publishes one line for the whole suite and no per-case time -- in run 50876917976 that
    // line reads 49.40 s (windows-latest Release) to 56.08 s (macos-latest Release) -- so the
    // bounds below are estimates, several times anything the local wait costs.

    // The first handshake completing on p1's loopback connection.
    constexpr int firstSignInWithinMs = 5000;
    // p1's seat showing in the room the first sign-in joined.
    constexpr int joinsTheRoomWithinMs = 5000;
    // The dropped client reconnecting on its own and signing in again.
    constexpr int reconnectSucceedsWithinMs = 10000;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16409);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(60);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16409"_s;

    auto *p1 = new Client(ClientConfiguration(), &server);
    int signedIn = 0;
    connect(p1, &Client::socketReconnectSucceeded, p1, [&signedIn]() { ++signedIn; });

    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(signedIn == 1, firstSignInWithinMs);
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p1->objectName()) != nullptr, joinsTheRoomWithinMs);
    QCOMPARE(signedIn, 1);

    QTcpSocket *p1Sock = p1->findChild<QTcpSocket *>();
    QVERIFY(p1Sock != nullptr);
    p1Sock->abort();

    QTRY_VERIFY_WITH_TIMEOUT(signedIn == 2, reconnectSucceedsWithinMs);
    QCOMPARE(signedIn, 2);
}

// addAgent with a locally-owned agent (no ServerConnectionP child) registers a socket-less
// "local" agent (operation side = GUI / Bot): it joins the room and is reachable through
// agent(), without creating any wire plumbing. A local agent has no socket, so there is
// nothing to disconnect.
void tst_QMdmmNetworking::addAgent_registersLocalAgent()
{
    LogicConfiguration conf = LogicConfiguration::defaults();

    LogicRunner runner(conf, 3);

    Agent *local = new Agent(u"p1"_s, &runner);
    local->setScreenName(u"screen1"_s);
    local->setState(Data::StateOnline);

    QCOMPARE(runner.addAgent(local), local);
    QCOMPARE(runner.agent(u"p1"_s), local);

    // The const overload is the one a caller holding only a const reference reaches, and ServerP
    // looks agents up on a non-const runner -- so nothing exercises it unless it is asked here.
    // Both overloads have to answer the same way, for a name that is there and for one that is not.
    const LogicRunner &constRunner = runner;
    QCOMPARE(constRunner.agent(u"p1"_s), local);
    QVERIFY(constRunner.agent(u"nobody"_s) == nullptr);

    QVERIFY(local->state().testFlag(Data::StateMaskOnline));
    QVERIFY(!runner.full()); // playerNumPerRoom = 3, only one agent added
}

// The client pre-creates its own Agent on construction (symmetric to the server side where
// the operation side creates the agent and hands it to LogicRunner), so the operation side
// always has an Agent to drive even before any network connection. agent() exposes it, keyed
// by the client's own objectName.
void tst_QMdmmNetworking::client_exposesSelfAgent()
{
    Client client(ClientConfiguration {});
    QVERIFY(client.agent() != nullptr);
    QCOMPARE(client.agent()->objectName(), client.objectName());

    // The const overload is the one a caller holding only a const reference reaches. Both callers
    // reach the client through a non-const handle -- Bot::client() has a const overload but the
    // style handlers run on a non-const Bot, and the GUI bridge holds Client * -- so nothing
    // exercises it unless it is asked here. Both overloads read the same stable handle and have to
    // answer with the same pointer.
    const Client &constClient = client;
    QVERIFY(constClient.agent() != nullptr);
    QCOMPARE(constClient.agent(), client.agent());
}

// A local (socket-less) agent plays through the async reply contract: its operation side (here
// the test itself) answers each xxxRequested signal asynchronously via singleShot(0), never
// synchronously. This is the end-to-end check that a local agent -- no ServerConnectionP, no
// socket -- can actually participate (receive a request, reply async, observe the result), not
// merely be registered. The request/reply round-trip only completes because the reply is
// deferred to the event loop, which is the contract's whole point.
void tst_QMdmmNetworking::localAgent_asyncReplyContract()
{
    // The wait covers the deferred RPS replies making the round trip through the logic side and
    // the result coming back; the whole case takes about 0.05 s here in full. A runner publishes
    // one line for the whole suite and no per-case time -- in run 50876917976 that line reads
    // 49.40 s (windows-latest Release) to 56.08 s (macos-latest Release) -- so the bound is an
    // estimate, several times anything the local wait costs.
    constexpr int rpsResultArrivesWithinMs = 5000;

    LogicConfiguration conf = LogicConfiguration::defaults();

    LogicRunner runner(conf, 2);

    Agent *p1 = new Agent(u"p1"_s, &runner);
    p1->setState(Data::StateOnline);
    Agent *p2 = new Agent(u"p2"_s, &runner);
    p2->setState(Data::StateOnlineBot);

    int rpsRequests = 0;
    int rpsResults = 0;

    auto wireAsyncRpsReply = [&](Agent *agent) {
        QObject::connect(agent, &Agent::rockPaperScissorsRequested, &runner, [agent, &rpsRequests]() {
            ++rpsRequests;
            QTimer::singleShot(0, agent, [agent]() { agent->rockPaperScissors(Data::Rock); });
        });
    };
    wireAsyncRpsReply(p1);
    wireAsyncRpsReply(p2);

    // The RPS result notification is the observable proof that the async reply round-tripped
    // back through the logic side (Logic -> LogicRunnerP -> Agent::notifyRockPaperScissors).
    QObject::connect(p1, &Agent::rockPaperScissorsNotified, &runner, [&rpsResults](const QHash<QString, Data::RockPaperScissors> &) { ++rpsResults; });

    // Registering both agents fills the room and kicks off the game: gameStart + roundStart,
    // then Logic starts driving the first RPS request on its thread.
    QCOMPARE(runner.addAgent(p1), p1);
    QCOMPARE(runner.addAgent(p2), p2);
    QVERIFY(runner.full());

    // Both agents got asked and their async replies produced at least one RPS result. A
    // synchronous reply would never round-trip here; only the deferred singleShot(0) does.
    QTRY_VERIFY_WITH_TIMEOUT(rpsResults >= 1, rpsResultArrivesWithinMs);
    QVERIFY(rpsRequests >= 2);
}

// A client whose operation side gives up on a request (Agent::giveUpRequest) sends a null reply
// carrying the *correct* request id, and the server recognizes the null value as the give-up
// marker and applies its default reply -- so the logic keeps advancing instead of stalling or
// erroring out. Driven end-to-end over a real TCP connection: p1 (a bot) answers RPS normally,
// p2 (a "human") gives up, and p1 observing the RPS result is the proof that p2's default reply
// was applied. This is the D-020 regression test (the old code reset currentRequest before
// sending, so the give-up reply carried RequestInvalid and was dropped by the server).
void tst_QMdmmNetworking::client_giveUpTriggersServerDefaultReply()
{
    // The loopback waits in this case each cover a step with a server in the same process; the
    // whole case takes about 0.1 s here in full, so each wait below costs a fraction of that. A
    // runner publishes one line for the whole suite and no per-case time -- in run 50876917976 that
    // line reads 49.40 s (windows-latest Release) to 56.08 s (macos-latest Release) -- so the
    // bounds below are estimates, several times anything the local wait costs.

    // p1's loopback connect and its seat in the room that is not full yet.
    constexpr int p1SignsInWithinMs = 5000;
    // p2 filling the room and the opening RPS request reaching it.
    constexpr int giveUpRequestArrivesWithinMs = 5000;
    // p1 seeing the RPS result the server answered with its default reply.
    constexpr int rpsResultArrivesWithinMs = 10000;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16365);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(60); // the server's own request timer must not fire during the test

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16365"_s;

    // Wire both agents BEFORE connecting: the first RPS request fires as soon as the room fills
    // (p2 joins), and a signal connected after connectToHost would miss it.
    auto *p1 = new Client(ClientConfiguration(), &server);
    connect(p1->agent(), &Agent::rockPaperScissorsRequested, &server, [p1]() { QTimer::singleShot(0, p1->agent(), [p1]() { p1->agent()->rockPaperScissors(Data::Rock); }); });

    auto *p2 = new Client(ClientConfiguration(), &server);
    int p2GiveUps = 0;
    connect(p2->agent(), &Agent::rockPaperScissorsRequested, &server, [&p2GiveUps, p2]() {
        ++p2GiveUps;
        p2->agent()->giveUpRequest();
    });

    // The observable proof: p1 receives the RPS result -- which only happens if the server
    // applied p2's default reply (rather than dropping the give-up and stalling the logic).
    int rpsResults = 0;
    connect(p1->agent(), &Agent::rockPaperScissorsNotified, &server, [&rpsResults](const QHash<QString, Data::RockPaperScissors> &) { ++rpsResults; });

    // p1 joins first (room not full yet); p2 fills the room, kicking off the game + first RPS.
    QVERIFY(p1->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p1->objectName()) != nullptr, p1SignsInWithinMs);

    QVERIFY(p2->connectToHost(host, Data::StateOnline));

    QTRY_VERIFY_WITH_TIMEOUT(p2GiveUps >= 1, giveUpRequestArrivesWithinMs);
    QTRY_VERIFY_WITH_TIMEOUT(rpsResults >= 1, rpsResultArrivesWithinMs);
}

// A client yields the action-order contest by replying with a 0 sentinel -- the "yield" marker:
// accept whatever order is assigned and stop competing. Yielding is an explicit reply carrying
// semantics, distinct from giveUpRequest()'s null give-up (which makes the server answer with
// its default reply). The 0 sentinel must round-trip the wire (ClientP encodes it into the JSON
// array, ServerConnectionP decodes it back) and reach the core Logic, which counts the yield and
// hands the leftover order to the yielder. In a 3-player room p1/p2 win the RPS (Rock beats p3's
// Scissors) and enter the action-order negotiation; p1 yields while p2 strives for order 1. p2
// reaching the action phase is the proof that p1's yield was applied -- if the 0 sentinel had not
// round-tripped, the logic would stall in the action-order phase waiting for p1's selection.
void tst_QMdmmNetworking::client_actionOrderYieldAcceptsAssignment()
{
    // The loopback waits in this case each cover a step with a server in the same process; the
    // whole case takes about 0.2 s here in full, so each wait below costs a fraction of that. A
    // runner publishes one line for the whole suite and no per-case time -- in run 50876917976 that
    // line reads 49.40 s (windows-latest Release) to 56.08 s (macos-latest Release) -- so the
    // bounds below are estimates, several times anything the local wait costs.

    // p1's loopback connect and its seat in room 1.
    constexpr int p1SignsInWithinMs = 5000;
    // p2's loopback connect, seated in the room with p1.
    constexpr int p2JoinsTheRoomWithinMs = 5000;
    // p3's loopback connect, filling the room and starting the game.
    constexpr int p3JoinsTheRoomWithinMs = 5000;
    // p1 receiving the action-order request it yields on.
    constexpr int p1ActionOrderRequestArrivesWithinMs = 5000;
    // p2 reaching the action phase after the yield.
    constexpr int p2ActionRequestArrivesWithinMs = 10000;
    // p1, assigned the leftover order, reaching the action phase too.
    constexpr int p1ActionRequestArrivesWithinMs = 10000;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(3);
    serverConf.setTcpPort(16361);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(60); // the server's request timer must not fire during the test

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16361"_s;

    // Wire the replies before connecting: the first RPS request fires as soon as the room fills
    // (p3 joins), and a signal connected after connectToHost would miss it. p1 and p2 play Rock,
    // p3 plays Scissors, so Rock beats Scissors and the RPS winners are [p1, p2] -- two winners
    // enter the action-order negotiation (a single winner would just take every order without it).
    auto *p1 = new Client(ClientConfiguration(), &server);
    connect(p1->agent(), &Agent::rockPaperScissorsRequested, &server, [p1]() { p1->agent()->rockPaperScissors(Data::Rock); });
    auto *p2 = new Client(ClientConfiguration(), &server);
    connect(p2->agent(), &Agent::rockPaperScissorsRequested, &server, [p2]() { p2->agent()->rockPaperScissors(Data::Rock); });
    auto *p3 = new Client(ClientConfiguration(), &server);
    connect(p3->agent(), &Agent::rockPaperScissorsRequested, &server, [p3]() { p3->agent()->rockPaperScissors(Data::Scissors); });

    // p1 yields its action-order selection (0 sentinel); p2 strives for order 1.
    int p1ActionOrderRequests = 0;
    connect(p1->agent(), &Agent::actionOrderRequested, &server, [p1, &p1ActionOrderRequests](const QList<int> &, int, int) {
        ++p1ActionOrderRequests;
        p1->agent()->actionOrder({0});
    });
    connect(p2->agent(), &Agent::actionOrderRequested, &server, [p2](const QList<int> &, int, int) { p2->agent()->actionOrder({1}); });

    // p2 (order 1) acts first, then p1 (assigned the leftover order 2); both reply DoNothing to
    // keep the turn moving. p2 reaching the action phase is the proof p1's yield took effect.
    int p2ActionRequests = 0;
    int p1ActionRequests = 0;
    connect(p2->agent(), &Agent::actionRequested, &server, [p2, &p2ActionRequests](int) {
        ++p2ActionRequests;
        p2->agent()->action(Data::DoNothing, {}, 0);
    });
    connect(p1->agent(), &Agent::actionRequested, &server, [p1, &p1ActionRequests](int) {
        ++p1ActionRequests;
        p1->agent()->action(Data::DoNothing, {}, 0);
    });

    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p1->objectName()) != nullptr, p1SignsInWithinMs);
    QVERIFY(p2->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p2->room() != nullptr && p2->room()->player(p1->objectName()) != nullptr, p2JoinsTheRoomWithinMs);
    QVERIFY(p3->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p3->room() != nullptr && p3->room()->player(p1->objectName()) != nullptr, p3JoinsTheRoomWithinMs);

    // p1 entered the action-order negotiation and yielded.
    QTRY_VERIFY_WITH_TIMEOUT(p1ActionOrderRequests >= 1, p1ActionOrderRequestArrivesWithinMs);

    // The game advanced past the action-order phase into the action phase for both winners.
    QTRY_VERIFY_WITH_TIMEOUT(p2ActionRequests >= 1, p2ActionRequestArrivesWithinMs);
    QTRY_VERIFY_WITH_TIMEOUT(p1ActionRequests >= 1, p1ActionRequestArrivesWithinMs);
}

// A player's state change (online -> offline on a drop) is broadcast to every client, and the
// receiving client must route it out through its selfAgent's agentStateChangeNotified signal --
// not just silently setState the mirror agent. This is the regression test for the D-019
// clarification ("agent state must be routed over"): without the selfAgent->notifyAgentStateChange
// call, the change updates the mirror agent's data but never reaches the operation side (GUI).
void tst_QMdmmNetworking::client_routesAgentStateChangeToSelfAgent()
{
    // The loopback waits in this case each cover a step with a server in the same process; the
    // whole case takes about 0.2 s here in full, so each wait below costs a fraction of that. A
    // runner publishes one line for the whole suite and no per-case time -- in run 50876917976 that
    // line reads 49.40 s (windows-latest Release) to 56.08 s (macos-latest Release) -- so the
    // bounds below are estimates, several times anything the local wait costs.

    // p1's loopback connect and its seat in the not-full room.
    constexpr int p1SignsInWithinMs = 5000;
    // p2's loopback connect and its seat in the room with p1.
    constexpr int p2JoinsTheRoomWithinMs = 5000;
    // The server noticing the aborted socket and telling p1 whose state changed.
    constexpr int stateRoutedWithinMs = 5000;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(3); // not full: p2's drop marks it offline then removes it
    serverConf.setTcpPort(16364);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(60);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16364"_s;

    auto *p1 = new Client(ClientConfiguration(), &server);
    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p1->objectName()) != nullptr, p1SignsInWithinMs);

    auto *p2 = new Client(ClientConfiguration(), &server);
    QVERIFY(p2->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p2->room() != nullptr && p2->room()->player(p1->objectName()) != nullptr, p2JoinsTheRoomWithinMs);

    // p2's mirror agent exists in p1's view.
    QVERIFY(p1->room()->player(p2->objectName()) != nullptr);

    // Wire the observation BEFORE dropping p2: its state change (online -> offline) is broadcast
    // to p1, whose selfAgent must route it out via agentStateChangeNotified.
    bool stateRouted = false;
    connect(p1->agent(), &Agent::agentStateChangeNotified, &server, [&stateRouted, p2](const QString &playerName, const Data::AgentState &state) {
        if (playerName == p2->objectName() && !state.testFlag(Data::StateMaskOnline))
            stateRouted = true;
    });

    QTcpSocket *p2Sock = p2->findChild<QTcpSocket *>();
    QVERIFY(p2Sock != nullptr);
    p2Sock->abort();

    QTRY_VERIFY_WITH_TIMEOUT(stateRouted, stateRoutedWithinMs);
}

// The one channel the operation side reads agent states on: Client::agentStateChanged reports every
// agent this client knows about, and the source of a change is the agent state report the server
// owns and sends -- another player's declaration included, and this client's own declaration
// coming back to it. A mirror is followed only from the moment it is registered: the state it is
// registered with is playerAddNotified's to carry, and the registration itself is not a change of
// state.
void tst_QMdmmNetworking::client_reportsAgentStatesThroughOneSignal()
{
    // The loopback waits in this case each cover a step with a server in the same process; the
    // whole case takes about 0.2 s here in full, so each wait below costs a fraction of that. A
    // runner publishes one line for the whole suite and no per-case time -- in run 50876917976 that
    // line reads 49.40 s (windows-latest Release) to 56.08 s (macos-latest Release) -- so the
    // bounds below are estimates, several times anything the local wait costs.

    // p1's loopback connect and its seat in the not-full room.
    constexpr int p1SignsInWithinMs = 5000;
    // The sign-in confirm landing back at p1 and being reported on its own signal.
    constexpr int ownStateReportArrivesWithinMs = 5000;
    // p2's loopback connect and the end of p1's own processing of p2 joining.
    constexpr int p2AddedWithinMs = 5000;
    // p2's sign-in confirm landing back at p2 and being reported on its own signal.
    constexpr int p2OwnReportsWithinMs = 5000;
    // p1's managed declaration coming back from the server as a change of p1's own state.
    constexpr int ownDeclarationReportedWithinMs = 5000;
    // p2's managed declaration reaching p1 as a change of p2's state.
    constexpr int declaredStateReportedWithinMs = 5000;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(3); // not full: nothing but the declarations below moves a state
    serverConf.setTcpPort(16370);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(60); // bots stay silent without timing out during the test

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16370"_s;

    auto *p1 = new Client(ClientConfiguration(), &server);

    // Counted per player, and armed before the connection: the sign-in confirm for ourselves is one
    // of the reports this signal has to carry, and it can land before connectToHost() returns. The
    // untrusted half is kept apart because it is what an announcement of a mirror's initial
    // (untrusted) state would land in.
    QHash<QString, int> reported;
    QHash<QString, int> reportedUntrusted;
    connect(p1, &Client::agentStateChanged, &server, [&reported, &reportedUntrusted](const QString &playerName, const Data::AgentState &agentState) {
        ++reported[playerName];
        if (!agentState.testFlag(Data::StateMaskTrust))
            ++reportedUntrusted[playerName];
    });

    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p1->objectName()) != nullptr, p1SignsInWithinMs);

    // The state we signed in with comes back to us, and it arrives here -- not only in the room's
    // own view of ourselves.
    QTRY_VERIFY_WITH_TIMEOUT(reported.value(p1->objectName()) >= 1, ownStateReportArrivesWithinMs);
    QCOMPARE(reportedUntrusted.value(p1->objectName()), 1);

    auto *p2 = new Client(ClientConfiguration(), &server);

    // The end of this client's own processing of p2 joining, rather than the mirror appearing in the
    // room: the room's player is added before the mirror is registered, and everything this client
    // reports out has been reported by the time the notify comes through.
    bool p2Added = false;
    connect(p1->agent(), &Agent::playerAddNotified, &server, [&p2Added, p2](const QString &playerName) {
        if (playerName == p2->objectName())
            p2Added = true;
    });

    // p2's own sign-in confirm has to have landed before it declares anything, and that is a
    // separate wait from the one above: what a client declares is the state it holds for itself,
    // which is the one it was born with until the server's word arrives. A confirm that lands
    // afterwards puts the state it carries back, replacing what the agent mirrors. Waiting here is
    // what puts the two declarations in the order the operation side has them in a real game, where
    // the flag is flipped from a room that is already up.
    int p2sOwnReports = 0;
    connect(p2, &Client::agentStateChanged, &server, [&p2sOwnReports, p2](const QString &playerName, const Data::AgentState &) {
        if (playerName == p2->objectName())
            ++p2sOwnReports;
    });

    QVERIFY(p2->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p2Added, p2AddedWithinMs);
    QTRY_VERIFY_WITH_TIMEOUT(p2sOwnReports >= 1, p2OwnReportsWithinMs);

    // Joining is not a state change: the mirror's initial state travels with the notify above, and
    // arming the report only after the registration is what keeps it from being announced twice.
    QCOMPARE(reported.value(p2->objectName()), 0);

    // Declaring goes to the server first: setManaged only puts the declaration on the wire, so
    // what is reported here is the server's report of p1's own state coming back to it, not
    // something made before the event loop runs.
    const int beforeFlip = reported.value(p1->objectName());
    p1->agent()->setManaged(true);
    QVERIFY(!p1->agent()->managed());
    QTRY_COMPARE_WITH_TIMEOUT(reported.value(p1->objectName()), beforeFlip + 1, ownDeclarationReportedWithinMs);
    QCOMPARE(reportedUntrusted.value(p1->objectName()), 1);

    // The other half is the server's own word: p2 declares, the server applies the flag and
    // broadcasts it, and the receiving client reports it as a change of p2's state.
    p2->agent()->setManaged(true);
    QTRY_COMPARE_WITH_TIMEOUT(reported.value(p2->objectName()) - reportedUntrusted.value(p2->objectName()), 1, declaredStateReportedWithinMs);
    QCOMPARE(reportedUntrusted.value(p2->objectName()), 0);
}

// The configuration is broadcast when a player joins a room, and the receiving client must route it
// out through its selfAgent's configurationNotified signal -- filling the mirror room's
// configuration alone only reaches whatever reads the room model directly. The operation side (GUI,
// Bot) learns that the rules are in place from that signal, exactly like it learns about a player
// joining or leaving.
//
// The payload is a pair, and both halves are read off the mirror afterwards: the rules and the
// session settings beside them. Every value below differs from the default the receiver would fall
// back to if it read the payload wrongly, which is what makes the readings say "these are the values
// the server holds" rather than "these are the values nobody set".
void tst_QMdmmNetworking::client_routesLogicConfigurationToSelfAgent()
{
    // The loopback wait in this case covers p1's connect and the configuration broadcast that
    // follows it, with the server in the same process; the whole case takes about 0.05 s here in
    // full. A runner publishes one line for the whole suite and no per-case time -- in run
    // 50876917976 that line reads 49.40 s (windows-latest Release) to 56.08 s (macos-latest
    // Release) -- so the bound is an estimate, several times anything the local wait costs.
    constexpr int configBroadcastArrivesWithinMs = 5000;

    LogicConfiguration conf = LogicConfiguration::defaults();
    conf.setInitialMaxHp(7);
    conf.setMaximumMaxHp(9);
    conf.setEnableLetMove(false);

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2); // not full: nothing else is broadcast
    serverConf.setTcpPort(16379);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(60);
    serverConf.setSignInTimeout(8);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    auto *p1 = new Client(ClientConfiguration(), &server);

    // The broadcast can land before connectToHost() returns, so the observation is armed first.
    int configRouted = 0;
    connect(p1->agent(), &Agent::configurationNotified, &server, [&configRouted]() { ++configRouted; });

    QVERIFY(p1->connectToHost(u"qmdmm://localhost:16379"_s, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(configRouted >= 1, configBroadcastArrivesWithinMs);

    // What the signal announces has to be readable: it carries no payload, so the configuration the
    // server sent is the one the mirror room now holds, field for field.
    QCOMPARE(p1->room()->logicConfiguration().initialMaxHp(), conf.initialMaxHp());
    QCOMPARE(p1->room()->logicConfiguration().maximumMaxHp(), conf.maximumMaxHp());
    QCOMPARE(p1->room()->logicConfiguration().enableLetMove(), conf.enableLetMove());
    QCOMPARE(p1->room()->sessionConfiguration().requestTimeout(), serverConf.requestTimeout());
    QCOMPARE(p1->room()->sessionConfiguration().signInTimeout(), serverConf.signInTimeout());
    QCOMPARE(p1->room()->sessionConfiguration().playerNumPerRoom(), serverConf.playerNumPerRoom());
}

// The runtime managed toggle (D-021): the operation side flips the client's own agent with
// Agent::setManaged, the client declares the state it holds on the wire, and the server -- which
// owns the agent state -- applies the whole of it and reports the change to every player in the
// room, the declaring client among them. A second player in the same room observes the
// declaration, which is what makes this a synchronized flag rather than a client-local one.
// Withdrawing it is part of the contract too: the managed state is a toggle, not a one-way grant.
// The declaring client's own agent is a mirror too: the declaration goes out only, and the flag
// lands on p1's agent when the server's report comes back (covered separately by
// client_appliesABroadcastAboutItsOwnAgent).
void tst_QMdmmNetworking::client_declaresManagedStateToServer()
{
    // The loopback waits in this case each cover a step with a server in the same process; the
    // whole case takes about 0.7 s here in full (most of that the fixed wait after both
    // declarations), so each wait below costs a fraction of that. A runner publishes one line for
    // the whole suite and no per-case time -- in run 50876917976 that line reads 49.40 s
    // (windows-latest Release) to 56.08 s (macos-latest Release) -- so the bounds below are
    // estimates, several times anything the local wait costs.

    // p1's loopback connect and its seat in the room.
    constexpr int p1SignsInWithinMs = 5000;
    // p2's loopback connect and its seat in the room with p1.
    constexpr int p2JoinsTheRoomWithinMs = 5000;
    // p1's managed declaration reaching p2 and p1's own agent.
    constexpr int managedDeclarationArrivesWithinMs = 5000;
    // p1's withdrawal reaching p2 and p1's own agent.
    constexpr int withdrawalArrivesWithinMs = 5000;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16378);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(60); // bots stay silent without timing out during the test

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16378"_s;

    auto *p1 = new Client(ClientConfiguration(), &server);
    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p1->objectName()) != nullptr, p1SignsInWithinMs);

    auto *p2 = new Client(ClientConfiguration(), &server);
    QVERIFY(p2->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p2->room() != nullptr && p2->room()->player(p1->objectName()) != nullptr, p2JoinsTheRoomWithinMs);

    // The sign-in carried Online without Trust, so nothing is managed before the toggle.
    QVERIFY(p1->agent()->state().testFlag(Data::StateMaskOnline));
    QVERIFY2(!p1->agent()->managed(), qPrintable(u"p1's agent state is 0x%1 before anything declared it managed"_s.arg(static_cast<int>(p1->agent()->state()), 0, 16)));

    bool p2SawManaged = false;
    connect(p2->agent(), &Agent::agentStateChangeNotified, &server, [&p2SawManaged, p1](const QString &playerName, const Data::AgentState &state) {
        if (playerName == p1->objectName() && state.testFlag(Data::StateMaskTrust))
            p2SawManaged = true;
    });

    // What each client's operation side is handed on the one signal it reads agent states on: a
    // declaration reaches every client in the room once, the declaring client included.
    int p1ReportsOfP1 = 0;
    int p2ReportsOfP1 = 0;
    connect(p1, &Client::agentStateChanged, &server, [&p1ReportsOfP1, p1](const QString &playerName, const Data::AgentState &) {
        if (playerName == p1->objectName())
            ++p1ReportsOfP1;
    });
    connect(p2, &Client::agentStateChanged, &server, [&p2ReportsOfP1, p1](const QString &playerName, const Data::AgentState &) {
        if (playerName == p1->objectName())
            ++p2ReportsOfP1;
    });

    // What the server does with the declaration: it reports the change to every seat in the room,
    // the player that made it included (see LogicRunnerP::agentStateChanged), so every server-side
    // agent is handed the report about p1 -- p1's own agent among them. The readings below are
    // taken where that reporting happens, the server's own agents: the parent test is what keeps
    // these the server's agents rather than the clients' own, which are children of the Clients
    // above them.
    QList<Agent *> agentsOnTheServer;
    for (Agent *agent : server.findChildren<Agent *>()) {
        if (qobject_cast<LogicRunner *>(agent->parent()) != nullptr)
            agentsOnTheServer.append(agent);
    }

    Agent *p1OnTheServer = nullptr;
    for (Agent *agent : agentsOnTheServer) {
        if (agent->objectName() == p1->objectName())
            p1OnTheServer = agent;
    }
    QVERIFY(p1OnTheServer != nullptr);
    QVERIFY(p1OnTheServer != p1->agent());

    QHash<Agent *, int> toldAboutP1;
    for (Agent *agent : agentsOnTheServer) {
        toldAboutP1.insert(agent, 0);
        connect(agent, &Agent::agentStateChangeNotified, &server, [&toldAboutP1, agent, p1](const QString &playerName, const Data::AgentState &) {
            if (playerName == p1->objectName())
                ++toldAboutP1[agent];
        });
    }

    // Declaring is not waiting: setManaged puts the declaration on the wire and leaves the agent's
    // own state alone, so the client still holds the state the server last reported here. The flag
    // lands on p1's own agent when the server's report comes back.
    p1->agent()->setManaged(true);
    QVERIFY(!p1->agent()->managed());

    QTRY_VERIFY_WITH_TIMEOUT(p1->agent()->managed(), managedDeclarationArrivesWithinMs);
    QTRY_VERIFY_WITH_TIMEOUT(p2SawManaged, managedDeclarationArrivesWithinMs);
    QTRY_COMPARE_WITH_TIMEOUT(p1ReportsOfP1, 1, managedDeclarationArrivesWithinMs);
    QTRY_COMPARE_WITH_TIMEOUT(p2ReportsOfP1, 1, managedDeclarationArrivesWithinMs);

    // The flag is the only thing that moved: the player is still online, and p2's own state is not
    // touched -- a declaration is about the declaring player only.
    QVERIFY(p1->agent()->managed());
    QVERIFY(p1->agent()->state().testFlag(Data::StateMaskOnline));
    QVERIFY2(!p2->agent()->managed(),
             qPrintable(u"p2's agent state is 0x%1; a declaration is about the declaring player only"_s.arg(static_cast<int>(p2->agent()->state()), 0, 16)));

    bool p2SawUnmanaged = false;
    connect(p2->agent(), &Agent::agentStateChangeNotified, &server, [&p2SawUnmanaged, p1](const QString &playerName, const Data::AgentState &state) {
        if (playerName == p1->objectName() && !state.testFlag(Data::StateMaskTrust))
            p2SawUnmanaged = true;
    });

    // The withdrawal is declared the same way: the flag stays as the server last reported it until
    // the report of the withdrawal comes back.
    p1->agent()->setManaged(false);
    QVERIFY(p1->agent()->managed());

    QTRY_VERIFY_WITH_TIMEOUT(!p1->agent()->managed(), withdrawalArrivesWithinMs);
    QTRY_VERIFY_WITH_TIMEOUT(p2SawUnmanaged, withdrawalArrivesWithinMs);
    QTRY_COMPARE_WITH_TIMEOUT(p1ReportsOfP1, 2, withdrawalArrivesWithinMs);
    QTRY_COMPARE_WITH_TIMEOUT(p2ReportsOfP1, 2, withdrawalArrivesWithinMs);

    // Both declarations have gone through by now. Every server-side agent -- p1's own included --
    // was told about each one exactly once, and nothing followed: a repeated report would have
    // shown up as a count past two.
    QTest::qWait(500);
    const int p1ToldAboutItself = toldAboutP1.value(p1OnTheServer);
    QVERIFY2(p1ToldAboutItself == 2, qPrintable(u"the server told p1's own agent about p1 %1 time(s); the two declarations should reach it once each"_s.arg(p1ToldAboutItself)));
    for (Agent *agent : agentsOnTheServer) {
        QVERIFY2(toldAboutP1.value(agent) == 2,
                 qPrintable(u"a server-side agent was told about p1 %1 time(s); the two declarations should reach every agent once each"_s.arg(toldAboutP1.value(agent))));
    }
    QVERIFY2(p1ReportsOfP1 == 2, qPrintable(u"p1's operation side was handed p1's state %1 time(s); the two declarations should reach it once each"_s.arg(p1ReportsOfP1)));
    QVERIFY2(p2ReportsOfP1 == 2, qPrintable(u"p2's operation side was handed p1's state %1 time(s); the two declarations should reach it once each"_s.arg(p2ReportsOfP1)));
    QVERIFY2(!p1->agent()->managed(), qPrintable(u"p1's agent state is 0x%1 after the withdrawal was declared"_s.arg(static_cast<int>(p1->agent()->state()), 0, 16)));
}

// A broadcast about this client's own agent is applied like any other: the agent is a mirror of
// the server's state, so the report moves its state and reaches the operation side on
// Client::agentStateChanged. Applying the report is not a declaration of its own -- the client
// writes nothing back at the peer, so the value cannot go back and forth on the wire. The case is
// driven over a bare peer that speaks the handshake and then sends just such a broadcast: what the
// client does with it is the reading.
void tst_QMdmmNetworking::client_appliesABroadcastAboutItsOwnAgent()
{
    // The loopback waits in this case each cover a step with a peer in the same process: the
    // client's connect and the peer's version broadcast, then the broadcast about this client's own
    // agent being applied and reported. The whole case takes about 0.4 s here in full (most of that
    // the fixed wait after the broadcast). A runner publishes one line for the whole suite and no
    // per-case time -- in run 50876917976 that line reads 49.40 s (windows-latest Release) to
    // 56.08 s (macos-latest Release) -- so the bounds are estimates, several times anything the
    // local wait costs.
    constexpr int versionBroadcastArrivesWithinMs = 5000;
    // The broadcast about this client's own agent landing on its agent and on the operation side.
    constexpr int ownStateReportAppliedWithinMs = 5000;

    QTcpServer rawServer;
    QVERIFY(rawServer.listen(QHostAddress::Any, 16389));

    QByteArray received;
    QTcpSocket *peer = nullptr;
    QObject::connect(&rawServer, &QTcpServer::newConnection, &rawServer, [&rawServer, &received, &peer]() {
        peer = rawServer.nextPendingConnection();
        QObject::connect(peer, &QTcpSocket::readyRead, peer, [&received, peer]() { received.append(peer->readAll()); });
        QJsonObject ob;
        ob.insert(u"versionNumber"_s, QMdmmCore::Global::version().toString());
        ob.insert(u"protocolVersion"_s, QMdmmCore::Protocol::version());
        peer->write(QMdmmCore::Packet(QMdmmCore::Protocol::NotifyVersion, ob).serialize().append('\n'));
        peer->flush();
    });

    auto *p1 = new Client(ClientConfiguration(), &rawServer);

    // Armed before the connection: a broadcast taken as a change would reach the operation side on
    // this signal, so the count is one of the readings below.
    int reported = 0;
    connect(p1, &Client::agentStateChanged, &rawServer, [&reported](const QString &, const Data::AgentState &) { ++reported; });

    QVERIFY(p1->connectToHost(u"qmdmm://localhost:16389"_s, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(received.contains('\n'), versionBroadcastArrivesWithinMs);
    QVERIFY(peer != nullptr);

    // How many times this client declared a state of its own on the connection. Nothing here should
    // make it declare at all: the sign-in carries the state it wants, and that is a NotifySignIn.
    const auto declarationsIn = [](const QByteArray &bytes) {
        int declarations = 0;
        for (const QByteArray &line : bytes.split('\n')) {
            if (line.isEmpty())
                continue;
            const Packet packet = Packet::fromJson(line);
            if (!packet.hasError() && packet.type() == Protocol::TypeNotify && packet.notifyId() == Protocol::NotifyStateChange)
                ++declarations;
        }
        return declarations;
    };
    QCOMPARE(declarationsIn(received), 0);

    // A broadcast about ourselves, carrying the flag as set. The peer is the server here and the
    // name is the one this client signed in with, so what arrives is the report the client would
    // get about its own state.
    QVERIFY2(!p1->agent()->managed(), qPrintable(u"our own agent state is 0x%1 before any broadcast about ourselves"_s.arg(static_cast<int>(p1->agent()->state()), 0, 16)));
    QJsonObject ob;
    ob.insert(u"playerName"_s, p1->objectName());
    ob.insert(u"agentState"_s, static_cast<int>(Data::StateOnlineTrust));
    peer->write(Packet(Protocol::NotifyAgentStateChanged, ob).serialize().append('\n'));
    peer->flush();

    // The report is applied like any other: the agent's state moves to what the server reported and
    // the operation side is told about it.
    QTRY_VERIFY_WITH_TIMEOUT(p1->agent()->managed(), ownStateReportAppliedWithinMs);
    QTRY_COMPARE_WITH_TIMEOUT(reported, 1, ownStateReportAppliedWithinMs);

    // Nothing goes back on the wire: applying a report is not a declaration, so the peer sees no
    // NotifyStateChange, the report is not repeated, and the connection stays up. Declaring the
    // value the state already holds is a no-op in the same way. The fixed wait is there for a
    // declaration that would come late; the counts after it are the reading.
    p1->agent()->setManaged(true);
    QTest::qWait(300);
    QCOMPARE(reported, 1);
    QCOMPARE(declarationsIn(received), 0);
    QVERIFY(p1->isConnected());
}

// A reply carrying a statically checkable invalid value -- here an out-of-range
// RockPaperScissors enum (99) -- must be rejected at the decode layer (D-030: decode-layer full
// defense): the server drops the connection instead of silently answering with the default reply.
// In a full room the drop marks the misbehaving player offline (its seat is preserved for a
// reconnect), so the other player observes the state change. The reply is written straight onto
// the client's raw TCP socket (the public Client API has no "send arbitrary reply" entry point).
void tst_QMdmmNetworking::server_disconnectsOnOutOfRangeReply()
{
    // The loopback waits in this case each cover a step with a server in the same process; the
    // whole case takes about 0.1 s here in full, so each wait below costs a fraction of that. A
    // runner publishes one line for the whole suite and no per-case time -- in run 50876917976 that
    // line reads 49.40 s (windows-latest Release) to 56.08 s (macos-latest Release) -- so the
    // bounds below are estimates, several times anything the local wait costs.

    // p1's loopback connect and its seat in the room.
    constexpr int p1SignsInWithinMs = 5000;
    // p2's out-of-range reply dropped and the state change reaching p1.
    constexpr int p2OfflineWithinMs = 5000;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2); // full with two players: game starts, drop preserves the seat
    serverConf.setTcpPort(16368);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(60);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16368"_s;

    // p1 plays as a bot and replies Rock automatically, keeping the RPS phase alive. p2 replies
    // with an out-of-range enum straight onto its raw socket once the RPS request arrives.
    auto *p1 = new Client(ClientConfiguration(), &server);
    connect(p1->agent(), &Agent::rockPaperScissorsRequested, &server, [p1]() { p1->agent()->rockPaperScissors(Data::Rock); });

    auto *p2 = new Client(ClientConfiguration(), &server);
    connect(p2->agent(), &Agent::rockPaperScissorsRequested, &server, [p2]() {
        QTcpSocket *sock = p2->findChild<QTcpSocket *>();
        if (sock != nullptr) {
            sock->write(QMdmmCore::Packet(QMdmmCore::Protocol::TypeReply, QMdmmCore::Protocol::RequestRockPaperScissors, QJsonValue(99)).serialize().append('\n'));
            sock->flush();
        }
    });

    // The observable proof: p2's drop marks it offline, broadcast to p1 as a state change.
    bool p2Offline = false;
    connect(p1->agent(), &Agent::agentStateChangeNotified, &server, [&p2Offline, p2](const QString &playerName, const Data::AgentState &state) {
        if (playerName == p2->objectName() && !state.testFlag(Data::StateMaskOnline))
            p2Offline = true;
    });

    QVERIFY(p1->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p1->objectName()) != nullptr, p1SignsInWithinMs);

    QVERIFY(p2->connectToHost(host, Data::StateOnline));

    QTRY_VERIFY_WITH_TIMEOUT(p2Offline, p2OfflineWithinMs);
}

// The action-order reply is oversized when it carries more entries than the selectionNum the
// server asked for. 12f03d7 added the arr.size() > selectionNum guard in decodeActionOrderReply
// (D-025 / D-030 decode-layer full defense): the server must drop the connection instead of
// handing the oversized order list to the core Logic. In a full 3-player room p1 and p2 win the
// RPS (Rock beats p3's Scissors) and each get one action-order selection; p1 answers with a
// 2-entry array (size 2 > selectionNum 1) straight onto its raw socket, and p3 observes p1 go
// offline (the seat is preserved in a full room, so p1 is marked offline rather than removed).
void tst_QMdmmNetworking::server_disconnectsOnOversizedActionOrderReply()
{
    // The loopback waits in this case each cover a step with a server in the same process; the
    // whole case takes about 0.2 s here in full, so each wait below costs a fraction of that. A
    // runner publishes one line for the whole suite and no per-case time -- in run 50876917976 that
    // line reads 49.40 s (windows-latest Release) to 56.08 s (macos-latest Release) -- so the
    // bounds below are estimates, several times anything the local wait costs.

    // p1's loopback connect and its seat in the room.
    constexpr int p1SignsInWithinMs = 5000;
    // p2's loopback connect and its seat in the room with p1.
    constexpr int p2JoinsTheRoomWithinMs = 5000;
    // p3's loopback connect, filling the room and starting the game.
    constexpr int p3JoinsTheRoomWithinMs = 5000;
    // The RPS round, p1's oversized answer dropped, and the state change reaching p3.
    constexpr int p1OfflineArrivesWithinMs = 5000;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(3);
    serverConf.setTcpPort(16374);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(60);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16374"_s;

    // Wire the replies before connecting: the first RPS request fires as soon as the room fills
    // (p3 joins). p1 and p2 play Rock, p3 plays Scissors, so the two Rock winners (p1, p2) enter
    // the action-order negotiation, each with one selection to make.
    auto *p1 = new Client(ClientConfiguration(), &server);
    connect(p1->agent(), &Agent::rockPaperScissorsRequested, &server, [p1]() { p1->agent()->rockPaperScissors(Data::Rock); });
    auto *p2 = new Client(ClientConfiguration(), &server);
    connect(p2->agent(), &Agent::rockPaperScissorsRequested, &server, [p2]() { p2->agent()->rockPaperScissors(Data::Rock); });
    auto *p3 = new Client(ClientConfiguration(), &server);
    connect(p3->agent(), &Agent::rockPaperScissorsRequested, &server, [p3]() { p3->agent()->rockPaperScissors(Data::Scissors); });

    // p1 answers its action-order request with an oversized 2-entry array (size 2 > selectionNum 1);
    // p2 answers normally so the negotiation does not stall while p1's misbehavior is observed.
    connect(p1->agent(), &Agent::actionOrderRequested, &server, [p1](const QList<int> &, int, int) {
        QTcpSocket *sock = p1->findChild<QTcpSocket *>();
        if (sock != nullptr) {
            QJsonArray oversized;
            oversized.append(1);
            oversized.append(2);
            sock->write(QMdmmCore::Packet(QMdmmCore::Protocol::TypeReply, QMdmmCore::Protocol::RequestActionOrder, QJsonValue(oversized)).serialize().append('\n'));
            sock->flush();
        }
    });
    connect(p2->agent(), &Agent::actionOrderRequested, &server, [p2](const QList<int> &, int, int) { p2->agent()->actionOrder({1}); });

    // p3 observes p1's drop (broadcast as a state change with the Online flag cleared).
    bool p1Offline = false;
    connect(p3->agent(), &Agent::agentStateChangeNotified, &server, [&p1Offline, p1](const QString &playerName, const Data::AgentState &state) {
        if (playerName == p1->objectName() && !state.testFlag(Data::StateMaskOnline))
            p1Offline = true;
    });

    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p1->objectName()) != nullptr, p1SignsInWithinMs);
    QVERIFY(p2->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p2->room() != nullptr && p2->room()->player(p1->objectName()) != nullptr, p2JoinsTheRoomWithinMs);
    QVERIFY(p3->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p3->room() != nullptr && p3->room()->player(p1->objectName()) != nullptr, p3JoinsTheRoomWithinMs);

    QTRY_VERIFY_WITH_TIMEOUT(p1Offline, p1OfflineArrivesWithinMs);
}

// The upgrade reply is oversized when it carries more items than the remainingTimes the server
// asked for. 12f03d7 added the arr.size() > remainingTimes guard in decodeUpgradeReply (D-025 /
// D-030 decode-layer full defense): the server must drop the connection instead of handing the
// oversized upgrade list to the core Logic. A 2-player room is driven to the upgrade phase by
// having p1 (Rock, always winning the RPS against p2's Scissors) buy a knife, walk to p2's city
// and slash it -- a single 1-damage slash kills the 1-HP p2 (initialMaxHp is set to 1 and punish
// HP is disabled), earning p1 one upgrade point. p1 then answers its upgrade request with a
// 2-item array (size 2 > remainingTimes 1) straight onto its raw socket, and p2 observes p1 go
// offline (the seat is preserved in a full room, so p1 is marked offline rather than removed).
void tst_QMdmmNetworking::server_disconnectsOnOversizedUpgradeReply()
{
    // The loopback waits in this case each cover a step with a server in the same process; the
    // whole case takes about 0.2 s here in full, so each wait below costs a fraction of that. A
    // runner publishes one line for the whole suite and no per-case time -- in run 50876917976 that
    // line reads 49.40 s (windows-latest Release) to 56.08 s (macos-latest Release) -- so the
    // bounds below are estimates, several times anything the local wait costs.

    // p1's loopback connect and its seat in the room.
    constexpr int p1SignsInWithinMs = 5000;
    // p2's loopback connect and its seat in the room with p1.
    constexpr int p2JoinsTheRoomWithinMs = 5000;
    // The rounds p1 plays to earn the upgrade point, its oversized answer dropped, and the state
    // change reaching p2.
    constexpr int p1OfflineArrivesWithinMs = 15000;

    LogicConfiguration conf = LogicConfiguration::defaults();
    conf.setInitialMaxHp(1); // a single 1-damage slash kills the 1-HP victim
    conf.setPunishHpModifier(0); // no city-slash self-punish, so p1 survives to earn the point

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16375);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(60);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16375"_s;

    // Wire the replies before connecting. p1 always wins the RPS (Rock beats p2's Scissors), so
    // p1 is the sole actor each cycle and can reach p2's city and kill it without p2 ever acting.
    auto *p1 = new Client(ClientConfiguration(), &server);
    connect(p1->agent(), &Agent::rockPaperScissorsRequested, &server, [p1]() { p1->agent()->rockPaperScissors(Data::Rock); });
    auto *p2 = new Client(ClientConfiguration(), &server);
    connect(p2->agent(), &Agent::rockPaperScissorsRequested, &server, [p2]() { p2->agent()->rockPaperScissors(Data::Scissors); });

    // p1's script: buy a knife, walk to p2's city, then slash it. Each action is preceded by a
    // fresh RPS win, so p1 acts once per cycle until p2 dies.
    int step = 0;
    connect(p1->agent(), &Agent::actionRequested, &server, [p1, p2, &step](int) {
        ++step;
        switch (step) {
        case 1:
            p1->agent()->action(Data::BuyKnife, {}, 0);
            break;
        case 2:
            p1->agent()->action(Data::Move, {}, Data::Village);
            break;
        case 3:
            p1->agent()->action(Data::Move, {}, p1->room()->player(p2->objectName())->place());
            break;
        case 4:
            p1->agent()->action(Data::Slash, p2->objectName(), 0);
            break;
        default:
            p1->agent()->action(Data::DoNothing, {}, 0);
            break;
        }
    });

    // Once p1 earns its upgrade point the server asks for p1's upgrade; p1 answers with an
    // oversized 2-item array (size 2 > remainingTimes 1) carrying valid upgrade items, so the
    // size guard -- not the item-range guard -- is the branch under test.
    connect(p1->agent(), &Agent::upgradeRequested, &server, [p1](int) {
        QTcpSocket *sock = p1->findChild<QTcpSocket *>();
        if (sock != nullptr) {
            QJsonArray oversized;
            oversized.append(static_cast<int>(Data::UpgradeKnife));
            oversized.append(static_cast<int>(Data::UpgradeHorse));
            sock->write(QMdmmCore::Packet(QMdmmCore::Protocol::TypeReply, QMdmmCore::Protocol::RequestUpgrade, QJsonValue(oversized)).serialize().append('\n'));
            sock->flush();
        }
    });

    // p2 observes p1's drop (broadcast as a state change with the Online flag cleared).
    bool p1Offline = false;
    connect(p2->agent(), &Agent::agentStateChangeNotified, &server, [&p1Offline, p1](const QString &playerName, const Data::AgentState &state) {
        if (playerName == p1->objectName() && !state.testFlag(Data::StateMaskOnline))
            p1Offline = true;
    });

    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p1->objectName()) != nullptr, p1SignsInWithinMs);
    QVERIFY(p2->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p2->room() != nullptr && p2->room()->player(p1->objectName()) != nullptr, p2JoinsTheRoomWithinMs);
    QVERIFY(p1->room()->player(p2->objectName()) != nullptr);

    QTRY_VERIFY_WITH_TIMEOUT(p1Offline, p1OfflineArrivesWithinMs);
}

// A client sending a packet the server does not expect from a client -- here an invalid packet
// type -- is an abnormal case (D-025): the server must drop the connection rather than silently
// ignore the packet. In a not-full room the drop removes the misbehaving player, so the remaining
// player observes notifyPlayerRemove. The invalid packet is written straight onto the client's raw
// TCP socket (the public Client API has no "send arbitrary packet" entry point).
void tst_QMdmmNetworking::server_disconnectsOnAbnormalPacket()
{
    // The loopback waits in this case each cover a step with a server in the same process; the
    // whole case takes about 0.2 s here in full, so each wait below costs a fraction of that. A
    // runner publishes one line for the whole suite and no per-case time -- in run 50876917976 that
    // line reads 49.40 s (windows-latest Release) to 56.08 s (macos-latest Release) -- so the
    // bounds below are estimates, several times anything the local wait costs.

    // p1's loopback connect and its seat in the not-full room.
    constexpr int p1SignsInWithinMs = 5000;
    // p2's loopback connect and its seat in the room with p1.
    constexpr int p2JoinsTheRoomWithinMs = 5000;
    // The out-of-range packet dropped and p1 told p2 was removed.
    constexpr int p2RemovedWithinMs = 5000;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(3); // not full with two players: the drop removes, not preserves
    serverConf.setTcpPort(16362);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(60);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16362"_s;

    auto *p1 = new Client(ClientConfiguration(), &server);
    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p1->objectName()) != nullptr, p1SignsInWithinMs);

    auto *p2 = new Client(ClientConfiguration(), &server);
    QVERIFY(p2->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p2->room() != nullptr && p2->room()->player(p1->objectName()) != nullptr, p2JoinsTheRoomWithinMs);

    bool p2Removed = false;
    connect(p1->agent(), &Agent::playerRemoveNotified, &server, [&p2Removed, p2](const QString &playerName) {
        if (playerName == p2->objectName())
            p2Removed = true;
    });

    // Write a packet with an out-of-range type (99) straight onto p2's raw socket. fromJson rejects
    // it at the protocol layer (enum range check), so the socket marks itself errored and p2 drops.
    QTcpSocket *p2Sock = p2->findChild<QTcpSocket *>();
    QVERIFY(p2Sock != nullptr);
    p2Sock->write("{\"type\":99,\"requestId\":0,\"notifyId\":0,\"value\":null}\n");
    p2Sock->flush();

    QTRY_VERIFY_WITH_TIMEOUT(p2Removed, p2RemovedWithinMs);
}

// The client-side mirror of server_disconnectsOnAbnormalPacket: a packet the client should never
// receive from the server -- here a reply, which only ever originates from the client -- is an
// abnormal case (D-025). The client must drop the connection instead of silently ignoring it. The
// reply is written straight onto a raw TCP server's accepted socket; fromJson accepts it (the
// type/requestId/notifyId are all well-formed), so it reaches the client dispatch layer, which has
// no branch for a server-sent reply and marks the socket errored.
void tst_QMdmmNetworking::client_disconnectsOnAbnormalPacket()
{
    // The loopback wait in this case covers the client's connect to the raw server and its drop on
    // the wrong-direction reply, with the server in the same process; the whole case takes about
    // 0.06 s here in full. A runner publishes one line for the whole suite and no per-case time --
    // in run 50876917976 that line reads 49.40 s (windows-latest Release) to 56.08 s (macos-latest
    // Release) -- so the bound is an estimate, several times anything the local wait costs.
    constexpr int connectionLostWithinMs = 5000;

    QTcpServer rawServer;
    QVERIFY(rawServer.listen(QHostAddress::Any, 16372));

    bool sent = false;
    QObject::connect(&rawServer, &QTcpServer::newConnection, &rawServer, [&rawServer, &sent]() {
        QTcpSocket *sock = rawServer.nextPendingConnection();
        if (!sent) {
            sent = true;
            // A reply is well-formed, but only the client ever sends replies (D-025: wrong direction).
            sock->write(QMdmmCore::Packet(QMdmmCore::Protocol::TypeReply, QMdmmCore::Protocol::RequestRockPaperScissors, QJsonObject()).serialize().append('\n'));
            sock->flush();
        }
    });

    const QString host = u"qmdmm://localhost:16372"_s;

    auto *p1 = new Client(ClientConfiguration(), &rawServer);
    bool connectionLost = false;
    connect(p1, &Client::socketConnectionLost, &rawServer, [&connectionLost](const QString &) { connectionLost = true; });

    QVERIFY(p1->connectToHost(host, Data::StateOnline));

    // The client drops the connection on the wrong-direction reply (D-025).
    QTRY_VERIFY_WITH_TIMEOUT(connectionLost, connectionLostWithinMs);
}

// A server-bound notify (ping) is legal client->server traffic: ServerConnectionP must hand it to
// ServerP (which answers with a pong) and must NOT treat it as abnormal. This is the complement of
// server_disconnectsOnAbnormalPacket -- that test proves an invalid packet drops the connection,
// this one proves a legal server-bound notify does not. The ping is written straight onto p2's raw
// socket (the public Client API has no "send arbitrary packet" entry point, and the real heartbeat
// fires only every 30s).
void tst_QMdmmNetworking::server_doesNotDropServerBoundNotify()
{
    // The loopback waits in this case each cover a step with a server in the same process; the
    // whole case takes about 0.6 s here in full (most of that the fixed wait after the ping), so
    // each wait below costs a fraction of that. A runner publishes one line for the whole suite
    // and no per-case time -- in run 50876917976 that line reads 49.40 s (windows-latest Release)
    // to 56.08 s (macos-latest Release) -- so the bounds below are estimates, several times
    // anything the local wait costs.

    // p1's loopback connect and its seat in the not-full room.
    constexpr int p1SignsInWithinMs = 5000;
    // p2's loopback connect and its seat in the room with p1.
    constexpr int p2JoinsTheRoomWithinMs = 5000;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(3); // not full with two players: a drop removes, not preserves
    serverConf.setTcpPort(16373);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(60);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16373"_s;

    auto *p1 = new Client(ClientConfiguration(), &server);
    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p1->objectName()) != nullptr, p1SignsInWithinMs);

    auto *p2 = new Client(ClientConfiguration(), &server);
    QVERIFY(p2->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p2->room() != nullptr && p2->room()->player(p1->objectName()) != nullptr, p2JoinsTheRoomWithinMs);

    bool p2Removed = false;
    connect(p1->agent(), &Agent::playerRemoveNotified, &server, [&p2Removed, p2](const QString &playerName) {
        if (playerName == p2->objectName())
            p2Removed = true;
    });

    // Send a server-bound ping straight onto p2's raw socket. The server must answer with a pong
    // and keep the connection; it must not treat the ping as an abnormal packet and drop p2.
    QTcpSocket *p2Sock = p2->findChild<QTcpSocket *>();
    QVERIFY(p2Sock != nullptr);
    p2Sock->write(QMdmmCore::Packet(QMdmmCore::Protocol::NotifyPingServer, QJsonValue(123)).serialize().append('\n'));
    p2Sock->flush();

    // Let the ping round-trip; p2 must still be connected and present in the room.
    QTest::qWait(500);
    QVERIFY(p2->isConnected());
    QVERIFY(!p2Removed);
}

// A client can actively disconnect via disconnectFromHost(): the reconnect loop is stopped, no
// "connection lost" / "reconnect succeeded" signal fires (those are the passive-drop notices),
// and isConnected() flips to false immediately. The upper layer stays in control and can
// reconnect with a fresh connectToHost. This is the A1 regression test: before the API existed
// the only way to disconnect was destroying the whole Client.
void tst_QMdmmNetworking::client_disconnectFromHostStopsAutoReconnect()
{
    // The loopback waits in this case each cover a step with a server in the same process; the
    // whole case takes about 0.8 s here in full (most of that the fixed wait after the active
    // disconnect), so each wait below costs a fraction of that. A runner publishes one line for
    // the whole suite and no per-case time -- in run 50876917976 that line reads 49.40 s
    // (windows-latest Release) to 56.08 s (macos-latest Release) -- so the bounds below are
    // estimates, several times anything the local wait costs.

    // p1's loopback connect and its seat in the room.
    constexpr int p1SignsInWithinMs = 5000;
    // p1's fresh connect after the active disconnect and its seat in the room.
    constexpr int reconnectedSignsInWithinMs = 5000;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16360);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(60);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16360"_s;

    auto *p1 = new Client(ClientConfiguration(), &server);
    QVERIFY(!p1->isConnected());

    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QVERIFY(p1->isConnected());
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p1->objectName()) != nullptr, p1SignsInWithinMs);

    bool connectionLost = false;
    bool reconnectSucceeded = false;
    connect(p1, &Client::socketConnectionLost, &server, [&connectionLost](const QString &) { connectionLost = true; });
    connect(p1, &Client::socketReconnectSucceeded, &server, [&reconnectSucceeded]() { reconnectSucceeded = true; });

    p1->disconnectFromHost();
    QVERIFY(!p1->isConnected());

    // The reconnect loop is stopped: even after the first retry interval (500ms) elapses the
    // client stays disconnected, and neither passive-drop signal has fired.
    QTest::qWait(700);
    QVERIFY(!p1->isConnected());
    QVERIFY(!connectionLost);
    QVERIFY(!reconnectSucceeded);

    // A fresh connectToHost reconnects normally.
    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QVERIFY(p1->isConnected());
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p1->objectName()) != nullptr, reconnectedSignsInWithinMs);
}

// The heartbeat is what lets a server tell an idle player from one that is gone, and
// NotifyPingServer has exactly one sender in a client: the heartbeat timer. The timer was created,
// given its interval and wired to its slot, but nothing ever started it, so the ping never left
// the client. The pings are read off a raw TCP server's accepted socket -- the connection's own
// wire, not an internal counter. The interval is shortened on the client's timer rather than the
// case waiting out 30s: it is about pings going out repeatedly, not about the wall clock, and the
// client arms the timer itself (the case never starts it).
void tst_QMdmmNetworking::client_sendsHeartbeatPings()
{
    // The waits in this case each cover a step with the raw peer in the same process; the whole
    // case takes about 0.4 s here in full, so each wait below costs a fraction of that. A runner
    // publishes one line for the whole suite and no per-case time -- in run 50876917976 that line
    // reads 49.40 s (windows-latest Release) to 56.08 s (macos-latest Release) -- so the bounds
    // below are estimates, several times anything the local wait costs.

    // The heartbeat timer shortened to 200 ms sending pings that the raw peer counts.
    constexpr int pingsGoOutWithinMs = 5000;
    // The peer closing its socket and the connection-lost notice reading the heartbeat disarmed.
    constexpr int heartbeatDisarmedWithinMs = 5000;

    QTcpServer rawServer;
    QVERIFY(rawServer.listen(QHostAddress::LocalHost, 0));

    QTcpSocket *accepted = nullptr;
    int pings = 0;
    QObject::connect(&rawServer, &QTcpServer::newConnection, &rawServer, [&rawServer, &accepted, &pings]() {
        accepted = rawServer.nextPendingConnection();
        QObject::connect(accepted, &QAbstractSocket::readyRead, accepted, [accepted, &pings]() {
            while (accepted->canReadLine()) {
                const QMdmmCore::Packet packet = QMdmmCore::Packet::fromJson(accepted->readLine());
                if (packet.type() == QMdmmCore::Protocol::TypeNotify && packet.notifyId() == QMdmmCore::Protocol::NotifyPingServer)
                    ++pings;
            }
        });
    });

    const QString host = u"qmdmm://127.0.0.1:%1"_s.arg(rawServer.serverPort());

    auto *client = new Client(ClientConfiguration(), &rawServer);

    // By name, like the pong deadline: picking the heartbeat out by "the timer that repeats"
    // would go on choosing something after a second repeating timer appears, and the case would
    // then move the schedule of a timer it was not written for.
    QTimer *heartbeat = client->findChild<QTimer *>(u"heartbeat"_s);
    QVERIFY2(heartbeat != nullptr, "the client has no heartbeat timer");
    QCOMPARE(heartbeat->interval(), 30000);

    QVERIFY(client->connectToHost(host, Data::StateOnline));
    QVERIFY2(heartbeat->isActive(), "connecting did not arm the heartbeat timer");

    heartbeat->setInterval(200); // does not start an idle timer: only the client's own arming counts
    QTRY_VERIFY_WITH_TIMEOUT(pings >= 2, pingsGoOutWithinMs);
    QVERIFY(accepted != nullptr);

    // The heartbeat belongs to the connection it pings: at the moment the client reports the
    // connection lost, the timer must already be disarmed. Read inside the notice, while the
    // reconnect loop has not had a chance to arm anything again. (read off the client, not
    // asserted here: QVERIFY is not available in a lambda)
    bool armedWhenTheConnectionWasLost = true;
    connect(client, &Client::socketConnectionLost, &rawServer,
            [heartbeat, &armedWhenTheConnectionWasLost](const QString &) { armedWhenTheConnectionWasLost = heartbeat->isActive(); });

    accepted->close();
    QTRY_VERIFY_WITH_TIMEOUT(!armedWhenTheConnectionWasLost, heartbeatDisarmedWithinMs);
}

// A pong does two things, and both are read here off the public API rather than off a counter
// inside the client: it is the measurement of the round trip -- the server echoes the client's own
// timestamp, so the difference is taken with one clock -- and it is the proof of life that keeps
// the client from giving up on a connection whose peer has stopped serving. The peer is a raw TCP
// server, so the delay in the answer is this case's own and not the loopback's.
void tst_QMdmmNetworking::client_measuresThePongRoundTrip()
{
    // The waits in this case each cover a step with the raw peer in the same process; the whole
    // case takes about 3.9 s here in full (most of that the fixed wait while the shortened
    // deadline is held), so each wait below costs a fraction of that. A runner publishes one line
    // for the whole suite and no per-case time -- in run 50876917976 that line reads 49.40 s
    // (windows-latest Release) to 56.08 s (macos-latest Release) -- so the bounds below are
    // estimates, several times anything the local wait costs.

    // The first pong landing back after its hold-back and the reading being taken.
    constexpr int readingAppearsWithinMs = 5000;
    // The answers carrying a stamp a second older and the reading moving with it.
    constexpr int newerReadingLandsWithinMs = 5000;

    constexpr int answerDelay = 42;

    QTcpServer rawServer;
    QVERIFY(rawServer.listen(QHostAddress::LocalHost, 0));

    int pings = 0;
    // What the answer carries, added to the timestamp that came in. Zero for every answer but the
    // last phase, which moves it: the client subtracts this value from its own clock, so moving it
    // is how the case moves the reading while moving no timing at all.
    std::int64_t stampShift = 0;
    QObject::connect(&rawServer, &QTcpServer::newConnection, &rawServer, [&rawServer, &pings, &stampShift]() {
        QTcpSocket *accepted = rawServer.nextPendingConnection();
        QObject::connect(accepted, &QAbstractSocket::readyRead, accepted, [accepted, &pings, &stampShift]() {
            while (accepted->canReadLine()) {
                const QMdmmCore::Packet packet = QMdmmCore::Packet::fromJson(accepted->readLine());
                if (packet.type() != QMdmmCore::Protocol::TypeNotify || packet.notifyId() != QMdmmCore::Protocol::NotifyPingServer)
                    continue;
                ++pings;
                // Answer with the timestamp that came in, exactly as ServerP::pingServer does, only
                // late enough for the reading to be a number rather than a zero.
                const QJsonValue stamp(packet.value().toVariant().toLongLong() + stampShift);
                QTimer::singleShot(answerDelay, accepted,
                                   [accepted, stamp]() { accepted->write(QMdmmCore::Packet(QMdmmCore::Protocol::NotifyPongServer, stamp).serialize().append('\n')); });
            }
        });
    });

    const QString host = u"qmdmm://127.0.0.1:%1"_s.arg(rawServer.serverPort());

    auto *client = new Client(ClientConfiguration(), &rawServer);

    QTimer *heartbeat = client->findChild<QTimer *>(u"heartbeat"_s);
    QVERIFY2(heartbeat != nullptr, "the client has no heartbeat timer");

    QTimer *deadline = client->findChild<QTimer *>(u"pongDeadline"_s);
    QVERIFY2(deadline != nullptr, "the client has no pong deadline");
    // The ratio is the rule, and the server's own silence deadline is built on the same one: three
    // heartbeat intervals. Pinned against the interval the heartbeat carries, not against 90000.
    QCOMPARE(deadline->interval(), 3 * heartbeat->interval());

    QCOMPARE(client->roundTripTime(), std::int64_t(-1)); // nothing has been measured before the first pong

    QVERIFY(client->connectToHost(host, Data::StateOnline));
    QVERIFY2(deadline->isActive(), "connecting did not arm the pong deadline");

    // The pings go out on the heartbeat's schedule; the case runs that schedule fast instead of
    // waiting 30 seconds for the first one. The deadline keeps the interval it was built with, and
    // it is the connection -- not the first pong -- that armed it.
    heartbeat->setInterval(200);

    QTRY_VERIFY_WITH_TIMEOUT(client->roundTripTime() >= 0, readingAppearsWithinMs);
    const std::int64_t measured = client->roundTripTime();
    // A lower bound, and only a lower bound: the answer was held back this long, so the round trip
    // cannot read shorter than that. No ceiling is asserted, because a ceiling would be a claim
    // about how fast the machine running this is: a shared runner spends its own time on top of
    // the hold-back (macos-latest Release read 218 ms against the 42 ms hold-back on run
    // 40559027778, where the 5 x ceiling this case used to carry failed). What the reading does
    // have to be, on any machine, is the latest one -- which the end of the case pins.
    QVERIFY2(measured >= answerDelay, qPrintable(u"the reading is %1 ms, under the %2 ms the answer was held back"_s.arg(measured).arg(answerDelay)));

    // Every pong restarts the deadline, and that is what keeps an answering server from being given
    // up on. Shortened to well under the spacing of the pings: were it only armed with the
    // connection and never restarted, it would run out here while the answers keep arriving.
    QString lost;
    connect(client, &Client::socketConnectionLost, &rawServer, [&lost](const QString &errorString) { lost = errorString; });
    deadline->setInterval(1000);
    QTest::qWait(2500);

    QVERIFY2(pings >= 10, "the pings stopped going out");
    QVERIFY2(lost.isEmpty(), "an answering server was given up on");
    QVERIFY(client->isConnected());

    // The reading is the latest one, not the first. The answers from here on carry a timestamp a
    // second older than the ping that asked for them, which adds exactly that second to the
    // round trip without changing a single thing about the timing: the answer is still held back
    // only answerDelay. A reading that stopped at the first pong cannot read this, and neither can
    // one taken from anything but the value the answer carries back.
    stampShift = -1000;
    QTRY_VERIFY2_WITH_TIMEOUT(client->roundTripTime() >= 1000,
                              qPrintable(u"the reading stayed at %1 ms after the answers started carrying a stamp a second older"_s.arg(client->roundTripTime())),
                              newerReadingLandsWithinMs);
}

// The other direction of the same silence rule. The server drops a peer that stops pinging; a client
// must not sit on a connection whose peer is a live process that is no longer serving, and the
// socket stays open in that case, so nothing but the pong's absence can tell. The deadline is
// shortened on the client's own timer rather than the case waiting out three 30 second intervals;
// what is under test is what happens when it runs out, not the wall clock.
void tst_QMdmmNetworking::client_givesUpWhenThePongsStopComing()
{
    // The waits in this case each cover a step with the raw peer and the client's own timers in
    // the same process; the whole case takes about 1.1 s here in full, so each wait below costs a
    // fraction of that. A runner publishes one line for the whole suite and no per-case time -- in
    // run 50876917976 that line reads 49.40 s (windows-latest Release) to 56.08 s (macos-latest
    // Release) -- so the bounds below are estimates, several times anything the local wait costs.

    // The unanswered pings going out on the shortened heartbeat while the connection stays up.
    constexpr int pingsGoOutWithinMs = 5000;
    // The shortened deadline running out and the connection-lost notice firing.
    constexpr int gaveUpNoticeWithinMs = 5000;

    QTcpServer rawServer;
    QVERIFY(rawServer.listen(QHostAddress::LocalHost, 0));

    int pings = 0;
    QObject::connect(&rawServer, &QTcpServer::newConnection, &rawServer, [&rawServer, &pings]() {
        QTcpSocket *accepted = rawServer.nextPendingConnection();
        // Read and drop: nothing is ever answered, which is the whole point of the case.
        QObject::connect(accepted, &QAbstractSocket::readyRead, accepted, [accepted, &pings]() {
            while (accepted->canReadLine()) {
                const QMdmmCore::Packet packet = QMdmmCore::Packet::fromJson(accepted->readLine());
                if (packet.type() == QMdmmCore::Protocol::TypeNotify && packet.notifyId() == QMdmmCore::Protocol::NotifyPingServer)
                    ++pings;
            }
        });
    });

    const QString host = u"qmdmm://127.0.0.1:%1"_s.arg(rawServer.serverPort());

    auto *client = new Client(ClientConfiguration(), &rawServer);

    // Read inside the notice: connected must already be false when the operation side is told, and
    // only the first report of the episode is kept.
    QString lost;
    bool connectedWhenReported = true;
    connect(client, &Client::socketConnectionLost, &rawServer, [client, &lost, &connectedWhenReported](const QString &errorString) {
        connectedWhenReported = client->isConnected();
        if (lost.isEmpty())
            lost = errorString;
    });

    QTimer *heartbeat = client->findChild<QTimer *>(u"heartbeat"_s);
    QVERIFY2(heartbeat != nullptr, "the client has no heartbeat timer");
    QTimer *deadline = client->findChild<QTimer *>(u"pongDeadline"_s);
    QVERIFY2(deadline != nullptr, "the client has no pong deadline");

    QVERIFY(client->connectToHost(host, Data::StateOnline));
    heartbeat->setInterval(200);

    // Several pings go unanswered and the connection is still up: the interval the deadline was
    // built with has not run out, which is what keeps a merely busy server from being dropped.
    QTRY_VERIFY_WITH_TIMEOUT(pings >= 4, pingsGoOutWithinMs);
    QVERIFY2(lost.isEmpty(), "the connection was reported lost before its deadline ran out");
    QVERIFY(client->isConnected());
    QCOMPARE(client->roundTripTime(), std::int64_t(-1)); // nothing came back, so there is nothing to report

    deadline->setInterval(200);
    deadline->start();

    QTRY_VERIFY_WITH_TIMEOUT(!lost.isEmpty(), gaveUpNoticeWithinMs);
    QVERIFY2(!connectedWhenReported, "the client still reported itself connected when it gave up");
    // The reading goes with the connection it was measured on.
    QCOMPARE(client->roundTripTime(), std::int64_t(-1));
}

// The same deadline, with the silence on the other side of it. An answer can only be missing if a
// question was left standing, and a client whose own event loop was away for longer than the
// deadline has the shape of a silent server from the inside while nothing is wrong with the server
// at all: on the way back the heartbeat sends a ping and the deadline runs out behind it, before
// that ping could have been answered. This peer answers every ping it is given, so what the case
// asks is whether the client waited for that answer or reported the server instead.
//
// The timers are shortened rather than the case waiting out ninety seconds, and the ratio between
// them is kept -- it is the rule, and the deadline is the one that follows it. The stall begins
// after an answer has been read, so no ping of the client's is in flight when it starts: the next
// one is a whole heartbeat away, which is an order of magnitude more than the loop needs to get
// from that answer to the stall.
void tst_QMdmmNetworking::client_doesNotBlameTheServerForItsOwnStall()
{
    // The waits in this case each cover a step with the raw peer in the same process; the whole
    // case takes about 6.2 s here in full (most of that the fixed stall and the fixed wait that
    // follows it), so each wait below costs a fraction of that. A runner publishes one line for
    // the whole suite and no per-case time -- in run 50876917976 that line reads 49.40 s
    // (windows-latest Release) to 56.08 s (macos-latest Release) -- so the bounds below are
    // estimates, several times anything the local wait costs.

    // The answering peer echoing a ping and the reading landing.
    constexpr int answerLandsWithinMs = 5000;
    // A ping going out again once the stall is over.
    constexpr int pingResumesWithinMs = 5000;

    constexpr int heartbeatMs = 500;
    constexpr int deadlineMs = 3 * heartbeatMs;
    constexpr int stallMs = 4000;

    QTcpServer rawServer;
    QVERIFY(rawServer.listen(QHostAddress::LocalHost, 0));

    int pings = 0;
    QObject::connect(&rawServer, &QTcpServer::newConnection, &rawServer, [&rawServer, &pings]() {
        QTcpSocket *accepted = rawServer.nextPendingConnection();
        QObject::connect(accepted, &QAbstractSocket::readyRead, accepted, [accepted, &pings]() {
            while (accepted->canReadLine()) {
                const QMdmmCore::Packet packet = QMdmmCore::Packet::fromJson(accepted->readLine());
                if (packet.type() != QMdmmCore::Protocol::TypeNotify || packet.notifyId() != QMdmmCore::Protocol::NotifyPingServer)
                    continue;
                ++pings;
                // Echo the timestamp back the way ServerP::pingServer does: this peer is alive, and
                // the case is about what the client does when it cannot hear that for a while.
                accepted->write(QMdmmCore::Packet(QMdmmCore::Protocol::NotifyPongServer, packet.value()).serialize().append('\n'));
            }
        });
    });

    const QString host = u"qmdmm://127.0.0.1:%1"_s.arg(rawServer.serverPort());

    auto *client = new Client(ClientConfiguration(), &rawServer);

    QTimer *heartbeat = client->findChild<QTimer *>(u"heartbeat"_s);
    QVERIFY2(heartbeat != nullptr, "the client has no heartbeat timer");
    QTimer *deadline = client->findChild<QTimer *>(u"pongDeadline"_s);
    QVERIFY2(deadline != nullptr, "the client has no pong deadline");

    // Shortened before connecting, so the connection arms the deadline with the interval this case
    // runs on rather than ninety seconds.
    heartbeat->setInterval(heartbeatMs);
    deadline->setInterval(deadlineMs);

    QString lost;
    connect(client, &Client::socketConnectionLost, &rawServer, [&lost](const QString &errorString) { lost = errorString; });

    QVERIFY(client->connectToHost(host, Data::StateOnline));

    // One answer read and in place: the connection is known good, and the next ping is a heartbeat
    // away.
    QTRY_VERIFY_WITH_TIMEOUT(client->roundTripTime() >= 0, answerLandsWithinMs);

    // The client's own event loop is what was away -- nothing of the client runs here, which is what
    // a modal dialog or a suspended machine does to it. No ping goes out while it is away, so the
    // server has nothing to answer.
    QTest::qSleep(stallMs);

    // The deadline is now long overdue. It must not report the server, and the heartbeat must be
    // back: this peer counting another ping is the proof that the connection is still the one the
    // stall began on.
    const int pingsBefore = pings;
    QTRY_VERIFY_WITH_TIMEOUT(pings > pingsBefore, pingResumesWithinMs);
    QVERIFY2(lost.isEmpty(), qPrintable(u"a client that was away reported: %1"_s.arg(lost)));
    QVERIFY(client->isConnected());

    // And it stays: with the answers coming again, no later expiry can take it either.
    QTest::qWait(deadlineMs);
    QVERIFY2(lost.isEmpty(), qPrintable(u"the connection was given up on after the stall: %1"_s.arg(lost)));
    QVERIFY(client->isConnected());
}

// The third way a connection ends: the game does. The client hangs up on its own, and that teardown
// is its own code path rather than handleSocketGone(), so the things the connection was measuring
// have to be given up here too. The reading is what the public API promises to clear "when the
// connection goes away" -- a value from the game just played, read after isConnected() has already
// turned false, is a number about nothing. The deadline is the other half: left armed, it would
// still run out ninety seconds into a connection that ended with the game.
void tst_QMdmmNetworking::client_clearsTheReadingWhenTheGameEnds()
{
    // The waits in this case each cover a step with the raw peer in the same process; the whole
    // case takes about 0.3 s here in full, so each wait below costs a fraction of that. A runner
    // publishes one line for the whole suite and no per-case time -- in run 50876917976 that line
    // reads 49.40 s (windows-latest Release) to 56.08 s (macos-latest Release) -- so the bounds
    // below are estimates, several times anything the local wait costs.

    // The answering peer echoing a ping and the reading landing.
    constexpr int readingAppearsWithinMs = 5000;
    // The raw server's accepted socket being handed to the case.
    constexpr int peerAcceptsWithinMs = 5000;
    // The game-over notify tearing the client's connection down.
    constexpr int teardownWithinMs = 5000;

    QTcpServer rawServer;
    QVERIFY(rawServer.listen(QHostAddress::LocalHost, 0));

    // Answers the pings, so there is a reading to clear before the game ends, and keeps the socket
    // it accepted so the game-over notify can be sent over that same connection.
    QTcpSocket *peer = nullptr;
    QObject::connect(&rawServer, &QTcpServer::newConnection, &rawServer, [&rawServer, &peer]() {
        peer = rawServer.nextPendingConnection();
        QObject::connect(peer, &QAbstractSocket::readyRead, peer, [peer]() {
            while (peer->canReadLine()) {
                const QMdmmCore::Packet packet = QMdmmCore::Packet::fromJson(peer->readLine());
                if (packet.type() != QMdmmCore::Protocol::TypeNotify || packet.notifyId() != QMdmmCore::Protocol::NotifyPingServer)
                    continue;
                // Echo the timestamp back, the way ServerP::pingServer does.
                peer->write(QMdmmCore::Packet(QMdmmCore::Protocol::NotifyPongServer, packet.value()).serialize().append('\n'));
            }
        });
    });

    const QString host = u"qmdmm://127.0.0.1:%1"_s.arg(rawServer.serverPort());

    auto *client = new Client(ClientConfiguration(), &rawServer);

    QTimer *heartbeat = client->findChild<QTimer *>(u"heartbeat"_s);
    QVERIFY2(heartbeat != nullptr, "the client has no heartbeat timer");
    QTimer *deadline = client->findChild<QTimer *>(u"pongDeadline"_s);
    QVERIFY2(deadline != nullptr, "the client has no pong deadline");

    QVERIFY(client->connectToHost(host, Data::StateOnline));
    // Only the pings are run fast; the deadline keeps the interval it was built with.
    heartbeat->setInterval(200);

    QTRY_VERIFY_WITH_TIMEOUT(client->roundTripTime() >= 0, readingAppearsWithinMs);
    QVERIFY2(deadline->isActive(), "the pong deadline was not measuring the connection before the game ended");
    QVERIFY(client->isConnected());

    // The last hand: one notify, and the client's own teardown follows it.
    QTRY_VERIFY_WITH_TIMEOUT(peer != nullptr, peerAcceptsWithinMs);
    peer->write(QMdmmCore::Packet(QMdmmCore::Protocol::NotifyGameOver, QJsonArray()).serialize().append('\n'));
    peer->flush();

    QTRY_VERIFY_WITH_TIMEOUT(!client->isConnected(), teardownWithinMs);
    // The reading goes with the connection it was measured on, and so does the deadline.
    QCOMPARE(client->roundTripTime(), std::int64_t(-1));
    QVERIFY2(!deadline->isActive(), "the pong deadline outlived the connection the game over ended");
}

// The answers to the pings are not promised to come back in the order the pings were sent: a pong
// can land after the answer to a newer ping, and it carries the older ping's timestamp back with it.
// As proof of life it is as good as any other -- the deadline restarts on it -- but as a measurement
// it is older than the reading already in place, and letting it land would report a round trip from
// before the one already known. This peer sets that order itself: it holds one answer back, answers
// a later ping first, then releases the older answer, so the two arrive out of order on a connection
// that reorders nothing by itself.
//
// The two candidate readings are told apart by the two delays this case imposes, not by anything
// about the machine: the newer answer is held back newerAnswerDelayMs before it is written, so the
// reading that belongs to it is at least that much, while the older answer is held back longer than
// heldBackMs, so whatever it would produce reads at least heldBackMs. A measured duration cannot
// come back sooner than the hold that produced it -- that is the whole of both numbers. The two
// holds must stay far enough apart that a reading produced by the newer answer cannot reach the
// older answer's floor.
void tst_QMdmmNetworking::client_keepsTheNewerReadingWhenAnOlderPongArrivesLate()
{
    // The waits in this case each cover a step with the raw peer in the same process; the whole
    // case takes about 4.5 s here in full (most of that the fixed wait between freezing the peer
    // and releasing the held answer), so each wait below costs a fraction of that. A runner
    // publishes one line for the whole suite and no per-case time -- in run 50876917976 that line
    // reads 49.40 s (windows-latest Release) to 56.08 s (macos-latest Release) -- so the bounds
    // below are estimates, several times anything the local wait costs.

    // The first answered ping landing and the reading being taken.
    constexpr int readingAppearsWithinMs = 5000;
    // The ping the peer holds reaching it.
    constexpr int heldPingArrivesWithinMs = 5000;
    // The delayed answer landing and the newer reading being in place.
    constexpr int newerReadingLandsWithinMs = 5000;
    // The released answer being processed and restarting the deadline.
    constexpr int heldAnswerProcessedWithinMs = 5000;

    constexpr int newerAnswerDelayMs = 800;
    constexpr int heldBackMs = 3000;

    QTcpServer rawServer;
    QVERIFY(rawServer.listen(QHostAddress::LocalHost, 0));

    QTcpSocket *peer = nullptr;
    // The ping whose answer this case writes itself, and the switches that decide what this peer
    // does with the pings that follow.
    std::int64_t heldPingStamp = -1;
    bool holdNextPing = false;
    bool answerAtAll = true;
    int answerDelayMs = 0;

    QObject::connect(&rawServer, &QTcpServer::newConnection, &rawServer, [&rawServer, &peer, &heldPingStamp, &holdNextPing, &answerAtAll, &answerDelayMs]() {
        peer = rawServer.nextPendingConnection();
        QObject::connect(peer, &QAbstractSocket::readyRead, peer, [peer, &heldPingStamp, &holdNextPing, &answerAtAll, &answerDelayMs]() {
            while (peer->canReadLine()) {
                const QMdmmCore::Packet packet = QMdmmCore::Packet::fromJson(peer->readLine());
                if (packet.type() != QMdmmCore::Protocol::TypeNotify || packet.notifyId() != QMdmmCore::Protocol::NotifyPingServer)
                    continue;
                const std::int64_t stamp = packet.value().toVariant().toLongLong();
                if (holdNextPing) {
                    holdNextPing = false;
                    heldPingStamp = stamp; // nothing is written for this one; the case releases it later
                    continue;
                }
                if (!answerAtAll)
                    continue;
                // Echo the timestamp back the way ServerP::pingServer does, only late enough for the
                // reading to be the delay rather than a zero.
                QTimer::singleShot(answerDelayMs, peer,
                                   [peer, stamp]() { peer->write(QMdmmCore::Packet(QMdmmCore::Protocol::NotifyPongServer, QJsonValue(qint64(stamp))).serialize().append('\n')); });
            }
        });
    });

    const QString host = u"qmdmm://127.0.0.1:%1"_s.arg(rawServer.serverPort());

    auto *client = new Client(ClientConfiguration(), &rawServer);

    QTimer *heartbeat = client->findChild<QTimer *>(u"heartbeat"_s);
    QVERIFY2(heartbeat != nullptr, "the client has no heartbeat timer");
    QTimer *deadline = client->findChild<QTimer *>(u"pongDeadline"_s);
    QVERIFY2(deadline != nullptr, "the client has no pong deadline");

    QVERIFY(client->connectToHost(host, Data::StateOnline));
    // Only the pings are run fast; the deadline keeps the interval it was built with.
    heartbeat->setInterval(200);

    // A first reading, so the two later ones are not compared against "nothing measured yet".
    QTRY_VERIFY_WITH_TIMEOUT(client->roundTripTime() >= 0, readingAppearsWithinMs);

    // From here the next ping's answer is held, and the ones after it are answered with a delay.
    holdNextPing = true;
    answerDelayMs = newerAnswerDelayMs;
    QTRY_VERIFY_WITH_TIMEOUT(heldPingStamp >= 0, heldPingArrivesWithinMs);

    // The delayed answer reaches the reading, so the newer measurement is in place.
    QTRY_VERIFY_WITH_TIMEOUT(client->roundTripTime() >= newerAnswerDelayMs, newerReadingLandsWithinMs);

    // Freeze the peer, then let the pipe drain: from here no answer is written, and the hold below
    // is long enough that anything already scheduled has been written and processed before it ends.
    // So the deadline's next restart can only be the held answer's.
    answerAtAll = false;
    QTest::qWait(heldBackMs);

    deadline->stop();
    const std::int64_t newer = client->roundTripTime();

    peer->write(QMdmmCore::Packet(QMdmmCore::Protocol::NotifyPongServer, QJsonValue(qint64(heldPingStamp))).serialize().append('\n'));
    peer->flush();

    // The held answer is processed when the deadline restarts.
    QTRY_VERIFY_WITH_TIMEOUT(deadline->isActive(), heldAnswerProcessedWithinMs);
    QCOMPARE(client->roundTripTime(), newer);
}

// The other way two answers can be out of order: the same answer twice. A repeated pong for one
// ping is the answer already taken, arriving late -- it is still proof of life, so the deadline
// restarts, but it is not a newer measurement, and taking it would lengthen the reading by however
// late the repeat was. Nothing answers the pings but the case itself, so the same ping can be
// answered twice with a known gap between the two.
void tst_QMdmmNetworking::client_keepsTheReadingWhenTheSameAnswerArrivesAgain()
{
    // The waits in this case each cover a step of the loopback exchange with the raw server in
    // the same process; the whole case takes about 2.3 s here in full (most of that the fixed
    // pauses below). A runner publishes one line for the whole suite and no per-case time -- in
    // run 50876917976 that line reads 49.40 s (windows-latest Release) to 56.08 s (macos-latest
    // Release) -- so the bounds below are estimates, several times anything the local wait costs.

    // A ping from the client reaching the raw server.
    constexpr int pingArrivesWithinMs = 5000;
    // The deadline restarted once the answer to that ping has been processed.
    constexpr int answerTakenWithinMs = 5000;
    // The deadline restarted once the repeated answer has been processed.
    constexpr int repeatedAnswerTakenWithinMs = 5000;
    // A later ping from the client reaching the raw server.
    constexpr int newerPingArrivesWithinMs = 5000;
    // The deadline restarted once the answer to the later ping has been processed.
    constexpr int newerAnswerTakenWithinMs = 5000;

    constexpr int repeatGapMs = 1200;
    constexpr int newerAnswerHoldMs = 700;

    QTcpServer rawServer;
    QVERIFY(rawServer.listen(QHostAddress::LocalHost, 0));

    QTcpSocket *peer = nullptr;
    int pings = 0;
    std::int64_t newestPingStamp = -1;

    QObject::connect(&rawServer, &QTcpServer::newConnection, &rawServer, [&rawServer, &peer, &pings, &newestPingStamp]() {
        peer = rawServer.nextPendingConnection();
        QObject::connect(peer, &QAbstractSocket::readyRead, peer, [peer, &pings, &newestPingStamp]() {
            while (peer->canReadLine()) {
                const QMdmmCore::Packet packet = QMdmmCore::Packet::fromJson(peer->readLine());
                if (packet.type() != QMdmmCore::Protocol::TypeNotify || packet.notifyId() != QMdmmCore::Protocol::NotifyPingServer)
                    continue;
                ++pings;
                newestPingStamp = packet.value().toVariant().toLongLong();
                // Taken note of rather than answered: it is the case that decides when an answer
                // is written and which ping it belongs to.
            }
        });
    });

    const QString host = u"qmdmm://127.0.0.1:%1"_s.arg(rawServer.serverPort());

    auto *client = new Client(ClientConfiguration(), &rawServer);

    QTimer *heartbeat = client->findChild<QTimer *>(u"heartbeat"_s);
    QVERIFY2(heartbeat != nullptr, "the client has no heartbeat timer");
    QTimer *deadline = client->findChild<QTimer *>(u"pongDeadline"_s);
    QVERIFY2(deadline != nullptr, "the client has no pong deadline");

    QCOMPARE(client->roundTripTime(), std::int64_t(-1)); // nothing has been measured before the first pong

    QVERIFY(client->connectToHost(host, Data::StateOnline));
    // Only the pings are run fast; the deadline keeps the interval it was built with, and the case
    // stops it and watches for its restart to see when an answer has been taken.
    heartbeat->setInterval(200);

    QTRY_VERIFY_WITH_TIMEOUT(newestPingStamp >= 0, pingArrivesWithinMs);
    const std::int64_t answeredStamp = newestPingStamp;

    // The first answer to that ping. The deadline is stopped first so that its restart says the
    // answer has been processed -- the reading is written before the restart, in the same slot.
    deadline->stop();
    peer->write(QMdmmCore::Packet(QMdmmCore::Protocol::NotifyPongServer, QJsonValue(qint64(answeredStamp))).serialize().append('\n'));
    peer->flush();
    QTRY_VERIFY_WITH_TIMEOUT(deadline->isActive(), answerTakenWithinMs);

    const std::int64_t first = client->roundTripTime();
    QVERIFY2(first >= 0, qPrintable(u"the first answer left no reading, it reads %1 ms"_s.arg(first)));

    QTest::qWait(repeatGapMs);

    // The same answer again, a while later. The deadline restarts again -- it is proof of life --
    // and the reading must not: it is the measurement already taken, not a newer one.
    deadline->stop();
    peer->write(QMdmmCore::Packet(QMdmmCore::Protocol::NotifyPongServer, QJsonValue(qint64(answeredStamp))).serialize().append('\n'));
    peer->flush();
    QTRY_VERIFY_WITH_TIMEOUT(deadline->isActive(), repeatedAnswerTakenWithinMs);

    QVERIFY2(client->roundTripTime() == first, qPrintable(u"a repeated answer for the same ping moved the reading from %1 ms to %2 ms"_s.arg(first).arg(client->roundTripTime())));

    // And a newer ping's answer still replaces it: the strictness above is about the same answer
    // arriving again, not about turning away the answers that come after it. Held back long enough
    // that the reading it produces cannot be mistaken for the one already there.
    QTRY_VERIFY_WITH_TIMEOUT(newestPingStamp > answeredStamp, newerPingArrivesWithinMs);
    const std::int64_t newerStamp = newestPingStamp;
    QTest::qWait(newerAnswerHoldMs);

    deadline->stop();
    peer->write(QMdmmCore::Packet(QMdmmCore::Protocol::NotifyPongServer, QJsonValue(qint64(newerStamp))).serialize().append('\n'));
    peer->flush();
    QTRY_VERIFY_WITH_TIMEOUT(deadline->isActive(), newerAnswerTakenWithinMs);

    QVERIFY2(client->roundTripTime() >= newerAnswerHoldMs,
             qPrintable(u"the answer to a newer ping read %1 ms, under the %2 ms it was held back"_s.arg(client->roundTripTime()).arg(newerAnswerHoldMs)));

    QVERIFY2(pings >= 5, "the pings stopped going out");
}

// A protocolVersion mismatch is a hard incompatibility, not a transient failure: the client must
// disconnect cleanly (via disconnectFromHost) instead of silently aborting sign-in or looping in
// auto-reconnect against a server it can never talk to. This is the B6 regression test, driven by
// a raw TCP server that greets every incoming client with a mismatched protocolVersion.
void tst_QMdmmNetworking::client_disconnectsOnProtocolVersionMismatch()
{
    // The wait in this case covers the client dropping its connection on the mismatched protocol
    // version; the whole case takes about 0.8 s here in full (most of that the fixed pause after
    // the drop). A runner publishes one line for the whole suite and no per-case time -- in run
    // 50876917976 that line reads 49.40 s (windows-latest Release) to 56.08 s (macos-latest
    // Release) -- so the bound is an estimate, several times anything the local wait costs.
    constexpr int connectionDroppedWithinMs = 5000;

    QTcpServer rawServer;
    QVERIFY(rawServer.listen(QHostAddress::Any, 16371));

    QObject::connect(&rawServer, &QTcpServer::newConnection, &rawServer, [&rawServer]() {
        QTcpSocket *sock = rawServer.nextPendingConnection();
        QJsonObject ob;
        ob.insert(u"versionNumber"_s, u"9.9.9"_s);
        ob.insert(u"protocolVersion"_s, QMdmmCore::Protocol::version() + 1); // mismatched
        sock->write(QMdmmCore::Packet(QMdmmCore::Protocol::NotifyVersion, ob).serialize().append('\n'));
        sock->flush();
    });

    const QString host = u"qmdmm://localhost:16371"_s;

    auto *p1 = new Client(ClientConfiguration(), &rawServer);
    QVERIFY(p1->connectToHost(host, Data::StateOnline));

    // The client drops the connection on the mismatch (never reaching a signed-in state).
    QTRY_VERIFY_WITH_TIMEOUT(!p1->isConnected(), connectionDroppedWithinMs);

    // No auto-reconnect: past the first retry interval the client is still disconnected.
    QTest::qWait(700);
    QVERIFY(!p1->isConnected());
}

// A versionNumber mismatch is tolerated -- the wire protocol is still compatible -- but it must not
// be silent: the client reports both version numbers and then goes on with the handshake. The log
// line is asserted here by name, so changing its wording or its log level in ClientP::notifyVersion
// makes this test fail instead of passing quietly.
void tst_QMdmmNetworking::client_reportsAVersionNumberMismatchAndSignsIn()
{
    // The wait in this case covers the client's sign-in packet arriving at the raw server; the
    // whole case takes about 0.06 s here in full. A runner publishes one line for the whole suite
    // and no per-case time -- in run 50876917976 that line reads 49.40 s (windows-latest Release)
    // to 56.08 s (macos-latest Release) -- so the bound is an estimate, several times anything
    // the local wait costs.
    constexpr int signInArrivesWithinMs = 5000;

    QTcpServer rawServer;
    QVERIFY(rawServer.listen(QHostAddress::Any, 16383));

    QByteArray received;
    QObject::connect(&rawServer, &QTcpServer::newConnection, &rawServer, [&rawServer, &received]() {
        QTcpSocket *sock = rawServer.nextPendingConnection();
        QObject::connect(sock, &QTcpSocket::readyRead, sock, [sock, &received]() { received.append(sock->readAll()); });
        QJsonObject ob;
        ob.insert(u"versionNumber"_s, u"9.9.9"_s); // differs from this build
        ob.insert(u"protocolVersion"_s, QMdmmCore::Protocol::version()); // still compatible
        sock->write(QMdmmCore::Packet(QMdmmCore::Protocol::NotifyVersion, ob).serialize().append('\n'));
        sock->flush();
    });

    // Registering the expectation before the handshake runs turns "the line disappeared" into a
    // failure of this test; the wording is matched up to this build's own version number, which is
    // read from the build rather than pinned here.
    QTest::ignoreMessage(QtWarningMsg,
                         QRegularExpression(u"ClientP::notifyVersion: the server reports version \"9\\.9\\.9\" while this build is \"%1\""_s.arg(
                             QRegularExpression::escape(QMdmmCore::Global::version().toString()))));

    auto *p1 = new Client(ClientConfiguration(), &rawServer);
    QVERIFY(p1->connectToHost(u"qmdmm://localhost:16383"_s, Data::StateOnline));

    // The handshake proceeds over the same connection: the client signs in rather than dropping it.
    QTRY_VERIFY_WITH_TIMEOUT(received.contains('\n'), signInArrivesWithinMs);
    const Packet signIn = Packet::fromJson(received.left(received.indexOf('\n')));
    QVERIFY(!signIn.hasError());
    QCOMPARE(int(signIn.type()), int(Protocol::TypeNotify));
    QCOMPARE(int(signIn.notifyId()), int(Protocol::NotifySignIn));
    QCOMPARE(signIn.value().toObject().value(u"playerName"_s).toString(), p1->objectName());
    QVERIFY(p1->isConnected());
}

// The server reports per-transport listen failures via listenError (the aggregate return value
// alone can't tell which transport broke), and close() shuts the listening sockets down so a
// later listen() can bind again. This is the A2 regression test.
void tst_QMdmmNetworking::server_listenErrorAndClose()
{
    LogicConfiguration conf = LogicConfiguration::defaults();

    // Occupy a TCP port so the server's TCP transport cannot bind it.
    QTcpServer blocker;
    QVERIFY(blocker.listen(QHostAddress::Any, 16361));

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setTcpPort(16361);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);

    Server server(serverConf, conf);

    QString errorTransport;
    QString errorString;
    connect(&server, &Server::listenError, &server, [&](const QString &transport, const QString &err) {
        errorTransport = transport;
        errorString = err;
    });

    // The port is taken, so listen() fails and reports which transport broke.
    QVERIFY(!server.listen());
    QCOMPARE(errorTransport, u"tcp"_s);
    QVERIFY(!errorString.isEmpty());

    // Free the port; the server can now bind it, close() releases it, and a second listen()
    // binds again (proving the listening socket was actually shut down).
    blocker.close();
    QVERIFY(server.listen());
    server.close();
    QVERIFY(server.listen());
}

// A reply that passes the decode layer's static checks (a valid enum, and a size within the
// requested remainingTimes) but is logically infeasible -- here an UpgradeMaxHp when maxHp is
// already maxed out -- must not stall the game. D-036 made Logic::upgradeReply fall back to a
// feasible default (spend every point, knife damage first) instead of rejecting, so the upgrade
// phase still advances. A 2-player room is driven to the upgrade phase by p1 (Rock, always
// beating p2's Scissors) killing the 1-HP p2 with a single slash. p1 then answers its upgrade
// request with an UpgradeMaxHp that is statically valid but infeasible (maximumMaxHp ==
// initialMaxHp, so maxHp has no remaining upgrade), and p1 observing the upgrade result is the
// proof the fallback advanced the game instead of stalling.
void tst_QMdmmNetworking::client_infeasibleUpgradeReplyDoesNotStall()
{
    // The waits in this case each cover a step with a server in the same process; the whole case
    // takes about 0.2 s here in full. A runner publishes one line for the whole suite and no
    // per-case time -- in run 50876917976 that line reads 49.40 s (windows-latest Release) to
    // 56.08 s (macos-latest Release) -- so the bounds below are estimates, several times anything
    // the local wait costs.

    // p1's loopback connect and its seat in the room.
    constexpr int p1SignsInWithinMs = 5000;
    // p2's loopback connect and its seat in the room with p1.
    constexpr int p2JoinsTheRoomWithinMs = 5000;
    // The upgrade result reaching p1 after the fallback spent its point.
    constexpr int upgradeResultArrivesWithinMs = 15000;

    LogicConfiguration conf = LogicConfiguration::defaults();
    conf.setInitialMaxHp(1); // a single 1-damage slash kills the 1-HP victim
    conf.setMaximumMaxHp(1); // maxHp is already maxed out: no UpgradeMaxHp is feasible
    conf.setPunishHpModifier(0); // no city-slash self-punish, so p1 survives to earn the point

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16376);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(60);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16376"_s;

    // Wire the replies before connecting. p1 always wins the RPS (Rock beats p2's Scissors), so
    // p1 is the sole actor each cycle and can reach p2's city and kill it without p2 ever acting.
    auto *p1 = new Client(ClientConfiguration(), &server);
    connect(p1->agent(), &Agent::rockPaperScissorsRequested, &server, [p1]() { p1->agent()->rockPaperScissors(Data::Rock); });
    auto *p2 = new Client(ClientConfiguration(), &server);
    connect(p2->agent(), &Agent::rockPaperScissorsRequested, &server, [p2]() { p2->agent()->rockPaperScissors(Data::Scissors); });

    // p1's script: buy a knife, walk to p2's city, then slash it. Each action is preceded by a
    // fresh RPS win, so p1 acts once per cycle until p2 dies.
    int step = 0;
    connect(p1->agent(), &Agent::actionRequested, &server, [p1, p2, &step](int) {
        ++step;
        switch (step) {
        case 1:
            p1->agent()->action(Data::BuyKnife, {}, 0);
            break;
        case 2:
            p1->agent()->action(Data::Move, {}, Data::Village);
            break;
        case 3:
            p1->agent()->action(Data::Move, {}, p1->room()->player(p2->objectName())->place());
            break;
        case 4:
            p1->agent()->action(Data::Slash, p2->objectName(), 0);
            break;
        default:
            p1->agent()->action(Data::DoNothing, {}, 0);
            break;
        }
    });

    // Answer the upgrade request with an infeasible UpgradeMaxHp (maxHp has no remaining upgrade
    // because maximumMaxHp == initialMaxHp). The reply is statically valid (one entry within the
    // remainingTimes of 1, and a legal enum), so it survives the decode layer and reaches Logic,
    // where the fallback must replace it.
    connect(p1->agent(), &Agent::upgradeRequested, &server, [p1](int) { p1->agent()->upgrade({Data::UpgradeMaxHp}); });

    // The observable proof: p1 receives the upgrade result, which only happens if the fallback
    // replaced the infeasible reply with a feasible default and the game advanced past the phase.
    int upgradeResults = 0;
    connect(p1->agent(), &Agent::upgradeNotified, &server, [&upgradeResults](const QHash<QString, QList<Data::UpgradeItem>> &) { ++upgradeResults; });

    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p1->objectName()) != nullptr, p1SignsInWithinMs);
    QVERIFY(p2->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p2->room() != nullptr && p2->room()->player(p1->objectName()) != nullptr, p2JoinsTheRoomWithinMs);
    QVERIFY(p1->room()->player(p2->objectName()) != nullptr);

    QTRY_VERIFY_WITH_TIMEOUT(upgradeResults >= 1, upgradeResultArrivesWithinMs);
}

// A player whose socket drops during the upgrade phase must still let the game advance: the
// server's default upgrade reply used to fill every point into UpgradeMaxHp, which
// Logic::upgradeReply rejected once maxHp was maxed out, permanently stalling the upgrade phase
// (D-030 / Qwen 09-03 review finding 1b). 1daf4d2 made defaultReplyUpgrade send an empty list (the
// connection cannot know each stat's remaining-upgrade count), and D-036's fallback then
// auto-spends the absent player's point for them, knife damage first. p1 (Rock, always beating
// p2's Scissors) kills the 1-HP p2 and earns one upgrade point, then drops its socket as the
// upgrade request arrives. The server answers with the deliberately infeasible empty reply,
// Logic's fallback auto-spends the point, the logic advances to the round-over abandonment check,
// and p2 -- still online -- observes the game over. maximumMaxHp == initialMaxHp so the old
// UpgradeMaxHp default would have been infeasible (the exact deadlock this guards against).
void tst_QMdmmNetworking::client_disconnectDuringUpgradeStillAdvances()
{
    // The waits in this case each cover a step with a server in the same process; the whole case
    // takes about 0.2 s here in full. A runner publishes one line for the whole suite and no
    // per-case time -- in run 50876917976 that line reads 49.40 s (windows-latest Release) to
    // 56.08 s (macos-latest Release) -- so the bounds below are estimates, several times anything
    // the local wait costs.

    // p1's loopback connect and its seat in the room.
    constexpr int p1SignsInWithinMs = 5000;
    // p2's loopback connect and its seat in the room with p1.
    constexpr int p2JoinsTheRoomWithinMs = 5000;
    // The game over notice reaching p2 after the fallback spent the dropped player's point.
    constexpr int gameOverArrivesWithinMs = 15000;

    LogicConfiguration conf = LogicConfiguration::defaults();
    conf.setInitialMaxHp(1); // a single 1-damage slash kills the 1-HP victim
    conf.setMaximumMaxHp(1); // maxHp is already maxed out: the old default reply would be infeasible
    conf.setPunishHpModifier(0); // no city-slash self-punish, so p1 survives to earn the point

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16377);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(60);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16377"_s;

    auto *p1 = new Client(ClientConfiguration(), &server);
    connect(p1->agent(), &Agent::rockPaperScissorsRequested, &server, [p1]() { p1->agent()->rockPaperScissors(Data::Rock); });
    auto *p2 = new Client(ClientConfiguration(), &server);
    connect(p2->agent(), &Agent::rockPaperScissorsRequested, &server, [p2]() { p2->agent()->rockPaperScissors(Data::Scissors); });

    int step = 0;
    connect(p1->agent(), &Agent::actionRequested, &server, [p1, p2, &step](int) {
        ++step;
        switch (step) {
        case 1:
            p1->agent()->action(Data::BuyKnife, {}, 0);
            break;
        case 2:
            p1->agent()->action(Data::Move, {}, Data::Village);
            break;
        case 3:
            p1->agent()->action(Data::Move, {}, p1->room()->player(p2->objectName())->place());
            break;
        case 4:
            p1->agent()->action(Data::Slash, p2->objectName(), 0);
            break;
        default:
            p1->agent()->action(Data::DoNothing, {}, 0);
            break;
        }
    });

    // Drop p1's socket as soon as the upgrade request arrives. The server auto-replies with the
    // default upgrade reply (empty = deliberately infeasible, triggering the fallback auto-spend),
    // the logic advances past the upgrade phase, and the round-over abandonment check ends the game
    // for the still-online p2.
    connect(p1->agent(), &Agent::upgradeRequested, &server, [p1]() {
        QTcpSocket *sock = p1->findChild<QTcpSocket *>();
        if (sock != nullptr)
            sock->abort();
    });

    // The observable proof: p2 (still online) receives the game over that only happens if the
    // default upgrade reply advanced the game instead of stalling on the infeasible UpgradeMaxHp.
    bool p2GameOver = false;
    connect(p2->agent(), &Agent::gameOverNotified, &server, [&p2GameOver](const QStringList &) { p2GameOver = true; });

    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p1->objectName()) != nullptr, p1SignsInWithinMs);
    QVERIFY(p2->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p2->room() != nullptr && p2->room()->player(p1->objectName()) != nullptr, p2JoinsTheRoomWithinMs);
    QVERIFY(p1->room()->player(p2->objectName()) != nullptr);

    QTRY_VERIFY_WITH_TIMEOUT(p2GameOver, gameOverArrivesWithinMs);
}

// The transport is chosen by a prefix whitelist on the connect address: qmdmm:// is TCP,
// ws(s):// is WebSocket, a plain string (no "://") is a local socket, and anything else is
// rejected. qmdmms:// is deliberately rejected too: it would silently promise TLS over a
// still-plaintext transport. URI schemes are case-insensitive (RFC 3986), so the prefix is
// matched case-insensitively -- in both directions: a whitelisted scheme stays accepted in
// upper case, and an unknown one stays rejected.
void tst_QMdmmNetworking::socket_addressSchemeWhitelist()
{
    Socket socket;

    QVERIFY(socket.connectToHost(u"qmdmm://localhost:16378"_s));
    QVERIFY(socket.connectToHost(u"ws://localhost:16378"_s));
    QVERIFY(socket.connectToHost(u"wss://localhost:16378"_s));
    QVERIFY(socket.connectToHost(u"QMdmm"_s)); // plain name -> local socket

    // The scheme is case-insensitive (RFC 3986)
    QVERIFY(socket.connectToHost(u"QMDMM://localhost:16378"_s));
    QVERIFY(socket.connectToHost(u"WS://localhost:16378"_s));
    QVERIFY(socket.connectToHost(u"WSS://localhost:16378"_s));

    QVERIFY(!socket.connectToHost(u"qmdmms://localhost:16378"_s));
    QVERIFY(!socket.connectToHost(u"QMDMMS://localhost:16378"_s));
    QVERIFY(!socket.connectToHost(u"http://localhost:16378"_s));
    QVERIFY(!socket.connectToHost(u"ftp://localhost:16378"_s));
}

// The Socket wrapper answers three questions about itself: which transport it drives, whether it
// is in an error state, and what that error is. The accessors sit on top of the transport-specific
// private implementations (one type() per transport), so they are pinned here rather than through a
// live peer: the type follows the address the same way socket_addressSchemeWhitelist pins the
// whitelist, a socket without a transport yet answers TypeUnknown, and setError is a no-op there --
// the guard is the point of the last block, not a detail.
void tst_QMdmmNetworking::socket_accessorsReportTheTransportAndAnyError()
{
    {
        // Client side: the transport is created lazily by connectToHost(), so there is none yet.
        Socket socket;
        QCOMPARE(socket.type(), Socket::TypeUnknown);
        QVERIFY(!socket.error().has_value());
        QVERIFY(!socket.hasError());

        // Nothing to disconnect and nothing to record: a client-side socket that never connected
        // has no transport for the error to live on.
        socket.setError({.code = Socket::ProtocolError, .errorString = u"ignored"_s});
        QVERIFY(!socket.hasError());
    }

    {
        // Server side: the socket wraps a transport that is already there, so the type is known
        // before anything is connected.
        auto *tcp = new QTcpSocket;
        Socket socket(tcp);
        QCOMPARE(socket.type(), Socket::TypeQTcpSocket);
        QVERIFY(!socket.hasError());

        socket.setError({.code = Socket::ProtocolError, .errorString = u"protocol violation"_s});
        QVERIFY(socket.hasError());
        QVERIFY(socket.error().has_value());
        QCOMPARE(socket.error()->code, Socket::ProtocolError);
        QCOMPARE(socket.error()->errorString, u"protocol violation"_s);
    }

    {
        // One client-side socket, three schemes: every transport has to report itself.
        Socket socket;
        QVERIFY(socket.connectToHost(u"qmdmm://localhost:16380"_s));
        QCOMPARE(socket.type(), Socket::TypeQTcpSocket);
        QVERIFY(socket.connectToHost(u"QMdmmNetworkingTest"_s));
        QCOMPARE(socket.type(), Socket::TypeQLocalSocket);
        QVERIFY(socket.connectToHost(u"ws://localhost:16380"_s));
        QCOMPARE(socket.type(), Socket::TypeQWebSocket);
    }
}

// Speaking is a client-bound notify the server does not interpret: the client hands the text to
// its own agent, the connection encodes it for the wire, the server passes it straight to the
// agent, and the room broadcasts it to every agent in it -- which each receiving connection turns
// back into a wire packet. The receiving client then decodes it. Driven end-to-end through the
// public Server / Client API (the two-client shape the managed-state case uses); the room is left
// not full so no game traffic rides along with the speak.
void tst_QMdmmNetworking::client_speakReachesTheOtherPlayer()
{
    // The waits in this case each cover a step with a server in the same process; the whole case
    // takes about 0.2 s here in full. A runner publishes one line for the whole suite and no
    // per-case time -- in run 50876917976 that line reads 49.40 s (windows-latest Release) to
    // 56.08 s (macos-latest Release) -- so the bounds below are estimates, several times anything
    // the local wait costs.

    // p1's loopback connect and its seat in the room.
    constexpr int p1SignsInWithinMs = 5000;
    // p2's loopback connect and its seat in the room with p1.
    constexpr int p2JoinsTheRoomWithinMs = 5000;
    // The spoken text reaching p2.
    constexpr int spokenTextArrivesWithinMs = 5000;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(3);
    serverConf.setTcpPort(16380);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(60);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16380"_s;

    auto *p1 = new Client(ClientConfiguration(), &server);
    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p1->objectName()) != nullptr, p1SignsInWithinMs);

    auto *p2 = new Client(ClientConfiguration(), &server);
    QVERIFY(p2->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p2->room() != nullptr && p2->room()->player(p1->objectName()) != nullptr, p2JoinsTheRoomWithinMs);

    // p2 learns about the speaker before it can hear anything from them (the receiver drops a
    // speak whose speaker it does not know), so the wait above is part of the case, not preamble.
    QString heardFrom;
    QString heardWhat;
    connect(p2->agent(), &Agent::speakNotified, &server, [&heardFrom, &heardWhat](const QString &playerName, const QString &content) {
        heardFrom = playerName;
        heardWhat = content;
    });

    p1->agent()->speak(u"hello there"_s);

    QTRY_COMPARE_WITH_TIMEOUT(heardFrom, p1->objectName(), spokenTextArrivesWithinMs);
    QCOMPARE(heardWhat, u"hello there"_s);
}

// A socket error travels as a signal argument, and a listener is free to ask for that call to be
// queued rather than delivered in place -- which a queued connection can only do when the type is
// known to the meta type system. The Q_DECLARE_METATYPE at the bottom of qmdmmsocket.h is what
// declares it so, and that declaration is what puts a QMetaTypeId<Socket::Error> there to ask:
// take it away and the line below stops compiling, which is the guard this case really rests on.
// What it adds at run time is the trip a queued connection would put the value through, and the
// id being a real one. Nothing else in the tree ever asks, so the reading is this case's alone.
void tst_QMdmmNetworking::socketError_isRegisteredAsAMetatype()
{
    const int id = QMetaTypeId<Socket::Error>::qt_metatype_id();
    QVERIFY(id != QMetaType::UnknownType);

    // Asking for the id is what registers the type; the value then has to survive the trip a
    // queued connection puts it through.
    const Socket::Error error {.code = Socket::ProtocolError, .errorString = u"keep me whole"_s};
    const QVariant carried = QVariant::fromValue(error);
    QCOMPARE(carried.metaType().id(), id);

    const Socket::Error back = carried.value<Socket::Error>();
    QCOMPARE(back.code, Socket::ProtocolError);
    QCOMPARE(back.errorString, u"keep me whole"_s);
}

// A packet the client knows the kind of but cannot make sense of is a protocol error, and every
// inbound kind says so for itself: each request and each notify has one parser, and a parser that
// walks away from a payload still has to report it -- the guard each of them arms at entry marks
// the socket errored and drops the connection (see ONERRPRINTJSON). The table below has one row
// per parsable kind, each fed a value of the wrong shape, so what answers in every row is that
// guard rather than any of the field checks behind it.
//
// The value is written straight onto a raw TCP server's accepted socket: the public Client API has
// no "send arbitrary packet" entry point, and only a peer that skips the protocol layer can put a
// wrong-shaped value on the wire. Each row gets its own connection, because the drop ends the one
// it happens on. The tables are the source of the kinds: every entry in ClientP's request and
// notify callback tables appears here except the three payload-less notifies (game start / round
// start / round over -- they take no value, so they have no guard to answer with) and the one
// whose operation side is still unimplemented.
void tst_QMdmmNetworking::client_dropsOnAnUnparseablePacket_data()
{
    QTest::addColumn<int>("type");
    QTest::addColumn<int>("id");
    QTest::addColumn<bool>("reported");
    QTest::addColumn<QString>("what");

    // The four requests the server sends to the client. Each is dropped by its own parser's guard,
    // so the client's "connection lost" notice is what a listener sees.
    QTest::newRow("request-rock-paper-scissors") << int(Protocol::TypeRequest) << int(Protocol::RequestRockPaperScissors) << true << u"rock-paper-scissors request"_s;
    QTest::newRow("request-action-order") << int(Protocol::TypeRequest) << int(Protocol::RequestActionOrder) << true << u"action-order request"_s;
    QTest::newRow("request-action") << int(Protocol::TypeRequest) << int(Protocol::RequestAction) << true << u"action request"_s;
    QTest::newRow("request-upgrade") << int(Protocol::TypeRequest) << int(Protocol::RequestUpgrade) << true << u"upgrade request"_s;

    // The notifies a server or an agent sends to the client.
    QTest::newRow("notify-pong") << int(Protocol::TypeNotify) << int(Protocol::NotifyPongServer) << true << u"pong"_s;
    QTest::newRow("notify-version") << int(Protocol::TypeNotify) << int(Protocol::NotifyVersion) << true << u"version"_s;
    QTest::newRow("notify-configuration") << int(Protocol::TypeNotify) << int(Protocol::NotifyConfiguration) << true << u"logic configuration"_s;
    QTest::newRow("notify-agent-state-changed") << int(Protocol::TypeNotify) << int(Protocol::NotifyAgentStateChanged) << true << u"agent state change"_s;
    QTest::newRow("notify-player-added") << int(Protocol::TypeNotify) << int(Protocol::NotifyPlayerAdded) << true << u"player added"_s;
    QTest::newRow("notify-player-removed") << int(Protocol::TypeNotify) << int(Protocol::NotifyPlayerRemoved) << true << u"player removed"_s;
    QTest::newRow("notify-rock-paper-scissors") << int(Protocol::TypeNotify) << int(Protocol::NotifyRockPaperScissors) << true << u"rock-paper-scissors result"_s;
    QTest::newRow("notify-action-order") << int(Protocol::TypeNotify) << int(Protocol::NotifyActionOrder) << true << u"action-order result"_s;
    QTest::newRow("notify-action") << int(Protocol::TypeNotify) << int(Protocol::NotifyAction) << true << u"action result"_s;
    QTest::newRow("notify-upgrade") << int(Protocol::TypeNotify) << int(Protocol::NotifyUpgrade) << true << u"upgrade result"_s;
    QTest::newRow("notify-spoken") << int(Protocol::TypeNotify) << int(Protocol::NotifySpoken) << true << u"spoken text"_s;
    // The odd one out: notifyGameOver tears the connection down itself before it looks at the
    // payload, and it does not put the client on the reconnect path, so no "connection lost" is
    // announced -- the end state is a client that is simply no longer connected.
    QTest::newRow("notify-game-over") << int(Protocol::TypeNotify) << int(Protocol::NotifyGameOver) << false << u"game over"_s;
}

void tst_QMdmmNetworking::client_dropsOnAnUnparseablePacket()
{
    // The waits in this case each cover the client's reaction to the wrong-shaped payload; a row
    // takes about 0.03 s here and the rows together about 0.45 s. A runner publishes one line for
    // the whole suite and no per-case time -- in run 50876917976 that line reads 49.40 s
    // (windows-latest Release) to 56.08 s (macos-latest Release) -- so the bounds below are
    // estimates, several times anything the local wait costs.

    // The connection lost notice arriving for a row that reports one.
    constexpr int connectionLostWithinMs = 5000;
    // The client ending its connection for the row that does not announce the loss.
    constexpr int disconnectWithinMs = 5000;

    QFETCH(int, type);
    QFETCH(int, id);
    QFETCH(bool, reported);
    QFETCH(QString, what);

    // A string is the wrong shape whichever parser reads it: the request parsers want a number or
    // an object, the notify parsers want an object or an array.
    const QJsonValue payload(u"not what this kind carries"_s);
    const Packet packet = type == int(Protocol::TypeRequest) ? Packet(static_cast<Protocol::PacketType>(type), static_cast<Protocol::RequestId>(id), payload)
                                                             : Packet(static_cast<Protocol::NotifyId>(id), payload);

    QTcpServer rawServer;
    QVERIFY(rawServer.listen(QHostAddress::LocalHost, 0));

    bool sent = false;
    QObject::connect(&rawServer, &QTcpServer::newConnection, &rawServer, [&rawServer, &sent, &packet]() {
        QTcpSocket *sock = rawServer.nextPendingConnection();
        // One packet per connection: the first one is the end of it.
        if (sent)
            return;
        sent = true;
        sock->write(packet.serialize().append('\n'));
        sock->flush();
    });

    const QString host = u"qmdmm://127.0.0.1:%1"_s.arg(rawServer.serverPort());

    auto *client = new Client(ClientConfiguration(), &rawServer);
    bool connectionLost = false;
    connect(client, &Client::socketConnectionLost, &rawServer, [&connectionLost](const QString &) { connectionLost = true; });

    QVERIFY(client->connectToHost(host, Data::StateOnline));

    if (reported) {
        QVERIFY2(QTest::qWaitFor([&connectionLost]() { return connectionLost; }, connectionLostWithinMs),
                 qPrintable(u"the client kept the connection after a %1 it cannot parse"_s.arg(what)));
    } else {
        QVERIFY2(QTest::qWaitFor([client]() { return !client->isConnected(); }, disconnectWithinMs),
                 qPrintable(u"the client kept the connection after a %1 it cannot parse"_s.arg(what)));
        // The odd one out tears its connection down before it even looks at the payload, and it
        // detaches the socket's signals on the way, so its drop is never announced as a connection
        // loss. Had the packet been turned away by the client's unknown-kind fallback instead, the
        // listener above would have heard it -- this is what tells the two apart.
        QVERIFY(!connectionLost);
    }
}

// The configuration notify is a pair -- the rules under "logic", the session settings under
// "session" -- and a receiver handed anything else must commit neither half. A flat payload is the
// shape this client accepted before the pair landed: its rules parser skips the keys it does not
// know and answers the rest from defaults, so the game would be played by default rules on the
// client while the server played by the ones it configured, and nothing on the wire would say so.
// The guard turns that into a reported protocol error instead, which is what the connection drop in
// the row carrying one flat object is.
//
// Written onto a raw TCP server's accepted socket for the same reason the case above does: only a
// peer that skips the protocol layer can put a shape on the wire that the server never builds. Every
// row is the same packet in the shape it is about, so what differs between them is the shape. The
// row carrying the pair is the positive control for the others -- it reads the mirror and finds both
// halves there, which a receiver that dropped every configuration would not -- and the row carrying
// the rules without the session is what tells "read both, then commit" from "commit as one goes":
// the rules under their key parse on their own, so a receiver that committed before reading the
// second half would leave them in the mirror.
void tst_QMdmmNetworking::client_dropsOnAConfigurationThatIsNotAPair_data()
{
    QTest::addColumn<bool>("asAPair");
    QTest::addColumn<bool>("flat");

    QTest::newRow("the pair") << true << false;
    QTest::newRow("one flat object") << false << true;
    QTest::newRow("the rules without the session") << false << false;
}

void tst_QMdmmNetworking::client_dropsOnAConfigurationThatIsNotAPair()
{
    // The waits in this case each cover the client's handling of the configuration shape; a row
    // takes about 0.03 s here and the rows together about 0.09 s. A runner publishes one line for
    // the whole suite and no per-case time -- in run 50876917976 that line reads 49.40 s
    // (windows-latest Release) to 56.08 s (macos-latest Release) -- so the bounds below are
    // estimates, several times anything the local wait costs.

    // The connection lost notice arriving for a payload that is not a pair.
    constexpr int connectionLostWithinMs = 5000;
    // The pair landing in the mirror room.
    constexpr int pairLandsWithinMs = 5000;

    QFETCH(bool, asAPair);
    QFETCH(bool, flat);

    // Values the receiver does not start with, so the reading is of what the packet carried rather
    // than of what the room held before it.
    LogicConfiguration conf = LogicConfiguration::defaults();
    conf.setInitialMaxHp(7);

    SessionConfiguration session = SessionConfiguration::defaults();
    session.setPlayerNumPerRoom(4);

    QJsonObject payload;
    if (asAPair) {
        payload.insert(u"logic"_s, QJsonObject(conf));
        payload.insert(u"session"_s, QJsonObject(session));
    } else if (flat) {
        // The rules on their own, which is the shape this receiver used to be handed.
        payload = QJsonObject(conf);
    } else {
        payload.insert(u"logic"_s, QJsonObject(conf));
    }
    const Packet packet(Protocol::NotifyConfiguration, payload);

    QTcpServer rawServer;
    QVERIFY(rawServer.listen(QHostAddress::LocalHost, 0));

    bool sent = false;
    QObject::connect(&rawServer, &QTcpServer::newConnection, &rawServer, [&rawServer, &sent, &packet]() {
        QTcpSocket *sock = rawServer.nextPendingConnection();
        if (sent)
            return;
        sent = true;
        sock->write(packet.serialize().append('\n'));
        sock->flush();
    });

    const QString host = u"qmdmm://127.0.0.1:%1"_s.arg(rawServer.serverPort());

    auto *client = new Client(ClientConfiguration(), &rawServer);
    bool connectionLost = false;
    connect(client, &Client::socketConnectionLost, &rawServer, [&connectionLost](const QString &) { connectionLost = true; });

    QVERIFY(client->connectToHost(host, Data::StateOnline));

    if (!asAPair) {
        QVERIFY2(QTest::qWaitFor([&connectionLost]() { return connectionLost; }, connectionLostWithinMs),
                 "the client kept the connection after a configuration that is not a pair");
        // Neither half is committed: the room still answers what it answered before, so a payload the
        // guard turns away cannot leave the mirror playing by half of it.
        QVERIFY(client->room()->logicConfiguration().initialMaxHp() != conf.initialMaxHp());
        QVERIFY(client->room()->sessionConfiguration().playerNumPerRoom() != session.playerNumPerRoom());
        return;
    }

    // The pair lands whole: both halves are in the mirror, and the connection is still up.
    QVERIFY2(QTest::qWaitFor([client, &conf]() { return client->room()->logicConfiguration().initialMaxHp() == conf.initialMaxHp(); }, pairLandsWithinMs),
             "the rules never reached the mirror room");
    QCOMPARE(client->room()->sessionConfiguration().playerNumPerRoom(), session.playerNumPerRoom());
    QVERIFY(!connectionLost);
    QVERIFY(client->isConnected());
}

// A client that neither replies nor gives up is treated as gone: when a request goes out, the
// server arms a single-shot timer for (requestTimeout + the grace period); firing it disconnects
// the socket and applies the default reply, so the logic keeps advancing instead of waiting on
// the silent player forever. Driven end-to-end through the public Server / Client API: two
// clients join, the first RPS request goes out, both stay silent, and the connection loss each
// client reports is the proof it happened.
//
// The timer is fired early rather than waited on: with a non-zero requestTimeout the deadline is
// requestTimeout + grace, which is 75 s at the least (grace is 60 s and the smallest non-zero
// requestTimeout is 15), and the grace period is a private static of ServerConnectionP -- a *P
// type this test cannot link against under QMDMM_EXPORT_PRIVATE=NO. The object tree is the way
// in, since the live connection objects hang off the Server. Only the wait is shortened;
// timer -> requestTimeout -> the socket error the client sees is the real path.
//
// The sibling case server_zeroRequestTimeoutNeverArmsTheTimer covers the other half: at 0 the
// timer is never armed, so no amount of silence ends the wait.
void tst_QMdmmNetworking::server_requestTimeoutDisconnectsASilentClient()
{
    // The waits in this case each cover a step with the server in the same process; the whole
    // case takes about 0.1 s here in full. A runner publishes one line for the whole suite and no
    // per-case time -- in run 50876917976 that line reads 49.40 s (windows-latest Release) to
    // 56.08 s (macos-latest Release) -- so the bounds below are estimates, several times anything
    // the local wait costs.

    // The request reaching p1, which tells the case the request timer is armed.
    constexpr int requestArrivesWithinMs = 5000;
    // p1 learning that its connection was closed after the timer fired.
    constexpr int p1ConnectionLostWithinMs = 5000;
    // p2 learning that its connection was closed after the timer fired.
    constexpr int p2ConnectionLostWithinMs = 5000;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16369);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(15); // a non-zero timeout: the request timer is armed

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16369"_s;

    auto *p1 = new Client(ClientConfiguration(), &server);
    auto *p2 = new Client(ClientConfiguration(), &server);

    // Neither client answers: no reply slot is wired, so the server's request timer is what ends
    // the wait. p1 hearing the RPS request is how the test knows the timer has been armed.
    int requestsSeen = 0;
    connect(p1->agent(), &Agent::rockPaperScissorsRequested, &server, [&requestsSeen]() { ++requestsSeen; });

    int p1Lost = 0;
    connect(p1, &Client::socketConnectionLost, &server, [&p1Lost](const QString &) { ++p1Lost; });
    int p2Lost = 0;
    connect(p2, &Client::socketConnectionLost, &server, [&p2Lost](const QString &) { ++p2Lost; });

    QVERIFY(p1->connectToHost(host, Data::StateOnlineBot));
    QVERIFY(p2->connectToHost(host, Data::StateOnline));

    // p2 fills the room, the game starts, and the first RPS request goes out to both.
    QTRY_VERIFY_WITH_TIMEOUT(requestsSeen >= 1, requestArrivesWithinMs);

    // Fire every live connection's request timer. The class name is spelled out because the type
    // itself is private to the library; findChildren still hands over the live objects, and each of
    // them owns the request timer plus the silence deadline. The request timer is asked for by
    // name, so firing the silence deadline instead -- which would test the heartbeat rather than
    // the timer this case is about -- is not something this loop can do.
    int fired = 0;
    const QList<QObject *> children = server.findChildren<QObject *>();
    for (QObject *child : children) {
        if (!QString::fromLatin1(child->metaObject()->className()).endsWith(u"ServerConnectionP"_s))
            continue;
        QTimer *requestTimer = child->findChild<QTimer *>(u"request"_s);
        QVERIFY2(requestTimer != nullptr, "the connection has no request timer");
        ++fired;
        requestTimer->setInterval(0);
        requestTimer->start();
    }
    QCOMPARE(fired, 2);

    QTRY_VERIFY_WITH_TIMEOUT(p1Lost >= 1, p1ConnectionLostWithinMs);
    QTRY_VERIFY_WITH_TIMEOUT(p2Lost >= 1, p2ConnectionLostWithinMs);
}

// A requestTimeout of 0 means the request timer is never armed: the server waits on a reply for as
// long as the client takes, however long its silence lasts (feedback 86). The observable is that
// timer itself. It is not the whole of the connection's silence handling -- the heartbeat deadline
// below judges silence independently and stays armed at 0 -- which is why this case asks for the
// request timer by name rather than taking whatever timer happens to be there.
// Driven the same way as the sibling case above, through the public Server / Client API with both
// clients staying silent; the request going out proves the connection walked the normal request
// path.
void tst_QMdmmNetworking::server_zeroRequestTimeoutNeverArmsTheTimer()
{
    // The wait in this case covers the first RPS request going out to both clients once the game
    // starts; the whole case takes about 0.56 s here in full (most of that the fixed pause at the
    // end). A runner publishes one line for the whole suite and no per-case time -- in run
    // 51148371907 that line reads 49.04 s (windows-latest Release) to 63.75 s (macos-latest
    // MinSizeRel) -- so the bound below is an estimate, several times anything the local wait
    // costs.
    constexpr int requestGoesOutWithinMs = 5000;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16381);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(0); // no timeout at all: the request timer stays unarmed

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16381"_s;

    auto *p1 = new Client(ClientConfiguration(), &server);
    auto *p2 = new Client(ClientConfiguration(), &server);

    // Neither client answers; p1 hearing the RPS request is how the test knows the request went
    // over the wire.
    int requestsSeen = 0;
    connect(p1->agent(), &Agent::rockPaperScissorsRequested, &server, [&requestsSeen]() { ++requestsSeen; });

    int p1Lost = 0;
    connect(p1, &Client::socketConnectionLost, &server, [&p1Lost](const QString &) { ++p1Lost; });
    int p2Lost = 0;
    connect(p2, &Client::socketConnectionLost, &server, [&p2Lost](const QString &) { ++p2Lost; });

    QVERIFY(p1->connectToHost(host, Data::StateOnlineBot));
    QVERIFY(p2->connectToHost(host, Data::StateOnline));

    // p2 fills the room, the game starts, and the first RPS request goes out to both.
    QTRY_VERIFY_WITH_TIMEOUT(requestsSeen >= 1, requestGoesOutWithinMs);

    // With the timeout off the request timer of every live connection must be unarmed. It is asked
    // for by name, so the silence deadline this connection also owns -- which stays armed at 0 --
    // cannot be mistaken for it. The class name is spelled out because the type itself is private
    // to the library.
    int connections = 0;
    const QList<QObject *> children = server.findChildren<QObject *>();
    for (QObject *child : children) {
        if (!QString::fromLatin1(child->metaObject()->className()).endsWith(u"ServerConnectionP"_s))
            continue;
        QTimer *requestTimer = child->findChild<QTimer *>(u"request"_s);
        QVERIFY2(requestTimer != nullptr, "the connection has no request timer");
        ++connections;
        QVERIFY(!requestTimer->isActive());
    }
    QCOMPARE(connections, 2);

    // Nothing else ends the wait either: the clients stay silent and the server keeps their
    // connections open.
    QTest::qWait(500);
    QCOMPARE(p1Lost, 0);
    QCOMPARE(p2Lost, 0);
}

// One packet is one line, so a peer that has sent a packet's worth of bytes without ever ending a
// line is not speaking the protocol. The server must not hold an unbounded amount of such data:
// every socket carries a bound on one packet (ServerConfiguration::maximumPacketSize, which starts
// at Socket::DefaultMaximumPacketSize for everyone), the bound is handed to the transport's own
// read buffer so a peer cannot grow the process past it, and reaching it ends the connection with
// a ProtocolError -- the error any other unusable packet gets -- instead of waiting for a line that
// may never come.
//
// Driven over a raw QTcpSocket: a Client would frame the packets itself, and the framing is exactly
// what is under test. A normal packet goes out over that same connection and configuration just
// before the flood and comes back answered, which is what says the bound is what turns the flood
// away rather than something about this server being unable to talk at all.
//
// The process' own memory is deliberately not measured here: that would take a platform-specific
// high-water read (getrusage) whose baseline is polluted by every other case in this binary, and it
// could only ever confirm what the bound already guarantees structurally. Pinned instead are the
// bound itself -- a small constant by default, so no single socket can hold more than that -- and
// the observable consequence of reaching it.
void tst_QMdmmNetworking::server_givesUpOnAPeerThatNeverEndsAPacket()
{
    // The waits in this case each cover a step with the server in the same process; the whole case
    // takes about 0.04 s here in full. A runner publishes one line for the whole suite and no
    // per-case time -- in run 51148371907 that line reads 49.04 s (windows-latest Release) to
    // 63.75 s (macos-latest MinSizeRel) -- so the bounds below are estimates, several times
    // anything the local wait costs.

    // The raw peer's loopback connect to the server.
    constexpr int peerConnectsWithinMs = 5000;
    // The pong answering the control ping over that connection.
    constexpr int pongArrivesWithinMs = 5000;
    // The server dropping the connection once the unterminated flood outgrew the bound.
    constexpr int floodTurnedAwayWithinMs = 10000;

    // The framing layer's own starting bound: it is what every socket uses unless a server lowers
    // it, so this is the number that caps a socket's memory. Small on purpose, not a placeholder.
    {
        Socket socket;
        QCOMPARE(socket.maximumPacketSize(), Socket::DefaultMaximumPacketSize);
        QCOMPARE(Socket::DefaultMaximumPacketSize, 1024 * 1024);
    }

    LogicConfiguration conf = LogicConfiguration::defaults();

    const int packetSizeBound = 64 * 1024;

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setTcpPort(16384);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(0); // nothing but the framing bound may end this connection
    serverConf.setMaximumPacketSize(packetSizeBound);

    // The dropped flag is written from a lambda whose context is the peer socket below: that socket
    // is a child of the server, and destroying the server deletes the socket, which emits one last
    // disconnected and runs the lambda. Declared before the server, the flag is destroyed after it,
    // so that last write lands in storage that is still alive; declared where it is used, it would
    // already be gone (AddressSanitizer calls that stack-use-after-scope).
    bool dropped = false;

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    // A raw peer: it speaks the wire format by hand and never signs in, so from the server's point
    // of view it stays a bare connection -- no room and no game traffic are involved.
    auto *peer = new QTcpSocket(&server);
    peer->connectToHost(QHostAddress::LocalHost, 16384);
    QVERIFY(peer->waitForConnected(peerConnectsWithinMs));

    // The control: a normal packet, over this very connection. A server-bound ping comes back as a
    // pong, so the answer proves the server framed the line and dispatched it -- the same path the
    // flood below is expected to be turned away from.
    peer->write(QMdmmCore::Packet(QMdmmCore::Protocol::NotifyPingServer, QJsonValue(qint64(1))).serialize().append('\n'));
    peer->flush();

    bool pongSeen = false;
    QVERIFY2(QTest::qWaitFor(
                 [peer, &pongSeen]() {
                     while (peer->canReadLine()) {
                         const QMdmmCore::Packet packet = QMdmmCore::Packet::fromJson(peer->readLine());
                         if (packet.type() == QMdmmCore::Protocol::TypeNotify && packet.notifyId() == QMdmmCore::Protocol::NotifyPongServer)
                             pongSeen = true;
                     }
                     return pongSeen;
                 },
                 pongArrivesWithinMs),
             "the server never answered a normal packet, so this connection was not usable to begin with");

    // The flood: far more than the bound, and not a single line ending anywhere in it.
    QObject::connect(peer, &QAbstractSocket::disconnected, peer, [&dropped]() { dropped = true; });

    peer->write(QByteArray(packetSizeBound * 8, 'x'));
    peer->flush();

    QVERIFY2(QTest::qWaitFor([&dropped]() { return dropped; }, floodTurnedAwayWithinMs),
             "the server kept a peer that never ended a packet connected, so it was buffering without a bound");

    // The server side records why. The peer never signed in, so the connection object is still
    // there to be asked; it never went through any of the game paths that would report this.
    const QList<Socket *> serverSockets = server.findChildren<Socket *>();
    QCOMPARE(serverSockets.size(), 1);

    const auto serverError = serverSockets.first()->error();
    QVERIFY2(serverError.has_value(), "the server dropped the connection without recording a reason");
    QCOMPARE(serverError->code, Socket::ProtocolError);
}

// The bound above is about the transport holding no more than one packet's worth of data, and a
// WebSocket does not frame packets with newlines: it delivers one message per packet. So the bound
// has nowhere to go unless it is handed to the WebSocket layer itself -- left alone, a peer can make
// the server assemble a message of any size, and the packet layer only gets a say once the whole
// message is already in memory.
//
// The control is a normal packet over the same connection, answered: that says the connection speaks
// the protocol, so what turns the flood away below is the bound and not a server unable to talk. The
// flood is a packet the packet layer would otherwise accept -- a well-formed ping whose size comes
// from its padding -- so a run that lost the bound fails on the answer it should never have given,
// not only on a connection that stays open.
void tst_QMdmmNetworking::server_givesUpOnAnOversizedWebSocketMessage()
{
    // The waits in this case each cover a step with the server in the same process; the whole case
    // takes about 0.15 s here in full. A runner publishes one line for the whole suite and no
    // per-case time -- in run 51148371907 that line reads 49.04 s (windows-latest Release) to
    // 63.75 s (macos-latest MinSizeRel) -- so the bounds below are estimates, several times
    // anything the local wait costs.

    // The WebSocket peer reaching the server.
    constexpr int peerConnectsWithinMs = 5000;
    // The pong answering the control ping over that connection.
    constexpr int pongArrivesWithinMs = 5000;
    // The server dropping the WebSocket once the oversized message outgrew the bound.
    constexpr int floodTurnedAwayWithinMs = 10000;

    LogicConfiguration conf = LogicConfiguration::defaults();

    const int packetSizeBound = 64 * 1024;

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setTcpEnabled(false);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(true);
    serverConf.setWebsocketPort(16393);
    serverConf.setRequestTimeout(0); // nothing but the framing bound may end this connection
    serverConf.setSignInTimeout(60); // the peer stays a bare connection on purpose
    serverConf.setMaximumPacketSize(packetSizeBound);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    // The dropped flag is written from a lambda whose context is the peer socket below: destroying
    // the socket emits disconnected, which runs the lambda. Declared before the socket, the flag is
    // destroyed after it, so the write from that emission lands in storage that is still alive;
    // declared where it is used, it would already be gone (AddressSanitizer calls that
    // stack-use-after-scope).
    bool dropped = false;

    QWebSocket peer;

    int pongs = 0;
    QObject::connect(&peer, &QWebSocket::binaryMessageReceived, &peer, [&pongs](const QByteArray &arr) {
        const QMdmmCore::Packet packet = QMdmmCore::Packet::fromJson(arr);
        if (packet.type() == Protocol::TypeNotify && packet.notifyId() == Protocol::NotifyPongServer)
            ++pongs;
    });

    bool connected = false;
    QObject::connect(&peer, &QWebSocket::connected, &peer, [&connected]() { connected = true; });

    peer.open(QUrl(u"ws://localhost:16393"_s));
    QVERIFY2(QTest::qWaitFor([&connected]() { return connected; }, peerConnectsWithinMs), "the peer never reached the server");

    peer.sendBinaryMessage(QMdmmCore::Packet(Protocol::NotifyPingServer, QJsonValue(qint64(1))).serialize());
    QVERIFY2(QTest::qWaitFor([&pongs]() { return pongs >= 1; }, pongArrivesWithinMs), "the server never answered a normal packet, so this connection was not usable to begin with");

    // Well over the bound, and a packet in every other respect: the padding is an unknown key, which
    // decoding preserves and otherwise ignores.
    QJsonObject padding;
    padding.insert(u"padding"_s, QString(packetSizeBound, QLatin1Char('x')));
    const QByteArray flood = QMdmmCore::Packet(Protocol::NotifyPingServer, padding).serialize();
    QVERIFY2(flood.size() > packetSizeBound, "the flood did not outgrow the bound, so this case would not test it");

    QObject::connect(&peer, &QWebSocket::disconnected, &peer, [&dropped]() { dropped = true; });

    peer.sendBinaryMessage(flood);

    QVERIFY2(QTest::qWaitFor([&dropped]() { return dropped; }, floodTurnedAwayWithinMs),
             "the server kept a peer whose message outgrew the bound connected, so it was assembling a message without a bound");

    // The flood never became a packet: the transport dropped it before the packet layer could answer
    // it, which is the difference between a bound and a peer that simply went away.
    QCOMPARE(pongs, 1);
}

// The read-only status snapshot reports how many rooms exist, how many of them are running a game,
// and how many players are online. Driven end-to-end through the public Server / Client API: a
// three-person room with two players signed in is still recruiting, so "games" stays 0, and the
// third sign-in fills the room, which is when the game starts. The snapshot is also read before
// anyone connects, where all three counts have to be zero.
void tst_QMdmmNetworking::server_statusReportsRoomsGamesAndPlayers()
{
    // The waits in this case each cover a client's loopback connect and its seat in the room; the
    // whole case takes about 0.16 s here in full. A runner publishes one line for the whole suite
    // and no per-case time -- in run 51148371907 that line reads 49.04 s (windows-latest Release)
    // to 63.75 s (macos-latest MinSizeRel) -- so the bounds below are estimates, several times
    // anything the local wait costs.

    // p1's connect and its seat in the room.
    constexpr int p1SignsInWithinMs = 5000;
    // p2's connect and its seat in the room with p1.
    constexpr int p2JoinsTheRoomWithinMs = 5000;
    // p3's connect and its seat, which fills the room and starts the game.
    constexpr int p3SignsInWithinMs = 5000;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(3); // 3-person room: two players leave it still recruiting
    serverConf.setTcpPort(16382);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(0); // the bots stay silent; a 0 timeout leaves them connected

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const auto statusCount = [&server](const QString &key) { return server.status().value(key).toInt(); };

    // Nothing has connected yet.
    QCOMPARE(statusCount(u"rooms"_s), 0);
    QCOMPARE(statusCount(u"games"_s), 0);
    QCOMPARE(statusCount(u"players"_s), 0);

    const QString host = u"qmdmm://localhost:16382"_s;

    auto *p1 = new Client(ClientConfiguration(), &server);
    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr, p1SignsInWithinMs);

    auto *p2 = new Client(ClientConfiguration(), &server);
    QVERIFY(p2->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p2->room() != nullptr && p2->room()->player(p1->objectName()) != nullptr, p2JoinsTheRoomWithinMs);

    // One room, two players online, and no game yet -- the room is not full.
    QTRY_COMPARE(statusCount(u"rooms"_s), 1);
    QTRY_COMPARE(statusCount(u"players"_s), 2);
    QCOMPARE(statusCount(u"games"_s), 0);

    auto *p3 = new Client(ClientConfiguration(), &server);
    QVERIFY(p3->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p3->room() != nullptr, p3SignsInWithinMs);

    // The room is full now, which is when the game starts. Still a single room, still three players.
    QTRY_COMPARE(statusCount(u"games"_s), 1);
    QCOMPARE(statusCount(u"rooms"_s), 1);
    QTRY_COMPARE(statusCount(u"players"_s), 3);

    // A player who drops while the game is running keeps their seat, so the room stays full and the
    // game stays counted; they simply stop being online, which is what the player count reports.
    p3->disconnectFromHost();
    QTRY_COMPARE(statusCount(u"players"_s), 2);
    QCOMPARE(statusCount(u"games"_s), 1);
    QCOMPARE(statusCount(u"rooms"_s), 1);
}

// The per-room half of the snapshot: one entry per room, each carrying the room's own id, how many
// of its players are online and how many rounds it has started. It is read beside the three counts,
// not instead of them -- the point of the two cases together is that both readings come from one
// snapshot: the entries' player counts add up to the top-level total, and the counts keep the shape
// they had before the list existed.
//
// Two rooms are built here on purpose. The first fills up and runs its game in the background while
// the server recruits for the second, which is exactly the state the list exists to show: the
// earlier room has a round behind it and the recruiting one has none. Ids come from one counter, so
// the list is ordered by them, and an id that moved between readings would mean the entry was not
// describing a room but a position.
void tst_QMdmmNetworking::server_statusListsEachRoom()
{
    // The waits in this case each cover a client's loopback connect and its seat in the room; the
    // whole case takes about 0.16 s here in full. A runner publishes one line for the whole suite
    // and no per-case time -- in run 51148371907 that line reads 49.04 s (windows-latest Release)
    // to 63.75 s (macos-latest MinSizeRel) -- so the bounds below are estimates, several times
    // anything the local wait costs.

    // p1's connect and its seat in the room.
    constexpr int p1SignsInWithinMs = 5000;
    // p2's connect and its seat in the room with p1.
    constexpr int p2JoinsTheRoomWithinMs = 5000;
    // p3's connect and its seat, which fills the room and starts its first round.
    constexpr int p3SignsInWithinMs = 5000;
    // p4's connect and its seat in the second room the server is recruiting.
    constexpr int p4JoinsTheSecondRoomWithinMs = 5000;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(3);
    serverConf.setTcpPort(16394);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(0); // the clients stay silent; a 0 timeout leaves them connected

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const auto roomEntries = [&server]() { return server.status().value(u"roomList"_s).toArray(); };

    // Nothing has connected yet: the list is there and empty, rather than absent. A key that only
    // appeared once a room existed would make the first reading of a fresh server a parse error for
    // whoever reads it strictly.
    QVERIFY(server.status().value(u"roomList"_s).isArray());
    QCOMPARE(roomEntries().size(), 0);

    const QString host = u"qmdmm://localhost:16394"_s;

    auto *p1 = new Client(ClientConfiguration(), &server);
    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr, p1SignsInWithinMs);

    auto *p2 = new Client(ClientConfiguration(), &server);
    QVERIFY(p2->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p2->room() != nullptr && p2->room()->player(p1->objectName()) != nullptr, p2JoinsTheRoomWithinMs);

    // One room, still recruiting: two seats taken, no round begun yet.
    QTRY_COMPARE(roomEntries().size(), 1);
    const std::uint32_t firstRoomId = static_cast<std::uint32_t>(roomEntries().at(0).toObject().value(u"id"_s).toInteger());
    QVERIFY2(firstRoomId != 0, "a room was listed without an identity");
    QCOMPARE(roomEntries().at(0).toObject().value(u"players"_s).toInt(), 2);
    QCOMPARE(roomEntries().at(0).toObject().value(u"rounds"_s).toInt(), 0);

    // The third sign-in fills the room, which is when its first round begins.
    auto *p3 = new Client(ClientConfiguration(), &server);
    QVERIFY(p3->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p3->room() != nullptr, p3SignsInWithinMs);

    QTRY_COMPARE(roomEntries().size(), 1);
    QTRY_COMPARE(roomEntries().at(0).toObject().value(u"players"_s).toInt(), 3);
    QTRY_COMPARE(roomEntries().at(0).toObject().value(u"rounds"_s).toInt(), 1);
    QCOMPARE(static_cast<std::uint32_t>(roomEntries().at(0).toObject().value(u"id"_s).toInteger()), firstRoomId);

    // A player who drops keeps their seat: the room's online count drops, and nothing else moves --
    // neither the room's identity nor the rounds it has begun.
    p3->disconnectFromHost();
    QTRY_COMPARE(roomEntries().at(0).toObject().value(u"players"_s).toInt(), 2);
    QCOMPARE(roomEntries().at(0).toObject().value(u"rounds"_s).toInt(), 1);
    QCOMPARE(static_cast<std::uint32_t>(roomEntries().at(0).toObject().value(u"id"_s).toInteger()), firstRoomId);

    // A fourth player is not seated in the running game: the server is recruiting a second room.
    // Both are listed, in id order, and their player counts are the same two readings the totals
    // report.
    auto *p4 = new Client(ClientConfiguration(), &server);
    QVERIFY(p4->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p4->room() != nullptr, p4JoinsTheSecondRoomWithinMs);

    QTRY_COMPARE(roomEntries().size(), 2);
    const QJsonObject running = roomEntries().at(0).toObject();
    const QJsonObject recruiting = roomEntries().at(1).toObject();

    QCOMPARE(static_cast<std::uint32_t>(running.value(u"id"_s).toInteger()), firstRoomId);
    QVERIFY2(static_cast<std::uint32_t>(recruiting.value(u"id"_s).toInteger()) > firstRoomId, "the rooms were not listed in the order their ids were handed out");
    QCOMPARE(running.value(u"players"_s).toInt(), 2);
    QCOMPARE(running.value(u"rounds"_s).toInt(), 1);
    QCOMPARE(recruiting.value(u"players"_s).toInt(), 1);
    QCOMPARE(recruiting.value(u"rounds"_s).toInt(), 0);

    QCOMPARE(server.status().value(u"players"_s).toInt(), 3);
    QCOMPARE(server.status().value(u"rooms"_s).toInt(), 2);
    QCOMPARE(server.status().value(u"games"_s).toInt(), 1);
}

// The inbound path is the only place a peer's bytes are trusted, so a frame the server cannot use
// has to be turned away without taking anything else with it. This is the corpus behind that claim.
// Three families go in over a raw socket, one row at a time:
//
//   - the parser refuses the frame, and the recorded reason is fromJson's own message naming the
//     offending field (unparseable, truncated and non-object JSON, a fractional or out-of-range
//     enum field, a request carrying a notify id and the other way round, a missing value, bytes
//     that are not UTF-8, a nesting depth the parser refuses);
//   - the parser accepts the frame, but the packet is not one this side may use, and the dispatch
//     layer drops it: an observe that carries no observerName / playerName (the observe handshake
//     reads its own fields and turns the rest away), managed-changed before signing in, a sign-in
//     whose payload is not the object sign-in needs, and one whose count
//     of notifications it was handed is not a count (see ServerP::signIn);
//   - the frame is legal client-to-server traffic (one ping; two pings in a single write), which
//     must come back answered with the connection kept -- that is what says the rows above are
//     turned away for what they are, rather than by a server that drops whatever it is handed.
//
// One more row pins the other half of "not acted on": a request, which only the logic ever sends
// (D-025), arriving from a peer that has not signed in is neither acted on nor punished -- the
// connection stays up and a ping after it is still answered. That is recorded here rather than
// filed anywhere: it costs the server nothing (the packet-size bound caps what such a peer can
// make it hold) and it is what the code deliberately does, not a gap in the corpus above.
//
// The collateral half is the part a unit test usually cannot reach: a legitimate Client is signed
// in and seated the whole time, and punishing the other connection must leave it connected with its
// player still in the room. The offending peer never signs in, so it is not *in* that room -- what
// is checked here is the weaker, checkable claim that one connection's punishment does not reach
// another.
//
// Driven over a raw QTcpSocket: a Client would frame the packets itself, and the framing is exactly
// what the corpus is feeding. Where a parser message is expected, only its "Json error: " prefix is
// pinned: the rest of the text is Qt's, and this tree is built against more than one Qt version.
// The reason is read back from the server-side Socket (the same observable the packet-size bound
// case uses) rather than from a log line, because the drop path records the parser's own message
// there and logs nothing at all.
//
// The same rows are also fed to the server *executable*, by the case right after this one -- read
// that one for what a server in its own process adds and what it cannot observe.
namespace {
// The corpus as data rather than a row list written straight into the data function, because two
// cases drive it: the in-process one below, which reads each row's recorded reason off the
// server-side Socket, and the process-level one after it, which feeds the same frames to the server
// executable. One list is what makes the second case the same claim rather than a second one.
struct UnusableFrame
{
    const char *name;
    QByteArray frame;
    bool expectDrop;
    QString expectReason; // empty where the drop comes with no message of the parser's own
    int expectPongs;
};

QList<UnusableFrame> unusableFrameCorpus()
{
    const auto asFrame = [](const QByteArray &json) {
        QByteArray ret = json;
        ret.append('\n');
        return ret;
    };

    const QByteArray ping = asFrame(QMdmmCore::Packet(QMdmmCore::Protocol::NotifyPingServer, QJsonValue(qint64(1))).serialize());

    return {
        // The parser refuses these, and the recorded reason is its own message.
        {"json-is-unparseable", "hello, client\n"_ba, true, u"Json error: "_s, 0},
        {"json-is-truncated", asFrame(R"json({"type":1,"requestId":2,"notifyId":0)json"), true, u"Json error: "_s, 0},
        {"json-is-not-an-object", asFrame("[1,2,3]"), true, u"Document is not object"_s, 0},
        {"enum-field-is-fractional", asFrame(R"json({"type":1.5,"requestId":2,"notifyId":0,"value":null})json"), true, u"'type' is not an integer"_s, 0},
        {"type-is-out-of-range", asFrame(R"json({"type":99,"requestId":0,"notifyId":0,"value":null})json"), true, u"'type' is out of range"_s, 0},
        {"request-id-is-out-of-range", asFrame(R"json({"type":1,"requestId":99,"notifyId":0,"value":null})json"), true, u"'requestId' is out of range"_s, 0},
        {"notify-id-is-out-of-range", asFrame(R"json({"type":3,"requestId":0,"notifyId":999,"value":null})json"), true, u"'notifyId' is out of range"_s, 0},
        {"request-carries-a-notify-id", asFrame(R"json({"type":1,"requestId":1,"notifyId":4097,"value":null})json"), true,
         u"'notifyId' should be invalid for a request/reply packet"_s, 0},
        {"notify-carries-a-request-id", asFrame(R"json({"type":3,"requestId":1,"notifyId":4097,"value":null})json"), true, u"'requestId' should be invalid for a notify packet"_s,
         0},
        {"value-is-missing", asFrame(R"json({"type":1,"requestId":2,"notifyId":0})json"), true, u"'value' is non-existent"_s, 0},
        {"bytes-are-not-utf8", asFrame(QByteArray(R"json({"type":1,"requestId":2,"notifyId":0,"value":")json") + QByteArray::fromHex("fffe") + QByteArray("\"}")), true,
         u"Json error: "_s, 0},
        {"value-is-nested-too-deeply",
         asFrame(QByteArray(R"json({"type":1,"requestId":2,"notifyId":0,"value":)json") + QByteArray(4096, '[') + QByteArray(4096, ']') + QByteArray("}")), true, u"Json error: "_s,
         0},

        // The parser accepts these; the dispatch layer is what turns them away. They carry no parser
        // message, so the drop itself is the whole observation.
        {"sign-in-payload-is-not-an-object", asFrame(R"json({"type":3,"requestId":0,"notifyId":16386,"value":"a string, not the object sign-in needs"})json"), true, QString(), 0},
        // The count of notifications a sign-in reports is read as a whole, non-negative number: a
        // fraction, a negative and one past the range of an int are each a number the server cannot
        // line its record up against, and reading any of them as 0 would hand the peer its whole
        // generation over again. Each ends the connection and names the field.
        {"received-count-is-fractional",
         asFrame(R"json({"type":3,"requestId":0,"notifyId":16386,"value":{"playerName":"a","screenName":"A","agentState":0,"receivedNotifyCount":1.5}})json"), true,
         u"receivedNotifyCount"_s, 0},
        {"received-count-is-negative",
         asFrame(R"json({"type":3,"requestId":0,"notifyId":16386,"value":{"playerName":"a","screenName":"A","agentState":0,"receivedNotifyCount":-3}})json"), true,
         u"receivedNotifyCount"_s, 0},
        {"received-count-is-out-of-range",
         asFrame(R"json({"type":3,"requestId":0,"notifyId":16386,"value":{"playerName":"a","screenName":"A","agentState":0,"receivedNotifyCount":1e30}})json"), true,
         u"receivedNotifyCount"_s, 0},
        // The state a sign-in declares is a flag set over a byte: every whole number from 0 to 255
        // is legal, so these values are held to the width and wholeness of the number rather than
        // to the named members. Each is one toInt() would have read as another state -- a fraction
        // or a value past the byte as 0, a negative into the byte's low bits -- and each ends the
        // connection and names the field.
        {"agent-state-is-fractional", asFrame(R"json({"type":3,"requestId":0,"notifyId":16386,"value":{"playerName":"a","screenName":"A","agentState":1.5}})json"), true,
         u"agentState"_s, 0},
        {"agent-state-is-negative", asFrame(R"json({"type":3,"requestId":0,"notifyId":16386,"value":{"playerName":"a","screenName":"A","agentState":-3}})json"), true,
         u"agentState"_s, 0},
        {"agent-state-is-out-of-range", asFrame(R"json({"type":3,"requestId":0,"notifyId":16386,"value":{"playerName":"a","screenName":"A","agentState":300}})json"), true,
         u"agentState"_s, 0},
        {"agent-state-just-past-the-byte", asFrame(R"json({"type":3,"requestId":0,"notifyId":16386,"value":{"playerName":"a","screenName":"A","agentState":256}})json"), true,
         u"agentState"_s, 0},
        {"observe-without-its-fields", asFrame(R"json({"type":3,"requestId":0,"notifyId":16387,"value":null})json"), true, QString(), 0},
        {"managed-changed-before-sign-in", asFrame(R"json({"type":3,"requestId":0,"notifyId":32770,"value":null})json"), true, QString(), 0},

        // Legal client-to-server traffic.
        {"one-ping", ping, false, QString(), 1},
        {"two-pings-in-one-write", ping + ping, false, QString(), 2},

        // Not acted on, and not punished either: the connection is still there afterwards, which the
        // ping that follows the request proves.
        {"a-request-before-sign-in-is-ignored", asFrame(R"json({"type":1,"requestId":1,"notifyId":0,"value":null})json") + ping, false, QString(), 1},
    };
}

// The agents a Server builds for its seats are children of their LogicRunner. A Client parented
// to the server in these cases carries agents of its own -- its self agent and one for each
// player it has been told about -- so findChildren<Agent *>() on the server counts both sides
// and moves while a client is still learning about a seat. Count only the server's own agents.
qsizetype serverAgentCount(const Server &server)
{
    qsizetype count = 0;
    for (const LogicRunner *runner : server.findChildren<LogicRunner *>())
        count += runner->findChildren<Agent *>().size();
    return count;
}
} // namespace

void tst_QMdmmNetworking::server_turnsAwayUnusableFramesWithoutDisturbingTheRoom_data()
{
    QTest::addColumn<QByteArray>("frame");
    QTest::addColumn<bool>("expectDrop");
    QTest::addColumn<QString>("expectReason");
    QTest::addColumn<int>("expectPongs");

    for (const UnusableFrame &row : unusableFrameCorpus())
        QTest::newRow(row.name) << row.frame << row.expectDrop << row.expectReason << row.expectPongs;
}

void tst_QMdmmNetworking::server_turnsAwayUnusableFramesWithoutDisturbingTheRoom()
{
    QFETCH(QByteArray, frame);
    QFETCH(bool, expectDrop);
    QFETCH(QString, expectReason);
    QFETCH(int, expectPongs);

    // The waits in this case each cover a step of one row with the server in the same process; a
    // row takes 0.11 s to 0.26 s here and the rows together about 6.0 s. A runner publishes one line
    // for the whole suite and no per-case time -- in run 51148371907 that line reads 49.04 s
    // (windows-latest Release) to 63.75 s (macos-latest MinSizeRel) -- so the bounds below are
    // estimates, several times anything the local wait costs.

    // The bystander's loopback connect and its seat in the room.
    constexpr int bystanderSignsInWithinMs = 5000;
    // The raw offender socket's loopback connect to the server.
    constexpr int peerConnectsWithinMs = 5000;
    // The pong, or pongs, answering a legal row.
    constexpr int pongsArriveWithinMs = 5000;
    // The server dropping the offender on a row it turns away.
    constexpr int offenderTurnedAwayWithinMs = 10000;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16385);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(0); // the bystander stays silent and must stay connected
    // The sign-in deadline is pushed past the wait a turned-away row gives its drop, so a row that
    // passes does so because the dispatch layer turned the frame away and not because the deadline
    // reaped the silent peer.
    serverConf.setSignInTimeout(60);

    // These two are written from lambdas whose context is the socket below, and that socket is a
    // child of the server: destroying the server deletes the socket, which emits one last
    // disconnected, which runs the lambda. Declared before the server, they are destroyed after it,
    // so that last write lands in storage that is still alive; declared where they are used, they
    // would already be gone (AddressSanitizer calls that stack-use-after-scope).
    bool peerDropped = false;
    int pongs = 0;

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16385"_s;

    // The bystander: a legitimate client, signed in and seated before anything happens.
    auto *bystander = new Client(ClientConfiguration(), &server);
    QVERIFY(bystander->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(bystander->room() != nullptr && bystander->room()->player(bystander->objectName()) != nullptr, bystanderSignsInWithinMs);

    // The offender: a raw socket that speaks the wire format by hand and never signs in.
    auto *peer = new QTcpSocket(&server);
    peer->connectToHost(QHostAddress::LocalHost, 16385);
    QVERIFY(peer->waitForConnected(peerConnectsWithinMs));

    QObject::connect(peer, &QAbstractSocket::disconnected, peer, [&peerDropped]() { peerDropped = true; });

    QObject::connect(peer, &QAbstractSocket::readyRead, peer, [peer, &pongs]() {
        while (peer->canReadLine()) {
            const QMdmmCore::Packet packet = QMdmmCore::Packet::fromJson(peer->readLine());
            if (packet.type() == QMdmmCore::Protocol::TypeNotify && packet.notifyId() == QMdmmCore::Protocol::NotifyPongServer)
                ++pongs;
        }
    });

    peer->write(frame);
    peer->flush();

    if (expectPongs > 0)
        QTRY_COMPARE_WITH_TIMEOUT(pongs, expectPongs, pongsArriveWithinMs);
    else
        QTest::qWait(200);

    if (expectDrop) {
        QVERIFY2(QTest::qWaitFor([&peerDropped]() { return peerDropped; }, offenderTurnedAwayWithinMs), "the server kept a peer that sent a frame it could not use");

        // The server records why, on the connection object it was talking over.
        QList<Socket *> failed;
        for (Socket *socket : server.findChildren<Socket *>())
            if (socket->error().has_value())
                failed.append(socket);
        QCOMPARE(failed.size(), 1);
        QCOMPARE(failed.first()->error()->code, Socket::ProtocolError);
        if (!expectReason.isEmpty())
            QVERIFY2(failed.first()->error()->errorString.contains(expectReason),
                     qPrintable(u"expected the recorded reason to name the offending field, got \"%1\""_s.arg(failed.first()->error()->errorString)));
    } else {
        QVERIFY2(!peerDropped, "the server turned away legal client-to-server traffic");
        QCOMPARE(peer->state(), QAbstractSocket::ConnectedState);
    }

    // The collateral: the legitimate client is untouched and still seated.
    QVERIFY2(bystander->isConnected(), "punishing one connection took the legitimate one with it");
    QVERIFY(bystander->room() != nullptr);
    QVERIFY(bystander->room()->player(bystander->objectName()) != nullptr);
}

// The corpus above goes to a Server object living in this process, where every row's outcome can be
// read off the server-side Socket. One reading stays out of reach that way: whether the *executable*
// survives the same traffic. An abort in the server's own code would end this test process with the
// case's verdict still owed, which is not the same thing as watching a server process end on an
// abort -- so here the server is spawned, the same rows go in over TCP, and the two questions a
// process can be asked are the two that get asked: it is still running once the last row has been
// answered or dropped, and SIGTERM then ends it as an ordinary stop (status 0) rather than as a
// crash.
//
// The reason half is not repeated: there is no Socket object in this process to read it from, and
// the drop itself is the whole of what this case observes. The legitimate client sits in the
// spawned server's room exactly as in the in-process case, so "one connection's punishment does not
// reach another" is checked across a process boundary as well.
void tst_QMdmmNetworking::server_survivesTheCorpusInItsOwnProcess()
{
    // The waits in this case each cover a step with the server executable in its own process; the
    // whole case takes about 4.9 s here in full. A runner publishes one line for the whole suite
    // and no per-case time -- in run 51148371907 that line reads 49.04 s (windows-latest Release)
    // to 63.75 s (macos-latest MinSizeRel) -- so the bounds below are estimates, several times
    // anything the local wait costs, except the stop bound at the end whose comment gives it its
    // own reason.

    // The server executable's own process start, before its listener is read off the port.
    constexpr int serverStartsWithinMs = 60000;
    // One probe's loopback connect attempt to the server executable.
    constexpr int probeConnectsWithinMs = 500;
    // One probe's wait for the version packet after that connect.
    constexpr int versionPacketArrivesWithinMs = 1000;
    // The bystander's loopback connect and its seat in the room.
    constexpr int bystanderSignsInWithinMs = 5000;
    // One row's offender socket's loopback connect to the server executable.
    constexpr int peerConnectsWithinMs = 5000;
    // One legal row's pong, or pongs, arriving from the server executable.
    constexpr int pongsArriveWithinMs = 5000;
    // One turned-away row's offender being dropped by the server executable.
    constexpr int offenderTurnedAwayWithinMs = 10000;
    // The server executable ending once it is told to stop.
    constexpr int serverStopsWithinMs = 15000;

    // The run needs a free port of its own -- the in-process cases take theirs from the 1636x range,
    // and a server bound to one of those while its case still holds it would be a conflict. Taking a
    // port from the kernel and handing it back is the shape tst_qmdmmserver.cpp uses.
    QTcpServer reservation;
    QVERIFY(reservation.listen(QHostAddress::Any, 0));
    const std::uint16_t port = reservation.serverPort();
    reservation.close();

    const QString host = u"qmdmm://localhost:%1"_s.arg(port);

    // Only the transport this case talks to is turned on: the executable's defaults would also bind
    // the local socket and the WebSocket port, which other cases and other runs have a claim on. The
    // operation timeout is off for the same reason it is off above -- the legitimate client is
    // silent and has to stay connected. The sign-in deadline is pushed past the wait a turned-away
    // row gives its drop, so a row that passes does so because the dispatch layer turned the frame
    // away and not because the deadline reaped the silent peer.
    QProcess server;
    server.start(QString::fromLatin1(QMDMMSERVER_EXECUTABLE),
                 {u"-t"_s, u"on"_s, u"-p"_s, QString::number(port), u"-l"_s, u"off"_s, u"-w"_s, u"off"_s, u"-o"_s, u"0"_s, u"--sign-in-timeout"_s, u"60"_s});
    QVERIFY2(server.waitForStarted(serverStartsWithinMs), "the server executable did not start");

    // The executable says nothing when its listener is up -- a release build compiles the debug log
    // out, and it is not this case's subject anyway -- so readiness is read off the port. What says
    // the run is listening is the version packet it sends on every socket it accepts: a run that has
    // not reached its loop sends nothing, and a socket of this case's own has no other reason to
    // hear from a server.
    //
    // The connect is not that reading. Measured on this machine (macOS 27, Qt 6.12): a
    // waitForConnected() to a port with no listener comes back true, in ConnectedState, with a null
    // peer address and a peer port of 0 -- so a wait made of the connect alone ends on its first
    // attempt whatever the run is doing, and the wait it was meant to be never happens. The peer is
    // read instead: an attempt that hears the version packet is one the run took, and an attempt
    // that hears nothing is one it did not. An attempt takes a socket of its own, since a refused
    // connect leaves nothing to retry.
    bool listening = false;
    QElapsedTimer readiness;
    readiness.start();
    while (!listening && readiness.elapsed() < 10000) {
        QTcpSocket probe;
        probe.connectToHost(QHostAddress::LocalHost, port);
        if (probe.waitForConnected(probeConnectsWithinMs) && probe.peerPort() == port && probe.waitForReadyRead(versionPacketArrivesWithinMs)) {
            while (probe.canReadLine()) {
                const QMdmmCore::Packet packet = QMdmmCore::Packet::fromJson(probe.readLine());
                if (packet.type() == QMdmmCore::Protocol::TypeNotify && packet.notifyId() == QMdmmCore::Protocol::NotifyVersion)
                    listening = true;
            }
        }
        probe.abort();
        if (!listening)
            QTest::qWait(50);
    }
    QVERIFY2(listening, "the server executable never started listening");

    // The bystander: a legitimate client, signed in and seated before anything happens.
    auto *bystander = new Client(ClientConfiguration(), this);
    QVERIFY(bystander->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(bystander->room() != nullptr && bystander->room()->player(bystander->objectName()) != nullptr, bystanderSignsInWithinMs);

    // The offender of each row is a socket of its own, and every one of them captures state that
    // lives as long as the case rather than as long as the iteration: a socket outliving its turn
    // would otherwise talk to storage that is gone.
    bool peerDropped = false;
    int pongs = 0;

    for (const UnusableFrame &row : unusableFrameCorpus()) {
        const QString name = QString::fromLatin1(row.name);

        peerDropped = false;
        pongs = 0;

        auto *peer = new QTcpSocket(this);
        peer->connectToHost(QHostAddress::LocalHost, port);
        // A connect counts only when it carries the peer: the same reading as above, and the reason
        // this assertion can fail at all.
        QVERIFY2(peer->waitForConnected(peerConnectsWithinMs) && peer->peerPort() == port, qPrintable(u"%1: the server executable refused a connection"_s.arg(name)));

        QObject::connect(peer, &QAbstractSocket::disconnected, peer, [&peerDropped]() { peerDropped = true; });
        QObject::connect(peer, &QAbstractSocket::readyRead, peer, [peer, &pongs]() {
            while (peer->canReadLine()) {
                const QMdmmCore::Packet packet = QMdmmCore::Packet::fromJson(peer->readLine());
                if (packet.type() == QMdmmCore::Protocol::TypeNotify && packet.notifyId() == QMdmmCore::Protocol::NotifyPongServer)
                    ++pongs;
            }
        });

        peer->write(row.frame);
        peer->flush();

        if (row.expectPongs > 0)
            QVERIFY2(QTest::qWaitFor([&pongs, &row]() { return pongs >= row.expectPongs; }, pongsArriveWithinMs), qPrintable(u"%1: the frame went unanswered"_s.arg(name)));
        else
            QTest::qWait(200);

        if (row.expectDrop) {
            QVERIFY2(QTest::qWaitFor([&peerDropped]() { return peerDropped; }, offenderTurnedAwayWithinMs),
                     qPrintable(u"%1: the server kept a peer that sent a frame it could not use"_s.arg(name)));
        } else {
            QVERIFY2(!peerDropped, qPrintable(u"%1: the server turned away legal client-to-server traffic"_s.arg(name)));
            QCOMPARE(peer->state(), QAbstractSocket::ConnectedState);
        }

        // The socket is done with its turn, and its connections go with it: closing a socket is
        // itself a disconnect, so a socket left to be destroyed during a later iteration would report
        // that to that iteration's flag.
        QObject::disconnect(peer, nullptr, peer, nullptr);
        peer->deleteLater();
    }

    // Every row above was answered or dropped, and on its own that only says the server got through
    // the corpus one row at a time. Here is the reading this case exists for: a process that aborted
    // is not a process that is running, and an abort on the last row is exactly the one no later row
    // would have noticed.
    QTest::qWait(200);
    QVERIFY2(server.state() == QProcess::Running, "the corpus took the server executable down");

    // The collateral, this time across the process boundary.
    QVERIFY2(bystander->isConnected(), "punishing one connection took the legitimate one with it");
    QVERIFY(bystander->room() != nullptr);
    QVERIFY(bystander->room()->player(bystander->objectName()) != nullptr);

    // And the shape of the ending. The handler for a stop signal is installed on POSIX only, so that
    // half is read there and the run is simply killed elsewhere -- the same split as
    // tst_qmdmmserver.cpp's stop-signal case takes, which is where the contract itself lives.
    //
    // Fifteen seconds is not a reading of a machine. Either way the run ends on its own -- a
    // signal whose flag the run's own poll turns into closing the listeners and exiting, a tick
    // later, or a kill -- rather than on the clock, so the wait is many times what a stop costs and
    // what it stands in for is a run that has stopped stopping. That one ends when this QProcess
    // goes out of scope, which keeps a run that will not stop from becoming a suite that hangs:
    // the bound sits well under the 420 s this suite is given.
#ifdef Q_OS_UNIX
    server.terminate();
    QVERIFY2(server.waitForFinished(serverStopsWithinMs), "the server executable did not stop on SIGTERM");
    QVERIFY(server.exitStatus() == QProcess::NormalExit);
    QCOMPARE(server.exitCode(), 0);
#else
    server.kill();
    QVERIFY(server.waitForFinished(serverStopsWithinMs));
#endif
}

// A state declaration made while signed in is read the same way a sign-in reads its agentState:
// a flag set over std::uint8_t, so every whole number from 0 to 255 is a legal declaration. Each
// row is a value toInt() would have taken for another state; the server turns the connection away
// and records a reason that names the field.
void tst_QMdmmNetworking::server_turnsAwayAMalformedAgentStateDeclaration_data()
{
    QTest::addColumn<double>("declaredState");

    QTest::newRow("fractional") << 1.5;
    QTest::newRow("negative") << -3.0;
    QTest::newRow("out-of-range") << 300.0;
}

void tst_QMdmmNetworking::server_turnsAwayAMalformedAgentStateDeclaration()
{
    QFETCH(double, declaredState);

    // The loopback waits in this case each cover a step with a server in the same process; its rows
    // take about 0.08 s here in full, so each wait below costs a fraction of that. A runner
    // publishes one line for the whole suite and no per-case time -- in run 49802954527 that line
    // reads 48.42 s (windows Release) to 55.71 s (macos-latest Release) -- so the bounds below are
    // estimates, several times anything the local wait costs.

    // The peer's loopback connect to the server.
    constexpr int declarerConnectsWithinMs = 5000;
    // The server reading the sign-in and seating the declarer.
    constexpr int declarerSignsInWithinMs = 5000;
    // The server dropping the peer after the malformed declaration.
    constexpr int peerDropsWithinMs = 10000;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(3);
    serverConf.setTcpPort(16397);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(0);

    // The peerDropped flag is written from a lambda whose context is the peer socket below: that
    // socket is a child of the server, and destroying the server deletes the socket, which emits
    // one last disconnected and runs the lambda. Declared before the server, the flag is destroyed
    // after it, so that last write lands in storage that is still alive; declared where it is used,
    // it would already be gone (AddressSanitizer calls that stack-use-after-scope).
    bool peerDropped = false;

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const auto serverAgentNamed = [&server](const QString &playerName) -> Agent * {
        for (Agent *agent : server.findChildren<Agent *>()) {
            if (agent->objectName() == playerName && qobject_cast<LogicRunner *>(agent->parent()) != nullptr)
                return agent;
        }
        return nullptr;
    };

    auto *peer = new QTcpSocket(&server);
    peer->connectToHost(QHostAddress::LocalHost, 16397);
    QVERIFY(peer->waitForConnected(declarerConnectsWithinMs));

    QJsonObject signIn;
    signIn.insert(u"playerName"_s, u"declarer"_s);
    signIn.insert(u"screenName"_s, u"Declarer"_s);
    signIn.insert(u"agentState"_s, static_cast<int>(Data::StateOnline));
    peer->write(Packet(Protocol::NotifySignIn, signIn).serialize().append('\n'));
    peer->flush();

    QTRY_VERIFY_WITH_TIMEOUT(serverAgentNamed(u"declarer"_s) != nullptr, declarerSignsInWithinMs);

    QObject::connect(peer, &QAbstractSocket::disconnected, peer, [&peerDropped]() { peerDropped = true; });

    // A signed-in socket goes away with its connection once it is dropped, so the recorded reason
    // is taken while the socket is being told -- the way server_reapsASignedInPeerThatGoesSilent
    // reads it.
    std::optional<Socket::Error> dropError;
    for (Socket *socket : server.findChildren<Socket *>()) {
        QObject::connect(socket, &Socket::socketDisconnected, &server, [socket, &dropError]() {
            if (socket->error().has_value())
                dropError = socket->error();
        });
    }

    QJsonObject declaration;
    declaration.insert(u"agentState"_s, QJsonValue(declaredState));
    peer->write(Packet(Protocol::NotifyStateChange, declaration).serialize().append('\n'));
    peer->flush();

    QVERIFY2(QTest::qWaitFor([&peerDropped]() { return peerDropped; }, peerDropsWithinMs), "the server kept a peer that declared a state it could not read");

    QVERIFY2(dropError.has_value(), "the server dropped the peer without recording a reason");
    QCOMPARE(dropError->code, Socket::ProtocolError);
    QVERIFY2(dropError->errorString.contains(u"agentState"_s), qPrintable(u"expected the recorded reason to name the offending field, got \"%1\""_s.arg(dropError->errorString)));
}

// The other half of the guard: a whole number from 0 to 255 is a legal state whether or not it
// spells one of the named enumerators. 0x19 is Online, Bot and Trust together, StateOffline is 0,
// 0xff fills every flag the byte carries, and the ends of the range and the value just past it
// are pinned here and in unusableFrameCorpus() -- a guard that checked the named members, treated
// 0 as "not a number" or stopped short of the byte's maximum would turn away states the protocol
// allows.
void tst_QMdmmNetworking::server_acceptsEveryWholeAgentState()
{
    // The loopback waits in this case each cover a step with a server in the same process; the whole
    // case takes about 0.27 s here in full, so each wait below costs a fraction of that. A runner
    // publishes one line for the whole suite and no per-case time -- in run 49802954527 that line
    // reads 48.42 s (windows Release) to 55.71 s (macos-latest Release) -- so the bounds below are
    // estimates, several times anything the local wait costs.

    // The declarer peer's loopback connect to the server.
    constexpr int declarerConnectsWithinMs = 5000;
    // The server reading the declarer sign-in and seating it online.
    constexpr int declarerSignsInWithinMs = 5000;
    // The state change declaration reaching the seat and its state reading the declared value.
    constexpr int stateChangeArrivesWithinMs = 5000;
    // The offline peer's loopback connect to the server.
    constexpr int offlinePeerConnectsWithinMs = 5000;
    // The server reading the offline sign-in and seating it offline.
    constexpr int offlineSignsInWithinMs = 5000;
    // The every-flag peer's loopback connect to the server.
    constexpr int everyFlagConnectsWithinMs = 5000;
    // The server reading the every-flag sign-in and seating it.
    constexpr int everyFlagSignsInWithinMs = 5000;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    // One seat more than this case signs in, so the room does not fill and start a game.
    serverConf.setPlayerNumPerRoom(4);
    serverConf.setTcpPort(16398);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(0);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const auto serverAgentNamed = [&server](const QString &playerName) -> Agent * {
        for (Agent *agent : server.findChildren<Agent *>()) {
            if (agent->objectName() == playerName && qobject_cast<LogicRunner *>(agent->parent()) != nullptr)
                return agent;
        }
        return nullptr;
    };

    const int onlineBotTrust = static_cast<int>(Data::StateMaskOnline) | static_cast<int>(Data::StateMaskBot) | static_cast<int>(Data::StateMaskTrust);

    auto *peer = new QTcpSocket(&server);
    peer->connectToHost(QHostAddress::LocalHost, 16398);
    QVERIFY(peer->waitForConnected(declarerConnectsWithinMs));

    QJsonObject signIn;
    signIn.insert(u"playerName"_s, u"declarer"_s);
    signIn.insert(u"screenName"_s, u"Declarer"_s);
    signIn.insert(u"agentState"_s, onlineBotTrust);
    peer->write(Packet(Protocol::NotifySignIn, signIn).serialize().append('\n'));
    peer->flush();

    QTRY_VERIFY_WITH_TIMEOUT(serverAgentNamed(u"declarer"_s) != nullptr, declarerSignsInWithinMs);
    Agent *declarer = serverAgentNamed(u"declarer"_s);
    QVERIFY(declarer != nullptr);
    QCOMPARE(static_cast<int>(declarer->state().toInt()), onlineBotTrust);

    // Every declaration that changes declarer's state is reported to every seat in the room,
    // declarer's own agent among them (see LogicRunnerP::agentStateChanged). Counting the reports
    // this agent is handed is how the duplicate declaration below is shown not to produce a second
    // one.
    int reportsAboutDeclarer = 0;
    connect(declarer, &Agent::agentStateChangeNotified, &server, [&reportsAboutDeclarer](const QString &playerName, const Data::AgentState &) {
        if (playerName == u"declarer"_s)
            ++reportsAboutDeclarer;
    });

    // A declaration of StateOffline (0) is a declaration like any other.
    QJsonObject offlineDeclaration;
    offlineDeclaration.insert(u"agentState"_s, 0);
    peer->write(Packet(Protocol::NotifyStateChange, offlineDeclaration).serialize().append('\n'));
    peer->flush();

    QTRY_COMPARE_WITH_TIMEOUT(static_cast<int>(declarer->state().toInt()), 0, stateChangeArrivesWithinMs);
    QCOMPARE(peer->state(), QAbstractSocket::ConnectedState);

    // The same value declared again changes nothing: the seat's state already holds it, so there is
    // no change to report.
    peer->write(Packet(Protocol::NotifyStateChange, offlineDeclaration).serialize().append('\n'));
    peer->flush();

    // The top of the byte's range is a legal state too: 0xff fills every flag the byte carries,
    // and a guard that stopped short of the byte's maximum (> 32, or >= 255) would turn away a
    // declaration the protocol allows. This case declares the same value on the sign-in path as
    // well.
    constexpr int everyFlag = 0xff;
    QJsonObject everyFlagDeclaration;
    everyFlagDeclaration.insert(u"agentState"_s, everyFlag);
    peer->write(Packet(Protocol::NotifyStateChange, everyFlagDeclaration).serialize().append('\n'));
    peer->flush();

    // Looked up afresh on each poll: a peer turned away for the declaration takes its seat's
    // object with it, and comparing through the pointer taken at sign-in would read freed storage
    // instead of failing the case.
    QTRY_VERIFY_WITH_TIMEOUT(serverAgentNamed(u"declarer"_s) != nullptr && static_cast<int>(serverAgentNamed(u"declarer"_s)->state().toInt()) == everyFlag,
                             stateChangeArrivesWithinMs);
    QCOMPARE(peer->state(), QAbstractSocket::ConnectedState);

    // Two declarations changed the state -- the offline one and the every-flag one -- and the
    // repeat of the offline value in between was not reported: one report per change, and asking
    // for the value the seat already holds adds none.
    QCOMPARE(reportsAboutDeclarer, 2);

    // And the same value is accepted as a sign-in state, not turned away for being zero.
    auto *offlinePeer = new QTcpSocket(&server);
    offlinePeer->connectToHost(QHostAddress::LocalHost, 16398);
    QVERIFY(offlinePeer->waitForConnected(offlinePeerConnectsWithinMs));

    QJsonObject offlineSignIn;
    offlineSignIn.insert(u"playerName"_s, u"offline"_s);
    offlineSignIn.insert(u"screenName"_s, u"Offline"_s);
    offlineSignIn.insert(u"agentState"_s, static_cast<int>(Data::StateOffline));
    offlinePeer->write(Packet(Protocol::NotifySignIn, offlineSignIn).serialize().append('\n'));
    offlinePeer->flush();

    QTRY_VERIFY_WITH_TIMEOUT(serverAgentNamed(u"offline"_s) != nullptr, offlineSignsInWithinMs);
    Agent *offlineAgent = serverAgentNamed(u"offline"_s);
    QVERIFY(offlineAgent != nullptr);
    QCOMPARE(static_cast<int>(offlineAgent->state().toInt()), static_cast<int>(Data::StateOffline));

    // And the byte's maximum is accepted as a sign-in state, not turned away for being its
    // maximum.
    auto *everyFlagPeer = new QTcpSocket(&server);
    everyFlagPeer->connectToHost(QHostAddress::LocalHost, 16398);
    QVERIFY(everyFlagPeer->waitForConnected(everyFlagConnectsWithinMs));

    QJsonObject everyFlagSignIn;
    everyFlagSignIn.insert(u"playerName"_s, u"everyflag"_s);
    everyFlagSignIn.insert(u"screenName"_s, u"EveryFlag"_s);
    everyFlagSignIn.insert(u"agentState"_s, everyFlag);
    everyFlagPeer->write(Packet(Protocol::NotifySignIn, everyFlagSignIn).serialize().append('\n'));
    everyFlagPeer->flush();

    QTRY_VERIFY_WITH_TIMEOUT(serverAgentNamed(u"everyflag"_s) != nullptr, everyFlagSignsInWithinMs);
    Agent *everyFlagAgent = serverAgentNamed(u"everyflag"_s);
    QVERIFY(everyFlagAgent != nullptr);
    QCOMPARE(static_cast<int>(everyFlagAgent->state().toInt()), everyFlag);
}

// A peer that connects and never signs in is not a player yet, so nothing else in the server would
// ever notice it: without a sign-in deadline the socket (and everything behind it) is held for as
// long as the peer cares to keep it open. This case pins the deadline down -- it is armed on every
// accepted socket, with the interval the configuration was given.
//
// The case does not wait the configured time out: the deadline is a single-shot timer the server
// parents to the socket it guards, so the case reads the interval it was armed with (which is what
// shows the value comes from the configuration rather than from a constant) and then fires it, the
// way server_requestTimeoutDisconnectsASilentClient fires the connections' request timers. The
// bystander is the other half of the judgement: a connection that *did* sign in outlives the same
// deadline, since the deadline is about a peer that never became a player, not about silence.
void tst_QMdmmNetworking::server_signInDeadlineReapsAPeerThatNeverSignsIn()
{
    // The waits in this case each cover a step with the server in the same process; the whole case
    // takes about 0.08 s here in full. A runner publishes one line for the whole suite and no
    // per-case time -- in run 51148371907 that line reads 49.04 s (windows-latest Release) to
    // 63.75 s (macos-latest MinSizeRel) -- so the bounds below are estimates, several times
    // anything the local wait costs.

    // The bystander's connect and its seat in the room.
    constexpr int bystanderSitsDownWithinMs = 5000;
    // The idle peer's loopback connect to the server.
    constexpr int peerConnectsWithinMs = 5000;
    // The version packet the server sends when it introduces the peer's socket.
    constexpr int versionArrivesWithinMs = 5000;
    // The server dropping the peer once the sign-in deadline was fired.
    constexpr int peerDroppedWithinMs = 10000;

    constexpr int signInTimeout = 45;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16390);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(0); // not this case's timer: the bystander must not be dropped by it
    serverConf.setSignInTimeout(signInTimeout);

    // The peerDropped flag is written from a lambda whose context is the peer socket below: that
    // socket is a child of the server, and destroying the server deletes the socket, which emits
    // one last disconnected and runs the lambda. Declared before the server, the flag is destroyed
    // after it, so that last write lands in storage that is still alive; declared where it is used,
    // it would already be gone (AddressSanitizer calls that stack-use-after-scope).
    bool peerDropped = false;

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16390"_s;

    // A legitimate client: it signs in, so the deadline has to leave it and its seat alone.
    auto *bystander = new Client(ClientConfiguration(), &server);
    QVERIFY(bystander->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(bystander->room() != nullptr && bystander->room()->player(bystander->objectName()) != nullptr, bystanderSitsDownWithinMs);

    // The idle peer: it connects and never says anything, not even a sign-in.
    auto *peer = new QTcpSocket(&server);
    peer->connectToHost(QHostAddress::LocalHost, 16390);
    QVERIFY(peer->waitForConnected(peerConnectsWithinMs));

    QObject::connect(peer, &QAbstractSocket::disconnected, peer, [&peerDropped]() { peerDropped = true; });

    // The version packet is what the server sends when it introduces a socket, so waiting for it is
    // how this case knows the server's side of the peer's connection exists -- and with it, whatever
    // deadline that connection was (or was not) given. (The server accepts the connection from its
    // own event loop, so this also gives that loop its turn.)
    QVERIFY2(QTest::qWaitFor([&peer]() { return peer->canReadLine(); }, versionArrivesWithinMs), "the server never introduced the peer's connection");

    // The deadlines the server armed for its own sockets. A transport creates timers of its own (the
    // connect timeout, say), and those hang off the transport rather than off the wrapper, so the
    // parent is what separates them from the sign-in deadline, which the server parents to the
    // socket it guards.
    QList<QTimer *> deadlines;
    for (Socket *socket : server.findChildren<Socket *>()) {
        for (QTimer *timer : socket->findChildren<QTimer *>()) {
            if (timer->parent() == socket)
                deadlines.append(timer);
        }
    }

    // One per accepted socket: the bystander's and the peer's.
    QCOMPARE(deadlines.size(), 2);
    for (const QTimer *deadline : deadlines) {
        QVERIFY(deadline->isSingleShot());
        QCOMPARE(deadline->interval(), signInTimeout * 1000);
    }

    for (QTimer *deadline : deadlines) {
        deadline->setInterval(0);
        deadline->start();
    }

    QVERIFY2(QTest::qWaitFor([&peerDropped]() { return peerDropped; }, peerDroppedWithinMs), "the server kept a peer that never signed in");

    // The server records why, on the connection object it was talking over.
    QList<Socket *> failed;
    for (Socket *socket : server.findChildren<Socket *>())
        if (socket->error().has_value())
            failed.append(socket);
    QCOMPARE(failed.size(), 1);
    QCOMPARE(failed.first()->error()->code, Socket::ProtocolError);
    QVERIFY2(failed.first()->error()->errorString.contains(u"did not sign in"_s),
             qPrintable(u"expected the recorded reason to say the peer never signed in, got \"%1\""_s.arg(failed.first()->error()->errorString)));

    // The collateral: the connection that signed in outlived the deadline and is still seated.
    QVERIFY2(bystander->isConnected(), "the sign-in deadline took a connection that had signed in");
    QVERIFY(bystander->room() != nullptr);
    QVERIFY(bystander->room()->player(bystander->objectName()) != nullptr);
}

// A signed-in peer that stops speaking is, as far as the transport knows, still there: the socket
// stays open on this side until something notices, and until then the peer keeps its seat. That is
// the case the connection's silence deadline exists for, and this case pins it down -- the interval
// the server armed is checked, then fired, so the 90 seconds are not waited out.
//
// Two rows, one with the request timer armed and one with it off. The pair is the point: a request
// may be waited on indefinitely while a connection whose peer has stopped speaking is gone, so
// turning the request timer off must not turn this deadline off with it.
void tst_QMdmmNetworking::server_reapsASignedInPeerThatGoesSilent_data()
{
    QTest::addColumn<int>("requestTimeout");

    QTest::newRow("request timer armed") << 30;
    QTest::newRow("request timer off") << 0;
}

void tst_QMdmmNetworking::server_reapsASignedInPeerThatGoesSilent()
{
    // The waits in this case each cover a step with the server in the same process; the whole case
    // takes about 0.1 s here in full for either row. A runner publishes one line for the whole
    // suite and no per-case time -- in run 51148371907 that line reads 49.04 s (windows-latest
    // Release) to 63.75 s (macos-latest MinSizeRel) -- so the bounds below are estimates, several
    // times anything the local wait costs.

    // The bystander's connect and its seat in the room.
    constexpr int bystanderSitsDownWithinMs = 5000;
    // The silent peer's loopback connect to the server.
    constexpr int peerConnectsWithinMs = 5000;
    // The greeting and the room configuration reaching the silent peer after its sign-in.
    constexpr int peerSeatedWithinMs = 5000;
    // The server dropping the peer once its silence deadline was fired.
    constexpr int peerDroppedWithinMs = 10000;
    // The bystander being told the silent player was removed.
    constexpr int silentRemovedWithinMs = 5000;

    QFETCH(int, requestTimeout);

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    // Not full with the two players: a dropped player leaves the room rather than keeping its seat,
    // which is the reading that says its connection is gone rather than merely quiet.
    serverConf.setPlayerNumPerRoom(3);
    serverConf.setTcpPort(16391);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(requestTimeout);

    // The peerDropped flag is written from a lambda whose context is the peer socket below: that
    // socket is a child of the server, and destroying the server deletes the socket, which emits
    // one last disconnected and runs the lambda. Declared before the server, the flag is destroyed
    // after it, so that last write lands in storage that is still alive; declared where it is used,
    // it would already be gone (AddressSanitizer calls that stack-use-after-scope).
    bool peerDropped = false;

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16391"_s;

    auto *bystander = new Client(ClientConfiguration(), &server);
    QVERIFY(bystander->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(bystander->room() != nullptr && bystander->room()->player(bystander->objectName()) != nullptr, bystanderSitsDownWithinMs);

    bool silentRemoved = false;
    connect(bystander->agent(), &Agent::playerRemoveNotified, &server, [&silentRemoved](const QString &playerName) {
        if (playerName == u"silent"_s)
            silentRemoved = true;
    });

    // The peer: a bare socket, so nothing pings on its behalf. It signs in and then says nothing.
    auto *peer = new QTcpSocket(&server);
    peer->connectToHost(QHostAddress::LocalHost, 16391);
    QVERIFY(peer->waitForConnected(peerConnectsWithinMs));

    QByteArray fromServer;
    connect(peer, &QTcpSocket::readyRead, peer, [peer, &fromServer]() { fromServer.append(peer->readAll()); });

    QJsonObject signIn;
    signIn.insert(u"playerName"_s, u"silent"_s);
    signIn.insert(u"screenName"_s, u"Silent"_s);
    signIn.insert(u"agentState"_s, static_cast<int>(Data::StateOnline));
    peer->write(Packet(Protocol::NotifySignIn, signIn).serialize().append('\n'));
    peer->flush();

    // Seated: the version packet arrives on its own and the room's configuration follows the
    // sign-in, so two lines mean this peer is a player of that room.
    QVERIFY2(QTest::qWaitFor([&fromServer]() { return fromServer.count('\n') >= 2; }, peerSeatedWithinMs), "the server never seated the peer");

    connect(peer, &QAbstractSocket::disconnected, peer, [&peerDropped]() { peerDropped = true; });

    // Why a connection went away, recorded as it goes: the socket is deleted once the connection lets
    // go of it, so the reason has to be taken while it is being told.
    QStringList dropReasons;
    for (Socket *socket : server.findChildren<Socket *>()) {
        connect(socket, &Socket::socketDisconnected, &server, [socket, &dropReasons]() {
            if (socket->error().has_value())
                dropReasons.append(socket->error()->errorString);
        });
    }

    // The silence deadline of each connection. A connection is parented to the agent it serves,
    // whose name is the player name, so the two are told apart without reaching into the library.
    QTimer *silentDeadline = nullptr;
    QTimer *bystanderDeadline = nullptr;
    const QList<QObject *> connections = server.findChildren<QObject *>();
    for (QObject *connection : connections) {
        if (!QString::fromLatin1(connection->metaObject()->className()).endsWith(u"ServerConnectionP"_s))
            continue;
        const QString playerName = connection->parent() != nullptr ? connection->parent()->objectName() : QString();
        for (QTimer *timer : connection->findChildren<QTimer *>()) {
            if (timer->objectName() != u"heartbeatDeadline"_s)
                continue;
            if (playerName == u"silent"_s)
                silentDeadline = timer;
            else if (playerName == bystander->objectName())
                bystanderDeadline = timer;
        }
    }
    QVERIFY2(silentDeadline != nullptr, "the silent peer's connection carries no silence deadline");
    QVERIFY2(bystanderDeadline != nullptr, "the signed-in client's connection carries no silence deadline");

    // The interval is a fixed constant rather than a configuration key, so it is pinned here: the
    // client pings every 30 seconds, and this is three of those. Changing the constant is changing
    // what this case says, and the failure should say so.
    QCOMPARE(silentDeadline->interval(), 90000);
    QVERIFY(silentDeadline->isSingleShot());
    QVERIFY(silentDeadline->isActive());
    QVERIFY(bystanderDeadline->isActive());

    // Fire the silent peer's deadline only: the other connection has done nothing and must outlive
    // the same timer.
    silentDeadline->setInterval(0);
    silentDeadline->start();

    QVERIFY2(QTest::qWaitFor([&peerDropped]() { return peerDropped; }, peerDroppedWithinMs), "the server kept a peer that had stopped speaking");
    QTRY_VERIFY_WITH_TIMEOUT(silentRemoved, silentRemovedWithinMs);

    // The recorded reason names the silence. The request timer would have dropped it too, with an
    // empty reason, so this is what tells the two apart.
    QCOMPARE(dropReasons.size(), 1);
    QVERIFY2(dropReasons.first().contains(u"sent nothing"_s),
             qPrintable(u"expected the recorded reason to say the peer had stopped speaking, got \"%1\""_s.arg(dropReasons.first())));

    // The collateral: the client that kept its connection is untouched and still seated.
    QVERIFY(bystander->isConnected());
    QVERIFY(bystander->room() != nullptr);
    QVERIFY(bystander->room()->player(bystander->objectName()) != nullptr);
}

// The deadline is about silence, so a peer that speaks is not silent: every packet it sends starts
// the wait over. Read as "the deadline is nearly a whole interval away again" after a wait long
// enough for a deadline that was not restarted to be clearly shorter -- the packet sent is a ping,
// which is what a client with nothing else to say sends, and which the server answers itself rather
// than handing to the connection.
void tst_QMdmmNetworking::server_silenceDeadlineStartsOverWithEveryPacket()
{
    // The waits in this case each cover a step with the server in the same process; the whole case
    // takes about 2.1 s here in full, most of that the fixed pause in the middle. A runner
    // publishes one line for the whole suite and no per-case time -- in run 51148371907 that line
    // reads 49.04 s (windows-latest Release) to 63.75 s (macos-latest MinSizeRel) -- so the bounds
    // below are estimates, several times anything the local wait costs.

    // The peer's loopback connect to the server.
    constexpr int peerConnectsWithinMs = 5000;
    // The greeting and the room configuration reaching the peer after its sign-in.
    constexpr int peerSeatedWithinMs = 5000;
    // The pong answering the ping that was sent after the pause.
    constexpr int pongArrivesWithinMs = 5000;
    // The silence deadline reading back past its pre-ping value once the ping restarted it.
    constexpr int deadlineRestartsWithinMs = 5000;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(3);
    serverConf.setTcpPort(16392);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(0); // no request timer at all: this case is about the other deadline

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    auto *peer = new QTcpSocket(&server);
    peer->connectToHost(QHostAddress::LocalHost, 16392);
    QVERIFY(peer->waitForConnected(peerConnectsWithinMs));

    QByteArray fromServer;
    connect(peer, &QTcpSocket::readyRead, peer, [peer, &fromServer]() { fromServer.append(peer->readAll()); });

    QJsonObject signIn;
    signIn.insert(u"playerName"_s, u"talker"_s);
    signIn.insert(u"screenName"_s, u"Talker"_s);
    signIn.insert(u"agentState"_s, static_cast<int>(Data::StateOnline));
    peer->write(Packet(Protocol::NotifySignIn, signIn).serialize().append('\n'));
    peer->flush();

    QVERIFY2(QTest::qWaitFor([&fromServer]() { return fromServer.count('\n') >= 2; }, peerSeatedWithinMs), "the server never seated the peer");

    QTimer *deadline = nullptr;
    const QList<QObject *> connections = server.findChildren<QObject *>();
    for (QObject *connection : connections) {
        if (!QString::fromLatin1(connection->metaObject()->className()).endsWith(u"ServerConnectionP"_s))
            continue;
        for (QTimer *timer : connection->findChildren<QTimer *>()) {
            if (timer->objectName() == u"heartbeatDeadline"_s)
                deadline = timer;
        }
    }
    QVERIFY2(deadline != nullptr, "the connection carries no silence deadline");

    // Long enough that a deadline which is not restarted has visibly less than its interval left.
    // The lower bound is what makes the reading mean something: an unarmed deadline reports -1, so a
    // case that only checked the upper bound would pass whether or not the server had armed anything.
    QTest::qWait(2000);
    const std::int64_t leftBeforePing = deadline->remainingTime();
    QVERIFY2(leftBeforePing > 80000 && leftBeforePing <= 88500, "the deadline did not start when the peer signed in");

    peer->write(Packet(Protocol::NotifyPingServer, static_cast<qint64>(0)).serialize().append('\n'));
    peer->flush();

    // It has to be answered -- the pong is the ping having arrived at all -- and the deadline has to
    // be back near a whole interval, which is what the restart did.
    const auto pongs = [&fromServer]() {
        int count = 0;
        const QList<QByteArray> lines = fromServer.split('\n');
        for (const QByteArray &line : lines) {
            const Packet packet = Packet::fromJson(line);
            if (!packet.hasError() && packet.type() == Protocol::TypeNotify && packet.notifyId() == Protocol::NotifyPongServer)
                ++count;
        }
        return count;
    };
    QTRY_VERIFY_WITH_TIMEOUT(pongs() >= 1, pongArrivesWithinMs);
    QTRY_VERIFY_WITH_TIMEOUT(deadline->remainingTime() > leftBeforePing + 1000, deadlineRestartsWithinMs);
}

// A room holds playerNumPerRoom players, and a sign-in that finds the recruiting room full builds
// the next one. Nothing used to bound how many of those exist at once, which is what maximumRooms
// is for: the sign-in that would need one room more is the one that has to be turned away, since a
// bound the server only notices after building the room would not be a bound.
//
// The value is read from the configuration rather than from a constant inside the server, and the
// case configures the smallest real bound (1) instead of leaning on the default, which is "no
// bound" and would pass whether or not the key is read at all.
void tst_QMdmmNetworking::server_roomCapRefusesTheSignInThatWouldBuildOneMoreRoom()
{
    // The waits in this case each cover a client's loopback connect and its seat in the room; the
    // whole case takes about 0.16 s here in full. A runner publishes one line for the whole suite
    // and no per-case time -- in run 51148371907 that line reads 49.04 s (windows-latest Release)
    // to 63.75 s (macos-latest MinSizeRel) -- so the bounds below are estimates, several times
    // anything the local wait costs.

    // p1's connect and its seat in the room.
    constexpr int p1SignsInWithinMs = 5000;
    // p2's connect and its seat in the room with p1, which fills it.
    constexpr int p2JoinsTheRoomWithinMs = 5000;
    // The server recording the refusal of p3's sign-in.
    constexpr int refusalRecordedWithinMs = 5000;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16395);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(0); // the seated players never answer; that timer is not this case's
    serverConf.setMaximumRooms(1);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16395"_s;

    auto *p1 = new Client(ClientConfiguration(), &server);
    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p1->objectName()) != nullptr, p1SignsInWithinMs);

    auto *p2 = new Client(ClientConfiguration(), &server);
    QVERIFY(p2->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p2->objectName()) != nullptr, p2JoinsTheRoomWithinMs);

    // The one room this configuration allows is full, so its game has started.
    const QJsonObject beforeRefusal = server.status();
    QCOMPARE(beforeRefusal.value(u"rooms"_s).toInt(), 1);
    QCOMPARE(beforeRefusal.value(u"players"_s).toInt(), 2);
    QCOMPARE(beforeRefusal.value(u"games"_s).toInt(), 1);

    // The socket the server turned away, found by the reason it recorded: no other path in this
    // server writes a message mentioning a maximum number of rooms.
    const auto refused = [&server]() -> Socket * {
        for (Socket *socket : server.findChildren<Socket *>()) {
            if (socket->error().has_value() && socket->error()->errorString.contains(u"its maximum"_s))
                return socket;
        }
        return nullptr;
    };

    auto *p3 = new Client(ClientConfiguration(), &server);
    QVERIFY(p3->connectToHost(host, Data::StateOnlineBot));

    QTRY_VERIFY_WITH_TIMEOUT(refused() != nullptr, refusalRecordedWithinMs);
    QCOMPARE(refused()->error()->code, Socket::ProtocolError);

    // Nothing was built for it: the count the configuration allows is the count the server holds,
    // and the player that was turned away has no seat.
    const QJsonObject afterRefusal = server.status();
    QCOMPARE(afterRefusal.value(u"rooms"_s).toInt(), 1);
    QCOMPARE(afterRefusal.value(u"players"_s).toInt(), 2);
    // A client's mirror room exists from construction on (it is empty until something arrives), so
    // what "no seat" looks like here is the absence of the player in it, not a null room.
    QVERIFY(p3->room()->player(p3->objectName()) == nullptr);

    // The players that were already seated keep their room. The bound is about the room count, not
    // about a player who is already in one.
    QVERIFY(p1->room() != nullptr);
    QVERIFY(p1->room()->player(p2->objectName()) != nullptr);

    // Out of the way before the case ends: a client that was refused keeps retrying, and every
    // retry is another sign-in this case has already had its answer from.
    delete p3;
}

// The control for the case above: the same three sign-ins without a bound configured, which is
// what a server that never heard of the key looks like. Left at its default, the key must bound
// nothing at all -- the third player's room is built exactly as it was before the key existed.
void tst_QMdmmNetworking::server_noRoomCapLetsTheThirdPlayerBuildASecondRoom()
{
    // The waits in this case each cover a client's loopback connect and its seat in a room; the
    // whole case takes about 0.16 s here in full. A runner publishes one line for the whole suite
    // and no per-case time -- in run 51148371907 that line reads 49.04 s (windows-latest Release)
    // to 63.75 s (macos-latest MinSizeRel) -- so the bounds below are estimates, several times
    // anything the local wait costs.

    // p1's connect and its seat in room 1.
    constexpr int p1SignsInWithinMs = 5000;
    // p2's connect and its seat in room 1 with p1, which fills it.
    constexpr int p2JoinsTheRoomWithinMs = 5000;
    // p3's connect and its seat in room 2, built for it.
    constexpr int p3SignsInWithinMs = 5000;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16396);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(0); // the seated players never answer; that timer is not this case's

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16396"_s;

    auto *p1 = new Client(ClientConfiguration(), &server);
    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p1->objectName()) != nullptr, p1SignsInWithinMs);

    auto *p2 = new Client(ClientConfiguration(), &server);
    QVERIFY(p2->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p2->objectName()) != nullptr, p2JoinsTheRoomWithinMs);

    auto *p3 = new Client(ClientConfiguration(), &server);
    QVERIFY(p3->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p3->room() != nullptr && p3->room()->player(p3->objectName()) != nullptr, p3SignsInWithinMs);

    // Two rooms, three players, and only the first room has started its game.
    const QJsonObject ob = server.status();
    QCOMPARE(ob.value(u"rooms"_s).toInt(), 2);
    QCOMPARE(ob.value(u"players"_s).toInt(), 3);
    QCOMPARE(ob.value(u"games"_s).toInt(), 1);
}

// An observer is a connection, not a seat: the handshake accepts it only while a game is in
// progress that seats the player it names, and the connection it accepts is left up -- past the
// sign-in deadline that reaps a peer which never spoke -- with no agent or seat added anywhere.
// Its pings are answered like any other connection's, and the room's own counts stay the players'.
void tst_QMdmmNetworking::server_acceptsAnObserverOnlyForARunningGame()
{
    // Waits: each covers one loopback handshake or one answer. The bounds are several times what
    // those cost locally.
    constexpr int playerSitsDownWithinMs = 5000;
    constexpr int peerConnectsWithinMs = 5000;
    constexpr int versionArrivesWithinMs = 5000;
    constexpr int pongsArriveWithinMs = 5000;
    // The sign-in deadline of this server is 2 s (the least the configuration allows): the wait is
    // that deadline plus a margin, and what it asserts is an absence -- that no drop happens while
    // one whole deadline passes.
    constexpr int oneSignInDeadlineMs = 2500;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(3);
    serverConf.setTcpPort(16401);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(0);
    serverConf.setSignInTimeout(2);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16401"_s;

    auto *p1 = new Client(ClientConfiguration(), &server);
    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    auto *p2 = new Client(ClientConfiguration(), &server);
    QVERIFY(p2->connectToHost(host, Data::StateOnlineBot));
    auto *p3 = new Client(ClientConfiguration(), &server);
    QVERIFY(p3->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p3->objectName()) != nullptr, playerSitsDownWithinMs);
    QTRY_COMPARE_WITH_TIMEOUT(server.status().value(u"games"_s).toInt(), 1, playerSitsDownWithinMs);
    QCOMPARE(server.status().value(u"players"_s).toInt(), 3);

    const qsizetype agentsBefore = serverAgentCount(server);

    // The dropped flag and the pong count are written from lambdas whose context is the socket
    // below: destroying the socket emits disconnected, which runs the lambda. Declared before the
    // socket, they are destroyed after it, so the write from that emission lands in storage that
    // is still alive; declared where they are used, they would already be gone (AddressSanitizer
    // calls that stack-use-after-scope).
    bool peerDropped = false;
    int pongs = 0;

    QTcpSocket peer;
    peer.connectToHost(QHostAddress::LocalHost, 16401);
    QVERIFY(peer.waitForConnected(peerConnectsWithinMs));

    QObject::connect(&peer, &QAbstractSocket::disconnected, &peer, [&peerDropped]() { peerDropped = true; });

    // The version packet is the server accepting the connection -- and arming the deadline below.
    // It is left in the buffer for the line reader below, which counts only the pongs it carries.
    QVERIFY2(QTest::qWaitFor([&peer]() { return peer.canReadLine(); }, versionArrivesWithinMs), "the server never introduced the peer's connection");

    QObject::connect(&peer, &QAbstractSocket::readyRead, &peer, [&peer, &pongs]() {
        while (peer.canReadLine()) {
            const Packet packet = Packet::fromJson(peer.readLine());
            if (packet.type() == Protocol::TypeNotify && packet.notifyId() == Protocol::NotifyPongServer)
                ++pongs;
        }
    });

    QJsonObject observeValue;
    observeValue.insert(u"observerName"_s, u"watcher"_s);
    observeValue.insert(u"playerName"_s, p1->objectName());
    peer.write(Packet(Protocol::NotifyObserve, observeValue).serialize().append('\n'));
    peer.flush();

    // One whole sign-in deadline passes; an accepted observer is not a peer that never spoke.
    QTest::qWait(oneSignInDeadlineMs);
    QVERIFY2(!peerDropped, "the server dropped an observer it had accepted");
    QCOMPARE(peer.state(), QAbstractSocket::ConnectedState);

    peer.write(Packet(Protocol::NotifyPingServer, QJsonValue(qint64(1))).serialize().append('\n'));
    peer.flush();
    QTRY_COMPARE_WITH_TIMEOUT(pongs, 1, pongsArriveWithinMs);

    // The observer is not in the room: neither the room's counts nor its agents moved.
    QCOMPARE(server.status().value(u"rooms"_s).toInt(), 1);
    QCOMPARE(server.status().value(u"games"_s).toInt(), 1);
    QCOMPARE(server.status().value(u"players"_s).toInt(), 3);
    QCOMPARE(serverAgentCount(server), agentsBefore);
}

// The other side of the observe handshake: an observe refused because there is no game in progress
// to watch -- because the room is still recruiting, because the fields do not make an observe, or
// because the game is already over -- leaves the connection dropped with a ProtocolError and the
// server's rooms and agents as they were. An accepted observer's connection ends with the game it
// watched.
void tst_QMdmmNetworking::server_turnsAwayAnObserverWithoutARunningGame()
{
    // Waits: each covers one loopback handshake or one answer. The bounds are several times what
    // those cost locally.
    constexpr int playerSitsDownWithinMs = 5000;
    constexpr int peerConnectsWithinMs = 5000;
    constexpr int versionArrivesWithinMs = 5000;
    constexpr int peerDroppedWithinMs = 10000;
    constexpr int pongsArriveWithinMs = 5000;
    // A wait to let the server answer an accepted observe with nothing: the point is that the
    // connection is still up after the event loop has run a few turns, which the ping that follows
    // then proves as well.
    constexpr int stillConnectedCheckMs = 300;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16402);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(0);
    serverConf.setSignInTimeout(60);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16402"_s;

    // One player sits in a room of two: the room is recruiting and no game has started.
    auto *p1 = new Client(ClientConfiguration(), &server);
    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p1->objectName()) != nullptr, playerSitsDownWithinMs);
    QCOMPARE(server.status().value(u"games"_s).toInt(), 0);

    const qsizetype agentsBefore = serverAgentCount(server);

    const auto refused = [&](const QByteArray &frame, const QString &reason) {
        const auto matchingErrors = [&]() {
            qsizetype count = 0;
            for (const Socket *socket : server.findChildren<Socket *>()) {
                if (socket->error().has_value() && socket->error()->code == Socket::ProtocolError && socket->error()->errorString.contains(reason))
                    ++count;
            }
            return count;
        };
        const qsizetype before = matchingErrors();

        // Declared before the socket for the same reason as the flag in the accepting case: the
        // socket's destructor emits disconnected, which runs the lambda that writes it.
        bool peerDropped = false;

        QTcpSocket peer;
        peer.connectToHost(QHostAddress::LocalHost, 16402);
        QVERIFY2(peer.waitForConnected(peerConnectsWithinMs), "the refused peer never connected");
        QObject::connect(&peer, &QAbstractSocket::disconnected, &peer, [&peerDropped]() { peerDropped = true; });
        QVERIFY2(QTest::qWaitFor([&peer]() { return peer.canReadLine(); }, versionArrivesWithinMs), "the server never introduced the refused peer's connection");

        peer.write(frame);
        peer.flush();
        QVERIFY2(QTest::qWaitFor([&peerDropped]() { return peerDropped; }, peerDroppedWithinMs), "the server kept an observe it should have refused");
        QCOMPARE(matchingErrors(), before + 1);
    };

    // Nobody named is seated in any running room yet.
    {
        QJsonObject value;
        value.insert(u"observerName"_s, u"watcher"_s);
        value.insert(u"playerName"_s, p1->objectName());
        refused(Packet(Protocol::NotifyObserve, value).serialize().append('\n'), u"no game in progress"_s);
    }

    // The fields are read before the room is: a payload that is not an object, or that lacks a
    // string observerName or playerName, is refused naming the field that failed.
    {
        refused(Packet(Protocol::NotifyObserve, QJsonValue()).serialize().append('\n'), u"observe needs an object"_s);

        QJsonObject noObserver;
        noObserver.insert(u"playerName"_s, p1->objectName());
        refused(Packet(Protocol::NotifyObserve, noObserver).serialize().append('\n'), u"observerName"_s);

        QJsonObject numericObserver;
        numericObserver.insert(u"observerName"_s, 7);
        numericObserver.insert(u"playerName"_s, p1->objectName());
        refused(Packet(Protocol::NotifyObserve, numericObserver).serialize().append('\n'), u"observerName"_s);

        QJsonObject noPlayer;
        noPlayer.insert(u"observerName"_s, u"watcher"_s);
        refused(Packet(Protocol::NotifyObserve, noPlayer).serialize().append('\n'), u"playerName"_s);

        QJsonObject listPlayer;
        listPlayer.insert(u"observerName"_s, u"watcher"_s);
        listPlayer.insert(u"playerName"_s, QJsonArray {1, 2});
        refused(Packet(Protocol::NotifyObserve, listPlayer).serialize().append('\n'), u"playerName"_s);
    }

    // None of the refusals added a seat, an agent, or a changed count.
    QCOMPARE(server.status().value(u"rooms"_s).toInt(), 1);
    QCOMPARE(server.status().value(u"games"_s).toInt(), 0);
    QCOMPARE(server.status().value(u"players"_s).toInt(), 1);
    QCOMPARE(serverAgentCount(server), agentsBefore);

    // The second player fills the room: the game starts, and an observer of a seat in it is accepted.
    auto *p2 = new Client(ClientConfiguration(), &server);
    QVERIFY(p2->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p2->objectName()) != nullptr, playerSitsDownWithinMs);
    QTRY_COMPARE_WITH_TIMEOUT(server.status().value(u"games"_s).toInt(), 1, playerSitsDownWithinMs);
    const qsizetype agentsWithFullRoom = serverAgentCount(server);

    // Declared before the socket for the same reason as the flag in the accepting case: the
    // socket's destructor emits disconnected, which runs the lambda that writes it.
    bool observerDropped = false;
    int pongs = 0;

    QTcpSocket observer;
    observer.connectToHost(QHostAddress::LocalHost, 16402);
    QVERIFY(observer.waitForConnected(peerConnectsWithinMs));

    QObject::connect(&observer, &QAbstractSocket::disconnected, &observer, [&observerDropped]() { observerDropped = true; });
    QVERIFY2(QTest::qWaitFor([&observer]() { return observer.canReadLine(); }, versionArrivesWithinMs), "the server never introduced the observer's connection");

    // Attached after the version wait: it reads every line the observer gets, including the one
    // already buffered, and counts only the pongs among them.
    QObject::connect(&observer, &QAbstractSocket::readyRead, &observer, [&observer, &pongs]() {
        while (observer.canReadLine()) {
            const Packet packet = Packet::fromJson(observer.readLine());
            if (packet.type() == Protocol::TypeNotify && packet.notifyId() == Protocol::NotifyPongServer)
                ++pongs;
        }
    });

    QJsonObject observeValue;
    observeValue.insert(u"observerName"_s, u"watcher"_s);
    observeValue.insert(u"playerName"_s, p1->objectName());
    observer.write(Packet(Protocol::NotifyObserve, observeValue).serialize().append('\n'));
    observer.flush();

    QTest::qWait(stillConnectedCheckMs);
    QVERIFY2(!observerDropped, "the server turned away an observe of a running game");
    observer.write(Packet(Protocol::NotifyPingServer, QJsonValue(qint64(1))).serialize().append('\n'));
    observer.flush();
    QTRY_COMPARE_WITH_TIMEOUT(pongs, 1, pongsArriveWithinMs);
    QCOMPARE(serverAgentCount(server), agentsWithFullRoom);
    QCOMPARE(server.status().value(u"players"_s).toInt(), 2);

    // The game ends when the players disconnect: the observer's connection is closed with it, and
    // an observe arriving after that finds no game in progress and never becomes an agent.
    p1->disconnectFromHost();
    p2->disconnectFromHost();
    QVERIFY2(QTest::qWaitFor([&observerDropped]() { return observerDropped; }, peerDroppedWithinMs), "the server kept an observer after its game ended");
    QTRY_COMPARE_WITH_TIMEOUT(server.status().value(u"rooms"_s).toInt(), 0, peerDroppedWithinMs);

    const qsizetype agentsAfterGame = serverAgentCount(server);
    {
        QJsonObject value;
        value.insert(u"observerName"_s, u"watcher"_s);
        value.insert(u"playerName"_s, p1->objectName());
        refused(Packet(Protocol::NotifyObserve, value).serialize().append('\n'), u"no game in progress"_s);
    }
    QCOMPARE(serverAgentCount(server), agentsAfterGame);
    QCOMPARE(server.status().value(u"rooms"_s).toInt(), 0);
    QCOMPARE(server.status().value(u"players"_s).toInt(), 0);
}

// An observer's stream is the seat's view as the seat's record holds it: the notifications from
// agents that went out of that seat's connection, from the configuration it joined under onward,
// and the lines the game appends to the record afterwards. Requests, replies, up-link packets and
// the server's own notifies are not handed over, and an observer that closes its connection leaves
// the server and the room as they were.
void tst_QMdmmNetworking::server_observerFollowsTheSeatView()
{
    // Waits: each covers one loopback handshake or one answer with the server in the same process.
    // The bounds are several times what those cost locally; the case takes about 0.4 s here in
    // full, most of it the waits that hold a poll turn.
    constexpr int playerSitsDownWithinMs = 5000;
    constexpr int spokenTextArrivesWithinMs = 5000;
    constexpr int peerConnectsWithinMs = 5000;
    constexpr int versionArrivesWithinMs = 5000;
    // The observer's stream, read from the seat's record from its start: the configuration and the
    // speech made before the observe.
    constexpr int historyArrivesWithinMs = 5000;
    // A line the game appends after the observe reaching the observer. The server reads the record
    // every 100 ms, so locally this takes a fraction of a second.
    constexpr int newEventArrivesWithinMs = 5000;
    // Letting several poll turns pass after a line has been handed over, and after the observer has
    // gone, to hold that nothing is handed over twice and the close leaves no error behind.
    constexpr int pollTurnsMs = 500;

    // The observer's close must not leave a warning from the follow behind.
    QTest::failOnWarning(QRegularExpression(u"the view of .* stops here"_s));

    LogicConfiguration conf = LogicConfiguration::defaults();
    conf.setInitialMaxHp(7);

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16403);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(0);
    serverConf.setSignInTimeout(60);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16403"_s;

    auto *p1 = new Client(ClientConfiguration(), &server);
    auto *p2 = new Client(ClientConfiguration(), &server);
    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p1->objectName()) != nullptr, playerSitsDownWithinMs);
    QVERIFY(p2->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p2->objectName()) != nullptr, playerSitsDownWithinMs);
    QTRY_COMPARE_WITH_TIMEOUT(server.status().value(u"games"_s).toInt(), 1, playerSitsDownWithinMs);

    // Something said before anyone watches: the seat's record holds it, so the observer is handed
    // it as part of the history.
    QString heardBefore;
    connect(p2->agent(), &Agent::speakNotified, &server, [&heardBefore](const QString &, const QString &content) { heardBefore = content; });
    p1->agent()->speak(u"before the watcher"_s);
    QTRY_COMPARE_WITH_TIMEOUT(heardBefore, u"before the watcher"_s, spokenTextArrivesWithinMs);

    // Declared before the socket for the same reason as the flag in the accepting case: destroying
    // the socket emits disconnected, which runs the lambda that writes it.
    bool observerDropped = false;
    QList<Packet> observed;

    QTcpSocket observer;
    observer.connectToHost(QHostAddress::LocalHost, 16403);
    QVERIFY(observer.waitForConnected(peerConnectsWithinMs));
    QObject::connect(&observer, &QAbstractSocket::disconnected, &observer, [&observerDropped]() { observerDropped = true; });
    QVERIFY2(QTest::qWaitFor([&observer]() { return observer.canReadLine(); }, versionArrivesWithinMs), "the server never introduced the observer's connection");

    // The introduction is its own line before the observe, read here so the list holds what the
    // observe produces.
    QCOMPARE(Packet::fromJson(observer.readLine()).notifyId(), Protocol::NotifyVersion);

    QObject::connect(&observer, &QAbstractSocket::readyRead, &observer, [&observer, &observed]() {
        while (observer.canReadLine())
            observed.append(Packet::fromJson(observer.readLine()));
    });

    QJsonObject observeValue;
    observeValue.insert(u"observerName"_s, u"watcher"_s);
    observeValue.insert(u"playerName"_s, p1->objectName());
    observer.write(Packet(Protocol::NotifyObserve, observeValue).serialize().append('\n'));
    observer.flush();

    // The spoken content travels base64-encoded (see doc/protocol.md).
    auto spokenCount = [&observed](const QString &content) {
        int count = 0;
        for (const Packet &packet : observed) {
            if (packet.type() != Protocol::TypeNotify || packet.notifyId() != Protocol::NotifySpoken)
                continue;
            const QString carried = QString::fromUtf8(QByteArray::fromBase64(packet.value().toObject().value(u"content"_s).toString().toUtf8()));
            if (carried == content)
                ++count;
        }
        return count;
    };

    QTRY_VERIFY_WITH_TIMEOUT(spokenCount(u"before the watcher"_s) == 1, historyArrivesWithinMs);

    // The record is handed over from its start: the configuration the seat joined under comes
    // first, with the rules and session settings the room was built with, then who took the seats
    // and the game's start.
    QVERIFY(!observed.isEmpty());
    QCOMPARE(observed.first().type(), Protocol::TypeNotify);
    QCOMPARE(observed.first().notifyId(), Protocol::NotifyConfiguration);
    const QJsonObject pair = observed.first().value().toObject();
    LogicConfiguration seenConf;
    SessionConfiguration seenSession;
    QVERIFY(seenConf.deserialize(pair.value(u"logic"_s)));
    QVERIFY(seenSession.deserialize(pair.value(u"session"_s)));
    QCOMPARE(seenConf.initialMaxHp(), conf.initialMaxHp());
    QCOMPARE(seenSession.playerNumPerRoom(), serverConf.playerNumPerRoom());

    bool sawP1 = false;
    bool sawP2 = false;
    bool sawGameStart = false;
    for (const Packet &packet : observed) {
        if (packet.type() != Protocol::TypeNotify)
            continue;
        if (packet.notifyId() == Protocol::NotifyPlayerAdded) {
            const QString name = packet.value().toObject().value(u"playerName"_s).toString();
            if (name == p1->objectName())
                sawP1 = true;
            if (name == p2->objectName())
                sawP2 = true;
        }
        if (packet.notifyId() == Protocol::NotifyGameStart)
            sawGameStart = true;
    }
    QVERIFY(sawP1 && sawP2 && sawGameStart);

    // Only the agent-mask notifies: no request, no reply, no up-link notify and no notify from the
    // server. The observer has not pinged, so its own pong is not among them either.
    for (const Packet &packet : observed) {
        QVERIFY2(packet.type() == Protocol::TypeNotify, "the observer stream carried a packet that is not a notify");
        QVERIFY2((packet.notifyId() & Protocol::NotifyFromAgentMask) != 0, "the observer stream carried a notify outside the agent mask");
    }

    // A line the game appends after the observe reaches the observer on a later poll turn.
    p1->agent()->speak(u"after the watcher"_s);
    QTRY_VERIFY_WITH_TIMEOUT(spokenCount(u"after the watcher"_s) == 1, newEventArrivesWithinMs);

    // Several poll turns later it has not been handed over a second time, and neither has the
    // history before it.
    QTest::qWait(pollTurnsMs);
    QCOMPARE(spokenCount(u"after the watcher"_s), 1);
    QCOMPARE(spokenCount(u"before the watcher"_s), 1);

    const QJsonObject statusBeforeClose = server.status();
    const qsizetype agentsBeforeClose = serverAgentCount(server);

    observer.disconnectFromHost();
    QTRY_VERIFY_WITH_TIMEOUT(observerDropped, newEventArrivesWithinMs);
    QTest::qWait(pollTurnsMs);

    // The close is the peer going away, not a fault: no socket on the server records a protocol
    // error, and the room is as it was. (A transport error is the ordinary record of a peer that
    // closed its connection; a protocol error is what the server raises for a peer it cannot use.)
    const QList<Socket *> serverSockets = server.findChildren<Socket *>();
    for (const Socket *socket : serverSockets) {
        if (socket->hasError())
            QVERIFY2(socket->error()->code != Socket::ProtocolError, "the server recorded a protocol error when the observer closed");
    }
    QCOMPARE(server.status(), statusBeforeClose);
    QCOMPARE(serverAgentCount(server), agentsBeforeClose);

    // The remaining players are unaffected: what one says still reaches the other.
    QString heardAfterClose;
    connect(p2->agent(), &Agent::speakNotified, &server, [&heardAfterClose](const QString &, const QString &content) {
        if (content == u"after the watcher left"_s)
            heardAfterClose = content;
    });
    p1->agent()->speak(u"after the watcher left"_s);
    QTRY_COMPARE_WITH_TIMEOUT(heardAfterClose, u"after the watcher left"_s, spokenTextArrivesWithinMs);
}

// The observer connection carries the silence deadline a signed-in connection does: armed when the
// observe is accepted, restarted by every packet the observer sends, and fired it drops the
// connection with a protocol error naming the silence. The room is untouched.
void tst_QMdmmNetworking::server_reapsAnObserverThatGoesSilent()
{
    // Waits: each covers one loopback handshake or one answer with the server in the same process;
    // the case takes about 2.5 s here in full, most of that the fixed pause in the middle.
    constexpr int playerSitsDownWithinMs = 5000;
    constexpr int peerConnectsWithinMs = 5000;
    constexpr int versionArrivesWithinMs = 5000;
    constexpr int peerDroppedWithinMs = 10000;
    constexpr int pongArrivesWithinMs = 5000;
    constexpr int deadlineRestartsWithinMs = 5000;
    // A few event loop turns to see that the accepted observe leaves the connection up before the
    // deadline's state is read; the ping that follows proves it as well.
    constexpr int stillConnectedCheckMs = 300;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16404);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(0);
    serverConf.setSignInTimeout(60);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16404"_s;

    auto *p1 = new Client(ClientConfiguration(), &server);
    auto *p2 = new Client(ClientConfiguration(), &server);
    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p1->objectName()) != nullptr, playerSitsDownWithinMs);
    QVERIFY(p2->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p2->objectName()) != nullptr, playerSitsDownWithinMs);
    QTRY_COMPARE_WITH_TIMEOUT(server.status().value(u"games"_s).toInt(), 1, playerSitsDownWithinMs);

    // Declared before the socket for the same reason as the flag in the accepting case: destroying
    // the socket emits disconnected, which runs the lambda that writes it.
    bool observerDropped = false;
    int pongs = 0;

    QTcpSocket observer;
    observer.connectToHost(QHostAddress::LocalHost, 16404);
    QVERIFY(observer.waitForConnected(peerConnectsWithinMs));
    QObject::connect(&observer, &QAbstractSocket::disconnected, &observer, [&observerDropped]() { observerDropped = true; });
    QVERIFY2(QTest::qWaitFor([&observer]() { return observer.canReadLine(); }, versionArrivesWithinMs), "the server never introduced the observer's connection");

    QObject::connect(&observer, &QAbstractSocket::readyRead, &observer, [&observer, &pongs]() {
        while (observer.canReadLine()) {
            const Packet packet = Packet::fromJson(observer.readLine());
            if (packet.type() == Protocol::TypeNotify && packet.notifyId() == Protocol::NotifyPongServer)
                ++pongs;
        }
    });

    // Why the connection went away, recorded as it goes: the socket is gone once the connection
    // lets go of it.
    QString dropReason;
    for (Socket *socket : server.findChildren<Socket *>()) {
        connect(socket, &Socket::socketDisconnected, &server, [socket, &dropReason]() {
            if (socket->error().has_value() && socket->error()->code == Socket::ProtocolError)
                dropReason = socket->error()->errorString;
        });
    }

    QJsonObject observeValue;
    observeValue.insert(u"observerName"_s, u"silent watcher"_s);
    observeValue.insert(u"playerName"_s, p1->objectName());
    observer.write(Packet(Protocol::NotifyObserve, observeValue).serialize().append('\n'));
    observer.flush();

    QTest::qWait(stillConnectedCheckMs);
    QVERIFY2(!observerDropped, "the server turned away an observe of a running game");

    QTimer *deadline = nullptr;
    const QList<QTimer *> timers = server.findChildren<QTimer *>();
    for (QTimer *timer : timers) {
        if (timer->objectName() == u"observerSilenceDeadline"_s)
            deadline = timer;
    }
    QVERIFY2(deadline != nullptr, "the observer connection carries no silence deadline");

    // The interval is pinned for the same reason as the signed-in connection's deadline: the client
    // pings every 30 seconds, and this is three of those. Changing the constant is changing what
    // this case says, and the failure should say so.
    QCOMPARE(deadline->interval(), 90000);
    QVERIFY(deadline->isSingleShot());
    QVERIFY(deadline->isActive());

    // Long enough that a deadline which is not restarted has visibly less than its interval left.
    QTest::qWait(2000);
    const std::int64_t leftBeforePing = deadline->remainingTime();
    QVERIFY2(leftBeforePing > 80000 && leftBeforePing <= 88500, "the deadline did not start when the observe was accepted");

    observer.write(Packet(Protocol::NotifyPingServer, QJsonValue(qint64(0))).serialize().append('\n'));
    observer.flush();

    // The ping is answered -- proof it arrived -- and the deadline is back near a whole interval,
    // which is what the restart did.
    QTRY_COMPARE_WITH_TIMEOUT(pongs, 1, pongArrivesWithinMs);
    QTRY_VERIFY_WITH_TIMEOUT(deadline->remainingTime() > leftBeforePing + 1000, deadlineRestartsWithinMs);

    // Fire the deadline instead of waiting out its interval: the observer is dropped with the
    // silence as the reason, and the players are untouched.
    deadline->setInterval(0);
    deadline->start();
    QVERIFY2(QTest::qWaitFor([&observerDropped]() { return observerDropped; }, peerDroppedWithinMs), "the server kept an observer that had stopped speaking");
    QVERIFY2(dropReason.contains(u"sent nothing"_s), qPrintable(u"expected the recorded reason to say the observer had stopped speaking, got \"%1\""_s.arg(dropReason)));

    QVERIFY(p1->isConnected());
    QVERIFY(p2->isConnected());
    QCOMPARE(server.status().value(u"rooms"_s).toInt(), 1);
    QCOMPARE(server.status().value(u"games"_s).toInt(), 1);
    QCOMPARE(server.status().value(u"players"_s).toInt(), 2);
}

// The observer's view reaches the end of the game it watches. The seat's record is closed when its
// NotifyGameOver line goes in, and the observer's connection is closed with the game: the line was
// appended after the last follow poll, so it reaches the observer only if the lines appended since
// that poll are handed over before the close.
void tst_QMdmmNetworking::server_observerGetsTheGameOverLineBeforeItsClose()
{
    // Waits: each covers one loopback handshake, one answer or one round played in this process.
    // The bounds are several times what those cost locally; the round itself is dealt in a
    // fraction of a second here.
    constexpr int playerSitsDownWithinMs = 5000;
    constexpr int peerConnectsWithinMs = 5000;
    constexpr int versionArrivesWithinMs = 5000;
    // The history is handed over on the first follow poll after the observe is accepted.
    constexpr int historyArrivesWithinMs = 5000;
    constexpr int gameOverArrivesWithinMs = 15000;
    // The close belongs to the game over, so it follows the round rather than being waited out.
    constexpr int peerDroppedWithinMs = 15000;

    // The observer's close must not leave a warning from the follow behind.
    QTest::failOnWarning(QRegularExpression(u"the view of .* stops here"_s));

    // A game that is over after one round (the setup of server_keepsOneFilePerConnection): the
    // one kill this round can produce leaves the killer with a single upgrade point to spend, and
    // spending it leaves that player with nothing left to upgrade.
    LogicConfiguration conf = LogicConfiguration::defaults();
    conf.setInitialMaxHp(1);
    conf.setMaximumMaxHp(1);
    conf.setInitialKnifeDamage(1);
    conf.setMaximumKnifeDamage(2);
    conf.setInitialHorseDamage(1);
    conf.setMaximumHorseDamage(1);
    conf.setPunishHpModifier(0); // no self-punish for slashing, so the killer survives its own round

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16405);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(0);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16405"_s;

    auto *p1 = new Client(ClientConfiguration(), &server);
    auto *p2 = new Client(ClientConfiguration(), &server);

    // Answers are held until the observer has been accepted and its history handed over: the
    // requests go out as soon as the room fills, and a round this short would otherwise be played
    // out before anyone asked to watch it.
    bool playing = false;
    bool p1Picked = false;
    bool p2Picked = false;

    auto *p1Agent = p1->agent();
    auto *p2Agent = p2->agent();

    connect(p1Agent, &Agent::rockPaperScissorsRequested, &server, [&playing, &p1Picked, p1Agent]() {
        if (playing)
            p1Agent->rockPaperScissors(Data::Rock);
        else
            p1Picked = true;
    });
    connect(p2Agent, &Agent::rockPaperScissorsRequested, &server, [&playing, &p2Picked, p2Agent]() {
        if (playing)
            p2Agent->rockPaperScissors(Data::Scissors);
        else
            p2Picked = true;
    });

    // What the players answer once the game is theirs to play: each answers the requests that are
    // not its move, and the two picks differ -- the same pick on both sides is a tie, and a round
    // of ties is a round that never gets anywhere. p1 wins every rock-paper-scissors (Rock against
    // Scissors), so it is the player who acts: buy a knife, walk to the village, walk to p2's
    // place, slash it. p2 is left with one hit point and never moves.
    const auto answerOrders = [&server](Agent *agent) {
        connect(agent, &Agent::actionOrderRequested, &server, [agent](const QList<int> &remainedOrders, int, int selectionNum) {
            QList<int> order;
            for (int i = 0; i < selectionNum && i < remainedOrders.size(); ++i)
                order << remainedOrders.at(i);
            agent->actionOrder(order);
        });
    };
    answerOrders(p1Agent);
    answerOrders(p2Agent);

    int step = 0;
    connect(p1Agent, &Agent::actionRequested, &server, [p1, p2, &step](int) {
        Agent *agent = p1->agent();
        switch (++step) {
        case 1:
            agent->action(Data::BuyKnife, {}, 0);
            break;
        case 2:
            agent->action(Data::Move, {}, Data::Village);
            break;
        case 3:
            agent->action(Data::Move, {}, p1->room()->player(p2->objectName())->place());
            break;
        case 4:
            agent->action(Data::Slash, p2->objectName(), 0);
            break;
        default:
            agent->action(Data::DoNothing, {}, 0);
            break;
        }
    });
    connect(p2Agent, &Agent::actionRequested, &server, [p2Agent](int) { p2Agent->action(Data::DoNothing, {}, 0); });

    // The upgrade point goes into the knife, which is the only stat this game leaves room in. The
    // reply is what the room mirror says is feasible rather than an empty one: the server's
    // fallback would have to spend the point somewhere, and there is nowhere left.
    const auto answerUpgrades = [&server](Client *player) {
        Agent *agent = player->agent();
        connect(agent, &Agent::upgradeRequested, &server, [player, agent](int remainingTimes) {
            QList<Data::UpgradeItem> items;
            Room *room = player->room();
            Player *me = room != nullptr ? room->player(player->objectName()) : nullptr;
            const int knifeLeft = me != nullptr ? me->upgradeKnifeRemainingTimes() : 0;
            for (int i = 0; i < remainingTimes && i < knifeLeft; ++i)
                items << Data::UpgradeKnife;
            agent->upgrade(items);
        });
    };
    answerUpgrades(p1);
    answerUpgrades(p2);

    // Declared before the socket for the same reason as the flag in the accepting case: destroying
    // the socket emits disconnected, which runs the lambda that writes it.
    bool observerDropped = false;
    bool p1Over = false;
    bool p2Over = false;
    QStringList winners;
    QList<Packet> observed;

    connect(p1Agent, &Agent::gameOverNotified, &server, [&p1Over, &winners](const QStringList &playerNames) {
        p1Over = true;
        winners = playerNames;
    });
    connect(p2Agent, &Agent::gameOverNotified, &server, [&p2Over](const QStringList &) { p2Over = true; });

    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p1->objectName()) != nullptr, playerSitsDownWithinMs);
    QVERIFY(p2->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p2->objectName()) != nullptr, playerSitsDownWithinMs);
    QTRY_COMPARE_WITH_TIMEOUT(server.status().value(u"games"_s).toInt(), 1, playerSitsDownWithinMs);

    QTcpSocket observer;
    observer.connectToHost(QHostAddress::LocalHost, 16405);
    QVERIFY(observer.waitForConnected(peerConnectsWithinMs));
    QObject::connect(&observer, &QAbstractSocket::disconnected, &observer, [&observerDropped]() { observerDropped = true; });
    QVERIFY2(QTest::qWaitFor([&observer]() { return observer.canReadLine(); }, versionArrivesWithinMs), "the server never introduced the observer's connection");
    QCOMPARE(Packet::fromJson(observer.readLine()).notifyId(), Protocol::NotifyVersion);

    QObject::connect(&observer, &QAbstractSocket::readyRead, &observer, [&observer, &observed]() {
        while (observer.canReadLine())
            observed.append(Packet::fromJson(observer.readLine()));
    });

    QJsonObject observeValue;
    observeValue.insert(u"observerName"_s, u"watcher"_s);
    observeValue.insert(u"playerName"_s, p1->objectName());
    observer.write(Packet(Protocol::NotifyObserve, observeValue).serialize().append('\n'));
    observer.flush();

    // The observer's view starts from the first line of the seat's record, the configuration the
    // seat joined under: its arrival is what says the observe was accepted and is being followed.
    QTRY_VERIFY_WITH_TIMEOUT(!observed.isEmpty(), historyArrivesWithinMs);
    QCOMPARE(observed.first().type(), Protocol::TypeNotify);
    QCOMPARE(observed.first().notifyId(), Protocol::NotifyConfiguration);

    // The game plays out from here, the round ending on the line the seat's record is closed with.
    playing = true;
    if (p1Picked)
        p1Agent->rockPaperScissors(Data::Rock);
    if (p2Picked)
        p2Agent->rockPaperScissors(Data::Scissors);

    QVERIFY2(QTest::qWaitFor([&p1Over, &p2Over]() { return p1Over && p2Over; }, gameOverArrivesWithinMs), "the game never reached its end");
    QVERIFY2(QTest::qWaitFor([&observerDropped]() { return observerDropped; }, peerDroppedWithinMs), "the server kept an observer after its game ended");

    // The stream's last packet is the game's last line, with the winners the game was over with.
    QVERIFY2(!observed.isEmpty(), "the observer was handed nothing");
    const Packet last = observed.last();
    QCOMPARE(last.type(), Protocol::TypeNotify);
    QCOMPARE(last.notifyId(), Protocol::NotifyGameOver);
    QCOMPARE(last.value().toArray(), QJsonArray::fromStringList(winners));
    QVERIFY(winners.contains(p1->objectName()));
}

// A connection that observes keeps that role: a sign-in from the observer's socket is turned away
// the way an observe from a player's connection is, so the socket becomes no seat, nothing is built
// for it, and the room it was watching can end without touching a game elsewhere.
void tst_QMdmmNetworking::server_turnsAwayASignInFromAnObserver()
{
    // Waits: each covers one loopback handshake, one answer or one poll turn of the record follow,
    // with the server in the same process; the bounds are several times what those cost locally.
    constexpr int playerSitsDownWithinMs = 5000;
    constexpr int peerConnectsWithinMs = 5000;
    constexpr int versionArrivesWithinMs = 5000;
    constexpr int historyArrivesWithinMs = 5000;
    constexpr int peerDroppedWithinMs = 10000;
    constexpr int roomGoneWithinMs = 10000;
    // A few event loop turns after the refusal, to see that nothing was built for the refused
    // sign-in.
    constexpr int stillUntouchedCheckMs = 300;

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16406);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(0);
    serverConf.setSignInTimeout(60);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16406"_s;

    // Two rooms: p1 and p2 fill the first one and start its game; p3 sits alone in the second.
    auto *p1 = new Client(ClientConfiguration(), &server);
    auto *p2 = new Client(ClientConfiguration(), &server);
    auto *p3 = new Client(ClientConfiguration(), &server);
    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p1->objectName()) != nullptr, playerSitsDownWithinMs);
    QVERIFY(p2->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p2->objectName()) != nullptr, playerSitsDownWithinMs);
    QTRY_COMPARE_WITH_TIMEOUT(server.status().value(u"games"_s).toInt(), 1, playerSitsDownWithinMs);
    QVERIFY(p3->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p3->room() != nullptr && p3->room()->player(p3->objectName()) != nullptr, playerSitsDownWithinMs);
    QCOMPARE(server.status().value(u"rooms"_s).toInt(), 2);
    QCOMPARE(server.status().value(u"games"_s).toInt(), 1);
    QCOMPARE(server.status().value(u"players"_s).toInt(), 3);

    const qsizetype agentsBefore = serverAgentCount(server);

    // Declared before the socket for the same reason as the flag in the accepting case: the
    // socket's destructor emits disconnected, which runs the lambda that writes it.
    bool observerDropped = false;
    QList<Packet> observed;

    QTcpSocket observer;
    observer.connectToHost(QHostAddress::LocalHost, 16406);
    QVERIFY(observer.waitForConnected(peerConnectsWithinMs));
    QObject::connect(&observer, &QAbstractSocket::disconnected, &observer, [&observerDropped]() { observerDropped = true; });
    QVERIFY2(QTest::qWaitFor([&observer]() { return observer.canReadLine(); }, versionArrivesWithinMs), "the server never introduced the observer's connection");
    QCOMPARE(Packet::fromJson(observer.readLine()).notifyId(), Protocol::NotifyVersion);

    QObject::connect(&observer, &QAbstractSocket::readyRead, &observer, [&observer, &observed]() {
        while (observer.canReadLine())
            observed.append(Packet::fromJson(observer.readLine()));
    });

    QJsonObject observeValue;
    observeValue.insert(u"observerName"_s, u"watcher"_s);
    observeValue.insert(u"playerName"_s, p1->objectName());
    observer.write(Packet(Protocol::NotifyObserve, observeValue).serialize().append('\n'));
    observer.flush();

    // The first line of the seat's record arriving says the observe was accepted.
    QTRY_VERIFY_WITH_TIMEOUT(!observed.isEmpty(), historyArrivesWithinMs);
    QCOMPARE(observed.first().type(), Protocol::TypeNotify);
    QCOMPARE(observed.first().notifyId(), Protocol::NotifyConfiguration);

    // Why the observer's connection went away, recorded as it goes: the socket is gone once the
    // connection lets go of it.
    QString dropReason;
    for (Socket *socket : server.findChildren<Socket *>()) {
        connect(socket, &Socket::socketDisconnected, &server, [socket, &dropReason]() {
            if (socket->error().has_value() && socket->error()->code == Socket::ProtocolError)
                dropReason = socket->error()->errorString;
        });
    }

    // A valid sign-in from the observer's socket: the refusal lands before the sign-in builds
    // anything -- no room, no seat, no agent.
    QJsonObject signInValue;
    signInValue.insert(u"playerName"_s, u"intruder"_s);
    signInValue.insert(u"screenName"_s, u"Intruder"_s);
    signInValue.insert(u"agentState"_s, static_cast<int>(Data::StateOnline));
    observer.write(Packet(Protocol::NotifySignIn, signInValue).serialize().append('\n'));
    observer.flush();

    QVERIFY2(QTest::qWaitFor([&observerDropped]() { return observerDropped; }, peerDroppedWithinMs), "the server took a sign-in from an observer's connection");
    QVERIFY2(dropReason.contains(u"already an observer"_s), qPrintable(u"expected the recorded reason to name the observer role, got \"%1\""_s.arg(dropReason)));

    QTest::qWait(stillUntouchedCheckMs);
    QCOMPARE(serverAgentCount(server), agentsBefore);
    QCOMPARE(server.status().value(u"rooms"_s).toInt(), 2);
    QCOMPARE(server.status().value(u"games"_s).toInt(), 1);
    QCOMPARE(server.status().value(u"players"_s).toInt(), 3);

    // The first room's game ends; the player in the second room is untouched by its close.
    p1->disconnectFromHost();
    p2->disconnectFromHost();
    QTRY_COMPARE_WITH_TIMEOUT(server.status().value(u"rooms"_s).toInt(), 1, roomGoneWithinMs);
    QTRY_COMPARE_WITH_TIMEOUT(server.status().value(u"players"_s).toInt(), 1, roomGoneWithinMs);
    QCOMPARE(server.status().value(u"games"_s).toInt(), 0);
    QVERIFY(p3->isConnected());
    QCOMPARE(serverAgentCount(server), 1);
}

// A connection that is already observing keeps that role: a second observe from it is accepted,
// and its view is replaced. The record of the seat it now names is handed over from that record's
// first line again, the lines already sent for the former view are not sent a second time, and
// the former seat's record is no longer followed.
void tst_QMdmmNetworking::server_reobserveReplacesTheObserversView()
{
    // Waits: each covers one loopback handshake, one answer or one poll turn of the record follow,
    // with the server in the same process; the bounds are several times what those cost locally.
    // The case takes about 1.1 s here in full, half of it the pause that holds the poll turns.
    constexpr int playerSitsDownWithinMs = 5000;
    constexpr int peerConnectsWithinMs = 5000;
    constexpr int versionArrivesWithinMs = 5000;
    constexpr int historyArrivesWithinMs = 5000;
    constexpr int newEventArrivesWithinMs = 5000;
    // Letting several poll turns pass after a line is said in the room the observer has left, to
    // hold that the view it left is no longer handed over.
    constexpr int pollTurnsMs = 500;

    // The observer's close must not leave a warning from the follow behind.
    QTest::failOnWarning(QRegularExpression(u"the view of .* stops here"_s));

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16407);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(0);
    serverConf.setSignInTimeout(60);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16407"_s;

    // Two rooms, each full and playing: one to watch first, one to switch to.
    auto *p1 = new Client(ClientConfiguration(), &server);
    auto *p2 = new Client(ClientConfiguration(), &server);
    auto *p3 = new Client(ClientConfiguration(), &server);
    auto *p4 = new Client(ClientConfiguration(), &server);
    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p1->objectName()) != nullptr, playerSitsDownWithinMs);
    QVERIFY(p2->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p2->objectName()) != nullptr, playerSitsDownWithinMs);
    QTRY_COMPARE_WITH_TIMEOUT(server.status().value(u"games"_s).toInt(), 1, playerSitsDownWithinMs);
    QVERIFY(p3->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p3->room() != nullptr && p3->room()->player(p3->objectName()) != nullptr, playerSitsDownWithinMs);
    QVERIFY(p4->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p3->room() != nullptr && p3->room()->player(p4->objectName()) != nullptr, playerSitsDownWithinMs);
    QTRY_COMPARE_WITH_TIMEOUT(server.status().value(u"games"_s).toInt(), 2, playerSitsDownWithinMs);
    QCOMPARE(server.status().value(u"rooms"_s).toInt(), 2);
    QCOMPARE(server.status().value(u"players"_s).toInt(), 4);

    const qsizetype agentsBefore = serverAgentCount(server);

    // Something said in the first room before anyone watches it: the seat's record holds it, so
    // the first view is handed it as part of the history.
    QString heardInTheFirstRoom;
    connect(p2->agent(), &Agent::speakNotified, &server, [&heardInTheFirstRoom](const QString &, const QString &content) {
        if (content == u"in the first room"_s)
            heardInTheFirstRoom = content;
    });
    p1->agent()->speak(u"in the first room"_s);
    QTRY_COMPARE_WITH_TIMEOUT(heardInTheFirstRoom, u"in the first room"_s, newEventArrivesWithinMs);

    // Declared before the socket for the same reason as the flag in the accepting case: the
    // socket's destructor emits disconnected, which runs the lambda that writes it.
    bool observerDropped = false;
    QList<Packet> observed;

    QTcpSocket observer;
    observer.connectToHost(QHostAddress::LocalHost, 16407);
    QVERIFY(observer.waitForConnected(peerConnectsWithinMs));
    QObject::connect(&observer, &QAbstractSocket::disconnected, &observer, [&observerDropped]() { observerDropped = true; });
    QVERIFY2(QTest::qWaitFor([&observer]() { return observer.canReadLine(); }, versionArrivesWithinMs), "the server never introduced the observer's connection");

    // The introduction is its own line before the observe, read here so the list holds what the
    // observe produces.
    QCOMPARE(Packet::fromJson(observer.readLine()).notifyId(), Protocol::NotifyVersion);

    QObject::connect(&observer, &QAbstractSocket::readyRead, &observer, [&observer, &observed]() {
        while (observer.canReadLine())
            observed.append(Packet::fromJson(observer.readLine()));
    });

    // The lines that say which view a stream belongs to: each view opens with the room's
    // configuration line of the record it reads, and names the seats of the room it was recorded
    // in.
    auto configurationLines = [&observed]() {
        int count = 0;
        for (const Packet &packet : observed) {
            if (packet.type() == Protocol::TypeNotify && packet.notifyId() == Protocol::NotifyConfiguration)
                ++count;
        }
        return count;
    };
    auto configurationsAfter = [&observed](qsizetype from) {
        int count = 0;
        for (qsizetype i = from; i < observed.size(); ++i) {
            const Packet &packet = observed.at(i);
            if (packet.type() == Protocol::TypeNotify && packet.notifyId() == Protocol::NotifyConfiguration)
                ++count;
        }
        return count;
    };
    auto addedCount = [&observed](const QString &name) {
        int count = 0;
        for (const Packet &packet : observed) {
            if (packet.type() != Protocol::TypeNotify || packet.notifyId() != Protocol::NotifyPlayerAdded)
                continue;
            if (packet.value().toObject().value(u"playerName"_s).toString() == name)
                ++count;
        }
        return count;
    };
    // The spoken content travels base64-encoded (see doc/protocol.md).
    auto spokenCount = [&observed](const QString &content) {
        int count = 0;
        for (const Packet &packet : observed) {
            if (packet.type() != Protocol::TypeNotify || packet.notifyId() != Protocol::NotifySpoken)
                continue;
            const QString carried = QString::fromUtf8(QByteArray::fromBase64(packet.value().toObject().value(u"content"_s).toString().toUtf8()));
            if (carried == content)
                ++count;
        }
        return count;
    };

    QJsonObject firstObserve;
    firstObserve.insert(u"observerName"_s, u"watcher"_s);
    firstObserve.insert(u"playerName"_s, p1->objectName());
    observer.write(Packet(Protocol::NotifyObserve, firstObserve).serialize().append('\n'));
    observer.flush();

    // The first seat's record arrives from its start: its configuration line opens it, followed
    // by the seats of that room and the speech said before the observer came.
    QTRY_VERIFY_WITH_TIMEOUT(configurationLines() == 1 && spokenCount(u"in the first room"_s) == 1, historyArrivesWithinMs);
    QCOMPARE(observed.first().type(), Protocol::TypeNotify);
    QCOMPARE(observed.first().notifyId(), Protocol::NotifyConfiguration);
    QCOMPARE(addedCount(p1->objectName()), 1);
    QCOMPARE(addedCount(p2->objectName()), 1);

    const qsizetype linesOfFirstView = observed.size();

    // A second observe on the same connection: not refused, and it replaces the view.
    QJsonObject secondObserve;
    secondObserve.insert(u"observerName"_s, u"watcher"_s);
    secondObserve.insert(u"playerName"_s, p3->objectName());
    observer.write(Packet(Protocol::NotifyObserve, secondObserve).serialize().append('\n'));
    observer.flush();

    // The newly named seat's record is handed over from its first line again -- a second
    // configuration line opens it -- and the seats of its room are named after it.
    QTRY_VERIFY_WITH_TIMEOUT(configurationLines() == 2 && addedCount(p3->objectName()) == 1 && addedCount(p4->objectName()) == 1, historyArrivesWithinMs);
    QVERIFY2(!observerDropped, "the server turned away a second observe from an observer connection");
    QVERIFY2(configurationsAfter(linesOfFirstView) == 1, "the second view did not open with a configuration line of its own");

    // The first view is not sent again: the seats of its room and the line it carried appear once.
    QCOMPARE(addedCount(p1->objectName()), 1);
    QCOMPARE(addedCount(p2->objectName()), 1);
    QCOMPARE(spokenCount(u"in the first room"_s), 1);

    // The former view is no longer followed: something said in the room the observer left does
    // not reach it, while something said in the room it watches now does.
    p1->agent()->speak(u"in the room the observer left"_s);
    QTest::qWait(pollTurnsMs);
    QCOMPARE(spokenCount(u"in the room the observer left"_s), 0);

    p3->agent()->speak(u"in the room the observer watches"_s);
    QTRY_VERIFY_WITH_TIMEOUT(spokenCount(u"in the room the observer watches"_s) == 1, newEventArrivesWithinMs);

    // The entry was replaced, not added beside the old one: the socket carries one silence
    // deadline, and no seat, agent or count moved for the second handshake.
    int observerDeadlines = 0;
    for (QTimer *timer : server.findChildren<QTimer *>()) {
        if (timer->objectName() == u"observerSilenceDeadline"_s)
            ++observerDeadlines;
    }
    QCOMPARE(observerDeadlines, 1);
    QCOMPARE(serverAgentCount(server), agentsBefore);
    QCOMPARE(server.status().value(u"rooms"_s).toInt(), 2);
    QCOMPARE(server.status().value(u"games"_s).toInt(), 2);
    QCOMPARE(server.status().value(u"players"_s).toInt(), 4);

    observer.disconnectFromHost();
    QTRY_VERIFY_WITH_TIMEOUT(observerDropped, newEventArrivesWithinMs);

    // Both rooms are as they were before the observer came.
    QCOMPARE(serverAgentCount(server), agentsBefore);
    QCOMPARE(server.status().value(u"rooms"_s).toInt(), 2);
    QCOMPARE(server.status().value(u"players"_s).toInt(), 4);
}

// The observer's view is the seat's record, not the seat's connection: the anchor can drop out
// of a full room and sign in again on a fresh connection while its seat is held for it, and the
// record goes on from where it was. The view the observer holds is the same stream throughout
// -- it does not start over, it keeps receiving the lines produced while the seat is away, and
// it goes on with the lines said after the seat returns and with the snapshot the server sends
// the returning seat, each line handed over once and none missing.
void tst_QMdmmNetworking::server_observerFollowsTheSeatAcrossAReconnect()
{
    // Waits: each covers one loopback handshake, one answer or one poll turn of the record
    // follow, with the server in the same process; the bounds are several times what those cost
    // locally. The case takes about 1.1 s here in full, about half of it the pause that holds the
    // poll turns.
    constexpr int playerSitsDownWithinMs = 5000;
    constexpr int spokenTextArrivesWithinMs = 5000;
    constexpr int peerConnectsWithinMs = 5000;
    constexpr int versionArrivesWithinMs = 5000;
    constexpr int historyArrivesWithinMs = 5000;
    constexpr int newEventArrivesWithinMs = 5000;
    // The seat's drop as the other seat sees it: the server marks the agent offline.
    constexpr int playerDropsWithinMs = 5000;
    // The seat signing in again on a fresh connection.
    constexpr int reconnectSucceedsWithinMs = 10000;
    // Letting several poll turns pass after a line has been handed over, to hold that nothing is
    // handed over a second time.
    constexpr int pollTurnsMs = 500;

    // The observer's close must not leave a warning from the follow behind.
    QTest::failOnWarning(QRegularExpression(u"the view of .* stops here"_s));

    LogicConfiguration conf = LogicConfiguration::defaults();
    conf.setInitialMaxHp(7);

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16408);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(0);
    serverConf.setSignInTimeout(60);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16408"_s;

    auto *p1 = new Client(ClientConfiguration(), &server);
    auto *p2 = new Client(ClientConfiguration(), &server);
    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p1->objectName()) != nullptr, playerSitsDownWithinMs);
    QVERIFY(p2->connectToHost(host, Data::StateOnlineBot));
    QTRY_VERIFY_WITH_TIMEOUT(p1->room() != nullptr && p1->room()->player(p2->objectName()) != nullptr, playerSitsDownWithinMs);
    QTRY_COMPARE_WITH_TIMEOUT(server.status().value(u"games"_s).toInt(), 1, playerSitsDownWithinMs);

    // Something said before anyone watches: the seat's record holds it, so the observer is handed
    // it as part of the history.
    QString heardBefore;
    connect(p2->agent(), &Agent::speakNotified, &server, [&heardBefore](const QString &, const QString &content) {
        if (content == u"before the drop"_s)
            heardBefore = content;
    });
    p1->agent()->speak(u"before the drop"_s);
    QTRY_COMPARE_WITH_TIMEOUT(heardBefore, u"before the drop"_s, spokenTextArrivesWithinMs);

    // Declared before the socket for the same reason as the flag in the accepting case: destroying
    // the socket emits disconnected, which runs the lambda that writes it.
    bool observerDropped = false;
    QList<Packet> observed;

    QTcpSocket observer;
    observer.connectToHost(QHostAddress::LocalHost, 16408);
    QVERIFY(observer.waitForConnected(peerConnectsWithinMs));
    QObject::connect(&observer, &QAbstractSocket::disconnected, &observer, [&observerDropped]() { observerDropped = true; });
    QVERIFY2(QTest::qWaitFor([&observer]() { return observer.canReadLine(); }, versionArrivesWithinMs), "the server never introduced the observer's connection");

    // The introduction is its own line before the observe, read here so the list holds what the
    // observe produces.
    QCOMPARE(Packet::fromJson(observer.readLine()).notifyId(), Protocol::NotifyVersion);

    QObject::connect(&observer, &QAbstractSocket::readyRead, &observer, [&observer, &observed]() {
        while (observer.canReadLine())
            observed.append(Packet::fromJson(observer.readLine()));
    });

    const auto configurationLines = [&observed]() {
        int count = 0;
        for (const Packet &packet : observed) {
            if (packet.type() == Protocol::TypeNotify && packet.notifyId() == Protocol::NotifyConfiguration)
                ++count;
        }
        return count;
    };
    const auto addedCount = [&observed](const QString &name) {
        int count = 0;
        for (const Packet &packet : observed) {
            if (packet.type() != Protocol::TypeNotify || packet.notifyId() != Protocol::NotifyPlayerAdded)
                continue;
            if (packet.value().toObject().value(u"playerName"_s).toString() == name)
                ++count;
        }
        return count;
    };
    // The spoken content travels base64-encoded (see doc/protocol.md).
    const auto spokenCount = [&observed](const QString &content) {
        int count = 0;
        for (const Packet &packet : observed) {
            if (packet.type() != Protocol::TypeNotify || packet.notifyId() != Protocol::NotifySpoken)
                continue;
            const QString carried = QString::fromUtf8(QByteArray::fromBase64(packet.value().toObject().value(u"content"_s).toString().toUtf8()));
            if (carried == content)
                ++count;
        }
        return count;
    };

    QJsonObject observeValue;
    observeValue.insert(u"observerName"_s, u"watcher"_s);
    observeValue.insert(u"playerName"_s, p1->objectName());
    observer.write(Packet(Protocol::NotifyObserve, observeValue).serialize().append('\n'));
    observer.flush();

    // The view opens with the seat's configuration line and holds what was said before the
    // observer came.
    QTRY_VERIFY_WITH_TIMEOUT(spokenCount(u"before the drop"_s) == 1, historyArrivesWithinMs);
    QVERIFY(!observed.isEmpty());
    QCOMPARE(observed.first().type(), Protocol::TypeNotify);
    QCOMPARE(observed.first().notifyId(), Protocol::NotifyConfiguration);

    const QJsonObject statusBefore = server.status();
    const qsizetype agentsBefore = serverAgentCount(server);

    // Latch the seat going offline and coming back as the other seat sees it, so the speech below
    // is made while the seat is really away and the reconnect wait ends on the return itself.
    bool p1Offline = false;
    bool p1BackOnline = false;
    connect(p2->agent(), &Agent::agentStateChangeNotified, &server, [&p1Offline, &p1BackOnline, p1](const QString &playerName, const Data::AgentState &state) {
        if (playerName != p1->objectName())
            return;
        if (!state.testFlag(Data::StateMaskOnline))
            p1Offline = true;
        else if (p1Offline)
            p1BackOnline = true;
    });

    // The anchor's seat drops. The room is full, so its seat is held for it; the record belongs
    // to the seat, not to the connection, and it goes on taking the lines produced for the seat.
    p1->disconnectFromHost();
    QTRY_VERIFY_WITH_TIMEOUT(p1Offline, playerDropsWithinMs);

    p2->agent()->speak(u"while the seat was away"_s);
    QTRY_VERIFY_WITH_TIMEOUT(spokenCount(u"while the seat was away"_s) == 1, newEventArrivesWithinMs);

    // The seat signs in again on a fresh connection; the same record goes on with it.
    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(p1BackOnline, reconnectSucceedsWithinMs);

    p1->agent()->speak(u"after the seat came back"_s);
    QTRY_VERIFY_WITH_TIMEOUT(spokenCount(u"after the seat came back"_s) == 1, newEventArrivesWithinMs);

    // Several poll turns later each line this case watches for has been handed over once: no line
    // came twice across the reconnect and none is missing. The reconnected seat's snapshot is
    // appended to the record by the server for the returning seat -- a fresh configuration line
    // and the seats -- so the stream carries it beside the configuration line and the seats the
    // history opened with; the snapshot is what the record gained on the return, not a second
    // hand-over of the view the observer already had.
    QTest::qWait(pollTurnsMs);
    QCOMPARE(spokenCount(u"before the drop"_s), 1);
    QCOMPARE(spokenCount(u"while the seat was away"_s), 1);
    QCOMPARE(spokenCount(u"after the seat came back"_s), 1);
    QCOMPARE(configurationLines(), 2);
    QCOMPARE(addedCount(p1->objectName()), 2);
    QCOMPARE(addedCount(p2->objectName()), 2);
    QVERIFY2(!observerDropped, "the server closed the observer's connection across the anchor's reconnect");

    // The snapshot lines sit between the speech made while the seat was away and the speech made
    // after it came back: the record went on in order through the reconnect.
    const auto indexOfSpoken = [&observed](const QString &content) {
        for (qsizetype i = 0; i < observed.size(); ++i) {
            const Packet &packet = observed.at(i);
            if (packet.type() != Protocol::TypeNotify || packet.notifyId() != Protocol::NotifySpoken)
                continue;
            const QString carried = QString::fromUtf8(QByteArray::fromBase64(packet.value().toObject().value(u"content"_s).toString().toUtf8()));
            if (carried == content)
                return i;
        }
        return qsizetype(-1);
    };
    const auto lastConfigurationIndex = [&observed]() {
        qsizetype last = -1;
        for (qsizetype i = 0; i < observed.size(); ++i) {
            const Packet &packet = observed.at(i);
            if (packet.type() == Protocol::TypeNotify && packet.notifyId() == Protocol::NotifyConfiguration)
                last = i;
        }
        return last;
    };
    QVERIFY(indexOfSpoken(u"while the seat was away"_s) < lastConfigurationIndex());
    QVERIFY(lastConfigurationIndex() < indexOfSpoken(u"after the seat came back"_s));

    // The reconnect rebuilt no room, seat or agent, and the observer is still not one of them.
    QCOMPARE(serverAgentCount(server), agentsBefore);
    QCOMPARE(server.status(), statusBefore);

    observer.disconnectFromHost();
    QTRY_VERIFY_WITH_TIMEOUT(observerDropped, newEventArrivesWithinMs);
}

// The settings a client is held to arrive as QMdmmCore::SessionConfiguration, while the server
// reads the same keys out of its own ServerConfiguration. The two cannot share the check: the
// wire type has to live in QMdmmCore, which this module depends on, so the dependency cannot run
// the other way.
//
// This case is what holds the two types together. A default or a bound moved on one side alone
// would leave a client and its server answering differently, and the suite would stay green --
// so the same objects are fed to both sides here and their answers held against each other.
//
// What is compared is what each side kept, not what it was given: both drop a key they do not
// carry and both keep a key they do, so the kept objects agree exactly when the two types agree
// on which keys exist, on their defaults, and on their bounds.
void tst_QMdmmNetworking::sessionConfiguration_answersAsTheServerConfigurationDoes_data()
{
    QTest::addColumn<QJsonObject>("probe");

    // Nothing configured: every key is absent, so both sides answer with their own defaults and
    // the getter comparison below is what holds those to each other.
    QTest::newRow("empty") << QJsonObject {};

    // The bounds of each key, at the edges and just past them.
    struct KeyProbe
    {
        QString key;
        QList<int> values;
    };

    static const QList<KeyProbe> probes {
        {u"requestTimeout"_s, {0, 14, 15, 86400}},
        {u"signInTimeout"_s, {1, 2, 60, 61}},
        {u"playerNumPerRoom"_s, {1, 2, 12}},
    };

    for (const KeyProbe &probe : std::as_const(probes)) {
        for (int value : probe.values) {
            QTest::newRow(u"%1:%2"_s.arg(probe.key).arg(value).toUtf8().constData()) << QJsonObject {
                {probe.key, value},
            };
        }
    }

    // A key this type does not carry is not refused but dropped -- it belongs to the rules that
    // ride in the same notification -- and both sides have to drop it rather than one keep it.
    QTest::newRow("aKeyOfTheRules") << QJsonObject {
        {u"punishHpModifier"_s, 3},
    };
}
void tst_QMdmmNetworking::sessionConfiguration_answersAsTheServerConfigurationDoes()
{
    QFETCH(QJsonObject, probe);

    SessionConfiguration session;
    ServerConfiguration server;

    const bool sessionTook = session.deserialize(QJsonValue(probe));
    const bool serverTook = server.deserialize(QJsonValue(probe));
    QCOMPARE(sessionTook, serverTook);
    if (!sessionTook)
        return;

    QCOMPARE(QJsonValue(QJsonObject(session)), QJsonValue(QJsonObject(server)));

    // What a caller reads, which is also what each side says for a key the probe left out: an
    // absent key answers with that side's own default, so a probe carrying one key compares the
    // defaults of the keys it leaves out as well -- and the empty probe leaves the whole type at
    // its defaults.
    QCOMPARE(session.requestTimeout(), server.requestTimeout());
    QCOMPARE(session.signInTimeout(), server.signInTimeout());
    QCOMPARE(session.playerNumPerRoom(), server.playerNumPerRoom());
}

// The record of a game is one file per connection, under the runtime data directory: every packet
// that connection put on the wire and every packet it took off it, one to a line, in the order they
// happened. What this case holds is that such a file is the whole of that player's view and nothing
// else -- the up-link lines in it are the ones that player sent, never another player's, which is
// what makes two files two views rather than two copies of the same game.
//
// The readings it is held against are taken from the client's own socket: the packets that went out
// of it and the packets that came into it, in order, each kept as the bytes it serialized to. That
// is the same stream the server writes, read from the other end, and it cannot be produced by the
// recorder. A peer that never leaves its socket is handed everything the seat produces, so here the
// file and the socket's reading hold the same packets; what a seat produces with no socket to put it
// on is the subject of `server_catchUpHandsOverWhatTheRecordHolds`.
//
// The record does not begin with the connection but with the first packet a player is handed: the
// version notice and the sign-in that answers it are the two ends talking before there is a player,
// so both are outside the file. The reading starts at the same place -- the packet the file's first
// line holds -- and skips whatever the client had sent by then.
void tst_QMdmmNetworking::server_keepsOneFilePerConnection()
{
    const QString directory = QMdmmCore::Global::runtimeDataDirectory() + u"/transcript"_s;
    auto recordsIn = [](const QString &path) {
        QSet<QString> names;
        const QStringList entries = QDir(path).entryList(QDir::Files);
        for (const QString &entry : entries)
            names.insert(entry);
        return names;
    };
    const QSet<QString> before = recordsIn(directory);

    // A game that is over after one round. The knife has a single upgrade left in it, and the horse's
    // damage and the hit points are at their maximum already, so the one kill this round can produce
    // gives the killer exactly one point to spend, and spending it leaves that player with nothing
    // left to upgrade: the room is over as soon as the upgrade phase has been answered. A game that
    // ends in its first round is what keeps the case cheap -- what the record has to hold does not
    // depend on how long the game runs.
    LogicConfiguration conf = LogicConfiguration::defaults();
    conf.setInitialMaxHp(1);
    conf.setMaximumMaxHp(1);
    conf.setInitialKnifeDamage(1);
    conf.setMaximumKnifeDamage(2);
    conf.setInitialHorseDamage(1);
    conf.setMaximumHorseDamage(1);
    conf.setPunishHpModifier(0); // no self-punish for slashing, so the killer survives its own round

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16383);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(60);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16383"_s;

    // Each player answers the requests that are not its move, so the round runs to its end
    // unattended. The two picks differ: the same pick on both sides is a tie, and a round of ties is
    // a round that never gets anywhere.
    auto wireAnAutoPlayer = [&server](Client *player, Data::RockPaperScissors pick) {
        Agent *agent = player->agent();
        connect(agent, &Agent::rockPaperScissorsRequested, &server, [agent, pick]() { agent->rockPaperScissors(pick); });
        connect(agent, &Agent::actionOrderRequested, &server, [agent](const QList<int> &remainedOrders, int, int selectionNum) {
            QList<int> order;
            for (int i = 0; i < selectionNum && i < remainedOrders.size(); ++i)
                order << remainedOrders.at(i);
            agent->actionOrder(order);
        });
        // The upgrade point goes into the knife, which is the only stat this game leaves room in.
        // The reply is what the room mirror says is feasible rather than an empty one: the server's
        // fallback would have to spend the point somewhere, and there is nowhere left.
        connect(agent, &Agent::upgradeRequested, &server, [player, agent](int remainingTimes) {
            QList<Data::UpgradeItem> items;
            Room *room = player->room();
            Player *me = room != nullptr ? room->player(player->objectName()) : nullptr;
            const int knifeLeft = me != nullptr ? me->upgradeKnifeRemainingTimes() : 0;
            for (int i = 0; i < remainingTimes && i < knifeLeft; ++i)
                items << Data::UpgradeKnife;
            agent->upgrade(items);
        });
    };

    // What one client's socket did, in the order it did it: true for a packet that came into it,
    // false for one that went out of it.
    struct Exchange
    {
        bool received;
        QByteArray bytes;
    };
    QHash<Client *, QList<Exchange>> exchanges;

    // The socket is made by connectToHost and lives as long as the connection, so this is asked for
    // right after the client has been told to connect -- before anything can have gone over it.
    auto watch = [&exchanges, &server](Client *player) {
        Socket *socket = player->findChild<Socket *>();
        connect(socket, &Socket::sendPacket, &server, [&exchanges, player](const Packet &packet) { exchanges[player].append({false, packet.serialize()}); });
        connect(socket, &Socket::packetReceived, &server, [&exchanges, player](const Packet &packet) { exchanges[player].append({true, packet.serialize()}); });
        return socket;
    };

    auto *p1 = new Client(ClientConfiguration(), &server);
    auto *p2 = new Client(ClientConfiguration(), &server);
    wireAnAutoPlayer(p1, Data::Rock);
    wireAnAutoPlayer(p2, Data::Scissors);

    // p1 wins every rock-paper-scissors (Rock against Scissors), so it is the only player who acts,
    // and its round is the one the game ends on: buy a knife, walk to the city, walk to p2's place,
    // slash it. p2 is left with a single hit point and never moves.
    int step = 0;
    connect(p1->agent(), &Agent::actionRequested, &server, [p1, p2, &step](int) {
        switch (++step) {
        case 1:
            p1->agent()->action(Data::BuyKnife, {}, 0);
            break;
        case 2:
            p1->agent()->action(Data::Move, {}, Data::Village);
            break;
        case 3:
            p1->agent()->action(Data::Move, {}, p1->room()->player(p2->objectName())->place());
            break;
        case 4:
            p1->agent()->action(Data::Slash, p2->objectName(), 0);
            break;
        default:
            p1->agent()->action(Data::DoNothing, {}, 0);
            break;
        }
    });
    connect(p2->agent(), &Agent::actionRequested, &server, [p2](int) { p2->agent()->action(Data::DoNothing, {}, 0); });

    // The exchange of each client is read below, so wait until p1 and p2 have each been told the
    // game is over: p2's NotifyGameOver can still be on its way to its socket while p1 already
    // has it. Waiting on p1 alone read p2's record before its socket had received NotifyGameOver
    // (run 49857325665, where the check stopped at line 28).
    bool p1Over = false;
    bool p2Over = false;
    connect(p1->agent(), &Agent::gameOverNotified, &server, [&p1Over](const QStringList &) { p1Over = true; });
    connect(p2->agent(), &Agent::gameOverNotified, &server, [&p2Over](const QStringList &) { p2Over = true; });

    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QVERIFY(watch(p1) != nullptr);

    // The record of a connection begins with the first packet that player is handed, and that line
    // starts the clock the records of this process are stamped off -- so once p1's file is there,
    // that clock is running. Waiting for the file and then holding p2 back by a gap of the case's own
    // puts a stretch of that clock between the beginning the records count from and the game below,
    // and that stretch is what the stamps are held against: an instant off this clock cannot come out
    // short of a gap already spent before the game, while a view counting from its own start has no
    // such stretch behind the game to show.
    auto viewsWritten = [&] {
        QSet<QString> written;
        for (const QString &name : recordsIn(directory)) {
            if (!before.contains(name))
                written.insert(name);
        }
        return written;
    };

    // A first line is written as the player signs in, a fraction of a second into a case that runs
    // 1.24 s here in full. A runner publishes one line for the whole suite and no per-case time,
    // so 15 s is twelve times the local reading and what the case around it gives the round that
    // follows.
    constexpr int recordStartsWithinMs = 15000;
    QTRY_VERIFY_WITH_TIMEOUT(!viewsWritten().isEmpty(), recordStartsWithinMs);

    constexpr int gapBetweenTheViewsMs = 500;
    QTest::qWait(gapBetweenTheViewsMs);

    QVERIFY(p2->connectToHost(host, Data::StateOnline));
    QVERIFY(watch(p2) != nullptr);

    // The bound on the whole round, both players answering from this process's event loop. A local
    // run deals the round in a fraction of a second, and 15 s is what the cases around this one
    // give the same wait. No per-case time is published for a runner -- ctest prints one line per
    // suite, and that line reads 42.52 s (windows Release) to 53.93 s (macos-latest MinSizeRel) in
    // run 48058348968 -- so how much of it this round costs is not a reading to be had.
    constexpr int roundFinishesWithinMs = 15000;
    QTRY_VERIFY_WITH_TIMEOUT(p1Over && p2Over, roundFinishesWithinMs);

    // Read once, here: the game is over and the server has closed both files, so neither is going
    // to grow while it is being read.
    const QSet<QString> written = viewsWritten();

    // One record per connection and none for the room: what the server keeps is each player's own
    // view, not a room-wide copy of the game beside them.
    QCOMPARE(written.size(), 2);

    const QList<Client *> players {p1, p2};

    // The instant each view says the game began, taken from the file that view was written to. Those
    // views are written by separate connections in one process, and the point of a stamp read off one
    // clock is that the same event lands at nearly the same instant in each.
    QHash<Client *, std::int64_t> gameStartStamps;

    for (Client *player : players) {
        const QString playerName = player->objectName();
        // The record is named for the player it is a view of, in the encoded form a file name can
        // hold: the names this suite hands out carry characters a path cannot.
        const QString view = QString::fromLatin1(QUrl::toPercentEncoding(playerName));
        QString name;
        for (const QString &candidate : written) {
            if (candidate.contains(view))
                name = candidate;
        }
        QVERIFY2(!name.isEmpty(), qPrintable(u"no record is named for %1 among %2"_s.arg(playerName, written.values().join(u", "_s))));

        QList<QByteArray> lines;
        {
            QFile file(QDir(directory).absoluteFilePath(name));
            QVERIFY2(file.open(QIODevice::ReadOnly), qPrintable(u"%1: %2"_s.arg(name, file.errorString())));
            const QByteArray contents = file.readAll();
            lines = contents.split('\n');
            if (contents.endsWith('\n'))
                lines.removeLast();
        }
        QVERIFY(!lines.isEmpty());

        QString recordProblem;
        const QList<QMdmmNetworking::p::RecordLine> recordLines = recordLinesOf(lines, &recordProblem);
        QVERIFY2(recordProblem.isEmpty(), qPrintable(u"%1: %2"_s.arg(name, recordProblem)));

        // Every line is a packet, and the last one is the game over: the file is closed when that
        // line goes in, not when the connection ends.
        for (const QMdmmNetworking::p::RecordLine &recordLine : recordLines) {
            QString errorString;
            QVERIFY2(!Packet::fromJson(recordLine.packet).hasError(&errorString), qPrintable(u"%1: %2"_s.arg(name, errorString)));
        }
        const Packet last = Packet::fromJson(recordLines.last().packet);
        QCOMPARE(last.type(), Protocol::TypeNotify);
        QCOMPARE(last.notifyId(), Protocol::NotifyGameOver);

        // Where the record begins, in this client's own account of the connection.
        const QList<Exchange> exchange = exchanges.value(player);
        qsizetype start = -1;
        for (qsizetype i = 0; i < exchange.size(); ++i) {
            if (exchange.at(i).received && exchange.at(i).bytes == recordLines.first().packet) {
                start = i;
                break;
            }
        }
        QVERIFY2(start >= 0, qPrintable(u"the first line of %1 is not a packet this client received"_s.arg(name)));

        // From there on, the two streams of this one connection, each in its own order.
        QList<QByteArray> downlink;
        QList<QByteArray> uplink;
        for (qsizetype i = start; i < exchange.size(); ++i) {
            if (exchange.at(i).received)
                downlink << exchange.at(i).bytes;
            else
                uplink << exchange.at(i).bytes;
        }

        // Read back the way it was written: each line holds the next packet that came in or the next
        // one that went out, and the direction written in front of it says which way it was going.
        // The direction is the recording end's, and this record is the server connection's -- the
        // exchange watched here is the client's socket, so what the client received is what this end
        // put out. A line that fits neither stream is one that belongs to another connection or one
        // that never went over the wire at all, and it is named here with the line it is on.
        qsizetype down = 0;
        qsizetype up = 0;
        for (qsizetype i = 0; i < recordLines.size(); ++i) {
            const QMdmmNetworking::p::RecordLine &recordLine = recordLines.at(i);
            QVERIFY2(recordLine.direction.has_value(), qPrintable(u"%1: line %2 carries no direction"_s.arg(name).arg(i + 1)));

            if (up < uplink.size() && recordLine.packet == uplink.at(up)) {
                QVERIFY(*recordLine.direction == QMdmmNetworking::p::RecordDirection::In);
                ++up;
                continue;
            }
            QVERIFY2(down < downlink.size() && recordLine.packet == downlink.at(down),
                     qPrintable(u"%1: line %2 is not the next packet of either direction"_s.arg(name).arg(i + 1)));
            QVERIFY(*recordLine.direction == QMdmmNetworking::p::RecordDirection::Out);
            ++down;
        }

        QCOMPARE(recordLines.size(), downlink.size() + uplink.size());
        QCOMPARE(down, downlink.size());
        QCOMPARE(up, uplink.size());

        // The game start is in every view of the game; where each view puts it is what the stamps
        // are compared on below.
        for (const QMdmmNetworking::p::RecordLine &recordLine : recordLines) {
            const Packet packet = Packet::fromJson(recordLine.packet);
            if (packet.type() != Protocol::TypeNotify || packet.notifyId() != Protocol::NotifyGameStart)
                continue;

            if (recordLine.milliseconds.has_value())
                gameStartStamps[player] = *recordLine.milliseconds;
            break;
        }
    }

    // One clock, several views: the same event, written by separate connections of one process, is
    // stamped off the clock the records of this process share, which had already been running for
    // the gap this case held between the sign-ins. A view that counted from the moment it was made
    // has no such stretch behind the game, so its stamp falls short of that gap.
    QCOMPARE(gameStartStamps.size(), players.size());
    for (Client *player : players) {
        QVERIFY2(gameStartStamps.contains(player), qPrintable(u"%1 has no stamp of the game start"_s.arg(player->objectName())));

        const std::int64_t stamp = gameStartStamps.value(player);
        QVERIFY2(stamp >= gapBetweenTheViewsMs,
                 qPrintable(u"%1 put the game start at %2 ms, short of the %3 ms the record had been running before the game began"_s.arg(player->objectName())
                                .arg(stamp)
                                .arg(gapBetweenTheViewsMs)));
    }
}

// The record a connection keeps is of what its seat was produced in the game, which is not the same
// as what reached the peer: a packet produced while the peer is away has no socket to go out on, and
// the record holds it all the same. That production is what the catch-up hands the peer when it comes
// back, and the file is the only place it exists -- so the case below both reads that line out of the
// record of the seat that was away, and holds that the catch-up wrote no line of its own. A record
// that took a line per transmission would end up holding the round's events twice over.
//
// A drop leaves events behind in the action phase: the room answers the request that was in flight
// for the player that is gone with the default reply, and broadcasts the action -- a round event this
// connection produces with no socket to put it on the wire. The peer is handed it on reconnect, and
// so are a change in another player's state and something that player said, each produced while it
// was away.
//
// Which of the two is asked first is the room's to decide, so the case drops whichever it asked and
// holds the other's answer: that is what keeps the action phase from finishing, and with it the
// room from ending the game over the absent player (LogicRunnerP::upgradeResult) before the
// reconnect.
void tst_QMdmmNetworking::server_catchUpHandsOverWhatTheRecordHolds()
{
    const QString directory = QMdmmCore::Global::runtimeDataDirectory() + u"/transcript"_s;
    auto recordsIn = [](const QString &path) {
        QSet<QString> names;
        const QStringList entries = QDir(path).entryList(QDir::Files);
        for (const QString &entry : entries)
            names.insert(entry);
        return names;
    };
    const QSet<QString> before = recordsIn(directory);

    // Nobody slashes anybody in this game, so no seat loses hit points and the game cannot end of
    // its own accord: what would end it is the abandonment check at the end of the round, and the
    // answer held below keeps the round from getting there.
    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16386);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(60); // the server's own request timer must not fire during the case

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16386"_s;

    auto *p1 = new Client(ClientConfiguration(), &server);
    auto *p2 = new Client(ClientConfiguration(), &server);

    Client *askedFirst = nullptr;
    Client *askedSecond = nullptr;

    // Both players answer up to their action and neither answers that. The two picks differ: the
    // same pick on both sides is a tie, and a round of ties is a round that never gets anywhere.
    auto wireAnAutoPlayer = [&server, &askedFirst, &askedSecond](Client *player, Data::RockPaperScissors pick) {
        Agent *agent = player->agent();
        connect(agent, &Agent::rockPaperScissorsRequested, &server, [agent, pick]() { agent->rockPaperScissors(pick); });
        connect(agent, &Agent::actionOrderRequested, &server, [agent](const QList<int> &remainedOrders, int, int selectionNum) {
            QList<int> order;
            for (int i = 0; i < selectionNum && i < remainedOrders.size(); ++i)
                order << remainedOrders.at(i);
            agent->actionOrder(order);
        });
        connect(agent, &Agent::actionRequested, &server, [player, &askedFirst, &askedSecond](int) {
            if (askedFirst == nullptr)
                askedFirst = player;
            else
                askedSecond = player;
        });
    };

    wireAnAutoPlayer(p1, Data::Rock);
    wireAnAutoPlayer(p2, Data::Scissors);

    // Every round event each peer is handed, counted for as long as the case runs. A peer sits
    // through the ones the room produced before it left and is handed the rest on reconnect, so this
    // ends up equal to the round-event lines its record holds -- and a catch-up that skipped none of
    // the events the peer already had would run this past that count.
    QHash<Client *, int> roundEventsHanded;
    auto countRoundEvents = [&roundEventsHanded, &server](Client *player) {
        Agent *agent = player->agent();
        connect(agent, &Agent::rockPaperScissorsNotified, &server, [&roundEventsHanded, player](const QHash<QString, Data::RockPaperScissors> &) { ++roundEventsHanded[player]; });
        connect(agent, &Agent::actionOrderNotified, &server, [&roundEventsHanded, player](const QStringList &) { ++roundEventsHanded[player]; });
        connect(agent, &Agent::actionNotified, &server, [&roundEventsHanded, player](const QString &, Data::Action, const QString &, int) { ++roundEventsHanded[player]; });
        connect(agent, &Agent::upgradeNotified, &server, [&roundEventsHanded, player](const QHash<QString, QList<Data::UpgradeItem>> &) { ++roundEventsHanded[player]; });
    };
    countRoundEvents(p1);
    countRoundEvents(p2);

    // One exchange of the action phase, from the ask to the answer it is given for a player that is
    // gone. A local run answers it in a fraction of a second; `server_keepsOneFilePerConnection`
    // puts the same 15 s on a whole round, which is several of these exchanges, and that is the
    // bound this case takes rather than a tighter one of its own.
    constexpr int exchangeArrivesWithinMs = 15000;

    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QVERIFY(p2->connectToHost(host, Data::StateOnline));

    QTRY_VERIFY_WITH_TIMEOUT(askedFirst != nullptr, exchangeArrivesWithinMs);

    Client *dropped = askedFirst;
    Client *stayed = dropped == p1 ? p2 : p1;
    dropped->disconnectFromHost();
    QVERIFY(!dropped->isConnected());

    // The room gives the request that was in flight its default reply and moves on to the other
    // player. That second ask is what proves the first one was answered -- and the action it
    // produced is the event this case is about.
    QTRY_VERIFY_WITH_TIMEOUT(askedSecond != nullptr, exchangeArrivesWithinMs);
    QCOMPARE(askedSecond, stayed);

    QSet<QString> written;
    for (const QString &name : recordsIn(directory)) {
        if (!before.contains(name))
            written.insert(name);
    }

    // The record of one player's view, found by the name the file carries for it: a view name holds
    // characters a path cannot, so the name in the file is the encoded one.
    auto recordOf = [&written, &directory](Client *player) {
        const QString view = QString::fromLatin1(QUrl::toPercentEncoding(player->objectName()));
        for (const QString &candidate : written) {
            if (candidate.contains(view))
                return QDir(directory).absoluteFilePath(candidate);
        }
        return QString();
    };

    // What a record holds, parsed back out of its lines.
    auto packetsIn = [](const QString &path) {
        QList<Packet> packets;
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly))
            return packets;

        const QByteArray contents = file.readAll();
        QList<QByteArray> lines = contents.split('\n');
        if (contents.endsWith('\n'))
            lines.removeLast();

        QString recordProblem;
        const QList<QMdmmNetworking::p::RecordLine> recordLines = recordLinesOf(lines, &recordProblem);
        if (!recordProblem.isEmpty())
            return packets;

        for (const QMdmmNetworking::p::RecordLine &recordLine : recordLines)
            packets << Packet::fromJson(recordLine.packet);
        return packets;
    };

    auto actionsIn = [&packetsIn](const QString &path) {
        QList<Packet> actions;
        for (const Packet &packet : packetsIn(path)) {
            if (packet.type() == Protocol::TypeNotify && packet.notifyId() == Protocol::NotifyAction)
                actions << packet;
        }
        return actions;
    };

    // How many lines of that notification a record holds. Read off the file rather than off the peer:
    // the file is the reading this case is about, and a line in it is what the catch-up has to give.
    auto countNotify = [&packetsIn](const QString &path, Protocol::NotifyId notifyId) {
        int count = 0;
        for (const Packet &packet : packetsIn(path)) {
            if (packet.type() == Protocol::TypeNotify && packet.notifyId() == notifyId)
                ++count;
        }
        return count;
    };

    // The round events a record holds, named the way QMdmmCore names them rather than the way this
    // case names them. They are what closes the case below: the peer reports a count of the
    // notifications it was handed, and what it ends up holding of these has to come to the number
    // of them the record holds.
    auto roundEventsIn = [&packetsIn](const QString &path) {
        int count = 0;
        for (const Packet &packet : packetsIn(path)) {
            if (packet.type() != Protocol::TypeNotify)
                continue;
            switch (packet.notifyId()) {
            case Protocol::NotifyRockPaperScissors:
            case Protocol::NotifyActionOrder:
            case Protocol::NotifyAction:
            case Protocol::NotifyUpgrade:
                ++count;
                break;
            default:
                break;
            }
        }
        return count;
    };

    const QString stayedRecord = recordOf(stayed);
    QVERIFY2(!stayedRecord.isEmpty(), qPrintable(u"the peer that stayed left no record among %1"_s.arg(written.values().join(u", "_s))));
    const QString droppedRecord = recordOf(dropped);
    QVERIFY2(!droppedRecord.isEmpty(), qPrintable(u"the peer that dropped left no record among %1"_s.arg(written.values().join(u", "_s))));

    // What the record of the peer that was there holds of the action the room produced for the
    // player that was gone. The seat it was produced for is the reading this case can hold: how many
    // times the room produced it is not fixed here -- a seat that does not answer is asked again,
    // and each ask is answered on its behalf, so the number of lines follows the asks rather than
    // anything the case sets up.
    const QList<Packet> stayedActions = actionsIn(stayedRecord);
    QVERIFY(!stayedActions.isEmpty());
    for (const Packet &stayedAction : stayedActions)
        QCOMPARE(stayedAction.value().toObject().value(u"playerName"_s).toString(), dropped->objectName());

    // What the record already holds of the other player's state and of what it has said, before the
    // game produces any more of either, so that the lines produced while the peer was away can be told
    // from the ones it was still there for: a seat's state changed when it signed in as well, and that
    // line is one the peer did receive.
    const int stateChangesSoFar = countNotify(droppedRecord, Protocol::NotifyAgentStateChanged);
    const int speechesSoFar = countNotify(droppedRecord, Protocol::NotifySpoken);

    // More of what the game produced while that peer was away, and each of these goes to every seat:
    // a change in the other player's state, and something the other player said. The absent seat's
    // record is the one that has to hold them, since nothing was put on the wire for it at the time.
    stayed->agent()->setManaged(true);
    stayed->agent()->speak(u"still here"_s);
    QTRY_VERIFY_WITH_TIMEOUT(countNotify(droppedRecord, Protocol::NotifySpoken) > speechesSoFar
                                 && countNotify(droppedRecord, Protocol::NotifyAgentStateChanged) > stateChangesSoFar,
                             exchangeArrivesWithinMs);
    const int stateChangesWhileAway = countNotify(droppedRecord, Protocol::NotifyAgentStateChanged) - stateChangesSoFar;
    const int speechesWhileAway = countNotify(droppedRecord, Protocol::NotifySpoken) - speechesSoFar;
    QVERIFY(stateChangesWhileAway >= 1);
    QVERIFY(speechesWhileAway >= 1);

    // The action lines the record holds before the catch-up runs. Whatever the catch-up wrote into
    // the file would show up as more of them: it puts lines that are already in it on the wire.
    const qsizetype actionsWhileAway = actionsIn(droppedRecord).size();
    QVERIFY(actionsWhileAway >= 1);

    // What the peer is handed on reconnect, counted per kind: the difference between a count that
    // matches the record's and one short of it is the whole question -- a catch-up that sent a line
    // twice would show up here, and a record that gained a line for it would show up below.
    int actionsCaughtUp = 0;
    int speechesCaughtUp = 0;
    int stateChangesCaughtUp = 0;
    bool listening = false;
    // Whether the state snapshot has arrived. The snapshot carries every player's state as well (see
    // LogicRunner::reconnectAgent), so a state change the catch-up hands over has to be read before
    // it: after the snapshot the same reading would come from the snapshot and not from the catch-up.
    bool snapshotArrived = false;
    connect(dropped->agent(), &Agent::actionNotified, &server, [&actionsCaughtUp, &listening, dropped](const QString &playerName, Data::Action, const QString &, int) {
        if (listening && playerName == dropped->objectName())
            ++actionsCaughtUp;
    });
    connect(dropped->agent(), &Agent::speakNotified, &server, [&speechesCaughtUp, &listening](const QString &, const QString &content) {
        if (listening && content == u"still here"_s)
            ++speechesCaughtUp;
    });
    connect(dropped, &Client::agentStateChanged, &server, [&stateChangesCaughtUp, &listening, &snapshotArrived, stayed](const QString &playerName, Data::AgentState state) {
        if (listening && !snapshotArrived && playerName == stayed->objectName() && state.testFlag(Data::StateMaskTrust))
            ++stateChangesCaughtUp;
    });

    bool reconnected = false;
    connect(dropped->agent(), &Agent::configurationNotified, &server, [&reconnected, &snapshotArrived]() {
        snapshotArrived = true;
        reconnected = true;
    });

    // A fresh sign-in on a seat the room kept: the server finds the offline agent and takes the
    // reconnect path, which is where the catch-up is sent. The room is full, so a sign-in read as a
    // new player would be turned away rather than seated, which is why the branch this case reads is
    // the reconnect one.
    listening = true;
    QVERIFY(dropped->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(reconnected, exchangeArrivesWithinMs);

    // The catch-up did reach the peer, and handed over each line the record holds of what was
    // produced while it was away -- once, not twice: the action the room produced in its absence, the
    // other player's state change, and what that player said. The peer was away when the game
    // produced them, so the replay is what put them in its hands; the record's own count is what says
    // how many there were to hand over. A state change read after the snapshot has arrived is not
    // counted, since the snapshot carries that state too and would answer for it either way.
    QTRY_COMPARE_WITH_TIMEOUT(actionsCaughtUp, static_cast<int>(actionsWhileAway), exchangeArrivesWithinMs);
    QTRY_COMPARE_WITH_TIMEOUT(speechesCaughtUp, speechesWhileAway, exchangeArrivesWithinMs);
    QTRY_COMPARE_WITH_TIMEOUT(stateChangesCaughtUp, stateChangesWhileAway, exchangeArrivesWithinMs);

    // And nothing the peer had already been handed came back. The count it reports is what draws that
    // line: the notifications before it are the ones it was handed, and a catch-up that skipped none
    // of them would have it read that stretch again. What it has been handed in all
    // therefore comes to the number of round-event lines its record holds -- no more, which is what
    // a repeated line would make it, and no fewer, which is what a dropped one would.
    QTRY_COMPARE_WITH_TIMEOUT(roundEventsHanded.value(dropped), roundEventsIn(droppedRecord), exchangeArrivesWithinMs);

    // And the record gained nothing for the catch-up: those lines were produced once, when this
    // connection wrote them, and what happened here was a transmission of them, not another
    // production. A record that took a line per transmission would hold the round's events twice over.
    QCOMPARE(actionsIn(droppedRecord).size(), actionsWhileAway);

    // The same seat dropped a second time, in the generation that has not changed hands: coming back
    // was a production like any other, so this record now holds the configuration the catch-up re-sent
    // (see LogicRunner::reconnectAgent), and the peer's count begins at that later line. The record's
    // first line is the one the count of the generation before it began at, and a catch-up taking its
    // reading from there would hand over the stretch between those lines -- lines the peer was handed
    // a moment ago, over again. What moves with the generation here is the count the peer reports,
    // which is what makes this second drop the question the first one cannot ask.
    const int speechesBeforeSecondDrop = countNotify(droppedRecord, Protocol::NotifySpoken);
    dropped->disconnectFromHost();
    QVERIFY(!dropped->isConnected());

    int speechesCaughtUpAgain = 0;
    connect(dropped->agent(), &Agent::speakNotified, &server, [&speechesCaughtUpAgain](const QString &, const QString &content) {
        if (content == u"still here again"_s)
            ++speechesCaughtUpAgain;
    });

    // The room is still waiting on the other seat's answer, so the round does not move on its own,
    // and what this drop has produced for the peer is a line of the record. Its content is its own, so
    // an arrival of it can only be the catch-up: nothing was put on the wire for it at the time.
    stayed->agent()->speak(u"still here again"_s);
    QTRY_VERIFY_WITH_TIMEOUT(countNotify(droppedRecord, Protocol::NotifySpoken) > speechesBeforeSecondDrop, exchangeArrivesWithinMs);

    snapshotArrived = false;
    reconnected = false;
    QVERIFY(dropped->connectToHost(host, Data::StateOnline));
    QTRY_VERIFY_WITH_TIMEOUT(reconnected, exchangeArrivesWithinMs);

    QTRY_COMPARE_WITH_TIMEOUT(speechesCaughtUpAgain, 1, exchangeArrivesWithinMs);

    // And nothing was handed over twice this time either: the count the peer reports begins at the
    // configuration the record's last one is, so the lines before it are not in the arithmetic.
    QTRY_COMPARE_WITH_TIMEOUT(roundEventsHanded.value(dropped), roundEventsIn(droppedRecord), exchangeArrivesWithinMs);
}

// A peer's count can reach past what the record holds in the current generation: a client that
// kept counting from a configuration line before the latest one reports more notifications than
// this end has lines to hand over from that configuration onward. That is the two ends disagreeing
// about the count or the generation, and it is not the case of a peer that has been handed
// everything the record holds and simply has nothing left to receive. The latter returns quietly;
// the sign-in whose count reaches past the end has to say so, naming the seat and the numbers the
// arithmetic was made of.
void tst_QMdmmNetworking::server_reportsACountPastTheRecord()
{
    // The loopback waits in this case each cover a step with a server in the same process; the
    // whole case takes about 1.8 s here in full, so each wait below costs a fraction of that. A
    // runner publishes one line for the whole suite and no per-case time -- in run 49817030020
    // that line reads 48.81 s (windows-latest Release) to 60.76 s (macos-latest MinSizeRel) -- so
    // the bounds below are estimates, several times anything the local wait costs.

    // The alpha peer's loopback connect to the server.
    constexpr int alphaPeerConnectsWithinMs = 5000;
    // The server reading the alpha sign-in and seating it.
    constexpr int alphaSignsInWithinMs = 5000;
    // The beta peer's loopback connect to the server.
    constexpr int betaPeerConnectsWithinMs = 5000;
    // The server reading the beta sign-in and seating it.
    constexpr int betaSignsInWithinMs = 5000;
    // The record file holding alpha's seat appearing in the transcript directory.
    constexpr int alphaRecordAppearsWithinMs = 5000;
    // The server noticing the dropped alpha peer and clearing its online state.
    constexpr int alphaDropNoticedWithinMs = 5000;
    // The returning peer's loopback connect to the server.
    constexpr int returningPeerConnectsWithinMs = 5000;
    // The server reading the returning sign-in and seating alpha again.
    constexpr int returningAlphaSignsInWithinMs = 5000;

    const QString directory = QMdmmCore::Global::runtimeDataDirectory() + u"/transcript"_s;
    auto recordsIn = [](const QString &path) {
        QSet<QString> names;
        const QStringList entries = QDir(path).entryList(QDir::Files);
        for (const QString &entry : entries)
            names.insert(entry);
        return names;
    };
    const QSet<QString> before = recordsIn(directory);

    LogicConfiguration conf = LogicConfiguration::defaults();

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16399);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(0);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const auto serverAgentNamed = [&server](const QString &playerName) -> Agent * {
        for (Agent *agent : server.findChildren<Agent *>()) {
            if (agent->objectName() == playerName && qobject_cast<LogicRunner *>(agent->parent()) != nullptr)
                return agent;
        }
        return nullptr;
    };

    const auto signInPacket = [](const QString &playerName, const QString &screenName, std::optional<int> receivedNotifyCount = std::nullopt) {
        QJsonObject signIn;
        signIn.insert(u"playerName"_s, playerName);
        signIn.insert(u"screenName"_s, screenName);
        signIn.insert(u"agentState"_s, static_cast<int>(Data::StateOnline));
        if (receivedNotifyCount.has_value())
            signIn.insert(u"receivedNotifyCount"_s, *receivedNotifyCount);
        return Packet(Protocol::NotifySignIn, signIn).serialize().append('\n');
    };

    auto *alphaPeer = new QTcpSocket(&server);
    alphaPeer->connectToHost(QHostAddress::LocalHost, 16399);
    QVERIFY(alphaPeer->waitForConnected(alphaPeerConnectsWithinMs));
    alphaPeer->write(signInPacket(u"alpha"_s, u"Alpha"_s));
    alphaPeer->flush();
    QTRY_VERIFY_WITH_TIMEOUT(serverAgentNamed(u"alpha"_s) != nullptr, alphaSignsInWithinMs);

    auto *betaPeer = new QTcpSocket(&server);
    betaPeer->connectToHost(QHostAddress::LocalHost, 16399);
    QVERIFY(betaPeer->waitForConnected(betaPeerConnectsWithinMs));
    betaPeer->write(signInPacket(u"beta"_s, u"Beta"_s));
    betaPeer->flush();
    QTRY_VERIFY_WITH_TIMEOUT(serverAgentNamed(u"beta"_s) != nullptr, betaSignsInWithinMs);

    const QString encodedAlpha = QString::fromLatin1(QUrl::toPercentEncoding(u"alpha"_s));
    auto alphaRecordPath = [&before, &directory, &encodedAlpha]() {
        const QStringList entries = QDir(directory).entryList(QDir::Files);
        for (const QString &entry : entries) {
            if (!before.contains(entry) && entry.contains(encodedAlpha))
                return QDir(directory).absoluteFilePath(entry);
        }
        return QString();
    };
    QTRY_VERIFY_WITH_TIMEOUT(!alphaRecordPath().isEmpty(), alphaRecordAppearsWithinMs);
    const QString alphaRecord = alphaRecordPath();
    QVERIFY(!alphaRecord.isEmpty());

    Agent *alphaAgent = serverAgentNamed(u"alpha"_s);
    QVERIFY(alphaAgent != nullptr);
    alphaPeer->disconnectFromHost();
    QTRY_VERIFY_WITH_TIMEOUT(!alphaAgent->state().testFlag(Data::StateMaskOnline), alphaDropNoticedWithinMs);

    auto handedOverIn = [](const QString &path, QString *problem) {
        QList<Packet> handedOver;
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) {
            *problem = file.errorString();
            return handedOver;
        }
        const QByteArray contents = file.readAll();
        QList<QByteArray> lines = contents.split('\n');
        if (contents.endsWith('\n'))
            lines.removeLast();
        const QList<QMdmmNetworking::p::RecordLine> recordLines = recordLinesOf(lines, problem);
        if (!problem->isEmpty())
            return handedOver;
        for (const QMdmmNetworking::p::RecordLine &recordLine : recordLines) {
            if (!recordLine.direction.has_value() || *recordLine.direction != QMdmmNetworking::p::RecordDirection::Out)
                continue;
            const Packet packet = Packet::fromJson(recordLine.packet);
            if (packet.type() != Protocol::TypeNotify)
                continue;
            if ((packet.notifyId() & Protocol::NotifyFromAgentMask) == 0)
                continue;
            handedOver << packet;
        }
        return handedOver;
    };

    QString recordProblem;
    const QList<Packet> handedOver = handedOverIn(alphaRecord, &recordProblem);
    QVERIFY2(recordProblem.isEmpty(), qPrintable(recordProblem));
    qsizetype generationStart = 0;
    for (qsizetype i = 0; i < handedOver.size(); ++i) {
        if (handedOver.at(i).notifyId() == Protocol::NotifyConfiguration)
            generationStart = i;
    }
    const int countPastTheEnd = static_cast<int>(handedOver.size() - generationStart + 1);

    QTest::ignoreMessage(
        QtWarningMsg,
        QRegularExpression(u"the catch-up for %1 is not made: the count it reports, %2, reaches past the record, which starts its generation at %3 and holds %4 handed-over lines"_s
                               .arg(QRegularExpression::escape(u"alpha"_s))
                               .arg(QString::number(countPastTheEnd))
                               .arg(QString::number(generationStart))
                               .arg(QString::number(handedOver.size()))));

    auto *returningPeer = new QTcpSocket(&server);
    returningPeer->connectToHost(QHostAddress::LocalHost, 16399);
    QVERIFY(returningPeer->waitForConnected(returningPeerConnectsWithinMs));
    returningPeer->write(signInPacket(u"alpha"_s, u"Alpha"_s, countPastTheEnd));
    returningPeer->flush();
    QTRY_VERIFY_WITH_TIMEOUT(alphaAgent->state().testFlag(Data::StateMaskOnline), returningAlphaSignsInWithinMs);
}

// What a sign-in reports is how many notifications from agents the client was handed, and the server
// lines its record up against that number when it catches the peer up (see
// ServerConnectionP::replayMissedNotifies). The number is therefore a reading of the wire and not of
// what the client could put to use: the line is in the record either way, so a count that left an
// unusable one out would have the catch-up hand that line over again on top of the ones it is for.
//
// The peer is a raw TCP server, which is what lets the case put a payload on the wire that the
// handler turns away -- and turning one away is not a quiet refusal on this side: the handler's own
// guard reports a protocol error, so the client drops that connection and opens another. The number
// is read off the sign-in of that next connection, the same field the server reads, arriving over
// the same wire, and the drop in between is what makes the case need nothing to wait on: the line
// whose arrival has to be shown is the one that ended the connection.
//
// The first sign-in carries the number as well, and it is zero there: the version notice the client
// has just answered is from the server half rather than from an agent, so it is not one of these.
void tst_QMdmmNetworking::client_reportsEveryNotifyItWasHanded()
{
    // The wait in this case covers the client reconnecting after the stray action dropped the link
    // and its sign-in arriving on the reopened connection; the whole case takes about 0.6 s here
    // in full. A runner publishes one line for the whole suite and no per-case time -- in run
    // 51148371907 that line reads 49.04 s (windows-latest Release) to 63.75 s (macos-latest
    // MinSizeRel) -- so the bound below is an estimate, several times anything the local wait
    // costs.
    constexpr int reSignInArrivesWithinMs = 10000;

    QTcpServer rawServer;
    QVERIFY(rawServer.listen(QHostAddress::LocalHost, 0));

    QList<int> reportedCounts;
    int linksAccepted = 0;

    // clang-format off
    // Left as written: the formatter folds this into one line whose length is the argument list,
    // which is harder to read than the split form it replaces.
    auto put = [](QTcpSocket *socket, QMdmmCore::Protocol::NotifyId notifyId, const QJsonValue &value) {
        socket->write(QMdmmCore::Packet(notifyId, value).serialize().append('\n'));
    };
    // clang-format on

    QObject::connect(&rawServer, &QTcpServer::newConnection, &rawServer, [&rawServer, &reportedCounts, &linksAccepted, &put]() {
        QTcpSocket *socket = rawServer.nextPendingConnection();
        ++linksAccepted;

        // The number every sign-in carries, read off the wire in the order the sign-ins arrive.
        QObject::connect(socket, &QTcpSocket::readyRead, socket, [socket, &reportedCounts]() {
            while (socket->canReadLine()) {
                const QMdmmCore::Packet packet = QMdmmCore::Packet::fromJson(socket->readLine());
                if (packet.type() == QMdmmCore::Protocol::TypeNotify && packet.notifyId() == QMdmmCore::Protocol::NotifySignIn)
                    reportedCounts << packet.value().toObject().value(u"receivedNotifyCount"_s).toInt();
            }
        });

        QJsonObject version;
        version.insert(u"versionNumber"_s, QMdmmCore::Global::version().toString());
        version.insert(u"protocolVersion"_s, QMdmmCore::Protocol::version());
        put(socket, QMdmmCore::Protocol::NotifyVersion, version);

        // The game as the record knows it, and then the line the client cannot use. Written after
        // the greeting on the same socket and read in that order: the sign-in the greeting draws is
        // sent from inside its own handler, so it is on the wire before either of these.
        if (linksAccepted == 1) {
            QJsonObject game;
            game.insert(u"logic"_s, LogicConfiguration::defaults());
            game.insert(u"session"_s, SessionConfiguration::defaults());
            put(socket, QMdmmCore::Protocol::NotifyConfiguration, game);

            QJsonObject ghost;
            ghost.insert(u"playerName"_s, u"ghost"_s);
            ghost.insert(u"screenName"_s, u"ghost"_s);
            ghost.insert(u"agentState"_s, 0);
            put(socket, QMdmmCore::Protocol::NotifyPlayerAdded, ghost);

            // An action for a player the client has never been told about: the handler turns it away
            // without applying anything, and the guard it returns through drops the connection.
            QJsonObject stray;
            stray.insert(u"playerName"_s, u"nobody"_s);
            stray.insert(u"action"_s, static_cast<int>(Data::DoNothing));
            put(socket, QMdmmCore::Protocol::NotifyAction, stray);
        }

        socket->flush();
    });

    auto *client = new Client(ClientConfiguration(), &rawServer);

    QVERIFY(client->connectToHost(u"qmdmm://127.0.0.1:%1"_s.arg(rawServer.serverPort()), Data::StateOnline));

    // A sign-in per connection: the one that opened the game, and the one the connection was
    // reopened with.
    QTRY_COMPARE_WITH_TIMEOUT(static_cast<int>(reportedCounts.size()), 2, reSignInArrivesWithinMs);
    QCOMPARE(reportedCounts.at(0), 0);

    // Everything the client was handed over that connection, the turned-away action included: the
    // configuration, the player added, and the action. A count of what the handlers applied would
    // read one less here, and the catch-up would then hand that line over once more.
    QCOMPARE(reportedCounts.at(1), 3);
}

// The number a sign-in reports is measured from the line a generation of the seat begins at, and a
// configuration is that line. A seat can change hands under one client: a player dropped from a room
// that was not full is removed from it, and the same name signing in again is a new player, with a
// record of its own on the server side -- while this end's record is the file it has been writing
// all along (see ClientP::recordPacket). A count that ran on over that boundary would be lined up
// against a record that begins after it, and the catch-up would skip past the whole new generation
// without a word: the numbers would still parse, and nothing would be sent.
//
// Two links, each ended by a line the client cannot use, and the numbers read off the three sign-ins
// they draw. The first is zero, since nothing has been handed over yet; the second is the tally of
// the generation the first link opened; the third counts from the second link's own configuration --
// that line included, and nothing of the generation before it. The second link carries one line fewer
// than the first on purpose: a count that went on would read neither of these two numbers.
void tst_QMdmmNetworking::client_countsFromTheConfigurationItsGenerationStartsAt()
{
    // The wait in this case covers the reconnects the dropped links draw and the sign-ins they
    // produce, until the tally has been read; the whole case takes about 1.0 s here in full. A
    // runner publishes one line for the whole suite and no per-case time -- in run 51148371907
    // that line reads 49.04 s (windows-latest Release) to 63.75 s (macos-latest MinSizeRel) -- so
    // the bound below is an estimate, several times anything the local wait costs.
    constexpr int everySignInArrivesWithinMs = 10000;

    QTcpServer rawServer;
    QVERIFY(rawServer.listen(QHostAddress::LocalHost, 0));

    QList<int> reportedCounts;
    int linksAccepted = 0;

    // clang-format off
    // Left as written: the formatter folds this into one line whose length is the argument list,
    // which is harder to read than the split form it replaces.
    auto put = [](QTcpSocket *socket, QMdmmCore::Protocol::NotifyId notifyId, const QJsonValue &value) {
        socket->write(QMdmmCore::Packet(notifyId, value).serialize().append('\n'));
    };
    // clang-format on

    QObject::connect(&rawServer, &QTcpServer::newConnection, &rawServer, [&rawServer, &reportedCounts, &linksAccepted, &put]() {
        QTcpSocket *socket = rawServer.nextPendingConnection();
        ++linksAccepted;

        QObject::connect(socket, &QTcpSocket::readyRead, socket, [socket, &reportedCounts]() {
            while (socket->canReadLine()) {
                const QMdmmCore::Packet packet = QMdmmCore::Packet::fromJson(socket->readLine());
                if (packet.type() == QMdmmCore::Protocol::TypeNotify && packet.notifyId() == QMdmmCore::Protocol::NotifySignIn)
                    reportedCounts << packet.value().toObject().value(u"receivedNotifyCount"_s).toInt();
            }
        });

        QJsonObject version;
        version.insert(u"versionNumber"_s, QMdmmCore::Global::version().toString());
        version.insert(u"protocolVersion"_s, QMdmmCore::Protocol::version());
        put(socket, QMdmmCore::Protocol::NotifyVersion, version);

        // A generation per link, each with a line the client turns away: that line is what ends the
        // link, so the next sign-in needs nothing to wait on.
        if (linksAccepted <= 2) {
            QJsonObject game;
            game.insert(u"logic"_s, LogicConfiguration::defaults());
            game.insert(u"session"_s, SessionConfiguration::defaults());
            put(socket, QMdmmCore::Protocol::NotifyConfiguration, game);

            // Only the first generation holds a second player: it is what makes the two tallies
            // differ, so that neither of the numbers the third sign-in could carry goes unread.
            if (linksAccepted == 1) {
                QJsonObject ghost;
                ghost.insert(u"playerName"_s, u"ghost"_s);
                ghost.insert(u"screenName"_s, u"ghost"_s);
                ghost.insert(u"agentState"_s, 0);
                put(socket, QMdmmCore::Protocol::NotifyPlayerAdded, ghost);
            }

            QJsonObject stray;
            stray.insert(u"playerName"_s, u"nobody"_s);
            stray.insert(u"action"_s, static_cast<int>(Data::DoNothing));
            put(socket, QMdmmCore::Protocol::NotifyAction, stray);
        }

        socket->flush();
    });

    auto *client = new Client(ClientConfiguration(), &rawServer);

    QVERIFY(client->connectToHost(u"qmdmm://127.0.0.1:%1"_s.arg(rawServer.serverPort()), Data::StateOnline));

    // A sign-in per connection, and the waits the retry loop puts between them.
    QTRY_COMPARE_WITH_TIMEOUT(static_cast<int>(reportedCounts.size()), 3, everySignInArrivesWithinMs);
    QCOMPARE(reportedCounts.at(0), 0);

    // The first generation: the configuration, the player added, and the action turned away -- what
    // the case above counts.
    QCOMPARE(reportedCounts.at(1), 3);

    // The second: its configuration and its action, and nothing of the generation before it. A count
    // measured from the first line of the session would read both generations added together instead.
    QCOMPARE(reportedCounts.at(2), 2);
}

// The record a client keeps of the game it played: its own account of the game, in a file of its
// own, one packet to a line -- everything the server sent it and everything it sent back, in the
// order they went over the wire. It is the same stream the server keeps of this player's view, read
// from the other end, and it is what a machine that ran only the client can show of a game.
//
// The reading it is held against is the client's own socket, in both directions, kept as the bytes
// each packet serialized to. That reading covers the handshake as well, and the record does not:
// the file begins at the configuration the room hands the player on joining, which is where the
// game begins. So the walk below starts at the packet the file's first line holds, and the count
// that closes it is what shows the handshake is not in the file.
//
// The two ends of one game can be running on one machine, so the client keeps its records in a
// directory of their own inside the transcript one. That is held here as well: the server keeps its
// record of the same game in the directory above, and both ends' files are there at the end.
void tst_QMdmmNetworking::client_keepsItsOwnRecordOfTheGame()
{
    const QString directory = QMdmmCore::Global::runtimeDataDirectory() + u"/transcript/client"_s;
    const QString serverDirectory = QMdmmCore::Global::runtimeDataDirectory() + u"/transcript"_s;
    auto recordsIn = [](const QString &path) {
        QSet<QString> names;
        const QStringList entries = QDir(path).entryList(QDir::Files);
        for (const QString &entry : entries)
            names.insert(entry);
        return names;
    };
    const QSet<QString> before = recordsIn(directory);
    const QSet<QString> serverBefore = recordsIn(serverDirectory);

    // The same one-round game the server-side case plays: the knife has a single upgrade left in
    // it, a kill gives exactly the one point that spends it, and the room is over as soon as the
    // upgrade phase has been answered. What the client has to record does not depend on how long
    // the game runs, so a game that ends in its first round is what keeps the case cheap.
    LogicConfiguration conf = LogicConfiguration::defaults();
    conf.setInitialMaxHp(1);
    conf.setMaximumMaxHp(1);
    conf.setInitialKnifeDamage(1);
    conf.setMaximumKnifeDamage(2);
    conf.setInitialHorseDamage(1);
    conf.setMaximumHorseDamage(1);
    conf.setPunishHpModifier(0); // no self-punish for slashing, so the killer survives its own round

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16383);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(60);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16383"_s;

    auto wireAnAutoPlayer = [&server](Client *player, Data::RockPaperScissors pick) {
        Agent *agent = player->agent();
        connect(agent, &Agent::rockPaperScissorsRequested, &server, [agent, pick]() { agent->rockPaperScissors(pick); });
        connect(agent, &Agent::actionOrderRequested, &server, [agent](const QList<int> &remainedOrders, int, int selectionNum) {
            QList<int> order;
            for (int i = 0; i < selectionNum && i < remainedOrders.size(); ++i)
                order << remainedOrders.at(i);
            agent->actionOrder(order);
        });
        connect(agent, &Agent::upgradeRequested, &server, [player, agent](int remainingTimes) {
            QList<Data::UpgradeItem> items;
            Room *room = player->room();
            Player *me = room != nullptr ? room->player(player->objectName()) : nullptr;
            const int knifeLeft = me != nullptr ? me->upgradeKnifeRemainingTimes() : 0;
            for (int i = 0; i < remainingTimes && i < knifeLeft; ++i)
                items << Data::UpgradeKnife;
            agent->upgrade(items);
        });
    };

    // What one client's socket did, in the order it did it: true for a packet that came into it,
    // false for one that went out of it.
    struct Exchange
    {
        bool received;
        QByteArray bytes;
    };
    QHash<Client *, QList<Exchange>> exchanges;

    auto watch = [&exchanges, &server](Client *player) {
        Socket *socket = player->findChild<Socket *>();
        connect(socket, &Socket::sendPacket, &server, [&exchanges, player](const Packet &packet) { exchanges[player].append({false, packet.serialize()}); });
        connect(socket, &Socket::packetReceived, &server, [&exchanges, player](const Packet &packet) { exchanges[player].append({true, packet.serialize()}); });
        return socket;
    };

    auto *p1 = new Client(ClientConfiguration(), &server);
    auto *p2 = new Client(ClientConfiguration(), &server);
    wireAnAutoPlayer(p1, Data::Rock);
    wireAnAutoPlayer(p2, Data::Scissors);

    int step = 0;
    connect(p1->agent(), &Agent::actionRequested, &server, [p1, p2, &step](int) {
        switch (++step) {
        case 1:
            p1->agent()->action(Data::BuyKnife, {}, 0);
            break;
        case 2:
            p1->agent()->action(Data::Move, {}, Data::Village);
            break;
        case 3:
            p1->agent()->action(Data::Move, {}, p1->room()->player(p2->objectName())->place());
            break;
        case 4:
            p1->agent()->action(Data::Slash, p2->objectName(), 0);
            break;
        default:
            p1->agent()->action(Data::DoNothing, {}, 0);
            break;
        }
    });
    connect(p2->agent(), &Agent::actionRequested, &server, [p2](int) { p2->agent()->action(Data::DoNothing, {}, 0); });

    // Both views are read below, so both records have to be closed before either is read: a client
    // closes its own record when it is told the game is over, and one player can be told while the
    // other's packets are still on their way to it. A case that waits on one player alone reads the
    // other's record at the round over that came before the game over -- which is what this one did
    // on a CI runner (run 47171367843, where the record ended at `NotifyRoundOver`).
    bool p1Over = false;
    bool p2Over = false;
    connect(p1->agent(), &Agent::gameOverNotified, &server, [&p1Over](const QStringList &) { p1Over = true; });
    connect(p2->agent(), &Agent::gameOverNotified, &server, [&p2Over](const QStringList &) { p2Over = true; });

    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QVERIFY(watch(p1) != nullptr);
    QVERIFY(p2->connectToHost(host, Data::StateOnline));
    QVERIFY(watch(p2) != nullptr);

    // The bound on the whole round, both players answering from this process's event loop. A local
    // run deals the round in a fraction of a second, and 15 s is what the cases around this one
    // give the same wait. No per-case time is published for a runner -- ctest prints one line per
    // suite, and that line reads 42.52 s (windows Release) to 53.93 s (macos-latest MinSizeRel) in
    // run 48058348968 -- so how much of it this round costs is not a reading to be had.
    constexpr int roundFinishesWithinMs = 15000;
    QTRY_VERIFY_WITH_TIMEOUT(p1Over && p2Over, roundFinishesWithinMs);

    QSet<QString> written;
    for (const QString &name : recordsIn(directory)) {
        if (!before.contains(name))
            written.insert(name);
    }

    // One record per client -- a player's own view, so the players here leave a file each. The
    // server kept its own record of the same game in the directory above -- both ends wrote their
    // own -- and the names the two ends build are the same shape, so the same name can come out on
    // both sides: that is why the client's records are not in the directory the server's are.
    QCOMPARE(written.size(), 2);
    QSet<QString> serverWritten;
    for (const QString &name : recordsIn(serverDirectory)) {
        if (!serverBefore.contains(name))
            serverWritten.insert(name);
    }
    QCOMPARE(serverWritten.size(), 2);

    const QList<Client *> players {p1, p2};
    for (Client *player : players) {
        const QString playerName = player->objectName();
        const QString view = QString::fromLatin1(QUrl::toPercentEncoding(playerName));
        QString name;
        for (const QString &candidate : written) {
            if (candidate.contains(view))
                name = candidate;
        }
        QVERIFY2(!name.isEmpty(), qPrintable(u"no record is named for %1 among %2"_s.arg(playerName, written.values().join(u", "_s))));

        QList<QByteArray> lines;
        {
            QFile file(QDir(directory).absoluteFilePath(name));
            QVERIFY2(file.open(QIODevice::ReadOnly), qPrintable(u"%1: %2"_s.arg(name, file.errorString())));
            const QByteArray contents = file.readAll();
            lines = contents.split('\n');
            if (contents.endsWith('\n'))
                lines.removeLast();
        }
        QVERIFY(!lines.isEmpty());

        QString recordProblem;
        const QList<QMdmmNetworking::p::RecordLine> recordLines = recordLinesOf(lines, &recordProblem);
        QVERIFY2(recordProblem.isEmpty(), qPrintable(u"%1: %2"_s.arg(name, recordProblem)));

        for (const QMdmmNetworking::p::RecordLine &recordLine : recordLines) {
            QString errorString;
            QVERIFY2(!Packet::fromJson(recordLine.packet).hasError(&errorString), qPrintable(u"%1: %2"_s.arg(name, errorString)));
        }

        // The game begins where the room hands the player its configuration, and that is the file's
        // first line; the last one is the game over.
        const Packet first = Packet::fromJson(recordLines.first().packet);
        QCOMPARE(first.type(), Protocol::TypeNotify);
        QCOMPARE(first.notifyId(), Protocol::NotifyConfiguration);
        const Packet last = Packet::fromJson(recordLines.last().packet);
        QCOMPARE(last.type(), Protocol::TypeNotify);
        QCOMPARE(last.notifyId(), Protocol::NotifyGameOver);

        // Where the record begins, in this client's own account of the connection.
        const QList<Exchange> exchange = exchanges.value(player);
        qsizetype start = -1;
        for (qsizetype i = 0; i < exchange.size(); ++i) {
            if (exchange.at(i).received && exchange.at(i).bytes == recordLines.first().packet) {
                start = i;
                break;
            }
        }
        QVERIFY2(start >= 0, qPrintable(u"the first line of %1 is not a packet this client received"_s.arg(name)));
        // The handshake came first and is not in the file: there is something to leave out.
        QVERIFY(start > 0);

        QList<QByteArray> downlink;
        QList<QByteArray> uplink;
        for (qsizetype i = start; i < exchange.size(); ++i) {
            if (exchange.at(i).received)
                downlink << exchange.at(i).bytes;
            else
                uplink << exchange.at(i).bytes;
        }

        qsizetype down = 0;
        qsizetype up = 0;
        for (qsizetype i = 0; i < recordLines.size(); ++i) {
            const QMdmmNetworking::p::RecordLine &recordLine = recordLines.at(i);
            QVERIFY2(recordLine.direction.has_value(), qPrintable(u"%1: line %2 carries no direction"_s.arg(name).arg(i + 1)));

            if (up < uplink.size() && recordLine.packet == uplink.at(up)) {
                QVERIFY(*recordLine.direction == QMdmmNetworking::p::RecordDirection::Out);
                ++up;
                continue;
            }
            QVERIFY2(down < downlink.size() && recordLine.packet == downlink.at(down),
                     qPrintable(u"%1: line %2 is not the next packet of either direction"_s.arg(name).arg(i + 1)));
            QVERIFY(*recordLine.direction == QMdmmNetworking::p::RecordDirection::In);
            ++down;
        }

        QCOMPARE(recordLines.size(), downlink.size() + uplink.size());
        QCOMPARE(down, downlink.size());
        QCOMPARE(up, uplink.size());
    }
}

// A record of a game is enough to rebuild it. The replays below feed one record's file into clients
// that are not on the wire: as the file was written, with its requests and replies taken out, and
// with a single notify missing. The replay of the file as written and the replay without the
// requests have to end in the room the game left behind in the player whose view the record is --
// which is the protocol's "only a notify moves state" (doc/protocol.md) held as a reading rather
// than as a sentence: a replay reads a record's notifies and passes its requests and replies over,
// so a cut that leaves those out of the record leaves the reading where it was.
// The replay with the notify missing has to end somewhere else, or the record would not be carrying
// what it is supposed to.
void tst_QMdmmNetworking::client_rebuildsTheGameFromTheNotifiesItRecorded()
{
    // Read the directory off the module rather than spelling it out: it is where the client writes,
    // and a case that keeps its own copy would go on looking after the writer moved.
    const QString directory = Client::recordsDirectory() + u"/client"_s;
    QSet<QString> before;
    for (const QString &entry : QDir(directory).entryList(QDir::Files))
        before.insert(entry);

    // The same one-round game server_keepsOneFilePerConnection() and
    // client_keepsItsOwnRecordOfTheGame() play: the knife has a single upgrade left in it,
    // a kill gives exactly the one point that spends it, and the room is over as soon as the
    // upgrade phase has been answered. What a replay has to rebuild does not depend on how long the
    // game runs, so a game that ends in its first round is what keeps the case cheap.
    LogicConfiguration conf = LogicConfiguration::defaults();
    conf.setInitialMaxHp(1);
    conf.setMaximumMaxHp(1);
    conf.setInitialKnifeDamage(1);
    conf.setMaximumKnifeDamage(2);
    conf.setInitialHorseDamage(1);
    conf.setMaximumHorseDamage(1);
    conf.setPunishHpModifier(0); // no self-punish for slashing, so the killer survives its own round

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16383);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(60);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16383"_s;

    auto wireAnAutoPlayer = [&server](Client *player, Data::RockPaperScissors pick) {
        Agent *agent = player->agent();
        connect(agent, &Agent::rockPaperScissorsRequested, &server, [agent, pick]() { agent->rockPaperScissors(pick); });
        connect(agent, &Agent::actionOrderRequested, &server, [agent](const QList<int> &remainedOrders, int, int selectionNum) {
            QList<int> order;
            for (int i = 0; i < selectionNum && i < remainedOrders.size(); ++i)
                order << remainedOrders.at(i);
            agent->actionOrder(order);
        });
        connect(agent, &Agent::upgradeRequested, &server, [player, agent](int remainingTimes) {
            QList<Data::UpgradeItem> items;
            Room *room = player->room();
            Player *me = room != nullptr ? room->player(player->objectName()) : nullptr;
            const int knifeLeft = me != nullptr ? me->upgradeKnifeRemainingTimes() : 0;
            for (int i = 0; i < remainingTimes && i < knifeLeft; ++i)
                items << Data::UpgradeKnife;
            agent->upgrade(items);
        });
    };

    auto *p1 = new Client(ClientConfiguration(), &server);
    auto *p2 = new Client(ClientConfiguration(), &server);
    wireAnAutoPlayer(p1, Data::Rock);
    wireAnAutoPlayer(p2, Data::Scissors);

    // p1 wins every rock-paper-scissors, so it is the only player who acts, and its round is the
    // one the game ends on: buy a knife, walk to the city, walk to p2's place, slash it.
    int step = 0;
    connect(p1->agent(), &Agent::actionRequested, &server, [p1, p2, &step](int) {
        switch (++step) {
        case 1:
            p1->agent()->action(Data::BuyKnife, {}, 0);
            break;
        case 2:
            p1->agent()->action(Data::Move, {}, Data::Village);
            break;
        case 3:
            p1->agent()->action(Data::Move, {}, p1->room()->player(p2->objectName())->place());
            break;
        case 4:
            p1->agent()->action(Data::Slash, p2->objectName(), 0);
            break;
        default:
            p1->agent()->action(Data::DoNothing, {}, 0);
            break;
        }
    });
    connect(p2->agent(), &Agent::actionRequested, &server, [p2](int) { p2->agent()->action(Data::DoNothing, {}, 0); });

    bool over = false;
    connect(p1->agent(), &Agent::gameOverNotified, &server, [&over](const QStringList &) { over = true; });

    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QVERIFY(p2->connectToHost(host, Data::StateOnline));

    constexpr int roundFinishesWithinMs = 15000;
    QTRY_VERIFY_WITH_TIMEOUT(over, roundFinishesWithinMs);

    // The record of the view the replay is held to: p1 played the game whose room the replays have
    // to end in, so its own record of it is the input.
    const QString view = QString::fromLatin1(QUrl::toPercentEncoding(p1->objectName()));
    QString recordName;
    for (const QString &name : QDir(directory).entryList(QDir::Files)) {
        if (!before.contains(name) && name.contains(view))
            recordName = name;
    }
    QVERIFY2(!recordName.isEmpty(), "the game left no record of the view it is replayed from");

    // The name the record was written under and the reading of it back have to agree: the view is
    // kept in the name, so a file whose name is no longer read as the seat it was written from is a
    // record nobody can say whose view it is. p1 is the seat the file was written for.
    QCOMPARE(Client::viewOfRecord(QDir(directory).absoluteFilePath(recordName)), p1->objectName());

    QList<QByteArray> lines;
    {
        QFile file(QDir(directory).absoluteFilePath(recordName));
        QVERIFY2(file.open(QIODevice::ReadOnly), qPrintable(u"%1: %2"_s.arg(recordName, file.errorString())));
        const QByteArray contents = file.readAll();
        lines = contents.split('\n');
        if (contents.endsWith('\n'))
            lines.removeLast();
    }
    QVERIFY(!lines.isEmpty());

    // What the lines hold, so that the cuts below are cuts of a game rather than of a file's bytes.
    // The lines themselves are what get written back out: the record is fed to the replay as it was
    // written, envelope and all.
    QString recordProblem;
    const QList<QMdmmNetworking::p::RecordLine> recordLines = recordLinesOf(lines, &recordProblem);
    QVERIFY2(recordProblem.isEmpty(), qPrintable(u"%1: %2"_s.arg(recordName, recordProblem)));

    // The line the negative control rests on: the slash that takes the last hit point off p2. A
    // record without it is a record of a game that went differently, which is exactly what the
    // control has to be able to tell apart from one that did not.
    qsizetype slashLine = -1;
    for (qsizetype i = 0; i < recordLines.size(); ++i) {
        const Packet packet = Packet::fromJson(recordLines.at(i).packet);
        if (packet.type() != Protocol::TypeNotify || packet.notifyId() != Protocol::NotifyAction)
            continue;
        if (packet.value().toObject().value(u"action"_s).toInt() == Data::Slash)
            slashLine = i;
    }
    QVERIFY2(slashLine >= 0, "the record holds no slash, so there is nothing to take out of it");

    QList<QByteArray> asWritten = lines;
    QList<QByteArray> notifiesOnly;
    QList<QByteArray> withoutTheSlash;
    for (qsizetype i = 0; i < recordLines.size(); ++i) {
        if (Packet::fromJson(recordLines.at(i).packet).type() == Protocol::TypeNotify)
            notifiesOnly << lines.at(i);
        if (i != slashLine)
            withoutTheSlash << lines.at(i);
    }
    // Either cut has to have cut something, or the readings below would be one file compared with
    // itself.
    QVERIFY(notifiesOnly.size() < asWritten.size());
    QCOMPARE(withoutTheSlash.size(), asWritten.size() - 1);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    auto writeRecord = [](const QString &path, const QList<QByteArray> &chosen) {
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return false;
        for (const QByteArray &line : chosen) {
            if (file.write(line) != static_cast<std::int64_t>(line.size()))
                return false;
            if (file.write("\n") != 1)
                return false;
        }
        return true;
    };
    QVERIFY(writeRecord(dir.filePath(u"as-written.txt"_s), asWritten));
    QVERIFY(writeRecord(dir.filePath(u"notifies-only.txt"_s), notifiesOnly));
    QVERIFY(writeRecord(dir.filePath(u"without-the-slash.txt"_s), withoutTheSlash));

    // What a room holds, as one value: the rules it plays by, each player's seat with everything
    // the game moved, and the verdict those add up to. Read off the room rather than off the
    // packets that built it. The seats are sorted by name, because the order a room hands its
    // players out is the order they were added and that is not part of what the game came to.
    auto mirrorOf = [](const Room *room) {
        QStringList names = room->playerNames();
        names.sort();

        QJsonArray seats;
        for (const QString &name : names) {
            const Player *player = room->player(name);
            QJsonObject seat;
            seat.insert(u"playerName"_s, name);
            seat.insert(u"hasKnife"_s, player->hasKnife());
            seat.insert(u"hasHorse"_s, player->hasHorse());
            seat.insert(u"hp"_s, player->hp());
            seat.insert(u"place"_s, player->place());
            seat.insert(u"initialPlace"_s, player->initialPlace());
            seat.insert(u"knifeDamage"_s, player->knifeDamage());
            seat.insert(u"horseDamage"_s, player->horseDamage());
            seat.insert(u"maxHp"_s, player->maxHp());
            seat.insert(u"upgradePoint"_s, player->upgradePoint());
            seats.append(seat);
        }

        QStringList winners;
        const bool gameOver = room->isGameOver(&winners);
        winners.sort();

        QJsonObject mirror;
        mirror.insert(u"rules"_s, QJsonObject(room->logicConfiguration()));
        mirror.insert(u"seats"_s, seats);
        mirror.insert(u"gameOver"_s, gameOver);
        mirror.insert(u"winners"_s, QJsonArray::fromStringList(winners));
        return QJsonDocument(mirror).toJson(QJsonDocument::Compact);
    };

    const QByteArray asPlayed = mirrorOf(p1->room());

    Client replayedAsWritten(ClientConfiguration {}, nullptr);
    QVERIFY(replayedAsWritten.replay(dir.filePath(u"as-written.txt"_s)));
    QCOMPARE(mirrorOf(replayedAsWritten.room()), asPlayed);

    Client replayedNotifiesOnly(ClientConfiguration {}, nullptr);
    QVERIFY(replayedNotifiesOnly.replay(dir.filePath(u"notifies-only.txt"_s)));
    QCOMPARE(mirrorOf(replayedNotifiesOnly.room()), asPlayed);

    // A record that has already been replayed is not replayed again into the same room, and a
    // connected client takes none at all: either would build a second game on top of the first.
    // Either refusal is asserted by the line it reports, so a guard that stopped saying why would
    // fail here rather than pass quietly.
    QTest::ignoreMessage(QtWarningMsg,
                         QRegularExpression(u"ClientP::replay: %1 already holds a replayed game"_s.arg(QRegularExpression::escape(replayedNotifiesOnly.objectName()))));
    QVERIFY(!replayedNotifiesOnly.replay(dir.filePath(u"as-written.txt"_s)));

    Client connected(ClientConfiguration {}, nullptr);
    QVERIFY(connected.connectToHost(host, Data::StateOnline));
    QTest::ignoreMessage(QtWarningMsg,
                         QRegularExpression(u"ClientP::replay: %1 is connected, so it cannot replay a record"_s.arg(QRegularExpression::escape(connected.objectName()))));
    QVERIFY(!connected.replay(dir.filePath(u"as-written.txt"_s)));

    // The negative control: the same record with the one line this game turns on taken out rebuilds
    // a game that went differently, so the readings above are of the packets rather than of a room
    // the replays would have left empty anyway.
    Client replayedWithoutTheSlash(ClientConfiguration {}, nullptr);
    QVERIFY(replayedWithoutTheSlash.replay(dir.filePath(u"without-the-slash.txt"_s)));
    QVERIFY2(mirrorOf(replayedWithoutTheSlash.room()) != asPlayed, "a record without the slash rebuilt the game it was taken from");
}

// A record played a packet at a time rather than whole. What each packet moves is read off the room
// after that packet and no further, so "one packet a turn" is a fact about the room rather than a
// count the case keeps for itself.
//
// The record is written here rather than played first: a record is a file of packets, and building
// a room takes the configuration the room is handed plus one packet per player who joins it. A game
// is not what a step is about.
void tst_QMdmmNetworking::client_playsARecordOnePacketAtATime()
{
    // A value the room does not start with, so the packet carrying the rules is visible in the room
    // rather than equal to what it held before that packet.
    constexpr int pacedHp = 7;
    constexpr int intervalMs = 100;
    // The record played at 100 ms a packet is over well inside half a second on a build tree. Ten
    // times that is the bound: a runner publishes one line for the whole suite and no per-case
    // time, so there is no per-case reading this number could be corrected against.
    constexpr int playbackFinishesWithinMs = 4000;

    LogicConfiguration conf = LogicConfiguration::defaults();
    conf.setInitialMaxHp(pacedHp);

    const QStringList joined {u"paced-a"_s, u"paced-b"_s, u"paced-c"_s};
    QList<QByteArray> lines;
    QJsonObject configuration;
    configuration.insert(u"logic"_s, QJsonObject(conf));
    configuration.insert(u"session"_s, QJsonObject(SessionConfiguration::defaults()));
    lines << Packet(Protocol::NotifyConfiguration, configuration).serialize();
    for (const QString &name : joined) {
        QJsonObject added;
        added.insert(u"playerName"_s, name);
        added.insert(u"screenName"_s, name);
        added.insert(u"agentState"_s, static_cast<int>(Data::StateOnline));
        lines << Packet(Protocol::NotifyPlayerAdded, added).serialize();
    }

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(u"paced.txt"_s);
    {
        QFile file(path);
        QVERIFY2(file.open(QIODevice::WriteOnly | QIODevice::Truncate), qPrintable(file.errorString()));
        for (const QByteArray &line : lines) {
            QVERIFY(file.write(line) == static_cast<std::int64_t>(line.size()));
            QVERIFY(file.write("\n") == 1);
        }
    }

    // Taken, not played: the room is still the one the client was made with.
    Client stepped(ClientConfiguration {}, nullptr);
    QVERIFY(stepped.beginReplay(path));
    QVERIFY(!stepped.replayFinished());
    QVERIFY(stepped.room()->playerNames().isEmpty());
    QVERIFY(stepped.room()->logicConfiguration().initialMaxHp() != pacedHp);

    // One call, one packet: the rules land and the players do not, because the packets that would
    // put them there are the ones still to come.
    QVERIFY(stepped.stepReplay());
    QCOMPARE(stepped.room()->logicConfiguration().initialMaxHp(), pacedHp);
    QVERIFY(stepped.room()->playerNames().isEmpty());

    // The negative control: with no pace set, nothing advances by itself. A stepwise replay that
    // went on feeding would be a replay that plays, and the reading above would be of a race
    // rather than of the packet.
    QTest::qWait(4 * intervalMs);
    QVERIFY(stepped.room()->playerNames().isEmpty());

    for (const QString &name : joined) {
        QVERIFY(stepped.stepReplay());
        QVERIFY2(stepped.room()->player(name) != nullptr, qPrintable(u"%1 was not in the room after the packet that adds it"_s.arg(name)));
        QCOMPARE(stepped.room()->playerNames().size(), joined.indexOf(name) + 1);
    }
    QVERIFY(stepped.replayFinished());
    QVERIFY2(!stepped.stepReplay(), "a spent record handed over another packet");

    // Played: the same record at a pace, with no step of the caller's in it. Every packet but the
    // one the pace starts from waits out a whole interval, so the record cannot be over in fewer
    // intervals than it has gaps.
    Client paced(ClientConfiguration {}, nullptr);
    QVERIFY(paced.beginReplay(path));
    QElapsedTimer elapsed;
    elapsed.start();
    paced.setReplayInterval(intervalMs);
    QTRY_VERIFY_WITH_TIMEOUT(paced.replayFinished(), playbackFinishesWithinMs);
    const std::int64_t tookMs = elapsed.elapsed();
    QVERIFY2(tookMs >= (lines.size() - 1) * intervalMs, qPrintable(u"the record went by in %1 ms at %2 ms a packet"_s.arg(tookMs).arg(intervalMs)));
    QVERIFY(paced.room()->player(joined.last()) != nullptr);

    // A pace of zero is not a fast one: it stops the record where it has got to, and what it has
    // taken stays.
    Client stopped(ClientConfiguration {}, nullptr);
    QVERIFY(stopped.beginReplay(path));
    stopped.setReplayInterval(intervalMs);
    QTRY_COMPARE_WITH_TIMEOUT(stopped.room()->playerNames().size(), qsizetype(1), playbackFinishesWithinMs);
    stopped.setReplayInterval(0);
    const qsizetype held = stopped.room()->playerNames().size();
    QTest::qWait(4 * intervalMs);
    QCOMPARE(stopped.room()->playerNames().size(), held);
}

// A record written with the instant of each packet is played at the distances between them rather
// than at a beat the caller picked (see Client::nextReplayInterval), and a packet stamped in the same
// millisecond as the one before it waits for nothing -- which is a wait of no time, not a replay that
// stopped. A speed divides those distances, which is what a viewer asking for a faster playback is
// asking for.
//
// The stamps begin well above zero because a real record does: its first line is stamped with however
// long the program had been up. A wait read off the stamp itself rather than off the distance to the
// one before it would be an hour here rather than a beat. The pace a caller would otherwise choose is
// set to something other than the record's own distance, so that a wait read off the pace cannot pass
// for one read off the record.
void tst_QMdmmNetworking::client_playsARecordAtThePaceItWasWritten()
{
    // A value the room does not start with, so the packet carrying the rules is visible in the room
    // rather than equal to what it held before that packet.
    constexpr int pacedHp = 7;
    constexpr int fixedPaceMs = 100;
    constexpr std::int64_t firstInstantMs = 3600000;
    constexpr int distanceMs = 400;
    constexpr int fasterSpeed = 2;
    // The record played at the caller's pace carries a distance of its own beside a pair of lines
    // stamped alike: on a build tree that is half a second of waiting, and a runner publishes one line
    // for the whole suite rather than a per-case time, so ten times it is the bound this waits under
    // rather than a reading of its own.
    constexpr int playbackFinishesWithinMs = 5000;

    LogicConfiguration conf = LogicConfiguration::defaults();
    conf.setInitialMaxHp(pacedHp);

    const QStringList joined {u"stamped-a"_s, u"stamped-b"_s};
    QJsonObject configuration;
    configuration.insert(u"logic"_s, QJsonObject(conf));
    configuration.insert(u"session"_s, QJsonObject(SessionConfiguration::defaults()));

    // A line as this tree writes one: the direction and the instant in front of the packet.
    const auto stampedLine = [](const Packet &packet, std::int64_t instant) {
        QJsonObject envelope;
        envelope.insert(u"d"_s, u">"_s);
        envelope.insert(u"t"_s, qint64(instant));
        envelope.insert(u"p"_s, QJsonDocument::fromJson(packet.serialize()).object());
        return QJsonDocument(envelope).toJson(QJsonDocument::Compact);
    };

    QList<QByteArray> stamped;
    stamped << stampedLine(Packet(Protocol::NotifyConfiguration, configuration), firstInstantMs);
    // The first seat joined in the same millisecond as the rules were handed over: a game sends two
    // packets inside one millisecond, and that is a wait of no time rather than a wait nobody wrote
    // down.
    stamped << stampedLine(
        Packet(Protocol::NotifyPlayerAdded, QJsonObject {{u"playerName"_s, joined.at(0)}, {u"screenName"_s, joined.at(0)}, {u"agentState"_s, static_cast<int>(Data::StateOnline)}}),
        firstInstantMs);
    stamped << stampedLine(
        Packet(Protocol::NotifyPlayerAdded, QJsonObject {{u"playerName"_s, joined.at(1)}, {u"screenName"_s, joined.at(1)}, {u"agentState"_s, static_cast<int>(Data::StateOnline)}}),
        firstInstantMs + distanceMs);

    // The same game without the instant in front of its lines, which is how a record written before
    // this tree kept them reads.
    QList<QByteArray> unstamped;
    unstamped << Packet(Protocol::NotifyConfiguration, configuration).serialize();
    for (const QString &name : joined) {
        QJsonObject added;
        added.insert(u"playerName"_s, name);
        added.insert(u"screenName"_s, name);
        added.insert(u"agentState"_s, static_cast<int>(Data::StateOnline));
        unstamped << Packet(Protocol::NotifyPlayerAdded, added).serialize();
    }

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const auto writeRecord = [](const QString &path, const QList<QByteArray> &lines) {
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return false;
        for (const QByteArray &line : lines) {
            if (file.write(line) != static_cast<std::int64_t>(line.size()))
                return false;
            if (file.write("\n") != 1)
                return false;
        }
        return true;
    };

    const QString stampedPath = dir.filePath(u"stamped.txt"_s);
    const QString unstampedPath = dir.filePath(u"unstamped.txt"_s);
    QVERIFY2(writeRecord(stampedPath, stamped), qPrintable(stampedPath));
    QVERIFY2(writeRecord(unstampedPath, unstamped), qPrintable(unstampedPath));

    // What a packet waits, packet by packet, with nothing pacing in between: nothing at all between
    // two packets stamped alike, then the distance between two stamps. The record is read one packet
    // at a time here, so each wait is read where that packet stood rather than after the record had
    // played on.
    Client stepped(ClientConfiguration {}, nullptr);
    QVERIFY(stepped.beginReplay(stampedPath));
    QVERIFY(stepped.stepReplay());
    QCOMPARE(stepped.nextReplayInterval(), 0);
    QVERIFY(stepped.stepReplay());
    QCOMPARE(stepped.nextReplayInterval(), distanceMs);
    QVERIFY(stepped.stepReplay());
    QVERIFY(stepped.replayFinished());
    QCOMPARE(stepped.nextReplayInterval(), 0);

    // The speed is a divisor of those distances rather than of the pace: the first packet still waits
    // the pace, and the one after it waits the record's own distance divided by the speed.
    Client faster(ClientConfiguration {}, nullptr);
    QVERIFY(faster.beginReplay(stampedPath));
    faster.setReplaySpeed(fasterSpeed);
    faster.setReplayInterval(fixedPaceMs);
    QCOMPARE(faster.nextReplayInterval(), fixedPaceMs);
    QVERIFY(faster.stepReplay());
    QVERIFY(faster.stepReplay());
    QCOMPARE(faster.nextReplayInterval(), distanceMs / fasterSpeed);

    Client unstampedRecord(ClientConfiguration {}, nullptr);
    QVERIFY(unstampedRecord.beginReplay(unstampedPath));
    unstampedRecord.setReplayInterval(fixedPaceMs);
    QVERIFY(unstampedRecord.stepReplay());
    // Not zero: a record that says nothing about when its packets were played waits the pace, and a
    // wait read off a missing instant as though it were zero would hand the rest of it over at once.
    QCOMPARE(unstampedRecord.nextReplayInterval(), fixedPaceMs);

    // And the pacer takes those distances rather than the pace: the second seat lands a distance after
    // the first, measured from the signal the first one raises, so the reading is of the wait between
    // them rather than of how long the case took. A wait cannot come back sooner than the distance it
    // was given -- the pacer is a precise timer for that reason, since a coarse one may wake early.
    Client paced(ClientConfiguration {}, nullptr);
    QVERIFY(paced.beginReplay(stampedPath));
    paced.setReplayInterval(fixedPaceMs);
    QElapsedTimer apart;
    int seats = 0;
    connect(paced.room(), &QMdmmCore::Room::playerAdded, &paced, [&apart, &seats](const QString &) {
        if (++seats == 1)
            apart.start();
    });
    QTRY_COMPARE_WITH_TIMEOUT(seats, 2, playbackFinishesWithinMs);
    QVERIFY2(apart.elapsed() >= distanceMs,
             qPrintable(u"the second seat landed %1 ms after the first, sooner than the %2 ms the record stamped between them"_s.arg(apart.elapsed()).arg(distanceMs)));
}

// The game a record holds, fed back into a fresh Logic rather than into a room: the rules it was
// played by, the players it was played by, and every answer they gave, in the order they gave them.
// What comes out is the game's own account of itself -- each result it reported, then the verdict
// and the hit points the seats were left with. The verdict is held against the one the record closed
// with, the hit points against the game that was played.
//
// This is the half of #31-8 that does not need a window: it reads the server's own files, so every
// player's answers are there and the replay is fed from the record alone. What the game ended on is
// read off the room a client keeps of it, which is the public view of that game.
//
// The record is a game that ends in its first round (the same one the cases above play), because
// what a replay has to rebuild does not depend on how long the game runs.
void tst_QMdmmNetworking::logic_reachesTheVerdictTheRecordingHolds()
{
    // The server's records, beside the client's own: this case reads the server's, one per
    // connection, and skips the subdirectory the client writes into.
    const QString directory = Client::recordsDirectory();
    QSet<QString> before;
    for (const QString &entry : QDir(directory).entryList(QDir::Files))
        before.insert(entry);

    // A game that is over after one round. The knife has a single upgrade left in it, and the horse's
    // damage and the hit points are at their maximum already, so the one kill this round can produce
    // gives the killer exactly one point to spend, and spending it leaves that player with nothing
    // left to upgrade: the room is over as soon as the upgrade phase has been answered.
    LogicConfiguration conf = LogicConfiguration::defaults();
    conf.setInitialMaxHp(1);
    conf.setMaximumMaxHp(1);
    conf.setInitialKnifeDamage(1);
    conf.setMaximumKnifeDamage(2);
    conf.setInitialHorseDamage(1);
    conf.setMaximumHorseDamage(1);
    conf.setPunishHpModifier(0); // no self-punish for slashing, so the killer survives its own round

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16383);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(60);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16383"_s;

    // Each player answers the requests that are not its move, so the round runs to its end
    // unattended. The picks differ: the same pick on every side is a tie, and a round of ties is a
    // round that never gets anywhere.
    auto wireAnAutoPlayer = [&server](Client *player, Data::RockPaperScissors pick) {
        Agent *agent = player->agent();
        connect(agent, &Agent::rockPaperScissorsRequested, &server, [agent, pick]() { agent->rockPaperScissors(pick); });
        connect(agent, &Agent::actionOrderRequested, &server, [agent](const QList<int> &remainedOrders, int, int selectionNum) {
            QList<int> order;
            for (int i = 0; i < selectionNum && i < remainedOrders.size(); ++i)
                order << remainedOrders.at(i);
            agent->actionOrder(order);
        });
        connect(agent, &Agent::upgradeRequested, &server, [player, agent](int remainingTimes) {
            QList<Data::UpgradeItem> items;
            Room *room = player->room();
            Player *me = room != nullptr ? room->player(player->objectName()) : nullptr;
            const int knifeLeft = me != nullptr ? me->upgradeKnifeRemainingTimes() : 0;
            for (int i = 0; i < remainingTimes && i < knifeLeft; ++i)
                items << Data::UpgradeKnife;
            agent->upgrade(items);
        });
    };

    auto *p1 = new Client(ClientConfiguration(), &server);
    auto *p2 = new Client(ClientConfiguration(), &server);
    wireAnAutoPlayer(p1, Data::Rock);
    wireAnAutoPlayer(p2, Data::Scissors);

    // p1 wins every rock-paper-scissors, so it is the only player who acts, and its round is the one
    // the game ends on: buy a knife, walk to the city, walk to p2's place, slash it.
    int step = 0;
    connect(p1->agent(), &Agent::actionRequested, &server, [p1, p2, &step](int) {
        switch (++step) {
        case 1:
            p1->agent()->action(Data::BuyKnife, {}, 0);
            break;
        case 2:
            p1->agent()->action(Data::Move, {}, Data::Village);
            break;
        case 3:
            p1->agent()->action(Data::Move, {}, p1->room()->player(p2->objectName())->place());
            break;
        case 4:
            p1->agent()->action(Data::Slash, p2->objectName(), 0);
            break;
        default:
            p1->agent()->action(Data::DoNothing, {}, 0);
            break;
        }
    });
    connect(p2->agent(), &Agent::actionRequested, &server, [p2](int) { p2->agent()->action(Data::DoNothing, {}, 0); });

    // Both players' records are read below, so both have to be closed before either is read: a
    // client closes its own record when it is told the game is over, and one player can be told
    // while the other's packets are still on their way to it.
    bool p1Over = false;
    bool p2Over = false;
    connect(p1->agent(), &Agent::gameOverNotified, &server, [&p1Over](const QStringList &) { p1Over = true; });
    connect(p2->agent(), &Agent::gameOverNotified, &server, [&p2Over](const QStringList &) { p2Over = true; });

    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QVERIFY(p2->connectToHost(host, Data::StateOnline));

    // The bound on the whole round, both players answering from this process's event loop. A local
    // run deals the round in a fraction of a second -- this case costs the suite well under a second
    // of its run -- and no per-case time is published for a runner, so 15 s is what the cases
    // around this one give the same wait.
    constexpr int roundFinishesWithinMs = 15000;
    QTRY_VERIFY_WITH_TIMEOUT(p1Over && p2Over, roundFinishesWithinMs);

    QStringList records;
    for (const QString &name : QDir(directory).entryList(QDir::Files)) {
        if (!before.contains(name))
            records << QDir(directory).absoluteFilePath(name);
    }
    QCOMPARE(records.size(), 2);

    RecordedGame recorded;
    QString problem;
    QVERIFY2(readRecordedGame(records, &recorded, &problem), qPrintable(problem));

    // The verdict as the record states it, not as this case arranged for it: the names the game over
    // carried and the rounds that ended before it.
    QStringList recordedWinners = recorded.winners;
    recordedWinners.sort();

    const Replay replayed = replayRecordedGame(recorded);
    QVERIFY2(replayed.unanswered.isEmpty(), qPrintable(replayed.unanswered.join(u"\n"_s)));
    QVERIFY2(replayed.gameOver, "the replay never reached the end of the game");
    QCOMPARE(replayed.winners, recordedWinners);
    QCOMPARE(replayed.roundsEnded, recorded.roundsEnded);

    // The seats the game leaves behind, hit points included: the record states what each player did
    // and the hit points are what those actions came to, so the game the record was taken from is
    // read off the room p1 keeps of it -- a client applies the actions it is told about by the same
    // rules the replay has just applied.
    const QStringList asPlayed = hitPointsOfEverySeat(p1->room());
    QVERIFY2(!replayed.hitPoints.isEmpty(), "the replay left no seats to read");
    QCOMPARE(replayed.hitPoints, asPlayed);

    const QString reading = replayed.reading.join(u"\n"_s);
    QVERIFY(!reading.isEmpty());

    // The same record, again and again: a replay that reached for the clock, the hash seed or
    // anything else outside the record would drift over these runs.
    for (int run = 1; run < 20; ++run) {
        const Replay again = replayRecordedGame(recorded);
        QVERIFY2(again.unanswered.isEmpty(), qPrintable(again.unanswered.join(u"\n"_s)));
        QCOMPARE(again.reading.join(u"\n"_s), reading);
        QCOMPARE(again.hitPoints, asPlayed);
    }

    // The answer the game turns on: the slash that takes the last hit point off the other player.
    // Read out of the record by what it does rather than by where it sits, because the position is
    // the very thing this case is about.
    QString slashing;
    qsizetype slash = -1;
    for (auto it = recorded.answers.constBegin(); it != recorded.answers.constEnd(); ++it) {
        for (qsizetype i = 0; i < it.value().size(); ++i) {
            const RecordedGame::Answer &candidate = it.value().at(i);
            if (candidate.requestId != Protocol::RequestAction)
                continue;
            if (candidate.value.toObject().value(u"action"_s).toInt() == Data::Slash) {
                slashing = it.key();
                slash = i;
            }
        }
    }
    QVERIFY2(slash >= 0, "the record holds no slash, so there is nothing to take out of it");

    // The negative control: the same record with that one answer taken out. The game then asks for an
    // answer the record does not have -- the player goes on to spend its point, not to slash -- so the
    // replay stops short of a verdict. That is what makes the readings above readings of the packets
    // rather than of a game the replay would have reached anyway.
    RecordedGame withoutTheSlash = recorded;
    withoutTheSlash.answers[slashing].removeAt(slash);

    const Replay cutShort = replayRecordedGame(withoutTheSlash);
    QVERIFY2(!cutShort.unanswered.isEmpty(), "the record answered a request it held no answer for");
    QVERIFY2(!cutShort.gameOver, "a record without the slash still reached the end of the game");
    QCOMPARE(cutShort.roundsEnded, 0);

    // And the other half of the same reading: the answers are read in the order the view gave them,
    // not as a bag of answers the game may take in any order it likes. The turn's actions are given
    // one place earlier, which puts the purchase at the end of the run-up to the slash instead of at
    // its start. Every answer stays playable -- the rules in the record let a knife be bought
    // wherever the player stands short of the village -- so the record's verdict still comes out and
    // only the road to it moves.
    //
    // Only the answers to the action requests move, not the entries they sit in: a turn asks for
    // rock-paper-scissors before each of its actions, and those answers belong to the requests that
    // asked for them.
    RecordedGame exchanged = recorded;
    QList<RecordedGame::Answer> &queue = exchanged.answers[slashing];

    QList<qsizetype> turn;
    for (qsizetype i = 0; i < queue.size(); ++i) {
        if (queue.at(i).requestId == Protocol::RequestAction)
            turn << i;
    }
    QVERIFY2(turn.size() >= 3, "the record holds fewer than three actions to give in another order");

    const RecordedGame::Answer purchased = queue.at(turn.at(0));
    queue[turn.at(0)] = queue.at(turn.at(1));
    queue[turn.at(1)] = queue.at(turn.at(2));
    queue[turn.at(2)] = purchased;

    const Replay swapped = replayRecordedGame(exchanged);
    QVERIFY2(swapped.unanswered.isEmpty(), qPrintable(swapped.unanswered.join(u"\n"_s)));
    QVERIFY2(swapped.gameOver, "giving the turn's answers in another order cost the replay the verdict the record holds");
    QCOMPARE(swapped.winners, recordedWinners);
    QVERIFY2(swapped.reading.join(u"\n"_s) != reading, "giving the turn's answers in another order left the reading as it was");
}

// Which seat a record is watched from is not in its packets but in the file's name: every line of the
// record is a packet, and the game those packets make is the whole room. So the name is what an
// operation side reads to say whose seat a window it fills is -- and a window with no seat is a game
// nobody is sitting in. The names below hold the shape the writers put there (see
// Client::recordsDirectory, and transcriptFilePath as the client and a server connection each write
// it), read from the outside.
void tst_QMdmmNetworking::viewOfRecord_readsTheViewOutOfTheName()
{
    const QString directory = u"/a/directory"_s;

    // The stamp is the opening of the name and fixed width, so the view is whatever follows it --
    // here a name as it comes off the wire, one with a space in it, and one that needed no encoding.
    QCOMPARE(Client::viewOfRecord(directory + u"/20261201-030000-000-abcXYZ.txt"_s), u"abcXYZ"_s);
    QCOMPARE(Client::viewOfRecord(directory + u"/20261201-030000-000-Seat%20A.txt"_s), u"Seat A"_s);
    QCOMPARE(Client::viewOfRecord(directory + u"/20261201-030000-000-Bot%201.txt"_s), u"Bot 1"_s);

    // An encoded separator is a character of a name, not a directory: the writing end encodes it for
    // exactly this, and the reading end hands the name back whole.
    QCOMPARE(Client::viewOfRecord(directory + u"/20261201-030000-000-a%2Fb.txt"_s), u"a/b"_s);

    // Not a name either writer produces. A file whose name merely ends in the suffix is not a record
    // of a view, and neither is one whose opening is not a stamp nor one with no view at all.
    QVERIFY(Client::viewOfRecord(directory + u"/a-game.txt"_s).isEmpty());
    QVERIFY(Client::viewOfRecord(directory + u"/2026-12-01-030000-000-abc.txt"_s).isEmpty());
    QVERIFY(Client::viewOfRecord(directory + u"/20261201-030000-abc.txt"_s).isEmpty());
    QVERIFY(Client::viewOfRecord(directory + u"/20261201-030000-000-abc.json"_s).isEmpty());
    QVERIFY(Client::viewOfRecord(directory + u"/20261201-030000-000-.txt"_s).isEmpty());
    QVERIFY(Client::viewOfRecord(u""_s).isEmpty());
}

// Where a record stops, and what that says about the game in it.
//
// A record is a file of packets whose last line is the game over -- that is where its writer closes
// it. A record whose last line is anything else holds a game that never reached one: it was cut
// short, or the room ended without broadcasting a verdict (a game all of whose players dropped).
// The last line is what tells them apart, so this case writes the same record with and without its
// game over and reads each. The files are written rather than played: what the reading is about is
// a file and its last line, and a game is not what that is.
void tst_QMdmmNetworking::client_tellsARecordThatStopsEarlyFromOneThatEnds()
{
    // A value the room does not start with, so that the rules landing in the room is visible rather
    // than equal to what the room held before the record was fed.
    constexpr int recordedMaxHp = 7;

    LogicConfiguration conf = LogicConfiguration::defaults();
    conf.setInitialMaxHp(recordedMaxHp);

    const QStringList joined {u"stopped-a"_s, u"stopped-b"_s};
    QList<QByteArray> lines;
    QJsonObject configuration;
    configuration.insert(u"logic"_s, QJsonObject(conf));
    configuration.insert(u"session"_s, QJsonObject(SessionConfiguration::defaults()));
    lines << Packet(Protocol::NotifyConfiguration, configuration).serialize();
    for (const QString &name : joined) {
        QJsonObject added;
        added.insert(u"playerName"_s, name);
        added.insert(u"screenName"_s, name);
        added.insert(u"agentState"_s, static_cast<int>(Data::StateOnline));
        lines << Packet(Protocol::NotifyPlayerAdded, added).serialize();
    }
    lines << Packet(Protocol::NotifyGameOver, QJsonArray::fromStringList(joined)).serialize();

    // The bytes a game that ended leaves behind: every line with its ending, the game over last.
    QByteArray asEnded;
    for (const QByteArray &line : lines) {
        asEnded.append(line);
        asEnded.append('\n');
    }
    QVERIFY(asEnded.endsWith('\n'));

    // The same bytes in front of the last line: whole lines throughout, and none of them the game
    // over. This is the shape of a record whose writer stopped when the game did not.
    QByteArray gameOverLine = lines.constLast();
    gameOverLine.append('\n');
    QVERIFY(asEnded.endsWith(gameOverLine));
    const QByteArray asStopped = asEnded.left(asEnded.size() - gameOverLine.size());
    QVERIFY(asStopped.endsWith('\n'));

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    auto writeBytes = [](const QString &path, const QByteArray &bytes) {
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return false;
        return file.write(bytes) == static_cast<std::int64_t>(bytes.size());
    };
    const QString endedPath = dir.filePath(u"as-ended.txt"_s);
    const QString stoppedPath = dir.filePath(u"as-stopped.txt"_s);
    QVERIFY(writeBytes(endedPath, asEnded));
    QVERIFY(writeBytes(stoppedPath, asStopped));

    Client ended(ClientConfiguration {}, nullptr);
    bool endedWasTold = false;
    connect(ended.agent(), &Agent::gameOverNotified, &ended, [&endedWasTold](const QStringList &) { endedWasTold = true; });
    QVERIFY(ended.replay(endedPath));
    QVERIFY2(ended.replayEndsWithTheGameOver(), "a record whose last line is the game over was read as one that never reached it");
    // The verdict is in the record as a line and reaches the seat as it is replayed, which is what
    // the reading above is about: the game ended, and the players were told.
    QVERIFY2(endedWasTold, "the record that ends on the game over never told its players the game ended");

    // The same record minus its last line. Every packet it holds still parses and still replays,
    // and what comes out is the game up to where the file stopped -- with no verdict in it. This is
    // what the reading above is held against, in both directions: an answer that took a record
    // which parses for a whole game would call this one whole, and one that called no record whole
    // would fail above.
    Client stopped(ClientConfiguration {}, nullptr);
    bool stoppedWasTold = false;
    connect(stopped.agent(), &Agent::gameOverNotified, &stopped, [&stoppedWasTold](const QStringList &) { stoppedWasTold = true; });
    QVERIFY(stopped.replay(stoppedPath));
    QCOMPARE(stopped.room()->logicConfiguration().initialMaxHp(), recordedMaxHp);
    QCOMPARE(stopped.room()->playerNames().size(), joined.size());
    QVERIFY2(!stopped.replayEndsWithTheGameOver(), "a record that stops at the line before the game over was read as a whole game");
    QVERIFY2(!stoppedWasTold, "the record without its game over told its players the game ended anyway");
}

// The same reading where the writer was killed between the last packet and its ending: the bytes of
// the game over are in the file, but they never became a line, and a sealed read steps over bytes
// that never became one. So this is the record that stops before the verdict rather than the one
// that ends with it.
//
// The pair written here is the same bytes with and without that ending, so what the reading turns on
// is the ending rather than the presence of the packet: an answer keyed on the bytes alone would
// call both of them ended, and one keyed on "a record that is short of its ending is not ended"
// would call both of them unfinished.
void tst_QMdmmNetworking::client_readsACutRecordAsOneThatStopsEarly()
{
    constexpr int recordedMaxHp = 9;

    LogicConfiguration conf = LogicConfiguration::defaults();
    conf.setInitialMaxHp(recordedMaxHp);

    const QString joined = u"cut-a"_s;
    QJsonObject configuration;
    configuration.insert(u"logic"_s, QJsonObject(conf));
    configuration.insert(u"session"_s, QJsonObject(SessionConfiguration::defaults()));
    QJsonObject added;
    added.insert(u"playerName"_s, joined);
    added.insert(u"screenName"_s, joined);
    added.insert(u"agentState"_s, static_cast<int>(Data::StateOnline));

    QByteArray asCut;
    const QList<QByteArray> lines {Packet(Protocol::NotifyConfiguration, configuration).serialize(), Packet(Protocol::NotifyPlayerAdded, added).serialize(),
                                   Packet(Protocol::NotifyGameOver, QJsonArray::fromStringList({joined})).serialize()};
    for (const QByteArray &line : lines) {
        asCut.append(line);
        asCut.append('\n');
    }
    // Back off the ending of the last line: the packet is all there, its ending is what the writer
    // never got to write.
    asCut.chop(1);
    QVERIFY(!asCut.endsWith('\n'));

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    auto writeBytes = [](const QString &path, const QByteArray &bytes) {
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return false;
        return file.write(bytes) == static_cast<std::int64_t>(bytes.size());
    };

    const QString cutPath = dir.filePath(u"as-cut.txt"_s);
    const QString closedPath = dir.filePath(u"as-closed.txt"_s);
    QVERIFY(writeBytes(cutPath, asCut));
    QVERIFY(writeBytes(closedPath, asCut + '\n'));

    Client cut(ClientConfiguration {}, nullptr);
    QVERIFY(cut.replay(cutPath));
    QCOMPARE(cut.room()->logicConfiguration().initialMaxHp(), recordedMaxHp);
    QVERIFY2(!cut.replayEndsWithTheGameOver(), "a record cut inside its last line was read as a whole game");

    // The same bytes with the ending it was missing put back: that one packet is a line now, so the
    // record ends where the game did. This is the control the reading above is held against.
    Client closed(ClientConfiguration {}, nullptr);
    QVERIFY(closed.replay(closedPath));
    QVERIFY2(closed.replayEndsWithTheGameOver(), "a record whose last line became a line again was read as one that stops early");
}

// A record holds the requests the seat was asked while the game was played. Replaying one must not
// put those questions to whoever is watching: they were asked of a game that is over, and this side
// has no socket for an answer to leave on, so a page raised for one of them would sit there asking
// for a decision that can no longer be made. What a replay drives is the game's notifications.
//
// The spies sit on the signals a request reaches the operation side through: a replay that handed
// the lines over would raise one call per line.
void tst_QMdmmNetworking::client_replayDoesNotPutTheRecordedRequestsToTheWatcher()
{
    const QStringList joined {u"asked-a"_s, u"asked-b"_s};

    QJsonObject configuration;
    configuration.insert(u"logic"_s, QJsonObject(LogicConfiguration::defaults()));
    configuration.insert(u"session"_s, QJsonObject(SessionConfiguration::defaults()));

    QList<QByteArray> lines;
    lines << Packet(Protocol::NotifyConfiguration, configuration).serialize();
    for (const QString &name : joined) {
        QJsonObject added;
        added.insert(u"playerName"_s, name);
        added.insert(u"screenName"_s, name);
        added.insert(u"agentState"_s, static_cast<int>(Data::StateOnline));
        lines << Packet(Protocol::NotifyPlayerAdded, added).serialize();
    }

    // One of each request a client answers, as this seat was asked them while the game went on.
    QJsonObject rps;
    rps.insert(u"playerNames"_s, QJsonArray::fromStringList(joined));
    rps.insert(u"strivedOrder"_s, 1);
    lines << Packet(Protocol::TypeRequest, Protocol::RequestRockPaperScissors, rps).serialize();

    QJsonArray remainedOrders;
    remainedOrders.append(1);
    remainedOrders.append(2);
    QJsonObject order;
    order.insert(u"remainedOrders"_s, remainedOrders);
    order.insert(u"maximumOrder"_s, 2);
    order.insert(u"selectionNum"_s, 1);
    lines << Packet(Protocol::TypeRequest, Protocol::RequestActionOrder, order).serialize();

    lines << Packet(Protocol::TypeRequest, Protocol::RequestAction, QJsonValue(1)).serialize();
    lines << Packet(Protocol::TypeRequest, Protocol::RequestUpgrade, QJsonValue(1)).serialize();
    lines << Packet(Protocol::NotifyGameOver, QJsonArray::fromStringList(joined)).serialize();

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(u"asked.txt"_s);
    {
        QFile file(path);
        QVERIFY2(file.open(QIODevice::WriteOnly | QIODevice::Truncate), qPrintable(file.errorString()));
        for (const QByteArray &line : lines) {
            QVERIFY(file.write(line) == static_cast<std::int64_t>(line.size()));
            QVERIFY(file.write("\n") == 1);
        }
    }

    Client watcher(ClientConfiguration {}, nullptr);
    int rpsAsks = 0;
    int orderAsks = 0;
    int actionAsks = 0;
    int upgradeAsks = 0;
    bool verdictReached = false;
    connect(watcher.agent(), &Agent::rockPaperScissorsRequested, &watcher, [&rpsAsks](const QStringList &, int) { ++rpsAsks; });
    connect(watcher.agent(), &Agent::actionOrderRequested, &watcher, [&orderAsks](const QList<int> &, int, int) { ++orderAsks; });
    connect(watcher.agent(), &Agent::actionRequested, &watcher, [&actionAsks](int) { ++actionAsks; });
    connect(watcher.agent(), &Agent::upgradeRequested, &watcher, [&upgradeAsks](int) { ++upgradeAsks; });
    connect(watcher.agent(), &Agent::gameOverNotified, &watcher, [&verdictReached](const QStringList &) { verdictReached = true; });

    QVERIFY(watcher.replay(path));

    QCOMPARE(rpsAsks, 0);
    QCOMPARE(orderAsks, 0);
    QCOMPARE(actionAsks, 0);
    QCOMPARE(upgradeAsks, 0);

    // The rest of the record was fed all the same -- the seats are in the room and the verdict
    // reached it -- so the readings above are of the requests rather than of a replay that fed
    // nothing. A record passed over whole would leave the room as the client was made with it.
    QCOMPARE(watcher.room()->playerNames().size(), joined.size());
    QVERIFY2(verdictReached, "the record's verdict never reached the seat, so the requests were passed over by a replay that fed nothing");
}

// A record written before the configuration became a pair is one this client cannot replay: its
// configuration line holds the rules in the flat shape, and the parser that took that shape answers
// what it does not know from defaults. Fed through, the game would play to its end by rules nobody
// set -- and a replay has no socket to report a protocol error on, so nothing along the way would
// say so. The refusal belongs where the record is taken, which is also where a caller that shows the
// game learns that it has nothing to show (see QMdmmGameClient::openRecord).
//
// Each file below is written by hand: the flat shape is the one no writer produces any more, and
// the difference between them is the shape of the configuration alone. The pair-shaped one is the
// positive control -- a gate that turned every configuration down would pass the refusals as well.
void tst_QMdmmNetworking::client_refusesARecordWrittenBeforeTheConfigurationWasAPair()
{
    const QStringList seated {u"seated-a"_s, u"seated-b"_s};

    // Values the receiver does not start with, so the reading is of what the record carried rather
    // than of what the room held before it.
    LogicConfiguration conf = LogicConfiguration::defaults();
    conf.setInitialMaxHp(7);
    SessionConfiguration session = SessionConfiguration::defaults();
    session.setPlayerNumPerRoom(4);

    // The shape this receiver used to be handed: one object of rules, with nothing beside them.
    const QJsonObject flat = QJsonObject(conf);
    QJsonObject pair;
    pair.insert(u"logic"_s, QJsonObject(conf));
    pair.insert(u"session"_s, QJsonObject(session));

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    auto writeRecord = [&dir, &seated](const QString &name, const QJsonObject &configuration) {
        QList<QByteArray> lines;
        lines << Packet(Protocol::NotifyConfiguration, configuration).serialize();
        for (const QString &seatedName : seated) {
            QJsonObject added;
            added.insert(u"playerName"_s, seatedName);
            added.insert(u"screenName"_s, seatedName);
            added.insert(u"agentState"_s, static_cast<int>(Data::StateOnline));
            lines << Packet(Protocol::NotifyPlayerAdded, added).serialize();
        }
        lines << Packet(Protocol::NotifyGameOver, QJsonArray::fromStringList(seated)).serialize();

        const QString path = dir.filePath(name);
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return QString();
        for (const QByteArray &line : lines) {
            if (file.write(line) != static_cast<std::int64_t>(line.size()))
                return QString();
            if (file.write("\n") != 1)
                return QString();
        }
        return path;
    };

    const QString beforeThePair = writeRecord(u"before-the-pair.txt"_s, flat);
    const QString afterThePair = writeRecord(u"after-the-pair.txt"_s, pair);
    QVERIFY(!beforeThePair.isEmpty());
    QVERIFY(!afterThePair.isEmpty());

    const QRegularExpression flatShapeReported(
        u"ClientP::replay: line 1 of .* holds the rules in the flat shape, so the record was written before the configuration became a pair"_s);

    // The entry a window opens a record with, and the one that rebuilds a room whole. Each is
    // refused where the record is taken rather than partway through the game, and says which
    // line it stopped on and why.
    Client opened(ClientConfiguration {}, nullptr);
    QTest::ignoreMessage(QtWarningMsg, flatShapeReported);
    QVERIFY2(!opened.beginReplay(beforeThePair), "a record written before the pair was taken for a game to show");

    Client rebuilt(ClientConfiguration {}, nullptr);
    QTest::ignoreMessage(QtWarningMsg, flatShapeReported);
    QVERIFY2(!rebuilt.replay(beforeThePair), "a record written before the pair was replayed");

    // Nothing of it reached the room, the configuration line least of all: a replay that went on
    // without it would have played the record's game over, and one that took the flat payload would
    // have left rules in the room that the file never held.
    QVERIFY(rebuilt.room()->playerNames().isEmpty());
    QCOMPARE(rebuilt.room()->logicConfiguration().initialMaxHp(), LogicConfiguration::defaults().initialMaxHp());
    QVERIFY2(rebuilt.room()->logicConfiguration().initialMaxHp() != conf.initialMaxHp(), "the rules of the refused record reached the room");

    // The positive control: the same file with the configuration in the shape this client reads is
    // replayed whole, and both halves of the pair are in the room it built.
    Client played(ClientConfiguration {}, nullptr);
    QVERIFY(played.replay(afterThePair));
    QVERIFY(played.replayFinished());
    QCOMPARE(played.room()->playerNames().size(), seated.size());
    QCOMPARE(played.room()->logicConfiguration().initialMaxHp(), conf.initialMaxHp());
    QCOMPARE(played.room()->sessionConfiguration().playerNumPerRoom(), session.playerNumPerRoom());
}

// A game nobody finished: both players drop while the game is going, so the room ends without
// broadcasting a verdict and no record gains a line for it. What the files hold is what went over
// the wire, and the reading says so -- the record replays, and it does not hold a game that ended.
//
// Driven end to end rather than written by hand: what the reading above is held to is the shape a
// real abandoned game's record has, and this is where that shape comes from.
void tst_QMdmmNetworking::server_recordsAnAbandonedGameWhereItStopped()
{
    // The room fills as soon as both clients have signed in: a fraction of a second on a build tree,
    // and the bound is the one the round waits in this file carry.
    constexpr int filledWithinMs = 15000;
    // The abort is one socket close on each side and the server's teardown of the room: a fraction
    // of a second on a build tree. Ten times that is the bound: a runner publishes one line for
    // the whole suite and no per-case time, so the multiple of the local reading is what it rests on.
    constexpr int abandonedWithinMs = 15000;

    // The default rules, and a game that cannot end by itself within the case: neither player is
    // wired to answer anything, so the room sits waiting on the first round's rock-paper-scissors
    // from the moment it starts, and the round cannot run past the players' own departure.
    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16387);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(60);

    Server server(serverConf, LogicConfiguration::defaults());
    QVERIFY(server.listen());
    const auto statusCount = [&server](const QString &key) { return server.status().value(key).toInt(); };

    // The server's records, one per connection, in the records directory beside the client's own
    // half of the tree (that one is written into a subdirectory and so is not listed here).
    const QString directory = Client::recordsDirectory();
    QSet<QString> before;
    for (const QString &entry : QDir(directory).entryList(QDir::Files))
        before.insert(entry);

    const QString host = u"qmdmm://localhost:16387"_s;
    auto *p1 = new Client(ClientConfiguration(), &server);
    auto *p2 = new Client(ClientConfiguration(), &server);
    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QVERIFY(p2->connectToHost(host, Data::StateOnline));

    // The room fills, which is when the game starts. The drop has to come after that: a player who
    // leaves a room that has not started a game is a player the room removes rather than a seat it
    // keeps, and a room with no game in it leaves no record.
    QTRY_COMPARE_WITH_TIMEOUT(statusCount(u"games"_s), 1, filledWithinMs);

    // Both go. The last departure is what ends the room, and that path ends it silently (see
    // LogicRunnerP::agentDisconnected): nothing is broadcast, so no record gains a line.
    p1->disconnectFromHost();
    p2->disconnectFromHost();
    QTRY_COMPARE_WITH_TIMEOUT(statusCount(u"rooms"_s), 0, abandonedWithinMs);

    QSet<QString> after;
    for (const QString &entry : QDir(directory).entryList(QDir::Files))
        after.insert(entry);

    for (Client *player : {p1, p2}) {
        const QString view = QString::fromLatin1(QUrl::toPercentEncoding(player->objectName()));
        QString recordPath;
        for (const QString &name : after) {
            if (!before.contains(name) && name.contains(view))
                recordPath = directory + u'/' + name;
        }
        QVERIFY2(!recordPath.isEmpty(), "the abandoned game left no record of one of its views");

        // What the file holds, read the way anything outside this module reads a record: line by
        // line, every line holding a packet. The write side closed without putting anything of its
        // own in: an end that was never played cannot be written into the game it did not happen in.
        QFile file(recordPath);
        QVERIFY2(file.open(QIODevice::ReadOnly), qPrintable(u"%1: %2"_s.arg(recordPath, file.errorString())));
        const QByteArray contents = file.readAll();
        QVERIFY(contents.endsWith('\n'));
        QList<QByteArray> lines = contents.split('\n');
        lines.removeLast();
        QVERIFY(!lines.isEmpty());

        QString recordProblem;
        const QList<QMdmmNetworking::p::RecordLine> recordLines = recordLinesOf(lines, &recordProblem);
        QVERIFY2(recordProblem.isEmpty(), qPrintable(u"%1: %2"_s.arg(recordPath, recordProblem)));

        for (const QMdmmNetworking::p::RecordLine &recordLine : recordLines) {
            QString errorString;
            QVERIFY2(!Packet::fromJson(recordLine.packet).hasError(&errorString), qPrintable(u"%1: %2"_s.arg(recordPath, errorString)));
        }
        const Packet last = Packet::fromJson(recordLines.constLast().packet);
        QVERIFY2(!(last.type() == Protocol::TypeNotify && last.notifyId() == Protocol::NotifyGameOver),
                 qPrintable(u"%1 ends on the game over, but the game it records was never finished"_s.arg(recordPath)));

        Client replayed(ClientConfiguration {}, nullptr);
        QVERIFY(replayed.replay(recordPath));
        QVERIFY2(!replayed.replayEndsWithTheGameOver(), qPrintable(u"%1 was read as a whole game"_s.arg(recordPath)));
    }
}

// Every round a room plays begins with a round start notification to every seat: the opening
// kick-off in LogicRunner::addAgent() sends it, and so does the advance after the upgrade phase in
// LogicRunnerP::upgradeResult(). The client resets its room mirror on that notification
// (ClientP::notifyRoundStart() calls Room::prepareForRoundStart()), so a round that began without
// one would carry the previous round's hit points and upgrade points into the new one.
//
// The match below is two rounds long by construction: every seat holds one hit point, one blow
// kills, and the knife has room for two upgrades past its opening damage -- a kill earns the killer
// one point, which it spends on the knife, and after the second upgrade that seat has nothing left
// to improve, which is the game-over rule. Round starts are counted at each client's own socket,
// where the notifications arrive, and held against the rounds that were played, counted from the
// round over broadcasts those same seats receive. The two counts come from different notifications:
// a round that began without a round start leaves the starts one short of the rounds. The state of
// every seat is read off each client's room when the start notification arrives, and the field the
// match ends on is checked to have been reset rather than never having changed.
void tst_QMdmmNetworking::server_announcesARoundStartForEveryRound()
{
    // The whole two-round match runs inside this process and takes about 0.1-0.3 s here in full;
    // the full-round cases around this one give a single round 15 s. A runner publishes one line
    // for the whole suite and no per-case time -- in run 49817030020 that line reads 48.81 s
    // (windows-latest Release) to 60.76 s (macos-latest MinSizeRel) -- so the same bound covers
    // both rounds here and is an estimate, several times anything the local match costs.
    constexpr int matchFinishesWithinMs = 15000;

    struct SeatReadings
    {
        int roundStarts = 0;
        int roundStartsOnWire = 0;
        int roundsEnded = 0;
        int gamesEnded = 0;
        bool firstRoundEndedWithADeadSeat = false;
        bool firstRoundEndedWithAHeldPoint = false;
        QStringList complaints;
    };
    QHash<Client *, SeatReadings> readings;

    LogicConfiguration conf = LogicConfiguration::defaults();
    conf.setInitialMaxHp(1);
    conf.setMaximumMaxHp(1);
    conf.setInitialKnifeDamage(1);
    conf.setMaximumKnifeDamage(3);
    conf.setInitialHorseDamage(1);
    conf.setMaximumHorseDamage(1);
    conf.setPunishHpModifier(0); // no self-punish for slashing, so the killer survives its own round

    ServerConfiguration serverConf = ServerConfiguration::defaults();
    serverConf.setPlayerNumPerRoom(2);
    serverConf.setTcpPort(16400);
    serverConf.setLocalEnabled(false);
    serverConf.setWebsocketEnabled(false);
    serverConf.setRequestTimeout(60);

    Server server(serverConf, conf);
    QVERIFY(server.listen());

    const QString host = u"qmdmm://localhost:16400"_s;

    auto *p1 = new Client(ClientConfiguration(), &server);
    auto *p2 = new Client(ClientConfiguration(), &server);

    auto watchSeat = [&server, &readings](Client *player) {
        Agent *agent = player->agent();

        QObject::connect(agent, &Agent::roundStartNotified, &server, [&readings, player]() {
            SeatReadings &read = readings[player];
            ++read.roundStarts;

            const Room *room = player->room();
            if (room == nullptr) {
                read.complaints << u"round %1 started with no room to read"_s.arg(read.roundStarts);
                return;
            }
            const QStringList seats = room->playerNames();
            for (const QString &seatName : seats) {
                const Player *seat = room->player(seatName);
                if (seat->hp() != seat->maxHp())
                    read.complaints << u"round %1 started with %2 at %3 of %4 hit points"_s.arg(read.roundStarts).arg(seatName).arg(seat->hp()).arg(seat->maxHp());
                if (seat->upgradePoint() != 0)
                    read.complaints << u"round %1 started with %2 holding %3 upgrade points"_s.arg(read.roundStarts).arg(seatName).arg(seat->upgradePoint());
            }
        });

        QObject::connect(agent, &Agent::roundOverNotified, &server, [&readings, player]() {
            SeatReadings &read = readings[player];
            ++read.roundsEnded;

            const Room *room = player->room();
            if (read.roundsEnded == 1 && room != nullptr) {
                const QStringList seats = room->playerNames();
                for (const QString &seatName : seats) {
                    const Player *seat = room->player(seatName);
                    read.firstRoundEndedWithADeadSeat = read.firstRoundEndedWithADeadSeat || seat->dead();
                    read.firstRoundEndedWithAHeldPoint = read.firstRoundEndedWithAHeldPoint || seat->upgradePoint() > 0;
                }
            }
        });

        QObject::connect(agent, &Agent::gameOverNotified, &server, [&readings, player](const QStringList &) { ++readings[player].gamesEnded; });
    };

    auto watchSocket = [&server, &readings](Client *player) {
        Socket *socket = player->findChild<Socket *>();
        if (socket == nullptr)
            return socket;
        QObject::connect(socket, &Socket::packetReceived, &server, [&readings, player](const Packet &packet) {
            if (packet.type() == Protocol::TypeNotify && packet.notifyId() == Protocol::NotifyRoundStart)
                ++readings[player].roundStartsOnWire;
        });
        return socket;
    };

    // Each player answers everything it is asked except its action on its own, and the two picks
    // differ: the same pick on both sides is a tie, and a round of ties is a round that never gets
    // anywhere. The upgrade point goes into the knife, which is the only stat this match leaves
    // room in.
    auto wireAutoPlayer = [&server](Client *player, Data::RockPaperScissors pick) {
        Agent *agent = player->agent();
        QObject::connect(agent, &Agent::rockPaperScissorsRequested, &server, [agent, pick]() { agent->rockPaperScissors(pick); });
        QObject::connect(agent, &Agent::actionOrderRequested, &server, [agent](const QList<int> &remainedOrders, int, int selectionNum) {
            QList<int> order;
            for (int i = 0; i < selectionNum && i < remainedOrders.size(); ++i)
                order << remainedOrders.at(i);
            agent->actionOrder(order);
        });
        QObject::connect(agent, &Agent::upgradeRequested, &server, [player, agent](int remainingTimes) {
            QList<Data::UpgradeItem> items;
            Room *room = player->room();
            Player *me = room != nullptr ? room->player(player->objectName()) : nullptr;
            const int knifeLeft = me != nullptr ? me->upgradeKnifeRemainingTimes() : 0;
            for (int i = 0; i < remainingTimes && i < knifeLeft; ++i)
                items << Data::UpgradeKnife;
            agent->upgrade(items);
        });
    };

    watchSeat(p1);
    watchSeat(p2);
    wireAutoPlayer(p1, Data::Rock);
    wireAutoPlayer(p2, Data::Scissors);

    // The winner acts at every action time: buy a knife, walk to the village, walk to the other
    // seat's place, and slash it. Counting the requests rather than reading the room keeps the
    // sequence the same in the second round even when the client mirror was not reset -- a round
    // start that never arrived then shows up as a missing count rather than as a match that stalls.
    int actionsTaken = 0;
    QObject::connect(p1->agent(), &Agent::actionRequested, &server, [p1, p2, &actionsTaken](int) {
        switch (actionsTaken++ % 4) {
        case 0:
            p1->agent()->action(Data::BuyKnife, {}, 0);
            break;
        case 1:
            p1->agent()->action(Data::Move, {}, Data::Village);
            break;
        case 2:
            p1->agent()->action(Data::Move, {}, p1->room()->player(p2->objectName())->place());
            break;
        default:
            p1->agent()->action(Data::Slash, p2->objectName(), 0);
            break;
        }
    });
    QObject::connect(p2->agent(), &Agent::actionRequested, &server, [p2](int) { p2->agent()->action(Data::DoNothing, {}, 0); });

    QVERIFY(p1->connectToHost(host, Data::StateOnline));
    QVERIFY(watchSocket(p1) != nullptr);
    QVERIFY(p2->connectToHost(host, Data::StateOnline));
    QVERIFY(watchSocket(p2) != nullptr);

    QTRY_VERIFY2_WITH_TIMEOUT(
        readings[p1].gamesEnded == 1 && readings[p2].gamesEnded == 1,
        qPrintable(u"the match did not end: %1 saw %2 starts, %3 rounds over, %4 games over; %5 saw %6 starts, %7 rounds over, %8 games over"_s.arg(p1->objectName())
                       .arg(readings[p1].roundStarts)
                       .arg(readings[p1].roundsEnded)
                       .arg(readings[p1].gamesEnded)
                       .arg(p2->objectName())
                       .arg(readings[p2].roundStarts)
                       .arg(readings[p2].roundsEnded)
                       .arg(readings[p2].gamesEnded)),
        matchFinishesWithinMs);

    for (Client *player : {p1, p2}) {
        const SeatReadings &read = readings[player];
        const QString who = player->objectName();

        QVERIFY2(read.roundsEnded >= 2, qPrintable(u"%1 saw only %2 round over notifications before the game ended"_s.arg(who).arg(read.roundsEnded)));
        QCOMPARE(read.roundStarts, read.roundsEnded);
        QCOMPARE(read.roundStartsOnWire, read.roundsEnded);
        QVERIFY2(read.complaints.isEmpty(), qPrintable(read.complaints.join(u"; "_s)));

        // What makes the reset reading above a reading of a change rather than of a state that never
        // moved: the first round ended with a seat dead and a point held.
        QVERIFY2(read.firstRoundEndedWithADeadSeat, qPrintable(u"%1 did not see a dead seat at the end of the first round"_s.arg(who)));
        QVERIFY2(read.firstRoundEndedWithAHeldPoint, qPrintable(u"%1 did not see a held upgrade point at the end of the first round"_s.arg(who)));
    }
}

namespace {
RegisterTestObject<tst_QMdmmNetworking> _;
}
#include "tst_qmdmmnetworking.moc"
// NOLINTEND
