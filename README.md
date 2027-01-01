<p align="center">
  <img src="docs/images/banner.svg" width="100%" alt="Tales of the Abyss: Rebirth PC, the PlayStation 2 game recompiled for Windows, Linux and macOS">
</p>

<p align="center">
  <a href="../../releases/latest"><img src="docs/images/download.svg" height="44" alt="Download"></a>
</p>

<p align="center">
  <a href="../../releases/latest"><img src="https://img.shields.io/github/v/release/LostTheCodeInside/tales-of-the-abyss-rebirth-pc?style=for-the-badge&label=Version&labelColor=1c2020&color=70c8c0" alt="Newest version"></a>
  <a href="https://ko-fi.com/lostthecodeinside"><img src="https://img.shields.io/badge/Ko--fi-Support-FF5E5B?style=for-the-badge&logo=kofi&logoColor=white&labelColor=1c2020" alt="Support on Ko-fi"></a>
</p>

<p align="center">
  <a href="#compared-with-the-playstation-2">Features</a> ·
  <a href="#getting-started">Getting started</a> ·
  <a href="#questions">Questions</a> ·
  <a href="docs/PLAYING.md">Playing</a> ·
  <a href="docs/BUILDING.md">Building</a> ·
  <a href="CHANGELOG.md">Changes</a>
</p>

Luke, Tear and the rest of the party, on your PC: *Tales of the Abyss* (PlayStation 2, 2006) as a native 64-bit
program for Windows, Linux and macOS. The game's program is recompiled to C++ ahead of time, so there is no emulator
and no BIOS in between. Story, battles and world are the ones you know. The picture is sharper, places load faster, and
it picked up a few comforts from later Tales games: achievements, autosave, a dialogue log, and a list of the side quests
you can still miss.

> [!IMPORTANT]
> Bring your own disc: you need a disc image of the **USA release (SLUS-21386)** or the
> **Japanese release (SLPS-25586, experimental)**. Nothing from the game is included.

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/launcher-play-dark.png">
    <img src="docs/images/launcher-play-light.png" width="63.4%" alt="The launcher's Play page: the Play button, the main settings at a glance and the disc image check">
  </picture>
  <img src="docs/images/panel-quests.png" width="34.5%" alt="The settings panel in the game, on its Side quests tab: each quest with its town, its part and whether it is about to close">
</p>
<p align="center">
  <sub>The launcher, and the panel that F1 opens in the game. To see it running first: a player shared
  <a href="../../issues/30">videos of the original and of this port</a>.</sub>
</p>

## Compared with the PlayStation 2

| | PlayStation 2 | Rebirth PC |
|:---:|---|---|
| <img src="docs/images/tile-picture.svg" width="36" alt=""><br>**Picture** | 640×448 | Up to 8x that, or matched to your monitor, with HD text and menus and real character shadows |
| <img src="docs/images/tile-widescreen.svg" width="36" alt=""><br>**Widescreen** | 4:3 | 16:10, 16:9, 21:9, 3440×1440 and 32:9, showing more of the world (experimental) |
| <img src="docs/images/tile-upscaling.svg" width="36" alt=""><br>**Textures** | As on the disc | Sharpened with xBRZ, with AI on Windows, or replaced by a texture pack in PCSX2's format |
| <img src="docs/images/tile-framerate.svg" width="36" alt=""><br>**Frame&nbsp;rate** | 60 in battle, 30 in towns, dungeons and on the world map | 60 everywhere; a place that is too heavy for your PC goes back to 30. Up to 240 with in-between frames (experimental) |
| <img src="docs/images/tile-sound.svg" width="36" alt=""><br>**Sound** | SPU2 at 48 kHz | HD audio, and a volume each for music, effects, voices and movies |
| <img src="docs/images/tile-controllers.svg" width="36" alt=""><br>**Controller** | DualShock 2 | Xbox, DualSense, DualShock 4 and more, or the keyboard and mouse, with matching button icons |
| <img src="docs/images/tile-saves.svg" width="36" alt=""><br>**Saves** | 8 MB memory card | One file per save, save states (F5, F9), and your saves from PCSX2 |

## New in the game

