# Architecture

A high-level overview of how QMdmm is put together. Assumes you have read the
[README](../README.md).

## Two layers

QMdmm splits cleanly into two libraries plus a few thin executables:

- **`QMdmmCore`** — the game rules engine. Pure logic, no network, no I/O. It
  knows how a game of QMdmm is played, but not how players connect.
- **`QMdmmNetworking`** — the network layer. It knows how players connect and
  exchange JSON packets, but delegates every rule decision to `QMdmmCore`.

The bridge between the two is `LogicRunner`: it owns one `QMdmmCore::Logic` (the
round state machine) and, per connected player, an `Agent` (the player record)
paired with a `ServerConnection` (the socket plumbing), and shuttles requests
and replies between them.

```
QMdmmServer ──► Server ──► LogicRunner ──► QMdmmCore::Logic
  (CLI)         (listens)    │  (one game)      (state machine)
                             │
                   Agent + ServerConnection ◄── Socket ──► Client ──► QMdmmGui / QMdmmBot
                   (one pair per player)      (TCP/local/WS)  (mirrors state)
```

## QMdmmCore

The engine. The important types:

- **`Logic`** — the round state machine. It walks through `BeforeRoundStart →
  RpsForAction → ActionOrder → RpsForActionOrder → Action → Upgrade` (see
  `Logic::State`). Drive it by calling its reply slots (`rpsReply`,
  `actionOrderReply`, `actionReply`, `upgradeReply`); it reacts by emitting
  request signals (`requestRpsForAction`, `requestActionOrder`,
  `requestAction`, `requestUpgrade`) and result signals (`RpsResult`,
  `actionOrderResult`, `actionResult`, `roundOver`, `upgradeResult`,
  `gameOver`).
- **`Room`** — a set of `Player`s plus a `LogicConfiguration` and a
  `SessionConfiguration`. Tracks alive / dead, and answers `isRoundOver()` /
  `isGameOver()`.
- **`Player`** — one player's state: HP, knife, horse, position, upgrade points.
- **`LogicConfiguration`** — the game rules (damage and HP ranges, punish
  rules, the LetMove toggle, …). JSON-serializable.
- **`SessionConfiguration`** — the size and the timing a session runs with: how
  long a request may take, how long a peer may take to sign in, and how many
  players a room seats. JSON-serializable.
- **`Data`** — enums and flags: `RockPaperScissors`, `Action`, `UpgradeItem`,
  `Place`, `AgentState`, `DamageReason`.
- **`Protocol`** — the wire format: `Packet` (`Request` / `Reply` / `Notify`)
  and the `RequestId` / `NotifyId` enums.

`Logic` is transport-agnostic: it only emits signals and accepts slot calls,
which is what makes it unit-testable with no network involved.

## QMdmmNetworking

- **`Server`** — accepts connections and manages game rooms. Holds a
  `ServerConfiguration` (which transports to listen on, the players-per-room
  size, and the request timeout) and a `LogicConfiguration` (the rules for
  every game). Each `signIn` adds a player
  to the recruiting room or, once that room is full, spins up a new
  `LogicRunner` for the next room.
- **`Client`** — the player-facing end. `connectToHost` + sign-in, then it
  exposes request signals and reply slots mirroring `Logic`, and keeps a local
  `Room` mirror of the game state. `replay` fills that mirror from a recorded
  match instead, without a connection.
- **`LogicRunner`** — one complete game. Owns a `Logic` (moved to a dedicated
  worker thread) and, per player, an `Agent` plus a `ServerConnection`.
- **`Agent`** — the server's record of one player: name, screen name,
  `AgentState`.
- **`ServerConnection`** — the wire side of one player: the `Socket`, the
  request timer, the silence deadline that gives up on a peer which stops
  sending anything, and the protocol dispatch. Paired one-to-one with an
  `Agent`.
- **`Socket`** — a thin wrapper over `QTcpSocket` / `QLocalSocket` /
  `QWebSocket` that serializes and deserializes `Packet`s. One class, three
  transports.

### The LogicRunner bridge

`LogicRunnerP` is the glue. It connects `Logic`'s request signals to the
`ServerConnection` request slots (which send a `Request` packet to that player's
client) and the `ServerConnection` reply callbacks back to `Logic`'s reply slots.
Because `Logic` lives on a worker thread while the agents live on the server
thread, these connections are queued.

A full round flows like this:

1. The room fills → `Logic::roundStart()`.
2. `Logic` emits `requestRpsForAction` → every agent asks its client for a
   rock-paper-scissors pick → `rpsResult` decides the acting order.
3. `Logic` emits `requestActionOrder` (a tie-break RPS if needed) → the order
   is fixed.
4. `Logic` emits `requestAction` for each player in order → each acts (buy /
   slash / kick / move / let-move) → `actionResult`.
5. The round ends (`roundOver`) → survivors earn upgrade points →
   `requestUpgrade` → `upgradeResult`.
6. `Logic` checks `Room::isGameOver()`; if someone maxed out all three stats,
   `gameOver`, otherwise the next round starts.

The client never talks to `Logic` directly — only through the packets
`ServerConnection` relays.

### Reconnect

When a player disconnects, the server keeps their seat: the agent stays in the
room with its online / trusted state cleared. A reconnecting client re-signs in
with the same player name; the server finds the offline agent, rebinds its
socket, and replays the notifies the client missed so its mirror converges
(the "precise catch-up" path).

## The executables

- **`QMdmmServer`** — a thin `main()` that reads CLI options into a
  `ServerConfiguration` + `LogicConfiguration`, builds a `Server`, and calls
  `listen()`.
- **`QMdmmGui`** — the QML client. It plays full games: a local game starts a
  `QMdmmServer` process of its own, connects to it over a local socket and fills
  the other seats with `QMdmmBot` processes started against that socket; an
  online game connects to a running `QMdmmServer` over TCP or WebSocket. Its
  File menu also plays a recorded match back, from the seat the record was
  written for, with no connection or a server behind it, at a pace its Playback
  menu stops, steps and speeds up (see `beginReplay`).
- **`QMdmmBot`** — a scripted client. It reuses `Client` and `Agent` like
  `QMdmmGui`, but drives them with a bot strategy (chosen with `-s`:
  `knifePreferred` / `horsePreferred` / `rl`) instead of a human.
  `knifePreferred` and `horsePreferred` play real strategies; `rl` is still a
  placeholder and refuses to start.
- **`QMdmmCtl`** — the operator tool. It asks a running `QMdmmServer` for the
  snapshot its control plane serves and prints it unchanged, so what an
  operator sees is the server's own reading rather than a second one. Its
  `service` command hands a server to the platform's own service manager: on
  Linux `install` writes a systemd user unit for the server beside this program
  and the port it was given, `uninstall` removes it, and the actions that ask
  the manager name that unit to `systemctl --user`; on macOS `install` writes a
  LaunchAgent plist for the same server and port under
  `~/Library/LaunchAgents`, `uninstall` removes it, and the actions that ask
  the manager name that agent to `launchctl`. On Windows `install` writes a
  WinSW configuration beside this program for the same server and port and asks
  a WinSW wrapper sitting there to register the service, `uninstall` asks the
  wrapper to remove it and removes the configuration, `start` and `stop` are the
  wrapper's own verbs, and `enable` and `disable` set the service's start mode
  through `sc`. It starts no server process of its own and takes no part in a
  game; the only files it writes are the descriptions the manager reads.
