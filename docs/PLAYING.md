# Playing

## Launcher

`toa_launcher.exe` (next to `toa.exe`) checks the disc image, starts the game and writes `toa.ini`: picture,
display, game and sound settings, keyboard and gamepad controls, and backups of the memory cards and save states.
It needs the Microsoft Edge WebView2 Runtime (part of Windows 11). `toa_launcher.exe --play` starts the game at
once. `toa.exe` alone reads the same `toa.ini`.

It can be used with a gamepad: D-pad or left stick to move, A (cross) to choose, B (circle) to go back, LB and RB (L1 and
R1) to change the page. The gamepad works there while no game runs and the launcher is in front.

While you play, F1 (fn + F1 on most Mac keyboards), or SELECT + START held for a second, opens a panel over the game
to change settings and controls. The game waits while it is open.

F6, or SELECT on its own, during a message or a skit opens the dialogue log: the last 200 lines. The scene waits while
you read.

Without the launcher (Steam Deck and other SteamOS handhelds under Proton, which has no WebView2): add `toa.exe` to
your library and start it. On its first start, when there is no `disc\` folder yet, it sets itself up from your disc
image the way the launcher does: it takes `Tales of the Abyss (USA).iso` or the one USA disc image (`.iso`) in its
folder, else it asks for the file. It copies the 11 files the game starts from into `disc\` and writes the image's
path into `toa.ini` (`[Game] Iso`). `toa.exe --iso <image.iso>` picks the image yourself. For the Japanese disc, start
`toa_jp.exe` the same way.

## Japanese disc (experimental)

Choose a disc image of the Japanese release (SLPS-25586) in the launcher: it starts `toa_jp` in place of `toa`. The
texts and voices are those of your disc. Both discs can share one game folder:

- Saves are separate (`savedata/SLPS-25586/`); a save from one disc does not load on the other.
- 12 of the built-in cheats work, and so do the multipliers. Your own `.pnach` files must be made for this disc (AA5EC3A3).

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
new archive and copy `toa.ini`, `savedata/` and, once you have it, `achievements.json` into the new folder.
Players have it running on the Steam Deck with sound. Our own tests use software rendering only, so please report
what you find.

## macOS

`Tales of the Abyss.app` is the launcher, with the same pages as on Windows; `toa` next to it is the game, which
also starts alone with the same `toa.ini` (`toa_jp` for the Japanese disc). Keep the .app, `toa`, `toa_jp`, `libSDL3.0.dylib` and `libMoltenVK.dylib`
together in one folder: `toa.ini`, `savedata/`, `logs/` and the disc files (`disc/`, extracted by the launcher
from your disc image) are written there. The log of the last run is `logs/last_run.log`.
The renderer is Native (Vulkan) through MoltenVK; Renderer `pcsx2` is Windows-only. Texture upscaling: Off,
xBRZ or Hybrid (a `toa.ini` from a PC with `esrgan` plays as xBRZ). No built-in updater: see README.txt.
Keys and controllers work as on Windows.
The programs are not signed by Apple: before the first start, run the `xattr` command from README.txt once on the
unpacked folder.

## Settings in toa.ini

The second column says where the launcher has it: a tab of the Settings page, or the Controls page. "None": only in
toa.ini, by hand.

| Key | Launcher | Values |
|---|---|---|
| `[Game] SkipIntro` | Game > Skip intro | `0` (default); `1` skips the publisher logos, and the opening movie when a save exists |
| `[Input] FastForwardMode` | Controls > Fast-forward | `hold` (default): fast while the key is down; `toggle`: press once for fast, again for normal speed |
| `[Input] FastForwardKey`, `FastForwardPad` | Controls > Fast-forward | a key (`Backspace` by default, `None` for no key) and one gamepad button, such as `SDL-0/Guide`, or two pressed together (none by default) |
| `[Game] StickZone` | Controls > Stick dead zone | `original` (default); `small`: characters react to a lighter push of the left stick |
| `[Input] MouseCamera` | Controls > Mouse camera on the world map | `0` (default), `1` |
| `[Input] MouseSpeed` | Controls > Mouse speed | `5` to `100`, default `50` |
| `[Input] ButtonIcons` | Game > Button icons | `playstation` (default), `auto` (follows the device pressed last), `xbox`, `keyboard` (the bound keys) |
| `[Audio] Interp`, `[Audio] AdxResample` | none | HD (default): `sinc16` and `sinc`; Original: `gauss` and `off`, the console's own sound sample for sample |
| `[Audio] MusicVolume`, `EffectsVolume`, `VoiceVolume`, `MovieVolume` | Sound > Music, Sound effects, Voices, Movies | `0` to `100` in steps of 5; `100` (default) is the game's own level, `0` turns that sound off. Mute still turns all sound off. Takes effect the next time the game starts; the sliders in the F1 panel work at once |
| `[Display] Renderer` | Graphics > Renderer | `native-vk` (default): the port's own Vulkan renderer, which also draws the in-between frames above 60 fps; `pcsx2`: PCSX2's GS renderer. Without a usable Vulkan device the game starts with PCSX2's GS |
| `[Display] Widescreen` | Screen > Widescreen | `off` (default), `16:10` (Steam Deck), `16:9`, `21:9` (2560x1080), `43:18` (3440x1440), `32:9`: shows more of the world to the sides, menus keep their size (experimental). It sets the picture's shape, so Aspect ratio waits while it is on |
| `[Game] Field60` | Screen > 60 FPS in towns and dungeons | `1` (default): towns, dungeons and the world map run at 60 frames a second, and a place that is too heavy for your PC goes back to 30; `0`: 30, as on the PS2 |
| `[Game] BattleSubs` | Game > Battle subtitles | `1` (default): Mystic Artes and what is said after a won battle; `2`: all battle voices that have a text; `0`: none |
| `[Game] L2Switch` | Game > Quick character switch | `0` (default): off; `1`: L2 + left or right for the previous or next character; `2`: L2 + up, right, down or left for the first to the fourth. You need the Moon Selector |
| `[Game] AutosaveIcon` | Game > Autosave icon | `1` (default); `0` hides the icon, the game still saves by itself |
| `[Game] SoftShake` | none | `1` (default): the camera shakes half as much in battle; `0`: the original shake |
| `[Game] SaveFormat` | none | one file per save in `savedata\` (default) or `card` (keep the memory card file) |

## Texture packs

Settings > Graphics > Import Texture Pack copies a pack in PCSX2's format (a `.zip` or a folder) into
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

## Achievements

The launcher's Achievements page shows the 52 achievements and how far you are. They count on both discs and in every save.
An older save brings what it already holds when you load it. Hidden ones show only as a number until you have met or earned
them. Nothing is earned while a cheat or a multiplier is on. What you have earned is in `achievements.json` next to
`toa.ini`; your saves are not changed. In the game, Library > Extras has the same list in its "Achievements" tab.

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