<table>
<tr><td align="center" width="130"><img src="docs/images/tile-quests.svg" width="36" alt=""><br><b>Side quests</b></td>
<td>The F1 panel lists 77 of them: what is open, in which town, and what closes soon. On the world map
<img src="docs/images/mark-open.svg" height="18" alt="a gold pin"> is an open quest,
<img src="docs/images/mark-last.svg" height="18" alt="an orange pin"> your last chance, and
<img src="docs/images/mark-story.svg" height="16" alt="a white star"> where the story goes next.</td></tr>
<tr><td align="center"><img src="docs/images/tile-map.svg" width="36" alt=""><br><b>Small map</b></td>
<td>A map in the corner of towns and dungeons shows doors, shops, save points, side quests and the next step of the story.</td></tr>
<tr><td align="center"><img src="docs/images/tile-comfort.svg" width="36" alt=""><br><b>Comfort</b></td>
<td>Dialogue goes on by itself, enemies can leave you alone, and a lost battle can be fought again at once. The first two have a switch in the game's Config.</td></tr>
<tr><td align="center"><img src="docs/images/tile-achievements.svg" width="36" alt=""><br><b>Achievements</b></td>
<td>52 of them, for the story, bosses, battles, the party and collecting. Your old saves count for most of them.</td></tr>
<tr><td align="center"><img src="docs/images/tile-chaos.svg" width="36" alt=""><br><b>Chaos</b></td>
<td>A fifth difficulty above Unknown: enemies have far more health, hit harder and attack more often. On Unknown and Chaos, your allies fight smarter too.</td></tr>
<tr><td align="center"><img src="docs/images/tile-log.svg" width="36" alt=""><br><b>Dialogue log</b></td>
<td>Missed a line? SELECT (or F6) during a message or a skit brings back the last 200, your answers included. The scene waits.</td></tr>
<tr><td align="center"><img src="docs/images/tile-subtitles.svg" width="36" alt=""><br><b>Battle subtitles</b></td>
<td>Mystic Artes and victory talks have words on the screen, and all the other battle voices if you like: English, or romaji on the Japanese disc.</td></tr>
<tr><td align="center"><img src="docs/images/tile-autosave.svg" width="36" alt=""><br><b>Autosave</b></td>
<td>The game saves by itself in new areas and before cutscenes and boss fights, in a slot of its own. Continue on the title menu picks it up.</td></tr>
<tr><td align="center"><img src="docs/images/tile-intro.svg" width="36" alt=""><br><b>Skip</b></td>
<td>Hold Triangle for two seconds to skip a cutscene or a movie. Choices and battles still wait for you. Fast-forward goes on any key or gamepad button, or on two buttons pressed together.</td></tr>
<tr><td align="center"><img src="docs/images/tile-newgame.svg" width="36" alt=""><br><b>New Game+</b></td>
<td>From the title menu, without finishing the game first: 10,000 Grade to spend and every difficulty open.</td></tr>
<tr><td align="center"><img src="docs/images/tile-battle.svg" width="36" alt=""><br><b>In battle</b></td>
<td>A second page of artes on L1, and a character switch on L2: left and right, or one direction per character (once you have the Moon Selector). Both are off until you turn them on.</td></tr>
<tr><td align="center"><img src="docs/images/tile-extras.svg" width="36" alt=""><br><b>Extras</b></td>
<td>In the camp menu's Library: replay the skits and watch the movies you have seen, listen to the music, and check your achievements.</td></tr>
<tr><td align="center"><img src="docs/images/tile-cheats.svg" width="36" alt=""><br><b>Cheats</b></td>
<td>Up to 16x EXP, Gald and arte usage, a built-in list, and your own .pnach files.</td></tr>
</table>

F1, or SELECT + START held for a second, changes picture, sound, controls and game options while you play. The launcher has
those and the rest: texture packs, save backups, achievements and cheats. It works with a gamepad, and besides Light and Dark
it has two themes of its own, The Abyss and Yulia's Score.

<p align="center">
  <img src="docs/images/launcher-achievements-abyss.png" width="49%" alt="The launcher's Achievements page in the theme The Abyss: what you have earned and what comes next">
  <img src="docs/images/launcher-settings-score.png" width="49%" alt="The launcher's Settings page in the theme Yulia's Score, with tabs for Screen, Graphics, Game and Sound">
