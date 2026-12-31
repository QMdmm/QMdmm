// SPDX-License-Identifier: AGPL-3.0-or-later

import QtQuick 6.5

import "."

Item {
    id: scene

    property var actionOptions: []

    // Whether this scene is the page on screen. RootItem binds it from its one authority (its page
    // property); a scene built on its own is active by default. The bridge-facing Connections
    // below are enabled only while this is true: a page that has been left takes no request,
    // result or notice that arrives afterwards.
    property bool active: true

    // ---- properties / logic ----------------------------------------------
    property string activeRequest: ""

    // What each player in the room is, as the server broadcasts it: the cards in the players
    // row spell out their own entry (see PlayerCard). The map follows every change -- a join,
    // a drop, the managed flag.
    property var agentStates: game.agentStates
    // What the corner says after this side gave a request up on its own: the page that was asking
    // goes away, and a request that vanished without a word reads as a connection that broke.
    property string deadlineNote: ""
    readonly property real dockRightMargin: Math.round(width * 0.172)

    // The dock's footprint at the right edge. The field is measured against it as well -- the star
    // is centred on whatever is left of the dock -- so the field and the dock read the same numbers
    // rather than each spelling out its own copy.
    readonly property int dockWidth: 458

    // A view-only log of what the other players did, built from the operation
    // broadcasts the client re-emits as result signals. The match itself is
    // driven by the requests above, which only ever show *your* turn -- without
    // this, everyone else's picks, actions and upgrades happen invisibly. The
    // start of the match and of each round go in as markers, so the lines below
    // them can be read per round (round over is the banner, not a line).
    property var matchLog: []
    // Total number of action orders, on top of the ones still free: the
    // selection overlay shows the range the picks come from.
    property int orderMaximum: 0
    // How many orders the request asks this player to take, and which orders are still free to
    // take.
    property int orderNeed: 0
    property var orderOptions: []
    // One row per order the request asks for, holding an order number or 0 for giving that one up.
    // The length is the request's and never the player's -- see stepOrderSlot.
    property var orderSlots: []
    // How long the server waits for an answer to a request, and the throw's own reading of it:
    // the seconds left before this side stops waiting, or -1 when nothing is counting. Zero is
    // the configuration's "no limit" -- the server leaves its timer unarmed there, so the page
    // counts nothing down and gives nothing up.
    property int requestTimeoutSeconds: game.requestTimeoutSeconds
    // The rock-paper-scissors request: the order the throw is for (0 = the right
    // to act this round) and the internal names of the players in that throw --
    // everyone still alive for 0, everyone striving for that order otherwise.
    property int rpsOrder: 0
    property var rpsRivals: []

    // The rules the match is played under, mirrored from the logic configuration
    // the server broadcasts when a player joins the room. Every field it carries
    // has to be readable on screen; the strip below the top bar spells them out.
    property var rules: game.logicConfiguration
    // When the throw arrived, in the clock the countdown is read off (see throwCountdown).
    property double throwOpenedAt: 0
    property int throwSecondsLeft: -1
    // The pick the press sent (the core's own numbering), -1 until one is sent. The page stays up
    // once it is, with its buttons shut, until the next request arrives: a throw answered twice is
    // a second reply the server reads as noise at best (see sendThrow).
    property int throwSent: -1
    // The action order the action request is for, i.e. the turn being played.
    property int turnOrder: 0
    // How many of the points go to each item on offer: one entry per entry of upgradeOptions, from
    // 0 up to the points no other row has taken. The reply is read off these, so a list of a
    // length the request did not ask for is not a state the page can be in -- see stepUpgrade.
    property var upgradeCounts: []
    property int upgradeNeed: 0
    property var upgradeOptions: []
    property int upgradeRemaining: 0

    // The player asked to leave the game. Leaving is confirmed and carried out by the page holder
    // (RootItem), which owns which scene is on screen: this scene neither disconnects the client
    // nor decides where the window goes next.
    signal disconnectRequested

    // One action broadcast -> one line. Which of toPlayer / toPlace carries
    // the information is decided by the action: the wire leaves the other unset.
    function actionLine(playerName, action, toPlayer, toPlace) {
        const who = game.screenName(playerName);
        if (action === 1)
            return qsTr("%1 bought a knife").arg(who);
        if (action === 2)
            return qsTr("%1 bought a horse").arg(who);
        if (action === 3)
            return qsTr("%1 slashed %2").arg(who).arg(game.screenName(toPlayer));
        if (action === 4)
            return qsTr("%1 kicked %2").arg(who).arg(game.screenName(toPlayer));
        if (action === 5)
            return qsTr("%1 moved to %2").arg(who).arg(game.placeName(toPlace));
        if (action === 6)
            return qsTr("%1 moved %2 to %3").arg(who).arg(game.screenName(toPlayer)).arg(game.placeName(toPlace));
        return qsTr("%1 did nothing").arg(who);
    }

    // One player's state out of the broadcast map. A player the map has not caught up with
    // reads as offline rather than leaving the card blank.
    function agentStateOf(playerName) {
        const state = agentStates[playerName];
        return state === undefined ? 0 : state;
    }

    function appendMatchLog(text) {
        if (!text)
            return;
        // Re-assign rather than mutate in place: a plain JS array carries no
        // change signal, so a Repeater bound to it would never see the line.
        const items = matchLog.slice();
        items.push(text);
        if (items.length > 200)
            items.splice(0, items.length - 200);
        matchLog = items;
    }

    function clearWhenLeaving() {
        activeRequest = "";
        deadlineNote = "";
        throwSent = -1;
        throwSecondsLeft = -1;
        banner.visible = false;
        bannerTimer.stop();
    }

    // The deadline the page keeps itself. The server waits requestTimeout plus its grace period and
    // only then treats the silence as a disconnect, so nothing has gone wrong at zero: what it means
    // is that this side stops waiting and gives the round up -- the server reads that as a real
    // answer and plays the default one for a player who is not there. The page comes down with it,
    // and the corner says why, because one that vanished without a word reads as a broken
    // connection.
    function giveUpOnTheThrow() {
        throwSecondsLeft = 0;
        game.giveUpRequest();
        deadlineNote = qsTr("No pick was sent; the server is still waiting on this throw");
        activeRequest = "";
    }

    function orderSlotIsPass(slot) {
        return orderSlots[slot] === 0;
    }

    function orderSlotLabel(slot) {
        const value = orderSlots[slot];
        return value === 0 ? qsTr("pass") : qsTr("Order %1").arg(value);
    }

    // What one row of the order page may hold: giving that order up, or one of the orders still
    // free.
    function orderValues() {
        return [0].concat(orderOptions);
    }

    // The word for each place the field has a node for: the village, then one city per seat. The
    // words come from the bridge, which is where the names of the places are written for
    // translation.
    function placeNames() {
        const names = [game.placeName(0)];
        for (let i = 0; i < game.players.length; ++i)
            names.push(game.placeName(i + 1));
        return names;
    }

    // Puts up to `points` of them on the row, as many as the item still has to give, and answers
    // with how many were placed.
    function placeUpgradePoints(items, row, points) {
        const placed = Math.min(points, upgradeOptions[row].remaining);
        for (let n = 0; n < placed; ++n)
            items.push(upgradeOptions[row].item);
        return placed;
    }

    // How the punish HP is rounded, spelled out -- the wire carries only the
    // enum's integer value.
    function punishStrategyName(strategy) {
        if (strategy === 0)
            return qsTr("rounded down");
        if (strategy === 1)
            return qsTr("rounded to nearest");
        if (strategy === 2)
            return qsTr("rounded up");
        if (strategy === 3)
            return qsTr("rounded down, plus one");
        return "?";
    }

    function rpsName(rps) {
        if (rps === 0)
            return qsTr("Rock");
        if (rps === 1)
            return qsTr("Scissors");
        if (rps === 2)
            return qsTr("Paper");
        return "?";
    }

    // The request names the players in the struggle by internal name -- all of
    // them, the local player included; the overlay shows them by screen name.
    function rpsPlayerNames() {
        const names = [];
        for (let i = 0; i < rpsRivals.length; ++i)
            names.push(game.screenName(rpsRivals[i]));
        return names.join(", ");
    }

    // What the throw is for, and who is in it. strivedOrder 0 means the throw
    // decides the right to act this round, in which case the core names every
    // player still alive; any other value is an action order, and the core names
    // the players striving for that very order.
    function rpsStakeText() {
        const players = rpsPlayerNames();
        if (rpsOrder === 0)
            return qsTr("This throw is for the right to act this round (players: %1)").arg(players);
        return qsTr("This throw is for action order %1 (contested by %2)").arg(rpsOrder).arg(players);
    }

    // A "<what>: <initial> (up to <maximum>)" rule, for the damage / HP pairs the
    // configuration carries: knife damage, horse damage and max HP.
    function ruleRange(label, from, to) {
        return qsTr("%1: %2 (up to %3)").arg(label).arg(from).arg(to);
    }

    // The rules, one line per group, built so that every field the logic
    // configuration carries is readable: the numbers (HP and damage, initial and
    // maximum) and the switches (punish, 0 HP, let-move, where buying is
    // allowed). The values are the wire's own -- nothing is recomputed here.
    function rulesLines() {
        if (!rules || rules.initialMaxHp === undefined)
            return [];
        const hp = ruleRange(qsTr("max HP"), rules.initialMaxHp, rules.maximumMaxHp);
        const knife = ruleRange(qsTr("knife damage"), rules.initialKnifeDamage, rules.maximumKnifeDamage);
        const horse = ruleRange(qsTr("horse damage"), rules.initialHorseDamage, rules.maximumHorseDamage);
        const shares = qsTr("max HP / %1").arg(rules.punishHpModifier);
        const strategy = punishStrategyName(rules.punishHpRoundStrategy);
        const punish = rules.punishHpModifier > 0 ? qsTr("slash self-punish: %1, %2").arg(shares).arg(strategy) : qsTr("slash self-punish: off");
        const death = rules.zeroHpAsDead ? qsTr("0 HP counts as dead") : qsTr("0 HP is still alive");
        const letMove = rules.enableLetMove ? qsTr("let-move allowed") : qsTr("let-move not allowed");
        const buy = rules.canBuyOnlyInInitialCity ? qsTr("buy: starting city only") : qsTr("buy: any city");
        return [hp + " | " + knife + " | " + horse, punish + " | " + death + " | " + letMove + " | " + buy];
    }

    // What each player is called on screen, keyed by the internal name the room keeps: the field
    // writes that name on the token it draws for the seat.
    function screenNames() {
        const names = ({});
        for (let i = 0; i < game.players.length; ++i)
            names[game.players[i].objectName] = game.screenName(game.players[i].objectName);
        return names;
    }

    // The seats in the order the room keeps them, which is what a seat number means: the room holds
    // its players in the order of their names, so a position in this list is the seat and the ring
    // is drawn off it. Reading that order rather than the order people sat down is the point.
    function seatNames() {
        const names = [];
        for (let i = 0; i < game.players.length; ++i)
            names.push(game.players[i].objectName);
        return names;
    }

    // The press that answers the throw, taken once. The page stays up afterwards with its buttons
    // shut, and this is the state behind that: a throw answered a second time is a reply the server
    // has no request left for, which it reads as a client out of step rather than as a pick.
    function sendThrow(rps) {
        if (throwSent >= 0)
            return;
        game.replyRps(rps);
        throwSent = rps;
        throwSecondsLeft = -1;
    }

    // Move one row to the next value no other row holds, wrapping round. A reply may not name the
    // same order twice: the core refuses such a reply and gives the whole round up when it does,
    // and the reply call has nothing to say so with. Keeping the rule here is therefore what makes
    // every state the page can reach one the core accepts, rather than a check on the way out,
    // where a refusal would already have cost the round.
    function stepOrderSlot(slot, step) {
        if (slot < 0 || slot >= orderSlots.length)
            return;
        const values = orderValues();
        const taken = [];
        for (let i = 0; i < orderSlots.length; ++i) {
            if (i !== slot && orderSlots[i] !== 0)
                taken.push(orderSlots[i]);
        }
        let at = values.indexOf(orderSlots[slot]);
        if (at < 0)
            at = 0;
        for (let tries = 0; tries < values.length; ++tries) {
            at = (at + step + values.length) % values.length;
            if (taken.indexOf(values[at]) < 0) {
                const next = orderSlots.slice();
                next[slot] = values[at];
                orderSlots = next;
                return;
            }
        }
    }

    // One step up or down a row, stopping at the points no other row holds and at what the item
    // itself still has to give: the core turns down a list that names an item more often than it can
    // be raised, and then spends the points for the player (see Logic::upgradeReply).
    function stepUpgrade(row, step) {
        if (row < 0 || row >= upgradeCounts.length)
            return;
        const room = upgradeNeed - (upgradePointsSpent() - upgradeCounts[row]);
        const next = upgradeCounts.slice();
        next[row] = Math.max(0, Math.min(room, upgradeOptions[row].remaining, next[row] + step));
        upgradeCounts = next;
        upgradeRemaining = upgradeNeed - upgradePointsSpent();
    }

    // What the corner says while the throw is open: the seconds this side is still willing to wait,
    // or that there is no limit to wait out. Nothing is said once the pick is sent -- the request
    // is answered, and the countdown is about an answer that has not come.
    function throwCountdownText() {
        if (requestTimeoutSeconds <= 0)
            return qsTr("No time limit");
        return qsTr("%1 s left").arg(throwSecondsLeft);
    }

    function throwSentText() {
        return qsTr("Sent: %1 \u2713").arg(rpsName(throwSent));
    }

    // What the Default button sends: the points on the maximum HP first -- the button says so, and
    // `preferred` names that item off the core's numbering -- as far as it still goes, and then
    // wherever the offer has room, in the order the rows are in. An item the player cannot raise is
    // not on the offer, so a point meant for it would come back as a list the core turns down and
    // then spends itself, knife first: the button pays out within the offer instead.
    function upgradeDefaultItems() {
        const items = [];
        let pointLeft = upgradeNeed;
        for (let i = 0; i < upgradeOptions.length && pointLeft > 0; ++i) {
            if (upgradeOptions[i].preferred)
                pointLeft -= placeUpgradePoints(items, i, pointLeft);
        }
        for (let i = 0; i < upgradeOptions.length && pointLeft > 0; ++i)
            pointLeft -= placeUpgradePoints(items, i, pointLeft);
        return items;
    }

    function upgradeItemName(item) {
        if (item === 0)
            return qsTr("knife damage");
        if (item === 1)
            return qsTr("horse damage");
        if (item === 2)
            return qsTr("max HP");
        return "?";
    }

    // How many points the rows hold between them.
    function upgradePointsSpent() {
        let spent = 0;
        for (let i = 0; i < upgradeCounts.length; ++i)
            spent += upgradeCounts[i];
        return spent;
    }

    // What the page sends: each item once per point that went to it, in the order the rows are in.
    // That is the shape the core reads -- two points on one item is that item named twice, which
    // is the reply a row that was a switch could not express.
    function upgradeReplyItems() {
        const items = [];
        for (let i = 0; i < upgradeOptions.length; ++i) {
            for (let n = 0; n < upgradeCounts[i]; ++n)
                items.push(upgradeOptions[i].item);
        }
        return items;
    }

    anchors.fill: parent

    // A scene that is no longer active has left the game: whatever request page was open is put
    // away, and the Connections below stop listening to the bridge (their enabled reads this same
    // flag), so a request that arrives after the page has left draws nothing and sets nothing.
    onActiveChanged: {
        if (!active)
            clearWhenLeaving();
    }

    // A request that arrives is the one the corner is about, whichever page it brings up: what the
    // deadline of the request before it said is no longer on screen. The throw's own lock clears
    // where the throw arrives, since a re-throw leaves this property at "rps" and never changes it.
    onActiveRequestChanged: {
        if (activeRequest !== "")
            deadlineNote = "";
    }

    // ---- the field --------------------------------------------------------
    // The star the match is played on, drawn below the panels. The drawers slide out over the
    // edge of the field from the right without changing its width: the field is what the dock
    // leaves, and the star is centred on that.
    Battlefield {
        id: battlefield

        anchors.bottom: parent.bottom
        anchors.left: parent.left
        anchors.top: parent.top
        myName: game.localName
        objectName: "battlefield"
        placeNames: scene.placeNames()
        playerNames: scene.seatNames()
        players: game.players
        screenNames: scene.screenNames()
        // The ring around this side's token and the dock's countdown line read the same seconds:
        // the one throwSecondsLeft the countdown timer writes, turned into the share of the wait
        // that is left for the ring.
        waitFraction: scene.requestTimeoutSeconds > 0 ? Math.max(0, Math.min(1, scene.throwSecondsLeft / scene.requestTimeoutSeconds)) : 1
        waitingForReply: scene.activeRequest === "rps" && scene.throwSent < 0
        // What is left of the dock, which is fixed at the right edge with its own margin: the
        // star's centre and radius are read off this width.
        width: parent.width - scene.dockWidth - scene.dockRightMargin
        z: -1
    }

    // ---- top bar ----------------------------------------------------------
    Rectangle {
        id: topbar

        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        color: "#cc000000"
        height: 56

        Text {
            anchors.left: parent.left
            anchors.leftMargin: 16
            anchors.verticalCenter: parent.verticalCenter
            color: "white"
            font.pixelSize: 28
            text: {
                if (game.gameState === "lobby")
                    return qsTr("Lobby: waiting for other players...");
                if (game.gameState === "playing")
                    return qsTr("Match in progress");
                if (game.gameState === "gameover")
                    return qsTr("Match over");
                return "";
            }
        }

        Button {
            anchors.right: parent.right
            anchors.rightMargin: 16
            anchors.verticalCenter: parent.verticalCenter
            height: 44
            objectName: "disconnectButton"
            text: qsTr("Disconnect")
            width: 120

            onClicked: scene.disconnectRequested()
        }
    }

    // ---- player panels ----------------------------------------------------
    Row {
        id: playersRow

        anchors.horizontalCenter: parent.horizontalCenter
        anchors.top: topbar.bottom
        anchors.topMargin: 16
        spacing: 16

        Repeater {
            model: game.players

            PlayerCard {
                agentState: scene.agentStateOf(modelData.objectName)
                displayName: game.screenName(modelData.objectName)
                player: modelData
                you: game.isYou(modelData.objectName)
            }
        }
    }

    // ---- drawers ----------------------------------------------------------
    // The drawers at the right edge replace the log and chat panel that used to sit below
    // the player cards. They cover the field instead of squeezing it, so the field reads the same
    // numbers whether a page is out or not; the record page carries the rules the strip above the
    // log used to spell out, and the chat page is where the room's lines and the box that speaks
    // into it live now. The state page is the carrying surface for its own content.
    SideDrawers {
        id: drawers

        anchors.bottom: parent.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: topbar.bottom
        chatLines: game.chatLog
        connectionState: game.connectionState
        localName: game.localName
        logLines: scene.matchLog
        objectName: "sideDrawers"
        ruleLines: scene.rulesLines()

        onSpeakRequested: function (text) {
            game.speak(text);
        }
    }

    // ---- request dock -----------------------------------------------------
    // The dock keeps the bottom right corner whatever the window is. Its size is the sketch's,
    // in logical units: 322 x 242 on a 1280 x 720 view is 458 x 344 on the 1024-high layer the
    // scene is drawn on, and the gap it leaves on the right is the share of the width the sketch
    // left (17 %), so the match keeps the area the layout gives it.
    //
    // Which page is on screen follows the open request: the strip names the pages and marks the
    // one showing, and no part of it takes a press. Between requests the area carries the last
    // line the match put in the log.
    Item {
        id: requestDock

        readonly property int contentWidth: scene.dockWidth - 2 * padding
        readonly property int dockHeight: 344
        readonly property int padding: 12
        readonly property var pages: ["rps", "order", "action", "upgrade"]

        // What the dock says between requests: why the last page came down on its own, if it did,
        // else the last line the match put in the log, or, before anything has happened, that there
        // is nothing to answer.
        function idleText() {
            if (scene.deadlineNote !== "")
                return scene.deadlineNote;
            if (scene.matchLog.length > 0)
                return scene.matchLog[scene.matchLog.length - 1];
            return qsTr("Nothing to answer right now");
        }

        // What the strip calls each page. The names live in one place so a page added later is
        // one more branch here rather than a second table beside the first.
        function pageLabel(page) {
            if (page === "rps")
                return qsTr("Throw");
            if (page === "order")
                return qsTr("Order");
            if (page === "action")
                return qsTr("Action");
            if (page === "upgrade")
                return qsTr("Upgrade");
            return "";
        }

        anchors.bottom: parent.bottom
        anchors.bottomMargin: 40
        anchors.right: parent.right
        anchors.rightMargin: scene.dockRightMargin
        height: dockHeight
        objectName: "requestDock"
        width: scene.dockWidth

        Rectangle {
            anchors.fill: parent
            border.color: "#666"
            color: "#33000000"
            radius: 10
        }

        Row {
            id: tabStrip

            anchors.left: parent.left
            anchors.leftMargin: requestDock.padding
            anchors.top: parent.top
            anchors.topMargin: requestDock.padding
            spacing: 8

            Repeater {
                model: requestDock.pages

                Rectangle {
                    border.color: activeRequest === modelData ? "#7fd4a0" : "#555"
                    color: activeRequest === modelData ? "#2f4f3f" : "#22000000"
                    height: 34
                    objectName: "requestDockTab"
                    radius: 6
                    width: tabText.width + 20

                    Text {
                        id: tabText

                        anchors.centerIn: parent
                        color: activeRequest === modelData ? "white" : "#999"
                        font.pixelSize: 18
                        text: requestDock.pageLabel(modelData)
                    }
                }
            }
        }

        // What the pages share. Each page fills it; the page that does not need it is the frame's
        // own empty state below.
        Item {
            id: pageArea

            anchors.bottom: parent.bottom
            anchors.bottomMargin: requestDock.padding
            anchors.left: parent.left
            anchors.leftMargin: requestDock.padding
            anchors.right: parent.right
            anchors.rightMargin: requestDock.padding
            anchors.top: tabStrip.bottom
            anchors.topMargin: 8
        }

        // No request open: the last thing the match said stays on screen, so the corner is not
        // blank between turns. Before anything has happened there is nothing to carry.
        Text {
            id: idleLine

            anchors.centerIn: pageArea
            color: "#bbb"
            font.pixelSize: game.fontSizeBody
            horizontalAlignment: Text.AlignHCenter
            text: requestDock.idleText()
            visible: activeRequest === ""
            width: pageArea.width
            wrapMode: Text.Wrap
        }

        // The throw: the picks, and what the throw is for.
        Item {
            id: rpsPage

            anchors.fill: pageArea
            objectName: "rpsPage"
            visible: activeRequest === "rps"

            Column {
                anchors.centerIn: parent
                spacing: 12

                Text {
                    color: "white"
                    font.pixelSize: 30
                    horizontalAlignment: Text.AlignHCenter
                    text: qsTr("Rock-paper-scissors!")
                    width: requestDock.contentWidth
                }

                Text {
                    color: "#ccc"
                    font.pixelSize: game.fontSizeBody
                    horizontalAlignment: Text.AlignHCenter
                    text: rpsStakeText()
                    width: requestDock.contentWidth
                    wrapMode: Text.Wrap
                }

                Row {
                    spacing: 12

                    Button {
                        enabled: throwSent < 0
                        height: 80
                        objectName: "rpsOption"
                        text: qsTr("Rock")
                        width: 120

                        onClicked: sendThrow(0)
                    }

                    Button {
                        enabled: throwSent < 0
                        height: 80
                        objectName: "rpsOption"
                        text: qsTr("Scissors")
                        width: 120

                        onClicked: sendThrow(1)
                    }

                    Button {
                        enabled: throwSent < 0
                        height: 80
                        objectName: "rpsOption"
                        text: qsTr("Paper")
                        width: 120

                        onClicked: sendThrow(2)
                    }
                }

                // The pick that left the page, or the seconds that are left to make one. They are
                // the same line because they exclude each other: a throw that has been answered is
                // not counting anything down.
                Text {
                    color: "#ffd54f"
                    font.pixelSize: game.fontSizeBody
                    horizontalAlignment: Text.AlignHCenter
                    text: throwSent < 0 ? throwCountdownText() : throwSentText()
                    width: requestDock.contentWidth
                    wrapMode: Text.Wrap
                }
            }
        }

        // The action order. One row per order the request asks for, from the moment it arrives: the
        // reply has to carry exactly that many entries -- one short and the core refuses it and the
        // round is given up, one over and it is a protocol error -- so the rows and the reply are
        // the same list, and a row left at pass sends the 0 the core reads as giving that order up.
        // A page that collected picks and counted them on the way out could lose a round without a
        // word; this one cannot express such a reply.
        Item {
            id: orderPage

            anchors.fill: pageArea
            objectName: "orderPage"
            visible: activeRequest === "order"

            Column {
                anchors.centerIn: parent
                spacing: 8

                Text {
                    color: "white"
                    font.pixelSize: 24
                    text: qsTr("Choose action order")
                    width: requestDock.contentWidth
                    wrapMode: Text.Wrap
                }

                Text {
                    color: "#ccc"
                    font.pixelSize: game.fontSizeBody
                    text: qsTr("Action orders go from 1 to %1").arg(orderMaximum)
                    width: requestDock.contentWidth
                    wrapMode: Text.Wrap
                }

                // The rows scroll when a room asks for more orders than the page has height for; the
                // dock was measured for what a turn usually asks for.
                Flickable {
                    id: slotFlick

                    clip: true
                    contentHeight: slotColumn.height
                    height: Math.min(slotColumn.height, 132)
                    width: requestDock.contentWidth

                    Column {
                        id: slotColumn

                        spacing: 6
                        width: slotFlick.width

                        Repeater {
                            model: orderNeed

                            Item {
                                height: 40
                                width: slotColumn.width

                                Row {
                                    anchors.centerIn: parent
                                    spacing: 8

                                    Button {
                                        height: 40
                                        objectName: "orderSlotPrevious"
                                        text: "<"
                                        width: 56

                                        onClicked: stepOrderSlot(index, -1)
                                    }

                                    Text {
                                        color: orderSlotIsPass(index) ? "#999" : "white"
                                        font.pixelSize: game.fontSizeBody
                                        height: 40
                                        horizontalAlignment: Text.AlignHCenter
                                        text: orderSlotLabel(index)
                                        verticalAlignment: Text.AlignVCenter
                                        width: 180
                                    }

                                    Button {
                                        height: 40
                                        objectName: "orderSlotNext"
                                        text: ">"
                                        width: 56

                                        onClicked: stepOrderSlot(index, 1)
                                    }
                                }
                            }
                        }
                    }
                }

                Row {
                    spacing: 12

                    Button {
                        height: 48
                        objectName: "orderConfirm"
                        text: qsTr("Confirm order")
                        width: 200

                        onClicked: {
                            game.replyActionOrder(orderSlots);
                            activeRequest = "";
                        }
                    }

                    // The same reply with every row at pass, as one press: a player who wants none
                    // of the orders left should not have to step each row back.
                    Button {
                        height: 48
                        objectName: "orderYield"
                        text: qsTr("Yield (auto-assign)")
                        width: 200

                        onClicked: {
                            game.yieldActionOrder(orderNeed);
                            activeRequest = "";
                        }
                    }
                }
            }
        }

        // The action.
        Item {
            id: actionPage

            anchors.fill: pageArea
            objectName: "actionPage"
            visible: activeRequest === "action"

            Column {
                anchors.centerIn: parent
                spacing: 10

                Text {
                    color: "white"
                    font.pixelSize: 28
                    text: qsTr("Your turn to act")
                }

                Text {
                    color: "#ccc"
                    font.pixelSize: game.fontSizeBody
                    text: qsTr("Action order %1").arg(turnOrder)
                }

                Flow {
                    spacing: 8
                    width: requestDock.contentWidth - 20

                    Repeater {
                        model: actionOptions

                        Button {
                            height: 56
                            objectName: "actionOption"
                            text: modelData.label
                            width: Math.min(260, requestDock.contentWidth - 20)

                            onClicked: {
                                game.replyAction(modelData.action, modelData.target, modelData.place);
                                activeRequest = "";
                            }
                        }
                    }
                }
            }
        }

        // The upgrade. One row per item on offer, each carrying how many of the points go there:
        // the core takes an item once per point, so two points on the same item is that item twice,
        // and a row that counts is how the page says so. The rows are the reply, so the page cannot
        // express one of a length the request did not ask for -- the same reason the order page's
        // rows are what it sends.
        Item {
            id: upgradePage

            anchors.fill: pageArea
            objectName: "upgradePage"
            visible: activeRequest === "upgrade"

            Column {
                anchors.centerIn: parent
                spacing: 8

                Text {
                    color: "white"
                    font.pixelSize: 26
                    text: qsTr("Upgrade (%1 more)").arg(upgradeRemaining)
                    width: requestDock.contentWidth
                    wrapMode: Text.Wrap
                }

                // One row per item, and there are as many items as the core can raise: the rows and
                // the buttons fit the height the dock was measured at, so nothing here scrolls.
                Column {
                    id: upgradeColumn

                    spacing: 6
                    width: requestDock.contentWidth

                    Repeater {
                        model: upgradeOptions

                        Item {
                            height: 40
                            width: upgradeColumn.width

                            Row {
                                anchors.centerIn: parent
                                spacing: 8

                                Button {
                                    height: 40
                                    objectName: "upgradeSlotPrevious"
                                    text: "<"
                                    width: 56

                                    onClicked: stepUpgrade(index, -1)
                                }

                                Text {
                                    color: "white"
                                    font.pixelSize: game.fontSizeBody
                                    height: 40
                                    text: modelData.label
                                    verticalAlignment: Text.AlignVCenter
                                    width: 230
                                }

                                Text {
                                    color: upgradeCounts[index] > 0 ? "white" : "#999"
                                    font.pixelSize: game.fontSizeBody
                                    height: 40
                                    horizontalAlignment: Text.AlignHCenter
                                    objectName: "upgradeSlotCount"
                                    text: upgradeCounts[index]
                                    verticalAlignment: Text.AlignVCenter
                                    width: 60
                                }

                                Button {
                                    height: 40
                                    objectName: "upgradeSlotNext"
                                    text: ">"
                                    width: 56

                                    onClicked: stepUpgrade(index, 1)
                                }
                            }
                        }
                    }
                }

                Row {
                    spacing: 12

                    Button {
                        enabled: upgradeRemaining === 0
                        height: 56
                        objectName: "upgradeConfirm"
                        text: qsTr("Confirm upgrade")
                        width: 200

                        onClicked: {
                            game.replyUpgrade(upgradeReplyItems());
                            activeRequest = "";
                        }
                    }

                    Button {
                        height: 56
                        objectName: "upgradeDefault"
                        text: qsTr("Default (HP)")
                        width: 200

                        onClicked: {
                            // The same reply the rows above build, without stepping each row into
                            // place: what the offer allows, on the maximum HP first.
                            game.replyUpgrade(upgradeDefaultItems());
                            activeRequest = "";
                        }
                    }
                }
            }
        }
    }

    // ---- round / game over banners ---------------------------------------
    Item {
        id: banner

        anchors.fill: parent
        visible: false

        Rectangle {
            anchors.fill: parent
            color: "#aa000000"
        }

        Text {
            id: bannerText

            anchors.centerIn: parent
            color: "white"
            font.pixelSize: 64
            text: ""
        }
    }

    Connections {
        function onActionOrderResult(result) {
            // The map is keyed by the order number, "1".."N": key i carries the
            // player taking order i. Object.keys returns those integer-like keys
            // in ascending order.
            const keys = Object.keys(result);
            const names = [];
            for (let i = 0; i < keys.length; ++i)
                names.push(game.screenName(result[keys[i]]));
            // The gap between the names is a word the reader is meant to read, so it is a
            // translated piece of its own rather than punctuation picked here: a language that
            // lists these differently marks the gap differently, and one that would not use a
            // word at all writes its own separator in its place.
            appendMatchLog(qsTr("Action order: %1").arg(names.join(qsTr(" then "))));
        }

        function onActionResult(playerName, action, toPlayer, toPlace) {
            appendMatchLog(actionLine(playerName, action, toPlayer, toPlace));
            // Slash and Kick are the actions that strike another seat: the field draws the lunge,
            // the splash and the red flash of the seat struck out of the one notification the
            // action came in on, rather than each reading the seats at a moment of its own.
            if (action === 3 || action === 4)
                battlefield.strike(playerName, toPlayer);
        }

        function onGameOver(winners) {
            activeRequest = "";
            let names = [];
            for (let i = 0; i < winners.length; ++i)
                names.push(game.screenName(winners[i]));
            bannerText.text = qsTr("Winner(s): ") + names.join(", ");
            banner.visible = true;
        }

        function onGameStart() {
            appendMatchLog(qsTr("Match started"));
        }

        function onRequestAction(currentOrder) {
            actionOptions = game.getActionOptions();
            turnOrder = currentOrder;
            activeRequest = "action";
        }

        function onRequestActionOrder(remainedOrders, maximumOrder, selectionNum) {
            orderOptions = remainedOrders;
            orderMaximum = maximumOrder;
            // One row per selection, every one at pass: a re-pick round after a lost throw offers
            // fewer orders than the round before it, so a value carried over could name an order
            // this round has already given away.
            const slots = [];
            for (let i = 0; i < selectionNum; ++i)
                slots.push(0);
            orderSlots = slots;
            orderNeed = selectionNum;
            activeRequest = "order";
        }

        function onRequestRockPaperScissors(playerNames, strivedOrder) {
            rpsRivals = playerNames;
            rpsOrder = strivedOrder;
            // A request is what unlocks the page: the pick of the throw before it is not the one on
            // screen any more, and the countdown starts over from the request that just arrived.
            throwSent = -1;
            throwOpenedAt = Date.now();
            throwSecondsLeft = requestTimeoutSeconds > 0 ? requestTimeoutSeconds : -1;
            activeRequest = "rps";
        }

        function onRequestUpgrade(remainingTimes) {
            // The counts go in before the items they belong to: a row reads its count the moment it
            // is built, and the list of items is what builds the rows.
            const options = game.getUpgradeOptions();
            const counts = [];
            for (let i = 0; i < options.length; ++i)
                counts.push(0);
            upgradeCounts = counts;
            upgradeOptions = options;
            upgradeNeed = remainingTimes;
            upgradeRemaining = remainingTimes;
            activeRequest = "upgrade";
        }

        function onRequestWithdrawn() {
            // Handing this player over answers the request that is on screen as well, so the
            // overlay has to come down with it -- left up, it would keep asking for a decision
            // that is no longer open. The requests after it are given up as they arrive and never
            // reach the scene at all.
            activeRequest = "";
        }

        function onRoundOver() {
            bannerText.text = qsTr("Round over");
            banner.visible = true;
            bannerTimer.start();
        }

        function onRoundStart() {
            appendMatchLog(qsTr("Round started"));
            // The room has already put every seat back on its place when it says the round
            // started, so the field puts every token home in the same breath rather than walking
            // a whole round of seats across the field.
            battlefield.snapTokens();
        }

        function onRpsResult(results) {
            const parts = [];
            for (let name in results)
                parts.push(qsTr("%1 (%2)").arg(game.screenName(name)).arg(rpsName(results[name])));
            appendMatchLog(qsTr("Rock-paper-scissors: %1").arg(parts.join(", ")));
            // The replies read on the field as well as on the log: the gestures rise over the
            // heads of the seats that gave them, independently of the dock's pages.
            battlefield.showThrows(results);
        }

        function onUpgradeResult(upgrades) {
            const parts = [];
            for (let name in upgrades) {
                const items = [];
                for (let i = 0; i < upgrades[name].length; ++i)
                    items.push(upgradeItemName(upgrades[name][i]));
                parts.push(qsTr("%1 (%2)").arg(game.screenName(name)).arg(items.join(", ")));
            }
            appendMatchLog(qsTr("Upgrades: %1").arg(parts.join(", ")));
        }

        enabled: scene.active
        target: game
    }

    // The throw's countdown. The second on screen is read off the clock the request arrived at
    // rather than counted down tick by tick, so a tick the event loop serves late leaves no stale
    // second behind and the deadline lands on the request's own time. The ticks are shorter than a
    // second so that the deadline is crossed shortly after it is reached, and stop as soon as the
    // request is answered, given up or gone.
    Timer {
        id: throwCountdown

        interval: 200
        repeat: true
        running: activeRequest === "rps" && throwSecondsLeft > 0 && throwSent < 0

        onTriggered: {
            const left = requestTimeoutSeconds - Math.floor((Date.now() - throwOpenedAt) / 1000);
            if (left > 0) {
                throwSecondsLeft = left;
                return;
            }
            giveUpOnTheThrow();
        }
    }

    Timer {
        id: bannerTimer

        interval: 1200
        repeat: false

        onTriggered: banner.visible = false
    }
}
