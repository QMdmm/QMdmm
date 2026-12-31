// SPDX-License-Identifier: AGPL-3.0-or-later

import QtQuick 2.15
import QtTest 1.2

// Guards the star the match is played on: one city node per seat around the village, at the angles
// the design fixes (issue #33), and a token for each seat on the place that seat holds. The seat
// this side holds lands on its count's base angle, and the rest follow one step of a full turn
// apart. A token whose seat has died tips over and goes grey, while the node it stands on stays.
//
// The nodes are read off the objects -- where each one was placed -- and the angle is recovered
// from that position with the inverse of the mapping, so the mapping itself is on trial and not
// just the arithmetic behind it.
//
// The tokens read the seats out of the room mirror rather than out of objects made up here: what a
// token shows has to follow a seat that moves or loses health, and only something that announces its
// own changes can tell a binding that follows from one that never moves.
//
// The field is built at the size the window's logical layer gives it at the design's reference
// size (1280x720): 1820 wide in logical units, less the dock and its margin, and 1024 tall.
TestCase {
    id: testCase

    // The field's size, derived here rather than taken from the scene: the numbers are the
    // design's (the dock is 458 wide and keeps a margin of 17.2% of the width), and a case that
    // read them off the scene could not tell a field that follows the dock from one that does not.
    readonly property real fieldHeight: 1024

    // What the field is given to show a moved seat (its half-second walk and the bounce that ends
    // it), a recomputed binding, a badge or the quarter-second fall, in milliseconds. The cases
    // using this bound read 0.003 to 0.483 s on a development tree before the walk was animated,
    // and the walk cases read 0.5 to 1.0 s with it, the longer readings being the walk and its
    // landing. The runner prints no per-case time, just the suite line: the gui smoke suite read
    // 49.82 s (ubuntu-latest MinSizeRel) to 296.91 s (windows-latest Debug) across the cells of
    // run 52302510270. Five seconds is clear of a half-second walk and far above a turn of the
    // event loop.
    readonly property int fieldUpdateWithinMs: 5000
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

    // The bridge drives the engine's own client (`game`, shared with the other cases), so a room it
    // filled is left behind: nothing of this file's is to be still connected for the next one.
    function cleanup() {
        game.disconnectAll();
    }

    // A room of real seats, written into the mirror the way a server would have left it by the time
    // it asks this side to act: one seat per city, and this side in the village. False when the
    // bridge has no room to fill.
    function fillRoom(seats) {
        game.connectOnline("QMdmmUnstartedServer", "Tester");
        return bridgeDriver.fillRoom(game, seats);
    }

    function findByObjectName(root, name) {
        for (let i = 0; i < root.children.length; ++i) {
            const child = root.children[i];
            if (child.objectName === name)
                return child;
            const found = findByObjectName(child, name);
            if (found !== null)
                return found;
        }
        return null;
    }

    // How much of the bar the health fills, read off the bar itself: what the token shows, not what
    // it was handed.
    function healthFractionOf(token) {
        const fill = findByObjectName(token, "tokenHealthFill");
        verify(fill !== null, "the token carries a health bar");
        return fill.width / fill.parent.width;
    }

    // Whether a colour reads as grey: no channel stands out from the others, which is what "greyed
    // out" is. A hex value would turn a change of palette into a failure about the palette.
    function isGrey(colour) {
        return Math.abs(colour.r - colour.g) < 0.004 && Math.abs(colour.g - colour.b) < 0.004;
    }

    function makeField(count, mineSeat, seats, host) {
        const comp = Qt.createComponent(Qt.resolvedUrl("../qml/Battlefield.qml"));
        tryCompare(comp, "status", Component.Ready);
        verify(comp.status === Component.Ready, "Battlefield should load");

        const names = [];
        const places = ["Village"];
        for (let i = 1; i <= count; ++i) {
            names.push("Bot " + i);
            places.push("City " + i);
        }

        const field = createTemporaryObject(comp, host === undefined ? testCase : host, {
                                                "height": fieldHeight,
                                                "myName": mineSeat === undefined ? "" : names[mineSeat - 1],
                                                "placeNames": places,
                                                "playerNames": names,
                                                "players": seats === undefined ? [] : seats,
                                                "width": fieldWidth
                                            });
        verify(field !== null, "Battlefield should instantiate");
        return field;
    }

    // A field of real seats drawn in a window of its own. The test case is not on screen, so a token
    // that is only shown, or only animated, in a window would read as one that never moved -- and a
    // reading of `visible` off it would be false whatever the token does.
    function makeShownField(count) {
        verify(fillRoom(count), "the bridge has a room to fill");
        const win = createTemporaryObject(windowComponent, testCase);
        verify(win !== null, "the host window should be created");
        verify(waitForRendering(win.contentItem), "the window should reach the screen");
        const host = createTemporaryObject(hostComponent, win.contentItem);
        verify(host !== null, "the host item should be created");
        return makeField(count, 1, game.players, host);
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

    function test_aFallenSeatLiesOnItsSideInGrey() {
        // A player who has died stays on the field -- the node is the place, and a place does not
        // leave when the player on it does -- and reads as one who is out: the stand-in tips over
        // and everything on it goes under a film of grey. The tip and the film are read off what is
        // drawn rather than off the flag that drove them, so the state and the transition into it
        // are both on trial.
        const field = makeShownField(4);
        const token = tokenOf(field, "Seat 2");
        verify(token !== null, "Seat 2 has a token");
        const film = findByObjectName(token, "tokenFallen");
        verify(film !== null, "the token carries the film a fallen seat goes under");
        verify(!film.visible, "a player still in the match is drawn as one");
        near(token.rotation, 0, 0.000001, "and stands upright");

        const player = token.player;
        const node = centreOf(nodeOfSeat(cityNodes(field), 2));
        player.hp = 0;
        verify(token.fallen, "health at zero is a seat that has fallen");
        near(token.rotation, 0, 0.000001, "which is still upright in the same breath: it falls rather than being down");
        // The fall is a quarter of a second whatever the machine does, so this bound is waiting for
        // the animation to be over rather than for a machine to be fast enough.
        tryVerify(function () {
            return Math.abs(token.rotation - 90) < 0.01;
        }, fieldUpdateWithinMs, "the stand-in tips over");
        verify(token.visible, "and stays on the field");
        near(centreOf(token).x, node.x, 0.000001, "on the node of the place it holds, across");
        near(centreOf(token).y, node.y, 0.000001, "and down");
        compare(cityNodes(field).length, 4, "the node it stands on is still on the field");
        verify(film.visible, "while everything drawn on it goes under the film");
        verify(isGrey(film.color), "a film of grey: " + film.color);
        verify(film.color.a > 0.5, "that covers what is under it rather than tinting it: " + film.color.a);
    }

    function test_aFieldWithNoSeatsIsJustItsVillage() {
        // Before a room exists there is nothing to spread, and drawing a ring anyway would put
        // cities on the field that the match does not have.
        const field = makeField(0);
        compare(cityNodes(field).length, 0, "no seats, no cities");
        verify(villageOf(field) !== null, "the village is still the centre of the field");
    }

    function test_aSeatComesBackUprightWithoutFalling() {
        // The start of a round puts every seat back on the place it holds, and the seats that died
        // in the last one come back with it. They are upright in the same breath rather than
        // climbing back up: a return is not a fall upwards, and a round that animated every seat
        // home would animate the whole field at every round start.
        const field = makeShownField(4);
        const token = tokenOf(field, "Seat 2");
        verify(token !== null, "Seat 2 has a token");
        const player = token.player;

        player.hp = 0;
        tryVerify(function () {
            return Math.abs(token.rotation - 90) < 0.01;
        }, fieldUpdateWithinMs, "the seat goes down");

        player.hp = player.maxHp;
        verify(!token.fallen, "health is a seat that is back in the match");
        near(token.rotation, 0, 0.000001, "and is upright at once, without climbing back up");
    }

    function test_aSeatThatArrivesLandsWithABounce() {
        // The walk ends with a small swell of the token on the node it reached, which settles back
        // to its own size: read off the scale the token is drawn at, since a seat that is only
        // placed on its node never leaves its own size.
        verify(fillRoom(4), "the bridge has a room to fill");
        const field = makeField(4, 1, game.players);
        const token = tokenOf(field, "Seat 2");
        verify(token !== null, "Seat 2 has a token");
        near(token.scale, 1, 0.000001, "a seat at rest is drawn at its own size");

        token.player.place = 1;
        tryVerify(function () {
            return token.scale > 1.02;
        }, fieldUpdateWithinMs, "the token swells as it lands on the node it walked to");
        tryVerify(function () {
            return Math.abs(token.scale - 1) < 0.000001;
        }, fieldUpdateWithinMs, "and settles back to its own size");
    }

    function test_aTokenCarriesTheNameTheSeatIsCalledOnScreen() {
        // The token stands for a player rather than for a seat number, so it says what the room
        // calls that player. A name the scene has not filled in reads as the internal one, which is
        // what the room itself calls the seat.
        verify(fillRoom(4), "the bridge has a room to fill");
        const field = makeField(4, 1, game.players);

        field.screenNames = {
            "Seat 2": "Player Two"
        };
        const named = tokenOf(field, "Seat 2");
        verify(named !== null, "the second seat has a token");
        tryVerify(function () {
            return named.label === "Player Two";
        }, fieldUpdateWithinMs, "the token says what the seat is called on screen");

        compare(tokenOf(field, "Seat 3").label, "Seat 3", "a seat with no name of its own reads as the one the room gave it");
    }

    function test_aTokenFollowsTheSeatToThePlaceItMovesTo() {
        // Where a token stands is the place its seat holds, not the place it was drawn at: a seat
        // that moves is drawn on the node it moved to, and the node it left is empty. The city this
        // side would hold is the one place nobody stands on -- this side is in the village -- so the
        // seat that moves there is the only one on it and lands on its centre. The move is walked:
        // the token is still on the node it left when the seat has already moved, and only then
        // crosses the field.
        verify(fillRoom(4), "the bridge has a room to fill");
        const field = makeField(4, 1, game.players);
        const token = tokenOf(field, "Seat 2");
        verify(token !== null, "Seat 2 has a token");
        const start = centreOf(nodeOfSeat(cityNodes(field), 2));
        near(centreOf(token).x, start.x, 0.000001, "the seat starts in its own city across");
        near(centreOf(token).y, start.y, 0.000001, "and down");

        token.player.place = 1;
        near(centreOf(token).x, start.x, 0.000001, "the seat has moved but the token still stands where it did across");
        near(centreOf(token).y, start.y, 0.000001, "and down, before the walk has carried it");
        // A turn of the loop lets the walk start: a token that was placed instead would be on the
        // node it moved to already, while a walked one is only setting out from where it stood.
        wait(0);
        near(centreOf(token).x, start.x, 0.000001, "the walk sets out from the node it left across");
        near(centreOf(token).y, start.y, 0.000001, "and down");
        tryVerify(function () {
            const target = centreOf(nodeOfSeat(cityNodes(field), 1));
            return Math.abs(centreOf(token).x - target.x) < 0.000001 && Math.abs(centreOf(token).y - target.y) < 0.000001;
        }, fieldUpdateWithinMs, "the token is drawn on the city the seat moved to");
        verify(Math.abs(centreOf(token).x - start.x) > 1, "and no longer on the one it left");
    }

    function test_aTokenWithNoSeatLeavesNoTypeErrorInTheLog() {
        // A token reads its seat through bindings, and the seat can be gone while the token is
        // still drawn: the room lets the seats go when this side disconnects. The readings that
        // answer for a token holding no seat (see PlayerToken) keep that stretch from asking a
        // null, and asking anyway leaves its verdict in the log rather than on anything the token
        // shows -- so the log is what is read here, from the field being built through the seats
        // arriving and then leaving.
        logWatch.watch();
        const field = makeField(4);
        verify(fillRoom(4), "the bridge has a room to fill");
        field.players = game.players;
        tryVerify(function () {
            return tokensOf(field).length === 4;
        }, fieldUpdateWithinMs, "the seats arrive on the field");
        game.disconnectAll();
        wait(0);
        compare(logWatch.countContaining("TypeError"), 0, "no reading off a token asks a seat it does not hold");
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

    function test_everySeatStandsOnThePlaceItHolds() {
        // One token per seat, each on the node of the place that seat holds: the seat this side
        // holds is in the village and every other seat is in the city its seat names. The node is
        // read off the field, so a token placed by its own arithmetic instead of the ring's would
        // be red here.
        verify(fillRoom(4), "the bridge has a room to fill");
        const field = makeField(4, 1, game.players);
        const tokens = tokensOf(field);
        compare(tokens.length, 4, "one token per seat");

        const village = centreOf(villageOf(field));
        const cities = cityNodes(field);
        for (let i = 0; i < tokens.length; ++i) {
            const place = tokens[i].player.place;
            const node = place === 0 ? village : centreOf(nodeOfSeat(cities, place));
            const centre = centreOf(tokens[i]);
            near(centre.x, node.x, 0.000001, "seat " + tokens[i].player.objectName + " stands across its place");
            near(centre.y, node.y, 0.000001, "seat " + tokens[i].player.objectName + " stands down its place");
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

    function test_theBadgesFollowTheKit() {
        // The kit is a badge per item, as the card carries it: one appears when the seat takes the
        // item and goes when it loses it, and the badge of an item it never had is not invented.
        // A badge is read by whether it is shown, and an item reads as shown only while the items
        // above it do -- the test case is not on screen, so the field is drawn in a window.
        verify(fillRoom(4), "the bridge has a room to fill");
        const win = createTemporaryObject(windowComponent, testCase);
        verify(win !== null, "the host window should be created");
        verify(waitForRendering(win.contentItem), "the window should reach the screen");
        const host = createTemporaryObject(hostComponent, win.contentItem);
        verify(host !== null, "the host item should be created");

        const field = makeField(4, 1, game.players, host);
        const token = tokenOf(field, "Seat 2");
        verify(token !== null, "Seat 2 has a token");
        const player = token.player;
        const knife = findByObjectName(token, "tokenKnife");
        const horse = findByObjectName(token, "tokenHorse");
        verify(knife !== null && horse !== null, "the token carries a badge for each item");

        player.hasKnife = false;
        player.hasHorse = false;
        verify(!knife.visible && !horse.visible, "a seat with nothing carries no badge");

        player.hasKnife = true;
        tryVerify(function () {
            return knife.visible;
        }, fieldUpdateWithinMs, "a knife on the seat is a badge on the token");
        verify(!horse.visible, "and the horse badge is not invented");

        player.hasKnife = false;
        player.hasHorse = true;
        tryVerify(function () {
            return horse.visible;
        }, fieldUpdateWithinMs, "a horse on the seat is a badge on the token");
        verify(!knife.visible, "and the knife badge goes with the knife");
    }

    function test_theFallIsNotPlayedAgainWhileTheSeatStaysDown() {
        // A fallen seat keeps being read -- the health of a seat that is out is still the server's
        // to write -- and none of those readings is a second fall: the tip stays where it landed
        // instead of starting over.
        const field = makeShownField(4);
        const token = tokenOf(field, "Seat 2");
        verify(token !== null, "Seat 2 has a token");
        const player = token.player;

        player.hp = 0;
        tryVerify(function () {
            return Math.abs(token.rotation - 90) < 0.01;
        }, fieldUpdateWithinMs, "the seat goes down");

        player.hp = -5;
        verify(token.fallen, "and stays down");
        near(token.rotation, 90, 0.000001, "while another reading off it does not tip it again");
    }

    function test_theHealthBarFollowsTheHealth() {
        // The fraction the bar fills and the colour it is read in, read off the bar rather than off
        // the player: a token that was handed a number once would keep it when the health moved.
        verify(fillRoom(4), "the bridge has a room to fill");
        const field = makeField(4, 1, game.players);
        const token = tokenOf(field, "Seat 2");
        verify(token !== null, "Seat 2 has a token");
        const player = token.player;

        player.hp = player.maxHp;
        tryVerify(function () {
            return Math.abs(healthFractionOf(token) - 1) < 0.000001;
        }, fieldUpdateWithinMs, "a seat at full health fills the bar");

        player.hp = Math.round(player.maxHp / 2);
        tryVerify(function () {
            return Math.abs(healthFractionOf(token) - 0.5) < 0.01;
        }, fieldUpdateWithinMs, "half the health is half the bar");

        player.hp = 1;
        tryVerify(function () {
            return String(findByObjectName(token, "tokenHealthFill").color) === "#e53935";
        }, fieldUpdateWithinMs, "a seat close to death reads red rather than green");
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

    function test_theSeatsOnOnePlaceSpreadAcrossIt() {
        // The village takes every seat that moves into it, so a place can hold more than one token.
        // What is read here is that they are told apart on screen: same height, distinct positions
        // centred on the village, and close enough together to read as the group of that place.
        verify(fillRoom(4), "the bridge has a room to fill");
        const field = makeField(4, 1, game.players);
        for (let i = 0; i < game.players.length; ++i)
            game.players[i].place = 0;

        const tokens = tokensOf(field);
        compare(tokens.length, 4, "a token is drawn for each seat");
        // Moving into the village is a move like any other, so it is walked there: the spread is
        // read once every walk has arrived.
        tryVerify(function () {
            for (let i = 0; i < tokens.length; ++i) {
                if (Math.abs(centreOf(tokens[i]).y - fieldHeight / 2) >= 0.000001)
                    return false;
            }
            return true;
        }, fieldUpdateWithinMs, "every seat walks into the village");
        const across = [];
        for (let i = 0; i < tokens.length; ++i) {
            near(centreOf(tokens[i]).y, fieldHeight / 2, 0.000001, "seat " + tokens[i].player.objectName + " stands on the village");
            across.push(centreOf(tokens[i]).x);
        }
        across.sort(function (a, b) {
            return a - b;
        });

        for (let i = 1; i < across.length; ++i) {
            verify(across[i] - across[i - 1] > 0, "tokens on one place are told apart: " + across[i - 1] + " and " + across[i]);
            verify(across[i] - across[i - 1] < tokens[0].width * 2, "and still read as the group of that place");
        }
        near((across[0] + across[across.length - 1]) / 2, field.width / 2, 0.000001, "the group is centred on the village");
    }

    // The token drawn for one seat, found by the name the room gave that seat -- the token carries
    // the seat it stands for, and reads its place off it.
    function tokenOf(field, seatName) {
        const tokens = tokensOf(field);
        for (let i = 0; i < tokens.length; ++i) {
            if (tokens[i].player.objectName === seatName)
                return tokens[i];
        }
        return null;
    }

    function tokensOf(field) {
        const found = [];
        for (let i = 0; i < field.children.length; ++i) {
            if (field.children[i].objectName === "playerToken")
                found.push(field.children[i]);
        }
        return found;
    }

    function villageOf(field) {
        for (let i = 0; i < field.children.length; ++i) {
            if (field.children[i].objectName === "villageNode")
                return field.children[i];
        }
        return null;
    }

    name: "Battlefield"

    // The field the badge case draws in, for the reason that case gives: an item is only shown
    // while everything above it is, and the test case is not.
    Component {
        id: hostComponent

        Item {
        }
    }

    Component {
        id: windowComponent

        Window {
            height: fieldHeight
            visible: true
            width: 1820
        }
    }
}
