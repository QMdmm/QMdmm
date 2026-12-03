// SPDX-License-Identifier: AGPL-3.0-or-later

import QtQuick 2.15
import QtTest 1.2

// Guards the star the match is played on: one city node per seat around the village, at the angles
// the design fixes (issue #33). The seat this side holds lands on its count's base angle, and the
// rest follow one step of a full turn apart.
//
// The nodes are read off the objects -- where each one was placed -- and the angle is recovered
// from that position with the inverse of the mapping, so the mapping itself is on trial and not
// just the arithmetic behind it.
//
// The field is built at the size the window's logical layer gives it at the design's reference
// size (1280x720): 1820 wide in logical units, less the dock and its margin, and 1024 tall.
TestCase {
    id: testCase

    // The field's size, derived here rather than taken from the scene: the numbers are the
    // design's (the dock is 458 wide and keeps a margin of 17.2% of the width), and a case that
    // read them off the scene could not tell a field that follows the dock from one that does not.
    readonly property real fieldHeight: 1024
    readonly property real fieldWidth: 1820 - 458 - Math.round(1820 * 0.172)

    // The angle a node ended up at, degrees clockwise from the top of the field: the inverse of
    // the placement the component does, so a node put in the wrong place reads as the wrong angle.
    function angleOf(field, node) {
        const centre = centreOf(node);
        const dx = centre.x - field.width / 2;
        const dy = field.height / 2 - centre.y;
        const degrees = Math.atan2(dx, dy) * 180 / Math.PI;
        return degrees < 0 ? degrees + 360 : degrees;
    }

    // The design's table of base angles, held here so that a change to the component's copy has to
    // answer to this one. A count past the table takes 135.
    function baseAngleOf(count) {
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

    function centreOf(node) {
        return {
            "x": node.x + node.width / 2,
            "y": node.y + node.height / 2
        };
    }

    function cityNodes(field) {
        const found = [];
        for (let i = 0; i < field.children.length; ++i) {
            if (field.children[i].objectName === "cityNode")
                found.push(field.children[i]);
        }
        return found;
    }

    function makeField(count, mineSeat) {
        const comp = Qt.createComponent(Qt.resolvedUrl("../qml/Battlefield.qml"));
        tryCompare(comp, "status", Component.Ready);
        verify(comp.status === Component.Ready, "Battlefield should load");

        const names = [];
        const places = ["Village"];
        for (let i = 1; i <= count; ++i) {
            names.push("Bot " + i);
            places.push("City " + i);
        }

        const field = createTemporaryObject(comp, testCase, {
                                                "height": fieldHeight,
                                                "myName": mineSeat === undefined ? "" : names[mineSeat - 1],
                                                "placeNames": places,
                                                "playerNames": names,
                                                "width": fieldWidth
                                            });
        verify(field !== null, "Battlefield should instantiate");
        return field;
    }

    function near(actual, expected, tolerance, message) {
        verify(Math.abs(actual - expected) <= tolerance, message + ": " + actual + " against " + expected);
    }

    function nodeOfSeat(nodes, seat) {
        for (let i = 0; i < nodes.length; ++i) {
            if (nodes[i].seat === seat)
                return nodes[i];
        }
        return null;
    }

    function test_aFieldWithNoSeatsIsJustItsVillage() {
        // Before a room exists there is nothing to spread, and drawing a ring anyway would put
        // cities on the field that the match does not have.
        const field = makeField(0);
        compare(cityNodes(field).length, 0, "no seats, no cities");
        verify(villageOf(field) !== null, "the village is still the centre of the field");
    }

    function test_everyCountGetsOneNodePerSeatAndOneVillage() {
        // What the count decides: how many cities there are and where the ring sits. The village
        // does not move with either -- it is the centre of the field, which is the one thing the
        // design settles outright.
        for (let count = 2; count <= 11; ++count) {
            const field = makeField(count);
            const nodes = cityNodes(field);

            compare(nodes.length, count, "one city node per seat at " + count + " seats");

            const seats = [];
            for (let i = 0; i < nodes.length; ++i)
                seats.push(nodes[i].seat);
            seats.sort(function (a, b) {
                return a - b;
            });
            const expected = [];
            for (let i = 1; i <= count; ++i)
                expected.push(i);
            compare(seats.join(","), expected.join(","), "the nodes carry the seats at " + count + " seats");

            const village = villageOf(field);
            verify(village !== null, "the field has its village at " + count + " seats");
            near(centreOf(village).x, field.width / 2, 0.000001, "the village is across the middle at " + count + " seats");
            near(centreOf(village).y, field.height / 2, 0.000001, "the village is down the middle at " + count + " seats");
        }
    }

    function test_noNodeOverlapsAnotherOrLeavesTheField() {
        // What the count can break: nodes that grow until they touch, and a ring so wide the
        // rightmost node runs into the dock's strip. Each is read off the placed nodes, not off the
        // radius the component reports.
        for (let count = 2; count <= 11; ++count) {
            const field = makeField(count);
            const nodes = cityNodes(field);

            for (let i = 0; i < nodes.length; ++i) {
                const centre = centreOf(nodes[i]);
                const radius = nodes[i].width / 2;
                verify(centre.x - radius >= 0 && centre.x + radius <= field.width, "node " + nodes[i].seat + " stays inside the field across, at " + count + " seats");
                verify(centre.y - radius >= 0 && centre.y + radius <= field.height, "node " + nodes[i].seat + " stays inside the field down, at " + count + " seats");

                for (let j = i + 1; j < nodes.length; ++j) {
                    const other = centreOf(nodes[j]);
                    const apart = Math.sqrt(Math.pow(centre.x - other.x, 2) + Math.pow(centre.y - other.y, 2));
                    verify(apart > nodes[i].width, "nodes " + nodes[i].seat + " and " + nodes[j].seat + " stand apart at " + count + " seats: " + apart + " against "
                           + nodes[i].width);
                }
            }
        }
    }

    function test_theRingTakesTheSameStepBetweenEveryPairOfSeats() {
        // Evenly spread, whatever the count: the difference between neighbouring seats is a full
        // turn divided by the count. Eleven seats are what tells a fractional step from a rounded
        // one -- 32.73 against 33 is the difference between a ring that closes and one that does
        // not.
        for (let count = 2; count <= 11; ++count) {
            const field = makeField(count);
            const nodes = cityNodes(field);
            const angles = [];
            for (let i = 0; i < nodes.length; ++i)
                angles.push(angleOf(field, nodes[i]));
            angles.sort(function (a, b) {
                return a - b;
            });

            for (let i = 1; i < angles.length; ++i)
                near(angles[i] - angles[i - 1], 360 / count, 0.000001, "the step between neighbours at " + count + " seats");

            near(angles[angles.length - 1] - angles[0], (count - 1) * 360 / count, 0.000001, "the seats span the ring at " + count + " seats");
        }
    }

    function test_theRingTurnsWithTheSeatThisSideHolds() {
        // The same seats, this side holding a different one: every node moves, because the ring is
        // anchored on the seat this side holds rather than on seat 1. A ring drawn from seat 1
        // would leave the two fields identical.
        const mine = makeField(4, 1);
        const other = makeField(4, 2);

        near(angleOf(mine, nodeOfSeat(cityNodes(mine), 1)), 135, 0.000001, "holding seat 1 puts it on the base angle");
        near(angleOf(other, nodeOfSeat(cityNodes(other), 1)), 45, 0.000001, "holding seat 2 turns seat 1 back a step");
        near(angleOf(other, nodeOfSeat(cityNodes(other), 2)), 135, 0.000001, "and puts the seat this side holds on the base angle");
    }

    function test_theSeatThisSideHoldsLandsOnTheBaseAngle() {
        // The ring is anchored on the seat this side holds, so that seat reads the table's entry
        // for its count. Four seats are the count the design states outright: the seat this side
        // holds sits at the lower right.
        for (let count = 2; count <= 11; ++count) {
            const mine = count - 1;
            const field = makeField(count, mine);
            const node = nodeOfSeat(cityNodes(field), mine);
            verify(node !== null, "the seat this side holds has a node at " + count + " seats");

            near(angleOf(field, node), baseAngleOf(count), 0.000001, "the seat this side holds sits on the base angle at " + count + " seats");

            if (count === 4) {
                const centre = centreOf(node);
                verify(centre.x > field.width / 2 && centre.y > field.height / 2, "four seats put the seat this side holds at the lower right");
                near(angleOf(field, node), 135, 0.000001, "and at the table's 135 degrees");
            }
        }
    }

    function villageOf(field) {
        for (let i = 0; i < field.children.length; ++i) {
            if (field.children[i].objectName === "villageNode")
                return field.children[i];
        }
        return null;
    }

    name: "Battlefield"
}
