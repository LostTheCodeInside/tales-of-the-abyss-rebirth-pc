# Playing

## Launcher

`toa_launcher.exe` (next to `toa.exe`) checks the disc image, starts the game and writes `toa.ini`: picture,
display, game and sound settings, keyboard and gamepad controls, and backups of the memory cards and save states.
It needs the Microsoft Edge WebView2 Runtime (part of Windows 11). `toa_launcher.exe --play` starts the game at
once. `toa.exe` alone reads the same `toa.ini`.

While you play, F1 (fn + F1 on most Mac keyboards), or SELECT + START held for a second, opens a panel over the game
to change settings. The game waits while it is open.

Without the launcher (Steam Deck and other SteamOS handhelds under Proton, which has no WebView2): add `toa.exe` to
your library and start it. On its first start, when there is no `disc\` folder yet, it sets itself up from your disc
image the way the launcher does: it takes `Tales of the Abyss (USA).iso` or the one USA disc image (`.iso`) in its
folder, else it asks for the file. It copies the 11 files the game starts from into `disc\` and writes the image's
path into `toa.ini` (`[Game] Iso`). `toa.exe --iso <image.iso>` picks the image yourself. For the Japanese disc, start
`toa_jp.exe` the same way.

## Japanese disc (Windows and Linux, experimental)

Choose a disc image of the Japanese release (SLPS-25586) in the launcher: it starts `toa_jp` in place of `toa`. The
texts and voices are those of your disc. Both discs can share one game folder:

- Saves are separate (`savedata/SLPS-25586/`); a save from one disc does not load on the other.
- 11 of the built-in cheats work. Your own `.pnach` files must be made for this disc (AA5EC3A3).
- Widescreen has 16:9 only for now.

## Linux (experimental)

`toa_launcher` is the launcher, with the same pages as on Windows; `toa` next to it is the game, which also starts
alone with the same `toa.ini` (`toa_jp` for the Japanese disc).
Keep the whole folder together and writable: `toa.ini`, `savedata/`, `logs/` and the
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

## Ultrawide on the US release

Choose **Settings > Screen > Widescreen > 21:9** for a wider camera with the original vertical framing.
On Windows you can also copy [Play-Abyss.cmd](https://github.com/Slackjaw1431/tales-of-the-abyss-rebirth-pc/blob/main/Play-Abyss.cmd) beside `toa.exe` and double-click it for
one session. Run the normal launcher first to select your disc. The script writes a dated log in `logs`
and leaves your saved display settings alone. From a source checkout, it also accepts `TOA_GAME_DIR`
or finds a local Release build.

The title and camp controls stay centered at their 4:3 size. Some backgrounds extend across the display.
Small interiors can show space outside the walls. The native movie player trims the black rows of recognized
letterboxed clips and fits the picture to the screen. Side bars protect the picture from cropping. The
ending stays in 4:3 to keep the credits visible.

## Settings in toa.ini

All but the last are also in the launcher's Settings page.

| Key | Launcher | Values |
|---|---|---|
| `[Game] SkipIntro` | Game > Skip intro | `0` (default); `1` skips the publisher logos, and the opening movie when a save exists |
| `[Input] ButtonIcons` | Game > Button icons | `playstation` (default), `auto` (follows the device pressed last), `xbox`, `keyboard` (the bound keys) |
| `[Audio] Interp`, `[Audio] AdxResample` | Sound > Audio quality | HD (default): `sinc16` and `sinc`; Original: `gauss` and `off`, the console's own sound sample for sample |
| `[Audio] MusicVolume`, `EffectsVolume`, `VoiceVolume`, `MovieVolume` | Sound > Music, Sound effects, Voices, Movies | `0` to `100` in steps of 5; `100` (default) is the game's own level, `0` turns that sound off. Mute still turns all sound off. Takes effect the next time the game starts |
| `[Display] Renderer` | Display > Renderer | `native-vk` (default): the port's own Vulkan renderer, which also draws the in-between frames above 60 fps; `pcsx2`: PCSX2's GS renderer. Without a usable Vulkan device the game starts with PCSX2's GS |
| `[Display] Widescreen` | Screen > Widescreen | `off` (default), `16:9`, `21:9`, `32:9`: shows more of the world to the sides, menus keep their size (experimental). It sets the picture's shape, so Aspect ratio waits while it is on. Japanese disc: `16:9` only |
| `[Game] SaveFormat` | none | one file per save in `savedata\` (default) or `card` (keep the memory card file) |

## Texture packs

Settings > Textures and text > Import Texture Pack copies a pack in PCSX2's format (a `.zip` or a folder) into
`textures/SLUS-21386/replacements/` next to the game; packs made for PCSX2 can also be copied there by hand. The
Native renderer (Windows, Linux) and Renderer `pcsx2` (Windows) show them; the Native renderer shows a pack at most
at the chosen resolution. HD packs cost GPU time. The macOS launcher has no import yet.

## Saves

Saves are written next to the game (`savedata\`, or a memory card file with `SaveFormat = card`). The launcher's
Saves page backs them up.

Saves from PCSX2 (or a real PS2): Saves > Import PCSX2 saves. Choose File for a memory card (`.ps2`) or a `.psu` save, or
Folder for a PCSX2 folder card or a single save folder. Only saves of the disc you play come in. Nothing you have is
replaced: a save whose number is taken gets a free one, and your saves are backed up first. The game reads 8 MB of
saves, as on a PS2 memory card; what does not fit is listed and left out. Not available with `SaveFormat = card`.

## Updating from 0.4.0 or older on Windows

The launchers of 0.4.0 and older cannot install 0.5.0 or newer themselves. Once, by hand:

1. Close the game and the launcher.
2. Download the new zip and unzip it over your game folder. Let it replace the files.

Your saves, settings and texture packs stay. Later updates work from the launcher again.

## Updating from 0.1.0

The 0.1.0 launcher cannot update itself, so move to a newer version by hand once:

1. Unzip the new version into a new folder.
2. Copy `toa.ini` and `savedata\` from the old folder into the new one.
3. Copy `disc\` as well, or let the new launcher set up the game's files again from your disc image.
4. Keep the old folder until the new version starts and your saves load.

From 0.2.0 on, the launcher on Windows checks for new versions and installs them itself (Tools > Updates).
Only the step from 0.4.0 or older is done by hand, see above. On Linux and macOS, download the new archive and move your
files the same way.
