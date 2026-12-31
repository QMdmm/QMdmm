// SPDX-License-Identifier: AGPL-3.0-or-later

import QtQuick 6.5

Image {
    id: rootItem

    // The one authority for which scene is on screen. "start" and "connect" are the pages a
    // window with no game has (game.gameState "start"); "game" is every state a game is shown in
    // -- lobby, playing and gameover. The scenes' visible each read this property, and so does the
    // game scene's active flag, so no scene keeps a flag of its own that can disagree with it.
    //
    // game.gameState is an input to this authority rather than a second one: followGameState is
    // the single place that reads it, driven by the single gameStateChanged connection below. A
    // match that ends stays on the game page -- nothing pops back to the start page on the way to
    // gameover -- and leaving is what takes the page back to "start": a confirmed disconnect, or
    // the bridge going back to start for a record it refused.
    property string page: "start"

    function followGameState(state) {
        if (state === "start") {
            disconnectConfirm.visible = false;
            page = "start";
        } else {
            page = "game";
        }
    }

    anchors.fill: parent
    source: "../assets/1.jpg"

    Component.onCompleted: followGameState(game.gameState)

    Connections {
        function onGameStateChanged() {
            rootItem.followGameState(game.gameState);
        }

        target: game
    }

    StartScene {
        id: startScene

        anchors.fill: parent
        objectName: "startScene"
        visible: rootItem.page === "start"

        onAboutClicked: aboutPopup.visible = true
        onConfigureClicked: configPopup.visible = true
        onStartGameClicked: rootItem.page = "connect"
    }

    ConnectScene {
        id: connectScene

        anchors.fill: parent
        objectName: "connectScene"
        visible: rootItem.page === "connect"

        onBack: rootItem.page = "start"
        onConnectOnline: (host, name) => {
            game.connectOnline(host, name);
        }
        onStartLocal: name => {
            game.startLocalGame(name);
        }
    }

    GameScene {
        id: gameScene

        active: rootItem.page === "game"
        anchors.fill: parent
        objectName: "gameScene"
        visible: rootItem.page === "game"

        onDisconnectRequested: disconnectConfirm.visible = true
    }

    // The client's own status and its error reports. It lives here rather than in a
    // scene because either can happen while any of them is showing, and it has to stay
    // below the popups, which are modal.
    StatusBar {
        id: statusBar

        anchors.bottom: parent.bottom
        anchors.bottomMargin: 12
        anchors.right: parent.right
        anchors.rightMargin: 40
        width: parent.width / 2 - 50
    }

    // ---- simple popups ----------------------------------------------------

    // Leaving a game is confirmed here, in the one place that owns which page is on screen: the
    // game scene asks to leave (disconnectRequested) and the match keeps running until the player
    // confirms. Cancelling shuts this box and nothing else; confirming leaves through
    // game.disconnectAll(), and the page follows gameState back to "start".
    Item {
        id: disconnectConfirm

        anchors.fill: parent
        objectName: "disconnectConfirm"
        visible: false

        Rectangle {
            anchors.fill: parent
            color: "#80000000"
        }

        Item {
            anchors.centerIn: parent
            height: 240
            width: 560

            Rectangle {
                anchors.fill: parent
                border.color: "#555"
                color: "#222"
                radius: 10
            }

            Text {
                anchors.horizontalCenter: parent.horizontalCenter
                anchors.top: parent.top
                anchors.topMargin: 24
                color: "white"
                font.pixelSize: game.fontSizeBody
                text: qsTr("Disconnect from the current game?")
            }

            Row {
                anchors.bottom: parent.bottom
                anchors.bottomMargin: 20
                anchors.horizontalCenter: parent.horizontalCenter
                spacing: 24

                Button {
                    height: 56
                    objectName: "cancelDisconnect"
                    text: qsTr("Cancel")
                    width: 160

                    onClicked: disconnectConfirm.visible = false
                }

                Button {
                    height: 56
                    objectName: "confirmDisconnect"
                    text: qsTr("Disconnect")
                    width: 200

                    onClicked: {
                        disconnectConfirm.visible = false;
                        game.disconnectAll();
                    }
                }
            }
        }
    }

    Item {
        id: configPopup

        anchors.fill: parent
        visible: false

        Rectangle {
            anchors.fill: parent
            color: "#80000000"
        }

        Item {
            anchors.centerIn: parent
            height: 200
            width: 600

            Rectangle {
                anchors.fill: parent
                border.color: "#555"
                color: "#222"
                radius: 10
            }

            Text {
                anchors.horizontalCenter: parent.horizontalCenter
                anchors.top: parent.top
                anchors.topMargin: 16
                color: "white"
                font.pixelSize: game.fontSizeBody
                text: qsTr("Player count (local)")
            }

            Text {
                id: cfgCount

                anchors.centerIn: parent
                color: "white"
                font.pixelSize: 48
                text: game.playerCount
            }

            Button {
                anchors.left: parent.left
                anchors.leftMargin: 20
                anchors.verticalCenter: parent.verticalCenter
                height: 64
                text: "-"
                width: 120

                onClicked: game.playerCount = Math.max(1, game.playerCount - 1)
            }

            Button {
                anchors.right: parent.right
                anchors.rightMargin: 20
                anchors.verticalCenter: parent.verticalCenter
                height: 64
                text: "+"
                width: 120

                onClicked: game.playerCount = Math.min(6, game.playerCount + 1)
            }

            Button {
                anchors.bottom: parent.bottom
                anchors.bottomMargin: 12
                anchors.horizontalCenter: parent.horizontalCenter
                height: 56
                text: qsTr("OK")
                width: 160

                onClicked: configPopup.visible = false
            }
        }
    }

    Item {
        id: aboutPopup

        anchors.fill: parent
        visible: false

        Rectangle {
            anchors.fill: parent
            color: "#80000000"

            MouseArea {
                anchors.fill: parent

                onClicked: aboutPopup.visible = false
            }
        }

        Item {
            anchors.centerIn: parent
            height: 360
            width: 700

            Rectangle {
                anchors.fill: parent
                border.color: "#555"
                color: "#222"
                radius: 10
            }

            Text {
                anchors.fill: parent
                anchors.margins: 24
                color: "white"
                font.pixelSize: game.fontSizeBody
                text: qsTr(
                          "QMdmm - a playful brawler\n\nA turn-based multiplayer mini-game. Built with Qt 6 / C++20, AGPL-3.0.\n\nLocal mode starts an in-process server and fills the room with bots,\nso you can play a full match alone. Online mode connects to an external server.")
                wrapMode: Text.Wrap
            }

            Button {
                anchors.bottom: parent.bottom
                anchors.bottomMargin: 12
                anchors.horizontalCenter: parent.horizontalCenter
                height: 56
                text: qsTr("Close")
                width: 160

                onClicked: aboutPopup.visible = false
            }
        }
    }
}
