# 011: A native renderer

Step 3 of the way to a fully native port: draw the game's models and effects with Vulkan and DirectX 12 directly, instead
of running its VU1 microcode and handing the GIF packets to an emulated GS (PCSX2's, `gs_pcsx2_backend.cpp`).

## Status (handoff, 2026-11-02 10:30)

| Part | State |
|---|---|
| Catalogue of the VU1 programs | Done for the structure (186 uploads, their RenderWare code tables, families, variants) and for the 6 programs of the garden frame and the 5 of Luke's room (input layout, output, GS state). The other families are classified from their code only. |
| Frame dump tools | Done and checked on one garden frame: `render-native/` (`SKILL.md`). 22,288 of the frame's 22,292 VU1 primitives are tied to the GS draw they caused, with that draw's whole GS state. `vu1_dump` is a target of the main build now (`src/CMakeLists.txt`, on request): built for Windows; on Linux once a native build has `toa_vu1`. |
| Decisions | Taken by the user on 2026-11-01 ([Decisions](#decisions)): own thin layer (Vulkan, then DirectX 12), HLSL + DXC, the vendored Vulkan headers, VMA and D3D12MA with an own loader, level B on top of level A. |
| Prototype (level A) | Done: `src/render/` (section 3.13). Garden frame, all 22,288 VU1 triangles, Mesa `lavapipe`: exact mode (the GS's pixel operations in the shader under fragment shader interlock) 46.1 dB PSNR at 1x against the port's software GS, 62.8 dB (mean difference 0.03 per channel) when Gouraud colour and fog are truncated the way that software GS does it; no pixel off by more than 32, 99.96% of Z values equal; 3x renders. The DirectX 12 backend (ROVs) compiles and links with clang-cl (`render_proto.exe`), not run yet: it needs the user's PC (section 3.13, "Windows run"). |
| VU1 layout check (step 2) | Done for the field renderer (`2ced`) and the skinned renderer (`7c83`): `vu1_layout.py check` computes their output from the batch in VU memory (model in section 1.3) and reproduces every batch that needs no clipping (field: 138 runs, 9,082 vertices; skinned: 126 runs, 4,966 vertices; x and y to the 1/16 pixel in 99.9%, Z within one step, Q, S, T, fog and colour exact); every other run is a batch that needs clipping (field 144, skinned 79). Level B for both is a vertex shader of this model plus the GPU's clipping. `4598`, `dfcc`, `ee0b` and `9b6e` (about 20% of the frame's triangles) need their own variants. |
| Level B prototype | Done: `vs_vu1` draws a field, skinned, two-pass field (`4598`) or scrolling-UV field (`dfcc`) run's batch, and `ee0b`'s (a field renderer), straight from its 16 KB of VU memory (the section 1.3 models in a vertex shader, a triangle strip of `ITOP` vertices pulled from a storage buffer, `4598` once per GS context). On the garden frame 420 runs, about 19,070 of the 22,288 GS triangles (86%), go through level B, the rest through level A: 45.78 dB against the GS (level A alone 46.09), 55.9 dB with the software GS's rounding; with the batch's position deliberately off by one vertex it falls to 15.6 dB. Runs whose batch crosses the program's near plane (3,211 triangles) stay on level A. Which runs: `vu1_layout.py plan` (from the trace, the packets and `draws.json`); in the game that choice is the next step. |
| Level A in the game (task A) | In toa, experimental: `PS2X_GS_RENDERER=native-vk` (`src/render/gs_native_backend.cpp`, registered through `GSThreadedBackend::SetFactory`), with multi-target rendering, page-granular target syncs and the CRTC merge at any scale (section 3.15). The CPU GS stays the authority on GS memory, so it costs the software GS plus Vulkan. Without the game (`native_replay`, six recorded scenes): whole fields 28.9 to 38.1 dB at 1x and 3x, 56.7 to 80.4 dB with the CPU GS's rounding. In the game (12 regression states, Linux test setup): no crash, no new problem line, each presented field 26.6 to 51 dB (median) against the CPU GS of the same moment; 44 to 83% of the CPU GS's speed on the server. `regress.py` with the defaults: 12 of 12. Builds: Linux and Windows (`toa.exe`, `render_proto.exe`). On a real GPU (GTX 1650, section 3.16): Vulkan drew blocks of wrong pixels (35.3 dB, DirectX 12 46.3) and in the game ran at 0-3% EE speed and lost the device once; causes found and fixed on the server (coherent targets and a balanced interlock in `ps_exact`, a texture cache that no longer keeps tens of thousands of dead textures, one submission until the CPU needs a result instead of a GPU round trip per upload, read-back and frame); Vulkan validation with synchronization validation clean; the PC run to confirm is on the list. Then stage 1 and A (section 3.17): no target churn from transfers and growth, views inside bigger targets, targets made at 1x and scaled on the GPU, state bound only when it changes, and textures from targets made on the GPU without a read-back; replays exact (every field as before, A on and off), validation clean, GPU round trips 2.5 to 3 times fewer in most recordings; in the game the 12 states with A off and on are measured from one copy of the build. |
| Server check (2026-11-01) | Vendored already: Vulkan headers 1.4.362 and VMA 3.4.0 (`thirdparty/pcsx2/3rdparty/vulkan`), D3D12MA (`3rdparty/d3d12memalloc`), DirectX-Headers; PCSX2 loads Vulkan itself (`VKLoader.cpp`, no volk) and compiles shaders at run time (shaderc on Linux, `dxcompiler.dll` delay-loaded on Windows, neither shipped). Server: `libvulkan-dev` 1.4.341, Mesa 26.0.8 `lavapipe` (Vulkan 1.4.335 with `dualSrcBlend`, `VK_EXT_fragment_shader_interlock`, rasterization-order attachment access, dynamic rendering local read), Xvfb, numpy and PIL; no `glslc`, `glslangValidator`, `dxc` or shaderc, no sudo; clang 23 in `~/toolchains/LLVM-23.1.3-Linux-X64`. xwin has `d3d12.lib` and `dxcompiler.lib`, no `vulkan-1.lib`. |

Next steps, in order:

1. Decision 5, evidence: done for battle, world map, camp menu and two minigame screens (section 3.14; `dfcc` and
   `ee0b` modelled); open: a conversation skit (no state shows one yet) and the world map's VU1 programs (`f997`,
   `6f71`, `fb46`) for level B. Level A inside toa: done, experimental (`PS2X_GS_RENDERER=native-vk`, section 3.15).
   On the Windows PC (done 2026-11-02, section 3.16; again with the fixes): `render_proto.exe` garden2 with
   `--backend vulkan` and `--backend d3d12` (Vulkan should now match DirectX 12's 46.3 dB), and toa with
   `PS2X_GS_RENDERER=native-vk` at `PS2X_GS_SCALE` 3 in garden-bridge, battle-2 and resume-1747 (speed, no lost
   device; the `[gs] native:` lines every 10 s give round trips, the time waited and the textures kept).
2. Level B without the planner: decide in the renderer which runs it can draw (known program and entry, the batch inside
   the guard band, ambient-only lighting) instead of `vu1_layout.py plan`, let the GPU clip the rest instead of falling
   back to level A, and model `4598` (two passes), `dfcc`, `ee0b` and `9b6e`; directional and point lights (finding
   006's routines) need scenes that use them. `4598` is modelled (section 1.3); `dfcc`, `ee0b` and `9b6e` are not.
3. A second reference: PCSX2's GS on the same frame (the port's software GS truncates float sums, section 3.13), and
   exact mode's cost on real GPUs (interlock/ROV) against fixed-function mode.
4. Dump more scenes (`warp-test` reaches 650 maps and, with `--battles`, 990 battle formations): battle, world map, a
   skit, the camp menu; finish the catalogue and run `render_proto` on them (sprites, lines, other formats, uploads
   between checkpoints).
5. Stage 1 proper (section 3.12): level A inside toa is in (section 3.15: multi-target rendering, a texture cache
   that follows uploads by page, render targets for the post effects, behind `PS2X_GS_RENDERER=native-vk` and
   `native-dx12`), with textures made from targets on the GPU (sections 3.17 and 3.18, confirmed on the GTX 1650).
   Order (coordinator, 2026-11-05; section 3.19): B0 counters of the CPU's reads of GS memory and the present time,
   with the Direct3D 12 upload and read-back fix; B1 the renderer answers those reads itself; B2 shadow mode
   (`PS2X_NATIVE_REFERENCE=shadow`); B3 the GPU-authoritative back end behind an env (no CPU GS); B4 it becomes the
   default for native-vk and native-dx12 (done on the server 2026-11-05; in the game after the next toa build); B5 GPU-side GS memory for textures (decoding and the remaining target
   read-backs on the GPU); then direct present through a Vulkan / DXGI swapchain in an SDL3 window
   ([Decisions](#decisions) 6); the renderer off the GS worker; then the launcher option.

## 1. What the game draws

### 1.1 Where the programs come from

The game is built on RenderWare Graphics 3.x for the PS2: the executable holds `PS2AllMatProcessInitData` error
strings, cluster names (`PS2xyz.csl`, `PS2uv.csl`, `PS2rgba.csl`, `PS2normal.csl`, `PS2user1.csl`...), the pipelines
`PS2All`, `PS2AllMat`, `PS2Im3DFastTransform`, `PS2PTank` (particle tanks), Rt2d's `PS2fill`, `PS2stroke`, `PS2font`,
`HAnimFullKeyFrameRegister` (skinned animation) and `.txd` texture dictionaries. Its VU1 programs are RenderWare-style
pipeline microcode, mostly the game's own.

`tools/vu_programs.py` finds 186 uploads (717 VIF `MPG` codes), all in the main executable (none in the overlays), all
loaded at VU address 0, 4 to 2,020 pairs long. Each sits behind a DMA `RET` tag (a DMA subroutine the game's packets
call), and every one of them is pointed at from a data table. The tables are RenderWare VU1 code arrays: lists of
program addresses indexed by the transform type. `catalog.py` lists them all (`state/catalog.md`).

### 1.2 Families

Numbers (#) are the uploads in address order (`catalog.py`); "captured" are uploads seen as the base of an image
`PS2X_VU1_CAPTURE` wrote while the game was played (119 of the 186).

| Uploads | Code tables | Pairs | What (evidence) |
|---|---|---|---|
| #41-#62, #91-#100 (32) | Per pipeline 8-entry arrays at 0x3F34B0, 0x3F36D0, 0x3F3770, 0x3F3820, 0x3F38D0, 0x3F4600, 0x3F46B0; a 28-entry array at 0x3F3970 | 845-1,944 | Static models and the world. Each array holds 4 variants: two of them test each triangle's orientation (`OPMULA`/`OPMSUB`, backface culling) and are 200-500 pairs longer. Run: #46 = the field renderer (images `8ff1`, `2ced`, `ee0b`, `325f`, `132d`, entry 0x2AA8, finding 006), #42 = the character renderer (`89c8`, `f306`, entry 0x3968), #59 (`4598`, 0x2768), #91 (`7229`, `dfcc`, 0x2B50), #93, #97, #99, #44 |
| #63-#84, #101-#110 (32) | 8-entry arrays at 0x3F3B50, 0x3F3C10, 0x3F3CB0, 0x3F3D50, 0x3F3DF0, 0x3F4750, 0x3F4800; 28-entry array at 0x3F3E90 | 935-2,020 | Skinned models, the same 4 variants. Run: #68 (`7c83`, `b292`, entry 0x2D78: four bone matrices per vertex, finding 006), #64 (`1c20`, 0x3C38) |
| #0-#15 | 2-entry arrays at 0x5D6190-0x5D6274 | 98-419 | Small single-kick programs, half with lighting; never captured so far |
| #16-#27 | 2-entry arrays at 0x5D60D0-0x5D6174 | 1,134-1,531 | Six or seven programs in one upload (6-7 E bits each); captured (`eb23`, `8d7b`...) without a recorded entry |
| #85-#90, #111-#176 | 2-entry arrays at 0x5D57D0-0x5D60B4 | 239-1,403 | #85-#90 unlit; #111/#112 many programs per upload; #113-#176 lit, both entries the same program; some captured (`ad37`, `c8d5`, `fffe`...), none in the scenes dumped so far |
| #28-#35 | 8-entry array at 0x504420, right before the string `PS2PTank.csl` | 106-333 | Likely RenderWare particle tanks (two kicks each); never captured |
| #36-#39 | 0x56AE4C-0x56AE60 | 41-76 | No clipping, one kick: #39 (`6351`, entry 0x168) and #38 (`081d`, 0x138); `6351` draws textured triangle fans with an A+D setup (shadow circles: `shadow_circle.tm2` is in the executable) |
| #177-#185 | 2-entry arrays at 0x503E9C-0x504300 | 98-199 | One kick, two ends; #182 (entries 0x2D8, 0x300) and #177 (0x5D0, 0x5F8) captured |
| #40 | All 32 entries of the array at 0x507FC0 | 4 | An empty program (a null transform) |

Two scenes use 9 images: Luke's room (`8ff1` field, `89c8` character, `7c83` skinned, `6351` shadows, `ee0b`) and the
manor's garden (`2ced` field, `4598` two-pass, `7c83`, `dfcc` additive, `ee0b`, `9b6e` fans). Battle, world map,
skits and menus are not dumped yet.

### 1.3 Input: VU1 memory

Read from `PS2X_VU1_TRACE` (VU memory at the start of every run) for the six garden programs; the layout follows
RenderWare's PS2 conventions:

| Qwords | What |
|---|---|
| 0x000-0x3CF | The batch the VIF unpacked (double-buffered: `TOP`/`ITOP`). The field renderer: 4 qwords a vertex (position, ST, colour, and a fourth the lighting reads as the normal) |
| 0x3D0-0x3D3 | The object's matrix |
| 0x3D4-... | Light list: type in w (2 ambient, 1 directional, 0x80 point, 0x81/0x82), colour, then a vector (finding 006) |
| 0x3F0-0x3F3 | The combined transform to the screen |
| 0x3F6-0x3F9 | Camera and screen constants (512 x 448, GS offset 2048) |
| 0x3FA | The GIF tag template: `PRE`, PRIM = triangle strip + Gouraud + texture + alpha blending (+ fog), `NREG` 3, registers ST, RGBAQ, XYZF2 |
| 0x3FB-0x3FE | Colour scale, colour clamp (255), clip and fog parameters |
| 0x3FF | x: the batch count, y: the stage address in pairs (0x260 = the strip pre-pass at 0x1300) |

The field renderer (`2ced`) and the skinned renderer (`7c83`), from `vu1_layout.py check` (every vertex of the garden
frame's batches that need no clipping):

- Batch at `TOP`, `ITOP` vertices. Field: 4 qwords a vertex: position (x, y, z; w unused), ST twice (s, t, s, t), colour
  as integers, normal as signed integers. Skinned: 5 qwords: the same four, then four weights whose float's low byte
  is the bone, whose matrix (three rotation rows, then the translation) is at `0x2B8 + that byte`; the position is the
  weighted sum of up to four bone transforms. 0x3FF.x is a set of flags (bits 1-3 choose the set-up path and the
  pre-pass), not a count.
- Camera (prologue 0x0000-0x0060): the x, y and w columns of 0x3F0-0x3F3; x and y minus half of w, times 0x3F7.xy
  (512, 448). With `W` = w: `Q = 1/W`, screen x, y = that times Q plus 0x3F9.xy (2048), `Z = 0x3F7.z * Q + 0x3F8.z`
  (9,882,186 / W - 352.79 for the 16-bit Z buffer), fog = `0x3F6.z * (W - 0x3F6.w)` clamped to 0-255 (linear to the far
  distance 12,000), S and T times Q, all truncated as `FTOI4`/`FTOI0` do.
- Colour: `min(prelit + 0x3FC, 255) * ambient (0x3D4) * 0x3FB` (scale; alpha `* 0x3FB.w`), exact for every vertex here;
  the frame has ambient light only, and never both a prelit colour and 0x3FC, so the add is not told apart from a
  maximum (the microcode also weighs with 0x3FC.w, 0 here, at 0x01B8-0x01C0).
- `4598` (upload #59): the field renderer's vertex with two S, T pairs in the ST qword (x, y for the first pass, z, w
  for the second); every batch goes out twice, once per GS context, with A+D writes of TEX0_1, TEX0_2 and FOGCOL first.
  Every vertex of its packets is a model vertex with the right pass's S, T and colour, or a point the clipper made on
  the guard band (942 a pass in this frame: the path near the camera is always clipped).
- `ee0b`: the field renderer's model exactly (every attribute of its 6 unclipped runs). `dfcc`: the field renderer's
  model with S and T moved by the offset at 0x3BE (x to S, y to T; 0.875/0.5 and 0/0.953 in this frame, a scrolling
  texture): every vertex of its packets matches once the batch's duplicated positions (texture seams) are matched by
  their own S, T.
- The output of a batch without clipping is the batch itself, in order, one vertex each, as a triangle strip
  (degenerate triangles join strips; no ADC). The strip pre-pass (0x1300) transforms every vertex with the camera
  matrix, scales x and y by 0x3FD.y and 0x3FE.y, tests them against the guard band (0x3FD.x, 0x3FE.x around the
  centre) with `CLIP`, and stores them over the position: a continuation run (entry 0x2AA8 is `JR vi15`) of the same
  batch no longer sees the raw input.

### 1.4 Output

Every VU1 program seen so far sends PACKED GIF packets of triangle strips (`ST`, `RGBAQ`, `XYZF2`) with an EOP tag,
except `6351` and `9b6e` (textured triangle fans; `6351` also writes a register through A+D) and `4598`, which sends
A+D packets (`TEX0_1`, `TEX0_2`, `FOGCOL`) and draws every strip twice, once per GS context.

GS state of the garden's VU1 draws (from the GS recording, section 2):

- Frame buffer 0x70, 512 pixels wide (`FBW` 8), 32-bit; Z buffer 0xE0 in `PSMZ16S` (16-bit); scissor 512 x 448;
  `XYOFFSET` (1792, 1824); `FBA` 1 (every drawn pixel's alpha gets bit 7); `COLCLAMP` 1; no dithering.
- Textures: 4- and 8-bit indexed (CLUT 32-bit, `CSM1`) up to 512 x 512, `TFX` modulate with texture alpha, bilinear
  (`TEX1` `MMAG`/`MMIN` 1), repeat; fog towards `FOGCOL` (17, 37, 60).
- Alpha blending `(Cs-Cd)*As+Cd` everywhere, alpha test "alpha >= 1, else write colour only", Z test greater or equal.
- `4598`'s second pass: context 2, another texture (4-bit, 512 x 512), no alpha test: a second texture layer over the
  first.
- `dfcc`: additive `(Cs-0)*As+Cd`, neither Z nor alpha written (`ZMSK`, `FBMSK` 0xFF000000).

### 1.5 One frame of the garden

30,325 GS primitives in one frame; the field after it had no GS command at all, so the game draws one frame per two
fields here:

1. 16 sprites clear the frame and Z buffers.
2. 61 transfers upload every texture and CLUT of the scene (about 1.2 MB) before any draw, every frame. The 4- and 8-bit
   textures arrive as 32- or 16-bit images (`PSMCT32`/`PSMCT16`) and are read as `PSMT4`/`PSMT8`: RenderWare's
   pre-swizzled PS2 rasters.
3. 22,292 triangles from 1,038 VU1 runs of 6 programs: 675 draws if consecutive primitives with the same state are
   merged.
4. About 7,200 sprites read the Z buffer as an 8-bit indexed texture (`TBP0` 0x1C00 = Z buffer 0xE0, CLUT at 0x3FE0)
   and write only the frame buffer's alpha (`FBMSK` 0x00FFFFFF, Z test greater): a depth-to-alpha mask through a
   palette.
5. The frame is shrunk twice with sprites (0x70 to 0x1AB: 336 sprites; 0x1AB to 0x1C7: 84), blended back
   (`(Cs-Cd)*Ad+Cd`, by the destination's alpha) and composited onto 0x70 by the mask of step 4: a depth-of-field
   blur.
6. The frame is copied to 0x1E3 (`FIX` 128) and a 4-triangle fan blends over it (`(Cd-0)*As+Cs`).

Steps 4 and 5 are what GS emulators handle with special cases (a depth buffer read as a palette texture, frame buffers
read as textures, blending by destination alpha); a native renderer should replace them with one post-processing pass
that reads the depth buffer (section 3.8).

## 2. Tools

`render-native/` (local, `SKILL.md`):

- `catalog.py`: the catalogue of section 1.2 (`state/catalog.json`, `state/catalog.md`).
- `vu1_dump.exe` (`vu1_dump.cpp`, `build.cmd`): replays every run of a `PS2X_VU1_TRACE` recording in the runtime's VU1
  interpreter and writes, per run, the image, entry, registers and the GIF packets it kicked.
- `frame_dump.py`: `runs` (per program and entry: runs, cycles, GIF tags, primitive types, A+D registers), `run` (one
  run), `frame` (every GS primitive of a `PS2X_GS_RECORD` recording tied to the VU1 run that drew it, merged into draws
  with their decoded GS state: `draws.json`).
- `gifdec.py` (GIF tags and primitives), `gsrec.py` (GS recordings; struct offsets from `layout.cpp`).

Recording a frame (from `port\`):

```
set BOOT_TEST_EXE=build\bin-o2\toa.exe
set BOOT_TEST_PRIORITY=below
python tools\local\boot-test\boot.py 150 PS2X_STATE_LOAD_AT=30:build/states/garden-bridge.state PS2X_GS_RENDERER=nativo PS2X_GS_GPU=0 PS2X_GS_RECORD_CHECKPOINTS=137,22701 "PS2X_VU1_TRACE=<dir>/f.v1t:39000:2" "PS2X_GS_RECORD=39000:2:<dir>/f.gsr"
```

- The GS recording needs the port's own GS: PCSX2's GS takes the raw GIF stream and the front end decodes nothing.
  `PS2X_GS_GPU=0` (software GS) because the port's GPU GS stopped after its OpenGL set-up, twice.
- `PS2X_GS_TRACE` is no use here: before its window starts it reads the GS memory back after every draw.
- A state's field counter is in its header (u64 at byte 12): `garden-bridge` 38886, `battle-2` 25573, `resume-1747`
  134339, `luke-room-walk` 12560.
- Runs from a state are repeatable: the second recording had the same 30,325 primitives, and the checkpoints
  `PS2X_GS_RECORD_CHECKPOINTS=137,22701` fell exactly before the first and after the last VU1 draw.

## 3. Design

### 3.1 Three levels to intercept at

| | A. GIF level | B. VU1 call level | C. RenderWare level |
|---|---|---|---|
| Where | The decoded GS primitives (`GSRasterBackend`), every path | `MSCAL`: the VU1 memory and the program about to run | RenderWare's render callbacks (atomics, world sectors, `PS2All` nodes, Im2D/Im3D, Rt2d) in the recompiled EE code |
| Removes | The GS emulation | The GS emulation and the VU1 work (25-80% of the EE thread, finding 006 and the battle profile) | Also the EE's packet building and VIF traffic |
| Input | Screen-space vertices (1/16 pixel), GS registers | Model-space vertices, matrices, lights, GIF tag template, stage key | RenderWare objects (geometry, materials, frames, skins) |
| Upscaling | Good up to about 4x; sprite effects made for 512 x 448 need help | Exact (float positions, any aspect ratio) | Exact |
| 60/120 fps | Not possible (positions already projected) | Possible: matrices per draw can be interpolated between frames | Natural (object transforms) |
| Knowledge needed | GS semantics (known, PCSX2) | Each program family (about 10 seen) | RenderWare internals and the game's plugins (decompilation) |
| Fallback | PCSX2's GS for the whole frame | Run the program (compiled VU1) and draw its packets at level A | Levels B and A |
| Work | Medium | Medium per family | Large |

A fourth option, keeping PCSX2's GS and only upscaling, is today's state: it removes nothing from the EE thread, which
is the bottleneck.

### 3.2 Recommendation: B on top of A, C later

1. Level A first, for the subset the game uses: it is needed anyway for what no VU1 program draws (path 2 and 3 sprites,
   UI, post effects) and as the fallback of level B, and it carries the texture cache, render target tracking and state
   translation every level uses.
2. Level B for the families that carry the frame: the field renderer (#46), the skinned renderer (#68), the character
   renderer (#42), then #59 and #91. Each `MSCAL` of a known program becomes a GPU draw from the VU1 memory; any other
   program runs as today and its packets go to level A.
3. Effects as native passes (depth of field, copies, fades, shadows).
4. Level C once the decompilation reaches RenderWare's render path.

### 3.3 Graphics APIs and the abstraction layer

Vulkan is the cross-platform backend (Windows and Linux; on a server without a GPU through Mesa's `lavapipe`, so that
screenshot tests run automatically). DirectX 12 is the Windows backend. Layers that could give both:

| | Own thin layer | SDL_gpu (SDL3) | bgfx | wgpu (WebGPU) |
|---|---|---|---|---|
| Backends | Vulkan + DX12, written here | Vulkan, DX12, Metal | Vulkan, DX11, DX12, GL, Metal | Vulkan, DX12, Metal, GL |
| New dependency | None at run time | None: SDL 3.4.10 is pinned already (`cmake/deps.cmake`) | Yes (bgfx, bx, bimg, its shader compiler) | Yes (a Rust-built library) |
| Dual-source blending (GS `As` up to 2.0 while `As` is stored) | Yes | No: `SDL_GPUBlendFactor` has no SRC1 factors (checked in SDL 3.4.10) | Not that I know (to check) | Optional feature (to check per backend) |
| Fragment interlock / ROV (exact GS blending, `DATE`) | Yes where the hardware has it | No | No | No |
| Reading the frame buffer being drawn (GS feedback) | Yes (barriers, input attachments) | No | Limited | No |
| `lavapipe` | Yes | Yes (Vulkan backend) | Yes | Yes |
| Work | Two backends (about 2-3 k lines each) | Smallest | Medium | Medium |

The level A path needs the GS features in the lower rows; levels B and C would not. Chosen ([Decisions](#decisions) 1):
an own thin layer sized to what the renderer uses (textures, buffers, pipelines, render passes, readback), Vulkan
first because the work moves to Linux and `lavapipe` gives tests without a GPU, then DX12. SDL3 keeps the window and
input. SDL_gpu is the fallback choice if the layer turns out too costly, accepting approximations for GS-exact
blending.

Shaders: HLSL as the only source, compiled with DXC to SPIR-V (Vulkan) and DXIL (DX12) at build time (decision
2). Vulkan helpers (loader, memory allocator): the vendored ones plus an own loader (decision 3).

### 3.4 Data flow

- Today: EE builds VIF packets, VU1 (compiled) turns batches into GIF packets, the front end parses the GIF stream
  (side effects: `SIGNAL`, `FINISH`, `LABEL`, transfers, readbacks) and PCSX2's GS draws.
- Native: the front end keeps parsing the stream for its side effects. Level A takes the decoded primitives
  (`GSRasterBackend::Submit`, `BeginTransfer`/`UploadImage`, `LoadClut`) and records GPU commands. Level B hooks the VU1
  call: for a known program and entry it builds a draw from the VU1 memory and skips the program, then writes what the
  program would have left behind that the EE or a later run reads (VU1 memory, `vi` registers, the `TOP` buffer state).
  The GS side effects inside the VU1 packets (A+D writes such as `TEX0`, `FOGCOL`) are applied to the GS state the
  same way.
- The frame ends at the GS vsync (`GSRasterBackend::VSync`), where the native renderer presents.

### 3.5 VU1 programs to shaders

One vertex shader per family and stage key (0x3FF.y), with the variants (culling, list or strip, fog) as
specialisation constants:

- Static family (#46...): position by 0x3F0-0x3F3, lighting from the list at 0x3D4 (ambient, directional, point; the
  native routines of finding 006 are the reference), colour clamp and scale (0x3FB, 0x3FC), fog from w (0x3FD, 0x3FE),
  ST times Q. Clipping: the GPU's, with the guard band of 0x3FD/0x3FE as the viewport.
- Skinned family (#68...): the same plus four bone matrices per vertex from the bone blocks (rows 696-699).
- Strip restarts (`ADC`) become primitive restart in an index buffer.
- Each family is accepted only after its vertices match the program's output: `vu1_dump` gives that output for any
  recorded run (positions to 1/16 pixel, colours, ST, Q, fog). Done in Python for the field and skinned renderers
  (`vu1_layout.py check`, section 1.3).
- The microcode itself as a compute shader, bit for bit with the compiled VU1 code, and why speed needs per-vertex
  kernels: [finding 016](016-vu1-gpu.md).

### 3.6 Texture cache

- The game uploads every texture every frame (1.2 MB in the garden), as 32/16-bit images that are read as 4/8-bit
  indexed textures. Keep a CPU model of GS memory (like the front end's), decode on use, and cache the decoded texture
  by (`TBP0`, `TBW`, `PSM`, size, `CBP`, `CPSM`, `CSA`, `TEXA`) with a hash of the source pages: an unchanged upload
  invalidates nothing.
- Decode indexed textures to RGBA8 on the CPU or in a compute shader (the swizzle tables are in the runtime's
  `ps2_gs_psmt4.h`/`ps2_gs_psmt8.h`/`ps2_gs_psmct32.h`); filter after the palette lookup, as the GS does.
- Frame buffers and the Z buffer used as textures (section 1.5) are render targets, not memory: the cache tracks
  which GS pages each render target owns and hands the target instead of decoding memory. The depth-as-palette case is
  replaced by the effect pass (3.8) at level B; at level A it needs a conversion shader (Z16S bytes through the CLUT).

### 3.7 Blending, alpha test and Z

- `(Cs-Cd)*As+Cd` with `As` 0-0x80 = 0-1 but up to 0xFF (2.0) and `As` itself stored: dual-source blending (factor
  `As/128` in the second output, alpha in the first); above 1.0 the hardware clamps the factor, so exactness needs
  interlock/ROV or a fallback.
- Alpha test with `AFAIL` "frame buffer only": with blending by `As`, a failing pixel (alpha < 1) changes nothing; a
  discard is exact for the garden's draws. Other `AFAIL` modes need two passes.
- `FBA`: the stored alpha is `max(As, 0x80)`. `FBMSK`: write masks (whole channels here).
- Z: Z16S here; store depth as `z / 65536` in D32F, compare greater-or-equal; Z masks map to depth writes.
- Destination alpha (`Ad`) blending and `DATE` appear only in the post effects; native passes replace them.

### 3.8 Render targets and post effects

- Track GS frame buffers by `FBP`/`FBW`/`PSM` (0x70 main, 0x1AB and 0x1C7 half and quarter, 0x1E3 the copy, 0xE0 the Z
  buffer) as GPU targets at the output scale.
- Depth of field: one pass that maps depth to blur strength through the game's 256-entry CLUT (read from GS memory at
  0x3FE0 each frame), then the blur at the output resolution. Decide the mapping from the dumps (which Z byte each
  sprite reads).
- Copies, fades and screen flashes: full-screen passes from the GS registers of their sprites.

### 3.9 Living with PCSX2's GS

- PCSX2's GS stays the default until the native renderer covers a scene, and the per-frame fallback: a hotkey and a
  setting choose the renderer; both can run at once (PCSX2 keeps taking the raw GIF stream) for a side-by-side view.
- Comparison: the GS recording and the native renderer draw the same frame; the test compares the native image with
  PCSX2's (or the port's software GS) at 1x per scene, headless (`lavapipe` with PCSX2's software renderer on the
  server). The long-term low-level GS (separate plan) can use the same recordings.
- No mixing inside a frame: a frame is drawn by one renderer, so a program unknown to level B goes through level A of
  the native renderer, not through PCSX2.

### 3.10 Upscaling, widescreen, 60 and 120 fps

- Upscaling: level B draws from float positions, so any scale; level A has 1/16 pixel precision (enough for about 4x).
  Effects sized for 512 x 448 (the blur's sprite strips) must be native passes to stay clean.
- Widescreen: at level B the projection (0x3F0-0x3F3, 0x3F7) can be widened and the guard band adjusted; culling done
  by the game on the EE side may still cut objects at the old edges.
- 60 fps: the garden frame took two fields; whether the game logic also runs at 30 Hz there is not known yet.
- 120 fps: draw-level interpolation between two game frames (match draws by their batch's source address, texture and
  program; interpolate the matrices at 0x3D0/0x3F0 and the bones), at level B; reliable only at level C.

### 3.11 Risks

- Programs and GS tricks of scenes not dumped yet (battle, world map, skits, menus, movies): the catalogue covers only
  two scenes.
- Level B must leave VU1 memory and registers as the program would; a program that keeps state between runs (the
  field renderer's `JR vi15` continuation, finding 006) needs care.
- GS side effects (`SIGNAL`, `FINISH`, `LABEL`, readbacks) must keep working: the front end keeps parsing.
- Blending above 1.0 and feedback cases without interlock/ROV support (whether Mesa's `lavapipe` exposes fragment
  interlock is still to be checked).
- The texture cache has to cope with 1.2 MB of uploads a frame without decoding them again.
- Two renderers at once cost GPU time; the comparison mode is for testing.

### 3.12 Stages and estimated work

Focused days, each plus or minus half:

| Stage | Work | Days |
|---|---|---|
| 0 | Tools and catalogue (this document) | done |
| 1 | Own layer + Vulkan backend, headless `lavapipe` tests, level A for the game's subset, texture cache, render targets | 10-15 |
| 2 | Level B: static, skinned and character families, checked vertex by vertex against `vu1_dump` | 10-15 |
| 3 | Native effects: depth of field, copies, fades, shadows, particles | 5-10 |
| 4 | DirectX 12 backend | 5-8 |
| 5 | Other scenes (battle, world map, skits, menus, movie overlays) | 10-20 |
| 6 | Upscaling and widescreen polish | 3-5 |
| 7 | 120 fps interpolation | 15-30, high risk |
| 8 | Level C (after decompilation) | months |

### 3.13 First prototype (done 2026-11-02)

`src/render/`, level A in small (sections 3.3-3.8):

- `render_device.h`: the layer. Textures, the two targets of a frame, pipelines from a 16-bit key (blend factors and
  operation, colour mask, depth test and write), draws with 64 bytes of push/root constants, readback. Backends:
  `vk/vk_device.cpp` (Vulkan 1.3, dynamic rendering, dual-source blending, VMA, the loader opened at run time, no
  surface) and `d3d12/d3d12_device.cpp` (root constants plus one SRV table, a pipeline state per key, D3D12MA, WARP when
  no adapter works).
- `gs_draw.hlsl`: one source with `vs`, `ps` (fixed-function) and `ps_exact`; DXC makes SPIR-V (`-fvk-invert-y`) and
  signed DXIL headers at build time.
- `gs_memory.*`: GS memory, the CLUT buffer (CLD 0-7, CSM1/CSM2, CSA) and texture decoding (CT32/24/16/16S, T8, T4,
  T8H, T4HL, T4HH, Z formats).
- `gs_renderer.*`: per batch GS state to draws. XYOFFSET; scissor at the output scale; ZTE/ZTST/ZMSK with the depth the
  pixel shader writes as the Z buffer format's integer (D32F target); FBMSK by whole channels; the alpha test, AFAIL by
  an inverted second pass; blending `((A - B) * C >> 7) + D` through dual-source blending with the GS's floor emulated
  (the source lowered by just under half a step); FBA; fog; TFX/TCC; textures read with `Load` and filtered in the shader
  the way the port's GS does (REGION_CLAMP/REGION_REPEAT exact). The GS samples pixels at integer positions, so
  positions move by half a pixel; at 3x every GS pixel becomes 3 x 3 samples around it.
- `tools/render_proto.cpp`: the headless driver (`--batches`, `--textures` for debugging; `--vu1`/`--runs` for level B,
  its trace loader finds the build's run state size by itself). The comparison driver
  `proto.py` builds it in a side build folder, runs it at 1x and 3x and writes the images.

Two modes. Fixed-function (`--fixed`): blending by dual-source with the GS's floor emulated, depth by the depth
test, the alpha test's AFAIL by a second pass. Exact (default where the GPU has it): `ps_exact` does the GS's pixel
operations itself on 32-bit integer targets (the frame buffer pixel and the Z integer) inside the critical section of
fragment shader interlock (Vulkan; DXC turns the HLSL rasterizer-ordered views into `SPV_EXT_fragment_shader_interlock`)
or ROVs (Direct3D 12): alpha test with every AFAIL, DATE, Z test and write, `((A - B) * C >> 7) + D` in integers,
PABE, COLCLAMP, FBA, FBMSK per bit, 24-bit frame buffers.

Garden frame (`garden2`, checkpoints 1-2, batches 16-22,303: 22,288 triangles, 239 CLUT loads), Mesa lavapipe:

| Scale, mode | Draws | Textures | PSNR vs the GS (1x) | Mean difference | Off by >8 | Off by >32 | Z equal |
|---|---|---|---|---|---|---|---|
| 1x exact | 659 | 21 | 46.09 dB | 0.92 | 0.001% | 0 | 99.963% |
| 3x exact | 659 | 21 | 39.45 dB (box-filtered to 1x) | 1.43 | 2.6% | 0.07% | 99.963% (centre samples) |
| 1x exact, software-GS rounding | 659 | 21 | 62.77 dB | 0.03 | 0.001% | 0 | 99.972% |
| 1x fixed-function | 1,218 | 21 | 46.11 dB | 0.93 | 0.001% | 0 | 99.963% |
| 1x fixed-function, software-GS rounding | 1,218 | 21 | 49.88 dB | 0.62 | 0.001% | 0 | 99.963% |

- A texture is decoded with the CLUT buffer of its own batches. `4598` writes TEX0_1 and TEX0_2 (both CLD 1) before
  its two passes; decoding when a draw ended gave the first pass the second pass's palette (23.6 dB before the fix).
  The renderer resolves a draw's texture when the draw starts and starts a new draw after a CLUT load.
- The difference left at 46 dB is the reference's: the port's software GS sums barycentric weights in float and
  truncates, so a Gouraud colour or fog value that is the same integer at every vertex often lands one lower (+1 to +3
  per channel in most pixels, the same over a whole triangle). Truncating the same way (`--sw-rounding`, 1/512 below)
  takes exact mode to 62.8 dB: everything else (texture decoding and filtering, texture function, fog, alpha test,
  blending, Z) agrees to a mean of 0.03 per channel. The GS itself interpolates in fixed point, so the default stays
  without that rounding. PCSX2's GS is not integer-exact either (interpolated colours not truncated, fog through
  `lerp`).
- Fixed-function mode is 13 dB below exact mode with the same rounding (49.9 against 62.8): the GPU's blend rounds,
  and the floor emulation (the source lowered by just under half a step) only approximates it.
- Not covered yet: dithering, frame formats other than CT32/CT24, points and lines, GS memory writes between the
  checkpoints (uploads, transfers); in fixed-function mode also DATE, PABE, COLCLAMP 0, partial FBMSK, the Ad factor and
  coefficients above 1 (counted per draw when used).

Level B (`--vu1 <f.v1t> --runs <runs.txt>`): the runs `vu1_layout.py plan` lists are drawn by `vs_vu1` from their VU
memory, with the GS state of their first primitive, and stand for their primitives. Positions snap to 1/16 pixel at 1x
(`FTOI4`, to compare with the GS) and keep their float precision at other scales. Batches the program clips at its
guard band (just outside the screen) are drawn whole and cut by the scissor; batches with a vertex in front of the
program's near plane (`-w <= 0x3FE.z * w + 0x3FD.z <= w`: w 150 to 27,423 here) stay on level A, because the
program's clipper recomputes Z, fog and colour at its new vertices. The vertex shader divides by w itself: with
homogeneous positions lavapipe's clipper interpolated the noperspective inputs differently at the new vertices it
made (the shadow of run 189 came out blue), and every level B vertex is in front of the camera anyway.

| Scale, mode | Level B | Draws | PSNR vs the GS (1x) | Mean difference | Off by >8 | Z within one step |
|---|---|---|---|---|---|---|
| 1x exact | 385 runs, 17,753 GS triangles | 657 | 45.85 dB | 0.93 | 0.014% | 99.96% |
| 3x exact | 385 runs | 657 | 39.37 dB | 1.44 | 2.7% | 99.8% (float positions) |
| 1x exact, software-GS rounding | 385 runs | 657 | 56.60 dB | 0.05 | 0.013% | 99.96% |
| 1x exact, software-GS rounding, unclipped batches only | 263 runs, 13,518 GS triangles | 755 | 62.77 dB | 0.03 | 0.001% | 99.97% |

The rest of the difference (56.6 against 62.8 dB) is at the screen's edges, where the program clips at its guard band
and computes its new vertices' values, and level B interpolates over the whole triangle instead.

### 3.14 Scenes (decision 5)

Recorded with the Linux toa (`record.py`, finding 012): one field from a save state, compared from the field's start
(or the first checkpoint) to the end of its longest stretch of draws without GS memory writes. `render_proto` now
also replays transfers (host to local and local to local into `GSMemory`, textures decoded again after a write),
`ClearFramebuffer` (as a sprite without Z) and single pixel writes, counts writes into the drawn frame or Z buffer
(not on the GPU targets), and takes the frame's size from the scissor most of its draws use.

| Scene | State | Range | Draws (GS triangles) | Level A | Level A, software-GS rounding | Level B triangles | Level B |
|---|---|---|---|---|---|---|---|
| Garden (VU1 draws only) | garden-bridge | checkpoints 137-22701 | 22,288 | 46.09 dB | 62.77 dB | about 19,070 | 45.78 dB |
| Battle | battle-2 | field start to command 9958 | 9,668 | 46.93 dB | 74.04 dB | 6,043 | 46.91 dB (69.20) |
| Camp menu | resume-2033 | the whole field (109 transfers replayed) | 592 | 28.87 dB | 67.10 dB | none (2D) | - |
| World map | resume-2033, Circle twice | the whole field (to command 27299) | 26,660 | 46.89 dB | 73.25 dB | none (`f997`, `6f71`, `fb46` not modelled) | - |
| Arcade minigame (title) | minigame-arcade | the whole field | 74 | 37.94 dB | 79.84 dB | none (2D) | - |
| Poker minigame | minigame-poker | the whole field | 96 | 30.44 dB | 64.29 dB | none (2D) | - |

No pixel is off by more than 8 in any scene but 0.001% of the garden's (its edges, section 3.13). The three 2D
screens stay under the aim of 40 dB, and the gap is explained: all three end with the same brightening pass, which
multiplies the software GS's rounding (below); with that rounding they agree to 64-80 dB. The 2D screens' longest
stretches without GS memory writes are short (18 draws: they upload images every frame), so they are compared over
the whole first field from run 1's recording (`f1.gsr`, checkpoints 0 to 1), with the transfers replayed.

The camp menu ends with a brightening pass that reads the frame buffer as a texture (`TBP0` 0 = `FBP` 0, CT32, the
screen's own pixels at 1:1) with `(Cd - 0) * As + Cs`, As 63, drawn twice; the second pass reads the first one's
result (x 2.2 in all). Two renderer changes came from it: a texture that overlaps the frame or Z buffer being drawn
is now read from the GPU targets, copied back into GS memory first (each sample of a GS pixel's centre at an upscale),
and such a draw takes one batch at a time, as the GS reads its memory as it is when each primitive is drawn (TEXFLUSH
ends a draw too). Without that the menu came out at 0.79 of the GS's brightness (10.5 dB). The 29 dB left is the
software GS's rounding again, multiplied by the pass: with that rounding the menu agrees to 67.1 dB and no pixel
differs by more than 8. Whether a texture overlaps the targets is decided page by page (8 KB pages of each format's
own shape): a cruder estimate copied the targets back 989 times in the world map for nothing.

The world map comes from the same state with the menu closed (`record.py --pad 60:circle,140:circle`, presses at
fields after the state's counter, the same in both runs); its whole first field has no GS memory write. A
conversation skit is not recorded: no state shows one yet (the overlay the port calls SKIT holds the minigames,
`skit-hle` found; talking to Ramdas in `entrance-hall` started nothing).

In the battle, every draw of the field goes into the frame buffer at 0x70 with no GS memory write until two uploads
near its end, which continue a transfer started before the recording: a whole-field comparison would need it, the
stretch before it does not. No pixel is off by more than 8 at 1x in either scene.

Windows run (DirectX 12 and Vulkan on the user's GPU), from `port\` after the server built it
(`sh tools/build.sh --no-generate render_proto`):

```
scp <build-host>:toa/build-clang/bin/render_proto.exe build\bin-clang\
build\bin-clang\render_proto.exe tools\local\render-native\state\dump\garden2\f.gsr build\proto-d3d12 --backend d3d12
build\bin-clang\render_proto.exe tools\local\render-native\state\dump\garden2\f.gsr build\proto-vk --backend vulkan
```

Each prints the device, counts, mode (exact where the GPU has ROVs / fragment shader interlock, `--fixed` for the
other path), PSNR and Z agreement and writes `build\proto-*_*.png` and `.json` (game data: keep them local). Level B
on the PC as well (the run list comes from the server):

```
scp <build-host>:toa/port/tools/local/render-native/state/dump/garden2/runs.txt tools\local\render-native\state\dump\garden2\
build\bin-clang\render_proto.exe tools\local\render-native\state\dump\garden2\f.gsr build\proto-d3d12-b --backend d3d12 --vu1 tools\local\render-native\state\dump\garden2\f.v1t --runs tools\local\render-native\state\dump\garden2\runs.txt
```

### 3.15 Level A in the game (task A, 2026-11-02)

`src/render/gs_native_backend.cpp` is a `GSRasterBackend` for `PS2X_GS_RENDERER=native-vk`, experimental
(`[Display] Renderer=native-vk` in toa.ini, edited by hand, maps there; the launcher offers pcsx2 and builtin only
until the back end is fit for play; DirectX 12 will be `native-dx12`). `main.cpp` registers it with
`GSThreadedBackend::SetFactory` (`TOA_NATIVE_RENDERER`, defined where `toa_render_backend` builds), which
`MakeDefault` asks first; for any other value it returns nothing and the choice is as before. It wraps the port's CPU
GS (`GSCpuBackend`), which keeps doing all of its work and stays the authority on GS memory: readbacks by the game,
local-to-host transfers, `SnapshotVram` and save states come from it, so the game runs exactly as with `nativo`, and
the back end costs the software GS plus Vulkan. A GPU-authoritative path (readbacks served from the targets, no
software GS) is a later step. Every batch, CLUT load, transfer, clear and VRAM write also
goes to the renderer, which keeps its own copy of GS memory (`GSMemory`, loaded from the CPU GS's at start and at a
save-state load). `Present` merges the two read circuits like `GSCpuBackend::PresentFromLocalMemory`, each GS pixel's
`PS2X_GS_SCALE` x `PS2X_GS_SCALE` samples taken from the displayed frame buffer's GPU target. The `GSThreadedBackend`
worker runs it, so the device sees one thread. A device that fails at start falls back to the built-in GS; an error
later is logged once and the CPU GS's frames are shown from then on.

What the renderer needed for whole fields instead of one stretch of one target:

- Render targets (`GSRenderer`): every frame buffer and Z buffer drawn into is a GPU target keyed by base, width and
  format (CT24 shares CT32's), as wide as FBW and as tall as its draws reached, grown by whole pages. Every 8 KB page
  belongs to at most one target. A target's dirty pages (drawn since they were last copied back) go back into GS memory
  before anything reads them through it (a texture, a CLUT load, a transfer's source, another target on the same
  pages), read back as the rectangle of those pages only; a write through GS memory drops the targets on its pages.
  Draws that read their own target are one batch a draw (section 3.13). Garden's bloom passes ping-pong strip by strip
  between two small targets: whole-target syncs cost 1,121 read-backs and 0.8 s a field, page-granular ones 42 and 8 ms.
- Textures are cached by their registers, palette and the write count of their own pages (not of all of memory), and
  dropped after 120 fields unused; targets after 600 fields.
- The Vulkan device recycles descriptor sets of textures, targets and VU buffers that went, and keys exact mode's
  target sets by (colour, depth) pair; the DirectX 12 device recycles its SRV, RTV and DSV slots. Both read back a
  rectangle (`Device::readback(target, area, out)`).
- A renderer bug found on the way: sprites interpolated S, T and Q from the two vertices' mixed corners; the GS goes
  linearly from one vertex's S/Q, T/Q to the other's (the world map's sky, 37.2 to 61.8 dB with the CPU GS's rounding).
- And one the game found: a primitive ending at row y was taken to reach row y, so 448-row frame buffers became
  480-row targets on the other frame buffer's and the Z buffer's pages, which then dropped each other every field
  (fields showed black where the CPU GS had the clear colour; gone with the fix). The GS samples at integer
  positions: rows below ceil(y).

`native_replay` (`render-native`) replays a recording through the back end without the game and
presents every field it marks. Whole fields at 1x (3x within 0.2 dB, box-filtered), against the CPU GS from the same
recording:

| Scene | dB | With the CPU GS's rounding |
|---|---|---|
| garden | 32.50 | 56.66 |
| battle | 33.54 | 69.43 |
| world map | 33.59 | 61.81 |
| camp menu | 28.92 | 68.27 |
| arcade | 38.13 | 80.35 |
| poker | 30.50 | 65.94 |

The gap to the stretches of section 3.14 (46 dB) is the full-screen brighten and bloom passes at the end of a field,
which amplify the CPU GS's truncated Gouraud colour; with its rounding every scene is above 56 dB.

In the game (2026-11-02, Linux test setup, lavapipe, 1x): every regression state run through `regress.py` with
`PS2X_GS_RENDERER=native-vk` (`ingame.py`, local), each presented field compared with the CPU GS's frame of the same
moment (`PS2X_NATIVE_COMPARE`). No crash and no new problem line (resume-1747's seven VU1 lines and the world map's
one come with `nativo` as well). EE speed with native-vk, with the CPU GS alone (`nativo`) and with PCSX2's GS (the
baseline) on the server:

| State | Fields compared | Against the CPU GS, median / lowest dB | EE speed: native-vk / nativo / PCSX2 |
|---|---|---|---|
| battle-2 | 124 | 51.0 / 33.2 | 23% / 30% / 55% |
| battle-tutorial | 130 | 43.0 / 20.0 | 13% / 27% / 52% |
| garden-bridge | 156 | 42.8 / 32.5 | 15% / 31% / 52% |
| luke-room-free | 178 | 41.4 / 28.9 | 35% / 47% / 74% |
| mansion-hall | 187 | 44.6 / 31.7 | 42% / 57% / 70% |
| menu-system | 23 | 99.0 / 29.0 | 25% / 37% / 57% |
| resume-1655 | 109 | 50.5 / 33.6 | 23% / 29% / 55% |
| resume-1704 | 121 | 50.6 / 32.7 | 23% / 28% / 52% |
| resume-1730 | 148 | 48.6 / 33.3 | 33% / 40% / 68% |
| resume-1747 | 194 | 26.6 / 26.6 | 12% / 27% / 44% |
| resume-1830-unlocked | 42 | 40.1 / 28.9 | 24% / 35% / 49% |
| resume-2033 | 44 | 40.1 / 28.9 | 24% / 35% / 66% |

Pictures of one moment both ways, next to PCSX2's last screenshot of the state, agree in every state (local:
`render-native/state/ingame/`). `regress.py`'s own screenshot check fails for native-vk in all 12
states, and for `nativo` in 11: it shoots at the baseline's image count, and on the server the CPU GS presents fewer
images a second than PCSX2's GS and native-vk fewer still, so its shots show earlier moments of the game (a camp menu
before its panels are drawn, a battle before its first frame). The reason is the present path: `Present` runs on the
GS worker after everything queued before it, and that worker rasterizes everything twice (CPU GS, then lavapipe), so
on the server native-vk keeps 44 to 83% of the CPU GS's speed. Next for speed: serve readbacks from the GPU targets and drop the
CPU GS (a GPU-authoritative back end), then the renderer on its own thread.

Limits, for later: at a scale above 1 a pass that reads its own frame buffer reads it through GS memory, at 1x: the
result is softer there, and along the edge between two of its primitives sub-samples of one GS pixel get the pass
twice (faint dotted seams in 3x shots of garden, battle and the world map). The fix is to sample the target on the GPU
at full resolution (a copy of the region, the shader's texel coordinates times the scale). A transfer into a target's
pages drops it, and the next draw takes its pages from GS memory at 1x. The CPU GS still rasterizes everything, so
the back end costs the CPU GS's time plus the renderer's: the step after this is to serve readbacks from the GPU
targets and leave the CPU GS out.

### 3.16 On a real GPU: Vulkan against DirectX 12, the lost device, speed (2026-11-02)

The first PC run (Windows, GTX 1650 with 4 GB; `build/pc-runs/pc-summary-2026-11-02.md`, files in
`render-native/state/pc/`): `render_proto` on garden2 at 1x drew 46.30 dB with DirectX 12 (no pixel off
by more than 8) and 35.29 dB with Vulkan (1.19% of pixels off by more than 8, 99.78% of Z values equal against 99.96%);
in the game at 3x native-vk ran at 1, 3 and 0% EE speed (garden-bridge, battle-2, resume-1747) where PCSX2's GS ran at
35, 78 and 44%, and resume-1747 lost the device (`VK_ERROR_DEVICE_LOST` at a submission; the CPU GS's frames from then
on).

**Vulkan against DirectX 12.** The difference is small blocks of wrong pixels, mostly darker, spread over the frame;
lavapipe and DirectX 12 draw it right. Both causes are in the SPIR-V DXC made of `ps_exact`'s rasterizer-ordered views:

- The two targets had no `Coherent` decoration. Fragment shader interlock orders the critical sections of fragments on
  one pixel, but it does not make one section's stores visible to the next one's loads: without `Coherent` a load may
  come from a cache line that still holds the pixel from before (NVIDIA's L1), which gives exactly such blocks.
  DirectX 12's ROVs are coherent by definition. The targets are `globallycoherent` now when DXC compiles for SPIR-V
  (`TARGET_COHERENT`), which it turns into `Coherent`; the DXIL is as before.
- `ps_exact` returned early (alpha test failed with AFAIL KEEP, DATE failed, Z test failed). DXC begins the interlock
  before the first access to a rasterizer-ordered view and ends it after the last, and on the KEEP path, which returned
  before any access, it put an `OpEndInvocationInterlockEXT` followed by an `OpBeginInvocationInterlockEXT`: an end
  without a begin and a begin that is never ended, undefined behaviour (order lost, or a hang). `ps_exact` has one path
  now: both targets are read once and written once (their own value again where the GS writes nothing), so every
  invocation begins and ends the interlock once, in the function's uniform control flow (checked in the disassembly).

Vulkan validation with synchronization validation on lavapipe (`validate.py`; the distro's `vulkan-validationlayers`
unpacked locally, no sudo) found one more error: the fixed-function `ps` uses `OpDemoteToHelperInvocation` (DXC's
`discard` for Vulkan 1.3) and the device did not enable `shaderDemoteToHelperInvocation` (every 1.3 device has it; now
enabled). The interlock fault is outside what the layers check (it is about each invocation's path). After the fixes
neither `render_proto` (1x, 3x) nor `native_replay` on the seven recordings (1x, 3x) gets a message, and the pictures
are as before on lavapipe: 46.09 and 39.45 dB, every replayed field the same PSNR.

**The lost device and the speed.** The in-game counters on lavapipe (`state/ingame/20261102-055119`, 1x) say what a
field costs the renderer: garden-bridge decodes 213 new textures and reads back 131 target rectangles a field,
resume-1747 162 and 84 and also makes and drops 24 targets, battle-2 23 and 29. Two things are cheap on lavapipe and
expensive on a real GPU:

- Textures piled up. A texture's key holds the write count of its pages, so every render-to-texture pass makes a new
  one each field, and the old ones stayed until 120 fields unused: 33,104 textures were kept at the end of
  garden-bridge, 31,605 in resume-1747. On lavapipe that is system memory; on a 4 GB GPU it is video memory, which
  Windows pages out and back in for submissions that use it, the likeliest cause of the lost device (a submission
  waiting on paging past Windows' two-second GPU timeout). Now a texture whose pages were written since goes at the end
  of the field (it can never be found again), and above 256 MB the least recently used go first.
- Every upload, every read-back and every frame was a submission of its own with a wait for it: about 500 GPU round
  trips a field in garden-bridge (213 uploads, 131 read-backs each after a submitted frame, the frames). On lavapipe a
  round trip is a function call; on Windows with a discrete GPU each one waits for the scheduler and the GPU to wake.
  The Vulkan device now records frames, uploads (into new images, in a command buffer submitted ahead of the frames)
  and read-back copies into one submission and submits it only when the CPU needs a result (a read-back), before a
  resource it uses goes, or when its vertex ring (32 MB) or its staging memory (64 MB) is full. garden2's stretch in
  `render_proto`: 2 round trips instead of 27 (22 texture and 2 target uploads, the frame, two read-backs). The DirectX 12 device still submits at every frame (it is not the game's
  device yet). Both devices count round trips and the time waited in them (`Device::counters()`): the back end's
  `[gs] native:` line has them, every 10 s now (a slow GPU path never reached 600 fields).

In the game on lavapipe afterwards (1x, `state/ingame/20261102-090723`): the pictures as before against the CPU GS
(garden-bridge 42.8 / 32.5 dB median / lowest, battle-2 50.1 / 33.2, resume-1747 26.6 / 26.6), 117 to 162 textures
kept (4 to 8 MB) instead of 2,863 to 33,104, and about one GPU round trip per read-back: 121 a field in garden-bridge,
28 in battle-2, 86 in resume-1747. The speed on the server is as before (13, 22 and 13%): on lavapipe round trips were
never the cost. The PC run with these fixes is still to come.

What a field still costs on a real GPU, largest first, and the fixes (none of them changes the architecture unless
said):

1. One round trip for every render-to-texture read: the target's pages are read back into GS memory, decoded on the
   CPU and uploaded again (28 to 121 a field). Fix: make such textures from the target on the GPU (a copy, or a
   format conversion and CLUT lookup in a shader), with no read-back unless the CPU itself reads those pages; that also
   samples the target at full resolution above 1x (no seams).
2. Target churn in resume-1747, about 24 targets made and dropped a field (`PS2X_NATIVE_DEBUG`): a 256 x 352 target at
   page 0x1b7 is dropped by every transfer into its pages and made again from GS memory, about 16 times a field; two
   256 x 224 targets (0x1ab, 0x1c7) grow 32 rows at a time, seven makes each per pass, two passes a field; the Z
   buffer at 0xe0 is used 512 and 256 pixels wide, and each drops the other. Every make at 3x fills and uploads nine
   times the pixels from the CPU, which is most of resume-1747's 0% on the PC. Fixes: a transfer refreshes a target's
   pages instead of dropping it, a growing target takes the draw's scissor height at once, targets are made at 1x and
   scaled on the GPU.
3. About 12,700 draws a field in garden-bridge (passes that read their own target are one batch a draw), each binding
   pipeline, descriptor sets and vertex buffer again: bind only what changed.
4. The CPU GS's own time: native-vk cannot be faster than `nativo` while the CPU GS stays the authority. Only the
   GPU-authoritative back end removes it (architecture: decision needed, see the Status), and it needs 1 first.

### 3.17 Target churn, draw state, textures from targets on the GPU (2026-11-02, stage 1 and A)

The coordinator's order (2026-11-02): the fixes that change no architecture first (stage 1), then textures made from
targets on the GPU with the CPU GS still the authority (A); the GPU-authoritative back end (B) after A, with a design
note first; a renderer thread of its own (C) is not taken.

Stage 1, target churn and draw state:

- A write through GS memory (a transfer, a VRAM write) no longer drops the targets on its pages. Their drawn pages
  there go back into GS memory first (a write may cover a page in part), then those pages are marked stale in the
  target and written into it from GS memory before the target is drawn or read again (`refresh`, page-row runs at 1x,
  `Device::writeTarget`). resume-1747's 256 x 352 target was made again about 16 times a field.
- A target is made at 1x and scaled up by the device (`writeTarget`; Vulkan: a nearest blit from a 1x copy on the
  GPU, the CPU only where a format does not blit), not filled at 3x on the CPU.
- A draw without Z into a frame buffer that lies inside a bigger target of the same layout (same width and format,
  whole page rows further down) draws into that target, its rows shifted (`findView`): the game draws one effect
  buffer as several views (pages 0x1ab, 0x1b7, 0x1c7 in resume-1747), which as targets of their own dropped each
  other.
- A target that has to grow goes as tall as the draw's scissor allows at once when no other target is there (it grew
  32 rows at a time, a copy back, a drop and a new target each). Not a new target: the game's scissors reach 2048
  rows, all of GS memory (tried first: a 512 x 2048 frame buffer target took every page and changed pictures).
- A draw reads its own output (one batch a draw) only when the texture's pages meet the pages its scissor lets it
  write (Z only when written), not anywhere in the target: garden's field went from 7,934 draws to 1,097.
- Pending batches are drawn before any read or write through GS memory (CLUT loads, transfers, VRAM writes, shown
  frames): a batch drawn after a transfer that should have followed it could otherwise land on its pages.
- The devices bind pipeline, descriptor sets, scissor and vertex buffer only when they change (vertices from one
  bound ring, each draw at its own first vertex).

A, textures from targets: when a draw's texture reads drawn pages of exactly one colour target in the texture's own
layout (CT32 or CT24 from a CT32 target, CT16 or CT16S from the same format; base on a page, the same width; the
texture may start above the target or reach below it), the texture is made on the GPU from that target
(`Device::copyTargetToTexture`; Vulkan: `gs_texels.hlsl`, a compute shader taking each GS pixel's centre sample, the
one a read-back takes, and converting it as `GSMemory::decodeTexture` does, TEXA included). Only the texels outside
the target come from GS memory. No read-back. Such textures are keyed by the target and a count of its changes and go
when it changes. Direct3D 12 makes them on the CPU (read-back, convert, write): it is not the game's device yet.
`PS2X_NATIVE_GPU_TEXTURES=0` turns A off for comparisons.

Checks (lavapipe): Vulkan validation with synchronization validation clean on `render_proto` (garden2, 1x, 3x) and on
`native_replay` over the seven recordings (1x, 3x, A on and off). Every replayed field has the same PSNR with A on and
off, and the same as before stage 1 at 1x and 3x. Per recording at 3x (draws, read-backs, targets made, dropped; GPU
round trips):

| Recording | Before stage 1 | Stage 1 | Stage 1 and A |
|---|---|---|---|
| garden | 7,934, 91, 17, 12 | 1,097, 81, 7, 2; 83 | 1,097, 62, 7, 2; 64 |
| battle | 497, 10, 3, 0 | 497, 10, 3, 0; 16 | 497, 4, 3, 0; 10 |
| camp menu | 550, 9, 3, 0 | 550, 9, 3, 0; 14 | 550, 2, 3, 0; 7 |
| arcade | 64, 9, 3, 0 | 64, 9, 3, 0; 13 | 64, 2, 3, 0; 6 |
| poker | 86, 9, 3, 0 | 86, 9, 3, 0; 13 | 86, 2, 3, 0; 6 |
| world map | 705, 4, 2, 0 | 705, 4, 2, 0; 6 | 705, 0, 2, 0; 2 |

What garden still reads back (`PS2X_NATIVE_DEBUG`): 56 of its 62 read-backs are PSMT8 textures reading the Z buffer
(an 8-bit view of Z, as a fog or depth effect would use), another layout than the target's: the GPU would have to
follow GS memory's swizzle for that (a GPU copy of GS memory, the step after B). In the game: see the Status (the
12 regression states with A off and on, from one copy of the build).

### 3.18 On the GTX 1650 after stage 1 and A; textures filled in place, read-backs at 1x, Direct3D 12 deferred (2026-11-02)

PC run (Windows session, `build/pc-runs/render/render-20261102-134240`; `toa.exe` 13:39:58 and `render_proto.exe`
09:57:32, both with stage 1 and A):

- `render_proto` garden2: Vulkan 46.30 dB at 1x (0% of pixels off by more than 8), 39.50 dB at 3x, the same as
  Direct3D 12 (Vulkan was 35.29 dB before the coherent targets): the blocks are gone. Vulkan 2 GPU round trips,
  Direct3D 12 29 (it still waited at every frame).
- toa, `native-vk` at 3x, 75 s from garden-bridge, battle-2, resume-1747: no lost device, no failed submission. EE
  speed over the last 25 s 4.8%, 6.7%, 3.1% (0 to 3% before). Per field: GPU round trips 110, 15, 35; time waiting
  for the GPU 60, 43, 69 ms; time in read-backs 105, 113, 124 ms; time making textures 226, 102, 531 ms.

So the round trips were no longer the cost; the CPU side of each texture and each read-back was. resume-1747 made
about 620 textures a field (380 of them from targets on the GPU), each a new image, view and descriptor, freed again a
field later: on lavapipe that costs about 0.2 ms a texture, on the NVIDIA driver about 0.9 ms. A read-back at 3x
brought nine samples back for each GS pixel the CPU keeps. A CPU profile on lavapipe (host-profile, resume-1747 at
3x) shows the GS worker is the thread the game waits for; lavapipe hides how the real driver splits its time, so the
PC run is the measure.

Changes (all behind `native-vk`; the default path is untouched):

- Textures are filled again in place. A texture's key no longer holds the write count of its pages or the version of
  the target it was made from: when either changed, the same image gets the new texels, in order with the draws
  (`Device::writeTarget` for the texels from GS memory, `copyTargetToTexture` for the target's part). GS memory is
  decoded only when its pages changed (or the target's area moved), not when only the target changed. Textures go
  after 120 unused fields, or at once when their target went.
- Read-backs of exact-mode targets at an upscale take each GS pixel's centre sample on the GPU (`gs_texels.hlsl` in
  raw mode into a 1x texture) and read only those back: 1/9 of the data at 3x.
- Direct3D 12 records like Vulkan: one command list for uploads, copies, frames and dispatches that goes to the GPU
  when the CPU needs a result (read-back) or when the vertex ring, the 64 MB of staging memory or the 2,048 transient
  views of a submission are full; freed resources and their descriptor slots wait for that submission (no wait per
  release, unlike Vulkan's drain). Each exact frame takes its own pair of target views (descriptors are read when
  the GPU runs the list), with a UAV barrier between frames. `copyTargetToTexture` is the same compute shader in
  DXIL (`gs_texels.hlsl` with `register` bindings, root constants b0, table u0-u1); the read-back-and-convert path
  stays as the fallback. `PS2X_GS_RENDERER=native-dx12` selects it in toa (Windows). Built with clang-cl, no
  warnings; not run yet.
- `render_device.h` has room for VU1 on the GPU (finding 016): compute pipelines over storage buffers, buffers a
  dispatch writes that a draw reads as `Draw::vu`. Interface only; no back end implements it yet.

Checks (lavapipe): Vulkan validation with synchronization validation clean over the seven recordings at 1x and 3x; a
first run flagged the samples texture (no `TRANSFER_SRC` usage on textures the GPU writes), fixed. Every replayed
field is byte-identical to the build before these changes (1x: 17 fields; 3x: 17 fields against the read-back path
with `PS2X_NATIVE_GPU_TEXTURES=0`). In the game at 3x on lavapipe, garden-bridge's texture time went from 59 to
21 ms a field; lavapipe's GPU time on the same CPU hides the read-back gain.

Then the read-backs themselves: garden's effect pass reads its Z16S buffer as PSMT8 textures, one 128 x 64 page each
(56 a field in the recording), and each read synced only its own page: a GPU round trip per page. A texture that reads
a target through GS memory now brings back all of that target's drawn pages at once. garden replay: 62 read-backs and
66 round trips to 7 and 9, every field byte-identical at 1x and 3x; in the game (lavapipe 1x) garden-bridge's round
trips per field 82 to 13 (battle-2 15, resume-1747 28, unchanged). `regress.py` with the defaults 12 of 12.

The 12 regression states on lavapipe at 1x, GPU round trips per field (A off = stage 1; A; A with textures filled in
place and 1x read-backs; then the whole-target sync): garden-bridge 151, 110, 82, 13; resume-1747 106, 26, 31, 28;
battle-2 35, 15, 15, 15; resume-1830-unlocked 134, 54, 54; luke-room-free 16, 7, 7. garden-bridge's median PSNR moved
(46.2, 42.8, 40.8 dB) only with which of the scene's six pictures the compared fields caught: every value in the later
runs is one of the earlier runs' values.

### 3.19 B0-B2: the CPU's reads of GS memory, shadow mode, and the Direct3D 12 upload path (2026-11-05)

The PC runs after A (GTX 1650, scale 3, `build/pc-runs/render/render-20261102-201947`, toa 18:42): `render_proto`
garden2 46.30 dB at 1x and 39.50 at 3x on both back ends with 2 round trips; in the game, per field (garden-bridge /
battle-2 / resume-1747), GPU round trips 12.8 / 14.9 / 25.0 on Vulkan and 12.4 / 14.7 / 29.3 on Direct3D 12 (garden
was about 110), EE 8.2 / 9.5 / 6.3 % and 6.9 / 9.2 / 5.1 %; no lost device, no failed submission, no fallback to the
CPU GS. The renderer's own CPU time on Vulkan is about 110 ms a field (waiting 30, read-backs 37-60, decoding 34-43),
against 16.7 ms a field at full speed: that, not the GPU, sets the speed. Order of the next steps from these numbers
(coordinator): B0-B4 (the GPU-authoritative back end), B5 GPU-side GS memory for textures (it removes the decoding,
the target read-backs and their waiting), then direct present (decision 6, which removes one read-back of the shown
frame and the OpenGL upload).

**Direct3D 12 decoding 3-4 times Vulkan's** (garden 136.8 against 42.9 ms a field, resume 155.9 against 39.4;
read-backs 71.1 / 86.2 against 39.9 / 36.9). The timed part that differs between the back ends is the device calls.
Direct3D 12's `writeTarget` filled its upload buffer texel by texel with a division per texel (Vulkan copies rows),
and every upload and read-back made, mapped and freed its own D3D12MA resource (Vulkan: VMA buffers mapped once). Now
one upload ring (64 MB, mapped once, free again after each submission; a bigger upload gets its own buffer) and one
read-back buffer (grown when needed) are kept, and texels go in whole rows (at a scale each source row is widened
once). The change only moves where the bytes are staged: the output must stay byte-identical (the next PC run
compares `render_proto`'s pictures with those of the 18:44 build). With `PS2X_NATIVE_VALIDATION=1` (in the game) or
`render_proto --debug` the Direct3D 12 debug layer's warnings and errors are printed on stderr after each submission
(before, they went only to a debugger); in the game the same variable turns on Vulkan's validation layer.

**B0, what the CPU reads.** `[gs] native:` lines now count the CPU's reads of GS memory (local-to-host transfers and
their bytes, local-to-local transfers, `ReadVram`, VRAM snapshots, state exports) and the time in the back end's
present (the shown frame read back and merged on the CPU). The 12 regression states on lavapipe: none at all while
the game plays. Only a save state reads GS memory (one snapshot and one export). So a GPU-authoritative back end
pays for CPU reads only when a state is saved; local-to-host transfers stay untested until a scene uses them.

**B1, the renderer answers them.** `GSRenderer::localToHost` (the transfer's bytes from GSMemory after the source
pages' targets came back, packed like `GSCpuBackend::PerformLocalToHostTransfer`), `readVram` and `syncAll` (every
target's drawn pages into GSMemory); `gpuPages()` says which pages came from the GPU since the last reset.

**B2, shadow mode** (`PS2X_NATIVE_REFERENCE=shadow`): the CPU GS stays the authority, and every CPU read is answered
by the renderer too and compared: transfer bytes and `ReadVram` values one by one; a VRAM snapshot page by page and,
per target, pixel by pixel in the target's format (RGB PSNR and the largest difference, alpha and Z separately); the
exported CLUT buffer. With a state saved 13 to 30 fields after the load (`PS2X_STATE_SAVE_AT=<field>:<file>`; the
field count comes from the loaded state: garden-bridge 38886, battle-2 25573, resume-1747 134339), in garden-bridge,
battle-2 and resume-1747: no page that no target drew differs; the CLUT buffer is equal; the Z buffer differs in 66
to 96 of 229,376 values (battle 7.7 %); the frame buffers differ in RGB as much as the shown field does (garden field
51: 32.4 dB in VRAM, 32.51 dB shown; that scene alternates between pictures at 46-47 and at 32.5 dB), alpha by at
most 1 there. The effect targets (256 x 224) are at 38-46 dB. `ingame.py` puts the shadow lines in its notes.

**B3, the renderer as the authority** (`PS2X_NATIVE_REFERENCE=0`): the CPU GS is skipped (no `Submit`, CLUT loads,
transfers or flushes reach it); local-to-host bytes, `ReadVram` and VRAM snapshots come from the renderer, the
transfer snapshot from GSMemory, and a save state carries the renderer's own CLUT and transfer state. `native_replay`
over the seven recordings at 1x and 3x (`b_check.sh`, 20 fields a scale): every field's native picture is
byte-identical to the tee run's, no renderer failure, no undrawn page differs in shadow mode. In the game (`ingame.py`,
lavapipe, 1x, the 12 regression states, 20 s each; `regress.py` fails every case in both modes because its baseline is
PCSX2's GS): EE speed with the CPU GS gone, against the tee run of the same day: garden-bridge 26 % (14), battle-2 55 %
(18), battle-tutorial 19 % (9), luke-room-free 74 % (13), mansion-hall 84 % (27), resume-1655 60 % (20), resume-1704
58 % (17), resume-1730 73 % (21), resume-1747 14 % (7), resume-1830 72 % (23), resume-2033 72 % (25), menu-system
37 % (15). The screenshots score against PCSX2's as in tee mode (13 to 23 dB, the frames differ in timing); present
takes 10 to 29 ms a field on lavapipe; no `native renderer:` failure line in any log; no CPU read of GS memory.

**B4, B the default** for native-vk and native-dx12: `PS2X_NATIVE_REFERENCE` unset or `0` is B, `1` the tee, `shadow`
the tee with the comparisons; `PS2X_NATIVE_COMPARE` needs the CPU GS, so without `PS2X_NATIVE_REFERENCE` it means `1`
(ingame.py and native_replay compare: they measure the tee unless given `0`). When the GPU path fails in B, the CPU
GS takes over from the renderer's GS memory after every target's drawn pages are brought back if the device still
works (`GSRenderer::rescue`), so only a lost device loses pages; `PS2X_NATIVE_FAIL_AT=<field>` tests it.
`b_check.sh` (`state/bcheck/20261105-150020`): tee and B byte-identical in all 7 recordings at 1x and 3x; a state
saved after field 0 and loaded again (`NATIVE_REPLAY_SWITCH`: B to B, B to tee, tee to B) gives back the saved VRAM
(0 pages differ) and CLUT buffer, with no renderer failure; with the GPU path failing after field 0 every drawn page
came back and the CPU GS's pictures equal the recording's (99 dB) or differ as drawn pages do (39-46 dB). After a
load the pictures are not byte-identical to an uninterrupted run even at 1x (garden2 field 2: 31.5 dB against the
CPU GS, uninterrupted 32.5): the renderer starts again from GS memory, as on every state load in the tee, so some of
its state is not in GS memory (to be found; not new with B). Vulkan validation with synchronization validation (validate.py, replays in B and in
the tee, 1x and 3x, `state/vvl/run-20261105-150144`): 28 runs clean. Still to do in the game once toa is rebuilt
with B4: ingame.py's 12 states without `PS2X_NATIVE_REFERENCE` (now B), `regress.py` with the defaults, and the PC
run (native-dx12 in B has run only through the shared code so far).

### 3.20 The back end's present cost and PS2X_NATIVE_DUMP (2026-11-06)

**PS2X_NATIVE_DUMP wrote nothing in B.** The dump lived only inside the comparison with the CPU GS
(`PS2X_NATIVE_COMPARE`), which since B4 runs only with `PS2X_NATIVE_REFERENCE=1`; in B (the default) no comparison
runs, so the variable did nothing and said nothing, and a failed write was silent too. Now the folder is made at start
(a `[gs] native: PS2X_NATIVE_DUMP=` line says what will be written, or why not), the first field and every 10th are
written as `last_native.ppm` with `last.txt` in every mode (with the comparison also `last_gs.ppm` and the fields under
20 dB, as before), and the first write and a failed one are logged.

**"ms presenting" split.** The PC's 140-152 ms a field is the back end's `compose`: no swapchain or vsync is in it (the
window's upload and vsync are the host's, outside the back end). It is now reported as other targets read back into GS
memory for the shown frame, the shown frame's read-back (and the part of it the CPU waited for the GPU: the whole
field's work goes to the GPU only then, one submission), and the CPU merge of the read circuits (ingame.py shows the
split). On lavapipe at 3x per recording (sums over the recording's fields, B mode, before -> after, pictures
byte-identical in all 14 cases at 1x and 3x): the merge took 22-39 ms a field (a lambda with divisions per output
pixel, a fresh 10 MB read-back buffer and source copy each field) and now 7-11; the read-back is almost all waiting
for the GPU; other targets read back 0. Sum at 3x 1566 -> 1009 ms. Cuts: per-column / per-row tables instead of per-pixel
division, rows of display colours, a branch-free merge loop that vectorizes (the division by 255 replaced by an
equal shift form, checked over all 2^24 inputs), the read-back vectors kept between fields, and Vulkan's read-back host
buffer kept (Direct3D 12 already kept its). What remains is the GPU wait: with one submission a field the GPU starts
only when the frame is read back. Removing it needs submissions that do not wait (the GPU drawing while the EE runs)
and a present that does not read back the field it just drew (decision 6); that is a device-layer change, put to the
coordinator.

### 3.21 Title screen speckles: PATH3 masked FIFO released all at once (2026-11-06, fixed 2026-11-11)

The title screen's 3D background (map 648) has cyan/magenta speckles and posterized floor, carpet and shelves, and a
dark window, with PCSX2's GS and native-vk alike, so GS memory already holds the wrong data. `tex_dump` (render-native
skill) over a title recording shows why: the textures drawn first (T8 512x512 at TBP 0x2d80, 0x31a0, 0x35c0) are
mixed with later uploads. All 31 uploads of the field (records 17-77, texture + CLUT pairs into overlapping GS
memory) reach the GS before its first draw (record 84).

The game's way (cmd 0x21 in FUN_001a37d8): wait idle, write MSKPATH3 1 to the VIF1 FIFO, GIF_MODE IMT, kick one GIF
chain with all uploads (2.86 MB, held by the mask), then the VIF1 chain, whose list opens the mask once per texture
(MSKPATH3 0 followed by MSKPATH3 1, FLUSH/DIRECT/FLUSHA around it, FUN_001a3fb8/001a4b28/001a5db0) with the draws using
that texture after it. The GIF lets one packet (up to EOP) through per window. gdb on the Linux game
(`path3_gdb.py`) confirmed: chain of 16 EOP packets against 17 mask windows, chain of 12 against 13, draws between
the windows. The port queues the chain as one entry and `flushMaskedPath3Packets` releases it whole at the first
MSKPATH3 0.

Fix (applied to main 2026-11-11, no PC test yet): `ps2_path3_fifo.h` (new) splits the masked FIFO by GIF packet
with a tag walk over every PATH3 submission, releases one packet per MSKPATH3 1->0, and releases leftovers ahead of
the next masked chain, on VIF1 reset and on an unmasked PATH3 submission. The native GIF fast paths refuse while the
FIFO is not empty or the walk is inside a packet. It works with and without PS2X_MTVU (the walk runs on the thread
that runs PATH3 and the VIF1 interpreter). The walk state lives in a side table keyed by the PS2Memory, so
`ps2_memory.h` is unchanged; `walkOf()` is lock-free after the first use (atomic last-slot cache). Main hashes:
`ps2_memory.cpp` b9e9ecd7, `ps2_vif1_interpreter.cpp` 79030ad6, `ps2_save_state.cpp` e2835f45, `ps2_path3_fifo.h`
9cf88bd3; Linux exe da262412fb64.

`PS2X_PATH3_STATS=1` prints a cumulative `[path3-stats]` line every 5 s: per fast path (image, packed) the calls and
refusals by reason (async, nomem, masked, fifo, walk, arbiter, taken), then the submits (unmasked, masked) and the
releases (releaseOne, releaseAll). On the 6 fps_matrix scenes: fast paths calls=0, masked submits 71-1873, releaseOne
up to 72k per run (engeve about 1200/s), unmasked submits 2.

Tests (Linux, a snapshot, A' = tree before, B'' = the fix):
- Title (`render-native/path3_title.py`, same game frames): A' shows the speckles, B'' is clean (`title/side-B-04s.png`).
- Regression vs baseline-linux-gf, MTVU on and off: 11/12. resume-1655 passes on a re-run (host load);
  battle-tutorial fails in A' too (baseline noise). 0 log problems, 0 new VU1 code.
- Main exe da262412 (11-11): regression 11/12 with MTVU off and on (only battle-tutorial; resume-1747 off and
  garden-bridge on pass on the second run), 0 problems, 0 new VU1. Title clean
  (`path3-opt-20261110/title-main2/M/shot-11s.png`; that run's A' did not load on the busy host).
- Speed (`host-profile/mtvu_matrix.py`, two ABBA passes, `render-native/path3_ab_summary.py`): both on a busy host
  (idle 10-39 %), so not clean; pass 2 EE B'' vs A' -5.3..+5.3 %, B'' faster in 9/12. The first, unoptimised diff
  (global mutex in walkOf) looked 1-9 % slower on one quiet pair; the counters show the fast paths are not used, so
  the remaining cost is the per-packet emit.

## Decisions

Taken by the user on 2026-11-01 ("Setujui semua", relayed by the coordinating session), from the options below:

1. Abstraction layer: A, an own thin layer (Vulkan first, then DirectX 12): GS-exact blending and feedback need
   dual-source blending and interlock, which SDL_gpu, bgfx and wgpu do not offer everywhere.
2. Shader toolchain: A, HLSL compiled by DXC to SPIR-V and DXIL at build time. Pinned in `cmake/deps.cmake`: DXC
   v1.9.2609's Linux build (13 MB; its `lib/libdxil.so` signs the DXIL), run on the build host.
3. Vulkan helpers: A, the Vulkan headers, VMA and D3D12MA `thirdparty/pcsx2` vendors, and an own small loader in
   PCSX2's style (`vk_device.cpp`; dynamic loading is needed on Windows anyway). No new dependency.
4. Interception plan: B, level B on top of level A (C later). The first prototype is level A.

5. Into the game (coordinator, for the user, 2026-11-02): first more evidence offline - record battle, world map, a
   skit and the camp menu with the Linux toa (finding 012) and compare them at level A, and level B where it applies,
   aiming at about 40 dB or better against the GS for every scene with no missing draws and every gap explained, plus
   the `dfcc` and `ee0b` models. Then level A inside toa: the Vulkan backend as a `GSRasterBackend` behind a setting,
   PCSX2's GS staying the default, once that evidence holds and 012 says the platform layer is settled; the
   backend-selection edit kept minimal and announced to the coordinator first. The PC run of the DirectX 12 backend
   gates only making DirectX 12 selectable. Level B after level A. Recordings are game data: local only.

6. Present path (the user, 2026-11-05, option B): after the GPU-authoritative back end, the game presents through
   its own swapchain in an SDL3 window (Vulkan `VK_KHR_swapchain`; DXGI flip model for DirectX 12), with no read-back
   and no OpenGL. Section 3.3 planned "SDL3 keeps the window and input"; it was not carried out: the window is still
   raylib's (GLFW, OpenGL 3.3; SDL3 reads only the controllers), and every renderer hands over a CPU frame each field
   (`UpdateTexture`, `DrawTexturePro` in `ps2_runtime.cpp`). So native-vk and native-dx12 read each field back and
   upload it to OpenGL again (about 10 MB each way at 3x), and overlays such as RTSS report OpenGL. Plan: the CRTC
   merge as a GPU pass that writes the swapchain image; renderers with CPU frames (PCSX2's GS, the CPU GS) upload
   into the same swapchain; audio output, keyboard and the OSD move from raylib to SDL3 too; raylib stays behind an
   env fallback until the new path matches it, then goes. Weighed: A keep the raylib window (read-back and upload
   stay), C share Vulkan / D3D12 memory with OpenGL (no read-back, but still OpenGL, vendor extensions, fragile).

Options that were weighed: layer A own / B SDL_gpu / C bgfx / D wgpu (section 3.3); shaders A HLSL + DXC / B GLSL +
glslang + SPIRV-Cross / C Slang (which needs DXC for DXIL anyway); helpers A vendored / B volk + VMA / C plain loader
and own allocator; interception A level A only / B level B on top of A / C level C first (section 3.2).

### fight-231 fade: compare-knob fix and known residue (2026-11-20)
`PS2X_NATIVE_SW_ROUNDING=1` copied the CPU GS's float Gouraud truncation also onto sprites and flat-shaded primitives, which the CPU GS does not interpolate. A sprite with FBA and a constant alpha of 128 wrote 0xFD instead of 0xFF into the offscreen target (fbp 0x1b6, a 256x256 copy of the shown frame buffer); the full-screen blend after it made fields 37-60 of the recording about 4/255 darker. Fixed in `gs_renderer.cpp` (flag only for interpolated colour); the recording went from a minimum of 25.5 to 40.2 dB, mean difference -3.9 to -0.07, no other recording lower, four higher.
Known residue: fields 38-49 stay at 40-44 dB. Per frame about 300 pixels (0.13 %) differ by more than 32 levels, 68 % of the squared error, in x 28-390, y 206-447; the rest is texture filtering and edge rounding as in the other scenes. Ruled out: a global shift (mean -0.07), the merge of the two circuits (both show the same buffer), the offscreen target's colour (alpha was the difference). Not examined: which draws those 300 pixels come from. Method that found it: a recording with `PS2X_GS_RECORD_CHECKPOINTS` every 250 commands, replay with `PS2X_NATIVE_REFERENCE=0` (the renderer's own GS memory; with the default the snapshot is the CPU GS's and "0 pages differ" says nothing), dump of both memories per checkpoint, first checkpoint where the frame buffer leaves the recording, then the offscreen target's alpha pairs.

### Haze on native-vk at Scale 3 (user, l72) - measured, 2026-11-20
The user's native-vk picture (Scale 3, RT_SCALE=1) looked hazier than PCSX2's in a green field zone. Numbers only, on a copy of the user's F5 state (luminance of one frame, a screenshot of each arm; the moments are not identical): PCSX2 Scale 3 mean 133.8, native-vk Scale 3 mean 151.0; by decile of PCSX2's luminance native is +11 in the darkest tenth, +22 to +28 in the middle, +7 near the top and -1.5 in the top tenth; local contrast (16x16 block std) is the same, 16.1 and 16.1. So shadows and midtones are lifted and highlights are not: a washed-out look at equal local contrast. On the two garden states (garden-pere2, manor-garden) native is only +2/255 brighter and the block std is equal (18.2 / 18.8 and 16.5 / 16.4).
Where it comes from: native against the port's CPU GS at the same moment is 45.1 dB median at Scale 1 and 41.7 dB at Scale 3 (the F5 state, 85 and 60 fields), so native is not the origin. The CPU GS itself (`PS2X_GS_RENDERER=nativo`, Scale 1) against PCSX2's at Scale 1: mean 140.7 against 132.8, middle deciles +10 to +17, top tenth -14. The difference is in GS emulation (a blend or glow pass in this scene), shared by the CPU GS and native. No change made. To find the pass, a per-draw reference that is not the port's own CPU GS is needed (PCSX2's draws with their state), which the test tools do not have today.

### n6 closing: present latency of native-vk against PCSX2's GS (2026-11-24)
Closed by the user with the known misses below; nothing of it is in main, no default changed. PC (GTX 1650, 2.5 GHz base clock, RTSS on, Scale 3), packet jobd-1124, 60 s runs, "all on" = the three side-tree knobs (`PS2X_NATIVE_PRESENT_PARK`, `PS2X_NATIVE_EARLY_SUBMIT`, `PS2X_NATIVE_PRESENT_FIRST`, every one default off) with `PS2X_NATIVE_PRESENT_AT_VSYNC=1`, against the PCSX2 GS path (P) of the same packet. Latency of a present = the game thread's end of the presented field to the present call returned (not GPU end, not scan-out); target = P's p99 + 1 ms.

Rule: pooled rows of all runs of the arm, p99 against the target; above it but with the target inside the 90 % block-bootstrap interval = NOT SETTLED (a known miss, not a pass); one packet decides, no retest. Scenes with one run per arm are marked "1 run".

| scene | all on p99 ms | P p99 | target | verdict |
|---|---|---|---|---|
| engeve-heavy | 1.38 (2 runs; off 1.93) | 0.79 | 1.79 | MET |
| fight-mid | 1.35 | 1.00 | 2.00 | MET (1 run) |
| engeve | 1.34 | 0.76 | 1.76 | MET (1 run) |
| cutscene-van | 1.43 | 0.90 | 1.90 | MET (1 run) |
| grand-chokmah | 2.09 (2 runs, 90 % 1.60..2.44; off 8.82) | 0.98 | 1.98 | NOT SETTLED: one more pair cannot settle it |
| worldmap-turn | 6.10 (90 % 5.32..6.42; off not measured) | 0.89 | 1.89 | NOT MET |

Flips p5 and EE % p5: inside the tolerance against P except fight-mid EE p5 -0.86 (8 runs at the same level: noise). Intervals against P: engeve-heavy p99 +0.63 (noise, other runs +0.27 and less), worldmap-turn p99 +0.77 and > 25 ms +9.5 a minute (not settled, small), fight-mid > 25 ms 4 events against 3 (cause: miss 3). Grand Chokmah: field-end gaps > 25 ms per minute off 115, all on 120 / 133, P 398.

Known misses:
1. **worldmap-turn.** The scene is drawn in one large render scope that ends late: on new-picture fields the GPU starts about 0.45 ms after the field end and ends 8.5 ms p50 / 11.2 p90 after it, and the next `vkQueuePresentKHR` waits for that work (82 blocks, 72 of 80 end at the previous present's GPU end; p99 is 1.10 without those rows). The early submit acts only at scope ends, so spacing and cap are not the limit. Fix: split the open scope after about 2 ms of recording; built in a side tree as `PS2X_NATIVE_SCOPE_SPLIT` (images, Vulkan and synchronization validation, fingerprint, regression and thread checks clean), not measured on the PC and not finished (EE + flips matrix stopped at the close).
2. **grand-chokmah.** 24 rows late because the GS thread is behind at the field end, 13 blocks of the same kind as the world map's.
3. **Declined fields in fight-mid.** With at-vsync on, a field whose present was declined (no GPU target at its end, about 5 a minute) can be shown with the next field instead of its own (33 ms gap): 4 of 5 with all on, 0-1 of 5 without. The decline noted after the main loop's latch was found only by the next field's latch. Fixed in main afterwards (2026-11-24, see the section below); not measured on the PC.
4. **d1 (early submit) on lavapipe / Linux** fails the flips gate (8 flights keep a CPU GPU busy): its default stays off on lavapipe, Linux and macOS until measured there; only Windows with a hardware GPU can get it on.
5. Not measured: Scale other than 3, other GPUs, presents on macOS (Metal), input-to-scan-out.

### n4c-2 follow-up: declined fields shown in their own field (2026-11-24)

`PS2X_NATIVE_PRESENT_AT_VSYNC=1` (launcher Native (Vulkan) at 60 on Linux and Windows): when the GS thread has no GPU target at a field's end it declines the present queued at the EE's vsync and leaves a note for the main loop's latch (`GSThreadedBackend::NoteVsyncPresentDeclined`). Two faults, both in main since n4c-2:

1. **Late note.** If the decline came after the main loop's latch of that field, the note waited for the next field's latch, so the declined field was shown with the next one (33 ms gap) or not at all. Stress test `jobd/decl_test.cpp` (real front end and threaded back end, a decline at every phase: view delay x GS delay x main loop delay, 98 cells): before the fix, free-running 396 of 881 declined fields were late or lost (main alone, second run 458 of 882; lockstep 54 of 96 ticks lost).
2. **Claim race.** A main loop latch that waited past the field's end built its request with the newer tick and presented it, then `vblank()` presented the same tick again.

Fix: `GS::latchDeclinedPresent()` latches again in the same field while a note of the current tick is pending (from the 250 us wait loop and from `UploadFrame`'s early return); an older note is never presented. The GS thread may decline the retry too while there is no view, up to 16 tries a tick, with no 80-100 ms CPU merge in between; after that the next field merges on the CPU as before. `selfPresentClaimMoves()` moves the main loop's claim to the newer tick together with the request, so `vblank()` does not present it again. Report line: `... declined at the EE's vsync (the main loop's present of them declined N times, M shown with the next field)`.

After the fix: lockstep 753 declined of 1499 fields, lost 0, twice 0, back 0; free-running 882 of 882 declined fields shown in their own field, late 0; under ThreadSanitizer 879 of 880 (one decline came too late for the field), 0 reports. `park_test` (park knob off) 600 of 600 ticks, twice 0, lost 0. Fingerprint, regression, native_replay (16 recordings, 256 fields, 1x and 3x byte identical) and a 144 warp smoke are in the changelog entry.

Where it acts: only at 60 with at-vsync on. Not on the 144 warp path (the frame-rate wrapper is a raw-GIF back end: `latchHostPresentationFrame` returns before the claim and `vblank()` queues no at-vsync present), not with at-vsync off (nothing is declined) and not with PCSX2's GS (raw GIF, `PresentsItself` false). Not proven on the PC: no packet was run (fight-mid had 0 to 4 late declined fields in 5 minutes).

### n5 closing: coverage of native-vk over the whole game (2026-11-25)

Every picture number in this section is Linux lavapipe, exe 419f294d, the play knobs; nothing was measured on the PC (tests paused). `PS2X_NATIVE_SW_ROUNDING` off (the user's value) wherever the picture is judged; `=1` only as a cause run. PCSX2's own FXAA was switched off in every PCSX2 picture (it is on by default there).

Verdict: 0 native crashes, 0 device or validation stops, 0 `fallbacks ... error` above 0 in 614 maps, 990 formations and the tier 3 / tier 4 cases. No open native-only bug. Two design questions, A and B below: A is a knob in main since 2026-11-25 (default off), B is open.

| tier | cases | result |
|---|---|---|
| 1 load, crash, problem lines | 614 maps, 990 formations | all load; 17 maps end in a battle by design; 0 crash, no new problem line. The counter line `[gs] native CPU fallbacks ... error 0` appears in 416 maps and 317 formations and is counted, not hidden |
| 2 tee, native and CPU GS in one process, every field | 614 maps, 120 formations off-knob, 194 formation cases with `=1` | off-knob median 31.9 dB (min 16.7); with `SW_ROUNDING=1` 557 maps >= 35.8 dB (median 71.1, min `san_d00e` 35.8), the other 57 are >= 35 off-knob; formations >= 59.6 dB. All maps closed |
| 3 PCSX2 pairs at Scale 1 | 60 cases | against PCSX2's software renderer: worst pick 43 of 60 >= 35 dB, best pick 51 of 60; median of the worst pick 38.3. The 3 cases without a pair before (map-373, arcade, poker) pair now (44.9 - 46.4 dB) |
| 4 Scale 3, play setup with `PS2X_NATIVE_RT_SCALE=1` | 30 cases | native 3x boxed to 1x against PCSX2 software 1x: median 33.9 dB, PCSX2 hardware 3x against the same: 23.9; native is closer in 28 of 30. Constant 3x3 blocks 0.15 of the picture (PCSX2 hardware 0.15, native without RT_SCALE 0.41) |

Causes:
- Every off-knob gap in tier 2 is the CPU GS: it truncates Gouraud and fog to the GS's bit depth, native rounds to nearest. `battle-tutorial` 28-29 dB, `map-332` and `map-487` in the tee are this (with `=1` they are >= 60 dB; `map-332` / `487` are 44.3 / 41.1 against PCSX2's software).
- Every field under 20 dB has a named cause: an entry fade (CPU GS truncation), or one field per case at a state load (native shows the old picture one field longer; cosmetic, F7 only).
- Against PCSX2 hardware 23 of 60 cases at Scale 1 (and most bloom scenes at Scale 3) fall under 25 dB because the hardware renderer draws no bloom / bright pass; software is the arbiter. Native is hazier than PCSX2's hardware renderer for the same reason.
- PCSX2 software drops the PS2's read-circuit blend, native keeps it (1 row at Scale 1, 3 rows at Scale 3); pairs use rows y and y + 1 merged. At Scale 3 the blend is seen as a 3-pixel double edge against PCSX2's sharper picture: PS2-exact, an observation, not a bug.
- Pick timing explains the fights (39-46 dB on every pick that pairs), boot-fmv, skit-chat, albiore and a few single picks.

Item A, three rounding conventions against PCSX2's software renderer - in main since 2026-11-25 as `PS2X_NATIVE_GS_ROUNDING`, Vulkan only, default on (first merged off; on since the same day on the user's word, "Ya, nyalakan"). `PS2X_NATIVE_GS_ROUNDING=0` turns it off. What the knob does, as compiled variants of the two pixel shaders (`-D GS_ROUNDING`; picked when the device is made, one `[gs] native: PS2X_NATIVE_GS_ROUNDING=1` line in the log): bilinear takes a 4-bit fraction and floors at each step, in both samplers (off: full fraction, rounded to nearest at the end); MODULATE keeps Gouraud to 1/128; fog has one floor. `PS2X_NATIVE_SW_ROUNDING=1` overrides it, Direct3D 12 ignores it, and off the shader bytes (SPIR-V and DXIL) are the ones main had. PCSX2's software is the closer one to the PS2 (Likely); with the knob on, native no longer equals the port's CPU GS, so every comparison with the CPU GS and every older native reference picture needs `=0`. Merged diff of the knob: 5 files, 16 hunks, +75 -6; Linux toa 0f6a0e4f, native_replay ea47db2a, Windows toa.exe f30b4ddd. Default on: 2 files, 2 hunks, +10 -5 (`gs_native_backend.cpp`, and `PRIVATE` to `PUBLIC` on `TOA_RENDER_NO_GSROUND_SPIRV` in `src/render/CMakeLists.txt`, set only in a macOS prebuilt configure); Linux toa 2e5d462f, native_replay c6f4655e, Windows toa.exe 0ba68a69. A build without the two shader headers (a macOS prebuilt folder) keeps the knob off by default without a log line and prints "not built in, ignored" only when `=1` is asked for.

Numbers are PSNR in dB against PCSX2's software renderer (read-circuit rows merged), knob off -> on, Linux lavapipe; picks are the sweep's 120 / 240 / 360 fields, only pairs at the same field distance are compared.

| Scale 1 | off -> on |
|---|---|
| battle-2 | 42.0 -> 51.8 (field -1), 41.6 - 41.9 at the other picks (off 39.2) |
| 513 | 34.2 -> 37.5 (three picks) |
| 439 | 35.7 -> 40.9 - 41.0 (three picks) |
| 612 | 27.8 -> 33.0 |
| earlier side build, not repeated on main | title 41.4 -> 52.3, 336 41.0 -> 47.7, 514 33.5 -> 39.3, 283 35.6 -> 43.6 |

| Scale 3, RT_SCALE=1 (play setup), native 3x boxed to 1x | off -> on |
|---|---|
| title-menu | 27.0 / 27.5 -> 27.0 / 28.1; third pick 32.7 -> 36.6 at another field |
| 612 | 22.7 / 22.8 / 22.8 -> 24.3 / 24.4 / 24.4 |
| 513 | 30.2 / 30.3 / 30.3 -> 32.1 / 32.2 / 32.2 |
| 439 | 33.3 / 33.3 / 32.5 -> 34.8 / 34.7 / 33.7 |
| battle-2 | 36.5 -> 37.5 (the pick with the same field) |
| ten more: 514 | +2.57, +2.57, +2.59 |
| dialogue | +1.8 to +2.5 |
| battle-tutorial | +0.68, +0.41, +0.40 |
| resume-1747, heavy-60 | +0.2 to +0.5 at 13 common fields |
| 311, menu-system | +0.67 / +0.30 / +0.08; +0.14 (one common field) |
| fight-231 | -0.08, +0.55, +0.01 |
| 283 | -0.18, -0.06, -0.25 |
| 306 | -0.22 to -0.32 at three same fields, mean -0.25 |

Worse than 0.3 dB: one reading, map 306 (`gld_d06`) pick 240, -0.32 at one field and -0.25 on average; its mean level error halves (-3.3 -> -1.5), and 283 (worst -0.25) and 306 are item B scenes (bloom halo at 3x, not touched by this knob; item B below), where this knob has little to win. Checked knob on: 88 validation and synchronization runs, 0 messages; `SW_ROUNDING=1` + knob = `SW_ROUNDING=1` on 16 recordings; a 12-case native baseline rerun 12/12. Knob off equals the previous main in 16 recordings at scales 1 and 3 in three environments, fingerprints = refs, regress 12/12 (PCSX2's GS and native).

Checked for the default (2026-11-25, Linux): unset draws the same bytes as main's `=1` and `=0` the same bytes as main's off pictures, 16 recordings at Scale 1 and 3 with plain and with play knobs, 256 of 256 fields in each part (the 17th recording, garden-bridge, is an empty 8-byte file and was not compared); `PS2X_NATIVE_SW_ROUNDING=1` still overrides it, bytes equal. EE RAM fingerprints as before. 12 of 12 regression cases with PCSX2's GS, 12 of 12 native with the knob unset against the new native pictures, 12 of 12 native with `=0` against the old ones. Vulkan validation and synchronization validation: 0 messages in 16 runs, the knob's line in each log. The in-game comparison with the CPU GS and the swap-chain gate run with `=0`.

Cost on the PC (GTX 1650, 2.5 GHz base clock, RTSS on, Windows toa.exe f30b4ddd, Scale 3 with RT_SCALE=1, the launcher's Native knobs at 60 Hz with at-vsync on; packet gsround-1125, raw in `build/pc-runs/gsround-1125b`: 12 runs of 60 s, 2 per arm and scene, alternating, none LOADED, card unchanged). GPU ms per field comes from `PS2X_NATIVE_FRAME_TIMING=1` (windows of 600 fields, the first of each run left out, so 4 windows a run; GPU timestamps plus an observer cost that both arms carry). Read the difference, not the absolute value; the GPU clock is not locked.

| Scene | off -> on, GPU ms per field (2 + 2 runs) | per run, off; on | packet verdict (2 % tolerance, or the run spread) |
|---|---|---|---|
| engeve-heavy | 6.256 -> 6.254 (0.0 %) | 6.272, 6.240; 6.235, 6.272 | same |
| map-513 | 5.424 -> 5.514 (+1.7 %) | 5.435, 5.412; 5.532, 5.495 | same |
| Grand Chokmah | 6.119 -> 6.249 (+2.1 %) | 6.128, 6.110; 6.285, 6.213 | worse |

So 0 to 0.13 ms of a 16.7 ms field. In map-513 and Grand Chokmah both runs with the knob on are above both with it off, and the set the packet rejected (`build/pc-runs/gsround-1125`: all 16 runs LOADED, MsMpEng about 2 logical CPUs in each, not a verdict) goes the same way: Grand Chokmah 7.400 -> 7.514 (+1.5 %), map-513 5.408 -> 5.489 (+1.5 %), engeve-heavy 6.199 -> 6.213 (+0.2 %, 3 + 3 runs). A small real cost is likely, then, at most about 2 % here; the static +3.5 % of the first side build was an overestimate for these scenes.

Flips/s, EE and present intervals: no measured difference ("same" in all three scenes, 29.97 flips/s in engeve-heavy and map-513 in both arms). For Grand Chokmah that says little: -0.36 flips/s and +56 intervals over 25 ms per minute against a spread of 1.3 flips/s and 324 per minute, with the knob-on arm running first and each arm's first run its slowest, so a small loss is neither shown nor excluded. One more reading is "worse", engeve-heavy latency p99 1.6 -> 3.4 ms: both knob-on runs contain a burst of host work (cpu_side.tsv: run 02 svchost, runtimebroker and riotclientservices, 97 % CPU busy; run 04 MsMpEng and 0.9 unattributed CPUs at its end) and the slow presents sit inside it (over 3 ms: 61 of 69 in seconds 28-32 and 36-40 of run 02, 23 of 26 in seconds 56-60 of run 04). Leaving out seconds 24-48 and 38-60 the p99 is 1.69 and 1.59 ms against 1.46 and 1.77 off. That cut was chosen after seeing the data, so host load is likely and the knob is not excluded.

144 Hz with the warp (PC, GTX 1650, 2026-11-25; packets gsround144-1125, -1125b and -1125c and the two-run rerun gsround144-1125r1, raw in `build/pc-runs/`; every knob of the user's 144 warp bat, Scale 3 with RT_SCALE=1; arms OFF = `PS2X_NATIVE_GS_ROUNDING=0`, ON = the default, both on Windows toa.exe 0ba68a69, and OLD = the 1124d exe 20e6876c without the knob; 60 s per run, the first rerun run left out as a warm-up by the rule set before it, the one LOADED run, 1125c/05, kept). Engeve-heavy, 2 + 2 runs: free, 145.4 -> 145.1 presents/s, EE 99.9 % in both arms. Grand Chokmah, 19 runs (OLD 6, OFF 6, ON 7), fit per run with the arm and the CPU load of other processes (cores) as a covariate, difference and its standard error:

| Grand Chokmah, ON - OFF (the knob) | difference (se) |
|---|---|
| presents/s | -0.6 (4.2); with a set effect -1.2 (4.1) |
| flips/s | +0.05 (0.24) |
| EE % | -0.02 (0.8) |
| GPU ms per field | +0.07 (0.06), about +1 % |
| intervals over 2 slots, % | +1.0 (1.7) |

No cost shown; an effect of up to about 8 presents/s (95 %) is not excluded, of about 110. The load of other processes differed between the arms in the packets (TiWorker, System, runtimebroker, a VPN client), hence the covariate; the packet's LOADED flag (svchost + thronecore) caught one run only. The estimate depends on the runs that enter: the bridge's own pooled table (12 runs of 1125b, 1125c and the rerun, 1125c/05 and r1/01 left out, same covariate) gives ON - OFF presents/s -7.6 (4.6), > 2 slots +3.5 (2.0) and EE -1.0 (1.05), 0.9 to 1.8 standard errors from zero, with a single OFF run of 118.3 presents/s at load 2.01 (1125c/07, an unexplained outlier) carrying a part of it: without that run -5.2 (4.6), with set effects -0.4 (5.1). In the 19-run model with set effects, the same run left out, the GPU difference is +0.12 ms per field (0.04), inside the 0 to 0.13 ms of the 60 Hz runs.

The new exe against 1124d (OLD), same runs: EE -0.9 to -1.4 points (se 0.7 to 0.9, OFF and ON alike), flips/s -0.2 to -0.4 (0.2 to 0.3), presents/s -0.1 to -2.5 (4.2; ON - OLD, OFF - OLD +0.5 to -1.3). A hint at about 1 to 2 se, not a finding; without 1125c/07 the EE hint is 2.4 to 2.6 se in the model with set effects. The source difference (the latch fix and the plumbing of the rounding variants) is two checks per field in the host's main loop and no EE-thread work while no present is declined (0 in all runs), so load imbalance between the arms or code layout are the likelier causes (Likely, not shown).

Not measured: the 60 Hz question, new exe against 1124d; map 612 (two screenshots for the user's eyes only), and macOS: its prebuilt shader folder lacks the two new headers, so Mac builds have the knob compiled out until the headers are refreshed (the build prints a line, and the knob is ignored with one). The 28 runs of both sets declined no present at the EE's vsync, so they are no evidence about the latch fix either.

Item B, the bloom halo at Scale 3 with RT_SCALE=1: knob `PS2X_NATIVE_BLOOM_1X=1` (bloom-1125; in main since 2026-11-26, default off, on the user's word; needs RT_SCALE=1; at 2x and 4x since bloom-even-1126, Vulkan only, see "Even scales" below). With the knob off nothing changes. Higher scales would use it too (6x and 8x looked at on two recordings only); 2x, 3x and 4x are gated.

Mechanism (shown on recordings, not only read). The game's bloom is a chain of triangles over render targets: a bright pass that shrinks the frame 2:1, two more 2:1 reductions, blur passes 1:1 whose samples lie half way between texels (one to three forward and back pairs), and a 4x or 8x composite over the frame. Each stage filters the stage before it one GS texel at a time. With RT_SCALE the stage's texture is S times as large, so the bilinear footprint is 1 / S of a GS texel: one blur pass has a variance of 0.024 GS texels squared instead of 0.246 at 3x. Every stage blurs too little, the halo comes out about a third as wide and its centre brighter (map 612, a lamp: half-max radius 8.9 px instead of 11.6, centre 123 instead of 35). No single stage carries it. The older text of this item ("a feedback of half-texel passes") named the blur only. Control: RT_SCALE=0 at 3x, which gives those passes the 1x texture of the target, matches the native 1x halo at 41.5 and 45.5 dB (612, 283), RT_SCALE=1 at 25.4 and 31.1 dB.

The fix. A pass of the chain reads the 1x texture of its target (the centre samples, the path RT_SCALE=0 already takes) instead of the scaled one. It is told by GS state alone (a triangle, textured through S/T/Q, bilinear, REGION_CLAMP in both axes, blended as Cs * FIX + (Cd or 0)) and by its geometry per primitive: a reduction of at least 1.5 texels a pixel, a magnification of at most 0.67, or a 1:1 pass whose samples are at least 0.3 texels off a texel centre in both axes. Anything else with that state keeps the scaled texture: the heat haze of map 439 draws the whole frame as one-line quads with the same state, and a 1x texture would blur the 3x picture there (edges 5.39 -> 6.74 px with the state alone as the test). Nothing is matched by address, size or draw list. Two files, no shader change.

What it changes (Linux, lavapipe, Scale 3, knob off and on in the same run settings, three fields a case): 30 of the 60 coverage cases draw the same bytes, 30 differ in the halo (in 259, 267 and 336 also in the border lines at the top or left of the picture; not looked into further). Sheets of 15 of them were looked at and the edge widths of eight scenes measured in the study: no text or geometry got softer. Draws that read the 1x texture are in 31 of the 60 cases (the study first counted 16: 21 cases whose save states had to be made again had been counted on a boot screen; 15 of these 21 have such draws); one of the 31, battle-tutorial, has no pixel difference at the three fields. In the 21 cases, counted again draw by draw, 6 have none, and none has a draw of the state alone that keeps the scaled texture. Against PCSX2's software renderer at 1x (the 3x picture boxed to 1x, coverage tier 4 protocol, 90 pictures in 30 cases, the field choice of the knob-off picture for both): 11 cases with the coverage references 30.67 -> 34.32 dB, 19 cases with new references 39.57 -> 41.39 dB, none of the 90 worse. Largest: map 612 24.37 -> 32.23, map 267 36.42 -> 42.11, title-menu 30.93 -> 36.05; smallest: map 368 48.90 -> 48.90 (634 pixels differ).

Even scales: the 1x texture takes sample [S / 2, S / 2] of each S x S block, the GS pixel's own one at an odd scale only; at 2x and 4x it lies 0.5 / S pixels right and down, every stage adds that and the composite magnifies it. Measured on the halo layer of 612: RT_SCALE=0 at 2x 24.6 dB against the 1x halo, 32.0 after moving it (11 px, the search limit), at 3x 46.9 with no move; RT_SCALE=1 at 2x 28.8. So the knob's 1x read is worse there than today's picture (612 at 2x in the game: 24.73 with the knob off, 18.38 on, in a first build that did not test the scale), and the knob was made odd-scales-only. A mean of the 2x2 centre samples or a shifted S/T would fix it; the mean was done next (below).

The fix for even scales (bloom-even-1126, in main since 2026-11-26, default off as the knob; FREEZE exception 10). At an even scale the 1x texel is the mean of the 2x2 centre samples of its block, at (S/2 - 1, S/2 - 1), (S/2, S/2 - 1), (S/2 - 1, S/2) and (S/2, S/2); each sample goes through the TEXA conversion first, the mean is rounded ((sum + 2) >> 2 per channel). Their centre is the GS pixel's centre, so for bilinear data the mean is that pixel's value up to 8-bit rounding. It is a variant of the texel copy shader (`gs_texels.hlsl -D TEXELS_MEAN`, SPIR-V only), made at start next to the plain one; `Device::texelsMeanSupported()` is false on DX12 and when that pipeline could not be made, and the knob then stays off at even scales as before. Log line at 2x: `[gs] native bloom 1x: on at 2x (PS2X_NATIVE_BLOOM_1X, the mean of the 2x2 centre samples)`. The plain shader's SPIR-V and DXIL bytes are unchanged. A macOS prebuilt shader dir needs `gs_texels_mean_cs_spirv.h`; without it CMake says so and the knob stays off at even scales there.

Measured (Linux, lavapipe, the halo layer of 612 / 283, knob off -> on): against the 1x halo at 2x 28.75 -> 43.96 / 37.63 -> 43.64 dB, at 4x 26.46 -> 41.62 / 36.75 -> 47.02 (3x on: 46.86 / 51.49; 6x 42.23 / 46.84, 8x 40.26 / 47.29), the best move small (no real shift); against a supersampled reference at the output size (Scale 8 boxed) 612 at 2x 29.00 -> 40.96, at 4x 26.80 -> 45.01, 283 at 2x 37.38 -> 44.53, at 4x 36.57 -> 47.88. Close to but below 3x: an even scale has no exact centre sample, the mean adds the 8-bit rounding of four samples at every stage, and the bright pass blends across edges. In the game at 2x against PCSX2's software renderer (protocol as above): 29 of the 60 cases draw the same bytes; 11 cases 30.35 -> 33.08 dB, none of 33 pictures worse; 19 cases 38.32 -> 39.32 dB, 5 of 57 pictures slightly worse (map 332: 41.08 -> 40.49, 40.91 -> 40.40, 40.75 -> 40.47; map 259: 39.32 -> 39.26, 39.91 -> 39.76), where at 3x none of these 19 was worse; 612 and 283 at 4x 25.11 -> 31.53 dB, none worse. Checked: knob unset and =0 (play knobs) = the main before it at Scale 1 to 4 (512 of 512 and 384 of 384 fields), knob on at Scale 1 and 3 = the main before it (256 of 256 fields, the 7 bloom map recordings), the same bytes twice at 2x and 4x, Vulkan validation at 2x and 4x 0 messages, fingerprints = refs, regress 12/12 with PCSX2's GS and native. Merged diff: 7 files (`src/render/`: CMakeLists.txt, gs_renderer.cpp, gs_renderer.h, gs_texels.hlsl, render_device.h, render_thread.cpp, vk/vk_device.cpp), +89 -11 lines, sha256 cd065b6b1ae0. After the merge, from main's own tree: Linux toa eca58dbcc56b and native_replay 1d0a06d8fb65 are the gated side exes byte for byte; Windows toa.exe 995cf457a522 (cross build, not run), toa_launcher.exe unchanged (9fa5592f); knob unset = the main before it (the dump recordings, Scale 1 to 4, 512 of 512 fields), fingerprints = refs, regress 12/12 with PCSX2's GS and 12/12 native.

Checked: knob off equals the main before it in the 16 recordings at Scale 1 and 3 with plain and play knobs, fingerprints = refs, regress 12/12 with PCSX2's GS and native, Vulkan validation and synchronization validation with the knob on (36 runs at Scale 3), 0 messages; knob on at 2x and 4x = knob off byte for byte in the 16 recordings and 7 map recordings (before bloom-even-1126). Merged diff: 2 files (`src/render/gs_renderer.h`, `src/render/gs_renderer.cpp`), +105 -2 lines, sha256 cb7029aba205, in main since 2026-11-26. Linux toa 67ed22c4, linked from main's own sources, is the gated side exe byte for byte. So is native_replay f2d8d574. Windows toa.exe 7d4784e8 (cross build, not run). After the merge, from main's own tree: knob unset = the main before it (battle, title, fight-231c, camp menu; Scale 1 and 3; plain and play knobs; 284 of 284 fields), knob on = the gated exe (the same four, 142 of 142 fields, and 612 and 283 at Scale 3), knob on at Scale 2 = knob unset (612, 283), fingerprints = refs, regress 12/12 with PCSX2's GS and 12/12 native, ini end-to-end test PASS.

Not measured (every number above is Linux on lavapipe): the PC (pictures, cost, GTX 1650), Windows, macOS, DX12 (frozen; the code is shared but the knob was never run there), the depth-of-field passes (the same cause at 3x, other state, not touched). Pictures of the game are private and stay out of reports.

Known misses:
1. Not measured: the PC (GTX 1650) apart from item A's cost above, the pictures there, Windows, macOS, and any exact reference at Scale 3 (PCSX2's software renderer draws 1x only).
2. minigame-arcade at Scale 3 pairs in 2 of 5 picks only (too few native fields on lavapipe).
3. PCSX2's side of a pair can hang at start in the host's audio library (about 1 in 400 starts); the case is rerun, the game is not involved.
4. Corrected in the course of this work: PCSX2's FXAA was on in the first tier 3 pairs (numbers replaced), the first tier 4 run lacked RT_SCALE, and the statement that PCSX2 software's 16-px blocks were its own artefact is withdrawn (the three formulas produce them too).

### Edge smoothing of the finished picture: PS2X_NATIVE_FXAA (fxaa-1125, 2026-11-26)

Knob `PS2X_NATIVE_FXAA` (Vulkan only; unset or `0` = off, the default; any other value turns it on; in main since 2026-11-26 on the user's word). One compute pass of the renderer's own, `gs_fxaa.hlsl`, reads the picture the CRTC merge made and writes the smoothed one. It runs before the window blit, the warp's ring and the read-back (screenshots, warp dumps), so real and in-between frames get the same filter; the overlay is drawn later and stays sharp. The CPU-merged picture and a picture that is compared with the CPU merge are never filtered, so native_replay proves only that nothing else moves. DirectX 12 is frozen and has no such stage.

Filter. A pixel changes only if one of its four neighbours differs by at least max(16/255, 8 % of the brightest channel around). Along such a boundary it walks up to 12 pixels both ways to the next step of the stair, takes the straight line the stair stands for and gives the pixel the other colour by the part of it that lies beyond that line; the stronger axis wins. Left alone: flat areas, a boundary that is one of three or more steps in the same direction (a filtered texture, soft text), and steps larger than one pixel (the blocks of nearest-filtered textures and of fonts at 2x and up). The scratch image and the pipeline are made on first use and kept; a picture of another size remakes the scratch; barriers are ALL_COMMANDS, as the merge's.

Numbers (Linux, lavapipe, Scale 3 with RT_SCALE=1; without RT_SCALE the picture is 3x3 blocks and the pass changes almost nothing): 0.4 to 3.4 % of the pixels change, by 4 to 9 of 255 on average; no pixel changes where no neighbour differs by the threshold; text boxes at most -0.44 % gradient; the live picture equals the same filter run offline over the off picture (19 of 25 pictures byte for byte, the rest differ in 4 to 61 px by at most 4 levels, as two runs of one exe do). Against a 6x supersampled picture the squared error of the changed pixels falls by 46.7 %; whole-picture PSNR dialogue 42.23 -> 43.64 dB, Grand Chokmah 32.48 -> 32.95, worldmap 38.82 -> 39.38, engeve 37.49 -> 37.86, skit 38.31 -> 38.30. The in-between frames of a 144 run keep the gradient ratio of the real ones (plaza 0.9770 off, 0.9768 on; engeve 0.9838, 0.9841). Cost: 5 image loads for a flat pixel, at most 209 for an edge pixel whose four boundaries all run 12 pixels.

Checked before the merge: off equals the main before it in 16 recordings at Scale 1 and 3 (default and play knobs), fingerprints = refs with the knob off and on, regress 12/12 with PCSX2's GS and native, validation and synchronization validation on lavapipe without a new message (window path, warp, show thread, Scale 1), a missing shader header (the macOS case) and a module or pipeline that cannot be made (one line, plain picture). After the merge, from main's own tree (Linux, lavapipe): FXAA unset, `=0` and `=1` draw the same bytes as main before it in the replays of four recordings at Scale 1 and 3 with plain and play knobs (142 of 142 fields each); 612 and 283 at Scale 3 with `PS2X_NATIVE_BLOOM_1X=1` as well: the same bytes as bloom alone, 18 and 10 draws, and in the game the picture equals the filter run offline over the bloom picture (6 of 9 byte for byte, the rest differ in 4 to 25 px by at most 3 levels); validation 0 messages with both knobs; fingerprints = refs (3 runs each), regress 12/12 with PCSX2's GS and 12/12 native, ini end to end. At the four scenes whose shown field coincides with the gated side exe's the picture is the same but for 18 to 56 px of at most 3 levels in two scenes (the noise of two runs of one exe).

Known misses:
1. Never run on the PC: the GPU cost there is not known and the user has not judged the look. No launcher row.
2. At Scale 1 text loses about 2 % of its gradient.
3. Fixed by feedback-1125 (next section): the blocks a 1x feedback pass left in the lower-left half of a frame buffer at Scale 3 (in some scenes every second shown picture, with this knob off as well); the filter does not change them.
4. macOS has no prebuilt header yet, the knob is ignored there with one line.
5. DirectX 12: no stage, frozen.

### Feedback pass read at 1x: PS2X_NATIVE_FEEDBACK_SOURCE (feedback-1125, 2026-11-26)

Knob `PS2X_NATIVE_FEEDBACK_SOURCE` (Vulkan only, default on, `=0` the old rule; in main since 2026-11-26 on the user's word).

The pass: at the end of a frame the game brightens the finished frame with itself, two 512x448 quads as four triangles whose texture is the frame buffer itself (512x512 CT32, blend Cd*As + Cs). The texture's rows 448 to 511 lie below the frame, on pages another target has drawn (the Z buffer for the frame in buffer 0x70, the other frame buffer for the one in buffer 0). With several targets dirty under a draw that reads its own target, `texelSources` returned no source: all of them were stored to GS memory and the texture decoded at 1x. After that only the own target is dirty, so the next triangles got the 3x copy: the first triangle (the lower-left half of the picture) lost its 3x detail, the upper-right half did not. It was hit in some frames only, when the other target was dirty, which made it alternate.
The rule now: the own colour target is the one source when the texture starts in it (its first page is one of the target's pages), it is dirty under the texture and no other target has drawn pages among the pages the own target covers (those would be newer than its texels); the other targets go back to GS memory as before and only the band the own target does not cover is decoded. Still the old rule: the draw writes Z pages the texture covers, a texture that starts in another target, a clean own target, `PS2X_NATIVE_TEXEL_SOURCES=0`, and `=0` of the knob.
Probe over 16 recordings (a listing of every draw that reads its own target with two or more dirty targets): 89, 80 moved, 9 left. 74 of the moved are the brighten pass (512x512; arcade, battle, campmenu, fight-231 59 of 60 fields, dialogue, hf-cutscene, hf-engeve-walk, hf-worldmap, poker), 6 one step of the bloom chain (256x512 texture over a 256x448 target, REGION_CLAMP, alpha Cs*FIX + Cd; hf-cutscene and hf-engeve-walk, 3 each). The 9 left are copies between the 256-wide work buffers whose texture starts in a neighbour target, at 1x in the part they read (garden, garden2, Grand Chokmah, plaza, title, hf-cutscene, hf-engeve-walk): a scaled source there would change the bilinear footprint only, so they keep the old rule.
Error against the CPU GS at 1x (the 3x picture reduced 3x3): brighten pass: a fixed field has the same error as a field that was not hit (dialogue 0.95 against 0.93, campmenu 2.09 against 2.09 of 255; the old 1x triangle was closer to the 1x picture only because it was a 1x picture). The bloom step also occurs in the game in Grand Chokmah and resume-1747 (3 and 2 draws in 8 fields; about 24 and 21 % of the pixels change by about 1 of 255, at most 17) and in the title menu, there in every frame (11 recorded fields: 1.8 to 2.0 % of the pixels, around the glow in the upper right, by 3.8 to 4.9 of 255 on average, at most 35; against the CPU GS at 1x the moved pixels get 0.05 to 0.4 of 255 worse where they are 21 to 25 off either way, the halo of item B). Bloom step (a visible change of at most 2.7 of 255 mean over the changed pixels, in hf-cutscene and hf-engeve-walk, both measured with `PS2X_NATIVE_GS_ROUNDING=0` - with the game's default rounding the three steps of hf-cutscene give the same bytes -, it spreads to 78 to 192 thousand of 2 million pixels outside the primitive because the next steps blur it): mixed and small (hf-engeve-walk f4 34.815 -> 34.776 dB, hf-cutscene f4 27.213 -> 27.299 dB). With `PS2X_NATIVE_BLOOM_1X=1` in both arms (hf-cutscene, hf-engeve-walk and a title recording; Scale 3, RT_SCALE 1, the game's default rounding) the 11 bloom steps take the target's 1x centre samples or GS memory's 1x texels, the same result in all 11 (the counter goes from 66 to 69, 58 to 61 and 126 to 132 draws that read the 1x texture); the picture changes only in the lower-left triangle of the brighten pass, 0 pixels in the upper-right half.
Known: the probe and the draw trace start at the first vsync boundary, so the draws of the first field are covered by the statistics only. PC cost not measured (one 512x448 copy at the render scale more per fixed first triangle, one store and one decode less).

Checked after the merge on main's own tree (2026-11-26): `=0` equals main before it (battle, title, fight-231, campmenu; Scale 1 and 3, RT_SCALE 0 and 1, plain and play knobs); the default equals the gated side build at Scale 3 with RT_SCALE 1 in all 16 recordings (plain and play) and main before it at Scale 1 and at Scale 3 with RT_SCALE 0 in all 16; one validation run in the game with the bloom knob, the edge smoothing knob and this one on (a plaza, 150 s): layer loaded, 0 messages; fingerprints = refs; regress 12/12 with PCSX2's GS and 12/12 native; the launcher's ini end-to-end test passes.

### Anisotropic filter: PS2X_NATIVE_ANISOTROPY (af-1125, 2026-11-26)

Knob `PS2X_NATIVE_ANISOTROPY` = `2`, `4`, `8` or `16`, the most taps (Vulkan only; unset or `0` = off, the default; in main since 2026-11-26 on the user's word). Another value, DirectX 12 (frozen, no variant) and a macOS prebuilt shader folder without the four headers (`TOA_RENDER_NO_ANISO_SPIRV`) leave it off with one line, `[gs] native: PS2X_NATIVE_ANISOTROPY=<value>: <why>, off`. On, the start line is `[gs] native anisotropy: up to <n>x (PS2X_NATIVE_ANISOTROPY)` and the exit line counts the draws filtered and the two kinds left alone (2D: one Q; a texture drawn by the GS).

Filter. `gs_draw.hlsl` is compiled once more with `-D GS_ANISO` (plain, exact, gsround, exact + gsround: four SPIR-V headers; every other shader keeps its bytes); draw flags bits 24-28 carry the limit, bit 29 the alpha weighting. S, T and Q are linear on the screen, so their derivatives with the pixel's own Q give its footprint in the texture; the long axis over the short one (the short one at least a texel) is the ratio. Above 1.0625 the pixel takes bilinear taps on both sides of the centre along the long axis, a texel (or the short axis) apart, reach = 0.5 (min(ratio, limit) - 1) steps each way, the outermost pair weighted by the part of a step it covers, so no step shows where a tap is added: at most 3 / 5 / 9 / 17 taps for 2 / 4 / 8 / 16. The colour is the rounded mean; the alpha is the centre tap's, so alpha test, blending and coverage stay; when the texture's alpha is used (TCC with an alpha test or blending) each tap's colour is weighted by its alpha, so a transparent texel's colour does not bleed in. Wrap modes as the bilinear tap.

What is filtered: bilinear triangles of 3D geometry (S, T, Q; not a sprite) whose Q changes over the triangle, with a texture from GS memory alone at 1x (no part in a target, not decoded from pages a draw was the last to write). Left alone: sprites, lines and points, 2D triangles (one Q: text, HUD, screen copies), nearest-filtered textures, textures made from targets (render-to-texture, the feedback passes), pixels with a ratio up to 1.0625.

Numbers (Linux, lavapipe). Draw audit of 23 recordings: 17,527 draws; every unflagged draw has the knob-off state, 7,258 flagged (7,255 with the alpha weighting), none against the rules. In the game, 60 coverage cases at Scale 3 with RT_SCALE=1, knob 16: 51 change 0.2 to 17.9 % of the pixels (largest difference 92 of 255), 9 are the same bytes; a control run with the knob off repeats the off pictures (9 of 9); text keeps 0.9968 to 1.0002 of its gradient. With bloom 1x and FXAA on, the three-knob picture is the FXAA shader run over the bloom + AF picture (0 px apart). Validation and synchronization validation on lavapipe: no message.

Quality: squared error of the changed pixels with the knob on, in % of the knob-off error, against a supersampled picture of the same recording (Scale 6 boxed 2 for Scale 3, Scale 8 boxed 4 for Scale 2 and 8 for Scale 1), limits 4 / 8 / 16:

| Recording | Scale 3 | Scale 2 | Scale 1 |
|---|---|---|---|
| map 612 | 98.2 / 98.0 / 98.9 | 98.7 / 98.5 / 98.6 | 98.1 / 97.7 / 97.4 |
| map 622 | 92.6 / 92.2 / 92.0 | 91.8 / 91.5 / 91.5 | 93.7 / 93.7 / 93.9 |
| Engeve | 92.4 / 92.5 / 92.6 | 92.8 / 92.7 / 92.6 | 107.9 / 110.0 / 111.1 |
| Grand Chokmah | 92.8 / 92.7 / 92.6 | 85.6 / 85.5 / 85.5 | 87.0 / 87.1 / 87.2 |
| garden | 89.4 / 90.1 / 90.6 | 80.0 / 81.5 / 82.0 | 76.3 / 77.1 / 78.7 |
| map 306 | 95.5 / 95.2 / 95.2 | 97.5 / 97.4 / 97.4 | 98.4 / 98.4 / 98.5 |

With the reference moved to the sub-pixel phase that fits the off picture best (one pixel set for all arms), limit 16 leaves 77.5 to 98.8 % in 17 of 18 and gains 0.008 to 0.51 dB of PSNR.

Engeve at Scale 1 is the known limit: 107.9 / 110.0 / 111.1 % (PSNR 34.43 -> 34.27 dB at 16), at the best phase 106.5 % (4) to 109.9 % (16), 35.79 -> 35.63 dB. The alpha-tested foliage holds about 2 % of the rise; most of it is low-error pixels on curved surfaces seen at grazing angles (coat, barrel, fences, roof), where the taps blur 2.5 to 3.5 times as much as the reference in the fences; Engeve's bloom also differs between scales, so its reference is off at low frequencies. At Scale 2 and 3 Engeve improves (92.4 to 92.8 %). A narrower variant (the outermost pair weighted so the taps have the variance of the footprint's box) was tried: Engeve Scale 1 at 16 105.7 %, but it gains less in 16 of the 18, so the filter above stays.

After the merge, from main's own tree (Linux, lavapipe; `toa` b6024e4c and `native_replay` 9e2ab6c1, the bytes of the gated side build): unset and `=0` draw the same bytes as main before it in the replays of 16 recordings at Scale 1 and 3, RT_SCALE 0 and 1, plain and play knobs (8 runs, 256 of 256 fields each); `=16` gives the gated side exe's bytes (384 of 384 fields); one game run on map 612 with bloom 1x, FXAA, the feedback rule (default) and `=16` together: validation layer loaded, 0 messages, the three knob lines; fingerprints --det equal the refs (battle-2 225c1106178c, heavy-60 f0d5dc972c52) by default, native off and native 16; regress 12/12 with PCSX2's GS, native-vk and native-vk 16; the launcher's ini e2e passes.

Known limits:
1. Never run on the PC: the GPU cost there is not known and the user has not judged the look. No launcher row.
2. Engeve at Scale 1 (above).
3. macOS has no prebuilt headers yet; the knob is off there with one line.
4. DirectX 12: no variant, frozen.
5. Textures made from targets, sprites and 2D draws are never filtered.
