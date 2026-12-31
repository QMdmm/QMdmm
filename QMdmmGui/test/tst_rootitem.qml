// SPDX-License-Identifier: AGPL-3.0-or-later

import QtQuick 2.15
import QtTest 1.2

// Navigation smoke test for RootItem, the page holder the application's window is built on.
//
// RootItem owns the one authority for which scene is on screen (its `page`, with "start",
// "connect" and "game") and reads game.gameState into it in one place. These cases drive the real
// page holder over the real bridge the smoke suite hands the scenes: the route a player takes
// from the start page through the connect form into a local match, the confirmation before a
// disconnect, and what a page that has been left does with a request that arrives afterwards.
//
// Like tst_scene.qml and tst_gamescene.qml, the scenes are loaded from the source tree (the
// QMdmm.Gui module resource lives in the QMdmm6 executable, which this test does not link), and
// the client is read through the `game` context property tst_qmdmmgui.cpp installs the way
// MainWindow does.
TestCase {
    id: testCase

    // A press that lands within the platform's double click interval of the one before it is read
    // as the second half of a double click, which is not a press. The cases below press several
    // buttons one after another, so presses on the same spot are kept this far apart. The interval
    // is the platform's setting, so this is a margin over its default rather than a time anything
    // here takes.
    readonly property int betweenPresses: 700

    // What the local game the page holder is attached to is given to fill its seats and reach
    // "playing", in milliseconds. The cases in tst_gamescene.qml wait the same reading and carry
    // the suite times it was chosen from: the gui smoke suite read 49.82 s (ubuntu-latest
    // MinSizeRel) to 296.91 s (windows-latest Debug) across the cells of run 52302510270.
    readonly property int localGameStartWithinMs: 15000

    function findButtonByText(root, text) {
        for (let i = 0; i < root.children.length; ++i) {
            const c = root.children[i];
            if (c.text === text)
                return c;
            const found = findButtonByText(c, text);
            if (found !== null)
                return found;
        }
        return null;
    }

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

    function makeRoot(win) {
        const comp = Qt.createComponent(Qt.resolvedUrl("../qml/RootItem.qml"));
        tryCompare(comp, "status", Component.Ready);
        verify(comp.status === Component.Ready, "RootItem should load");

        const root = createTemporaryObject(comp, win.contentItem);
        verify(root !== null, "RootItem should instantiate");
        return root;
    }

    // The route a player takes, in one run: Start -> Connect -> Back -> Connect -> Lobby ->
    // Playing -> GameOver -> Start. What each step reads is which scene is on screen and what the
    // bridge's state is; the page history is recorded off the authority itself (pageChanged), so
    // a flash back to another page between two steps is a recorded value that is not in the list.
    function test_thePagesFollowTheGameWithoutFlashingBack() {
        const win = createTemporaryObject(windowComponent, testCase);
        verify(win !== null, "the host window should be created");

        game.setProgramPaths("", "");
        game.playerCount = 2;

        const root = makeRoot(win);
        const history = [];
        root.pageChanged.connect(function () {
            history.push(root.page);
        });

        verifyPage(root, "start");

        const startButton = findButtonByText(findByObjectName(root, "startScene"), "Start game");
        verify(startButton !== null, "the start scene should offer Start game");
        verify(waitForRendering(startButton), "the start scene should reach the screen");
        mouseClick(startButton);
        verifyPage(root, "connect");
        compare(history.length, 1, "one page change so far");
        compare(history[0], "connect");

        const backButton = findButtonByText(findByObjectName(root, "connectScene"), "Back");
        verify(backButton !== null, "the connect scene should offer Back");
        verify(waitForRendering(backButton), "the connect scene should reach the screen");
        wait(betweenPresses);
        mouseClick(backButton);
        verifyPage(root, "start");
        compare(history.length, 2, "a second page change");
        compare(history[1], "start");

        wait(betweenPresses);
        mouseClick(startButton);
        verifyPage(root, "connect");
        compare(history.length, 3);

        const startLocal = findButtonByText(findByObjectName(root, "connectScene"), "Start local game");
        verify(startLocal !== null, "the connect scene should offer Start local game");
        wait(betweenPresses);
        mouseClick(startLocal);

        // The bridge moves to Lobby inside the call the press makes, and the page follows it from
        // the one place that reads the state.
        compare(game.gameState, "lobby");
        verifyPage(root, "game");
        compare(history.length, 4);
        compare(history[3], "game");

        tryCompare(game, "gameState", "playing", localGameStartWithinMs);
        verifyPage(root, "game");
        compare(history.length, 4, "the page does not move while the match starts");
        const gameScene = findByObjectName(root, "gameScene");

        // Disconnect asks first: the box is up, the match is still on, and nothing has left yet.
        const confirm = findByObjectName(root, "disconnectConfirm");
        verify(confirm !== null, "the page holder should carry the disconnect confirmation");
        verify(!confirm.visible, "the confirmation starts down");

        const disconnectButton = findByObjectName(gameScene, "disconnectButton");
        verify(disconnectButton !== null, "the game scene should offer Disconnect");
        verify(waitForRendering(disconnectButton), "the disconnect button should reach the screen");
        mouseClick(disconnectButton);

        verify(confirm.visible, "a press on Disconnect brings the confirmation up");
        compare(game.gameState, "playing", "nothing is disconnected while the confirmation is up");
        verifyPage(root, "game");
        compare(history.length, 4, "asking to leave moves no page");

        // Cancelling puts the box away and leaves the match as it was.
        const cancelButton = findByObjectName(root, "cancelDisconnect");
        verify(cancelButton !== null, "the confirmation should offer Cancel");
        verify(waitForRendering(cancelButton), "the cancel button should reach the screen");
        mouseClick(cancelButton);

        verify(!confirm.visible, "Cancel puts the confirmation away");
        compare(game.gameState, "playing", "the match is still on after Cancel");
        verifyPage(root, "game");
        compare(history.length, 4);

        // The end of the match stays on the game page: gameover is still a game on screen, and
        // nothing pops back to the start page on the way to it.
        verify(bridgeDriver.endTheMatch(game, [game.localName]), "a started bridge has an agent to raise the end on");
        compare(game.gameState, "gameover");
        verifyPage(root, "game");
        compare(history.length, 4, "the end of the match moves no page");

        // A request that is open when the player leaves comes down with the page.
        game.requestAction(1);
        compare(gameScene.activeRequest, "action", "a request reaches the page while the game is on screen");

        wait(betweenPresses);
        mouseClick(disconnectButton);
        verify(confirm.visible, "Disconnect asks again after the match is over");
        compare(game.gameState, "gameover");
        verifyPage(root, "game");
        compare(history.length, 4, "asking again moves no page");

        const confirmButton = findByObjectName(root, "confirmDisconnect");
        verify(confirmButton !== null, "the confirmation should offer Disconnect");
        verify(waitForRendering(confirmButton), "the confirm button should reach the screen");
        mouseClick(confirmButton);

        compare(game.gameState, "start");
        verify(!confirm.visible, "confirming puts the confirmation away");
        verifyPage(root, "start");
        compare(history.length, 5, "leaving is the one page change back");
        compare(history[4], "start");
        compare(gameScene.activeRequest, "", "the open request goes down with the page");

        // The page that has been left no longer takes requests: a throw, an action-order request,
        // an action request and an upgrade request are sent while it is off screen, and none of
        // them opens anything on it.
        game.requestRockPaperScissors(["p1", "p2"], 0);
        game.requestActionOrder([1, 2], 3, 1);
        game.requestAction(1);
        game.requestUpgrade(1);
        compare(gameScene.activeRequest, "");
        compare(gameScene.throwSecondsLeft, -1, "no countdown starts on a page that has left");
        compare(history.length, 5, "requests move no page");
    }

    // Exactly one scene is on screen, the one the page holder names: the start, connect and game
    // scenes read the one authority, so a flag turning a scene on by itself shows up here as more
    // than one scene up at once.
    function verifyPage(root, page) {
        compare(root.page, page, "the page holder names the page");
        compare(findByObjectName(root, "startScene").visible, page === "start", "start scene");
        compare(findByObjectName(root, "connectScene").visible, page === "connect", "connect scene");
        compare(findByObjectName(root, "gameScene").visible, page === "game", "game scene");
    }

    name: "RootItem"

    Component {
        id: windowComponent

        Window {
            height: 1024
            visible: true
            width: 1820
        }
    }
}
