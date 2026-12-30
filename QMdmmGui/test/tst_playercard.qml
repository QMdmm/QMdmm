// SPDX-License-Identifier: AGPL-3.0-or-later

import QtQuick 2.15
import QtTest 1.2

// Guards the player card: the agent-state line, which turns the state mask (Data::AgentState:
// online / bot / managed) into words -- the card is the only place in the GUI where it does, and
// the managed flag in particular has nothing else on screen -- the one control the card carries,
// the managed switch on your own card, and the cover it puts over a player who has died.
//
// Like tst_scene.qml, the card is loaded from the source tree (the QMdmm.Gui module resource
// lives in the QMdmm6 executable, which this test does not link) and reads the client through
// the `game` context property that tst_qmdmmgui.cpp installs the same way MainWindow does. The
// player is a plain object in the state-line and switch cases, which only read properties off
// it; the cover case and the binding on `alive` take a seat out of the room mirror so that
// changes are announced.
//
// The switch cases need the card on screen -- a hidden toggle is not a control -- so those run
// in a window of their own with the window shown, the way tst_statusbar.qml does it.
TestCase {
    id: testCase

    // What a card is given to show a binding recomputed from the health the case just wrote, in
    // milliseconds. The reading follows the health on the next turn of the event loop;
    // test_aBindingOnAliveFollowsTheHealth and test_theCoverFollowsTheHealth read 0.001 and
    // 0.018 s on a development tree. The runner prints no per-case time, just the suite line:
    // the gui smoke suite read 49.82 s (ubuntu-latest MinSizeRel) to 296.91 s (windows-latest
    // Debug) across the cells of run 52302510270. Fifteen seconds is far above a turn of the
    // loop.
    readonly property int bindingUpdateWithinMs: 15000

    // The card the switch case drives. GameScene binds its cards to the bridge's map, so this one
    // is bound the same way: the card reads whatever the server last broadcast rather than the
    // value it was born with, and the switch is what shows the difference.
    property var cardUnderTest: null

    // What a local game the card case drives is given to reach the bridge's state map, in
    // milliseconds. test_theSwitchDeclaresTheFlagToTheServer reads 1.554 s on a development
    // tree; the runner prints no per-case time, and the gui smoke suite read 49.82 to 296.91 s
    // across the cells of run 52302510270. Fifteen seconds is several times the local reading.
    readonly property int localGameStartWithinMs: 15000

    function cleanup() {
        // The switch case drives the engine's own client (the `game` context property), shared
        // with the other cases: drop the connection and leave it idle behind us.
        cardUnderTest = null;
        aliveProbe.seat = null;
        game.disconnectAll();
    }

    function expectStateText(agentState, expected) {
        const card = makeCard(agentState);
        verify(hasText(card, expected), "state " + agentState + " should read as '" + expected + "'");
    }

    // The switch stays in the object tree on a card it is not for, so what is looked for is a
    // switch that is on screen.
    function findToggle(root) {
        for (let i = 0; i < root.children.length; ++i) {
            const c = root.children[i];
            if (c.objectName === "managedToggle" && c.visible)
                return c;
            const found = findToggle(c);
            if (found !== null)
                return found;
        }
        return null;
    }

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

    // The same walk, stopping at anything that is not on screen: what a case is after here is what
    // a player sitting in front of the window would read, and the card keeps a good deal of itself
    // in the tree while hiding it.
    function hasVisibleText(root, text) {
        for (let i = 0; i < root.children.length; ++i) {
            const c = root.children[i];
            if (!c.visible)
                continue;
            if (c.text === text)
                return true;
            if (hasVisibleText(c, text))
                return true;
        }
        return false;
    }

    function makeCard(agentState, you, host, player) {
        const comp = Qt.createComponent(Qt.resolvedUrl("../qml/PlayerCard.qml"));
        tryCompare(comp, "status", Component.Ready);
        verify(comp.status === Component.Ready, "PlayerCard should load");

        const card = createTemporaryObject(comp, host === undefined ? testCase : host, {
                                               agentState: agentState,
                                               displayName: "P1",
                                               player: player === undefined ? plainPlayer() : player,
                                               you: you === true
                                           });
        verify(card !== null, "PlayerCard should instantiate");
        return card;
    }

    // Something for the card to live in that is on screen: a window of its own, since the test
    // case itself is not visible.
    function makeHost() {
        const win = createTemporaryObject(windowComponent, testCase);
        verify(win !== null, "the host window should be created");

        const host = createTemporaryObject(hostComponent, win.contentItem);
        verify(host !== null, "the host item should be created");
        return host;
    }

    // The card reads the player it is handed and writes nothing back, so the cases about the state
    // line and the switch pass a plain object. The cases about calculated properties -- the cover
    // and the binding on `alive` -- need a player that announces its own changes, so they take a
    // real one out of the room mirror.
    function plainPlayer() {
        return {
            "dead": false,
            "hasHorse": false,
            "hasKnife": false,
            "hp": 10,
            "maxHp": 20,
            "place": 0,
            "upgradePoint": 0
        };
    }

    function test_aBindingOnAliveFollowsTheHealth() {
        // `alive` is calculated from `hp` just as `dead` is, and a binding on it moves only if the
        // property reports the health. The probe below binds it to a seat taken out of the room
        // mirror, the way the cover case does; a plain object announces nothing. The reading
        // follows the health on the next turn of the event loop and the bound is far above that
        // turn, so a property that stopped reporting reads as a binding that never moved.
        game.connectOnline("QMdmmUnstartedServer", "Tester");
        verify(bridgeDriver.fillRoom(game, 2), "the bridge has a room to fill");

        const player = game.players[0];
        verify(player.hp > 0, "a seat starts with health");
        aliveProbe.seat = player;
        verify(aliveProbe.alive, "a seat with health reads alive");

        player.hp = 0;
        tryVerify(function () {
            return !aliveProbe.alive;
        }, bindingUpdateWithinMs, "the binding recomputes once the health reaches zero");
    }

    function test_eachStateBitIsSpelledOut() {
        // One case per bit, with both readings of the online bit: a bit the wire sets has to
        // show up, and a bit it does not set must not be invented. The state is read off the
        // rendered card, not off the mapping, so the binding is on trial too.
        expectStateText(0x00, "Offline");
        expectStateText(0x10, "Online");
        expectStateText(0x08, "Offline, Managed");
        expectStateText(0x11, "Online, Bot");
        expectStateText(0x18, "Online, Managed");
        expectStateText(0x19, "Online, Bot, Managed");
    }

    function test_theCoverFollowsTheHealth() {
        // The cover over a dead player reads `dead`, which the engine calculates from `hp` -- a
        // calculated property moves a binding only if it carries a notify signal, and what is read
        // here is the screen, not the property. The seat comes out of the room mirror because that
        // is what a card in a running game is handed; the plain object the state-line and switch
        // cases pass announces nothing, so it could not tell a binding that follows the health from
        // one that never moves. The reading follows the health on the next turn of the event loop
        // and the bound is far above that turn, so a cover that stopped following reads as the
        // wrong card rather than as a slow machine.
        game.connectOnline("QMdmmUnstartedServer", "Tester");
        verify(bridgeDriver.fillRoom(game, 2), "the bridge has a room to fill");

        const player = game.players[0];
        verify(player.hp > 0, "a seat starts with health");
        const card = makeCard(0x10, true, makeHost(), player);
        verify(!hasVisibleText(card, "Out"), "a player with health wears no cover");

        player.hp = 0;
        tryVerify(function () {
            return hasVisibleText(card, "Out");
        }, bindingUpdateWithinMs, "the cover comes up once the health reaches zero");
    }

    function test_theManagedSwitchIsOnlyOnYourOwnOnlineCard() {
        // Two gates on the switch, one reading each: only your own card carries it -- nobody
        // hands another player over -- and only while that player is online, since the
        // declaration a click makes has nowhere to travel from an offline card. The last two
        // readings are the flag itself: the fill follows the state, not the click.
        const host = makeHost();

        const mine = makeCard(0x10, true, host);
        verify(findToggle(mine) !== null, "your own online card carries the switch");
        verify(!mine.managed, "an unmanaged player's switch reads as off");

        const shut = makeCard(0x18, true, host);
        verify(findToggle(shut) !== null, "the switch stays on a managed card");
        verify(shut.managed, "a managed player's switch reads as on");
        verify(hasText(shut, "Online, Managed"));

        const notMine = makeCard(0x10, false, host);
        verify(findToggle(notMine) === null, "another player's card does not carry it");

        const offline = makeCard(0x00, true, host);
        verify(findToggle(offline) === null, "an offline card does not carry it");
    }

    function test_theSwitchDeclaresTheFlagToTheServer() {
        // The whole path, from the click on: the card asks the bridge to declare the flag, and the
        // server reports the new state back. The map the card reads follows that report, so the
        // flip reaches the card when the round trip comes back; the wait is what lets it, and a
        // card that ignored the report would stay red here.
        game.playerCount = 2;
        game.startLocalGame("Tester");
        tryVerify(function () {
            return game.agentStates[game.localName] === 0x10;
        }, localGameStartWithinMs);

        cardUnderTest = makeCard(0x10, true, makeHost());
        verify(waitForRendering(cardUnderTest), "the card should reach the screen");
        verify(findToggle(cardUnderTest) !== null, "your own online card carries the switch");
        verify(!cardUnderTest.managed, "the switch starts off");

        mouseClick(findToggle(cardUnderTest));
        tryVerify(function () {
            return game.agentStates[game.localName] === 0x18;
        }, localGameStartWithinMs, "the map follows the server's report of the click");
        verify(cardUnderTest.managed, "and the switch is on it");

        // And back, on a card that by now reads the flag as on: the same switch has to ask for it
        // off. The wait keeps the second click from being read as a double click on the first one.
        wait(700);
        mouseClick(findToggle(cardUnderTest));
        tryVerify(function () {
            return game.agentStates[game.localName] === 0x10;
        }, localGameStartWithinMs, "the map follows the server's report of the click off");
        verify(!cardUnderTest.managed, "and the switch is off it");
    }

    name: "PlayerCard"

    // See the header: the switch cases assert on what is on screen.
    when: windowShown

    Binding {
        property: "agentState"
        target: cardUnderTest
        value: game.agentStates[game.localName]
        when: cardUnderTest !== null
    }

    Component {
        id: windowComponent

        Window {
            height: 1024
            visible: true
            width: 1024
        }
    }

    Component {
        id: hostComponent

        Item {
            anchors.fill: parent
        }
    }

    QtObject {
        id: aliveProbe

        readonly property bool alive: seat !== null && seat.alive
        property var seat
    }
}
