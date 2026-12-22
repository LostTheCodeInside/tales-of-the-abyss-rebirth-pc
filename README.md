<p align="center">
  <img src="docs/images/banner.svg" width="100%" alt="Tales of the Abyss: Rebirth PC, the PlayStation 2 game recompiled for Windows, Linux and macOS">
</p>

<p align="center">
  <a href="../../releases/latest"><img src="docs/images/download.svg" height="40" alt="Download"></a>
</p>

<p align="center">
  <a href="https://ko-fi.com/lostthecodeinside"><img src="https://img.shields.io/badge/Ko--fi-Support-FF5E5B?style=for-the-badge&logo=kofi&logoColor=white" alt="Support on Ko-fi"></a>
</p>

<p align="center">
  <a href="#getting-started">Getting started</a> ·
  <a href="#questions">Questions</a> ·
  <a href="docs/PLAYING.md">Playing</a> ·
  <a href="docs/ULTRAWIDE.md">Ultrawide</a> ·
  <a href="docs/BUILDING.md">Building</a> ·
  <a href="CHANGELOG.md">Changes</a>
</p>

Luke, Tear and the rest of the party, on your PC: *Tales of the Abyss* (PlayStation 2, 2006) as a native 64-bit
program for Windows, Linux and macOS. Same story, same battles, same world, now sharper, smoother and quicker to
load. The game's program is recompiled to C++ ahead of time, so there is no emulator and no BIOS in between.

> [!IMPORTANT]
> Bring your own disc: you need a disc image of the **USA release (SLUS-21386)** or, on Windows and Linux, the
> **Japanese release (SLPS-25586, experimental)**. Nothing from the game is included.

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/launcher-play-dark.png">
    <img src="docs/images/launcher-play-light.png" width="49%" alt="The launcher's Play page: the Play button, the main settings at a glance and the disc image check">
  </picture>
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/launcher-settings-dark.png">
    <img src="docs/images/launcher-settings-light.png" width="49%" alt="The launcher's Settings page: internal resolution, sharp scaling, texture upscaling and sharp text">
  </picture>
</p>
<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/launcher-controls-dark.png">
    <img src="docs/images/launcher-controls-light.png" width="49%" alt="The launcher's Controls page: a gamepad map and the keyboard and gamepad bindings">
  </picture>
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/launcher-cheats-dark.png">
    <img src="docs/images/launcher-cheats-light.png" width="49%" alt="The launcher's Cheats page: the built-in cheat list with switches">
  </picture>
</p>

## What's new in 0.5.0

- **Japanese disc:** play your own SLPS-25586 disc image, with its own saves (experimental, Windows and Linux).
- **Widescreen:** see more of the world on 16:9, 21:9 and 32:9 screens (experimental).
- **In-game settings:** press F1, or hold SELECT + START for a second.
- **Smoother above 60 fps:** evenly spaced frames on Windows and Linux.

Everything else is in the [changelog](CHANGELOG.md).

## Features

### How it looks

| | |
|:---:|---|
| <img src="docs/images/tile-picture.svg" width="36" alt=""><br>**Picture** | 1x to 8x internal resolution, or matched to your monitor; 4:3, 16:9 or fill the window; the port's own Vulkan renderer, or PCSX2's GS renderer (Windows)<br><sub>PlayStation 2: 640×448, 4:3</sub> |
| <img src="docs/images/tile-widescreen.svg" width="36" alt=""><br>**Widescreen** | Shows more of the world at 16:9, 21:9 or 32:9, with menus at their normal size (experimental; Japanese disc: 16:9 only)<br><sub>PlayStation 2: 4:3</sub> |
| <img src="docs/images/tile-upscaling.svg" width="36" alt=""><br>**Upscaling** | Makes the game look sharper than it did on a PS2: texture upscaling (xBRZ, Hybrid, or AI on Windows), and texture packs in PCSX2's format (Windows and Linux)<br><sub>PlayStation 2: original textures</sub> |

### How it plays

| | |
|:---:|---|
| <img src="docs/images/tile-framerate.svg" width="36" alt=""><br>**Frame&nbsp;rate** | 60 fps; up to 240 fps on a fast monitor, with in-between frames (experimental)<br><sub>PlayStation 2: 30 fps in towns, dungeons and on the world map, 60 fps in battle</sub> |
| <img src="docs/images/tile-sound.svg" width="36" alt=""><br>**Sound** | HD audio for voices and music<br><sub>PlayStation 2: SPU2 at 48 kHz</sub> |
| <img src="docs/images/tile-controllers.svg" width="36" alt=""><br>**Controllers** | Xbox, DualSense, DualShock 4 and more, or the keyboard; button prompts in PlayStation, Xbox or keyboard style<br><sub>PlayStation 2: DualShock 2</sub> |

