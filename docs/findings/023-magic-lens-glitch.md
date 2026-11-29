# 023: Magic Lens battle background smeared into horizontal streaks (2026-11-10, open)

Status: **Likely authentic game behaviour (not a port bug); open until a PCSX2-ref check.** Linux Vulkan default, the SW renderer and PC DX11 all draw the same low-res mosaic ground in some scenery phases; byte-identical across repeats, VU1 interpreter, EE-native off and VU1-native off in deterministic mode. The earlier `prefer_new_textures` verdict was wrong (retracted). Details: notes `magiclens-dx11-plan.md`, last section.

## Symptom

User, PC build B3.3.5 (DX11, Scale 3, fxaa=1, GS dll cb9e5b23), also at Scale 1x: with the Magic Lens panel open in a
battle the whole 3D background is smeared into horizontal streaks ("kresek kresek", worst on the right side); panel,
characters and HUD are clean. State `quick-20261110-222915` (copy: `xbrz-pilot/state/lens/ml.state`).

## Linux results (Verified)

Vulkan GS (lib D `a907ca6c`, exe `2d9f0c07` = Linux twin of PC exe `8fb5bb78`), state above:
- 1x: clean at game frame +10 and +70.
- 3x (display :59, 1920x1344, run `ml-hw3c`): clean at frames +10, +40, +70, +130, including the right side where the
  user sees the streaks (screenshots `state/lens/ml-hw3c/p10..p130.png`, `sheet.png`, local only).
- **Live Lens (TC populated by play), Linux Vulkan, lib D `a907ca6c`, exe `2d9f0c07`**: from the user state the battle was won
  (results, field), then a fresh battle was started through the battle request (formation 231, stage 0; `drive.py` step
  `battle:`), Items -> Magic Lens (x15 in the user's inventory) on a live enemy:
  - 1x: two Lens uses (the second after a ~2000-count cooldown), shots +10/+40/+70/+130 each: clean (tc2: `l*`, `L*`, `x*`).
  - 3x (1920x1344, display :59): one Lens use, +10/+40/+70/+130: clean, right side included (tc3: `y10..y130`, `sheet.png`).
    A second use did not happen: the battle ended during the cooldown, the next formation (503) died in 2.6 s.
  - The results -> field exit shows the game's own horizontal-streak fade (tc2 `r2.png`): the whole scene is smeared into
    horizontal streaks on purpose. Worth comparing with the user's screenshot (streaks over the whole 3D background,
    panel/characters/HUD clean): the glitch may be this transition/blur effect drawn while the Lens panel is up.
- FPS overlay "Game 120 | Screen 61" is normal for a ToA battle (ratio ~2; fight-231 shows 73/36, 81/40, 91/38): no
  interlace/DISPFB hint.
- Live repro not reached: Magic Lens is not in the early-game inventory (fight-231); from the user state the first
  cross closes the panel and the battle ends in ~100 frames.

## Likely (not Verified)

A state restore does `g_gs_renderer->Reset(true)` (texture cache and targets emptied), so the background is redrawn from
clean GS memory. The glitch needs a live path with a populated texture cache (render target used as texture / copy), or
is DX11-specific.

## Where DX11 differs from the Vulkan path tested (Verified from the sources)

- Feedback loops: DX11 `texture_barrier=false`, `multidraw_fb_copy = OverrideTextureBarriers != 0` (default -1 -> true);
  Vulkan `texture_barrier=true`, `multidraw_fb_copy=false`. `GSRendererHW.cpp` ~6115-6420 (require_one/full_barrier,
  AutoFlush, blend/colclip, channel shuffle) takes different branches. ToA has AutoFlush=Enabled: first suspect.
- `prefer_new_textures`: DX11 false, Vulkan/DX12 true.
- `point_expand`/`line_expand`: false on DX11 and DX12; Vulkan may use real points/lines. `vs_expand` on for both.
- `primitive_id`: DX11 true; `provoking_vertex_last`: DX11 false.
- Shaders: HLSL via D3DCompile (fxc) on DX11, GLSL -> SPIR-V on Vulkan: a compiler-specific miscompile is invisible on Linux.

## Plan if DX11-only (nothing built)

`PS2X_PCSX2_API=dx11|dx12` knob:
- `thirdparty/pcsx2-gs/compat/Bridge.cpp`: in the `_WIN32` branch `kRenderer`/`kRendererName` become runtime values chosen
  from a new options key `api` (backend env -> options string, like `PS2X_PCSX2_FXAA`). Default dx11 = identical.
  Guard `GSDevice11::GetInstance()` (line ~222, `PS2X_PRESENT_STATS` only) when the API is dx12.
- Same dll gets a `gs_hacks` key (`autoflush=0`, `barriers=0|1` = `OverrideTextureBarriers`, `novsexpand`, `nativescaling`,
  `halfpixel`), read after `ApplyGameFixes`, so every A/B is one build. A scratch version exists for Linux (env `GSAB`).
- DX12 is already compiled into `pcsx2gs.dll` (CMakeLists.txt:115-118, GSDevice12, dxcompiler delay-loaded).
- Build cost: `Bridge.cpp.obj` + link (the 11-09 `gsfix-win.log` shows 2 ninja steps for the same kind of change). Time not
  measured. A change in `GS/Renderers/` (e.g. `GSRendererHW.cpp`) also recompiles that large TU.

Risks:
- `dxcompiler.dll` must sit next to `pcsx2gs.dll` (delay-loaded; DX12 fails without it): unknown whether the user's package has it.
- DX12 has its own shader cache; the first run compiles everything (stutter). `shadercache` ships DX11's only.
- A different API changes more than the suspect (present path, readback); a DX12-clean result says "DX11 device", not
  "which feature". Hence the hack keys.

A/B on the PC (after the dll, same state, frame +10, Scale 1 and 3):
1. DX11 default (expect glitch). 2. DX12. 3. DX11 + `autoflush=0`. 4. DX11 + `barriers=0` (no multidraw copy).
5. DX11 + `novsexpand`. Stop at the first clean variant; that is the fix candidate for `ApplyGameFixes`.
Before any change: regress 12/12 against `baseline-linux-gf` and a GS-cost measurement in one heavy scene.

## Files (local, not in the tree)

Notes: `magiclens-dx11-plan.md` (a local file, not in the repository).
Test tool: `drive.py` (scripted pad input + shots, `--interactive`).
