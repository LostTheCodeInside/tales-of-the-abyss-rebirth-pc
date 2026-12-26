# toa_launcher

`toa_launcher.exe` is the window players start: it checks the disc, starts `toa.exe`, and edits `toa.ini`
(settings and controls) and the saves. Windows only (Win32 + WebView2); it builds with MSVC or cross-builds with
clang-cl on Linux.

## Layout

| File | What |
|---|---|
| `launcher.cpp` | Window, WebView2, the page's commands, the game process (output to `logs\last_run.log`), dialogs, shortcuts |
| `page_watch.h` | When the page or its browser stops answering: load it again, start a new browser, or ask the player |
| `config.cpp` | `toa.ini`: allowlist of sections, keys and values; line-preserving, atomic write |
| `saves.cpp` | Backup sets with `manifest.sha256`; restore checks the whole set first and backs up the current saves |
| `memcard.cpp`, `disc.cpp` | Saves on `Mcd00N.ps2` (titles from icon.sys); the disc serial from SYSTEM.CNF |
| `achievements_json.h` | The Achievements page: the list built into the game (`src/achievements_table.h`) next to `achievements.json` in the data folder; read only, hidden ones only as a number |
| `com.h`, `json.h`, `util.cpp` | COM callbacks (no WRL), JSON, text and file helpers, SHA-256 (CNG) |
| `ui/` | The page (HTML, CSS, JavaScript; no framework, offline, CSP `default-src 'self'`), copied as `launcher-ui\` |

Stack: C++20, Win32, WebView2 SDK 1.0.2849.39 (static loader, pinned in `cmake/deps.cmake`), Material 3.

## Status

Done and tested on Windows 11 (`launcher-shots`, local; WebView2's CapturePreview and DevTools
protocol, no mouse):

- **Play**:
  - Disc image check (serial SLUS-21386 and the extracted `disc\SLUS_213.86`); another image from a dialog or
    dropped on the window.
  - Play, or resume from a save state (`PS2X_STATE_LOAD_AT`); Stop with confirmation.
  - The run's output in the page and in `logs\`.
  - Desktop shortcuts; `--play` starts the game without the window and shows it only if the game fails.
- **Settings**: scale (or Auto, from the monitor), frame rate (60 or Auto, from the monitor), aspect ratio, FXAA, anisotropy, vsync, borderless full screen, FPS counter, renderer, save format (memory card file or one file per save), mute. Saved to
  `toa.ini` on change; the environment variables that win over the file are shown.
- **Controls**: keyboard and gamepad per PS2 control, changed by pressing the key or control; Clear, Default,
  Reset all, Undo. The game window's own keys (F1-F5, F8, F9, F11, Esc) are refused. A pad map lights up what is
  held. The page writes every `[Pad1]` key.
- **Saves**:
  - The memory cards' saves; with the save format "One file per save", the saves in `savedata\SLUS-21386` instead.
  - The save states; play from a state.
  - Back up and restore; `memcards\`, `savedata\` and `states\` (each when it is there) are all in a set.
    A blank card (never formatted) gets a Format card button (the format of `tools/mcformat.py`, byte for byte). A restore of a set with `savedata\` makes it match the set, after a
    safety backup. All of it is locked while the game runs.
- **Tools**: open the folders and the log, clear the shader cache, theme (system, light, dark).

End-to-end results:
- Settings and a remap (Cross to K) reach `toa.ini`.
- The game logs `scale 2` and `aspect ratio: 16:9 (PS2X_ASPECT)`.
- In the camp menu, Down no longer acts as Cross, and K opens the System submenu.
- Backup and restore pass on a copy: a damaged backup is refused and nothing changes.
- `--play` exits with the game.

Colours: Material Color Utilities' Fidelity scheme from the seafoam of the PS2 cover's fonon light (`#70C8C0`,
also the primary container), with the red of Luke's hair (`#C8402D`) as the tertiary accent only (the disc label
stripe, the "In game" marker, warning icons). Every text pair meets WCAG AA (lowest 4.56:1);
`launcher-shots/colors.mjs` regenerates the tokens and checks contrast. An optional banner is a picture the player
puts in `launcher-art\banner.png` next to the program; nothing is shipped, and no official art goes in the
repository.

Not verified yet:
- The file dialog (Change disc image), by hand.
- A real gamepad: capture, live check, and Xbox or PlayStation labels. The binding is always SDL pad 0; with several
  pads, the Gamepad API's first pad may not be SDL's.
- `build.bat` (MSVC). Only the clang-cl cross build has run.

## Build and test

```sh
python tools/remote_build.py --remote-generate --pdb --target toa_launcher   # from Windows, builds on the Linux host
```

The build copies `launcher/ui` to `build/bin-clang/launcher-ui`. `remote_build.py` holds `build/remote/lock`
(`mkdir`; `owner.json` names the holder) for the whole run; a second build waits up to 30 minutes. Anyone who uses
the host by hand takes the same folder first.

`build.bat` builds `toa` and `toa_launcher` with MSVC; CMake copies `ui/` next to the program.

Tests (Windows only), in `launcher-shots`:
- `shots.py --ui`: every page in light and dark.
- `e2e.mjs`: settings, a remap and a run of the game.
- `saves.mjs`: backup and restore on a copy.
- `play_mode.py`: the `--play` start.

Test hooks in the program: `TOA_LAUNCHER_CAPTURE`, `TOA_LAUNCHER_PAGE`, `TOA_LAUNCHER_THEME`, `TOA_LAUNCHER_SIZE`,
`TOA_LAUNCHER_DEVTOOLS=1`, `TOA_LAUNCHER_DEVTOOLS_PORT=<1024-65535>` (DevTools protocol on localhost, for `e2e.mjs`).

## Next steps

1. Check the file dialogs and a real gamepad by hand (the items above).
2. Build once with `build.bat`. MSVC needs `/MANIFEST:NO` (already in `CMakeLists.txt`): the manifest comes from
   `toa_launcher.rc.in` (CMake writes `toa_launcher.rc` with the version of the top `CMakeLists.txt`).
3. An application icon in `toa_launcher.rc`: the shortcuts show the default one.
4. Not launcher work, open: the port crashes when the SKIT overlay (id 2) is loaded. The main loop calls
   `*(gamesys+0x3A8) = 0x0064B900`, a leaf `jr $ra` at the start of SKIT's text that is missing from the function
   map (`[guest-branch:missing-target] target=0x64b900`); see `docs/findings/007-maps.md`.