</p>

## Getting started

1. Download the file for your system from [Releases](../../releases/latest) and unpack it into a folder you can
   write to (on Windows, not Program Files).
2. Run the launcher and choose your disc image.
3. Press **Play**.

In RecompLauncher, choose your USA or Japanese ISO in Easy Setup. Play starts the game directly.
The game uses the same settings and saves when you start it from the same folder on your own.

| System | Download | Launcher | Needs | First start |
|:---:|---|---|---|---|
| <img src="docs/images/tile-windows.svg" width="36" alt=""><br>**Windows**<br>10 or 11 | `...-win.zip` | `toa_launcher.exe` | A Vulkan graphics card and the WebView2 Runtime (part of Windows 11) | If it says "Windows protected your PC", choose **More info → Run anyway**: the programs are not code-signed |
| <img src="docs/images/tile-linux.svg" width="36" alt=""><br>**Linux**<br>x86-64, experimental | `...-linux-x86_64.tar.gz` | `toa_launcher` | glibc 2.35 or newer (Ubuntu 22.04, Debian 12, Fedora 36 or later), Vulkan drivers and WebKitGTK | Install the [packages](docs/PLAYING.md#linux-experimental) it needs |
| <img src="docs/images/tile-macos.svg" width="36" alt=""><br>**macOS**<br>14.4 or later | `...-mac-arm64.zip` | `Tales of the Abyss.app` | Apple Silicon (M1 or later) | It is not notarized: run `xattr -dr com.apple.quarantine <folder>` once in Terminal |

AI textures, PCSX2's GS renderer and updates from the launcher are only on Windows.

> [!NOTE]
> Still in development. If something breaks, please [open an issue](../../issues) and attach `logs/last_run.log`.

## Questions

<details>
<summary><b>Is this an emulator?</b></summary>

No. The game's program was translated to native code ahead of time and runs directly on your PC. For the picture you
can pick the port's own Vulkan renderer or, on Windows, PCSX2's GS renderer.

</details>

<details>
<summary><b>Which disc do I need?</b></summary>

The USA release, SLUS-21386. An undubbed image made from the USA disc works too. You can also use
the Japanese release, SLPS-25586 (experimental). Other releases are not supported.

</details>

<details>
<summary><b>Is my PC fast enough?</b></summary>

As a guide, a GTX 1650 at 3x resolution holds 60 FPS most of the time, even in heavy towns such as Engeve. A place that
is too heavy for your PC goes back to 30 FPS instead of running in slow motion.

</details>

<details>
<summary><b>Does it run on Steam Deck?</b></summary>

Add `toa.exe` to your Steam library and start it under Proton. On its first start it sets itself up from your disc
image without the launcher ([details](docs/PLAYING.md#launcher)).

</details>

<details>
<summary><b>Where are my saves, and can I bring some from PCSX2?</b></summary>

They are next to the game, in `savedata`. Saves > Import PCSX2 saves in the launcher brings yours in and replaces nothing.

</details>

## Building

C++20 and Vulkan, with SDL3 and Dear ImGui. The build recompiles the game from your own disc image, so nothing builds
without it. Visual Studio 2022, CMake and Python 3: [docs/BUILDING.md](docs/BUILDING.md).

## Legal notice

- This is a fan project. It is not made, endorsed or supported by the game's developer or publisher, or anyone who
  holds rights to the game.
- This repository and its releases contain **no game data**: no disc image, no files from the disc, no graphics,
  sound, music or movies. The game's executable holds the game's program translated to native code only; at every
  start it reads the game's data from your disc image. The one exception is the battle subtitles: their text (English for
  the USA disc, romaji for the Japanese disc) was written by listening to the voices and is built into the releases, not
  kept in this repository.
- To play you need your own copy of the USA disc or the Japanese disc. Other releases are not supported.
- The project sells nothing.

## Credits and licence

PS2Recomp, PCSX2's GS renderer, SDL3, raylib and others: [docs/CREDITS.md](docs/CREDITS.md).

[GPL-3.0-or-later](LICENSE). The original game, its data, names and trademarks belong to their owners and are not
covered by this licence. Code adapted from other projects keeps its own notice (`licenses/`).
