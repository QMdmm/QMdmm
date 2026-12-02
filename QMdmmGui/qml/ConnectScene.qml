// SPDX-License-Identifier: AGPL-3.0-or-later

import QtQuick 6.5

// The connect scene: what the player fills in before a game starts.
//
// Everything sits in one column inside the panel, and the panel is as tall as that column, so a
// wording longer than the one this was written against makes the panel taller instead of pushing
// the lower half of the form out of it. The captions are given the column's width to wrap in,
// which is what keeps them inside the panel: they used to have no width at all, so a caption
// wider than the panel was drawn past its edge, and the online half was placed at a fixed
// distance from the top rather than below the local half, so the two could land on each other.
//
// `maximumPanelWidth` is not the size the content has to fit -- it caps how long a line may get
// on a wide window, now that the captions wrap instead of running on.
Item {
    id: scene

    readonly property int controlHeight: 56
    readonly property int gutter: 24
    readonly property int maximumPanelWidth: 720
    readonly property int panelPadding: 32
    readonly property int stepButtonSize: 48

    signal back
    signal connectOnline(string host, string name)
    signal startLocal(string name)

    anchors.fill: parent

    // dim background
    Rectangle {
        anchors.fill: parent
        color: "#66000000"
    }

    Rectangle {
        id: panel

        anchors.centerIn: parent
        border.color: "#555"
        color: "#1b1b1b"
        height: content.implicitHeight + 2 * scene.panelPadding
        // Named for the case in tst_scene.qml that measures what this form draws against it.
        objectName: "panel"
        radius: 12
        width: Math.min(parent.width - 2 * scene.gutter, scene.maximumPanelWidth)

        Column {
            id: content

            spacing: 20
            width: parent.width - 2 * scene.panelPadding
            x: scene.panelPadding
            y: scene.panelPadding

            Text {
                color: "white"
                font.pixelSize: 40
                horizontalAlignment: Text.AlignHCenter
                text: qsTr("Connect Game")
                width: parent.width
            }

            Column {
                id: nameSection

                spacing: 8
                width: parent.width

                Text {
                    color: "#ccc"
                    font.pixelSize: game.fontSizeBody
                    text: qsTr("Your name")
                    width: parent.width
                    wrapMode: Text.WordWrap
                }

                Rectangle {
                    id: nameBox

                    border.color: "#666"
                    color: "#000"
                    height: scene.controlHeight
                    radius: 6
                    width: parent.width

                    TextInput {
                        id: nameInput

                        anchors.fill: parent
                        anchors.margins: 8
                        color: "white"
                        font.pixelSize: 28
                        text: "You"
                        verticalAlignment: TextInput.AlignVCenter
                    }
                }
            }

            Column {
                id: localSection

                spacing: 12
                width: parent.width

                Text {
                    color: "#ccc"
                    font.pixelSize: game.fontSizeBody
                    text: qsTr("Local play (in-process server + bots fill the room)")
                    width: parent.width
                    wrapMode: Text.WordWrap
                }

                Row {
                    spacing: 16

                    Button {
                        height: scene.stepButtonSize
                        text: "-"
                        width: scene.stepButtonSize

                        onClicked: game.playerCount = Math.max(1, game.playerCount - 1)
                    }

                    Button {
                        height: scene.stepButtonSize
                        text: "+"
                        width: scene.stepButtonSize

                        onClicked: game.playerCount = Math.min(6, game.playerCount + 1)
                    }

                    Text {
                        color: "white"
                        font.pixelSize: 28
                        height: scene.stepButtonSize
                        text: qsTr("Players: ") + game.playerCount
                        verticalAlignment: Text.AlignVCenter
                    }
                }

                Button {
                    height: scene.controlHeight
                    text: qsTr("Start local game")
                    width: localSection.width

                    onClicked: scene.startLocal(nameInput.text)
                }
            }

            Column {
                id: onlineSection

                spacing: 12
                width: parent.width

                Text {
                    color: "#ccc"
                    font.pixelSize: game.fontSizeBody
                    text: qsTr("Online mode (connect to an external server, e.g. qmdmm://host:6366)")
                    width: parent.width
                    wrapMode: Text.WordWrap
                }

                Row {
                    id: onlineRow

                    spacing: 16

                    Rectangle {
                        id: hostBox

                        border.color: "#666"
                        color: "#000"
                        height: scene.controlHeight
                        radius: 6
                        width: onlineSection.width - connectButton.width - onlineRow.spacing

                        TextInput {
                            id: hostInput

                            anchors.fill: parent
                            anchors.margins: 8
                            color: "white"
                            font.pixelSize: game.fontSizeBody
                            text: "qmdmm://localhost:6366"
                            verticalAlignment: TextInput.AlignVCenter
                        }
                    }

                    Button {
                        id: connectButton

                        height: scene.controlHeight
                        text: qsTr("Connect")
                        width: 180

                        onClicked: scene.connectOnline(hostInput.text, nameInput.text)
                    }
                }
            }

            Button {
                height: 48
                text: qsTr("Back")
                width: 120

                onClicked: scene.back()
            }
        }
    }
}
