// SPDX-License-Identifier: AGPL-3.0-or-later

import QtQuick 6.5

// One player standing on the field: the stand-in the design leaves for the character art, the
// health that is left and the kit that is carried. The field places the token by its centre, which
// it puts on the node of the place the player holds.
//
// What the token reads off the player is what the player card reads (see PlayerCard): the bar is
// green while the player is above a third of its health and red below it, and the kit shows up as a
// badge rather than as a word. Nothing is copied into the token, so a value that moves on the seat
// moves here as well.
Item {
    id: token

    // How wide the circle the player stands in is. The field sizes it from the node it stands on, so
    // that a crowded ring makes the star smaller rather than the tokens.
    property real diameter: 64
    // What the player is called on screen. Empty leaves the circle without a word in it.
    property string label: ""
    // The seat this token is drawn for, as the room hands it over. The default is a seat that holds
    // nothing: the delegate is handed its seat in the same breath as the bindings below are first
    // evaluated, so the ones that read the seat have to have something to read until it arrives.
    property var player: ({
                              "hasHorse": false,
                              "hasKnife": false,
                              "hp": 0,
                              "maxHp": 0
                          })
    // Whether this is the player sitting in front of the window: only their token is marked out,
    // since a name that is on the field is on the field for everybody in the room.
    property bool you: false

    height: diameter
    width: diameter

    Rectangle {
        anchors.fill: parent
        border.color: token.you ? "#7c4" : "#888"
        border.width: 2
        color: token.you ? "#223322" : "#2a2a2a"
        radius: width / 2
    }

    // The kit, as the badges the card puts beside the health bar: a knife and a horse, each on show
    // while the player carries it. A slot the player carries nothing in is left empty rather than
    // closed up, so that the badges do not swap places from one reading to the next.
    Row {
        id: badges

        anchors.horizontalCenter: parent.horizontalCenter
        spacing: token.diameter * 0.04
        y: token.diameter * 0.06

        Image {
            fillMode: Image.PreserveAspectFit
            height: token.diameter * 0.26
            objectName: "tokenKnife"
            source: "../assets/knife.png"
            visible: token.player.hasKnife
            width: token.diameter * 0.26
        }

        Image {
            fillMode: Image.PreserveAspectFit
            height: token.diameter * 0.26
            objectName: "tokenHorse"
            source: "../assets/horse.png"
            visible: token.player.hasHorse
            width: token.diameter * 0.26
        }
    }

    Text {
        anchors.horizontalCenter: parent.horizontalCenter
        color: "white"
        elide: Text.ElideRight
        font.pixelSize: Math.round(token.diameter * 0.26)
        height: token.diameter * 0.3
        horizontalAlignment: Text.AlignHCenter
        text: token.label
        verticalAlignment: Text.AlignVCenter
        width: token.diameter * 0.78
        y: token.diameter * 0.34
    }

    // The health that is left, over the whole the player can have: the fill is the fraction and the
    // colour is the reading the card gives it, so a token that has lost most of its health is red
    // before the number is read.
    Rectangle {
        id: healthBack

        anchors.horizontalCenter: parent.horizontalCenter
        color: "#000"
        height: token.diameter * 0.13
        objectName: "tokenHealth"
        radius: height / 2
        width: token.diameter * 0.8
        y: token.diameter * 0.7

        Rectangle {
            anchors.bottom: parent.bottom
            anchors.left: parent.left
            anchors.top: parent.top
            color: token.player.hp > token.player.maxHp * 0.3 ? "#4caf50" : "#e53935"
            objectName: "tokenHealthFill"
            radius: height / 2
            width: parent.width * Math.max(0, Math.min(1, token.player.hp / Math.max(1, token.player.maxHp)))
        }
    }
}
