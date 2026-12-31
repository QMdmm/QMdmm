// SPDX-License-Identifier: AGPL-3.0-or-later

import QtQuick 2.15
import QtTest 1.2

// Smoke test for the match log GameScene builds out of the operation-result
// signals: the rock-paper-scissors picks, the action order, the actions and the
// upgrades of *every* player have to show up there, not only the ones the local
// player makes. That is the gap this guards -- the request handlers only ever
// cover your own turn. The match / round start markers are guarded here too:
// they carry no operation data, so nothing else would put them on screen. The
// request overlays are guarded the same way: a request carries more than the
// choices it asks for (what the throw is for and who is in it, the range the
// orders come from, which turn is being acted on) and none of that is visible
// unless the overlay says it. The rules strip is guarded here for the same
// reason: the logic configuration is broadcast once and nothing else on screen
// would show what the match is played under. The agent-state chain is guarded
// here end to end: the scene is what picks each player's entry out of the
// broadcast map, the card that renders it is guarded in tst_playercard, and the
// case that plays a local game through the scene is what pins the two together
// -- the cards a live room builds have to read their state off that map.
// The names the scene shows for two of the numbers it is handed are guarded
// here as well: both numberings live in QMdmmCore, and the case that feeds the
// core enum's own values in is the only place the two meet.
//
// The throw's page is guarded here past the point where the other pages stop:
// its press keeps the page up and shuts it, its countdown is read off the wait
// the server's session configuration carries, and what happens when that runs out is a
// give-up the page says out loud rather than a page that vanishes.
//
// The effects the field draws are guarded here where they hang off the bridge: a strike's lunge,
// red flash and splash of blood out of the one action notice, the gestures of a throw over the
// heads of the seats that replied, the wait ring reading the same countdown as the dock's line,
// and a round start putting every seat back without walking a token across the field.
//
// Like tst_scene.qml, the scene is loaded from the source tree (the QMdmm.Gui
// module resource lives in the QMdmm6 executable, which this test does not
// link). It reads the client through the `game` context property, which
// tst_qmdmmgui.cpp installs the same way MainWindow does. Emitting the client's
// result signals is what the networking side does when a notification arrives.
TestCase {
    id: testCase

    // What a chat line is given to go into the local game's server and come back to the chat page,
    // in milliseconds: one round trip on a local match, the bound the client cases give an event
    // of a running local game. The gui smoke suite read 49.82 s (ubuntu-latest MinSizeRel)
    // to 296.91 s (windows-latest Debug) across the cells of run 52302510270, so fifteen seconds
    // is several times the slowest case there.
    readonly property int chatLineWithinMs: 15000

    // What the page's countdown is given, in milliseconds, to move to its next state: a one
    // second tick in test_theThrowCountsTheSecondsDown and the one second give-up in
    // test_theThrowIsGivenUpWhenItsWaitIsOver. Those cases read 1.038 and 1.088 s on a
    // development tree; the runner prints no per-case time, and the gui smoke suite read 49.82
    // to 296.91 s across the cells of run 52302510270. 3 s is above one second of countdown
    // plus the event loop turn that delivers it.
    readonly property int countdownWithinMs: 3000

    // What the drawer strip is given to finish its slide after a press switched it: the slide is a
    // 180 ms tween, and three seconds is above it plus the event-loop turns a runner needs.
    readonly property int drawerSlideWithinMs: 3000

    // What an effect on the field is given to play out, in milliseconds: the longest is the
    // throw's clash at two seconds, while a walk and the settle of a strike are well inside it.
    // The throw case read 2.3 s and the strike case 0.7 s on a development tree, the walk and the
    // wait ring inside that. The runner prints no per-case time, just the suite line: the gui
    // smoke suite read 49.82 s (ubuntu-latest MinSizeRel) to 296.91 s (windows-latest Debug)
    // across the cells of run 52302510270. Five seconds is above the two seconds of the clash
    // even where every turn of the loop is slow.
    readonly property int fieldEffectWithinMs: 5000

    // What the local game the scene is attached to is given to fill its seats, in milliseconds:
    // the cases wait for the bots to arrive through the bridge and show on the cards. They read
    // 0.714 and 0.907 s on a development tree. The runner prints no per-case time, just the suite
    // line: the gui smoke suite read 49.82 s (ubuntu-latest MinSizeRel) to 296.91 s
    // (windows-latest Debug) across the cells of run 52302510270. Fifteen seconds is several
    // times those local readings.
    readonly property int localGameStartWithinMs: 15000

    // What the scene is given to draw a token for every seat of a room written straight into the
    // mirror, in milliseconds: the tokens are there when the scene is built, and the wait is for
    // the binding update and the event-loop turn that delivers it. The cases using it read 0.000
    // to 0.001 s on a development tree. The runner prints no per-case time, just the suite line:
    // the gui smoke suite read 49.82 s (ubuntu-latest MinSizeRel) to 296.91 s (windows-latest
    // Debug) across the cells of run 52302510270. Five seconds is far above a turn of the loop.
    readonly property int tokensWithinMs: 5000

    // How many ticks of the wait ring round a token are bright: the share of the wait that is
    // left keeps its ticks lit, the rest are dim.
    function brightTicks(token) {
        const ticks = findAllByObjectName(token, "waitRingTick");
        let lit = 0;
        for (let i = 0; i < ticks.length; ++i) {
            if (ticks[i].opacity === 1)
                lit += 1;
        }
        return lit;
    }

    // Every object of a name, in the order they were built: the order page's rows carry the same
    // name, and a case that presses one of them has to say which.
    function findAllByObjectName(root, name) {
        const found = [];
        for (let i = 0; i < root.children.length; ++i) {
            const c = root.children[i];
            if (c.objectName === name)
                found.push(c);
            const below = findAllByObjectName(c, name);
            for (let j = 0; j < below.length; ++j)
                found.push(below[j]);
        }
        return found;
    }

    // The dock names the things its cases look for, so that they can ask for one of them
    // without depending on the order the objects were built in.
    function findByObjectName(root, name) {
        for (let i = 0; i < root.children.length; ++i) {
            const c = root.children[i];
            if (c.objectName === name)
                return c;
            const found = findByObjectName(c, name);
            if (found !== null)
                return found;
        }
        return null;
    }

    function findDrawerTab(root, name) {
        const tabs = findAllByObjectName(root, "drawerTab");
        for (let i = 0; i < tabs.length; ++i) {
            if (tabs[i].drawerName === name)
                return tabs[i];
        }
        return null;
    }

    function findTab(root, label) {
        for (let i = 0; i < root.children.length; ++i) {
            const c = root.children[i];
            if (c.objectName === "requestDockTab" && hasText(c, label))
                return c;
            const found = findTab(c, label);
            if (found !== null)
                return found;
        }
        return null;
    }

    // Recursive search for a rendered Text, so a case can assert on what the
    // overlay actually says rather than on the properties behind it.
    function hasText(root, text) {
        for (let i = 0; i < root.children.length; ++i) {
            const c = root.children[i];
            if (c.text === text)
                return true;
            if (hasText(c, text))
                return true;
        }
        return false;
    }

    function makeScene(parent) {
        const comp = Qt.createComponent(Qt.resolvedUrl("../qml/GameScene.qml"));
        tryCompare(comp, "status", Component.Ready);
        verify(comp.status === Component.Ready, "GameScene should load");

        const scene = createTemporaryObject(comp, parent === undefined ? testCase : parent);
        verify(scene !== null, "GameScene should instantiate");
        return scene;
    }

    function near(actual, expected, tolerance, message) {
        verify(Math.abs(actual - expected) <= tolerance, message + ": " + actual + " against " + expected);
    }

    // The start of a round puts every seat back on its own place in the same breath: the room
    // resets the seats before it says the round started, and the field draws the seats home
    // without walking a token across the field.
    function test_aRoundStartPutsTheSeatsHomeWithoutWalkingThem() {
        const win = createTemporaryObject(windowComponent, testCase);
        verify(win !== null, "the host window should be created");
        verify(waitForRendering(win.contentItem), "the window should reach the screen");
        game.connectOnline("QMdmmUnstartedServer", "Tester");
        verify(bridgeDriver.fillRoom(game, 4), "the bridge has a room to fill");
        const scene = makeScene(win.contentItem);
        tryVerify(function () {
            return tokenFor(scene, game.localName) !== null && tokenFor(scene, "Seat 4") !== null;
        }, tokensWithinMs, "the seats arrive on the field");
        const field = findByObjectName(scene, "battlefield");
        verify(field !== null, "the scene draws its field");

        // Every seat away from the place it holds, with the walks under way.
        for (let i = 0; i < game.players.length; ++i)
            game.players[i].place = game.players[i].initialPlace === 1 ? 0 : 1;
        wait(120);
        let walking = 0;
        for (let i = 0; i < game.players.length; ++i) {
            const token = tokenFor(scene, game.players[i].objectName);
            const home = field.tokenX(game.players[i]) - token.width / 2;
            if (Math.abs(token.x - home) > 0.5)
                walking += 1;
        }
        verify(walking > 0, "the seats are on their way to the place the round moved them to");

        // The room puts every seat home and then says the round started, as the client does.
        for (let i = 0; i < game.players.length; ++i)
            game.players[i].place = game.players[i].initialPlace;
        game.roundStart();
        for (let i = 0; i < game.players.length; ++i) {
            const token = tokenFor(scene, game.players[i].objectName);
            near(token.x, field.tokenX(game.players[i]) - token.width / 2, 0.000001, "the seat is home at once across");
            near(token.y, field.tokenY(game.players[i]) - token.height / 2, 0.000001, "and down");
        }

        // The walk the reset scheduled is not played afterwards either.
        wait(120);
        for (let i = 0; i < game.players.length; ++i) {
            const token = tokenFor(scene, game.players[i].objectName);
            near(token.x, field.tokenX(game.players[i]) - token.width / 2, 0.000001, "where it stays across");
            near(token.y, field.tokenY(game.players[i]) - token.height / 2, 0.000001, "and down");
        }
        game.disconnectAll();
    }

    function test_aRowStepsPastAnOrderAnotherRowHolds() {
        const scene = makeScene();

        game.requestActionOrder([3, 4], 5, 2);

        scene.stepOrderSlot(0, 1);
        compare(scene.orderSlots[0], 3, "the first order on offer");
        scene.stepOrderSlot(1, 1);
        compare(scene.orderSlots[1], 4, "and the one after it");

        // The row would walk on to 4, which the other row holds: naming an order twice is the one
        // reply the core throws the round away for, so the row steps over it to pass instead.
        scene.stepOrderSlot(0, 1);
        compare(scene.orderSlots[0], 0, "a taken order is stepped over");

        // The same rule the other way: from pass the row walks back to 4, finds it taken, and lands
        // on the order before it.
        scene.stepOrderSlot(0, -1);
        compare(scene.orderSlots[0], 3, "the other direction steps over it too");
    }

    // A row stops where its own item runs out, not only where the other rows leave room: the core
    // turns down a list that names an item more often than it can be raised, and then spends the
    // points itself. Asking for a point more than the other items have left is that state, and the
    // ceilings written below are what put it there.
    function test_aRowStopsWhereItsItemRunsOut() {
        const win = createTemporaryObject(windowComponent, testCase);
        verify(win !== null, "the host window should be created");

        const scene = makeScene(win.contentItem);

        game.connectOnline("QMdmmUnstartedServer", "Tester");
        verify(bridgeDriver.fillRoom(game, 2), "the bridge has a room to fill");
        verify(bridgeDriver.setPointsLeftOnEachItem(game, 1, 1, 0), "each of the other items has one point left to give");
        verify(bridgeDriver.watchUpgradeReplies(game), "a started bridge has an agent to read the reply off");

        const options = game.getUpgradeOptions();
        compare(options.length, 2, "the offer holds the items that still have a point to give");
        for (let i = 0; i < options.length; ++i)
            compare(options[i].remaining, 1, "one point left on the item row " + i + " is for");

        game.requestUpgrade(2);
        verifyOnlyPageIsUp(scene, "upgrade");

        const rows = findAllByObjectName(scene, "upgradeSlotNext");
        compare(rows.length, options.length, "one row per item on offer");
        verify(waitForRendering(rows[0]), "the row should reach the screen");

        mouseClick(rows[0]);
        compare(scene.upgradeCounts[0], 1, "the one point the item can take");
        mouseClick(rows[0]);
        compare(scene.upgradeCounts[0], 1, "the item ran out, so a second press adds nothing");

        const confirm = findByObjectName(scene, "upgradeConfirm");
        verify(confirm !== null, "the page should have its confirm");
        verify(!confirm.enabled, "the point still unspent keeps the confirm off");

        mouseClick(rows[1]);
        compare(scene.upgradeCounts[1], 1, "the other item takes its one point");
        verify(confirm.enabled, "every point placed opens the confirm");

        mouseClick(confirm);

        const sent = bridgeDriver.lastUpgradeReply();
        compare(sent.length, 2, "one entry per point");
        compare(sent[0], options[0].item, "the first point names the row it was placed on");
        compare(sent[1], options[1].item, "and the second names the other row");
    }

    function test_aSecondRequestStartsEveryRowAtPass() {
        const scene = makeScene();

        game.requestActionOrder([3, 4], 5, 2);
        scene.stepOrderSlot(0, 1);
        compare(scene.orderSlots[0], 3);

        // A throw lost and thrown again asks for a re-pick, and the orders on offer are not the ones
        // from the round before: a row kept from it could name an order this round has already given
        // away, and the reply would then be refused. The new request asks for as many rows as the
        // request before it, so nothing but the request itself says they have to be built again.
        game.requestActionOrder([1, 2], 5, 2);
        compare(scene.orderSlots.length, 2, "as many rows as the new request asks for");
        compare(scene.orderSlots[0], 0, "and none of them carries an old pick");
        compare(scene.orderSlots[1], 0);

        // A re-pick can ask for fewer rows as well: the count is the request's, never the earlier
        // request's.
        scene.stepOrderSlot(1, 1);
        compare(scene.orderSlots[1], 1);
        game.requestActionOrder([2], 5, 1);
        compare(scene.orderSlots.length, 1, "the rows follow the count the request carries");
        compare(scene.orderSlots[0], 0, "and the one row left starts at pass too");
    }

    // One attack notice is what the field draws the strike from: the seat that struck lunges at
    // the seat it hit, that seat flashes red and the splash of blood flies off it. Read off the
    // tokens themselves, and a move is not a strike.
    function test_aStrikeDrawsItsLungeSplashAndFlashFromOneAction() {
        const win = createTemporaryObject(windowComponent, testCase);
        verify(win !== null, "the host window should be created");
        verify(waitForRendering(win.contentItem), "the window should reach the screen");
        game.connectOnline("QMdmmUnstartedServer", "Tester");
        verify(bridgeDriver.fillRoom(game, 4), "the bridge has a room to fill");
        const scene = makeScene(win.contentItem);
        tryVerify(function () {
            return tokenFor(scene, "Seat 2") !== null && tokenFor(scene, "Seat 3") !== null;
        }, tokensWithinMs, "the seats arrive on the field");

        const attacker = tokenFor(scene, "Seat 2");
        const victim = tokenFor(scene, "Seat 3");
        verify(attacker !== null && victim !== null, "the seats of the strike are on the field");

        // A move is not a strike: nothing of the hit is drawn for it.
        game.actionResult("Seat 2", 5, "", 1);
        compare(attacker.lungeX, 0, "a move does not lunge");
        compare(attacker.lungeY, 0, "in either direction");
        compare(victim.hitFlash, 0, "nor flash the seat it names");
        verify(!victim.bursting, "nor throw a splash off it");

        // One slash: the lunge, the flash and the splash come up together.
        game.actionResult("Seat 2", 3, "Seat 3", -1);
        tryVerify(function () {
            return Math.abs(attacker.lungeX) + Math.abs(attacker.lungeY) > 0.5 && victim.hitFlash > 0.05 && victim.bursting;
        }, fieldEffectWithinMs, "the strike lunges, flashes and splashes");

        // The drops of the splash are a fixed set on the seat rather than objects that pile up with
        // every hit: striking again and again leaves the same set behind.
        const drops = findAllByObjectName(victim, "tokenBloodDrop").length;
        verify(drops > 0, "the splash is drawn with drops of blood");
        for (let i = 0; i < 8; ++i)
            game.actionResult("Seat 2", 4, "Seat 3", -1);
        compare(findAllByObjectName(victim, "tokenBloodDrop").length, drops, "a second strike adds no drops to the splash");

        // Everything settles back: the attacker stands on its node again and the victim's film
        // clears.
        tryVerify(function () {
            return Math.abs(attacker.lungeX) + Math.abs(attacker.lungeY) < 0.000001 && victim.hitFlash < 0.000001 && !victim.bursting;
        }, fieldEffectWithinMs, "the strike settles");

        game.disconnectAll();
    }

    // The replies of a throw are raised over the heads of the seats that gave them, not only on
    // the dock's line: each seat that replied gets its gesture above its own token, the gestures
    // fly to the point between the seats and meet there, and a seat that gave no reply raises none.
    function test_aThrowShowsItsGesturesAboveTheHeadsThatThrew() {
        const win = createTemporaryObject(windowComponent, testCase);
        verify(win !== null, "the host window should be created");
        verify(waitForRendering(win.contentItem), "the window should reach the screen");
        game.connectOnline("QMdmmUnstartedServer", "Tester");
        verify(bridgeDriver.fillRoom(game, 4), "the bridge has a room to fill");
        const scene = makeScene(win.contentItem);
        tryVerify(function () {
            return tokenFor(scene, "Seat 2") !== null && tokenFor(scene, "Seat 3") !== null && tokenFor(scene, "Seat 4") !== null;
        }, tokensWithinMs, "the seats arrive on the field");

        const two = tokenFor(scene, "Seat 2");
        const three = tokenFor(scene, "Seat 3");
        const other = tokenFor(scene, "Seat 4");

        const startedAt = Date.now();
        game.rpsResult({
                           "Seat 2": 0,
                           "Seat 3": 1
                       });

        compare(two.throwGesture, 0, "the seat that threw Rock raises Rock");
        compare(three.throwGesture, 1, "the seat that threw Scissors raises Scissors");
        compare(other.throwGesture, -1, "a seat that gave no reply raises nothing");
        verify(!findByObjectName(other, "throwGesture").visible, "and its token shows no bubble");

        const bubble = findByObjectName(two, "throwGesture");
        verify(bubble !== null && bubble.visible, "the bubble is drawn above the seat that threw");
        verify(bubble.parent === two, "the bubble belongs to the seat's token, so it follows the seat rather than the dock");
        verify(bubble.y + bubble.height / 2 < 0, "the gesture rests above the token's head");
        near(bubble.x + bubble.width / 2, two.width / 2, 0.000001, "centred over the seat");

        // The clash takes the throw's two seconds: it is under way with both gestures still up,
        // and both are gone once their time is over.
        tryVerify(function () {
            return two.throwClash > 0.05;
        }, fieldEffectWithinMs, "the gestures fly toward the point they meet at");
        verify(two.throwGesture === 0 && three.throwGesture === 1, "both gestures are still up while they fly");
        tryVerify(function () {
            return two.throwGesture === -1 && three.throwGesture === -1;
        }, fieldEffectWithinMs, "the clash is gone when its time is over");
        verify(!bubble.visible, "and the bubble comes down with it");
        // The clash is the throw's own two seconds: the wait for it to come down cannot return
        // before the time the clash holds has passed.
        verify(Date.now() - startedAt >= 1500, "the clash held for the throw's time: " + (Date.now() - startedAt) + " ms");

        // A reply with no one to meet still raises its own gesture over its head, and a seat the
        // results do not name raises none.
        game.rpsResult({
                           "Seat 4": 2
                       });
        compare(other.throwGesture, 2, "a lone reply raises its own gesture");
        compare(two.throwGesture, -1, "and a seat that did not reply this time raises none");
        game.disconnectAll();
    }

    function test_aWithdrawnRequestTakesTheOverlayDown() {
        const scene = makeScene();

        // Handing this player over answers the request that is on screen as well, so the overlay
        // has to come down with it -- left up, it keeps asking for a decision that is no longer
        // open. The requests after it never reach the view at all, so nothing else would put this
        // case on trial.
        game.requestAction(3);
        compare(scene.activeRequest, "action");

        game.requestWithdrawn();
        compare(scene.activeRequest, "");
    }

    function test_actionOrderRequestShowsTheRange() {
        const scene = makeScene();

        // The request carries the number of action orders on top of the ones
        // still free; the range is what the buttons alone cannot tell.
        game.requestActionOrder([3, 4], 5, 2);

        compare(scene.orderMaximum, 5);
        verify(hasText(scene, "Action orders go from 1 to 5"));
    }

    function test_actionOrderResultIsLogged() {
        const scene = makeScene();

        // Key "1" is the first order, so it decides who acts first.
        game.actionOrderResult({
                                   "1": "p2",
                                   "2": "p1"
                               });

        compare(scene.matchLog.length, 1);
        compare(scene.matchLog[0], "Action order: p2 then p1");
    }

    function test_actionRequestShowsTheCurrentOrder() {
        const scene = makeScene();

        game.requestAction(3);

        compare(scene.turnOrder, 3);
        verify(hasText(scene, "Action order 3"));
    }

    function test_actionResultIsLogged() {
        const scene = makeScene();

        // One line per action kind: every branch of the action-to-text mapping
        // gets guarded, not just the interesting ones.
        game.actionResult("p1", 0, "", 0); // DoNothing
        game.actionResult("p1", 1, "", -1); // BuyKnife
        game.actionResult("p1", 2, "", -1); // BuyHorse
        game.actionResult("p1", 3, "p2", -1); // Slash
        game.actionResult("p1", 4, "p2", -1); // Kick
        game.actionResult("p1", 5, "", 2); // Move (toPlace carries the target)
        game.actionResult("p1", 6, "p2", 2); // LetMove (both carry information)

        compare(scene.matchLog.length, 7);
        compare(scene.matchLog[0], "p1 did nothing");
        compare(scene.matchLog[1], "p1 bought a knife");
        compare(scene.matchLog[2], "p1 bought a horse");
        compare(scene.matchLog[3], "p1 slashed p2");
        compare(scene.matchLog[4], "p1 kicked p2");
        compare(scene.matchLog[5], "p1 moved to City 2");
        compare(scene.matchLog[6], "p1 moved p2 to City 2");
    }

    function test_agentStateOfAPlayerTheMapDoesNotKnow() {
        const scene = makeScene();

        // The map is filled per player, so a card built the moment its player joins can read
        // before that player's entry is in. That has to come out as offline, not as a blank
        // line behind a blank card. The map is handed to the scene the way tst_gameclient hands
        // the client's real one over, so the lookup itself is on trial here.
        scene.agentStates = {
            "p1": 0x18
        };

        compare(scene.agentStateOf("p1"), 0x18);
        compare(scene.agentStateOf("p2"), 0);
    }

    function test_disconnectingWithTheCardsUpKeepsTheProcessUp() {
        // The Disconnect button does nothing but call disconnectAll(), and RootItem keeps GameScene
        // built and only flips its visible -- so in the product the cards are alive while the room
        // is taken away, which is the sequence test_eachCardTakesItsStateOffTheMap has to tiptoe
        // around. Nothing is torn down by hand here: if the bridge leaves the cards reading a room
        // that is already gone, the process dies before it can say anything, and reaching the
        // assertions at all is the point.
        const scene = makeScene();

        game.playerCount = 2;
        game.startLocalGame("Tester");
        tryVerify(function () {
            return hasText(scene, "Online, Bot");
        }, localGameStartWithinMs);

        game.disconnectAll();

        compare(game.gameState, "start");
        compare(game.players.length, 0);
        verify(!hasText(scene, "Online, Bot"), "the cards have to go with the room");
    }

    function test_eachCardTakesItsStateOffTheMap() {
        // The last step of the chain, and the one nothing else in the suite reaches: the scene
        // builds the cards out of the room mirror and hands each one its entry. A card wired to a
        // fixed state instead of the lookup reads as offline -- or as anybody's state -- and no
        // other case would notice, because no other case plays a room through a scene.
        const scene = makeScene();

        game.playerCount = 2;
        game.startLocalGame("Tester");
        tryVerify(function () {
            return hasText(scene, "Online, Bot") && hasText(scene, "Online") && !hasText(scene, "Offline");
        }, localGameStartWithinMs);

        verify(!hasText(scene, "Offline"), "no card may read offline while every entry is in the map");

        // The room goes last, with the scene on its way out: each card holds a player the room
        // owns, and destroy() defers the deletion, so the wait is what lands it. The bridge no
        // longer depends on that order -- it gives the room up before it takes the client away
        // (see reset) -- which is what the Disconnect button relies on, guarded separately in
        // test_disconnectingWithTheCardsUpKeepsTheProcessUp. The framework then finds nothing left
        // to destroy, which it handles: it skips objects that are already gone.
        scene.destroy();
        wait(200);
        game.disconnectAll();
    }

    // Which page of the dock is on screen follows the request that is open, and the dock itself
    // stays put between requests. Both halves are guarded here rather than left to the cases
    // above: those read the scene's own properties, so a dock that kept the wrong page up -- or
    // none at all -- would leave those cases green. The scene is in a window of its own
    // because a page is on screen or it is not, and a scene handed no window has nothing shown at
    // all -- every page would read as hidden and the case would say nothing.
    function test_eachRequestBringsUpItsOwnPage() {
        const win = createTemporaryObject(windowComponent, testCase);
        verify(win !== null, "the host window should be created");

        const scene = makeScene(win.contentItem);

        const dock = findByObjectName(scene, "requestDock");
        verify(dock !== null, "the dock should be there");
        verify(waitForRendering(dock), "the dock should reach the screen");

        verify(hasText(scene, "Nothing to answer right now"), "the dock has to say there is nothing to answer");

        game.requestRockPaperScissors(["p1", "p2"], 0);
        verifyOnlyPageIsUp(scene, "rps");

        game.requestActionOrder([3, 4], 5, 2);
        verifyOnlyPageIsUp(scene, "order");

        game.requestAction(3);
        verifyOnlyPageIsUp(scene, "action");

        game.requestUpgrade(2);
        verifyOnlyPageIsUp(scene, "upgrade");

        // The request that ends the turn takes its page down; the dock stays, and what the match
        // last said is what the empty area carries.
        game.requestWithdrawn();
        verifyOnlyPageIsUp(scene, "");

        game.gameStart();
        verify(!hasText(scene, "Nothing to answer right now"), "a line from the match replaces the empty dock");
    }

    function test_gameStartIsLogged() {
        const scene = makeScene();

        game.gameStart();

        compare(scene.matchLog.length, 1);
        compare(scene.matchLog[0], "Match started");
    }

    function test_matchLogIsBounded() {
        const scene = makeScene();

        // A whole match is long; the log must not grow without end.
        for (let i = 0; i < 250; ++i)
            game.rpsResult({
                               "p1": 0
                           });

        compare(scene.matchLog.length, 200);
    }

    function test_roundStartIsLogged() {
        const scene = makeScene();

        game.roundStart();

        compare(scene.matchLog.length, 1);
        compare(scene.matchLog[0], "Round started");
    }

    function test_rpsRequestShowsTheStake() {
        const scene = makeScene();

        // strivedOrder 0 = the throw decides the right to act this round.
        game.requestRockPaperScissors(["p1", "p2"], 0);

        compare(scene.rpsOrder, 0);
        compare(scene.rpsRivals.length, 2);
        verify(hasText(scene, "This throw is for the right to act this round (players: p1, p2)"));

        // A non-zero strivedOrder = the throw is for that very action order,
        // and the payload names the players striving for it.
        game.requestRockPaperScissors(["p1"], 3);

        compare(scene.rpsOrder, 3);
        verify(hasText(scene, "This throw is for action order 3 (contested by p1)"));
    }

    function test_rpsResultIsLogged() {
        const scene = makeScene();

        // All three throws, so no branch of the throw-to-text mapping is left
        // unguarded.
        game.rpsResult({
                           "p1": 0,
                           "p2": 1,
                           "p3": 2
                       });

        compare(scene.matchLog.length, 1);
        compare(scene.matchLog[0], "Rock-paper-scissors: p1 (Rock), p2 (Scissors), p3 (Paper)");
    }

    function test_rulesShowTheBroadcastConfiguration() {
        const scene = makeScene();

        // The rules the server broadcast are how the players know what they are playing under.
        // The wiring behind them (client -> scene) is guarded in tst_gameclient; here the strip
        // itself is on trial, so the scene is handed a configuration to render -- the default
        // rules of a local game.
        scene.rules = {
            "initialKnifeDamage": 1,
            "maximumKnifeDamage": 10,
            "initialHorseDamage": 2,
            "maximumHorseDamage": 10,
            "initialMaxHp": 10,
            "maximumMaxHp": 20,
            "punishHpModifier": 2,
            "punishHpRoundStrategy": 1,
            "zeroHpAsDead": true,
            "enableLetMove": true,
            "canBuyOnlyInInitialCity": false
        };

        verify(hasText(scene, "max HP: 10 (up to 20) | knife damage: 1 (up to 10) | horse damage: 2 (up to 10)"));
        verify(hasText(scene, "slash self-punish: max HP / 2, rounded to nearest | 0 HP counts as dead | let-move allowed | buy: any city"));
    }

    function test_rulesShowTheOtherSideOfEverySwitch() {
        const scene = makeScene();

        // The other direction of every switch: no punish at all (the modifier is a divisor, so
        // zero turns it off), 0 HP is not death yet, let-move is off, and buying is tied to the
        // starting city. All four are read off the broadcast map, so none of them may be
        // hard-coded to the default.
        scene.rules = {
            "initialKnifeDamage": 1,
            "maximumKnifeDamage": 3,
            "initialHorseDamage": 3,
            "maximumHorseDamage": 5,
            "initialMaxHp": 7,
            "maximumMaxHp": 7,
            "punishHpModifier": 0,
            "punishHpRoundStrategy": 0,
            "zeroHpAsDead": false,
            "enableLetMove": false,
            "canBuyOnlyInInitialCity": true
        };

        verify(hasText(scene, "max HP: 7 (up to 7) | knife damage: 1 (up to 3) | horse damage: 3 (up to 5)"));
        verify(hasText(scene, "slash self-punish: off | 0 HP is still alive | let-move not allowed | buy: starting city only"));
    }

    // The whole way out of the action page: one press sends the entry it landed on, and the request
    // comes down with it. What the entries are is the client's list; this is the press, so the reply
    // the agent receives is where the case reads what left the screen.
    function test_theActionPageSendsTheEntryItWasPressedOn() {
        const win = createTemporaryObject(windowComponent, testCase);
        verify(win !== null, "the host window should be created");

        const scene = makeScene(win.contentItem);

        // A room of two seats, filled the way tst_gameclient fills one: this side stands in the
        // Village, where every city of the room is a place it may move to -- so the list holds an
        // entry whose kind and place have to come back through the reply.
        game.connectOnline("QMdmmUnstartedServer", "Tester");
        verify(bridgeDriver.fillRoom(game, 2), "the bridge has a room to fill");
        verify(bridgeDriver.watchActionReplies(game), "a started bridge has an agent to read the reply off");

        game.requestAction(1);
        verifyOnlyPageIsUp(scene, "action");

        const buttons = findAllByObjectName(scene, "actionOption");
        compare(buttons.length, scene.actionOptions.length, "one button per entry on offer");
        for (let i = 0; i < buttons.length; ++i)
            compare(buttons[i].text, scene.actionOptions[i].label, "the button for entry " + i);

        // The entry to press is named by its kind rather than by where it sits in the row: the ones
        // before it are what this player's own state allows, which is not what this case is about.
        let pick = -1;
        for (let i = 0; i < scene.actionOptions.length; ++i) {
            if (scene.actionOptions[i].action === coreEnumValues.actionMove)
                pick = i;
        }
        verify(pick >= 0, "a filled room offers a move: " + JSON.stringify(scene.actionOptions));

        verify(waitForRendering(buttons[pick]), "the entry to press should reach the screen");
        mouseClick(buttons[pick]);

        compare(bridgeDriver.actionReplyCount(), 1, "one press, one reply");

        const sent = bridgeDriver.lastActionReply();
        compare(sent.length, 3, "the reply names the kind, the player and the place");
        compare(sent[0], coreEnumValues.actionMove, "the kind the entry carried");
        compare(sent[1], scene.actionOptions[pick].target, "and the player it names");
        compare(sent[2], scene.actionOptions[pick].place, "and the place");

        // The request the press answered goes down with it, which leaves nothing for a second press
        // to land on: the spot the case just pressed is not a button any more. That is what keeps a
        // press to one reply.
        compare(scene.activeRequest, "");
        verifyOnlyPageIsUp(scene, "");
        mouseClick(buttons[pick]);
        compare(bridgeDriver.actionReplyCount(), 1, "a second press at the same spot sends nothing");
    }

    // The chat page is wired to the room at both ends: a line typed into its box is spoken into
    // the match, and the line the room passes back sits on the page under the speaker's screen
    // name. The box is emptied once its line went out, ready for the next one.
    function test_theChatPageSpeaksAndShowsWhatComesBack() {
        const win = createTemporaryObject(windowComponent, testCase);
        verify(win !== null, "the host window should be created");

        const scene = makeScene(win.contentItem);
        const drawers = findByObjectName(scene, "sideDrawers");
        verify(drawers !== null, "the drawers should be in the scene");
        const chatPage = findByObjectName(scene, "chatPage");
        const chatTab = findDrawerTab(scene, "chat");
        verify(chatPage !== null, "the chat page should be in the scene");
        verify(chatTab !== null, "the strip should carry the chat tab");
        verify(waitForRendering(chatTab), "the chat tab should reach the screen");
        mouseClick(chatTab);
        compare(drawers.openDrawer, "chat", "a press brings the chat page out");
        verifyOnlyDrawerIsUp(scene, "chat");

        game.playerCount = 2;
        game.startLocalGame("Tester");
        tryCompare(game, "gameState", "playing", localGameStartWithinMs);

        const input = findByObjectName(scene, "chatInput");
        verify(input !== null, "the chat page should carry the box");
        input.text = "good luck";
        input.accepted();
        tryVerify(function () {
            return hasText(chatPage, "Tester: good luck");
        }, chatLineWithinMs);
        compare(input.text, "", "the box is emptied once its line went out");

        game.disconnectAll();
    }

    // The other half of the same button: what it spends on first. A fresh room offers the maximum
    // HP, so the one point a round pays goes there. Kept apart from
    // test_theDefaultButtonSpendsOnlyWhatTheOfferHolds, so that a button which only ever follows
    // the offer's order fails in exactly one of them.
    function test_theDefaultButtonSpendsOnTheMaximumHpFirst() {
        const win = createTemporaryObject(windowComponent, testCase);
        verify(win !== null, "the host window should be created");

        const scene = makeScene(win.contentItem);

        game.connectOnline("QMdmmUnstartedServer", "Tester");
        verify(bridgeDriver.fillRoom(game, 2), "the bridge has a room to fill");
        verify(bridgeDriver.watchUpgradeReplies(game), "a started bridge has an agent to read the reply off");

        game.requestUpgrade(1);
        verifyOnlyPageIsUp(scene, "upgrade");

        const button = findByObjectName(scene, "upgradeDefault");
        verify(button !== null, "the page should have its default");
        verify(waitForRendering(button), "the default should reach the screen");
        mouseClick(button);

        const sent = bridgeDriver.lastUpgradeReply();
        compare(sent.length, 1, "the one point the request asked for");
        compare(sent[0], coreEnumValues.upgradeMaxHp, "the maximum HP is where the button spends first");
    }

    // The Default button reads the offer it has: an item the player cannot raise is not on that
    // offer, so a list naming it is one the core turns down and then spends itself, knife first --
    // a button that says "HP" while the server raises something else. The ceiling below is what puts
    // the maximum HP out of reach of a player standing at its maximum, which is the state the
    // button's own list could not see.
    function test_theDefaultButtonSpendsOnlyWhatTheOfferHolds() {
        const win = createTemporaryObject(windowComponent, testCase);
        verify(win !== null, "the host window should be created");

        const scene = makeScene(win.contentItem);

        game.connectOnline("QMdmmUnstartedServer", "Tester");
        verify(bridgeDriver.fillRoom(game, 2), "the bridge has a room to fill");
        verify(bridgeDriver.setPointsLeftOnEachItem(game, -1, -1, 0), "the maximum HP stands at its ceiling, so it has nothing left to give");
        verify(bridgeDriver.watchUpgradeReplies(game), "a started bridge has an agent to read the reply off");

        const options = game.getUpgradeOptions();
        verify(options.length > 0, "a player with room to raise something is offered it");
        for (let i = 0; i < options.length; ++i)
            verify(options[i].item !== coreEnumValues.upgradeMaxHp, "the maximum HP is off the offer");

        game.requestUpgrade(options.length);
        verifyOnlyPageIsUp(scene, "upgrade");

        const button = findByObjectName(scene, "upgradeDefault");
        verify(button !== null, "the page should have its default");
        verify(waitForRendering(button), "the default should reach the screen");
        mouseClick(button);

        // One entry per point asked for, and nothing on the list the offer does not hold.
        const sent = bridgeDriver.lastUpgradeReply();
        compare(sent.length, options.length, "one entry per point the request asked for");
        for (let i = 0; i < sent.length; ++i)
            verify(sent[i] !== coreEnumValues.upgradeMaxHp, "the maximum HP is not named at all");

        let placed = 0;
        for (let i = 0; i < options.length; ++i) {
            let named = 0;
            for (let j = 0; j < sent.length; ++j) {
                if (sent[j] === options[i].item)
                    ++named;
            }
            verify(named <= options[i].remaining, "no item is named more often than it can be raised");
            placed += named;
        }
        compare(placed, sent.length, "every entry names an item the offer holds");
    }

    // The Disconnect button only asks to leave. A scene that still called disconnectAll() itself
    // would tear a match down before the confirmation the page holder puts up was answered; the
    // box and what leaving does live in RootItem (tst_rootitem.qml), and what this case holds is
    // that the press leaves the bridge alone and raises the request for whoever owns the page.
    function test_theDisconnectButtonOnlyAsksToLeave() {
        const win = createTemporaryObject(windowComponent, testCase);
        verify(win !== null, "the host window should be created");

        const scene = makeScene(win.contentItem);
        game.connectOnline("QMdmmUnstartedServer", "Tester");

        const asked = createTemporaryObject(signalSpyComponent, testCase, {
                                                target: scene,
                                                signalName: "disconnectRequested"
                                            });
        const button = findByObjectName(scene, "disconnectButton");
        verify(button !== null, "the top bar should have its disconnect button");
        verify(waitForRendering(button), "the disconnect button should reach the screen");

        mouseClick(button);

        compare(asked.count, 1, "a press asks to leave");
        compare(game.gameState, "lobby", "the press itself leaves the game alone");
        game.disconnectAll();
    }

    // The dock keeps the corner the design puts it in, in the units the scene is drawn in: the
    // sketch's 322 x 242 measured on a 1280 x 720 view, on the 1024-high layer, and the share of
    // the width it leaves on the right. The match is drawn to the left of it, so those numbers
    // are also what keeps the dock off the star.
    function test_theDockKeepsItsCorner() {
        const host = createTemporaryObject(sizedHostComponent, testCase, {
                                               "height": 1024,
                                               "width": 1820
                                           });
        verify(host !== null, "the host item should be created");

        const scene = makeScene(host);

        const dock = findByObjectName(scene, "requestDock");
        verify(dock !== null, "the dock should be there");

        compare(dock.width, 458);
        compare(dock.height, 344);
        compare(host.width - (dock.x + dock.width), 313);
        compare(host.height - (dock.y + dock.height), 40);
        verify(dock.x > host.width / 2, "the dock stays right of the match");
    }

    // The page keeps to a tenth of the scene's width, and that share is read off the scene rather
    // than fixed: the same rule has to hold at another window size, and the page follows the width.
    function test_theDrawerKeepsToATenthOfTheScene() {
        const host = createTemporaryObject(sizedHostComponent, testCase, {
                                               "height": 1024,
                                               "width": 1820
                                           });
        verify(host !== null, "the host should be created");
        const scene = makeScene(host);
        const drawers = findByObjectName(scene, "sideDrawers");
        const panel = findByObjectName(scene, "drawerPanel");
        verify(drawers !== null, "the drawers should be in the scene");
        verify(panel !== null, "the page should be in the scene");
        verify(panel.width > 0, "the page should have a width");
        verify(panel.width <= scene.width / 10, "the page stays within a tenth of the scene");

        const narrowHost = createTemporaryObject(sizedHostComponent, testCase, {
                                                     "height": 1024,
                                                     "width": 1638
                                                 });
        verify(narrowHost !== null, "the second host should be created");
        const narrowScene = makeScene(narrowHost);
        const narrowPanel = findByObjectName(narrowScene, "drawerPanel");
        verify(narrowPanel !== null, "the second scene should carry a page");
        verify(narrowPanel.width <= narrowScene.width / 10, "the share holds at another width");
        verify(narrowPanel.width < panel.width, "the page follows the width of the scene");
    }

    // The drawers at the right edge: one vertical tab each, a press slides a page out over the
    // edge of the field and a second press puts it back, and a press on another tab closes the one
    // that is out -- at most one page is ever up. None of that moves the field: the page covers
    // the field rather than squeezing it, so the field keeps the width the dock leaves.
    function test_theDrawersOpenOneAtATime() {
        const win = createTemporaryObject(windowComponent, testCase);
        verify(win !== null, "the host window should be created");

        const scene = makeScene(win.contentItem);
        const drawers = findByObjectName(scene, "sideDrawers");
        verify(drawers !== null, "the drawers should be in the scene");
        const field = findByObjectName(scene, "battlefield");
        verify(field !== null, "the field should be in the scene");
        const panel = findByObjectName(scene, "drawerPanel");
        verify(panel !== null, "the page should be in the scene");

        compare(drawers.openDrawer, "", "no drawer is out before a press");
        verifyOnlyDrawerIsUp(scene, "");

        const recordTab = findDrawerTab(scene, "record");
        const chatTab = findDrawerTab(scene, "chat");
        const stateTab = findDrawerTab(scene, "state");
        verify(recordTab !== null, "the strip should carry the record tab");
        verify(chatTab !== null, "the strip should carry the chat tab");
        verify(stateTab !== null, "the strip should carry the state tab");

        verify(waitForRendering(recordTab), "the record tab should reach the screen");
        // The field's width is what the scene gives it once the window is laid out; reading it
        // before the tab reaches the screen can catch the scene at width zero.
        const fieldWidth = field.width;
        verify(fieldWidth > 0, "the field should have its width");
        mouseClick(recordTab);
        compare(drawers.openDrawer, "record", "a press brings the record page out");
        verifyOnlyDrawerIsUp(scene, "record");
        tryVerify(function () {
            const at = panel.mapToItem(scene, 0, 0).x;
            return Math.abs(at - (scene.width - drawers.drawerWidth)) <= 1;
        }, drawerSlideWithinMs);
        compare(field.width, fieldWidth, "the page covers the field rather than squeezing it");

        // The slide is waited out above: the strip is where it ends up, and the press below lands
        // on the tab at the place the strip carried it to.
        mouseClick(chatTab);
        compare(drawers.openDrawer, "chat", "a press on another tab closes the one that was out");
        verifyOnlyDrawerIsUp(scene, "chat");
        compare(field.width, fieldWidth, "switching pages leaves the field as it was");

        mouseClick(chatTab);
        compare(drawers.openDrawer, "", "a press on the tab that is out puts its page back in");
        verifyOnlyDrawerIsUp(scene, "");
        tryVerify(function () {
            return panel.mapToItem(scene, 0, 0).x > scene.width - 1;
        }, drawerSlideWithinMs);

        mouseClick(stateTab);
        compare(drawers.openDrawer, "state");
        verifyOnlyDrawerIsUp(scene, "state");
        compare(field.width, fieldWidth, "a page out leaves the field as it was");
    }

    // The field is what is left of the dock: the dock is fixed at the right edge with a margin of
    // its own, and the star is centred on the rest. A field that took the whole window would put
    // its centre -- the village -- behind the dock, and one that took a fixed width would leave
    // the ring off-centre as soon as the window is another size.
    function test_theFieldIsWhatTheDockLeaves() {
        const host = createTemporaryObject(sizedHostComponent, testCase, {
                                               "height": 1024,
                                               "width": 1820
                                           });
        verify(host !== null, "the host should be created");

        const scene = makeScene(host);
        const dock = findByObjectName(scene, "requestDock");
        verify(dock !== null, "the dock should be in the scene");
        const field = findByObjectName(scene, "battlefield");
        verify(field !== null, "the field should be in the scene");

        compare(field.width, scene.width - dock.width - dock.anchors.rightMargin, "the field is what the dock leaves");
        compare(field.height, scene.height, "and it runs the height of the scene");
        verify(field.z < dock.z, "and it is drawn behind the dock");
    }

    function test_theNamesTheSceneShowsAreTheCoreEnumsOwnValues() {
        const scene = makeScene();

        // The scene names the enums it is handed as plain numbers: the punish rounding the rules
        // strip spells out, and the rock-paper-scissors pick the match log spells out. Both
        // numberings live in QMdmmCore, and the scene writes them down a second time in its own
        // branches -- so a name holds while the core's numbering and the scene's agree. The values
        // below are the core enum's own, handed in by the fixture, which makes this case where the
        // core's numbering is held against the scene's: move a value in the enum and the scene is
        // asked for a name it has no branch for. The cases above reach these branches through the
        // broadcast map, but a renumbering passes them by -- the numbers they write down are the
        // ones the branches write down too.
        compare(scene.punishStrategyName(coreEnumValues.punishRoundDown), "rounded down");
        compare(scene.punishStrategyName(coreEnumValues.punishRoundToNearest45), "rounded to nearest");
        compare(scene.punishStrategyName(coreEnumValues.punishRoundUp), "rounded up");
        compare(scene.punishStrategyName(coreEnumValues.punishPlusOne), "rounded down, plus one");
        compare(scene.rpsName(coreEnumValues.rpsRock), "Rock");
        compare(scene.rpsName(coreEnumValues.rpsScissors), "Scissors");
        compare(scene.rpsName(coreEnumValues.rpsPaper), "Paper");
    }

    // One row per order the request asks for, and the reply is those rows as they stand: the core
    // refuses a reply whose length is not the number it asked for and gives the round up when it
    // does, and the reply call has nothing to say so with. A row that starts out given up is what
    // keeps the rows and the reply the same list.
    function test_theOrderPageHasOneRowPerSelection() {
        const scene = makeScene();

        game.requestActionOrder([3, 4], 5, 2);

        compare(scene.orderSlots.length, 2, "one entry per selection");
        compare(scene.orderSlots[0], 0, "a row starts out given up");
        compare(scene.orderSlots[1], 0);
        verify(hasText(scene, "pass"), "a row left at pass says so");

        // Picking one leaves the other where it was: the count the core reads is the request's.
        scene.stepOrderSlot(0, 1);
        compare(scene.orderSlots.length, 2, "picking one does not shorten the reply");
        compare(scene.orderSlots[1], 0);
    }

    // The record page is where the match's own log lives now that the panel below the player cards
    // is gone: the rules the broadcast configuration spells out stay at its head, and the lines
    // the match appends show up there. The strip above the log used to carry the rules; the page
    // is what carries them, so they are looked for inside it rather than anywhere in the scene.
    function test_theRecordPageHoldsTheRulesAndTheLog() {
        const scene = makeScene();
        const recordPage = findByObjectName(scene, "recordPage");
        verify(recordPage !== null, "the record page should be in the scene");

        scene.rules = {
            "initialKnifeDamage": 1,
            "maximumKnifeDamage": 10,
            "initialHorseDamage": 2,
            "maximumHorseDamage": 10,
            "initialMaxHp": 10,
            "maximumMaxHp": 20,
            "punishHpModifier": 2,
            "punishHpRoundStrategy": 1,
            "zeroHpAsDead": true,
            "enableLetMove": true,
            "canBuyOnlyInInitialCity": false
        };
        verify(hasText(recordPage, "max HP: 10 (up to 20) | knife damage: 1 (up to 10) | horse damage: 2 (up to 10)"), "the rules belong at the head of the record page");

        game.gameStart();
        verify(hasText(recordPage, "Match started"), "a line the match logs lands on the record page");
    }

    // The whole way out: a row stepped, a row left at pass, and the press that sends them. The
    // reply ends on the agent, so the scene needs a started bridge -- the name below has nothing at
    // it and is refused at once, which is the same stand-in tst_gameclient uses.
    function test_theReplyCarriesEveryRowIncludingThePasses() {
        const win = createTemporaryObject(windowComponent, testCase);
        verify(win !== null, "the host window should be created");

        const scene = makeScene(win.contentItem);

        game.connectOnline("QMdmmUnstartedServer", "Tester");
        verify(bridgeDriver.watchOrderReplies(game), "a started bridge has an agent to read the reply off");

        game.requestActionOrder([3, 4], 5, 2);
        verifyOnlyPageIsUp(scene, "order");

        const steppers = findAllByObjectName(scene, "orderSlotNext");
        compare(steppers.length, 2, "one stepper per row");
        verify(waitForRendering(steppers[0]), "the first row should reach the screen");
        mouseClick(steppers[0]);
        compare(scene.orderSlots[0], 3, "the press steps the row it lands on");

        const confirm = findByObjectName(scene, "orderConfirm");
        verify(confirm !== null, "the page should have its confirm");
        verify(waitForRendering(confirm), "the confirm should reach the screen");
        mouseClick(confirm);

        const sent = bridgeDriver.lastOrderReply();
        compare(sent.length, 2, "the reply carries one entry per selection");
        compare(sent[0], 3, "the row that was stepped");
        compare(sent[1], 0, "and the row left at pass, as the 0 the core reads");
    }

    // The state page reads the connection's current state, one line that the next state replaces:
    // a local game is connecting while its server comes up and connected once the handshake is
    // through, with no "Connecting..." left on the page, and leaving the game reads disconnected.
    function test_theStatePageShowsTheCurrentConnectionState() {
        const win = createTemporaryObject(windowComponent, testCase);
        verify(win !== null, "the host window should be created");

        const scene = makeScene(win.contentItem);
        const stateTab = findDrawerTab(scene, "state");
        verify(stateTab !== null, "the strip should carry the state tab");
        verify(waitForRendering(stateTab), "the state tab should reach the screen");
        mouseClick(stateTab);
        verifyOnlyDrawerIsUp(scene, "state");
        const page = findByObjectName(scene, "statePage");
        verify(page !== null, "the state page should be in the scene");

        game.playerCount = 2;
        game.startLocalGame("Tester");
        tryVerify(function () {
            return hasText(page, "Connecting...");
        }, localGameStartWithinMs);
        tryCompare(game, "connectionState", "connected", localGameStartWithinMs);
        tryVerify(function () {
            return hasText(page, "Connected");
        }, localGameStartWithinMs);
        verify(!hasText(page, "Connecting..."), "the state the connection left behind does not stay on the page");

        game.disconnectAll();
        tryVerify(function () {
            return hasText(page, "Disconnected");
        }, drawerSlideWithinMs);
    }

    // Nothing on the strip pages: the page belongs to the request. A press is what a player would
    // try first, so it is what the case does -- on a page the open request did not bring up.
    function test_theStripCannotPage() {
        const win = createTemporaryObject(windowComponent, testCase);
        verify(win !== null, "the host window should be created");

        const scene = makeScene(win.contentItem);

        game.requestRockPaperScissors(["p1", "p2"], 0);
        verifyOnlyPageIsUp(scene, "rps");

        const tab = findTab(scene, "Action");
        verify(tab !== null, "the strip should name the action page");

        // A press only reaches an item that is on screen, so what this waits for is a rendered
        // frame of it rather than a number of milliseconds that was enough once.
        verify(waitForRendering(tab), "the strip should reach the screen");

        mouseClick(tab);
        compare(scene.activeRequest, "rps", "a press on the strip opens no request");
        verifyOnlyPageIsUp(scene, "rps");
    }

    // The same path with the wait the server sent as 0: the page says there is no limit rather than
    // counting down from zero, and a request stays open past the point a counted wait would have
    // given it up.
    function test_theThrowCountsNothingWhenTheServerSendsNoLimit() {
        const scene = makeScene();

        game.connectOnline("QMdmmUnstartedServer", "Tester");
        verify(bridgeDriver.setRequestTimeoutOnTheMirror(game, 0), "a started bridge has a mirror to configure");

        compare(game.requestTimeoutSeconds, 0, "the bridge reads the no-limit wait the mirror carries");
        tryCompare(scene, "requestTimeoutSeconds", 0);

        game.requestRockPaperScissors(["p1", "p2"], 0);

        compare(scene.throwSecondsLeft, -1, "nothing to count down");
        verify(hasText(scene, "No time limit"));

        // A request that is counted gives up after one second in
        // test_theThrowIsGivenUpWhenItsWaitIsOver, so staying open this long says none counted.
        wait(1200);
        compare(scene.activeRequest, "rps", "a request with no limit stays open");
        compare(scene.throwSent, -1, "and nothing was given up or sent on its behalf");
        compare(scene.throwSecondsLeft, -1, "still nothing counting");

        game.disconnectAll();
    }

    // A server configured with no limit leaves its own timer unarmed, so there is nothing for the
    // page to count down or to run out of.
    function test_theThrowCountsNothingWhenTheServerSetsNoLimit() {
        const scene = makeScene();

        scene.requestTimeoutSeconds = 0;
        game.requestRockPaperScissors(["p1", "p2"], 0);

        compare(scene.throwSecondsLeft, -1, "nothing to count down");
        verify(hasText(scene, "No time limit"));

        // Nothing is counting, so nothing can run out -- and what says so is the page still being
        // up after a wait longer than the one test_theThrowIsGivenUpWhenItsWaitIsOver gives a
        // request it does count: that case sets the limit to one second.
        wait(1200);
        compare(scene.activeRequest, "rps", "a request with no limit stays open");
        compare(scene.throwSent, -1, "and nothing was given up or sent on its behalf");
        compare(scene.throwSecondsLeft, -1, "still nothing counting");
    }

    // The seconds on the page are read off the clock the request arrived at, so what a case can say
    // is that a second having passed leaves one less -- not that some number of ticks happened.
    function test_theThrowCountsTheSecondsDown() {
        const scene = makeScene();

        scene.requestTimeoutSeconds = 3;
        game.requestRockPaperScissors(["p1", "p2"], 0);

        compare(scene.throwSecondsLeft, 3, "the request opens with the whole wait in front of it");
        verify(hasText(scene, "3 s left"));

        // Waiting for the reading rather than for a number of milliseconds: what the page has to do
        // is reach one less, and how soon the event loop lets it is the machine's business.
        tryCompare(scene, "throwSecondsLeft", 2, countdownWithinMs);
        verify(hasText(scene, "2 s left"));
    }

    // The deadline the page keeps is its own. Zero on the countdown is not a connection that broke:
    // the server waits its own timeout plus a grace period, so what the page does at zero is stop
    // waiting and give the round up -- and say so, since a page that vanished without a word reads
    // as exactly the failure this is not.
    function test_theThrowIsGivenUpWhenItsWaitIsOver() {
        const win = createTemporaryObject(windowComponent, testCase);
        verify(win !== null, "the host window should be created");

        const scene = makeScene(win.contentItem);

        game.connectOnline("QMdmmUnstartedServer", "Tester");
        verify(bridgeDriver.watchGiveUps(game), "a started bridge has an agent to read the give-up off");

        // A wait short enough to sit out, on a page whose number is the bridge's: what is under
        // trial is what the page does when the countdown runs out, not how long the server waits.
        scene.requestTimeoutSeconds = 1;
        game.requestRockPaperScissors(["p1", "p2"], 0);
        verifyOnlyPageIsUp(scene, "rps");

        tryCompare(scene, "activeRequest", "", countdownWithinMs);

        compare(bridgeDriver.giveUpCount(), 1, "the page gives the throw up rather than leaving it open");
        compare(scene.throwSecondsLeft, 0, "and the countdown is at its end");
        verifyOnlyPageIsUp(scene, "");
        verify(hasText(scene, "No pick was sent; the server is still waiting on this throw"), "the corner says why the page went away");

        // A request of its own is what takes that line down again: it was about the one before it.
        game.requestRockPaperScissors(["p1", "p2"], 0);
        verify(!hasText(scene, "No pick was sent"), "the next request clears what the deadline said");
    }

    // The whole way out of the throw: one press sends the pick it landed on, and the page stays up
    // with its buttons shut until the next request -- a throw answered twice is a reply the server
    // has no request left for.
    function test_theThrowSendsThePickItWasPressedOn() {
        const win = createTemporaryObject(windowComponent, testCase);
        verify(win !== null, "the host window should be created");

        const scene = makeScene(win.contentItem);

        game.connectOnline("QMdmmUnstartedServer", "Tester");
        verify(bridgeDriver.watchThrowReplies(game), "a started bridge has an agent to read the reply off");

        game.requestRockPaperScissors(["p1", "p2"], 0);
        verifyOnlyPageIsUp(scene, "rps");

        const buttons = findAllByObjectName(scene, "rpsOption");
        compare(buttons.length, 3, "one button per pick");

        // The pick is found by what the button says rather than by where it sits: the case is about
        // the press, not about the order the picks are laid out in.
        let pick = -1;
        for (let i = 0; i < buttons.length; ++i) {
            if (buttons[i].text === "Scissors")
                pick = i;
        }
        verify(pick >= 0, "the page offers the pick the case presses");

        verify(waitForRendering(buttons[pick]), "the pick to press should reach the screen");
        mouseClick(buttons[pick]);

        compare(bridgeDriver.throwReplyCount(), 1, "one press, one reply");
        compare(bridgeDriver.lastThrowReply(), coreEnumValues.rpsScissors, "carrying the pick the press landed on");

        // What the press did to the page: the request stays open on the pick that answered it, and
        // another press at the same spot sends nothing -- that is the lock, and the count above is
        // what it is worth. The buttons and the line then say the same thing on screen.
        compare(scene.activeRequest, "rps", "the page stays up on what it sent");
        compare(scene.throwSent, coreEnumValues.rpsScissors);
        compare(scene.throwSecondsLeft, -1, "an answered request counts nothing down");

        mouseClick(buttons[pick]);
        compare(bridgeDriver.throwReplyCount(), 1, "a second press at the same spot sends nothing");

        verify(hasText(scene, "Sent: Scissors \u2713"), "the page says which pick went out");
        verify(!buttons[pick].enabled, "a sent pick's buttons are shut");

        // The next request is what opens it again: a re-throw can arrive with this page already up,
        // so nothing but the request itself would say the lock is over.
        game.requestRockPaperScissors(["p1", "p2"], 3);
        compare(scene.throwSent, -1, "a new throw starts with nothing sent");
        verify(buttons[pick].enabled, "and its buttons take presses again");
        mouseClick(buttons[pick]);
        compare(bridgeDriver.throwReplyCount(), 2, "the press after it sends again");
    }

    // The other placement a turn can ask for: one point on each row. Kept apart from
    // test_theUpgradePageSpendsEachPointOnARow so that a page which only ever fills its first row,
    // or only ever places a single point, fails in exactly one of them.
    function test_theUpgradePagePlacesAPointOnEachRow() {
        const win = createTemporaryObject(windowComponent, testCase);
        verify(win !== null, "the host window should be created");

        const scene = makeScene(win.contentItem);

        game.connectOnline("QMdmmUnstartedServer", "Tester");
        verify(bridgeDriver.fillRoom(game, 2), "the bridge has a room to fill");
        verify(bridgeDriver.watchUpgradeReplies(game), "a started bridge has an agent to read the reply off");

        // One point on every item on offer is the widest placement a turn can ask for, so the number
        // comes off the offer rather than out of this case: a fresh room holds a player who can
        // still raise all of them.
        const points = game.getUpgradeOptions().length;
        verify(points > 0, "a player with points to spend is offered an item");
        game.requestUpgrade(points);
        verifyOnlyPageIsUp(scene, "upgrade");

        const rows = findAllByObjectName(scene, "upgradeSlotNext");
        compare(rows.length, points, "an item per point");

        const confirm = findByObjectName(scene, "upgradeConfirm");
        verify(confirm !== null, "the page should have its confirm");

        // The rows are all drawn in the frame the request brought up, and that frame is the one
        // wait this case can spend: a scene nothing has touched since draws no frame of its own.
        // Each press below is read back off the count it moves, so a press that landed on another
        // row than the one it aimed at is what fails, not a press that arrived too early.
        verify(waitForRendering(rows[0]), "the first row should reach the screen");

        for (let i = 0; i < rows.length; ++i) {
            mouseClick(rows[i]);
            compare(scene.upgradeCounts[i], 1, "the press puts a point on the row it lands on");
        }
        verify(confirm.enabled, "the last point placed opens the confirm");

        // What each row says on screen, not only what the property behind it holds.
        const counts = findAllByObjectName(scene, "upgradeSlotCount");
        compare(counts.length, rows.length, "a count per row");
        for (let i = 0; i < counts.length; ++i)
            compare(counts[i].text, "1", "the count row " + i + " shows");

        mouseClick(confirm);

        const sent = bridgeDriver.lastUpgradeReply();
        compare(sent.length, points, "one entry per point");
        for (let i = 0; i < sent.length; ++i)
            compare(sent[i], scene.upgradeOptions[i].item, "entry " + i + " names the row it came from");
    }

    // The whole way out of the upgrade page, in the shape the page could not say while a row was a
    // switch: two points on the same item. The core reads a list that names an item once per point,
    // so a row that counts is the only way to put both there. What left the screen is read off the
    // agent, which is where a choice handed over from the page ends.
    function test_theUpgradePageSpendsEachPointOnARow() {
        const win = createTemporaryObject(windowComponent, testCase);
        verify(win !== null, "the host window should be created");

        const scene = makeScene(win.contentItem);

        // A room with this side in it, so the client has items to offer: they are the ones the
        // player holding the points can still raise. Nothing stands behind the socket name, which
        // is the stand-in the other cases that need a started bridge use.
        game.connectOnline("QMdmmUnstartedServer", "Tester");
        verify(bridgeDriver.fillRoom(game, 2), "the bridge has a room to fill");
        verify(bridgeDriver.watchUpgradeReplies(game), "a started bridge has an agent to read the reply off");

        game.requestUpgrade(2);
        verifyOnlyPageIsUp(scene, "upgrade");

        const rows = findAllByObjectName(scene, "upgradeSlotNext");
        compare(rows.length, scene.upgradeOptions.length, "one row per item on offer");
        verify(rows.length > 0, "a player with points to spend is offered an item");

        const confirm = findByObjectName(scene, "upgradeConfirm");
        verify(confirm !== null, "the page should have its confirm");
        verify(!confirm.enabled, "nothing placed, nothing to send");

        // Both points on the first row: a switch would have taken the first point back on the
        // second press, which is the reply this case is about. The one wait is spent here, on the
        // frame the request brought up: it answers off the window's next frame, and a scene that
        // nothing has touched since draws none, so a second wait would sit out its timeout. The
        // presses below each redraw the row they land on, which is why none of them waits.
        verify(waitForRendering(rows[0]), "the row should reach the screen");
        mouseClick(rows[0]);
        compare(scene.upgradeCounts[0], 1, "one press, one point");
        verify(!confirm.enabled, "a point still unspent keeps the confirm off");
        mouseClick(rows[0]);
        compare(scene.upgradeCounts[0], 2, "the second press adds to the row");
        verify(confirm.enabled, "every point placed opens the confirm");

        // The other rows have nothing left to take, so the reply cannot come out longer than the
        // request asked for: the points are all spoken for.
        for (let i = 1; i < rows.length; ++i)
            mouseClick(rows[i]);
        for (let i = 1; i < rows.length; ++i)
            compare(scene.upgradeCounts[i], 0, "a row with no point left to give stays at none");

        mouseClick(confirm);

        const sent = bridgeDriver.lastUpgradeReply();
        compare(sent.length, 2, "one entry per point");
        compare(sent[0], scene.upgradeOptions[0].item, "the item both points went to");
        compare(sent[1], scene.upgradeOptions[0].item, "named again for the second point");
    }

    // The wait ring round this side's token reads the same countdown the dock's line does: the
    // seconds are one reading (throwSecondsLeft), handed to the field as the share of the wait
    // that is left. When the line says one second less, the ring shows one second less.
    function test_theWaitRingReadsTheSameCountdownAsTheDock() {
        const win = createTemporaryObject(windowComponent, testCase);
        verify(win !== null, "the host window should be created");
        verify(waitForRendering(win.contentItem), "the window should reach the screen");
        game.connectOnline("QMdmmUnstartedServer", "Tester");
        verify(bridgeDriver.fillRoom(game, 4), "the bridge has a room to fill");
        const scene = makeScene(win.contentItem);
        tryVerify(function () {
            return tokenFor(scene, game.localName) !== null && tokenFor(scene, "Seat 2") !== null;
        }, tokensWithinMs, "the seats arrive on the field");

        const mine = tokenFor(scene, game.localName);
        const other = tokenFor(scene, "Seat 2");
        const ticks = findAllByObjectName(mine, "waitRingTick");
        verify(ticks.length > 0, "the wait ring is drawn with ticks");

        scene.requestTimeoutSeconds = 3;
        game.requestRockPaperScissors([game.localName, "Seat 2"], 0);

        verify(mine.waiting, "the wait ring is on for this side while its throw waits for an answer");
        verify(!other.waiting, "and not on another seat");
        near(mine.waitFraction, 1, 0.000001, "the whole wait is left when the request opens");
        verify(hasText(scene, "3 s left"), "the dock says the whole wait is left");
        compare(brightTicks(mine), ticks.length, "the ring shows the whole wait");

        tryCompare(scene, "throwSecondsLeft", 2, countdownWithinMs);
        verify(hasText(scene, "2 s left"), "the dock has ticked to one second less");
        near(mine.waitFraction, 2 / 3, 0.000001, "the ring is at the share the same countdown leaves");
        compare(brightTicks(mine), Math.ceil(ticks.length * 2 / 3), "and shows that many ticks of the wait");

        // A request that stops waiting takes the ring down with the page.
        game.requestWithdrawn();
        verify(!mine.waiting, "the wait ring goes with the request it was waiting on");

        // With no limit the server sets nothing to count, so the ring shows the whole wait while
        // the dock says there is no limit.
        scene.requestTimeoutSeconds = 0;
        game.requestRockPaperScissors([game.localName, "Seat 2"], 0);
        verify(mine.waiting, "the ring is still on while the request is open");
        near(mine.waitFraction, 1, 0.000001, "and shows the whole of a wait with no limit");
        verify(hasText(scene, "No time limit"), "while the dock says there is nothing to count");
        game.requestWithdrawn();
        game.disconnectAll();
    }

    // The number the throw's countdown counts from is the wait the server sent with the session
    // configuration: the bridge reads it off the room mirror and the scene counts down from the
    // bridge's number. A server configured with another wait is what this case puts on the mirror;
    // the bridge holds no copy of the default of its own.
    function test_theWaitTheThrowCountsIsTheServersOwn() {
        const scene = makeScene();

        game.connectOnline("QMdmmUnstartedServer", "Tester");
        verify(bridgeDriver.setRequestTimeoutOnTheMirror(game, 45), "a started bridge has a mirror to configure");

        compare(game.requestTimeoutSeconds, 45, "the bridge reads the wait the mirror carries");
        tryCompare(scene, "requestTimeoutSeconds", 45);

        game.requestRockPaperScissors(["p1", "p2"], 0);
        compare(scene.throwSecondsLeft, 45, "the request opens with the whole wait in front of it");
        verify(hasText(scene, "45 s left"));

        game.disconnectAll();
    }

    // The press that gives the negotiation up in one go: the reply leaves each row at pass, and
    // the core reads a reply short of the selections the request named as a round thrown away.
    function test_theYieldSendsAPassForEachSelection() {
        const win = createTemporaryObject(windowComponent, testCase);
        verify(win !== null, "the host window should be created");

        const scene = makeScene(win.contentItem);

        game.connectOnline("QMdmmUnstartedServer", "Tester");
        verify(bridgeDriver.watchOrderReplies(game), "a started bridge has an agent to read the reply off");

        // A request naming more than one selection, so a yield that answered with a single 0
        // would come back short of what the core accepts.
        game.requestActionOrder([3, 4], 5, 2);
        verifyOnlyPageIsUp(scene, "order");

        const yieldButton = findByObjectName(scene, "orderYield");
        verify(yieldButton !== null, "the page should have its yield");
        verify(waitForRendering(yieldButton), "the yield should reach the screen");
        mouseClick(yieldButton);

        const sent = bridgeDriver.lastOrderReply();
        compare(sent.length, 2, "the reply carries one entry per selection");
        compare(sent[0], 0, "a selection left at pass, as the 0 the core reads");
        compare(sent[1], 0, "and the selection beside it too");
        compare(scene.activeRequest, "", "the request goes down with the press");
        verifyOnlyPageIsUp(scene, "");
    }

    function test_upgradeResultIsLogged() {
        const scene = makeScene();

        // All three upgrade items, for the same reason.
        game.upgradeResult({
                               "p1": [0, 1, 2]
                           });

        compare(scene.matchLog.length, 1);
        compare(scene.matchLog[0], "Upgrades: p1 (knife damage, horse damage, max HP)");
    }

    // The token the scene's field draws for one seat, by the name the room gave that seat.
    function tokenFor(scene, seatName) {
        const tokens = findAllByObjectName(scene, "playerToken");
        for (let i = 0; i < tokens.length; ++i) {
            const token = tokens[i];
            if (token.player !== null && token.player !== undefined && token.player.objectName === seatName)
                return token;
        }
        return null;
    }

    // Exactly one drawer page up, the one the open drawer names: a second press that closes the
    // drawer leaves none, and a press on another tab closes the page that was out.
    function verifyOnlyDrawerIsUp(scene, page) {
        const pages = ["record", "chat", "state"];
        for (let i = 0; i < pages.length; ++i) {
            const item = findByObjectName(scene, pages[i] + "Page");
            verify(item !== null, pages[i] + " page should be in the drawers");
            compare(item.visible, pages[i] === page, pages[i] + " page");
        }
    }

    // Exactly one page up, the one the open request belongs to: a dock that left the previous
    // page behind would stack two of them, and one that showed none would answer nothing.
    function verifyOnlyPageIsUp(scene, page) {
        const pages = ["rps", "order", "action", "upgrade"];
        for (let i = 0; i < pages.length; ++i) {
            const item = findByObjectName(scene, pages[i] + "Page");
            verify(item !== null, pages[i] + " page should be in the dock");
            compare(item.visible, pages[i] === page, pages[i] + " page");
        }
    }

    name: "GameScene"

    Component {
        id: signalSpyComponent

        SignalSpy {
        }
    }

    // A scene that is handed a size of its own, for the cases that read where it put things.
    Component {
        id: sizedHostComponent

        Item {
        }
    }

    // A window of the size the scene is drawn at, for the case that presses something.
    Component {
        id: windowComponent

        Window {
            height: 1024
            visible: true
            width: 1820
        }
    }
}