### Around the game

| | |
|:---:|---|
| <img src="docs/images/tile-saves.svg" width="36" alt=""><br>**Saves** | One file per save, next to the game; quick save states<br><sub>PlayStation 2: 8 MB memory card</sub> |
| <img src="docs/images/tile-launcher.svg" width="36" alt=""><br>**Launcher** | Disc check and first-start copy of the game's files, picture, sound and control settings, save backups, patch notes, cheats (a built-in list and your own .pnach files) |
| <img src="docs/images/tile-settings.svg" width="36" alt=""><br>**In-game settings** | Press F1, or hold SELECT + START for a second, to change settings without leaving the game |
| <img src="docs/images/tile-intro.svg" width="36" alt=""><br>**Intro** | Skip the publisher logos and the opening movie |

## Getting started

1. Download the file for your system from [Releases](../../releases/latest) and unpack it into a folder you can
   write to (on Windows, not Program Files).
2. Run the launcher and choose your disc image.
3. Press **Play**.

| System | File, launcher and what it needs |
|---|---|
| Windows | `TalesOfTheAbyss-<version>-win.zip`, `toa_launcher.exe`. Windows 10/11 64-bit, a Vulkan graphics card, the Microsoft Edge WebView2 Runtime (part of Windows 11). "Windows protected your PC": choose **More info → Run anyway** (the programs are not code-signed) |
| Linux (experimental) | `TalesOfTheAbyss-<version>-linux-x86_64.tar.gz`, `toa_launcher`. x86-64 with glibc 2.35 or newer (Ubuntu 22.04, Debian 12, Fedora 36 or later), X11 or Wayland (through XWayland), Vulkan drivers and WebKitGTK ([packages](docs/PLAYING.md#linux-experimental)). Not yet tested on Linux hardware |
| macOS | `TalesOfTheAbyss-<version>-mac-arm64.zip`, `Tales of the Abyss.app`. Apple Silicon (M1 or later), macOS 14.4 or later. Not notarized: unpack the zip (Safari may already have done this), move the folder where you want it, run once in Terminal `xattr -dr com.apple.quarantine <folder>`, then open `Tales of the Abyss.app` |

> [!NOTE]
> This is still an early version: busy places such as towns can slow down on slower CPUs. If something breaks,
> please [open an issue](../../issues). Settings and keys: [docs/PLAYING.md](docs/PLAYING.md).

## Questions

**Is this an emulator?**  
No. The game's program was translated to native code ahead of time and runs directly on your PC. For the picture you
can pick the port's own Vulkan renderer or, on Windows, PCSX2's GS renderer.

**Which disc do I need?**  
The USA release, SLUS-21386. An undubbed image made from the USA disc works too. On Windows and Linux you can also use
the Japanese release, SLPS-25586 (experimental). Other releases are not supported.

**Does it run on Steam Deck?**  
Add `toa.exe` to your Steam library and start it under Proton. On its first start it sets itself up from your disc
image without the launcher ([details](docs/PLAYING.md#launcher)).

**Where are my saves?**  
Next to the game, in `savedata`. The launcher's Saves page backs them up.

## Building

The build recompiles the game from your own disc image, so nothing builds without it. Visual Studio 2022, CMake and
Python 3: [docs/BUILDING.md](docs/BUILDING.md).

## Legal notice

- This is a fan project. It is not made, endorsed or supported by the game's developer or publisher, or anyone who
  holds rights to the game.
- This repository and its releases contain **no game data**: no disc image, no files from the disc, no graphics,
  sound, music or movies. The game's executable holds the game's program translated to native code only; at every
  start it reads the game's data from your disc image. The one exception is the battle subtitles: their English text was
  written by listening to the voices and is built into the releases, not kept in this repository.
- To play you need your own copy of the USA disc or, on Windows and Linux, the Japanese disc. Other releases are not
  supported.
- The project sells nothing.

## Credits and licence

PS2Recomp, PCSX2's GS renderer, SDL3, raylib and others: [docs/CREDITS.md](docs/CREDITS.md).

[GPL-3.0-or-later](LICENSE). The original game, its data, names and trademarks belong to their owners and are not
covered by this licence. Code adapted from other projects keeps its own notice (`licenses/`).
