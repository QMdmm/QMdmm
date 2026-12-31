// SPDX-License-Identifier: AGPL-3.0-or-later

import QtQuick 6.5

// The drawers pinned to the right edge of the match: record, chat and state. Each has a vertical
// tab on the edge, and a press slides its page out over the battlefield rather than squeezing the
// field -- the field and the star are centred on what the dock leaves, and they read the same
// numbers whether a page is out or not. A press on another tab closes the one that is out, so
// at most one page is ever up. The page keeps to a tenth of the scene's width; a wider one would
// reach over the star rather than the edge of the field.
Item {
    id: drawers

    // What the chat page shows: one entry per line the room passed on, carrying the internal name
    // it was said under and the screen name it is signed in with.
    property var chatLines: []

    // Where the connection to a server stands right now, as the bridge names it: "connecting",
    // "connected" or "disconnected". The state page shows this one value in place of the last,
    // rather than keeping the states it passed through.
    property string connectionState: ""

    // A tenth of the scene, rounded down so the page never crosses the share -- the scene's width
    // is the logical width the whole layer is drawn in, so this is the same share of the window.
    readonly property int drawerWidth: Math.floor(width * 0.1)
    // The room between the tab strip and the page that came out beside it.
    readonly property int gap: 6
    // The internal name this side is in the room under, so the chat page can mark what it said.
    property string localName: ""
    property var logLines: []

    // "" while no drawer is out, else the name of the page that is out: "record", "chat" or
    // "state". A press on the tab of the page that is out puts it back in.
    property string openDrawer: ""
    // How far the strip has come out: 0 in, 1 out. The tab strip rides on the page's leading edge,
    // so the two travel together.
    readonly property real reveal: openDrawer === "" ? 0 : 1

    // What the record page shows: the rules the match is played under stay at its head, and the
    // lines the match logged scroll below them. The rules arrive once and the log scrolls away, so
    // they do not belong in the stream -- the head of the record page is where they live now that
    // the panel that used to carry them below the player cards is gone.
    property var ruleLines: []
    // The width of one vertical tab.
    readonly property int tabWidth: 34

    // Raised when the chat box takes a line: the line typed there is the line the scene speaks.
    signal speakRequested(string text)

    // What the state page says for a connection state: one line per state, and the page keeps only
    // the one the connection is in now. The names of the states are the bridge's own (see
    // GameClient::connectionState).
    function connectionStateLabel(state) {
        if (state === "connected")
            return qsTr("Connected");
        if (state === "connecting")
            return qsTr("Connecting...");
        return qsTr("Disconnected");
    }

    // What a tab is labelled, and the one place a drawer's name is turned into words. A page named
    // later adds one branch here rather than a second table beside the first.
    function titleOf(name) {
        if (name === "record")
            return qsTr("Record");
        if (name === "chat")
            return qsTr("Chat");
        if (name === "state")
            return qsTr("State");
        return "";
    }

    function toggle(name) {
        openDrawer = openDrawer === name ? "" : name;
    }

    clip: true

    // The strip and the page built beside it. Its left edge is what travels: at rest the strip sits
    // flush with the right edge and the page hangs off it out of sight; out, the strip has moved
    // left by the page's width and the page sits flush with the right edge. The scene clips it, so
    // the page that hangs off is neither seen nor pressed while it is in.
    Item {
        id: strip

        anchors.bottom: parent.bottom
        anchors.top: parent.top
        width: drawers.tabWidth + drawers.gap + drawers.drawerWidth
        x: drawers.width - drawers.tabWidth

        // The slide belongs to the open drawer changing, so it is a transition between the closed
        // strip and the open one rather than a Behavior on x: a Behavior also runs on the first
        // layout pass, when the scene's width goes from nothing to its own, and a press then lands
        // where the strip has not arrived yet. The transition plays when the open drawer changes.
        states: State {
            name: "out"
            when: drawers.reveal > 0

            PropertyChanges {
                target: strip
                x: drawers.width - drawers.tabWidth - drawers.gap - drawers.drawerWidth
            }
        }
        transitions: Transition {
            NumberAnimation {
                duration: 180
                easing.type: Easing.OutCubic
                property: "x"
            }
        }

        // The tabs, one per drawer, stacked down the leading edge of the strip. The text of a tab
        // is turned on its side: the tab is narrow and the label reads down it.
        Column {
            id: tabColumn

            anchors.left: parent.left
            anchors.top: parent.top
            anchors.topMargin: 24
            spacing: 12
            width: drawers.tabWidth

            Repeater {
                model: ["record", "chat", "state"]

                Rectangle {
                    id: tab

                    property string drawerName: modelData

                    border.color: "#666"
                    color: drawers.openDrawer === drawerName ? "#ffd54f" : "#66000000"
                    height: 88
                    objectName: "drawerTab"
                    radius: 6
                    width: drawers.tabWidth

                    Text {
                        anchors.centerIn: parent
                        color: drawers.openDrawer === tab.drawerName ? "black" : "#ffd54f"
                        font.pixelSize: 18
                        rotation: 90
                        text: drawers.titleOf(tab.drawerName)
                    }

                    MouseArea {
                        anchors.fill: parent

                        onClicked: drawers.toggle(tab.drawerName)
                    }
                }
            }
        }

        // The page that slides out. It keeps its full width at all times: what changes is where
        // the strip carries it.
        Rectangle {
            id: panel

            anchors.bottom: parent.bottom
            anchors.bottomMargin: 12
            anchors.top: parent.top
            anchors.topMargin: 12
            border.color: "#666"
            clip: true
            color: "#cc000000"
            objectName: "drawerPanel"
            radius: 8
            width: drawers.drawerWidth
            x: drawers.tabWidth + drawers.gap

            // The record page: the rules at its head, and the log of what the match did below.
            Item {
                id: recordPage

                anchors.fill: parent
                anchors.margins: 8
                objectName: "recordPage"
                visible: drawers.openDrawer === "record"

                Column {
                    id: rulesStrip

                    spacing: 2
                    width: parent.width

                    Repeater {
                        model: drawers.ruleLines

                        Text {
                            color: "#ffd54f"
                            font.pixelSize: 14
                            text: modelData
                            width: rulesStrip.width
                            wrapMode: Text.Wrap
                        }
                    }
                }

                Flickable {
                    id: logFlick

                    anchors.bottom: parent.bottom
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: rulesStrip.bottom
                    anchors.topMargin: 6
                    clip: true
                    contentHeight: logColumn.height

                    Column {
                        id: logColumn

                        spacing: 4
                        width: parent.width

                        Repeater {
                            model: drawers.logLines

                            Text {
                                color: "#9fd0ff"
                                font.pixelSize: 15
                                text: modelData
                                width: logColumn.width
                                wrapMode: Text.Wrap
                            }
                        }
                    }
                }
            }

            // The chat page: what the room passed on, and the box that speaks into it. The box
            // sits at the foot of the page so it stays where the thumb expects it while the lines
            // scroll above it.
            Item {
                id: chatPage

                anchors.fill: parent
                anchors.margins: 8
                objectName: "chatPage"
                visible: drawers.openDrawer === "chat"

                Flickable {
                    id: chatFlick

                    anchors.bottom: chatBox.top
                    anchors.bottomMargin: 6
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    clip: true
                    contentHeight: chatColumn.height

                    Column {
                        id: chatColumn

                        spacing: 4
                        width: parent.width

                        Repeater {
                            model: drawers.chatLines

                            Text {
                                color: modelData.name === drawers.localName ? "#ffe082" : "white"
                                font.pixelSize: 15
                                text: modelData.screen + ": " + modelData.content
                                width: chatColumn.width
                                wrapMode: Text.Wrap
                            }
                        }
                    }
                }

                Rectangle {
                    id: chatBox

                    anchors.bottom: parent.bottom
                    anchors.left: parent.left
                    anchors.right: parent.right
                    border.color: "#666"
                    color: "#000"
                    height: 40
                    radius: 6

                    Text {
                        anchors.left: chatInput.left
                        anchors.verticalCenter: chatInput.verticalCenter
                        color: "#888"
                        font.pixelSize: 14
                        text: qsTr("Say something... (speak)")
                        visible: chatInput.text.length === 0
                    }

                    TextInput {
                        id: chatInput

                        anchors.fill: parent
                        anchors.margins: 5
                        color: "white"
                        font.pixelSize: 16
                        objectName: "chatInput"
                        verticalAlignment: TextInput.AlignVCenter

                        onAccepted: {
                            drawers.speakRequested(text);
                            text = "";
                        }
                    }
                }
            }

            // The state page: the connection's current state, one line that the next state
            // replaces rather than a history of the states it has been through. That the label
            // reads a single value off the bridge is what keeps "Connecting..." from staying on
            // the page once the handshake is done.
            Item {
                id: statePage

                anchors.fill: parent
                anchors.margins: 8
                objectName: "statePage"
                visible: drawers.openDrawer === "state"

                Text {
                    color: drawers.connectionState === "connected" ? "#9fd0ff" : (drawers.connectionState === "connecting" ? "#ffd54f" : "#ff6b6b")
                    font.pixelSize: 16
                    objectName: "connectionStateText"
                    text: drawers.connectionStateLabel(drawers.connectionState)
                    width: statePage.width
                    wrapMode: Text.Wrap
                }
            }
        }
    }
}
