# Playing

## Launcher

`toa_launcher.exe` (next to `toa.exe`) checks the disc image, starts the game and writes `toa.ini`: picture,
display, game and sound settings, keyboard and gamepad controls, and backups of the memory cards and save states.
It needs the Microsoft Edge WebView2 Runtime (part of Windows 11). `toa_launcher.exe --play` starts the game at
once. `toa.exe` alone reads the same `toa.ini`.

## Settings in toa.ini

All but the last are also in the launcher's Settings page.

| Key | Launcher | Values |
|---|---|---|
| `[Game] SkipIntro` | Game > Skip intro | `0` (default); `1` skips the publisher logos, and the opening movie when a save exists |
| `[Input] ButtonIcons` | Game > Button icons | `playstation` (default), `auto` (follows the device pressed last), `xbox`, `keyboard` (the bound keys) |
| `[Audio] Interp`, `[Audio] AdxResample` | Sound > Audio quality | HD (default): `sinc16` and `sinc`; Original: `gauss` and `off`, the console's own sound sample for sample |
| `[Display] Renderer` | Display > Renderer | `native-vk` (default): the port's own Vulkan renderer, which also draws the in-between frames above 60 fps; `pcsx2`: PCSX2's GS renderer. Without a usable Vulkan device the game starts with PCSX2's GS |
| `[Game] SaveFormat` | none | one file per save in `savedata\` (default) or `card` (keep the memory card file) |

## Saves

Saves are written next to the game (`savedata\`, or `memcards\` with `SaveFormat = card`). The launcher's Saves page
backs them up.
