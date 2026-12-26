# Credits

| What | Used for | Licence |
|---|---|---|
| [PS2Recomp](https://github.com/ran-j/PS2Recomp) (ran-j), its [`sotc-port` fork](https://github.com/TaylorNAlbarnaz/PS2Recomp) (TaylorNAlbarnaz) and the [Urban Reign port](https://github.com/thiagordsfx/urban-reign-recomp) (thiagordsfx) | `runtime/`: the recompiler, the runtime and the IOP; `thirdparty/pcsx2-gs` | GPL-3.0, `runtime/LICENSE` |
| [Ace Combat 5 static recompilation](https://github.com/sal063/Ace-Combat-5-Static-recompilation) | the IPU decoder in `runtime/ps2xRuntime/src/lib/ipu/` | Apache-2.0, `licenses/AC5-Recomp-APACHE-2.0.txt` |
| [PCSX2](https://github.com/PCSX2/pcsx2) | the GS renderer, `thirdparty/pcsx2` (commit `2954ebe`) | GPL-3.0, `thirdparty/pcsx2/COPYING.GPLv3`; bundled libraries' licences in their folders |
| [DirectX-Headers](https://github.com/microsoft/DirectX-Headers) | Direct3D 12 headers, `thirdparty/directx-headers` | MIT |
| [xBRZ](https://sourceforge.net/projects/xbrz/) 1.9 (Zenju) | the native renderer's texture upscaling, `thirdparty/xbrz` (unmodified) | GPL-3.0 with the author's exception, `thirdparty/xbrz/License.txt` |
| [Anime4K](https://github.com/bloc97/Anime4K) (bloc97), commit `7684e95` | the native renderer's movie upscaling, `src/render/anime4k` (its GLSL networks ported to HLSL, weights unchanged) | MIT, `licenses/Anime4K-MIT.txt` |
| ELFIO, toml11, fmt, rabbitizer; libdwarf | the recompiler (fetched by `cmake/deps.cmake`) | MIT; LGPL-2.1 |
| raylib, SDL3, Dear ImGui, rlImGui | the runtime's window, controllers and debug UI (fetched by `cmake/deps.cmake`) | zlib, zlib, MIT, zlib; SDL3 `licenses/SDL3-zlib.txt` |
| [hidapi](https://github.com/libusb/hidapi) (Alan Ott, Signal 11 Software), bundled in SDL3 | SDL3's HID controller drivers (PlayStation, Switch and other pads) | BSD-3-Clause option of its licence, `licenses/SDL3-hidapi-BSD.txt` |
| [libmpeg2](https://libmpeg2.sourceforge.io/) 0.5.1 (Aaron Holtzman, Michel Lespinasse) | the native movie player's MPEG-1/2 video decoder, `src/fmv` (fetched by `cmake/deps.cmake`) | GPL-2.0-or-later |
| [WebView2 SDK](https://www.nuget.org/packages/Microsoft.Web.WebView2) (Microsoft) | `toa_launcher.exe`: `WebView2.h` and the static loader (fetched by `cmake/deps.cmake`) | BSD-3-Clause, `licenses/WebView2-SDK-LICENSE.txt` |
| [Material Icons](https://fonts.google.com/icons) (Google) | the launcher's icons, `launcher/ui/icons.svg` | Apache-2.0, `licenses/Material-Icons-APACHE-2.0.txt` |
| [Ubuntu Sans](https://github.com/canonical/Ubuntu-Sans-fonts) (Canonical, Copyright 2011, 2022, 2023) | the launcher's theme "The Abyss" and the settings panel in its look (a Latin subset, renamed, `launcher/ui/css/fonts/abyss*.ttf`; a smaller one built into toa, `src/overlay/look_fonts.h`) | Ubuntu Font Licence 1.0, `licenses/UbuntuSans-UFL.txt` |
| [TeX Gyre Schola](https://www.gust.org.pl/projects/e-foundry/tex-gyre/schola) (B. Jackowski, J.M. Nowacki, Copyright 2006, 2009) | the launcher's theme "Yulia's Score" (regular and bold, unchanged, `launcher/ui/css/fonts/texgyreschola-*.otf`) and the settings panel in its look (a Latin subset, renamed, built into toa, `src/overlay/look_fonts.h`) | GUST Font License (LPPL 1.3c), `licenses/TeXGyreSchola-GUST-LPPL.txt` |
| [Roboto](https://github.com/googlefonts/roboto) (Google, Copyright 2015) | the in-game settings panel's text (a Latin subset built into toa, `src/overlay/roboto_ttf.h`) | Apache-2.0, `licenses/Roboto-APACHE-2.0.txt` |
| [Noto Serif](https://github.com/notofonts/latin-greek-cyrillic) (Google, Copyright 2015) | the autosave notice's text (a Latin subset of Regular and Bold built into toa, `src/overlay/noto_serif_ttf.h`) | OFL-1.1, `licenses/NotoSerif-OFL.txt` |
| [Noto Sans CJK JP, Noto Serif CJK JP](https://github.com/notofonts/noto-cjk) (Adobe / Google) | the Japanese side-quest names in the Port panel and its messages (a subset built into toa_jp, `src/overlay/noto_jp.h`) | OFL-1.1, `licenses/NotoCJK-OFL.txt` |
| [Redump](http://redump.org/disc/3798/) | the reference hashes of the USA disc in `tools/disc.py` | - |
| [decomp.me compiler builds](https://github.com/decompme/compilers) and [wibo](https://github.com/decompals/wibo) | test compiles that identified the game's compiler ([finding 002](findings/002-compiler.md)); not part of the build | - |

*Tales of the Abyss* and its data, names and trademarks belong to their owners. This project is not
affiliated with them.
