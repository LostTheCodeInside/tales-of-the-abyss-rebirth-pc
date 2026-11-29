# PCSX2 GS resources

Copied from PCSX2's `bin/resources` (github.com/PCSX2/pcsx2, commit `2954ebe6965669219f1bbd256e958fbd8f83a85d`). The
build copies them to `resources/` next to `toa.exe` (`thirdparty/pcsx2-gs/CMakeLists.txt`).

- `shaders/dx11/`: HLSL shaders of the DX11 and DX12 renderers (read and compiled at run time, cached in
  `shadercache/`). GPL-3, as PCSX2.
- `shaders/common/`: `fxaa.fx` (FXAA, GPL-3 in PCSX2) and `ffx_a.h`/`ffx_cas.h` (AMD FidelityFX CAS, MIT licence in
  the header of each file).
- `fonts/Roboto-Regular.ttf`: the OSD font (Apache 2.0, see `fonts/Roboto-Regular-copyright`).
- `shaders/vulkan/`: GLSL shaders of the Vulkan renderer (Linux build), compiled at run time by shaderc, cached in
  `shadercache/vulkan_*.bin`. GPL-3, as PCSX2.

PCSX2's GS looks for `shaders/dx11` (Windows) or `shaders/vulkan` (Linux) and `shaders/common`; the OpenGL shaders are
left out.
