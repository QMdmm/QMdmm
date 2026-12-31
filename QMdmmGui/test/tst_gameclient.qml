// SPDX-License-Identifier: AGPL-3.0-or-later

import QtQuick 2.15
import QtTest 1.2

import QMdmm.Gui 1.0

// Smoke test for the QMdmmGameClient bridge: drives a local game through the
// exact entry point the QML UI uses (startLocalGame), verifies the room fills
// and the match reaches the playing state, then checks the human's request /
// reply round trip actually advances the match. This is the runtime verification
// the GUI previously lacked.
TestCase {
    id: testCase

    // What the bridge is given to report a failed connection, in milliseconds, before the first
    // line is read: the refusal is immediate, and the case as a whole reads 15.726 s on a
    // development tree, most of it the retry chain retriesGivenUpWithinMs covers. The runner
    // prints no per-case time, just the suite line, which read 49.82 to 296.91 s across the
    // cells of run 52302510270. Ten seconds is far above what the report costs.
    readonly property int connectionLossReportedWithinMs: 10000

    // What the match is given to stay quiet before this side takes it that it will not be asked to
    // act, in milliseconds of silence: every throw it asks of this side restarts the clock, so what
    // this bounds is the gap between two asks rather than the wait as a whole. A round costs a
    // runner seconds, so a bound on how long the wait has run cuts a match that is still asking and
    // then reports it as one that never asked -- the same reason
    // test_theActionOrdersOfferedAreAnswered bounds its own wait by silence.
    //
    // Five runs on a development tree reached the action ask in 103 to 410 ms, having answered one
    // to four throws, and no gap between two asks read above 105 ms. CI keeps no per-case time to
    // quote here -- its junit report stays in the build tree -- so no runner hands this wait a
    // reading of its own: the arm Release cell of run 43478855105 read twelve throws asked across
    // sixty seconds, about five seconds apiece, and fifteen seconds is three of those gaps. A cell
    // that runs it out reports the silence it saw, which is where a reading would come from.
    readonly property int firstActionSilenceMs: 15000
    property var game: null

    // What an event of a running local game is given to arrive, in milliseconds: the match
    // starting, a seat arriving, a throw asked, a chat line coming back, an action result
    // broadcast, the rules arriving. The cases using this bound read 0.678 to 3.619 s apiece on
    // a development tree. The runner prints no per-case time, just the suite line: the gui smoke
    // suite read 49.82 s (ubuntu-latest MinSizeRel) to 296.91 s (windows-latest Debug) across the
    // cells of run 52302510270. Fifteen seconds is several times the slowest local case here.
    readonly property int localGameEventWithinMs: 15000

    // How many matches one reply may take before this case calls its premise failed, rather than
    // the answer it got wrong. A match that has asked the throws throwAsksToWaitForAnOrder gives
    // it without offering a single order cannot offer one afterwards: the contest needs three
    // live seats, and once one dies the throw among the two that are left always leaves one
    // winner. Nothing about that match improves by waiting, so what repairs it is another match,
    // where the room is full again -- and this case has to tell that from an order that went
    // unanswered, which is a real failure. That many matches is the estimate: enough that one
    // spoiled match does not decide the case, small enough that a case whose matches are spoiled
    // still ends rather than hangs. A cell that restarts reports how many matches it took, which
    // is where a reading would come from -- CI keeps none of its own.
    readonly property int matchesToWaitForAnOrder: 3

    // What the bridge is given to reach "Disconnected" once its automatic reconnect chain has
    // run out, in milliseconds. The backoff alone adds up to fifteen and a half seconds and the
    // tries can take longer on a runner; the case reads 15.726 s on a development tree and the
    // gui smoke suite read 49.82 to 296.91 s across the cells of run 52302510270. Thirty seconds
    // is clear of the chain on either.
    readonly property int retriesGivenUpWithinMs: 30000

    // What one match is given to offer this side an order, in the match's own unit: how many
    // times it asked for a throw. A round is contested in about a third of the cases (see
    // test_theActionOrdersOfferedAreAnswered), so the first contest is a couple of rounds away --
    // six runs on a development tree settled two contests in 5, 6, 8, 9, 9 and 19 asks, and the
    // arm cell of run 41490034141 settled one in forty. A number of milliseconds cannot bound
    // that: a runner plays far fewer rounds in the same time, which is why the fifty seconds this
    // wait used to have ran out while the match was still going -- the case read 68.19 s on the
    // Windows Release cell of run 40559027778 and 91.49 s on the ubuntu Debug cell of run
    // 41340588818. Eighty asks is four times the worst local reading above and twice the
    // runner's forty.
    readonly property int throwAsksToWaitForAnOrder: 80

    // What a match that has stopped asking is given before the case calls it, in milliseconds of
    // silence: without this, a case whose match has stopped asking would spin until the suite's
    // own bound reported a timeout and named no case. It is a bound on silence and not on the
    // case, because a runner plays far fewer rounds in the same time and a bound on the case cuts
    // a match that is still going, then reports it as one that stopped -- the arm Release cell of
    // run 43478855105 read twelve throws asked inside the sixty seconds this used to allow, all
    // of them answered, with a second order offered and unanswered when the case gave up. Sixty
    // seconds of silence is clear of what it guards -- the slowest of those six runs above took
    // 3.3 s for a whole case -- and a match that keeps asking restarts the clock on every ask, so
    // this figure bounds one stretch of silence and nothing that adds up over a case.
    readonly property int watchdogDeadlineMs: 60000

    function cleanup() {
        if (game !== null) {
            game.disconnectAll();
            game.destroy();
        }
        game = null;
    }

    function init() {
        game = gameComponent.createObject(testCase);
        verify(game !== null, "GameClient should instantiate");
        // A fresh bridge knows nothing of the two programs a local game needs until it is told,
        // exactly as the product tells it at startup (from the paths the command line carries).
        // Here there is no command line, so the empty pair is handed over -- which is what makes
        // both programs be looked up next to this test.
        game.setProgramPaths("", "");
    }

    // The places the list offers for one kind of action, in order: what the view would let a player
    // pick, read back as the numbers the reply has to carry. The entries that name a place at all
    // are the ones that carry a number; the rest -- resting, buying, the actions that name another
    // player -- stand at the sentinel and are not places to go.
    function placesOffered(options, action) {
        var places = [];
        for (var i = 0; i < options.length; ++i) {
            if (options[i].action === action && options[i].place >= 0)
                places.push(options[i].place);
        }
        return places.sort(function (a, b) {
            return a - b;
        });
    }

    // Whether the strip has been told something containing `what`. A status is announced as it is
    // set and the strip keeps the last few, so a case that cares about one of them has to look at
    // what was said rather than at what happens to be showing when it looks -- and the message
    // itself is the bridge's own wording, so the case names the phrase it is about.
    function reported(spy, what) {
        for (var i = 0; i < spy.count; ++i) {
            if (spy.signalArguments[i][0].indexOf(what) >= 0)
                return true;
        }
        return false;
    }

    function test_aBareNameIsHandedOverAsALocalSocketName() {
        // The address reaches the client exactly as it was typed: which transport a string names
        // is the networking layer's call (the scheme whitelist), and a string with no scheme names
        // a local socket. The bridge must not write a scheme in on the way -- the name below read
        // as a TCP host is a hostname that does not exist, and the room would never fill.
        //
        // The name is the one a local game's server listens on (the configuration defaults), and
        // that server is left running in the other bridge for the length of this case, so there is
        // something at the other end of the name rather than only a failure to compare against.
        var host = createTemporaryObject(gameComponent, testCase, {
                                             playerCount: 2
                                         });
        // A bridge made here does not go through init(), so it is told the same way -- it has to
        // find the server program before it can start the game the joiner below connects to.
        host.setProgramPaths("", "");
        host.startLocalGame("Host");

        var joiner = createTemporaryObject(gameComponent, testCase, {});
        joiner.connectOnline("QMdmm", "Joiner");

        tryVerify(function () {
            return joiner.players.length >= 1;
        }, localGameEventWithinMs);
    }

    function test_aBotThatIsGoneIsReported() {
        // The other half of the watch: the seats a local game fills are held by bot processes, and
        // a seat whose bot is gone is never going to be taken. The bot program below is a real
        // program that starts and then leaves again -- the server program, whose command line a
        // bot's own "--host / --name" is not, so it exits on it. What is under test is the
        // bridge's watch rather than the program, so a stand-in that does not stay is enough.
        var said = createTemporaryObject(signalSpyComponent, testCase, {
                                             target: game,
                                             signalName: "statusMessageChanged"
                                         });
        game.setProgramPaths("", game.serverProgram);
        game.playerCount = 2;
        game.startLocalGame("Tester");

        // The human's own arrival is what says the server was found and the game came up, so that
        // the report below is about the bot rather than about a game that never started.
        tryVerify(function () {
            return game.players.length === 1;
        }, localGameEventWithinMs);
        tryVerify(function () {
            return reported(said, "bot stopped");
        }, localGameEventWithinMs);
    }

    function test_aBotThatPlayedItsMatchIsNotReportedAsGone() {
        // The other half of the same watch: a bot's run is one match, so a bot that leaves with
        // code 0 is a seat that played its game out and went home, and the strip has to stay quiet
        // about it -- otherwise every game that ends puts a failure on the screen of a game that
        // went exactly as it should. The program here is a stand-in that leaves with code 0 at
        // once, which is what a real bot does once its match is over with the match itself taken
        // out of the picture (see botstandin.cpp); test_aBotThatIsGoneIsReported is the same watch
        // on a seat that failed, and the two are told apart by this exit alone.
        var said = createTemporaryObject(signalSpyComponent, testCase, {
                                             target: game,
                                             signalName: "statusMessageChanged"
                                         });
        game.setProgramPaths("", standInBotProgram);
        game.playerCount = 2;
        game.startLocalGame("Tester");

        // The human's own arrival is what says the server was found and the game came up, so that
        // the silence below is about the bot rather than about a game that never started.
        tryVerify(function () {
            return game.players.length === 1;
        }, localGameEventWithinMs);
        // The stand-in leaves as soon as it is started, well before anyone else can arrive, so by
        // here it is long gone: the wait is what makes the silence an observation rather than a
        // snapshot taken before the exit could have been seen.
        wait(3000);
        compare(reported(said, "bot stopped"), false);
        // ...and it really did leave rather than fail to start: a stand-in that was not there
        // would be reported as a seat that cannot be filled, and the reading above would then be
        // green for the wrong reason.
        compare(reported(said, "Failed to start"), false);
        compare(game.players.length, 1);
    }

    function test_aHandedOverPlayerIsNotAskedForTheRequestsAfterIt() {
        // The other half of the hand-over: with the flag on, a request is given up as it arrives
        // and never reaches the view. The action request is the one to watch -- every living
        // player acts in every round, so there is always one to give up on -- and the marker that
        // it was answered is this player's own action coming back broadcast (the default reply
        // plays DoNothing), which cannot arrive before the server has asked for it.
        var actionAsked = createTemporaryObject(signalSpyComponent, testCase, {
                                                    target: game,
                                                    signalName: "requestAction"
                                                });
        var actions = createTemporaryObject(signalSpyComponent, testCase, {
                                                target: game,
                                                signalName: "actionResult"
                                            });
        var throwAsked = createTemporaryObject(signalSpyComponent, testCase, {
                                                   target: game,
                                                   signalName: "requestRockPaperScissors"
                                               });

        game.playerCount = 2;
        game.startLocalGame("Tester");
        tryCompare(game, "gameState", "playing", localGameEventWithinMs);

        // Hand over with the throw in flight, so the match is past the point where this side was
        // last asked for anything.
        tryCompare(throwAsked, "count", 1, localGameEventWithinMs);
        game.setManaged(true);

        tryVerify(function () {
            for (var i = 0; i < actions.count; ++i) {
                if (actions.signalArguments[i][0] === game.localName)
                    return true;
            }
            return false;
        }, localGameEventWithinMs);

        compare(actionAsked.count, 0);
    }

    function test_aLocalGameStartingUpIsNotReportedAsAnError() {
        // A local game points its client at the socket in the same breath as spawning the server,
        // so the first attempt is refused and the client retries on its own (see startLocalGame).
        // That refusal is part of coming up rather than a failure to act on: reported as an error,
        // it would sit on the strip as a red reason through a game that is running perfectly well,
        // and written to the log it would be the same false alarm in a place that keeps it longer.
        // The screen and the log are read here, because the bridge keeps them to one rule.
        var errors = createTemporaryObject(signalSpyComponent, testCase, {
                                               target: game,
                                               signalName: "errorOccurred"
                                           });

        game.playerCount = 2;
        logWatch.watch();
        game.startLocalGame("Tester");

        tryCompare(game, "gameState", "playing", localGameEventWithinMs);
        // The refused attempt lands long before the match starts, so by here it would have been
        // reported -- while the game the user is looking at is fine.
        compare(errors.count, 0);
        // The log keeps the same rule as the screen (see wireClient): the same refusal written there
        // would be the same false alarm in a place that keeps it longer. Nothing read that half
        // before; the fragment stops before the colon because the reason after it is the transport's
        // own and differs per platform.
        compare(logWatch.countContaining("the connection to the server was lost"), 0, "a local game coming up writes nothing about a lost connection");
        compare(game.players.length, 2);
    }

    function test_aLocalGameWithNoBotProgramLeavesTheSeatEmptyAndReportsIt() {
        // The bot program is wanted when a seat is filled, not when the game is asked for: a
        // bridge that was told about one which is not there still brings the game up, and the
        // seat it would have held stays empty. The two are asserted apart on purpose -- the seat
        // count is what says the bot is the program at all (a bridge that filled the seat on its
        // own would do so whatever the path says), and the report is what says the missing
        // program was noticed rather than silently swallowed.
        game.setProgramPaths("", "/nowhere/QMdmmBot6");
        game.playerCount = 2;
        game.startLocalGame("Tester");

        // The human's own arrival is what says the server program was found and the game came up.
        tryVerify(function () {
            return game.players.length === 1;
        }, localGameEventWithinMs);
        // ...and the seat stays empty the whole time a bot would have needed to take it: filling
        // the room is what a local game's bots do within half a second of being started, so the
        // wait is what makes "still empty" an observation rather than a snapshot taken early.
        wait(3000);
        compare(game.players.length, 1);
        verify(game.statusMessage.indexOf("bot") >= 0, game.statusMessage);
    }

    function test_aLocalGameWithNoServerProgramIsReportedAndNotStarted() {
        // A local game needs the server program, and a bridge that was told about one which is
        // not there has to say so rather than half start a game whose server never appears. The
        // bridge stays where it was, which is what makes this the report of a failure to start
        // rather than of a game that started. Nothing else here looks at the paths, so a bridge
        // that ignored them for this would start a game and be green.
        game.setProgramPaths("/nowhere/QMdmmServer6", "/nowhere/QMdmmBot6");
        game.startLocalGame("Tester");

        compare(game.gameState, "start");
        verify(game.statusMessage.length > 0, "the failure has to be reported");
    }

    function test_aPlayerLeavingARoomThatIsNotFullIsDroppedFromIt() {
        // A player who leaves has to come off the room mirror. Which way the server reads a
        // drop depends on the room: a seat in a full room is kept for a reconnect, and a room
        // with seats to spare drops the player. This is the second kind -- a local game asked
        // for more seats than one bridge fills, with its bot program not there, so the seats it
        // would have filled stay empty -- and the joiner below is a bridge of its own reaching
        // the same local socket. The seat count is what says the player is gone; the
        // announcement and the state map are what say it was taken off the mirror rather than
        // only recomputed.
        var host = createTemporaryObject(gameComponent, testCase, {
                                             playerCount: 3
                                         });
        host.setProgramPaths("", "/nowhere/QMdmmBot6");
        host.startLocalGame("Host");
        tryVerify(function () {
            return host.players.length === 1;
        }, localGameEventWithinMs);

        var removed = createTemporaryObject(signalSpyComponent, testCase, {
                                                target: host,
                                                signalName: "playerRemoved"
                                            });

        var joiner = createTemporaryObject(gameComponent, testCase, {});
        joiner.connectOnline("QMdmm", "Joiner");
        tryVerify(function () {
            return host.players.length === 2;
        }, localGameEventWithinMs);

        // Read before the joiner is taken down: what it was called is not known to it any more
        // once its own bridge has been reset.
        var joinerName = joiner.localName;
        joiner.disconnectAll();

        tryVerify(function () {
            return host.players.length === 1;
        }, localGameEventWithinMs);
        compare(removed.count, 1);
        compare(removed.signalArguments[0][0], joinerName);
        verify(host.agentStates[joinerName] === undefined, "the state of a player who left has to go with it");
    }

    function test_aRoomDoesNotOfferCitiesPastItsLastSeat() {
        // The other direction: a bridge set to start local games of six still joins rooms of other
        // sizes, and the cities it may move to are the ones in the room it is in. The cities past
        // the last seat would be entries naming a place that room does not have; the engine refuses
        // such a place on its own (Player::canMove() / canLetMove() ask the room for its cities),
        // and what this case holds is that the screen does not offer one either.
        game.playerCount = 6;
        game.connectOnline("QMdmmUnstartedServer", "Tester");
        verify(bridgeDriver.fillRoom(game, 2), "the bridge has a room to fill");
        compare(game.players.length, 2, "every seat is in the mirror");

        var options = game.getActionOptions();
        var cities = placesOffered(options, coreEnumValues.actionMove);
        compare(cities.length, 2, "one city per seat, and no others: " + JSON.stringify(options));
        for (var i = 0; i < cities.length; ++i)
            compare(cities[i], i + 1);

        // The moves that take a room-mate along are built from the same count, so no entry of any
        // kind may name a place past the last seat.
        for (var j = 0; j < options.length; ++j)
            verify(options[j].place <= 2, "no place past the room's last seat: " + JSON.stringify(options[j]));
    }

    function test_aServerThatIsGoneIsReported() {
        // A local game runs on a server process of its own, and the bridge has to know when that
        // process is gone: a game whose floor has walked out otherwise sits on screen looking like
        // a game waiting for other players (see startLocalGame). Nothing is staged for this -- a
        // local game's transports are fixed (ServerConfiguration::defaults), so the second game's
        // server finds the ports and the local socket already taken and gives up rather than
        // listen anywhere else, which is what a second local game on one machine really meets.
        var host = createTemporaryObject(gameComponent, testCase, {
                                             playerCount: 2
                                         });
        host.setProgramPaths("", "");
        host.startLocalGame("Host");
        tryCompare(host, "gameState", "playing", localGameEventWithinMs);

        var second = createTemporaryObject(gameComponent, testCase, {
                                               playerCount: 2
                                           });
        var said = createTemporaryObject(signalSpyComponent, testCase, {
                                             target: second,
                                             signalName: "statusMessageChanged"
                                         });
        second.setProgramPaths("", "");
        second.startLocalGame("Second");

        tryVerify(function () {
            return reported(said, "local server stopped");
        }, localGameEventWithinMs);
    }

    function test_aSpokenLineComesBackOnTheChatLog() {
        // Speaking goes to the room and comes back to everybody, this bridge included: the log
        // is built out of what the server says rather than out of what was typed here, which is
        // what makes this the round trip and not an echo of the local call. The line is
        // asserted by its content and by the name it was signed in under, so an entry built
        // from the wrong end of the call is caught as well.
        var said = createTemporaryObject(signalSpyComponent, testCase, {
                                             target: game,
                                             signalName: "chatLogChanged"
                                         });
        game.playerCount = 2;
        game.startLocalGame("Tester");
        tryCompare(game, "gameState", "playing", localGameEventWithinMs);

        var before = game.chatLog.length;
        game.speak("good luck");
        tryVerify(function () {
            return game.chatLog.length > before;
        }, localGameEventWithinMs);

        verify(said.count > 0, "the arriving line has to be announced");
        var line = game.chatLog[game.chatLog.length - 1];
        compare(line.content, "good luck");
        compare(line.name, game.localName);
        compare(line.screen, "Tester");

        // Nothing to say is not a line: the bridge drops an empty one rather than putting it on
        // the room, which is what keeps the log free of blank entries. The wait is what makes
        // this an observation -- a line that was coming would have landed well inside it, one
        // round trip being what this case has just measured.
        var lines = game.chatLog.length;
        game.speak("");
        wait(1000);
        compare(game.chatLog.length, lines);
    }

    function test_agentStatesFollowTheRoom() {
        // Every player's agent state is broadcast with the player list, and the bridge has to
        // keep the map the player cards read in step with it -- a bot has to read as a bot, not
        // as an anonymous online player. The values are what is waited for, not a change count:
        // startLocalGame() clears the mirror on the way in and announces that too, so a count
        // on its own would be satisfied before a single player is in. The count that is asserted
        // is per arrival, which is what makes the announcement itself on trial.
        var announced = createTemporaryObject(signalSpyComponent, testCase, {
                                                  target: game,
                                                  signalName: "agentStatesChanged"
                                              });

        game.playerCount = 3;
        game.startLocalGame("Tester");

        tryVerify(function () {
            return game.players.length === 3 && Object.keys(game.agentStates).length === 3;
        }, localGameEventWithinMs);

        compare(game.agentStates[game.localName], 0x10); // the human signs in as an online agent
        var names = Object.keys(game.agentStates);
        var bots = 0;
        for (var i = 0; i < names.length; ++i) {
            if (game.agentStates[names[i]] === 0x11) // online + bot
                ++bots;
        }
        compare(bots, 2);
        verify(announced.count >= game.players.length, "every arriving player has to be announced");

        // A state that changes later (the managed toggle, a drop, a reconnect) rides on the same
        // map through the client's state-change notification, but this case only watches the
        // states players arrive with -- a drop and a reconnect are the wire's to stage. The
        // notification half has its own case, test_theManagedFlagReachesTheMapWithTheReport
        // (the managed flag), so taking that connect out turns the suite red.
    }

    function test_anUpgradeRequestReachesTheScene() {
        // The request the server sends when a round leaves an upgrade point to spend: the bridge
        // hands it on for the scene, whose overlay is what the player then answers. Nothing in the
        // build ties the two together -- a wiring that stopped handing it on would compile, keep
        // every other case green, and simply never ask the player anything, so this case is where
        // that gap is closed.
        //
        // The bridge needs a client (and through it the agent) to be driven, not a server to talk
        // to: the name below has nothing at it and is refused at once on every platform, which
        // keeps the case off the retry chain's timing. The case about that chain says why a name
        // rather than a closed port.
        var asked = createTemporaryObject(signalSpyComponent, testCase, {
                                              target: game,
                                              signalName: "requestUpgrade"
                                          });
        game.connectOnline("QMdmmUnstartedServer", "Tester");

        verify(bridgeDriver.askForUpgradeChoices(game, 2), "a started bridge has an agent to ask");
        tryCompare(asked, "count", 1);
        compare(asked.signalArguments[0][0], 2, "the count of points left arrives as it was sent");
    }

    function test_botObjectNameDiffersFromScreenName() {
        // 1 human + 1 auto-replying bot. The bot's internal objectName (the
        // protocol-level player identity) must stay distinct from its display
        // screenName: addBot must not call setObjectName(name) -- doing so would
        // detach the self agent's key from the sign-in playerName (A4 forbids
        // renaming). This guards the Release builds where the Debug-only Q_ASSERT
        // in ClientP::connectSocket is compiled out.
        game.playerCount = 2;
        var added = createTemporaryObject(signalSpyComponent, testCase, {
                                              target: game,
                                              signalName: "playerAdded"
                                          });
        game.startLocalGame("Tester");
        tryCompare(game, "gameState", "playing", localGameEventWithinMs);

        var sawBot = false;
        for (var i = 0; i < added.count; ++i) {
            var args = added.signalArguments[i];
            var playerName = args[0];
            var screenName = args[1];
            if (screenName.indexOf("Bot") === 0) {
                sawBot = true;
                verify(playerName !== screenName, "bot objectName must differ from its display screenName");
            }
        }
        verify(sawBot, "expected to observe a bot player");

        game.disconnectAll();
    }

    function test_handingThePlayerOverAnswersTheRequestInFlight() {
        // A managed player answers nothing. Handing the player over is taken to cover the request
        // that is already in flight, not only the ones after it -- this is the half a gate on the
        // arriving requests alone would miss. The throw below is left unanswered on purpose, which
        // is what makes the progress the give-up's doing: requestTimeout is seconds-scale (20 s +
        // 60 s grace, see ServerConfiguration), far beyond the window here.
        var throwAsked = createTemporaryObject(signalSpyComponent, testCase, {
                                                   target: game,
                                                   signalName: "requestRockPaperScissors"
                                               });
        var throwResolved = createTemporaryObject(signalSpyComponent, testCase, {
                                                      target: game,
                                                      signalName: "rpsResult"
                                                  });

        game.playerCount = 2;
        game.startLocalGame("Tester");
        tryCompare(game, "gameState", "playing", localGameEventWithinMs);

        // The server asks this side for a throw, and gets no reply from it.
        tryCompare(throwAsked, "count", 1, localGameEventWithinMs);

        var before = throwResolved.count;
        game.setManaged(true);

        tryVerify(function () {
            return throwResolved.count > before;
        }, localGameEventWithinMs);
    }

    function test_localGameFillsRoomAndStarts() {
        // 1 human + 1 auto-replying bot -> room fills and the match starts.
        //
        // The take-down half is asserted here too: the programs a local game runs are stopped by
        // the bridge itself when the game is left, and a program the bridge is taking down is not
        // one that failed -- a game the user simply leaves must not put a "stopped" report on the
        // strip (see watchChildProcess).
        var said = createTemporaryObject(signalSpyComponent, testCase, {
                                             target: game,
                                             signalName: "statusMessageChanged"
                                         });

        game.playerCount = 2;
        game.startLocalGame("Tester");

        tryCompare(game, "gameState", "playing", localGameEventWithinMs);
        compare(game.players.length, 2);
        verify(game.isYou(game.localName));

        game.disconnectAll();
        compare(game.gameState, "start");
        compare(game.players.length, 0);
        compare(reported(said, "stopped"), false);
    }

    function test_logicConfigurationArrivesWithTheLocalGame() {
        // The rules are broadcast when the player joins the room, before the match starts, and
        // the bridge has to pass them on rather than only keep them in the room mirror: reading
        // the mirror is not the same as being told that they are there. Without the agent
        // notification the rules strip stays empty for the whole match.
        //
        // Wait for the values, not for a change count: startLocalGame() clears the mirror on the
        // way in and announces that too, so counting signals would pass before the rules are in.
        var rules = createTemporaryObject(signalSpyComponent, testCase, {
                                              target: game,
                                              signalName: "logicConfigurationChanged"
                                          });

        game.playerCount = 2;
        game.startLocalGame("Tester");

        tryVerify(function () {
            return game.logicConfiguration.initialMaxHp === 10;
        }, localGameEventWithinMs);

        // A local game runs on LogicConfiguration::defaults().
        compare(game.logicConfiguration.maximumMaxHp, 20);
        compare(game.logicConfiguration.enableLetMove, true);
        compare(game.logicConfiguration.canBuyOnlyInInitialCity, false);
        verify(rules.count > 0, "the rules arriving has to be announced");
    }

    function test_replyDrivesTheMatch() {
        var rps = createTemporaryObject(signalSpyComponent, testCase, {
                                            target: game,
                                            signalName: "requestRockPaperScissors"
                                        });
        var rpsResult = createTemporaryObject(signalSpyComponent, testCase, {
                                                  target: game,
                                                  signalName: "rpsResult"
                                              });

        game.playerCount = 2;
        game.startLocalGame("Tester");
        tryCompare(game, "gameState", "playing", localGameEventWithinMs);

        // The server asks the human for a rock-paper-scissors pick.
        tryCompare(rps, "count", 1, localGameEventWithinMs);

        // The auto-replying bot answers its own RPS request, so the human's reply
        // below completes the round and produces an rpsResult broadcast. Require the
        // human's reply to yield *at least one more* result rather than an exact
        // count -- an exact count depends on how the match advances, which is
        // fragile: under the old 80 ms request-timeout default the auto-advancing
        // match kept settling and the count reached 194.
        //
        // Note: this test intentionally does NOT rely on the request-timeout
        // fallback. requestTimeout is now seconds-scale (20 s + 60 s grace, see
        // ServerConfiguration), far longer than the 15 s window below, so a human
        // that stops replying leaves the match waiting; the bot's auto-reply is
        // the only thing driving progress.
        var before = rpsResult.count;
        game.replyRps(0); // rock

        tryVerify(function () {
            return rpsResult.count > before;
        }, localGameEventWithinMs);
    }

    function test_theActionOrdersOfferedAreAnswered() {
        // The action orders are contested when the throw leaves more than one player with the
        // right to act, and the negotiation then asks each of them which order it wants -- this
        // bridge being one of the askers. Both ways of answering are exercised, because they
        // are told apart by what goes on the wire (a named order, and a zero per selection that
        // gives the whole negotiation up) and each has to leave the negotiation resolved for
        // the round to go on.
        //
        // A room of three is what makes the negotiation contested at all: with two the throw
        // always leaves one winner, who takes every order without being asked. That is also why
        // one match cannot be relied on for both replies -- once a seat dies, the throw among the
        // two that are left always leaves one winner, so the match may never offer a second
        // contest. Run 41490034141 (ubuntu-26.04-arm, MinSizeRel) read forty throws asked and one
        // order offered for exactly that reason. Each reply therefore gets a match of its own,
        // with another behind it if the first loses a seat before the contest is offered (see
        // matchesToWaitForAnOrder) -- each of them starting with the room full: the first names an
        // order, the second gives the whole negotiation up.
        //
        // The negotiation can ask more than once, too: an order two players name is settled by a
        // throw of its own, and a throw that comes out level asks both of them again. Every ask is
        // therefore answered, not only the first -- one left unanswered holds its round open for
        // the rest of the match, which reads as a case that ran out of time rather than one that
        // stopped answering.
        var orderAsked = createTemporaryObject(signalSpyComponent, testCase, {
                                                   target: game,
                                                   signalName: "requestActionOrder"
                                               });
        var resolved = createTemporaryObject(signalSpyComponent, testCase, {
                                                 target: game,
                                                 signalName: "actionOrderResult"
                                             });
        var actionAsked = createTemporaryObject(signalSpyComponent, testCase, {
                                                    target: game,
                                                    signalName: "requestAction"
                                                });
        var throwAsked = createTemporaryObject(signalSpyComponent, testCase, {
                                                   target: game,
                                                   signalName: "requestRockPaperScissors"
                                               });

        var answeredThrows = 0;
        var answeredActions = 0;
        for (var match = 0; match < 2; ++match) {
            var giveItUp = match === 1;
            var replyName = giveItUp ? "the give-up" : "a named order";

            // One reply may take more than one match: a match whose seats do not stay alive never
            // offers a contest at all, which leaves the question this case asks unanswered rather
            // than answered wrongly. See matchesToWaitForAnOrder for what repairs that.
            var settled = false;
            var played = 0;
            var reading = "";
            while (!settled && played < matchesToWaitForAnOrder) {
                ++played;
                game.playerCount = 3;
                game.startLocalGame("Tester");
                tryCompare(game, "gameState", "playing", localGameEventWithinMs);

                var throwsBefore = throwAsked.count;
                var offersBefore = orderAsked.count;
                var answeredOffers = 0;
                var taken = false;
                var settleFrom = 0;
                var wentSilent = false;
                var startedAt = Date.now();
                var lastAskAt = startedAt;
                var asksSeen = throwAsked.count + actionAsked.count + orderAsked.count;
                while (!settled) {
                    if (throwAsked.count - throwsBefore >= throwAsksToWaitForAnOrder)
                        break;
                    if (Date.now() - lastAskAt >= watchdogDeadlineMs) {
                        wentSilent = true;
                        break;
                    }
                    if (game.gameState !== "playing")
                        break;
                    // Anything the match asks of this side is the match going on, and it is what
                    // the bound above gives it time to do: a round costs a runner seconds, so a
                    // bound on how long the case has run is not the same as a bound on silence.
                    var asks = throwAsked.count + actionAsked.count + orderAsked.count;
                    if (asks > asksSeen) {
                        asksSeen = asks;
                        lastAskAt = Date.now();
                    }
                    if (throwAsked.count > answeredThrows) {
                        answeredThrows = throwAsked.count;
                        game.replyRps(0);
                    }
                    if (actionAsked.count > answeredActions) {
                        answeredActions = actionAsked.count;
                        game.replyAction(0, "", -1);
                    }
                    if (orderAsked.count > offersBefore + answeredOffers) {
                        var offer = theOrderStillOwedAnAnswer(orderAsked, offersBefore, answeredOffers);
                        if (!taken) {
                            taken = true;
                            verify(offer[0].length >= 1, "there has to be an order to pick from: " + JSON.stringify(offer));
                            verify(offer[1] >= 1, "the range the orders come from has to be told: " + JSON.stringify(offer));
                            verify(offer[2] >= 1, "at least one selection is asked of this player: " + JSON.stringify(offer));

                            settleFrom = resolved.count;
                        }
                        ++answeredOffers;
                        if (giveItUp)
                            game.yieldActionOrder(offer[2]);
                        else
                            game.replyActionOrder([offer[0][0]]);
                    }
                    if (taken && resolved.count > settleFrom)
                        settled = true;
                    wait(100);
                }
                // The counts go into the message: a run that runs out of asks, out of the deadline
                // or out of match has a different repair, and only these numbers tell them apart.
                // The silence is counted too, the deadline above being a bound on it.
                var waited = Date.now() - startedAt;
                var offersThisMatch = orderAsked.count - offersBefore;
                reading = replyName + " over " + waited + " ms, " + (throwAsked.count - throwsBefore) + " throws asked, " + offersThisMatch + " orders offered (" + answeredOffers
                        + " answered), " + (Date.now() - lastAskAt) + " ms since the last ask";
                game.disconnectAll();
                // A match that never offered an order did not put the question this case asks, so
                // what it leaves behind is a premise that did not hold rather than an answer to
                // judge: the room did not stay full, and another match starts with every seat
                // alive again. Silence is not that -- a match that stopped asking is about the
                // program, and another match does not repair it.
                if (settled || wentSilent || offersThisMatch > 0)
                    break;
            }
            var restarted = played > 1 ? " (" + played + " matches were played, none of them offering an order)" : "";
            verify(settled, reading + " has to leave the orders confirmed" + restarted);
            game.disconnectAll();
        }
    }

    function test_theActionsOfferedAreBuiltFromTheLiveRoom() {
        // The action list is not a constant: it is what this room offers this player right now,
        // so an action it may not take is not on it -- the room's own answers are what the list
        // is made of. What it holds therefore depends on where this player stands and what it
        // carries when the match asks it (a room-mate can have moved it), so the case pins the
        // shape of every entry and the reply that carries one back rather than a list written
        // down here. Reading it at the first action of the match is what keeps the reply below
        // the only thing that can have produced the broadcast waited for: a player who says
        // nothing rests, and resting is not what the pick is.
        var asked = createTemporaryObject(signalSpyComponent, testCase, {
                                              target: game,
                                              signalName: "requestAction"
                                          });
        var throwAsked = createTemporaryObject(signalSpyComponent, testCase, {
                                                   target: game,
                                                   signalName: "requestRockPaperScissors"
                                               });
        game.playerCount = 2;
        game.startLocalGame("Tester");
        tryCompare(game, "gameState", "playing", localGameEventWithinMs);
        // The match waits for this side's throw before anybody is asked to act, and a round of
        // throws that comes out level is thrown again -- so every throw asked of this side is
        // answered, not only the first, until the match asks for the action itself. Each of those
        // throws is also what gives this wait its time: the clock restarts on every ask, so what
        // is bounded below is silence, not the length of this loop.
        var answered = 0;
        var askBeganAt = Date.now();
        var lastAskAt = askBeganAt;
        while (asked.count === 0 && Date.now() - lastAskAt < firstActionSilenceMs) {
            if (throwAsked.count > answered) {
                answered = throwAsked.count;
                lastAskAt = Date.now();
                game.replyRps(0);
            }
            wait(100);
        }
        // The message carries the silence, which is what the bound above measures: a cell that
        // runs it out hands back the number right here, where the failure quotes it.
        var waited = Date.now() - askBeganAt;
        var reading = answered + " throws answered over " + waited + " ms, " + (Date.now() - lastAskAt) + " ms since the last ask";
        verify(asked.count >= 1, "the match has to ask this side to act: " + reading);

        var options = game.getActionOptions();
        verify(options.length >= 2, "the room has to offer more than one thing to do: " + JSON.stringify(options));

        // Every entry describes an action completely: the kind, the label the view shows, and
        // what the reply has to carry back for it. All of them are checked, the list being what
        // the view renders.
        for (var i = 0; i < options.length; ++i) {
            verify(options[i].label.length > 0, JSON.stringify(options[i]));
            verify(typeof options[i].target === "string", JSON.stringify(options[i]));
            verify(typeof options[i].place === "number", JSON.stringify(options[i]));
        }

        // Resting is one of them while this player is alive, and it is the entry whose
        // description is fixed: the kind that takes no target, and the place sentinel that says
        // so. It comes first, which is what leaves the pick below an action of another kind.
        compare(options[0].action, 0);
        compare(options[0].label, "Do nothing / rest");
        compare(options[0].target, "");
        compare(options[0].place, -1);

        var pick = options[options.length - 1];
        verify(pick.action !== 0, "the last entry is an action other than resting: " + JSON.stringify(options));

        var performed = createTemporaryObject(signalSpyComponent, testCase, {
                                                  target: game,
                                                  signalName: "actionResult"
                                              });
        game.replyAction(pick.action, pick.target, pick.place);

        tryVerify(function () {
            for (var i = 0; i < performed.count; ++i) {
                if (performed.signalArguments[i][0] === game.localName && performed.signalArguments[i][1] === pick.action)
                    return true;
            }
            return false;
        }, localGameEventWithinMs);
    }

    function test_theBridgesOwnStateEnumIsRegistered() {
        // The bridge's state enum is only reachable by name because gameclient.h registers it
        // (Q_ENUM) -- and that registration is what a reader of the meta object gets, whether the
        // reader is QML naming a state or anything else asking the enum for its members. What
        // reads those members is the C++ side (the gameStateNames context property
        // tst_qmdmmgui.cpp sets), and a registration that went away would make that reading
        // come out empty -- the comparison below would then fail on it. The names are read
        // there rather than spelled out here; doing that would be the same mistake the fixture
        // warns about for the core enums.
        compare(gameStateNames.length, 4, "the bridge's state enum should have four states");
        compare(gameStateNames[0], "Start");
        compare(gameStateNames[1], "Lobby");
        compare(gameStateNames[2], "Playing");
        compare(gameStateNames[3], "GameOver");
    }

    function test_theChatLogKeepsItsLastLines() {
        // The chat log the chat page shows is bounded the way the match log is: a long match must
        // not grow it without end, and what stays is the newest talk -- the oldest line goes
        // first, and the log keeps taking lines after the bound is reached.
        game.playerCount = 2;
        game.startLocalGame("Tester");
        tryCompare(game, "gameState", "playing", localGameEventWithinMs);

        for (var i = 0; i < 205; ++i)
            game.speak("line " + i);

        tryVerify(function () {
            var log = game.chatLog;
            return log.length > 0 && log[log.length - 1].content === "line 204";
        }, localGameEventWithinMs);
        compare(game.chatLog.length, 200);
        compare(game.chatLog[0].content, "line 5");
    }

    function test_theCitiesOfferedAreTheSeatsTheRoomFills() {
        // Which cities the list offers is a question about the room, and the room is the mirror
        // this side holds. The count a bridge hands a local server says how many players that
        // server is to start with, and a bridge that joined a room passed it to nobody -- it is
        // left where a fresh bridge keeps it, below the size of the room filled here, so a list
        // built from it would stop at that count and never name the last cities.
        game.connectOnline("QMdmmUnstartedServer", "Tester");
        verify(bridgeDriver.fillRoom(game, 5), "the bridge has a room to fill");
        compare(game.players.length, 5, "every seat is in the mirror");
        compare(game.playerCount, 3, "the size of a local game is not the size of this room");

        var options = game.getActionOptions();
        var cities = placesOffered(options, coreEnumValues.actionMove);
        compare(cities.length, 5, "one city per seat, and no others: " + JSON.stringify(options));
        for (var i = 0; i < cities.length; ++i)
            compare(cities[i], i + 1);
    }

    function test_theConnectionStateFollowsTheConnection() {
        // The state page shows one current value, and the bridge is where it comes from. A fresh
        // bridge is connected to nothing; a local game starts out trying to reach its server and
        // only reads connected once the handshake is through -- not when the bridge moved the game
        // to the lobby, which it does before any of that has begun. A connection dropped from
        // under the bridge puts it back to connecting while the client retries, and the client
        // signing in again brings it back to connected; leaving the game leaves it disconnected.
        compare(game.connectionState, "disconnected", "a fresh bridge is connected to nothing");

        game.playerCount = 2;
        game.startLocalGame("Tester");
        compare(game.connectionState, "connecting", "a local game starts out reaching for its server");
        tryCompare(game, "connectionState", "connected", localGameEventWithinMs);

        verify(bridgeDriver.dropTheConnection(game), "the bridge should hold a connection to drop");
        tryCompare(game, "connectionState", "connecting", connectionLossReportedWithinMs);
        tryCompare(game, "connectionState", "connected", localGameEventWithinMs);

        game.disconnectAll();
        compare(game.connectionState, "disconnected", "leaving the game leaves nothing connected");
    }

    function test_theEndOfTheMatchReachesTheScene() {
        // The end of a match has two readers and both are here: the state, which is what takes the
        // game's own overlays down, and the signal, which carries the winners to the scene's own
        // closing notice. A bridge that kept one and dropped the other would leave a finished game
        // on screen looking like a live one, or the winners unannounced, and neither shows up in
        // any case that stops at a room filling up.
        var over = createTemporaryObject(signalSpyComponent, testCase, {
                                             target: game,
                                             signalName: "gameOver"
                                         });
        game.connectOnline("QMdmmUnstartedServer", "Tester");

        verify(bridgeDriver.endTheMatch(game, ["Alice", "Bob"]), "a started bridge has an agent to raise it on");
        tryCompare(game, "gameState", "gameover");
        tryCompare(over, "count", 1);
        compare(over.signalArguments[0][0].length, 2, "both winners are named");
        compare(over.signalArguments[0][0][1], "Bob");
    }

    function test_theLocalGameProgramsAreLookedUpNextToThisOne() {
        // A path given on the command line is taken as it is, whether or not anything is at it:
        // a path that leads nowhere is the business of whoever starts the program, not of the
        // lookup.
        game.setProgramPaths("/nowhere/QMdmmServer6", "/nowhere/QMdmmBot6");
        compare(game.serverProgram, "/nowhere/QMdmmServer6");
        compare(game.botProgram, "/nowhere/QMdmmBot6");

        // With neither path given, both are looked for next to this program -- which is where
        // the build tree keeps them, next to this test. The name that comes back is the one
        // the platform resolves, not the one written in the source: the lookup hands each name
        // to QStandardPaths with the platform's own suffix list (gameclient.cpp), so on Windows
        // the two are .exe files and the reading below has to expect the suffix the platform
        // adds rather than the bare name. Asking for the suffix here is what keeps this a case
        // about the name and the directory, and not about the platform's file naming.
        var suffix = Qt.platform.os === "windows" ? ".exe" : "";
        game.setProgramPaths("", "");
        verify(game.serverProgram.endsWith("/QMdmmServer6" + suffix), game.serverProgram);
        verify(game.botProgram.endsWith("/QMdmmBot6" + suffix), game.botProgram);
    }

    function test_theLocalGameRunsOnTheServerDefaultSocketName() {
        // A local game is two ends that have to name the same socket, and neither end is told
        // what the other one picked: the bridge starts a server without a name, so that server
        // listens on its configuration default, and the bridge then names that same name to its
        // own client and to every bot it starts. The two are written down in two places, and a
        // game the two do not agree on does not come apart loudly: the server sits on one socket,
        // the clients reach another, and the screen says it is waiting for players -- which is
        // what it says while a game fills up anyway. So the two are compared here, where the
        // reason can be said.
        //
        // Both readings are the C++ side's own (the context properties tst_qmdmmgui.cpp sets):
        // one is what the bridge hands out, the other what the server's defaults carry, and this
        // comparison is the only place the two meet.
        compare(bridgeSocketName, serverDefaultSocketName, "the socket a local game runs on has to be the one its server listens on");
    }

    function test_theManagedFlagReachesTheMapWithTheReport() {
        // The client's own agent is a mirror of the server's state like any other: setManaged only
        // declares the flag, and the map the player cards read follows the server's report, so the
        // flip reaches the map when the report comes back -- there is a round trip in between,
        // which is what the waits below are for. The server owns the state: a value it settles
        // differently would overwrite this just the same.
        game.playerCount = 2;
        game.startLocalGame("Tester");
        tryVerify(function () {
            return game.agentStates[game.localName] === 0x10;
        }, localGameEventWithinMs);

        game.setManaged(true);
        tryVerify(function () {
            return game.agentStates[game.localName] === 0x18;
        }, localGameEventWithinMs, "the flip is on the map once the server reports it");

        game.setManaged(false);
        tryVerify(function () {
            return game.agentStates[game.localName] === 0x10;
        }, localGameEventWithinMs, "and off it the same way");

        game.disconnectAll();
    }

    function test_theNoticeThatTheRetriesRanOutReachesTheBridge() {
        // A connection that cannot be made is not given up on at once: the client retries on a
        // backoff (half a second, then doubling, five attempts) and only then says that it has
        // stopped. That last word is what the user waits for when the first one is not enough
        // to act on, and it travels the bridge's give-up channel rather than the transport's --
        // without it the strip keeps saying "Connecting to server..." for good. What is below is
        // a local socket name that was never created, rather than a closed TCP port: how long a
        // refused connect takes is the platform's business (seconds per attempt on a Windows
        // runner, which stretches the chain's six attempts far past the fifteen-odd seconds the
        // backoff alone adds up to and past any window worth waiting), while a name with nothing
        // at it is refused at once everywhere. This case is about the retries and the notice,
        // not about that. The line that arrives first is asserted apart from the give-up notice,
        // the loss and the give-up coming through different channels: a looser reading would be
        // satisfied by either.
        var errors = createTemporaryObject(signalSpyComponent, testCase, {
                                               target: game,
                                               signalName: "errorOccurred"
                                           });
        logWatch.watch();
        game.connectOnline("QMdmmUnstartedServer", "Tester");
        compare(game.connectionState, "connecting", "the bridge is reaching for the server while the client retries");

        tryVerify(function () {
            return errors.count > 0;
        }, connectionLossReportedWithinMs);
        compare(errors.signalArguments[0][0], "The server could not be reached, or the connection to it was lost", "the bridge's own line for the loss comes first");
        // The screen's half of the loss is asserted above; this is the log's half, and it doubles as
        // the control for the case where a local game comes up -- a watch that caught nothing would
        // leave the zero there saying nothing about the line.
        verify(logWatch.countContaining("the connection to the server was lost") >= 1, "the loss is written to the log as well");

        tryVerify(function () {
            return game.statusMessage === "Disconnected";
        }, retriesGivenUpWithinMs);
        compare(game.connectionState, "disconnected", "a connection the retries have abandoned is disconnected");
        compare(errors.signalArguments[errors.count - 1][0], "The connection to the server could not be restored");
    }

    function test_theOrderStillOwedAnAnswerIsTheEarliestOneWaiting() {
        // A case that runs a whole match cannot bring two asks about on demand: the negotiation
        // asks again only after a level throw, so when a second ask arrives is the match's own
        // call. Which recorded ask the loop reads is the whole of the question, though, so this
        // pins that read against a list written here -- three asks recorded, then none of them
        // answered, one, and two, with the ask taken being the earliest still waiting each time.
        // A loop that read the newest recorded ask would take the third one twice and leave the
        // first standing.
        var threeAsks = {
            signalArguments: [["first"], ["second"], ["third"]]
        };
        compare(theOrderStillOwedAnAnswer(threeAsks, 0, 0)[0], "first");
        compare(theOrderStillOwedAnAnswer(threeAsks, 0, 1)[0], "second");
        compare(theOrderStillOwedAnAnswer(threeAsks, 0, 2)[0], "third");
        // With one ask waiting the two readings name the same ask, which is why a match that is
        // asked once per round never showed the difference.
        compare(theOrderStillOwedAnAnswer(threeAsks, 2, 0)[0], "third");
    }

    function test_theUpgradeChoiceGoesBackToTheAgent() {
        // The reply the overlay's selection is sent with, and the one reply that is not a single
        // pick: the numbers the scene holds are turned into upgrade items here. The case sends a
        // selection that is not the empty list a managed player's default is, so an empty reading
        // means the choices never left the bridge.
        game.connectOnline("QMdmmUnstartedServer", "Tester");

        var given = bridgeDriver.replyToUpgradeChoices(game, [0, 2]);
        compare(given.length, 2, "both choices reach the agent");
        compare(given[0], 0);
        compare(given[1], 2);
    }

    function test_theUpgradesOfferedAreBuiltFromTheLiveRoom() {
        // The upgrade list, like the action list, is what this room offers this player right
        // now: the three tracks are offered while there is room left on them, and the room says
        // how much room there is (the damage starts below its maximum and the maximum HP above
        // its own). Nothing has to have been earned for the list to be built -- the point to
        // spend is a separate question, asked when the offer arrives.
        game.playerCount = 2;
        game.startLocalGame("Tester");
        tryCompare(game, "gameState", "playing", localGameEventWithinMs);

        var options = game.getUpgradeOptions();
        var labels = options.map(function (o) {
            return o.label;
        });
        compare(options.length, 3);
        compare(labels[0], "Upgrade knife damage");
        compare(labels[1], "Upgrade horse damage");
        compare(labels[2], "Upgrade max HP");
        compare(options[0].item, 0);
        compare(options[1].item, 1);
        compare(options[2].item, 2);

        // What each item still has to give is read off the same room, and the item the page's
        // default spends on first is the maximum HP: the case holds the reading to the room's own
        // numbers and the flag to the number the core gives that item.
        compare(options[0].remaining, game.logicConfiguration.maximumKnifeDamage - game.logicConfiguration.initialKnifeDamage);
        compare(options[1].remaining, game.logicConfiguration.maximumHorseDamage - game.logicConfiguration.initialHorseDamage);
        compare(options[2].remaining, game.logicConfiguration.maximumMaxHp - game.logicConfiguration.initialMaxHp);
        compare(options[0].preferred, false);
        compare(options[1].preferred, false);
        compare(options[2].preferred, true);
    }

    // The ask this side still owes an answer to, taken from what the negotiation has recorded so
    // far: the earliest ask it has not answered yet. More than one can be waiting when the case
    // that runs a match comes round -- a level throw makes the negotiation ask again -- and the
    // newest recorded ask is the same thing only while one is waiting. Answering the newest one
    // twice leaves the earliest one standing, and an ask left standing holds its round open for
    // the rest of the match, which reads as a case that ran out of time rather than one that
    // stopped answering. `asked` is what that case reads: anything carrying the recorded arguments.
    function theOrderStillOwedAnAnswer(asked, offersBefore, answeredOffers) {
        return asked.signalArguments[offersBefore + answeredOffers];
    }

    name: "GameClient"

    Component {
        id: gameComponent

        GameClient {
        }
    }

    Component {
        id: signalSpyComponent

        SignalSpy {
        }
    }
}
