# QMdmm

A networked, turn-based battle game built with Qt 6 / C++20. It recreates a
schoolyard game that was popular during recess — a light strategy brawler where
you buy gear, pick fights, and level up to win.

> Nine years in the making: the engine is largely done, the frontend steering
> wheel is still on the drawing board.

## The game

QMdmm is a multiplayer, turn-based brawler. Players act in turns each round;
slaying an opponent earns upgrade points, and the first player to max out
everything wins.

Each player has:

- **HP** — reset to the player's max HP at the start of every round.
- **Knife** and **horse** — weapons that must be bought before attacking.
- **Position** — players move between places on the map.
- **Upgrade points** — earned by slaying opponents, spent on upgrades.

There are three upgradable stats: **knife damage**, **horse damage**, and
**max HP**. The first player to fully upgrade all three wins the game.

### Actions

| Action | Effect |
|---|---|
| `DoNothing` | Pass the turn. |
| `BuyKnife` | Buy a knife (required before `Slash`). |
| `BuyHorse` | Buy a horse (required before `Kick`). |
| `Slash` | Knife attack on a player standing in the same place. |
| `Kick` | Horse attack on a player standing in the same place. |
| `Move` | Move to an adjacent place. |
| `LetMove` | Pull an adjacent player toward you, or push a player sharing your place away. |

Both `Slash` and `Kick` are melee attacks that require the target to stand in
the same place; `Kick` cannot be used in the `Village` place. `LetMove` is
config-gated (`enableLetMove`).

### Round flow

1. **Rock-paper-scissors** decides the acting order.
2. Players act in turn — buy, attack, move, pull.
3. A round ends when at most one player is left standing; survivors gain
   upgrade points and the next round begins.

## Project status

| Module | Purpose | Status |
|---|---|---|
| `QMdmmCore` | Game rules engine (players / rooms / round state machine / config) | Usable, tested |
| `QMdmmNetworking` | Network layer (server / client / signaling) | Main flow + reconnect work; spectate / lobby missing |
| `QMdmmServer` | Standalone server program | Runs; full CLI configuration |
| `QMdmmGui` | Graphical client (QML) | Playable: a local game (a spawned `QMdmmServer` process + `QMdmmBot` processes) or an online one; a recorded match can be opened and watched |
| `QMdmmBot` | Scripted client that plays automatically via a bot strategy | Runs; `knifePreferred` / `horsePreferred` implemented, `rl` not implemented (exits at startup) |
| `QMdmmCtl` | Operator tool (asks a running server for its status) | Runs; `status` implemented; `service` writes and removes a systemd user unit on Linux and a LaunchAgent plist on macOS, handing each to `systemctl --user` or `launchctl` to start, stop, enable or disable it; on Windows it writes a WinSW configuration and hands it to a WinSW wrapper that registers the service, with enable and disable setting the start mode through sc |

In other words: the GUI plays full games now. A local game starts a `QMdmmServer`
process of its own and joins it over a local socket, and fills the other seats by
starting `QMdmmBot` processes pointed at that socket; an online game connects to
a running `QMdmmServer` over TCP or WebSocket. A game it played is also kept as a
record, one file per player's view, and the GUI's File menu opens one of them
again without a server.

## Documentation

- [Rules](doc/rules.md) — how a game is played: the places, the actions, what a
  slash costs, how a round runs, and what wins.
- [Architecture](doc/architecture.md) — how the modules fit together, and how
  a round actually runs.
- [Concepts](doc/concepts.md) — what each library is for, how the two meet, and
  where the programs sit on top of them.
- [Wire protocol](doc/protocol.md) — the frames a server and a client exchange,
  and every id a packet can carry with the payload that goes with it.
- [Getting Started](doc/getting-started.md) — build, run, and play a headless
  game end-to-end.
- [Command-line programs](doc/command-line.md) — every option `QMdmmBot`,
  `QMdmmCtl` and `QMdmmServer` accept.
