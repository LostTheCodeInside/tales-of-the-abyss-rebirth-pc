# Playing

## Launcher

`toa_launcher.exe` (next to `toa.exe`) checks the disc image, starts the game and writes `toa.ini`: picture,
display, game and sound settings, keyboard and gamepad controls, and backups of the memory cards and save states.
It needs the Microsoft Edge WebView2 Runtime (part of Windows 11). `toa_launcher.exe --play` starts the game at
once. `toa.exe` alone reads the same `toa.ini`.

Without the launcher (Steam Deck and other SteamOS handhelds under Proton, which has no WebView2): add `toa.exe` to
your library and start it. On its first start, when there is no `disc\` folder yet, it sets itself up from your disc
image the way the launcher does: it takes `Tales of the Abyss (USA).iso` or the one USA disc image (`.iso`) in its
folder, else it asks for the file. It copies the 11 files the game starts from into `disc\` and writes the image's
path into `toa.ini` (`[Game] Iso`). `toa.exe --iso <image.iso>` picks the image yourself.

## Linux (experimental)

`toa_launcher` is the launcher, with the same pages as on Windows; `toa` next to it is the game, which also starts
alone with the same `toa.ini`. Keep the whole folder together and writable: `toa.ini`, `savedata/`, `logs/` and the
disc files (`disc/`, copied by the launcher from your disc image) are written there. The log of the last run is
`logs/last_run.log`. `toa_launcher --play` starts the game at once; Tools > Desktop shortcuts makes `.desktop`
files for that and for the launcher (GNOME may ask you to "Allow Launching" one the first time).

No WebKitGTK (SteamOS, for example): run `./toa` instead. On its first start it sets itself up from the disc image
(`.iso`) in its folder, as on Windows; with none there it says where to put it (or start `./toa --iso <image.iso>`).

It needs an x86-64 Linux with glibc 2.35 or newer, a Vulkan driver and these packages:

| | Packages |
|---|---|
| Ubuntu, Debian | `libwebkit2gtk-4.1-0 libopengl0 libglx0 libglu1-mesa libx11-6 libvulkan1`, and `mesa-vulkan-drivers` (AMD, Intel) or your NVIDIA driver |
| Fedora | `webkit2gtk4.1 libglvnd-opengl libglvnd-glx mesa-libGLU libX11 vulkan-loader`, and `mesa-vulkan-drivers` or your NVIDIA driver |
| Arch | `webkit2gtk-4.1 libglvnd glu libx11 vulkan-icd-loader`, and `vulkan-radeon`, `vulkan-intel` or `nvidia-utils` |

The game window is an X11 window; on Wayland it runs through XWayland. The renderer is Native (Vulkan); Renderer
`pcsx2` and AI texture upscaling are Windows-only (xBRZ and Hybrid work). There is no built-in updater: download the
new archive and copy `toa.ini` and `savedata/` into the new folder.
So far Linux has been tested only in software rendering, not yet on Linux graphics cards or with sound: please
report what you find.

## macOS

`Tales of the Abyss.app` is the launcher, with the same pages as on Windows; `toa` next to it is the game, which
also starts alone with the same `toa.ini`. Keep the .app, `toa`, `libSDL3.0.dylib` and `libMoltenVK.dylib`
together in one folder: `toa.ini`, `savedata/`, `logs/` and the disc files (`disc/`, extracted by the launcher
from your disc image) are written there. The log of the last run is `logs/last_run.log`.
The renderer is Native (Vulkan) through MoltenVK; Renderer `pcsx2` is Windows-only. Texture upscaling: Off,
xBRZ or Hybrid (a `toa.ini` from a PC with `esrgan` plays as xBRZ). No built-in updater: see README.txt.
Keys and controllers work as on Windows.
The programs are not signed by Apple: before the first start, run the `xattr` command from README.txt once on the
unpacked folder.

## Settings in toa.ini

All but the last are also in the launcher's Settings page.

| Key | Launcher | Values |
|---|---|---|
| `[Game] SkipIntro` | Game > Skip intro | `0` (default); `1` skips the publisher logos, and the opening movie when a save exists |
| `[Input] ButtonIcons` | Game > Button icons | `playstation` (default), `auto` (follows the device pressed last), `xbox`, `keyboard` (the bound keys) |
| `[Audio] Interp`, `[Audio] AdxResample` | Sound > Audio quality | HD (default): `sinc16` and `sinc`; Original: `gauss` and `off`, the console's own sound sample for sample |
| `[Display] Renderer` | Display > Renderer | `native-vk` (default): the port's own Vulkan renderer, which also draws the in-between frames above 60 fps; `pcsx2`: PCSX2's GS renderer. Without a usable Vulkan device the game starts with PCSX2's GS |
| `[Game] SaveFormat` | none | one file per save in `savedata\` (default) or `card` (keep the memory card file) |

## Texture packs

Settings > Textures and text > Import Texture Pack copies a pack in PCSX2's format (a `.zip` or a folder) into
`textures/SLUS-21386/replacements/` next to the game; packs made for PCSX2 can also be copied there by hand. The
Native renderer (Windows, Linux) and Renderer `pcsx2` (Windows) show them; the Native renderer shows a pack at most
at the chosen resolution. HD packs cost GPU time. The macOS launcher has no import yet.

## Saves

Saves are written next to the game (`savedata\`, or a memory card file with `SaveFormat = card`). The launcher's
Saves page backs them up.

## Updating from 0.1.0

The 0.1.0 launcher cannot update itself, so move to a newer version by hand once:

1. Unzip the new version into a new folder.
2. Copy `toa.ini` and `savedata\` from the old folder into the new one.
3. Copy `disc\` as well, or let the new launcher set up the game's files again from your disc image.
4. Keep the old folder until the new version starts and your saves load.

From 0.2.0 on, the launcher on Windows checks for new versions and installs them itself (Tools > Updates). On Linux
and macOS, download the new archive and move your files the same way.
