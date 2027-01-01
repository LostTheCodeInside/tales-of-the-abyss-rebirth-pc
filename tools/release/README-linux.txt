Tales of the Abyss: Rebirth PC {VERSION} (Linux x86-64, experimental)

A native Linux port of Tales of the Abyss (PlayStation 2): the USA release (SLUS-21386) and the Japanese release
(SLPS-25586).

Bring your own disc: this package holds no game data. You need your own disc image of one
of these releases.

To play
  1. Unpack this archive into a folder you can write to (for example your home folder):
       tar -xzf TalesOfTheAbyss-{VERSION}-linux-x86_64.tar.gz
     Keep everything together: the game keeps its settings, saves and disc files in this folder.
  2. Run toa_launcher, choose your disc image, press Play.
  Needs x86-64 Linux with glibc 2.35 or newer (Ubuntu 22.04, Debian 12, Fedora 36 or later), X11 or Wayland
  (through XWayland), a Vulkan driver and WebKitGTK 4.1. The packages for Ubuntu/Debian, Fedora and Arch are
  listed in PLAYING.md.
  No WebKitGTK (SteamOS, for example)? Put your disc image (.iso) into this folder and run ./toa (Japanese
  disc: ./toa_jp): on its first start the game sets itself up from it.

Experimental: players have it running on the Steam Deck with sound; our own tests use software rendering only.
Not on Linux: AI texture upscaling (xBRZ and Hybrid work), the PCSX2 renderer and the built-in updater. To update,
download the new archive and copy toa.ini, your savedata folder and, once you have it, achievements.json into the new folder.

In the game, F1 (or SELECT + START held for a second) opens the settings. Widescreen: Settings > Screen in the
launcher.

Settings, keys and saves: PLAYING.md. Changes: CHANGELOG.md.

Source code (GPL-3.0-or-later, see LICENSE): {SOURCE}
Licences of the third-party code: licenses/.

This is a fan project, not made, endorsed or supported by the game's developer or publisher. The original game,
its data, names and trademarks belong to their owners.
