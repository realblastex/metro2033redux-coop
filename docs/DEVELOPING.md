# Developing

Building the mod, testing it with two copies of the game on one PC, its settings and commands, and what is in which file.

## Build

Visual Studio 2022 (MSVC, x64) and CMake 3.20 or newer.

```
cmake -S . -B build
cmake --build build --config Release
```

The mod is `build\Release\metro_coop.dll`; in the game folder it has to be called `dinput8.dll`. `scripts\package.ps1` builds it and
makes the zip for players.

Self-checks: `cmake --build build --config Release --target lan_test steam_mock steam_test presence_test limbs_test`, then run
`build\Release\lan_test.exe`, `steam_test.exe`, `presence_test.exe` and `limbs_test.exe` there.

## Test with two copies on one PC

1. Make two copies of the game folder (hard links are fine), each with a `metro.exe` without Steam's DRM and with a Steam
   emulator, which keeps the test saves away from the real ones. Never use your real install or your real saves.
2. Set `METRO_HOST_DIR` and `METRO_CLIENT_DIR` to the two folders.
3. Make the save the test starts from, once: start a new game with one copy, play the intro of `l01_hunter`, and enter the
   console command `gamesave coop_start` (or put it into `metro_coop\cmd.txt`, see below).
4. Run the smoke test. It starts both copies, plays, and checks 11 facts from the logs, 15 with `-Death`, 17 with `-Revive`:

   ```
   scripts\smoke_test.ps1 -Steam                              # mod as dinput8.dll, lobby, invite, packets over the stand-in
   scripts\smoke_test.ps1                                     # join by address
   scripts\smoke_test.ps1 -Save <save> -Death                 # a save with a gun: the host shoots at the partner, then the partner dies
   scripts\smoke_test.ps1 -Revive                             # the partner goes down: helped up once, left alone once
   ```

