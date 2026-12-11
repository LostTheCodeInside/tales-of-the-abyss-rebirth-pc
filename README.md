<p align="center">
  <img src="docs/images/banner.svg" width="100%" alt="Tales of the Abyss: Rebirth PC, the PlayStation 2 game recompiled for Windows, Linux and macOS">
</p>

<p align="center">
  <a href="../../releases/latest"><img src="docs/images/download.svg" height="40" alt="Download"></a>
</p>

<p align="center">
  <a href="#getting-started">Getting started</a> ·
  <a href="docs/PLAYING.md">Playing</a> ·
  <a href="docs/BUILDING.md">Building</a> ·
  <a href="CHANGELOG.md">Changes</a>
</p>

*Tales of the Abyss* (PlayStation 2, 2006) as a native 64-bit program for Windows, Linux and macOS. The game's program is recompiled to
C++ ahead of time and runs on native code in place of the console's hardware: no emulator, no BIOS.

> [!IMPORTANT]
> Bring your own disc: you need a disc image of the **USA release (SLUS-21386)**. Nothing from the game is included.

<p align="center">
  <img src="docs/images/launcher-play.png" width="49%" alt="The launcher's Play page: disc image check and the Play button">
  <img src="docs/images/launcher-settings.png" width="49%" alt="The launcher's Settings page: resolution, frame rate and aspect ratio">
</p>

## Features

| | In this port |
|:---:|---|
| <img src="docs/images/tile-picture.svg" width="36" alt=""><br>**Picture** | 1x to 8x internal resolution, or matched to your monitor; 4:3, 16:9 or fill the window; the port's own Vulkan renderer, or PCSX2's GS renderer<br><sub>PlayStation 2: 640×448, 4:3</sub> |
| <img src="docs/images/tile-framerate.svg" width="36" alt=""><br>**Frame&nbsp;rate** | 60 fps; up to 120 or 144 fps on a fast monitor, with in-between frames (experimental)<br><sub>PlayStation 2: 60 fps in the field, less in busy towns</sub> |
| <img src="docs/images/tile-sound.svg" width="36" alt=""><br>**Sound** | HD audio for voices and music<br><sub>PlayStation 2: SPU2 at 48 kHz</sub> |
| <img src="docs/images/tile-controllers.svg" width="36" alt=""><br>**Controllers** | Xbox, DualSense, DualShock 4 and more, or the keyboard; button prompts in PlayStation, Xbox or keyboard style<br><sub>PlayStation 2: DualShock 2</sub> |
| <img src="docs/images/tile-saves.svg" width="36" alt=""><br>**Saves** | One file per save, next to the game; quick save states<br><sub>PlayStation 2: 8 MB memory card</sub> |
| <img src="docs/images/tile-launcher.svg" width="36" alt=""><br>**Launcher** | Disc check and first-start copy of the game's files, picture, sound and control settings, save backups, patch notes, cheats (a built-in list and your own .pnach files) |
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
> This is an early version: busy places such as towns can slow down on slower CPUs. Please report anything that
> breaks. Settings and keys: [docs/PLAYING.md](docs/PLAYING.md).

## Building

The build recompiles the game from your own disc image, so nothing builds without it. Visual Studio 2022, CMake and
Python 3: [docs/BUILDING.md](docs/BUILDING.md).

## Legal notice

- This is a fan project. It is not made, endorsed or supported by the game's developer or publisher, or anyone who
  holds rights to the game.
- This repository and its releases contain **no game data**: no disc image, no files from the disc, no graphics,
  sound, music or movies. The game's executable holds the game's program translated to native code only; at every
  start it reads the game's data from your disc image.
- To play you need your own copy of the USA disc. Other regions are not supported.
- The project sells nothing.

## Credits and licence

PS2Recomp, PCSX2's GS renderer, SDL3, raylib and others: [docs/CREDITS.md](docs/CREDITS.md).

[GPL-3.0-or-later](LICENSE). The original game, its data, names and trademarks belong to their owners and are not
covered by this licence. Code adapted from other projects keeps its own notice (`licenses/`).
