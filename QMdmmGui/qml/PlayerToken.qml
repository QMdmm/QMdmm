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
//
// A player who has died stays on the field -- the place is not the player, and it does not leave
// when the player on it does -- and reads as one who is out: the stand-in tips over and goes grey.
// The tip is a fall, so it is animated; the way back is not a fall upwards, so a seat that comes
// back at the start of a round is drawn upright in the same breath.
//
// What a seat does while the match runs is drawn here too, each hook driven by the field from one
// notification: it walks to the place a move takes it to and lands with a bounce, lunges at the
// seat it struck and flashes red when it is struck, raises the gesture of a throw it replied to,
// and wears the gold ticks of the wait while this side still owes a throw an answer. A round start
// is not a move: the field snaps every seat back to its place rather than walking it there.
Item {
    id: token

    // How far the splash of a hit has come while it flies off the seat (0 to 1).
    property real burstProgress: 0

    // Whether the splash of a hit is still flying off the seat.
    property bool bursting: false
    // How wide the circle the player stands in is. The field sizes it from the node it stands on, so
    // that a crowded ring makes the star smaller rather than the tokens.
    property real diameter: 64
    // Whether this seat has fallen. The card covers a dead player with the same reading (see
    // PlayerCard), so the field and the cards agree on what a player who is out looks like.
    readonly property bool fallen: seated && player.dead
    // Whether the seat carries the horse, which is the badge that shows it.
    readonly property bool hasHorse: seated && player.hasHorse
    // Whether the seat carries the knife, which is the badge that shows it.
    readonly property bool hasKnife: seated && player.hasKnife
    // How much of its health the seat has left, as a fraction of the whole it can have.
    readonly property real healthFraction: seated ? Math.max(0, Math.min(1, player.hp / Math.max(1, player.maxHp))) : 0
    // Whether the health left is the reading the card turns red.
    readonly property bool healthLow: !seated || player.hp <= player.maxHp * 0.3
    // How red the film of a hit covers the seat, zero at rest.
    property real hitFlash: 0
    // The corner the field puts this token's top-left at: where the seat stands on the place it holds.
    // A change is walked to; a round start snaps to it instead (see snapHome).
    property real homeX: 0
    property real homeY: 0
    // What the player is called on screen. Empty leaves the circle without a word in it.
    property string label: ""
    // How far the lunge of a strike has carried the seat toward the one it struck, in pixels.
    property real lungeX: 0
    property real lungeY: 0

    // Where the token stands: the field's corner walked to, or snapped to when a round starts.
    // There is deliberately no binding on x or y -- a binding would place the token on the new
    // node in the same breath as the seat moved, and a walk that starts after the fact would be
    // a walk from the destination to itself.
    property bool placed: false
    // The seat this token is drawn for, as the room hands it over. Null until it is handed one: the
    // delegate's bindings are first evaluated in the same breath as its seat arrives, so a reading
    // off the seat has to answer for a token that holds none.
    property var player: null
    // Whether a walk toward where the field puts the seat is already scheduled for the end of this
    // turn, so that a move of the place and of the spread around it make one walk.
    property bool retargetPending: false
    // Whether a seat has been handed over yet -- what a reading off the seat asks before it reads.
    readonly property bool seated: player !== null && player !== undefined
    // How far the gesture bubble of a throw has flown toward the point the replies meet at (0 to 1),
    // and the offset from its rest above the head to that point.
    property real throwClash: 0
    // The gesture this seat's reply to a throw was (0 rock, 1 scissors, 2 paper), or -1 while the
    // seat shows none.
    property int throwGesture: -1
    property real throwReachX: 0
    property real throwReachY: 0
    // Where the throw bubble rests above the head, in the field's coordinates: the point the field
    // aims the clash from without rebuilding the bubble's own arithmetic.
    readonly property real throwRestX: x + width / 2
    readonly property real throwRestY: y - diameter * 0.43
    // The share of the wait that is left (1 whole, 0 spent), and whether the gold ring that draws it
    // is on.
    property real waitFraction: 1
    property bool waiting: false
    // Whether this is the player sitting in front of the window: only their token is marked out,
    // since a name that is on the field is on the field for everybody in the room.
    property bool you: false

    function followHome() {
        if (!retargetPending)
            return;
        retargetPending = false;
        walk.stop();
        walkX.to = homeX;
        walkY.to = homeY;
        walk.start();
    }

    // The lunge of a strike, toward the seat that was struck: the offset is what the caller says
    // the reach is, and the token returns to its node when it is over.
    function playLunge(dx, dy) {
        lungeAnim.stop();
        lungeOutX.to = dx;
        lungeOutY.to = dy;
        lungeAnim.restart();
    }

    // The walk toward where the field now puts the seat. A token that was just built stands where
    // it is placed rather than walking there, and the field says with snapHome when a change is
    // not a move either. The call is deferred to the end of the turn so that the place and the
    // spread of a seat moving into a crowded node are read together rather than one by one.
    function scheduleWalk() {
        if (!placed || retargetPending)
            return;
        retargetPending = true;
        Qt.callLater(followHome);
    }

    // The gesture of a reply, raised above the head and flown toward the clash point at (targetX,
    // targetY) in the field's coordinates. A reply with no other seat to meet stays above its own
    // head for the throw's time.
    function showThrow(gesture, targetX, targetY) {
        throwClashAnim.stop();
        throwGesture = gesture;
        throwReachX = targetX - throwRestX;
        throwReachY = targetY - throwRestY;
        throwClash = 0;
        throwClashAnim.restart();
    }

    // Puts the token where the field says the seat stands, in the same breath and without a walk:
    // what the start of a round does to every seat it brings home.
    function snapHome() {
        retargetPending = false;
        walk.stop();
        landing.stop();
        scale = 1;
        x = homeX;
        y = homeY;
    }

    // A hit is one call for what the seat shows of it: the red film comes up and the splash flies.
    function takeHit() {
        flashAnim.restart();
        burstProgress = 0;
        bursting = true;
        burstAnim.restart();
    }

    height: diameter
    width: diameter

    // The fall: the reading is the state, so the tip is played when the seat falls and not when one
    // of its readings moves. There is deliberately no transition the other way -- a seat that comes
    // back at the start of a round is drawn upright at once, the way a round puts it back on its own
    // place without walking it there.
    states: State {
        name: "fallen"
        when: token.fallen

        PropertyChanges {
            rotation: 90
            target: token
        }
    }

    // The lunge moves the token toward the seat it struck without moving the seat it stands on, so
    // the offset is a transform of the drawn token rather than a change of its corner.
    transform: Translate {
        x: token.lungeX
        y: token.lungeY
    }
    transitions: Transition {
        to: "fallen"

        NumberAnimation {
            // A body that lands rather than one that eases into place, in a quarter of a second:
            // long enough to be watched going down, short enough that a match is not waiting on it.
            duration: 240
            easing.type: Easing.OutBounce
            properties: "rotation"
        }
    }

    Component.onCompleted: {
        placed = true;
        snapHome();
    }
    onHomeXChanged: scheduleWalk()
    onHomeYChanged: scheduleWalk()

    // The walk a move of the seat is drawn with: the token travels from where it stood to where
    // the seat went, along the straight line between the two nodes, and lands with a small bounce.
    // The duration is half a second -- long enough to be seen crossing the field, short enough
    // that a turn is not waiting on a token to arrive.
    ParallelAnimation {
        id: walk

        onFinished: landing.restart()

        NumberAnimation {
            id: walkX

            duration: 500
            easing.type: Easing.InOutQuad
            property: "x"
            target: token
        }

        NumberAnimation {
            id: walkY

            duration: 500
            easing.type: Easing.InOutQuad
            property: "y"
            target: token
        }
    }

    // The light bounce of an arrival: the token swells a little on the node it reached and settles
    // back at its own size.
    SequentialAnimation {
        id: landing

        NumberAnimation {
            duration: 90
            easing.type: Easing.OutQuad
            property: "scale"
            target: token
            to: 1.12
        }

        NumberAnimation {
            duration: 130
            easing.type: Easing.InQuad
            property: "scale"
            target: token
            to: 1
        }
    }

    // The film of a hit: red comes up at once and fades, so a seat that was struck reads as struck
    // before the health bar under it is read.
    SequentialAnimation {
        id: flashAnim

        NumberAnimation {
            duration: 60
            easing.type: Easing.OutQuad
            property: "hitFlash"
            target: token
            to: 0.75
        }

        NumberAnimation {
            duration: 260
            easing.type: Easing.InQuad
            property: "hitFlash"
            target: token
            to: 0
        }
    }

    // The splash of a hit: every drop is placed on its own bearing for the one progress value, so
    // the spread is the same on every machine and the drops cannot pile up with how often the loop
    // runs. The set of drops is fixed, which is what bounds the splash.
    NumberAnimation {
        id: burstAnim

        duration: 380
        easing.type: Easing.OutQuad
        property: "burstProgress"
        target: token
        to: 1

        onFinished: {
            if (token.burstProgress >= 1)
                token.bursting = false;
        }
    }

    // The lunge of a strike: out toward the seat that was struck and back to the node in the same
    // breath, drawn as an offset so where the token stands is still where its seat puts it.
    SequentialAnimation {
        id: lungeAnim

        ParallelAnimation {
            NumberAnimation {
                id: lungeOutX

                duration: 110
                easing.type: Easing.OutQuad
                property: "lungeX"
                target: token
            }

            NumberAnimation {
                id: lungeOutY

                duration: 110
                easing.type: Easing.OutQuad
                property: "lungeY"
                target: token
            }
        }

        ParallelAnimation {
            NumberAnimation {
                duration: 170
                easing.type: Easing.InQuad
                property: "lungeX"
                target: token
                to: 0
            }

            NumberAnimation {
                duration: 170
                easing.type: Easing.InQuad
                property: "lungeY"
                target: token
                to: 0
            }
        }
    }

    // The clash of a throw: the gesture of this seat's reply crosses from above its head to the
    // point the replies meet at over the throw's two seconds, and is gone when it lands.
    NumberAnimation {
        id: throwClashAnim

        duration: 2000
        easing.type: Easing.InCubic
        property: "throwClash"
        target: token
        to: 1

        onFinished: {
            if (token.throwClash >= 1)
                token.throwGesture = -1;
        }
    }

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
            visible: token.hasKnife
            width: token.diameter * 0.26
        }

        Image {
            fillMode: Image.PreserveAspectFit
            height: token.diameter * 0.26
            objectName: "tokenHorse"
            source: "../assets/horse.png"
            visible: token.hasHorse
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
            color: token.healthLow ? "#e53935" : "#4caf50"
            objectName: "tokenHealthFill"
            radius: height / 2
            width: parent.width * token.healthFraction
        }
    }

    // A player who is out is drawn as one: everything the token shows goes under a film of grey, so
    // that the name, the health and the kit read as a drawing of a player who has left the match
    // rather than as a player who is still in it. A film rather than a colour per part, because
    // what a greyed-out drawing is until there is art to desaturate is the drawing under grey.
    Rectangle {
        anchors.fill: parent
        color: "#b84a4a4a"
        objectName: "tokenFallen"
        radius: width / 2
        visible: token.fallen
    }

    // The film of a hit, red and above everything the token shows: a seat that was struck reads as
    // struck before anything under it is read.
    Rectangle {
        anchors.fill: parent
        color: "#e53935"
        objectName: "tokenHitFlash"
        opacity: token.hitFlash
        radius: width / 2
        visible: token.hitFlash > 0
    }

    // The splash of a hit: drops of blood thrown off the seat, placed for each bearing from the one
    // progress the token keeps. The set of drops is fixed; a longer hit spreads what is there and
    // never asks for more.
    Repeater {
        model: 8

        Rectangle {
            readonly property real bearing: (index * 137.5) * Math.PI / 180
            readonly property real reach: token.diameter * (0.55 + (index % 3) * 0.22)

            color: "#d32f2f"
            height: token.diameter * 0.09
            objectName: "tokenBloodDrop"
            opacity: 1 - token.burstProgress
            radius: width / 2
            visible: token.bursting
            width: token.diameter * 0.09
            x: token.width / 2 + Math.cos(bearing) * reach * token.burstProgress - width / 2
            y: token.height * 0.45 + Math.sin(bearing) * reach * token.burstProgress - height / 2
        }
    }

    // The wait on this side's answer to a throw, drawn round the token as a ring of gold ticks:
    // the ticks of the share of the wait that is left stay bright, the rest go dim, so the ring
    // tells the same seconds the dock's countdown line does -- the field hands both the one
    // fraction rather than the ring keeping a clock of its own.
    Repeater {
        model: 24

        Rectangle {
            readonly property real rimRadius: token.diameter / 2 + 8
            readonly property real turn: (index + 0.5) / 24 * 2 * Math.PI - Math.PI / 2

            color: "#ffd54f"
            height: token.diameter * 0.07
            objectName: "waitRingTick"
            opacity: index / 24 < token.waitFraction ? 1 : 0.18
            radius: width / 2
            visible: token.waiting
            width: token.diameter * 0.07
            x: token.width / 2 + Math.cos(turn) * rimRadius - width / 2
            y: token.height / 2 + Math.sin(turn) * rimRadius - height / 2
        }
    }

    // The gesture of a throw this seat replied to, raised above its head: the reply reads on the
    // field itself rather than only on the dock's line, and follows the seat it belongs to. The
    // bubble flies toward the point the replies meet at and is gone when the clash is over; a seat
    // that gave no reply raises none.
    Item {
        id: throwBubble

        readonly property real size: token.diameter * 0.62

        height: size
        objectName: "throwGesture"
        visible: token.throwGesture >= 0
        width: size
        x: token.width / 2 - width / 2 + token.throwReachX * token.throwClash
        y: -height / 2 - token.diameter * 0.43 + token.throwReachY * token.throwClash

        Rectangle {
            anchors.fill: parent
            border.color: "#ffd54f"
            border.width: 2
            color: "#cc1a1a1a"
            radius: width / 2
        }

        // Rock: a closed fist reads as a solid disc.
        Rectangle {
            anchors.centerIn: parent
            color: "#ffd54f"
            height: parent.height * 0.5
            radius: width / 2
            visible: token.throwGesture === 0
            width: parent.width * 0.5
        }

        // Scissors: two fingers crossed.
        Item {
            anchors.fill: parent
            visible: token.throwGesture === 1

            Rectangle {
                anchors.centerIn: parent
                color: "#ffd54f"
                height: parent.height * 0.14
                rotation: 45
                width: parent.width * 0.6
            }

            Rectangle {
                anchors.centerIn: parent
                color: "#ffd54f"
                height: parent.height * 0.14
                rotation: -45
                width: parent.width * 0.6
            }
        }

        // Paper: a flat sheet.
        Rectangle {
            anchors.centerIn: parent
            color: "#ffd54f"
            height: parent.height * 0.52
            radius: 2
            visible: token.throwGesture === 2
            width: parent.width * 0.42
        }
    }
}
