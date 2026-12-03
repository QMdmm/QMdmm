// SPDX-License-Identifier: AGPL-3.0-or-later

import QtQuick 6.5

// The ground a match is played on: the village at the centre of the field, and one city node per
// seat around it. It draws the places; who stands on them is built on top of this.
//
// The ring comes from the design (issue #33): a count has a base angle, and each seat turns that
// base by a full turn divided by the count, so the seat this side holds always lands on the base
// angle and the others follow it around. The base is a table, not a derivation -- its entries are
// what put the counts with few seats on a regular shape, and a count past the table takes 135 as
// well.
//
// The field is as tall as the logical layer the window draws (see main.qml): the village sits at
// the middle of the field, and the field's height is a bound on the ring's radius.
Item {
    id: battlefield

    readonly property real centreX: width / 2
    readonly property real centreY: height / 2
    property string myName: ""

    // The seat this side holds, counting from one, or 0 when this side is not among the names.
    readonly property int mySeat: {
        for (let i = 0; i < playerNames.length; ++i) {
            if (playerNames[i] === myName)
                return i + 1;
        }
        return 0;
    }
    // The diameter of a node, as a fraction of the radius that holds whatever the count is: a
    // crowded ring is answered by the star being smaller, never by nodes that shrink one by one.
    readonly property real nodeDiameter: 0.46 * ringRadius

    // What each node says, indexed by place: entry 0 names the village, entry N names the city of
    // seat N. The scene fills this in, because the bridge is where the names of the places are
    // written for translation. A place with no entry is drawn without a label.
    property var placeNames: []
    // The internal names of the players, in seat order: the room keeps them in the order of their
    // names, and a seat is a position in that order, not the order people sat down. A case that
    // wants the ring without a seat leaves myName out and gets it anchored on seat 1.
    property var playerNames: []
    // The radius of the ring: a fraction of the field's narrower extent, so that a field wider
    // than it is tall keeps the star off its top and bottom edges.
    readonly property real ringRadius: Math.min(0.8 * width, 0.9 * height) * 0.34
    readonly property int seatCount: playerNames.length

    // The base angle of a count, in degrees, measured from the top of the field and turning
    // clockwise. The entries below are the design's table; a count past it takes 135.
    function baseAngle(count) {
        if (count === 2)
            return 135;
        if (count === 3)
            return 120;
        if (count === 4)
            return 135;
        if (count === 5)
            return 144;
        if (count === 6)
            return 120;
        if (count === 7)
            return 900 / 7;
        if (count === 8)
            return 112.5;
        if (count === 9)
            return 140;
        return 135;
    }

    // Where a seat sits on the ring: the base, turned one step per seat away from the seat this
    // side holds -- so that seat lands on the base angle itself. A room with fewer than two seats
    // has no ring to spread, and a field that names nobody anchors the ring on seat 1.
    function seatAngle(seat) {
        const anchor = mySeat >= 1 ? mySeat : 1;
        if (seatCount < 2)
            return baseAngle(seatCount);
        return baseAngle(seatCount) + (seat - anchor) * 360 / seatCount;
    }

    // The degrees above are turned into a place on the field: the top of the field is zero and the
    // turn goes clockwise, which is a sine across and a cosine up.
    function seatX(seat) {
        return centreX + ringRadius * Math.sin(seatAngle(seat) * Math.PI / 180);
    }

    function seatY(seat) {
        return centreY - ringRadius * Math.cos(seatAngle(seat) * Math.PI / 180);
    }

    // One node per seat. The node is the place rather than the player: the room numbers the cities
    // by seat, so the node drawn for seat N is City N, and a label reads its word off placeNames.
    Repeater {
        model: battlefield.seatCount

        Rectangle {
            id: cityNode

            // The seat is the node's own number, so a case can say which one it is looking at.
            property int seat: index + 1

            border.color: "#666666"
            border.width: 2
            color: "#22000000"
            height: battlefield.nodeDiameter
            objectName: "cityNode"
            radius: width / 2
            width: battlefield.nodeDiameter
            x: battlefield.seatX(seat) - width / 2
            y: battlefield.seatY(seat) - height / 2

            Text {
                anchors.horizontalCenter: parent.horizontalCenter
                anchors.top: parent.bottom
                anchors.topMargin: 6
                color: "white"
                elide: Text.ElideRight
                font.pixelSize: 18
                horizontalAlignment: Text.AlignHCenter
                text: battlefield.placeNames.length > cityNode.seat ? battlefield.placeNames[cityNode.seat] : ""
                width: parent.width
            }
        }
    }

    // The village: the one place that is not a seat, and the one that never moves.
    Rectangle {
        id: villageNode

        border.color: "#888888"
        border.width: 3
        color: "#22000000"
        height: battlefield.nodeDiameter
        objectName: "villageNode"
        radius: width / 2
        width: battlefield.nodeDiameter
        x: battlefield.centreX - width / 2
        y: battlefield.centreY - height / 2

        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.top: parent.bottom
            anchors.topMargin: 6
            color: "white"
            elide: Text.ElideRight
            font.pixelSize: 18
            horizontalAlignment: Text.AlignHCenter
            text: battlefield.placeNames.length > 0 ? battlefield.placeNames[0] : ""
            width: parent.width
        }
    }
}
