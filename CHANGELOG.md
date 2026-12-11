# Changelog

## 0.4.0 - 2026-12-12

### Added
- The game can start without the launcher: on its first start it sets itself up from your disc image. This helps on
  Steam Deck and other SteamOS handhelds under Proton, and on Linux without WebKitGTK.
- Cheats: a Cheats page in the launcher (Windows and Linux) with a built-in list you can switch on and off, and
  your own PCSX2 .pnach files. Only codes that change the game's data work.

### Changed
- The game runs faster: it needs less CPU work for the same scenes.
- The music keeps its normal tempo when the game runs slowly.

### Fixed
- On Windows, the game now starts when the disc image is in a folder whose name has Japanese or other characters
  your system's language does not use.
- Loading a save state could make the music crackle in some scenes, such as the manor garden.

## 0.3.0 - 2026-12-09

### Added
- Texture packs: Settings > Textures and text imports a pack in PCSX2's format (a .zip or a folder), and the game
  shows its pictures in place of the originals. It works with the Native and PCSX2 renderers on Windows and with
  the Native renderer on Linux. HD packs cost GPU time. On the Native renderer a pack is shown at most at your
  chosen resolution.
- Works with the Quiver launcher; a copy installed through Quiver leaves updates to Quiver.
- The Native renderer keeps its own shader cache, so it no longer rebuilds its shaders after the graphics driver's
  cache is cleared.

### Changed
- The FPS display (F3) is now a small bar in the bottom-left corner that also shows frame time, memory use and,
  where available, GPU time and video memory.
- The Native renderer does less work per frame in battles, towns and on the world map.
- Sharp scaling uses less GPU time when the picture is stretched to the screen.

### Fixed
- The picture on the Native renderer is no longer slightly blurred vertically.
- On graphics cards that cannot run the Native renderer well (many AMD Radeon cards), the game now starts with
  another renderer instead of running very slowly.

## 0.2.0 - 2026-12-03

### Added
- Linux (experimental): the game and the launcher for 64-bit Linux in one archive. It needs glibc 2.35 or newer
  (Ubuntu 22.04, Debian 12, Fedora 36 or later) and Vulkan drivers. So far it has been tested only in software
  rendering, not yet on Linux graphics cards or with sound. See PLAYING.md for the packages it needs.
- macOS (Apple Silicon, macOS 14.4 or later): a native build of the game and the launcher (Tales of the Abyss.app)
  in one zip, with MoltenVK and SDL3. The launcher extracts the game's files from your disc image itself.
  Not on macOS: AI texture upscaling, the PCSX2 renderer and the built-in updater.
- HD button icons: above 1x resolution the button prompts are drawn sharp at the game's resolution, in the
  PlayStation, Xbox or keyboard style you chose. On by default; `NativeHdIcons=0` under `[Display]` in toa.ini
  turns them off.
- Texture upscaling (Settings > Upscaling, off by default): xBRZ, Hybrid, or AI on Windows. AI textures are
  prepared ahead and kept on disk; you choose how much space they may take (1 to 64 GB).
- Sharp text (Settings > Upscaling, off by default): letters and menu art stay clean instead of blurry at a raised
  resolution.
- Updates on Windows: from this version on, the launcher checks for a new release when it opens (Tools > Updates)
  and can install it in place. Your settings and saves stay as they are. Coming from 0.1.0, move to this version
  by hand once (PLAYING.md, "Updating from 0.1.0").
- First start also accepts an undubbed image made from the USA disc.

### Changed
- The launcher has a new look, with colours taken from the game icon, and uses big or maximized windows better:
  pages sit in the middle, Settings gets side tabs, and Play shows the disc and the log beside it.
- The chips under Play show the renderer, resolution, frame rate and the other main settings at a glance.
- Settings no longer jumps when you pick an option, and "Saved" shows on the toa.ini line.

### Fixed
- Button icons in help bars are no longer cut off on the left.
- With AI textures, item pictures in the camp menu show their upscaled version right away.

## 0.1.0 - 2026-11-29

Initial release.
