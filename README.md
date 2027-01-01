<p align="center">
  <img src="docs/img/banner.jpg" width="100%" alt="Metro 2033 Redux co-op: the other player in a tunnel, seen over your own rifle">
</p>

<p align="center">
  <b>English</b> &middot; <a href="README.ru.md">Русский</a>
</p>

<p align="center">
  <code>early build</code> <code>2 or 3 players</code> <code>Windows x64</code> <code>Steam, Epic Games and GOG, Next-Gen update</code> <a href="LICENSE"><code>GPL-3.0</code></a>
</p>

<h3 align="center">The story of Metro 2033 Redux, from the prologue to the tower, for two or three players.</h3>

<p align="center">
  4A Games left a network mode inside <code>metro.exe</code>. This mod wakes it up and makes it run the story levels.<br>
  It is one DLL. It changes no game file, and over Steam you don't have to open a port.
</p>

<p align="center">
  <b><a href="https://github.com/realblastex/metro2033redux-coop/releases/latest">Download</a></b> &middot;
  <a href="#install">Install</a> &middot;
  <a href="docs/PLAYING.md">How to play</a> &middot;
  <a href="#known-limits">Known limits</a> &middot;
  <a href="https://github.com/realblastex/metro2033redux-coop/issues">Report a bug</a> &middot;
  <a href="#for-developers">For developers</a>
</p>

> [!NOTE]
> **An early build.** All 27 story levels start for everybody, and a script with test players has played in every one of them. Nobody has
> played the whole story with a friend yet, and three players are new: so far they were three copies of the game on one PC. Expect
> bugs, back up your saves, and report what breaks.

<p align="center">
  <img src="docs/img/scene.jpg" width="100%" alt="Bourbon at the table in Riga, the same scene in both games"><br>
  <sub>One scene, two games: Bourbon's table in Riga, as the host (left) and the partner (right) see it in the same moment.</sub>
</p>

| ![The lobby: what to play, what happens if one dies, both players](docs/img/lobby.jpg) | ![The partner lies on the rails: player 2 is down, hold X to help](docs/img/down.jpg) |
|:---:|:---:|
| The lobby, in the game's own look, on F7 | Down, not dead: the host can switch REVIVE on |

## What works

This page speaks of two players. With three, "both" means all three, and "your partner" any of the others.

**Getting together**

- **Lobby in the game** (F7, or BACK + START on a gamepad): create a Steam lobby, invite one or two friends, choose what to play, start. A
  friend can also join from Steam's friend list. The connection goes through Steam. Without Steam's help there is a list of games on the local
  network, and the host's address. That is the way for the game from Epic Games or GOG, also together with friends who have it on Steam.
- **NEW GAME together**, with play style and difficulty as in the game's own menu. Or go on from your last checkpoint, or begin any level
  that you have reached. The difficulty holds for all of you.
- **Co-op has saves of its own.** Your single-player game stays where it is, and keeps its difficulty.
- **Loading together**: when the story goes on in the next level, both games load it at the same time. They stand still until both are ready, then
  start within about 0.3 s of each other. When one of you pauses, both games stand still.
- **Text chat**: Enter opens it, Enter sends. Only the players in your game see it, and nothing of it is kept.
- **Joining late**: who comes later gets the scene that is running and the world as the host has it, down to the lamps that are switched off.
  Everybody can leave and come back while the others play on.
- **Friends see what you play**, with nothing to set up: Discord and Epic Games show the level and how many players are in. Steam shows
  that only after a right click on your name, under "View game info": its friends list takes such texts from a game's publisher alone.
  F7, SETTINGS switches each of them off.

**One story, all of you in it**

- **Either of you leads.** People speak, enemies wake up, scenes begin and checkpoints are written for whoever gets there first. Whoever is
  more than 60 m behind is brought along. **F8** takes you to your partner at any time.
- **Nobody is left behind.** The way out of a level, lifts and trains wait for both, 20 seconds at most, and tell you so. A way that
  closes behind you closes for each player when that one has come through.
- **The same scenes for both.** Camera moves, voices, music, effects and what happens to the player reach you both.
- **Both can act**: doors, levers, wheels, switches, cases, lockers, shops, barmen and diaries work for either of you. Whoever starts
  something that takes the hands and the view plays that scene; the other one stays free and sees the hands do it. A scene that moves
  both waits until both are there. People speak to whoever looks at them.
- **Loot for both**: what you pick up disappears for you only, and your friend still finds it there. What the story hands out, both get.
  What a player drops exists once, so you can hand things over.
- **Your own things**: guns, rounds, medkits, grenades, money, mask, filters, torch, lighter and night vision goggles are each player's
  own, and stay over deaths, checkpoints and level changes.
- **You see each other**: the name above the head, where the other one looks and aims, what they carry, the hands at work, the mask with its
  cracks, the torch.