**Epic Games' version**: a third copy of the folder with Epic's `metro.exe` and `EOSSDK-Win64-Shipping.dll` and without `steam_api64.dll`. It reads and writes its saves in
`%USERPROFILE%\Documents\4A Games\Metro 2033\`, so start it with another `USERPROFILE`. A save from Steam's version works there with its CRC-32 (4 bytes, little endian) behind it. With
`-devauth -devhost=localhost:6300 -devcred=x` it does not ask Epic for a login. `METRO_HOST_OPTIONS` and `METRO_CLIENT_OPTIONS`, both beginning with a `+`, hand such options
to `run_test.ps1`, and `-epicusername=<name>` is the player's name.

**GOG's version** has the same `metro.exe` as Epic Games' and keeps its saves in the same way. Which store it is follows from the library beside it: a copy of the folder with `Galaxy64.dll` and without
the other two. GOG's own library would sign the test game in with the account of whoever runs GOG Galaxy on the PC, so the tests have a stand-in with the eleven functions that the game asks for (RVA 0x6C9680).

The scripts use `MetroCoopLauncher.exe`, which starts a second copy next to the first (the game allows one) and loads
`metro_coop.dll` if the mod is not installed as `dinput8.dll`. `run_test.ps1` starts the two copies without checking anything.

Logs are in `<game folder>\metro_coop\`: `metro_coop.log` (the mod) and `engine.log` (the engine). The mod writes a line like
this every 10 seconds: `sN=<body id>/<slot state>/(<position>)` for each player, `ctl=<id>@(<position>)` for the body this game
controls, `p` its parent, `h` its health.

## Settings: `metro_coop\metro_coop.ini`

| key | default | meaning |
|---|---|---|
| `player_name` | empty | your name above your head in the other game and in the list of games on the local network; empty = your name in Steam, Epic Games or GOG |
| `menu_key` | F7 | F1 to F12, not F10 (the game uses it) |
| `discord_status`, `steam_status`, `epic_status` | true | whether Discord, Steam and Epic Games show friends what you play; the same as F7, SETTINGS |
| `check_updates` | true | check GitHub Releases once on startup and show a notice if a newer version exists; notification only, the same as F7, SETTINGS |
| `revive` | false | the host's rule: who is shot goes down and can be helped up; the same as IF ONE DIES in the menu |
| `difficulty`, `survival` | 1, false | what NEW GAME was started with last (1 normal, 2 hardcore, 4 ranger, 5 ranger hardcore; the play style) |
| `raw_mouse` | true | the view turns exactly as far as the mouse moves; false = with the game's smoothing and acceleration; the same as F7, SETTINGS |
| `keep_active` | true | a co-op session goes on while the window is in the background |
| `fps_limit` | 0 | frames per second at most, 0 = no limit |
| `max_players` | 3 | for how many a game is that this one hosts, the host included (2 to 4; nobody has tried 4) |
| `join_address` | empty | the address joined last |
| `engine_bind_port` | 0 | UDP port of the game, 0 = 1000; a second copy on the same PC needs another one |
| `exec_on_start`, `exec_delay_s`, `mode` | empty, 5, empty | tests: commands to run after the start, and what the launcher asks for |

The section `[saves]` keeps difficulty and play style of each co-op save, for the menu and for LAST CHECKPOINT. The game's saves do not hold the difficulty.

## Commands

For tests, in `exec_on_start` or live: write them into a file and rename it to `metro_coop\cmd.txt`. They are separated by `;`.
Whatever does not start with `@` goes to the game's console: `map 2033\l01_hunter`, `gameload <save>`, `gamesave <save>`,
`disconnect`.

| command | what it does |
|---|---|
| `@host` | host the level that is running |
| `@join <ip>[:port]` | join a host |
| `@leave` / `@reload` | end the session / host: load the last checkpoint for both |
| `@lobby [s]` | before a level load: stand still at the start of the level until the partner is in, at most `s` seconds |
| `@own_saves` | before a level load: the level that comes next is a co-op game, with saves and a difficulty of its own |
| `@survival 0\|1` | the play style, also in a running level; the difficulty is the game's `g_game_difficulty <n>` |
| `@nowait` | stop waiting for the partner |
| `@tohost` | go to the other player (F8) |
| `@come [spot]` | the same, unless a seat or a scene holds ours, with the word that we were far behind; `spot`: right where they stand, not a step behind |
| `@steam create`, `join`, `ready`, `invite` | the Steam lobby without the menu; `join` and `invite` take the first friend |
| `@pass_title` | past the intro video and the title screen |
| `@awake` | go on at the title screen although another window has the focus |
| `@ahead <level>` | partner: load this level now, because the host has begun to; the usual join follows once the host is ready |
| `@say <text>` | a line in the chat |
| `@finish_load`, `@unpause_all` | after a level load: "press any key", and end every pause |
| `@wait <s>`, `@wait_log <text> [s]` | wait, or wait until the engine logs a text |
| `@pad <buttons hex> <lx> <ly> <ms> [rx ry lt rt]` | gamepad input: A 1000, B 2000, X 4000, Y 8000, START 10, BACK 20; `rt` 255 fires. `@pad off`: the real one again |
| `@key <code hex> <ms>`, `@mouse <x> <y>` | a key for the co-op menu, and where its mouse points |
| `@hb` | log the state line now |
| `@respawn [slot]` | host: a new body for the partner |
| `@teleport <dx> <dy> <dz>`, `@goto <id>`, `@aim <id> [ms]`, `@use <id>`, `@health <v>` | move, turn, use, hurt our own player |
| `@revive 0\|1`, `@down 0\|1 [s]` | host: the rule for deadly hits; the host's (0) or the partner's player (1) goes down |
| `@enemy <creature id> <id>` | host: the creature hunts that player |
| `@story` | host: log for every zone of the level whether the story hears both players there ([FINDINGS.md](FINDINGS.md) 7.15) |
| `@floor <x> <y> <z>` | log whether a player who is put there stands or falls |
| `@run <owner id> <index>/<blocks> on\|off` | run one action, or switch one trigger, as the log names it: `@run 6C01 16/44 on` |
| `@signal <name>` | send a signal to the level's scripts, for example `gas_off` |
| `@dump [name]`, `@ids <from> <to>`, `@blocks <text>`, `@tracks`, `@inv <id>`, `@links <id>`, `@slotdump` | log entities, script actions, camera tracks, inventories, player slots |
| `@hexdump`, `@poke`, `@setflag`, `@watch`, `@track` | look at and change memory; described at the code in `src/engine.cpp` |

## Layout

| path | what |
|---|---|
| `src/dllmain.cpp` | start, settings, command queue, what brings a session back after a death or a lost host |
| `src/engine.cpp` | engine hooks and commands, with the addresses they rely on |
| `src/display.cpp` | full screen, borderless and window, Alt+Enter, field of view, the mouse; without a session as well |
| `src/limbs.h` | puts the arms of the other player's body where that player's hands are |
| `src/guest.h` | which of the engine's own messages a host takes from a guest |
| `src/steady.h` | gives what the other game sends its place in our time, so that bodies move evenly over an uneven line |
| `src/steam.cpp` | Steam lobbies, invites, and the engine's packets over Steam |
| `src/lan.cpp` | games on the local network (UDP 2033) |
| `src/presence.cpp` | what friends see in Discord and Steam |
| `src/ui.cpp` | the co-op menu, and the game's own menus during a session |
| `src/status.h` | what engine code and menu share |
| `tests/` | self-checks, and the stand-in for Steam (`steam_mock.cpp`) |
| `injector/` | the launcher for tests |
| `scripts/` | package, test runner, smoke test, screenshots |
| `docs/` | findings, guide for players |

A claim goes into the README or into [FINDINGS.md](FINDINGS.md) as verified only after a test run.