- [API reference](https://qmdmm.github.io/qmdmm-docs/) — Doxygen for the
  `QMdmmCore` and `QMdmmNetworking` public classes.

## Building

Requirements:

- CMake ≥ 3.19
- Qt ≥ 6.8 (Core / Network / WebSockets / Gui / Qml / Quick / Widgets / QuickWidgets)
- A C++20 compiler

```sh
cd ../
mkdir build-QMdmm-Release
cd build-QMdmm-Release
cmake \
   -DCMAKE_PREFIX_PATH=/path/to/Qt \
   -GNinja \
   -DCMAKE_BUILD_TYPE=Release \
   ../QMdmm
cmake --build . --parallel --
```

Add `-DBUILD_TESTING=ON` to enable tests. Binaries land in `../build-QMdmm-Release/build/bin/`.

On macOS, installing has two shapes: a plain `<prefix>/bin/` layout by default,
and a self-contained `QMdmm6.app` bundle with `-DQMDMM_MACOS_APP_BUNDLE=ON` —
the shape the disk image is packed from. Neither is signed with a Developer ID
certificate or notarized. [Getting Started](doc/getting-started.md) covers both
shapes and the image.

## Running

Start the server first (TCP on port 6366 and WebSocket on port 6367 by
default):

```sh
../build-QMdmm-Release/build/bin/QMdmmServer6
```

The server accepts a full set of command-line options (room size, damage
values, timeouts, transport toggles, ...). Run `--help` to see the table;
`-d, --show-current-configuration` prints the configuration the server actually
resolved as JSON, and `-c` / `-C` store it. During v0 the placement of
configuration keys may still change.

Then start a client:

```sh
../build-QMdmm-Release/build/bin/QMdmm6
```

## Testing

Enable `BUILD_TESTING` at configure time, then:

```sh
cd ../build-QMdmm-Release
ctest --test-dir . --output-on-failure
```

The inbound packet decoder has a libFuzzer harness of its own
(`QMdmmCore/fuzz/fuzz_packet.cpp`), which is deliberately not one of those cases:
a fuzz run is a budget spent generating input, not a case that passes or fails.
It needs a clang whose `-fsanitize=fuzzer` links -- Apple's clang, as shipped
with the current Xcode, does not provide the runtime, so on macOS the Homebrew
one is the way in:

```sh
cd ../build-QMdmm-Release
cmake ../QMdmm -DCMAKE_BUILD_TYPE=Debug \
    -DQMDMM_BUILD_FUZZ_TARGET=ON \
    -DCMAKE_CXX_COMPILER=/opt/homebrew/opt/llvm/bin/clang++
cmake --build . --target QMdmm_fuzz_packet
./build/bin/QMdmm_fuzz_packet -max_total_time=60 ../QMdmm/QMdmmCore/fuzz/corpus
```

The directory named last is the seed set, and it is also the regression set: CI
starts every run from it.

## Network protocol

The wire protocol is JSON-based. Packets come in three kinds
(`Protocol::PacketType`):

- **Request** — the server (`Logic`) asks an agent to make a decision:
  `RockPaperScissors`, `ActionOrder`, `Action`, `Upgrade`.
- **Reply** — the agent's answer to a request.
- **Notify** — a one-way message. Four masks split notifications by direction:

| Mask | Direction | Examples |
|---|---|---|
| `NotifyFromServerMask` | server → client | `Pong`, `Version` |
| `NotifyFromAgentMask` | broadcast game state | `PlayerAdded`, `GameStart`, `RoundStart`, `Action`, `RoundOver`, `GameOver`, `Spoken` |
| `NotifyToServerMask` | client → server | `PingServer`, `SignIn`, `Observe` |
| `NotifyToAgentMask` | client → a specific agent | `Speak`, `StateChange` |

Transports: TCP (default port 6366), local sockets, and WebSocket (default
port 6367). The [wire protocol](doc/protocol.md) page carries the contract
behind this summary: the frame, the payload of every id, and the handshake.

## Directory layout

```
QMdmmCore/       Game rules engine
QMdmmNetworking/ Network layer (server / client / protocol transport)
QMdmmServer/     Standalone server program
QMdmmGui/        Graphical client (QML)
QMdmmBot/        Scripted client that plays automatically (bot strategies)
QMdmmCtl/        Operator tool: prints a running server's status, hands a server to the platform's service manager
doc/             Documentation: Doxygen config + guides
3rdparty/        Third-party dependencies
cmake/           CMake helper modules
```

## License

[AGPL-3.0-or-later](LICENSE)