- **What only one of you should see or feel** stays with that one: the light and colours of a place, drops on the mask, slow steps on a climb.

**Fights and rides**

- **Enemies go for both of you**, and look the same in both games: where they are, how they aim, take cover, fall and lie. A monster or a
  trap grabs the player it catches, who then has to fight free. Either of you can take an enemy from behind, to kill or to knock out.
- **The dangers of the story are for both of you.** Lightning, ghosts, closing gates, falling rocks and burning places hit whoever is there.
- **You cannot shoot each other**: bullets pass through the other player.
- **Mounted guns** are for either of you. The other one sees who sits there, where the gun points and what it fires. On the trolley, where the
  story puts both of you at the gun, each has their own.
- **Handcar, railcar, trolley, trains and lifts** move in step, with both of you on them. Where the story has one seat for its player, as on the handcar, each of
  you has it in your own game and does not see the other one there.
- **The surroundings react to both**: tin cans, glass, insects, bats, lianas, rope traps, falling floors and webs that want a lighter.

**The game itself, also when you play alone**

- **Borderless**, a window or full screen: F7, SETTINGS switches while the game runs, and Alt+Enter goes to a window and back. The game has no borderless
  mode of its own, and it shrinks a window as big as the screen.
- **Field of view**: 80, 90, 100 or 110 degrees from side to side.
- **Raw mouse**: the view turns exactly as far as you move the mouse, also with one that reports 8000 times a second. It can be switched off.
- **Hotkeys work**: Alt+Tab, the volume keys, the talk key of a voice chat and other programs' hotkeys. The game swallows them.
- Full screen keeps the refresh rate of your screen with vertical sync on, instead of 60 Hz.

## When one of you dies

The host chooses, in the lobby or while you play: **IF ONE DIES**.

| | CHECKPOINT (as in the story) | REVIVE |
|---|---|---|
| A deadly hit | Both go back to the last checkpoint, and play again after about 15 seconds. | That player goes down, but can still look around, shoot and reload. |
| The other player | Reads who it was. | Has 30 seconds to get there, and holds the use key for 4 seconds to help them up. |
| Nobody comes, or a second one goes down | | Both go back to the last checkpoint. |
| Bad air, deep water, pits, scenes of the story | They kill, as always. | They kill, as always. A scene that moves you both gets up whoever lies on the ground. Nobody goes down in the claws of a creature that carries them. |

## The story, level by level

What is different when you don't play it alone. All of this was tried with two copies of the game.

| Chapter | Levels | For two |
|---|---|---|
| Prologue | Prologue, 8 Days Earlier | Either of you turns the wheel, throws the switches and pushes the doors open. Hunter's box has something for both. |
| 1 Let the Journey Begin | Let the Journey Begin, Chase | The armory hands out two kits. You ride the handcar together, and the dream takes you both. |
| 2 Bourbon | Bourbon, Lost Tunnels, Market, Dead City | Both sit at Bourbon's table. Each buys from their own purse, and a prize is for both. In the Dead City each breathes through their own filters. |
| 3 Khan | Khan, Ghosts, Cursed, Armory | Either lighter burns the webs. Either of you sets the bomb at the airlock. |
| 4 War | War, Trolley Combat, Depot, Defense, Outpost, Black Station | On the trolley each of you has a turret. At other mounted guns one shoots and the other one covers. Soldiers hunt both of you. |
| 5 Hope | Hope, Alley, Depository, Archives, Driving to Sparta | Demons and librarians go for whoever comes too close. Falling rocks hit whoever stands under them. |
| 6 D6 | D6, Dungeon, D6 | Two flamethrowers. Either torch keeps the arachnids away. Either of you drives the crane. |
| 7 Tower | Tower | The visions take both, either of you can fire the last shots, and the video of the ending plays for both. |

## Install

Each of you needs Metro 2033 Redux from Steam, Epic Games or GOG (the Next-Gen update, on Windows) and **the same version of the mod**. Back up your saves first.

