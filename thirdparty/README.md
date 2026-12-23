# thirdparty/

**In this repository:** copied unchanged from the [Urban Reign port](https://github.com/thiagordsfx/urban-reign-recomp)
(commit `0a1c016`, its `thirdparty/` folder) on 2026-10-31. The rest of this file is the Urban Reign port's; "this project"
in it means that port.

**Changed by this port since then** (GPL-3.0 section 5a), date of the last change:
- `pcsx2/common/Assertions.cpp`, `pcsx2/pcsx2/GS/Renderers/Common/GSRenderer.cpp`, `.../DX11/GSDevice11.cpp` and `.h`:
  2026-11-13 (`PS2X_GS_ROBUST`, recovery from a failed present or a lost device).
- `pcsx2-gs/`: `compat/Bridge.cpp` 2026-12-23 (new exports `pcsx2gs_set_crop` and `pcsx2gs_draws`: movies without the black
  bars in their frames), `compat/HostStubs.cpp` and `compat/pcsx2gs_host.h` 2026-12-18, `CMakeLists.txt` 2026-12-05,
  `resources/README.md` and `test/GSTestX11.cpp` 2026-11-29, `compat/pcsx2gs_robust.h` 2026-11-13, `compat/PngLoader.inl`
  2026-11-10.

| folder | what | from | license |
|---|---|---|---|
| `pcsx2/` | PCSX2's GS (hardware renderer), `common/` and the libraries they use (fmt, imgui, cpuinfo, D3D12MA, xbyak, fast_float, WIL, xxhash) | [PCSX2/pcsx2](https://github.com/PCSX2/pcsx2) commit `2954ebe` (2026-10-11) | GPL-3.0 (`pcsx2/COPYING.GPLv3`); each library's license is in its folder |
| `pcsx2-gs/` | ours: builds `pcsx2/` into `pcsx2gs.dll` with a C interface (`include/pcsx2gs_api.h`), the host stubs, the shaders/font and the shader cache. See `docs/GS_PCSX2.md` | this project | GPL-3.0 |
| `directx-headers/` | `include/` of DirectX-Headers (`directx/d3d12.h` and friends, needed by PCSX2's DX12 code) | [microsoft/DirectX-Headers](https://github.com/microsoft/DirectX-Headers) commit `461ef51` | MIT (`directx-headers/LICENSE`) |
| `xbrz/` | xBRZ 1.9 (2026-01-24) as released, the native renderer's texture upscaler (`PS2X_NATIVE_TEX_UPSCALE`) | [sourceforge.net/projects/xbrz](https://sourceforge.net/projects/xbrz/) `xBRZ_1.9.zip` | GPL-3.0 with the author's exception (`xbrz/License.txt`) |
| `zlib/` | zlib 1.3.1, the inflate side only (adler32, crc32, inffast, inflate, inftrees, zutil and their headers), files unmodified; the native renderer's PNG reader for texture packs (`PS2X_NATIVE_TEXTURE_PACK`) | [madler/zlib](https://github.com/madler/zlib) release v1.3.1, `zlib-1.3.1.tar.gz` (sha256 in `zlib/README.md`) | zlib (`../licenses/zlib-Zlib.txt`) |

`pcsx2/` holds only the files the build compiles or includes: the sources listed in `pcsx2-gs/CMakeLists.txt` and
the headers from Ninja's dependency log of a full build (`ninja -t deps`), plus the license files and the whole
`3rdparty/cpuinfo` (it is built with its own CMakeLists). The folder layout is PCSX2's, so a newer PCSX2 can be
copied over the same paths. `pcsx2-gs/tools/make_loaders.py` and `extract_config.py` read a full PCSX2 checkout.

For the Linux build (`docs/LINUX.md`) the same commit's Vulkan renderer was added: `pcsx2/GS/Renderers/Vulkan/`,
`common/Linux/LnxHostSys.cpp` and `LnxThreads.cpp`, `3rdparty/vulkan/` (Vulkan headers and VulkanMemoryAllocator, with
their licenses), `pcsx2/BuildVersion.h` and `common/CocoaTools.h` (included by the Vulkan files; the version values are
in `pcsx2-gs/compat/HostStubs.cpp`). `common/Linux/LnxMisc.cpp` is replaced by `pcsx2-gs/compat/LnxMisc.cpp` (no
dbus/XInput2).

One local change in a PCSX2 file: `pcsx2/GS/Renderers/Vulkan/VKShaderCache.cpp` also tries `libshaderc.so.1` when
`libshaderc_shared.so.1` does not load (Debian/Ubuntu's name for shaderc's shared library); marked "Urban Reign port".
