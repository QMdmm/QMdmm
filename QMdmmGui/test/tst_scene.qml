// SPDX-License-Identifier: AGPL-3.0-or-later

import QtQuick 2.15
import QtTest 1.2

// Interaction smoke test for the QML scenes and the button they are built from: loads the real
// StartScene from the source tree (exercising its `import "."` Button import, which the app
// relies on) and verifies the scene's button wiring -- triggering the "Start game" button must
// emit the scene's startGameClicked signal that RootItem connects to the connect scene.
//
// The button cases need the button on screen, so those run in a window of their own, the way
// tst_playercard.qml does it.
TestCase {
    id: testCase

    // A press that lands within the platform's double click interval of the one before it is
    // read as the second half of a double click, and a double click is not a press: the cases
    // below are about single presses, so they have to be separated by more than that interval.
    // The interval is the platform's -- a system setting the user can raise -- so this is a
    // margin over its default rather than a time anything here takes.
    readonly property int betweenPresses: 700

    // The Chinese the translation file carries for the captions this form is built out of, spelt
    // as escapes so that this file stays pure ASCII and the case does not need the .qm to be
    // built. What the layout has to survive is the length of those wordings, not their meaning.
    // The count line is left out: it is the same short line in both languages, and it is spliced
    // together -- `qsTr("Players: ") + game.playerCount` -- rather than being one string a table
    // like this could hold.
    function chineseCaptions() {
        return {
            "Back": "\u8fd4\u56de",
            "Connect": "\u8fde\u63a5",
            "Connect Game": "\u8fde\u63a5\u6e38\u620f",
            "Local play (in-process server + bots fill the room)":
            "\u672c\u5730\u5bf9\u6218\uff08\u8fdb\u7a0b\u5185\u670d\u52a1\u5668 + \u673a\u5668\u4eba\u586b\u6ee1\u623f\u95f4\uff09",
            "Online mode (connect to an external server, e.g. qmdmm://host:6366)":
            "\u5728\u7ebf\u6a21\u5f0f\uff08\u8fde\u63a5\u5916\u90e8\u670d\u52a1\u5668\uff0c\u5982 qmdmm://host:6366\uff09",
            "Start local game": "\u5f00\u59cb\u672c\u5730\u6e38\u620f",
            "Your name": "\u4f60\u7684\u540d\u5b57"
        };
    }

    // The outermost item carrying a text, per branch: a button's own `text` is an alias for its
    // label's, so counting both would read every button as something drawn over itself.
    function collectTexts(root, out, anAncestorHasText) {
        for (var i = 0; i < root.children.length; ++i) {
            var child = root.children[i];
            var hasText = child.text !== undefined;
            if (hasText && !anAncestorHasText)
                out.push(child);
            collectTexts(child, out, anAncestorHasText || hasText);
        }
        return out;
    }

    function findButtonByText(root, text) {
        for (var i = 0; i < root.children.length; ++i) {
            var c = root.children[i];
            if (c.text === text)
                return c;
            var found = findButtonByText(c, text);
            if (found)
                return found;
        }
        return null;
    }

    // The panel carries a name of its own so that a case can tell which rectangle the form is
    // drawn in; the sections inside it are found through it.
    function findByName(root, name) {
        if (root.objectName === name)
            return root;
        for (var i = 0; i < root.children.length; ++i) {
            var found = findByName(root.children[i], name);
            if (found !== null)
                return found;
        }
        return null;
    }

    function makeButton(host) {
        var comp = Qt.createComponent(Qt.resolvedUrl("../qml/Button.qml"));
        tryCompare(comp, "status", Component.Ready);
        verify(comp.status === Component.Ready, "Button should load");

        var button = createTemporaryObject(comp, host, {
                                               height: 80,
                                               text: "Do it",
                                               width: 200,
                                               x: 200,
                                               y: 200
                                           });
        verify(button !== null, "Button should instantiate");
        return button;
    }

    // The scene is loaded into a window of the size asked for rather than under the case's own
    // root: an item there is never shown, and an unshown column never places its sections.
    function makeConnectScene(windowWidth, windowHeight) {
        var win = createTemporaryObject(windowComponent, testCase, {
                                            height: windowHeight,
                                            width: windowWidth
                                        });
        verify(win !== null, "the host window should be created");

        var host = createTemporaryObject(hostComponent, win.contentItem);
        verify(host !== null, "the host item should be created");

        var comp = Qt.createComponent(Qt.resolvedUrl("../qml/ConnectScene.qml"));
        tryCompare(comp, "status", Component.Ready);
        verify(comp.status === Component.Ready, "ConnectScene should load");

        var scene = createTemporaryObject(comp, host);
        verify(scene !== null, "ConnectScene should instantiate");

        // The column places its sections on the frame after the scene appears, so what this waits
        // for is that frame and not a span of time long enough to hold it on the machine the span
        // was picked on. The wait sits in the factory because the form it hands out is then one
        // that has been placed already: a case cannot measure it before the frame it needed.
        verify(waitForRendering(scene), "the form should reach the screen");
        return scene;
    }

    function makeHost() {
        var win = createTemporaryObject(windowComponent, testCase);
        verify(win !== null, "the host window should be created");

        var host = createTemporaryObject(hostComponent, win.contentItem);
        verify(host !== null, "the host item should be created");
        return host;
    }

    function overlaps(a, b) {
        return a.x < b.x + b.width && b.x < a.x + a.width && a.y < b.y + b.height && b.y < a.y + a.height;
    }

    function rectOf(item, root) {
        var corner = item.mapToItem(root, 0, 0);
        return Qt.rect(corner.x, corner.y, item.width, item.height);
    }

    // Replaces every caption the table carries with its Chinese, and answers with the wordings it
    // never found: a caption renamed in the form leaves one behind, and the case would otherwise go
    // on measuring a form it only half translated.
    function replaceCaptionsWithChinese(root) {
        var captions = chineseCaptions();
        var left = Object.keys(captions).length;
        var texts = collectTexts(root, []);
        for (var i = 0; i < texts.length; ++i) {
            var chinese = captions[texts[i].text];
            if (chinese === undefined)
                continue;
            texts[i].text = chinese;
            --left;
        }
        return left;
    }

    // The Chinese above fits -- it is more compact than the English it replaces, which is why the
    // layout cannot be judged by the wordings in the tree alone. A translation written later can be
    // longer than the English, so this case hands the form one that is longer than the panel is
    // wide: it has to wrap and the form has to grow.
    function test_aCaptionLongerThanTheRoomWrapsInsideThePanel() {
        var scene = makeConnectScene(1024, 700);

        var caption = null;
        var linesTheEnglishTakes = 0;
        var texts = collectTexts(scene, []);
        for (var i = 0; i < texts.length; ++i) {
            if (String(texts[i].text).indexOf("Online mode") !== 0)
                continue;
            caption = texts[i];
            linesTheEnglishTakes = texts[i].lineCount;
        }
        verify(caption !== null, "the online caption should be there");

        caption.text = "A wording longer than the panel is wide stands in for a translation that outgrew "
                + "the English it replaced, and the form has to hold what it wrapped into without " + "letting it run on past the edge of the panel it is drawn on.";

        // The form re-places its sections on the frame after the caption grows: until that frame
        // the caption is already as tall as what it wrapped into while the row below it still sits
        // where the old height put it. So the frame is the thing to wait for, and holding that long
        // is enough -- one frame is what the re-placing takes, on any machine.
        verify(waitForRendering(caption), "the caption should reach the screen");

        verifyTheFormFitsInsideThePanel(scene);

        // What it wrapped into is still one caption: the outline check above would also hold for a
        // caption that was cut short, which is not the same thing as one that was given room.
        // The reading is the line count against the English's, not a multiple of its height: how
        // much room a line takes and where this wording falls over are for the platform's fonts to
        // say, so the count is what carries from one of them to the next.
        verify(caption.lineCount > linesTheEnglishTakes, "the longer wording should wrap into more lines than the one it replaced: " + caption.lineCount + " against "
               + linesTheEnglishTakes);
    }

    // `enabled` is Item's own -- the button does not carry a flag of its own name -- and a
    // button that has nothing to offer is dimmed and takes no press.
    function test_aDisabledButtonTakesNoPress() {
        var button = makeButton(makeHost());

        var spy = createTemporaryObject(signalSpyComponent, testCase, {
                                            target: button,
                                            signalName: "clicked"
                                        });

        // A press has to reach a button that is on screen, so what this waits for is a rendered
        // frame of it rather than a number of milliseconds that was enough once.
        verify(waitForRendering(button), "the button should reach the screen");
        verify(button.enabled, "a button starts out enabled");
        verify(button.opacity === 1, "an enabled button is not dimmed");
        mouseClick(button);
        compare(spy.count, 1, "an enabled button takes the press");

        button.enabled = false;
        verify(button.opacity < 1, "a disabled button is dimmed");

        wait(betweenPresses);
        mouseClick(button);
        compare(spy.count, 1, "a disabled button takes no press");
    }

    function test_startSceneStartGameButton() {
        var comp = Qt.createComponent(Qt.resolvedUrl("../qml/StartScene.qml"));
        tryCompare(comp, "status", Component.Ready);
        verify(comp.status === Component.Ready, "StartScene should load");

        var scene = createTemporaryObject(comp, testCase);
        verify(scene !== null);

        var spy = createTemporaryObject(signalSpyComponent, testCase, {
                                            target: scene,
                                            signalName: "startGameClicked"
                                        });

        var button = findButtonByText(scene, "Start game");
        verify(button !== null, "Start game button should exist");

        // Emit the button's clicked signal (what its MouseArea does on a real
        // click) and assert the scene forwards it as startGameClicked.
        button.clicked();
        compare(spy.count, 1, "clicking Start game should emit startGameClicked");
    }

    // The button is drawn where it stands (see ../qml/Button.qml): the shape is the button, so
    // the rectangle that takes a click is the rectangle that is on screen. A press just past
    // an edge has to reach nothing -- the button this replaced was an image with rounded
    // corners inside a square hit area, and took presses over the corners.
    function test_theButtonTakesAPressOnlyInsideItsOwnOutline() {
        var button = makeButton(makeHost());

        var spy = createTemporaryObject(signalSpyComponent, testCase, {
                                            target: button,
                                            signalName: "clicked"
                                        });

        verify(waitForRendering(button), "the button should reach the screen");
        mouseClick(button);
        compare(spy.count, 1, "a press on the button itself reaches it");

        wait(betweenPresses);
        mouseClick(button, button.width + 2, button.height / 2);
        compare(spy.count, 1, "a press past the right edge reaches nothing");

        wait(betweenPresses);
        mouseClick(button, button.width / 2, button.height + 2);
        compare(spy.count, 1, "a press below the bottom edge reaches nothing");
    }

    // The window the application starts in, and the smallest one it allows. `main.qml` holds the
    // logical height at 1024 whatever the window is, so a smaller window draws the same scene
    // scaled down and wider; hosting the scene at those sizes is the stricter reading, and the
    // 1024x700 one is what the form has to survive.
    function test_theConnectFormFitsInsideItsPanel() {
        var wide = makeConnectScene(1280, 800);
        verifyTheFormFitsInsideThePanel(wide);
        wide.destroy();

        var narrow = makeConnectScene(1024, 700);
        verifyTheFormFitsInsideThePanel(narrow);
    }

    // The same form as the translation file words it, at the smallest window: a wording longer than
    // the English one must make the form taller rather than run out of it.
    function test_theConnectFormFitsInsideItsPanelInChinese() {
        var scene = makeConnectScene(1024, 700);

        var missing = replaceCaptionsWithChinese(scene);
        compare(missing, 0, missing + " wording(s) the table carries are not in the form");
        verify(waitForRendering(scene), "the re-worded form should reach the screen");

        verifyTheFormFitsInsideThePanel(scene);
    }

    // What the form has to hold: every wording inside the panel it is drawn on, none of them over
    // another, and a caption that has to wrap given the room for what it wrapped into. The
    // rectangles are what a window would draw, not the properties that were meant to produce them.
    function verifyTheFormFitsInsideThePanel(scene) {
        var panel = findByName(scene, "panel");
        verify(panel !== null, "the panel should carry the name this case reads");

        var inside = rectOf(panel, scene);
        var texts = collectTexts(scene, []);
        verify(texts.length > 0, "the form should have something to read");

        for (var i = 0; i < texts.length; ++i) {
            var rect = rectOf(texts[i], scene);
            var where = "'" + texts[i].text + "' is outside the panel: " + JSON.stringify(rect) + " in " + JSON.stringify(inside);
            verify(rect.x >= inside.x - 0.5, where);
            verify(rect.y >= inside.y - 0.5, where);
            verify(rect.x + rect.width <= inside.x + inside.width + 0.5, where);
            verify(rect.y + rect.height <= inside.y + inside.height + 0.5, where);
        }

        for (i = 0; i < texts.length; ++i) {
            for (var j = i + 1; j < texts.length; ++j) {
                var first = rectOf(texts[i], scene);
                var second = rectOf(texts[j], scene);
                verify(!overlaps(first, second), "'" + texts[i].text + "' and '" + texts[j].text + "' are drawn over each other");
            }
        }

        // A caption that wraps has to have room for what it wrapped into. One that does not wrap
        // is covered by the outline above: it has no width of its own, so a caption too long for
        // the panel shows up there as one that leaves the panel.
        for (i = 0; i < texts.length; ++i) {
            if (texts[i].wrapMode === undefined || texts[i].wrapMode === Text.NoWrap)
                continue;
            var room = "'" + texts[i].text + "' has no room for what it wrapped into";
            verify(texts[i].contentWidth <= texts[i].width + 0.5, room);
            verify(texts[i].contentHeight <= texts[i].height + 0.5, room);
        }
    }

    name: "Scenes"
    when: windowShown

    Component {
        id: signalSpyComponent

        SignalSpy {
        }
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
}