1. Download the zip from the [latest release](https://github.com/realblastex/metro2033redux-coop/releases/latest).
2. Extract it into the game folder. (In Steam: right-click the game, Manage, Browse local files. In Epic Games: Library, the three dots
   at the game, Manage, the folder at Installation. In GOG Galaxy: right-click the game, Manage installation, Show folder.) `dinput8.dll` has
   to lie next to `metro.exe`. The game loads a file of that name from Windows; ours passes everything on.
3. Start the game as always and press **F7**. With Steam, one of you picks CREATE LOBBY and INVITE FRIENDS, and the others accept. If one of
   you has the game from Epic Games or GOG, one picks LAN / DIRECT IP and HOST A GAME, and the others JOIN A GAME.

**Which store?**

| Store | |
|---|---|
| Steam | Everything works: lobby, invites, no address and no open port needed. |
| Epic Games | Since v0.5.1, over LAN / DIRECT IP, also with friends who have the game on Steam. There are no lobbies and invites. Over the internet the host's address and UDP port 1000 are needed, see [How to play](docs/PLAYING.md). |
| GOG | Since v0.6.0, the same way as with Epic Games: its `metro.exe` is the same file. So far it was tried only with a stand-in for GOG's own library, without a login. |

[How to play](docs/PLAYING.md) has the rest: the lobby, playing without Steam's lobby, saves, settings, and what to do when something breaks.
It is also in the zip.

**Remove the mod**: delete `dinput8.dll` and the folder `metro_coop`, which holds the settings and logs. **Your saves**: co-op writes
its own, on the host's PC, and the partner's game writes none. The single-player saves stay as they are.

<details>
<summary><b>Which game version?</b></summary>
<br>

| | |
|---|---|
| Game | Metro 2033 Redux, Next-Gen update, Windows x64, from Steam (app 286690), Epic Games or GOG |
| `metro.exe` as Steam installs it | SHA-256 `7c35095f27beab83b31914029eca0da07991bba8630ec12ba97eec43ffc60c38` |
| `metro.exe` as Epic Games and GOG install it | SHA-256 `506e96bef28d0f8f64e682ae0a7d64d8c7164e367154fc5ad4c8cc02871b8cf7` |
| the same without Steam's DRM (used by the tests) | SHA-256 `097df1a2be592e652e5f082bb7ecbcf4043d159034f65d2ec6ed34b7efb96f31` |

The mod uses fixed addresses of this build, which are the same in both files. With any other `metro.exe` it says so and stays off. It leaves
Steam's DRM alone: the game starts from Steam as always, and the mod begins once the game is running.

</details>

## Known limits

- Three players, not more: a fourth is turned away. With three and REVIVE only one can be down at a time, and some texts in the game still say
  "partner".
- Lobbies and invites need the game from Steam. With the one from Epic Games or GOG you play over the local network or by address. When two of three
  are in a Steam lobby, the third one joins by address once the level runs (the host needs v0.6.1 for that).
- No slow motion. The other player's night vision goggles, map and lighter are not drawn.
- The test script has played every level for up to 10 minutes and eight of them to their end. Expect scripts in the middle of a level that treat
  the partner badly.
- v0.6.0 and v0.6.1 play together, but not with older versions. The host should have the newer one.

## How it is tested

With two and with three copies of the game on one PC and a stand-in for Steam that follows Steam's documentation. Scripts start the copies, steer
the players and compare the games: who stands where, what everybody does, carries and hears. Two people on two PCs have played it over
Steam twice, 21 minutes the last time, from the prologue to the exhibition: no error, no lost connection. What they saw wrong is fixed since, except for
the other player's head that hung down on one picture: it never happened again here, and the log notes it if it does.

v0.6.0 went through the whole round, all 27 levels included, with two players and with three. The versions of Epic Games and GOG were tried as host and
as guest, in copies of the game; Epic's was started once from its launcher, too. v0.6.1 went through the round with two players, and with three
through what it mends.

**Something went wrong?** Open an [issue](https://github.com/realblastex/metro2033redux-coop/issues/new/choose): the level, who hosted, what
happened, and the logs of all players from the folder `metro_coop`. Look through the logs first: they hold folder names of your PC and your
friends' Steam names.

## For developers

Visual Studio 2022 (MSVC, x64) and CMake 3.20 or newer:

```
cmake -S . -B build
cmake --build build --config Release
```

- [docs/DEVELOPING.md](docs/DEVELOPING.md): self-checks, tests with two copies on one PC, settings, commands, what is in which file.
- [docs/FINDINGS.md](docs/FINDINGS.md): how the multiplayer code in the engine works, with addresses, and what of it is verified.

The repo holds only the source that the build uses and the pictures of this page: no game files, saves, logs or personal data.

## Credits and license

- [MinHook](https://github.com/TsudaKageyu/minhook) by Tsuda Kageyu (BSD-2-Clause).
- [Dear ImGui](https://github.com/ocornut/imgui) by Omar Cornut and contributors (MIT).
- [MetroDeveloper](https://github.com/tsnest/MetroDeveloper): its notes and its `multiplayer_fix` pointed at the engine's leftover multiplayer.

GPL-3.0 or later, see [LICENSE](LICENSE) and [NOTICE](NOTICE): you may use, change and share the mod, and whoever shares a changed version shares its source
under the same terms. Versions up to v0.2.0 stay under the MIT License. Third-party code keeps its own license.

A fan project, not affiliated with 4A Games, Deep Silver, Valve, Epic Games or GOG. You need your own copy of the game. Metro 2033 Redux and its name belong to their owners.
