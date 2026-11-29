# 021: high frame rate (120 / 144 / 240 / unlocked) by in-between frames (design, 2026-11-10)

Status: **design and offline prototype; nothing in the game yet. Decision Needed at the end.**

## Goal and limits

Show more than 60 images a second on the user's display (1920x1080 at 144.475 Hz, GTX 1650 4 GB) and on 120 / 240 Hz
displays.

- The game logic stays at its own rate (decision of 2026-11-06): no delta-time patches. The game is frame-locked;
  what it draws 60 (or 30) times a second is all the motion there is. The extra images are in-between frames drawn by
  the renderer.
- Own implementation. RT64, the N64 recompilation projects and Downhill Revived are design references only.
- The play renderer is PCSX2's GS (`Renderer=pcsx2`), which gets the GIF stream after VU1. The native renderer
  (finding 011) with the VU1 compute shader (finding 016) has the data before the transform, but is experimental.

## What the game's GS stream looks like (measured)

Recordings: `PS2X_GS_RECORD` (every GS primitive with its draw state) from save states on the Linux host; tool
`interp_match.py`.

- **Cadence.** Battles flip the display every field (60 frames a second). The world map draws 30 frames a second
  (4 frames in 7 fields here; finding 019 has 30.0 flips/s on the PC), and so did the cutscene, the dialogue and
  Engeve while walking (4 frames in 8 fields each); Engeve standing and the garden were at 60 in other recordings.
  The rate belongs to the frame, not to the scene, so the scheduler takes each frame's length as it comes. A frame's
  first draws go out before the vsync that shows the previous frame: a frame is "the draws into one display buffer
  until the game turns to the other buffer", not a field.
- **Size.** 9 700 to 21 400 triangles a frame in battles, 25 900 on the world map, 23 400 to 40 100 in towns and cutscenes; 150 to 600
  sprites in skits and menus. 30 to 45 draw states a frame in battles, about 420 in Engeve.
- **The stream's structure is the same from frame to frame.** In a battle (fight-728, four consecutive fields of a
  `PS2X_VU1_TRACE` replayed to GIF packets) 671 of 673 VU1 runs sit at the same place in the next frame with the same
  program, entry and vertex count, and 669 kick the same number of vertices. A vertex the VU1 program culls stays in
  the packet with its no-kick flag (35% of the vertices are not kicked: strip starts and culled ones), so the vertex
  count does not change when the camera moves.
- **Frames are drawn from scratch.** In the battle and Engeve recordings every frame starts with a clear of the
  colour and depth buffer (16 sprites, 32 pixel columns each), sends its textures again (283 uploads a frame in
  Engeve) and draws its small effect targets (four in Engeve) from that frame's own image. Section "Two passes"
  below measures what that allows.

## Three ways to make the in-between frame (ALT3)

`k` = images shown per game frame (2 at 120 Hz, 2.41 at 144.475 Hz, 4 at 240 Hz). GPU load today: at most 18% at
4x internal resolution and 60 frames a second (PC, coordinator's figure); the game is CPU-bound on the EE thread, the
GS thread waits 86% of the time (finding 018).

| | A: GS primitives, PCSX2 path | B: VU1 input, native renderer | C: image based |
| --- | --- | --- | --- |
| What is interpolated | the vertices in the GIF stream (screen position, depth, texture coordinates, colour, fog), matched between two frames | the VU1 programs' input (matrices, model vertices); VU1 runs again per in-between frame | pixels: motion estimated between two finished images |
| Renderer | any that takes the GIF stream: PCSX2's GS today, the native one later | native renderer only | any (works on the output image) |
| GPU, GTX 1650 | one more pass over the frame per extra image: 36% / 43% / 72% at 4x for 120 / 144 / 240 (linear from 18%); no extra render targets, no extra VRAM | the same passes plus the VU1 shader per pass; the native renderer's own cost on this GPU is not measured | motion search and warp per extra image, estimated 2 to 4 ms at 1080p (not measured), plus two kept images and a pyramid (60 to 100 MB) |
| CPU | GS thread only: one more pass per extra image (14% of a field today, so 28% / 34% / 56%), plus the matcher once per game frame (estimate 1 to 3 ms, to measure). The EE thread does nothing more | VU1 again per extra image: 4 ms a field on the CPU today (finding 018), so only with the VU1 shader | none worth naming |
| Added latency | (1 - 1/k) of a game frame: 8.3 / 9.8 / 12.5 ms at 60, up to 29 ms on the 30 frame world map | the same | the same, plus the motion search |
| HUD and text | exact: a primitive that does not move is drawn where it is; a changed digit has no partner and is drawn as the newer frame has it | exact | warps where the scene moves behind the HUD, unless the HUD is drawn apart (it is not) |
| Camera cut | seen from the match rate and the distances; that frame gets no in-between images | seen from the inputs | needs a threshold on the image difference; wrong on flashes |
| Particles, effects | matched in stream order; a particle that appears or dies shows up half a frame early or late; wrong partners are stopped by a distance gate | exact per particle if the game's own list order is kept | smear and halos; thin and fast things (weapons, sparks) break up |
| Edges of moving objects | exact (real geometry, real depth test) | exact | halos where background comes into view |
| Clipping at the screen edge | a triangle that enters the screen already has its position from the frame before (culled vertices stay in the stream), to verify | exact (VU1 clips again) | nothing to show for what was outside |
| Work | new module + a hook in the GS thread's back end + present scheduling | the native renderer has to become the play renderer first | compute shaders in PCSX2's present path, for DX11, DX12 and Vulkan |
| Main risk | PCSX2 has to draw a frame more than once (measured on the native renderer only so far) | months, and depends on finding 011's open items | picture quality in exactly the scenes the user plays (battles with effects, HUD everywhere) |

Variants looked at and dropped: a second PCSX2 GS instance or a second set of render targets inside PCSX2 for the
in-between frame (double the VRAM on a 4 GB card, deep changes in PCSX2's texture cache); extrapolation past the
newest frame (no added latency, but every change of direction overshoots; the matcher of A could try it later with
`t > 1`).

**Recommendation: A.** It is the only one that works with the renderer the user plays with, keeps the HUD exact,
costs no VRAM and leaves the EE thread alone. Its matcher and stream rewriting do not depend on the renderer, so B
can replace the matching later (per VU1 run, with its inputs) without changing the scheduling. C stays the fallback
for the case that PCSX2 cannot draw a frame twice cleanly.

## Prototype (offline, Linux host, lavapipe)

`interp_match.py` reads a recording, splits it into frames, pairs every primitive of frame N+1 with one of frame N,
and writes recordings whose frame has the paired vertices moved to N + t * (N+1 - N). `native_replay` (the native
renderer on lavapipe) draws them.

### Matching

A primitive's key is its draw state (frame buffer by its order of first use in the frame, since the two display
buffers alternate) and its texture coordinates per vertex (S/Q and T/Q in texels: they do not change when the
camera or the model moves). Per key the partners are taken in draw order ("fifo"). What is left pairs up in draw
order within its draw state (scrolling textures, particles). A pair further apart than 48 pixels (or half the
primitive's size) does not count.

| scene (recording) | frames/s | triangles | matched, count | matched, screen area | not moving | moved, median / p99 (px at 1x) |
| --- | --- | --- | --- | --- | --- | --- |
| battle, camera moving (fight-728) | 60 | 21 360 | 97.5 - 99.9% | 86.5 - 99.98% | 0.9% | 3.7 / 26 |
| battle, fast camera and effects (fight-231) | 60 | 19 570 | 94.4 - 99.1% | 99.3 - 99.6% | 1.2% | 7.5 / 47 |
| battle, camera still (battle-2, resume-1655) | 60 | 9 750 | 99.9 - 100% | 97.2 - 100% | 16% | 0.1 / 1.6 |
| Engeve (engeve-heavy, hf-engeve-walk) | 60 / 30 | 40 100 | 100% | 100% | 81% | 0 / 2.3 |
| garden (garden-bridge) | 60 | 30 300 | 100% | 100% | 95% | 0 / 0.1 |
| world map, walking and turning (hf-worldmap) | 30 | 25 900 | 99.1% | 75 - 77% | 0.1% | 12.4 / 50 |
| skit (hf-skit) | 60 | 153 | 100% | 100% | 100% | 0 |
| camp menu, minigames (campmenu, arcade, poker) | 60 | 74 - 592 | 97.3 - 100% | 92 - 100% | 97 - 100% | 0 |
| cutscene (hf-cutscene: battle-tutorial, 5 s in) | 30 | 30 790 | 100% | 100% | 93% | 0 / 0.2 |
| dialogue (hf-dialogue) | 30 | 23 350 | 100% | 100% | 92% | 0 / 0.1 |

(Pairs whose first frame the recording starts inside are left out.)

- Texture coordinates alone pair 86 to 100% of the triangles; the second step (draw order within the draw state)
  brings the rest. The unmatched area on the world map is about 60 of 110 large sprites and 55 of 85 strips of one
  texture; their counts change between frames (110 against 112, 85 against 88), which shifts the draw order pairing
  until the distance gate stops it. Matching
  inside the GIF stream (same VU1 run, same vertex index; see "the stream's structure" above) does not shift.
- "Nearest centre" instead of draw order is worse: 26.7 dB against 30.1 dB on the world map (below), because with
  12 pixels of motion per frame the nearest primitive with the same key is often the neighbour.
- 40 to 62% of the triangles share their key with another one of the same frame (tiled and mirrored textures), so
  the order is what tells them apart.

### Pictures

`interp_match.py proto`: frame K+1 is predicted from frames K and K+2 (K+2's draws with the paired vertices half
way back to K) and compared with the real K+1. That is twice the distance the real use has (K to K+1). "Hold" shows
K again (what 60 frames a second on a faster display does), "blend" is the average of K and K+2.

| scene | predicted | hold | blend |
| --- | --- | --- | --- |
| fight-728, frames 0-2 | 35.95 dB | 20.77 | 23.17 |
| fight-728, frames 1-3 | 29.34 dB | 20.67 | 22.78 |
| fight-231, frames 0-2 | 22.72 dB | 19.17 | 20.99 |
| battle-2 | 49.10 dB | 41.36 | 44.76 |
| resume-1655 | 49.53 dB | 42.21 | 45.63 |
| world map (33 ms a frame, so 67 ms apart) | 30.07 dB | 24.23 | 27.32 |
| Engeve, walking | 48.41 dB | 41.01 | 43.87 |
| skit (nothing moves in these frames) | 54.50 dB | 54.49 | 54.50 |
| cutscene | 49.06 dB | 41.64 | 45.32 |

The predicted pictures are sharp: HUD, text and the hit counter are exact, characters and the camera are half way.
Seen artefacts: on the world map one thin wrong triangle next to the bridge and the far tree sprites missing (wrong
partners in the terrain strips, the case stream matching is for); in fight-231 the burst effect differs from the
real frame (particles are not on a straight line between two frames). The sheets (`state/highfps/<scene>/sheet.png`:
N, N+0.5, N+1 above; real, predicted, blend below) are kept on the build host only (game pictures).

### Two passes

Way A draws a frame several times into the same GS memory: the in-between passes first, the frame as the game sent
it last. That is only right if the last pass leaves the same picture and memory as one pass alone. Test: frame K+1
at t = 0.5, then frame K+1 as recorded, against the recording as it is.

**The picture after the second pass is identical, byte for byte, in every scene tested** (fight-728 two pairs,
fight-231 two pairs, battle-2, resume-1655, world map, Engeve, skit, cutscene; native renderer on lavapipe, and with the CPU
GS as the authority on GS memory for fight-728). The game clears and rebuilds everything it reads, so nothing carries over
from one pass to the next. Not yet tested: PCSX2's GS itself (its texture cache and target tracking), and scenes
with a picture that feeds on itself (motion blur, the save thumbnail, screen wipes).

## Design of A

```
EE thread -- GIF data --> GS thread ----------------------------------------------> PCSX2 GS (gif, vsync)
                           |  frame buffer: the GIF data of the frame that is arriving (N+1)
                           |  at its end:   match with the vertices kept from frame N
                           |                for each display slot before N+1 is due:
                           |                    copy of N+1's data, vertices at N + t (N+1 - N)  -> gif, present
                           |                last: N+1's data as sent                              -> gif, present
                           +- keeps N+1's vertices (position, texture coordinates, colour, fog) for the next frame
```

- **Module** `src/render/interp/` (new, ours): a GIF walker that tracks the registers a vertex is made of and where
  in the stream each value was written; the matcher (per packet structure, then vertex by vertex in stream order,
  checked by texture coordinates and the distance gate); the writer that patches a copy of the frame's bytes in
  place. The in-between stream has the same tags, registers, uploads and draw order as the real one; only vertex
  values differ. A value shared by several vertices (one colour for a strip) is patched only if all of them agree.
- **Frame end**: the first draw into the other display buffer (as measured above), with the vsync that changes
  DISPFB as the fallback for scenes with one buffer.
- **t comes from the clock**, not from a fixed list: each present slot draws the frame at the fraction of the game
  frame that has passed. 120 and 240 Hz get t = 1/2 and 1/4 steps, 144.475 Hz gets its own uneven steps, and
  "unlocked" presents as fast as the passes come. The setting (60 / 120 / 144 / 240 / unlocked, an allowlist in the
  launcher and `toa.ini`) is only the cap on presents per second. A 30 frame scene gets twice as many steps.
- **The real pass always runs, and runs last**, before any data of the next frame is handed to the GS: GS memory
  is then what the game expects. Anything that reads GS memory or cannot wait (a local-to-host transfer, a GS
  reset, a save state, more than 32 MB of buffered data) flushes: the frame goes out as sent, without in-between
  images.
- **No in-between images** when the frame is a cut (fewer than about half of the area matched, to tune), in fast
  forward, in FMVs (their own path), while the game misses its rate so far that the GS thread has no time left, and
  when the setting is 60. Then the stream is passed through untouched, as today.
- **Threads**: everything runs on the GS thread, in stream order; there is no new shared state. The buffer and the
  kept vertices are bounded (one frame each).
- **Cost check before each extra pass**: the pass is skipped when the measured pass time does not fit before the next
  slot, so a slow scene falls back towards 60 instead of making the EE wait for the GS queue.

Latency: frame N+1 is shown (1 - 1/k) of a game frame later than today, because its in-between images come first:
8.3 ms at 120 Hz, 9.8 ms at 144 Hz, 12.5 ms at 240 Hz; on the 30 frame world map 25 / 26.4 / 29.2 ms.

## What is verified and what is not

- Verified (offline, the recordings above): match rates, the pictures, two passes on the native renderer, the
  stream structure in one battle.
- Verified in M1 (below): PCSX2's GS draws a frame twice with the same result in all 11 scenes; matcher time for
  40 000 triangles on the host CPU (2 to 10 ms under load).
- Likely: PCSX2's GS draws a frame twice with the same result, at about the cost of a frame today (the game
  already clears, uploads and redraws everything each frame); `vsync` of `pcsx2gs_api.h` can present the extra images as it is (the field comes from the registers
  the caller passes).
- Unknown, to measure first in the implementation: the cost of an extra pass in PCSX2 (texture uploads are sent
  again each pass); the matcher's time for 40 000 triangles; GPU load at 240 with the user's scale; pacing at
  144.475 Hz with V-Sync together with `PS2X_PRESENT_PACE`; scenes not recorded here (camera cuts, mystic artes,
  screen wipes, cutscenes with motion blur, skits with moving portraits).

## M1: the module on PCSX2's GS (offline, 2026-11-10)

Approved: approach A, M1 offline. Module `src/render/interp/` (`gif_interp.h/.cpp`, no dependencies, standalone CMake
project `toa_interp`); test tools `gif_interp_replay` (a `PS2X_GIF_DUMP` through `libpcsx2gs.so`, plainly or through
the module) and `gs_state_regs`; test tool `render-native/record.py --gif`, `interp_pcsx2.sh`, `interp_matrix.py`
(render-native SKILL.md). Nothing in the game changed.

**How the module cuts and sends frames** (as built; the design above holds):

- A frame is the GIF data from the first draw into one displayed buffer (DISPFB) to the first draw into the other,
  cut at tag boundaries; it is held until the vsync that shows its buffer (at most one frame plus the open one). A
  30-frame scene shows the buffer it was drawing at a flip: that open frame is the one shown.
- At that vsync: for each in-between image a copy of the frame's bytes with the matched vertices' XYZ, ST/Q, RGBA,
  UV and FOG writes set to the mix, then `vsync`; before every pass after the first, one A+D packet puts the
  registers the frame writes back to their values at its start (TEX0 with CLD off); the real pass last, then the real
  vsync.
- Matching, per primitive in draw order: (1) same draw state and texture coordinates (or colours, untextured), the
  nearest of the next 16 such in the previous frame within the gate (max(48 px, half its size)); (2) the same without
  the texture and CLUT addresses (the game moves all its textures in GS memory when an effect needs room: fight-728
  frame 35, 62 of 25 458 primitives matched before this pass); (3) draw order within the draw state. The displayed
  buffers count as one target; other targets by address.
- Passthrough (frame sent as it came, no in-between image): no previous frame, a local-to-host transfer, a tag that
  draws into both displayed buffers, a register the frame writes before reading whose value at its start is unknown
  (transfer registers only count when read first), more than 24 MB held, `Flush()`, the first
  vsync and the first vsync of a newly displayed buffer.
- Cut (passes sent unmoved): less than 20% of the area whose draw state the previous frame had is matched, or less
  than 25% of the area has such a state. Area is clipped to the scissor (effects draw large triangles mostly outside
  the picture).

**Two things the test had to get right first.** (1) A dump starts after the state load, and PCSX2 resets its GS
registers with the VRAM: registers ToA sets once (TEXA, COLCLAMP, PABE, DIMX, context 2) were missing and every replayed
image was flat grey. `gs_state_regs` writes the A+D packet the state load sends (same fields as
`ps2_save_state.cpp`'s `replayRegisters`), sent after the dump's VRAM. (2) lavapipe on several threads is not
deterministic for PCSX2 (two plain runs of the Engeve dump differed by up to 41 levels on about 19 000 pixels in 8
of 40 images: draws that read their own target); on one thread (`LP_NUM_THREADS=0`) two plain runs are identical, and
each scene runs `ref` twice as the control.

**Results** (`interp_matrix.py`, 11 scenes recorded from the regression and fps-matrix states, 40 vsyncs each,
lavapipe on one thread, host load 13 to 16 on 6 cores, so times are noisy; `state/interp-m1.json`):

| Scene | Frames | Interpolated | Matched (count / area) | Match ms (median / max) | Patch ms | Plain field ms | In-between ms | Max prims |
|---|---|---|---|---|---|---|---|---|
| arcade | 37 | 36 | 1.000 / 1.000 | 0 / 0 | 0 | 17.3 | 14.6 | 74 |
| battle-2 | 38 | 36 | 1.000 / 1.000 | 0.6 / 7.2 | 1.1 | 30.7 | 33.0 | 8 972 |
| cutscene | 18 | 16 | 1.000 / 1.000 | 4.3 / 8.3 | 5.8 | 47.4 | 49.2 | 30 788 |
| dialogue | 18 | 16 | 1.000 / 1.000 | 2.1 / 6.7 | 3.3 | 37.9 | 41.4 | 23 353 |
| engeve-walk | 18 | 16 | 1.000 / 1.000 | 3.5 / 4.3 | 4.4 | 63.1 | 64.5 | 40 144 |
| fight-231 | 38 | 36 | 0.993 / 0.954 | 2.6 / 12.4 | 2.5 | 49.0 | 32.3 | 20 260 |
| fight-728 | 38 | 35 | 0.945 / 0.957 | 2.6 / 11.2 | 2.6 | 38.4 | 37.6 | 25 866 |
| garden | 18 | 16 | 1.000 / 1.000 | 2.4 / 21.0 | 4.3 | 35.6 | 40.1 | 30 325 |
| menu | 38 | 36 | 1.000 / 1.000 | 0 / 0 | 0.1 | 42.7 | 21.9 | 568 |
| skit | 18 | 16 | 0.985 / 0.999 | 0.7 / 1.2 | 1.5 | 30.6 | 36.3 | 14 326 |
| worldmap | 18 | 16 | 1.000 / 0.994 | 1.6 / 5.5 | 2.3 | 26.2 | 31.1 | 22 000 |

- **Gate: identical second pass, all 11 scenes.** Every real image of `ref2` (plain again), `twice` (each frame drawn
  twice, unmoved) and `lerp` (one in-between pass at 0.5, then the real pass) is byte-identical to `ref`. So the
  restore packet and the extra pass leave no trace in what the game shows.
- 30-fps scenes (Engeve, world map, cutscene, dialogue, garden, skit) show 18 frames in 40 vsyncs and are
  interpolated like the 60-fps ones. No scene has a local-to-host transfer. No cut: fight-728 frames 35 and 36
  (texture move, then a particle effect that respawns 19 000 triangles; checked in the images, no camera cut) were
  cuts before the loose-key pass and the 20% rule. fight-728 frame 34 is passthrough because a UV register is not
  known at the dump's start; in the game the module sees the stream from boot.
- Cost on the host CPU: parse 0.2 to 3.6 ms per field, match median at most 4.3 ms (max 21 ms, garden, under load),
  patch at most 5.8 ms. `--bench 40000` (the largest frame repeated to 40 000 primitives, a worst case for the
  window search) 2.2 to 10 ms across runs. An in-between pass costs about as much as a real field on lavapipe (the GIF
  part is 0.5 to 3.4 ms of it); this is CPU rasterisation and says nothing about the GPU.
- The in-between images (fight-728, world map) lie between their neighbours; content that only exists in the newer
  frame appears in the in-between image, as the design says for approach A.

**Open after M1:** pass cost on a GPU (M2, in the game); matcher time on an unloaded host; why also read-tracking
the UV register changed fight-728 images 36 to 39 (reverted, only the transfer registers are read-tracked);
`GIF_INTERP_WHY` (env-gated debug print, O(n^2)) is still in the module.

## M2: the hook in the game (2026-11-10)

`PS2X_FRAME_RATE=120` (allowlist 60 / 120, read once; unset or 60 leaves the GIF path, the GS queue size and
`PS2X_PRESENT_PACE` as they were). Reviewed by linux-port before the edit.

- `gs_pcsx2_backend.cpp`: `RawGif` feeds `toa_interp` instead of the GS; `VSync` asks the module for `k - 1` in-between
  images, `k = 2 x` the fields the previous frame was shown (1 for a 60 frame scene, 3 for a 30 frame one, `t = i/k`).
  The module's sink sends GIF data to the GS and presents each image on a slot 1/120 s after the previous present
  (2% short; hold in 1 ms steps, SDL's high resolution delay on Windows). A field gets two present slots; a field
  with no new frame whose slots the previous frame's in-between images used presents nothing (30 frame scenes: 4
  presents in one field, none in the next).
- Cost check before each frame: no in-between images when the in-between passes plus the real pass (moving averages
  of their send + present time) would not fit in 90% of the frame's fields, when the game thread waits for the GS
  thread or the GS thread is 2 fields behind (`SetWaitProbe`, from `GSThreadedBackend`; the same probe ends a hold),
  or when the matching took over 4 ms (`Config::matchBudgetMs`). Fast-forward: the module flushes every field and the
  presents are skipped as before (16 ms). Flush before a FIFO read, `ReadTransfer`, `SnapshotVram`; flush and a new
  module at a state load (`Initialize`) and a GS reset.
- F3: "Screen" counts every present, "Game" (the EE's flips) is not touched; `PS2X_FRAME_TIMES` writes a row per
  present (in-between rows have `image_changed` 1). A `[gs] frame rate 120` summary every 600 shown frames (and once
  after 120): interpolated, cut, skipped for cost / matching, passthrough, match ms p50/p99/max, pass ms.
- `PS2X_FRAME_RATE_NO_COST=1`: tests only, in-between images whatever they cost (lavapipe's CPU GS never fits).

**Linux gate** (`render-native/m2_gate.py`, exe sha256 `5fa141f802c4`, 8 regression states, PCSX2's image every 30
fields, 12 after the load, lavapipe on one thread):

| State | Real images 120 = 60 (forced) | Interpolated of 120 (forced) | Match ms p50 / p99 / max | EE % 60 / 120 (cost check on) |
|---|---|---|---|---|
| garden-bridge | 12 of 12 | 105 (13 over 4 ms) | 2.49 / 6.85 / 8.60 | 53.3 / 52.5 |
| mansion-hall | 12 of 12 | 116 | 1.91 / 5.37 / 5.70 | 76.0 / 71.2 |
| battle-2 | 12 of 12 | 118 | 0.80 / 1.98 / 2.46 | 50.2 / 48.9 |
| resume-1655 | 12 of 12 | 118 | 0.76 / 2.38 / 2.39 | 48.4 / 45.9 |
| resume-1704 | 12 of 12 | 118 | 0.90 / 1.82 / 3.00 | 48.4 / 48.4 |
| resume-1730 | 12 of 12 | 117 | 1.36 / 3.56 / 4.58 | 65.7 / 69.0 |
| resume-1747 (Engeve) | 12 of 12 | 54 (64 over 4 ms) | 4.13 / 7.33 / 7.34 | 47.7 / 46.8 |
| resume-2033 | 12 of 12 | 118 | 0.06 / 0.12 / 0.13 | 60.0 / 59.2 |

- The control (a second 60 run) is identical in every state, and the 120 run with the cost check on is identical
  too. With the cost check on, lavapipe never fits (a real pass is 28 to 59 ms on the CPU), so every frame is
  skipped and the EE speed stays as at 60, within the host's run-to-run spread (the host ran other sessions' jobs;
  60-vs-60 earlier the same day: 68.7 / 68.5 in mansion-hall). Forced, the EE runs at about half speed: the GS
  thread does two passes on the CPU.
- 30 frame scenes (garden, hall, sea_d17, Engeve) show one field without a present per frame, as planned.
- Engeve's matching (40 000 primitives) is close to the 4 ms budget on this loaded host: half its frames went over.
  The PC run decides whether 4 ms is right there (the summary prints p50/p99/max).

**Second Linux gate** (exe sha256 `db950c01361f`, the same hook plus the layout checks, the new summary fields and
`PS2X_FRAME_RATE_SNAPSHOTS`; the coordinator asked for proof that 120 takes effect):

| State | Real 120 = 60 | Presents per emulated s (forced) | Interpolated / match > 4 ms / passthrough, of 120 | Match ms p50 / p99 / max | In-between images between their neighbours / moving | PSNR vs blend (median) |
|---|---|---|---|---|---|---|
| garden-bridge | yes | 113.5 | 108 / 10 / 2 | 2.45 / 6.68 / 6.82 | 30 / 51 | 45.9 |
| mansion-hall | yes | 117.4 | 116 / 2 / 2 | 1.79 / 5.02 / 8.64 | 56 / 66 | 42.3 |
| battle-2 | yes | 117.9 | 118 / 0 / 2 | 0.78 / 1.66 / 2.44 | 45 / 45 | 45.9 |
| resume-1655 | yes | 117.4 | 117 / 1 / 2 | 0.69 / 1.50 / 4.43 | 44 / 45 | 47.2 |
| resume-1704 | yes | 117.4 | 117 / 1 / 2 | 0.80 / 2.21 / 4.61 | 42 / 42 | 46.2 |
| resume-1730 | yes | 118.6 | 118 / 0 / 2 | 1.22 / 2.69 / 2.71 | 55 / 66 | 57.5 |
| resume-1747 (Engeve) | yes | 107.1 | 95 / 23 / 2 | 3.02 / 5.84 / 6.37 | 43 / 48 | 43.0 |
| resume-2033 | yes | 117.9 | 118 / 0 / 2 | 0.05 / 0.10 / 0.10 | 45 / 45 | 57.5 |

- The passthrough frames are the first two after the state load ("no previous frame"). At 60 there are 59.9
  presents per emulated second.
- "Between": the image differs from both neighbours (the real image before it and the frame it leads to) and is
  closer to each than they are to each other.
  - 360 of 408 pass.
  - The others are left for the PC artefact sheet: large moves, or primitives drawn where neither neighbour has them.
- EE % forced is 18 to 32, against 51 to 76 at 60: lavapipe's GS does two CPU passes, plus the snapshots.
- With the cost check on (state/m2-gate-20261110-154126): every frame is skipped, there are 59.9 presents, and the
  images are identical. EE % 60 / 120 moved by up to ±15 in both directions while other sessions' jobs ran, so
  that run does not measure EE % (the 13:10 run on a quieter host: within ±5).
- Fast-forward at 120 (`PS2X_FF_FORCE=8-14`, off, on 6 s, off; forced in-betweens, 20 images):
  - battle-2: 60, 60 and 120 identical, so no held frame is lost;
  - garden-bridge: the two 60 runs already differ with fast-forward, so that case says nothing.
- Save state at 120: written at field 200 of Engeve, then loaded at 60, 60 and 120. The images are identical, with
  no new log problems at 120 in any run.
- Builds: tools-only g++ (`TOA_TOOLS_ONLY`) compiles toa_interp and both back-end files; clang-cl (Windows) is the
  packet's build. MSVC has not been tried.

**Open for the PC packet:** frame times at 120 with the pinned card (1920x1080, Scale 3); the GPU cost of a pass; the
match times on the PC CPU at base clock; artefacts in motion.

The world map (linux-port, finding 019) runs at two rates:
- Standing or turning, it uses the game's vblank interval 2 (byte `0x5d650c`), so it is a 30 frame scene: 4 presents,
  3 of them in-between.
- Walking, it uses interval 1.
M2 needs no flag for this: `k` comes from the fields since the last shown frame. On a switch, the first frame after
it uses the old `k` once.

## M3 design: clock-driven t, 144 / 240 / unlocked (2026-11-10, design only, no code)

Why: M2's fixed 120 with `t = i/k` fits a 120 Hz display only. On the user's 144.475 Hz display under V-Sync, a
fixed 2 presents per field (2.41 display refreshes per field) gives a 2-3-2-3 judder by design. M3 takes each
present's `t` from the time the present will reach the screen.

**Window.** Frame N's GIF data is held until its vsync (as in M2). From then until the next game frame is shown, the
GS thread shows the way from frame N-1 to frame N.
- Window length: `D = fields x field period`. The field period is measured as an average of the vsyncs' arrival
  times at the GS thread, not the nominal 16.68 ms, so slow EE scenes stay right.
- Present `p` at predicted screen time `s_p` gets `t_p = (s_p - w_N) / D`, where `w_N` is the window start.
- The last present with `t_p >= 1 - P/2` (P = display period) is the real pass. Its image is the frame itself,
  so the images at whole `t` stay byte-identical to 60, as in M2.
- Presents carry their phase from one window to the next, so a 2.41-presents-per-field rate comes out as
  2, 2, 3, 2, ... on fixed clock points: images reach the screen evenly spaced in time, and nothing judders.

**Predicting `s_p`:**
- V-Sync on: `s_p` = the last present's completion plus P. P comes from the display mode's refresh rate (SDL),
  corrected by an average of measured present intervals. The hold before a present goes away: the swap itself
  waits for the display, and the pass is sent as soon as the previous present returns.
- V-Sync off, or unlocked: present as soon as a pass is ready. `s_p` = now plus the average pass time, with a
  frame-rate cap (`FrameRate=144` / `240`, presents not closer than 1/cap).
- PS2X_PRESENT_PACE stays off with it (as in M2).

**Cost and fallback:**
- Before each pass: skip the pass if it would not finish before `s_p` (pass average) or the window has no room
  for the real pass. A skipped pass costs a present, but `t` still follows the clock, so motion stays correct at
  a lower rate.
- Same probe as M2: an EE wait or a GS thread 2 fields behind ends the window's in-betweens.
- Matching:
  - If the PC numbers show Engeve over the 4 ms budget often, move the match to a worker thread fed with the
    frame's segments as they arrive (the GIF data is complete before its vsync), and drop the per-frame budget.
  - Otherwise raise the budget by the cost check's spare time.
  - The PC numbers decide.

**Latency:**
- M2 shows frame N about half a field after its vsync.
- M3 shows it at the end of its window, up to one game frame later than at 60 (16.7 ms in 60 frame scenes,
  33 ms in 30 frame scenes).
- Option: shift the window by a fixed offset `o` in (0, 1), so the real pass lands earlier. The in-betweens of
  the next window then start from `t = o`, which shortens the visible motion only for the frame after a stall.
- Default `o = 0`. Measure input-to-photon on the PC before changing it.

**Settings:**
- `toa.ini [Display] FrameRate=60|120|144|240|unlocked`, read through an allowlist. `display` = the display's
  rate is a later option.
- Launcher at M4, with skit-hle.
- Default 60 = passthrough as today.

**Gates:**
- Linux:
  - real images identical to 60 (as M2);
  - a replay test that a forced clock (`t` list) gives the expected in-between images (`gif_interp_replay` takes
    a `t` list);
  - the presents' `t` spacing evenly follows a simulated 144.475 Hz clock, using present-pace's simulator
    (recorded PS2X_FRAME_TIMES).
- PC:
  - present interval p99 within 1.5 display periods;
  - judder metric: the standard deviation of `delta t / delta s_p` per window under 10 %;
  - EE % at the high rate ≥ the 60 run's − 2;
  - no new log problems;
  - artefact sheet.

**Risks:**
- 30 ↔ 60 switches (world map, battle start): one window with the wrong `D`. Detect it from the fields since the
  last frame, as M2 does.
- Frames later than `D` (EE stall): `t` clamps at 1, so the real image stays on screen until the next frame and
  nothing extrapolates.
- FMV and menus: static views pass through.
- GPU cost at 240 Hz and Scale 3: 3-4 GS passes per field. The cost check limits it, and the PC numbers from M2
  give the pass cost.

## M3: implementation and first Linux gate (2026-11-10, outside the main tree)

Where: a snapshot (the `cur` folder; gs_pcsx2_backend.cpp, gif_interp.h/.cpp; `base/` = the main tree's versions),
built into a side build folder by `m3_overlay.sh build`. Not merged: the coordinator's
order is the PC M2 results first, then a PC M3 packet.

**What the code does (and where it differs from the design above):**
- `PS2X_FRAME_RATE` = 60 | 120 | 144 | 240 | unlocked (allowlist; env only, toa.ini later). Unset or 60: no module,
  as before. 120 is clock-driven too; `PS2X_FRAME_RATE_FIXED=1` keeps M2's `t = i/k` at 120.
- Present slots: a grid P = 1000 / rate ms apart (`PS2X_FRAME_RATE_HZ`: the display's exact rate within 5 %, e.g.
  144.475) that runs on from slot to slot, not from when a present returned; behind it by more than P (a slow
  pass, a stall): it restarts from now. The GS thread holds until the slot (1 ms steps, ended by the M2 probe).
  Not done: the V-Sync feedback of the design (`s_p` from the last present's completion). On the PC, with V-Sync
  on, hold and swap wait add up; the PC M3 packet has to show whether the grid alone is enough.
- Window: starts at the vsync that shows the frame, through a slow lock (10 % per window) on the vsync arrival
  times, reset when off by more than 4 ms; length = fields since the last frame (at most 2) x the measured field
  period (average of intervals within 0.5-1.5 fields).
- The module asks the sink for each in-between pass (`Sink::Between`, `Interpolator::kAskSink`, at most 8 per
  frame): `t = (slot - window start) / length`, computed when the pass is built.
- Real pass: always sent last, so the GS ends each frame as at 60. It is presented only when no in-between pass
  was sent (cost, matching over budget, passthrough: then at the grid slot nearest the window's end). After
  in-between passes, the slot past the window's end belongs to the next frame, which shows it as its own small t.
  The design's "real image in the last slot" is `PS2X_FRAME_RATE_SNAP=1` (A/B): it put each real image up to half
  a period off its time, judder 0.21 against 0.035 on battle-2 at 144.
- Cost check: in-between passes only if the pass and real averages fit in 90 % of the window; then each pass must
  leave room for the real one before the window's end.
- No new frame at a vsync (30 frame scenes, a late game): a present only when the screen has had none for 0.9
  field (the real image, if it was not presented).
- Test knobs: `PS2X_FRAME_RATE_SIM=1` (virtual clock, a field = 16.683 ms, passes free: the Linux host's lavapipe
  GS cannot run at the rate), `PS2X_FRAME_RATE_TLOG=<file>` (one row per present: field, ms, t, between).
  With `PS2X_FRAME_RATE_SNAPSHOTS` a real pass that is not presented is presented for its image only, outside the
  clock.
- Summary line added: `clock: N real passes not presented`.

**Linux gate** (m2_gate.py, `--rates 60,60,120,144,240 --shots 6 --env PS2X_FRAME_RATE_SIM=1`, exe 40244fbd; 6 of
the 8 states, the other two held while the B3.3.4 packet gates ran):

| rate | real images = 60 | interval p50 ms | judder rms (per state) | presents / emulated s |
|---|---|---|---|---|
| 120 | 6 / 6 states identical | 8.333 | 0.021 - 0.058 | 98 - 119 |
| 144 | 6 / 6 | 6.944 | 0.015 - 0.058 | 120 - 142 |
| 240 | 6 / 6 | 4.167 | 0.026 - 0.091 | 230 - 248 |

- Judder = RMS of each present pair's game-time speed against the median (`spacing_check`); the design's limit
  is 10 %. 240 is the tightest (0.09 in garden-bridge, mansion-hall, resume-1730).
- Interval p99 of 33-35 ms in some states: frames over the 4 ms match budget get no in-between images (the
  host was loaded; match p99 up to 35 ms on lavapipe).
- EE % at the high rates is not a measure here: the simulated clock makes the passes free, but lavapipe still
  draws them on the CPU.
- Not yet: the last 2 states, a FIXED-120 A/B against M2's table, SNAP A/B on all states, the replay test with a
  `t` list.
- The two remaining states on the same exe also check out (8 / 8; resume-1747 is the slow one: match over 4 ms in
  41-49 of 120 frames, interval p99 33-41 ms). This exe has no full tree hash: the M3 sources sat on the main tree as
  it was at 17:41. All runs on it are a pre-check only.

**Official Linux gate** (2026-11-10).
- Exe 80897a52 (`state/m2-gate-20261110-191241`), built by `snap_build.py --lib`.
- The source is a frozen snapshot, tree f9a6df44 (402 files). It is
  src-022-20261110-1743 plus the three M3 files. generated, launcher and thirdparty come from the main tree, tree
  f190f6d8.
- The lib is libpcsx2gs f1dea273, the regression baseline.
- Same options as above, all 8 states.

| rate | real images = 60 | interval p50 ms | interval p99 ms (per state) | judder rms (per state) | presents / emulated s |
|---|---|---|---|---|---|
| 120 | 8 / 8 states identical | 8.333 | 8.334 - 33.334 | 0.0001 - 0.049 | 110 - 125 |
| 144 | 8 / 8 | 6.944 | 6.945 - 41.667 | 0.003 - 0.062 | 114 - 148 |
| 240 | 8 / 8 | 4.167 | 4.167 - 37.5 | 0.0002 - 0.096 | 236 - 264 |

- In the states without a slow match (resume-1730, resume-2033), p99 is one slot and judder is at most 0.005 at
  120 and 144.
- The high p99s and the 0.08-0.096 judder at 240 come from frames over the 4 ms match budget. Those frames get no
  in-between images (resume-1747: 30 of 120 at 144). This is the loaded host's lavapipe, not the clock.
- Some runs print no `[gs] frame rate` summary (`None` in the table): the run ended before the summary interval.
  Their spacing comes from `PS2X_FRAME_TIMES` as for every run.

## M2 on the PC, D1/D2 and the limit of approach A (2026-11-10)

PC run (exe 4af42028, build/pc-runs/b334-1110/m2/summary.md): 120 lowered the base frame rate. Engeve: 2332 of 2520
frames skipped for "match over 4 ms", flips p5 27.9 against 29.8 at 60, EE % min 97.1 against 98.6. fight-boss:
2371 of 4920 frames skipped for cost, flips p5 57.8 against 59.9.

Why (autopsy):
- Parse, Finalize, Match, the in-between passes and the real draws all run on the GS thread.
- The frame is held up to its vsync. The overlap of EE and GS that 60 has is lost.
- The match budget was checked only after the whole match: up to 17 ms spent, then thrown away.
- The EE pays at its sync points with the GS thread (read-backs, a full queue).

Measured on the build host (gif_interp_replay --mode stats, 9950X under load):

| Scene | Primitives / frame | Bytes / frame | Parse / vsync | Match | Patch / pass |
|---|---|---|---|---|---|
| Engeve | 40.1k | 3.3 MB | 2.4-2.7 ms | med 3.2-3.3 ms, max 5.4 ms | 4.3-4.5 ms |
| fight-728 | 25.5k | 1.9 MB | 2.3 ms | med 1.5-1.9 ms | 2.3 ms |

Changes (snapshot overlay of src-m3b335fl-2049):
- **D1.** The match checks the clock every 256 primitives and stops at the budget. A heavy frame now wastes about
  4 ms, not the whole match; `FrameStats::matchDone` gives the part done. The pass bytes, pairs and segments reuse
  their buffers from frame to frame.
- **D2, adaptive bypass.** The interpolator steps aside:
  - after 3 frames in a row skipped for cost or matching;
  - at once when the game thread waits for the GS thread.
- In bypass, the GIF data and vsyncs go straight to PCSX2's GS as at 60: no hold, no parse, no cost per frame.
- Every second there is a check from the GIF bytes per field alone. The entry load (cost or match against its
  limit) is scaled by the bytes now against the bytes at the entry; above 1.2, nothing is parsed.
- Otherwise a probe restarts the interpolator, at most after 1 s, then 2, 4, 8 s while probes fail.
- `PS2X_FRAME_RATE_BYPASS=0|1` is an A/B knob only (never in toa.ini or the launcher); unset = auto.
- Left different from 60 in bypass: the threaded back end's queue of 128 chunks (64 at 60). To be shown by EE % and
  flips.

**Limit of approach A.** Every in-between image is the whole frame drawn again on the GS thread (the CPU side of
PCSX2's HW renderer). On the PC's CPU (2.5 GHz, no turbo) heavy scenes do not fit:
- Engeve: matching alone is over budget, at least 40k primitives and 3.3 MB a frame. It will most likely always be
  in bypass, which means plain 60.
- fight-boss: one pass plus the real draws are over 90 % of the field.

With D2 such scenes are never worse than 60; high FPS appears only where a full redraw fits.

**D4 (later, not now).** Patch and redraw on the GPU: the vertex patch in a compute pass and the in-between drawn
from the real frame's GPU data, not by sending the GIF stream through PCSX2 again.

**M3 present bug after a flush (found by the D2 gate, fixed in src-m3d2-20261110-2210, test knobs added in
src-m3d2-20261110-2213).**
- Symptom: the D2 gate with the cost check differed at one field of 8 states (resume-2033, field 210, the camp
  menu cursor). The 120 image at field 210 was byte-identical to the real present of field 209, and field 210 had
  no present. One frame was shown for two fields and the next one was never shown on its own: a one-frame hitch on
  screen. The EE did not drift (fields 240 on identical).
- Cause: after a D2 probe, the new interpolator knows no displayed buffer yet, so its first two vsyncs (no buffer
  known, then the other buffer seen for the first time) flush the frame's GIF data to the GS without a frame of
  their own. `InterpPresent` then took the "no new frame" branch (a 30 frame scene's second field). That branch skips
  the present when the screen had one within 0.9 field, by the real clock. When the GS thread took the two vsyncs
  close together, field 210's registers never reached the GS.
- Where else: the same branch after a state load (the first two fields, outside the gate's fields), after a draw
  into the buffer on screen, or after a read-back flush in a field without a frame. The M3-only exe did not show it
  in the tests. The play build has the M3 code but high FPS off, so the user never hit it.
- Fix (gs_pcsx2_backend.cpp only): `g_flushedGif` is set when the interpolator sends GIF data outside a pass (no
  `InterpPass` open) and cleared at every `g_api->vsync`. With it set, the "no new frame" branch presents, as the 60
  path would. GS thread only, like the other D2 and M3 state, so no atomic is needed.
- Test knobs (tests only, not in toa.ini or the launcher): `PS2X_FRAME_RATE_PROBE_AT=<field>` forces a probe whose
  first interpolator vsync is that field; `PS2X_FRAME_RATE_FLUSH_PRESENT=0` restores the old skip (A/B: the repro
  must fail with it); `PS2X_FRAME_RATE_BYPASS_LOG=1` logs each entry and probe with its field. `m2_gate.py --every 1
  --after 0` compares the first fields after the state load.
- The fix goes into the main tree with D2, because the M3 code is already in the play build.

## D3 analysis: in-between share in heavy scenes (2026-11-11, offline, no code in the game)

Sources:
- PC: packet-m2-1110, exe 4af42028, before D1/D2.
- Build host: GIF dumps through `gif_interp_replay --mode stats` and a scratch copy of the matcher with counters
  (a side tree, not in the main tree), plus `d3_static.py`. The host was under load (load average 7.8), so
  these timings are not clean.

Where the frames go at 120 on the PC:

| Scene | Frames | Interpolated | Cost skips | Match > 4 ms | Match ms p50 / p99 |
|---|---|---|---|---|---|
| engeve-heavy | 2520 | 54 (2 %) | 132 | 2332 (93 %) | 4.89 / 13.16 |
| fight-boss | 4920 | 1947 (40 %) | 2371 (48 %) | 601 (12 %) | 3.20 / 7.25 |

Per phase (build host, per frame):

| Scene | Primitives | Parse / field | Match (hash pass / the rest) | Patch / pass |
|---|---|---|---|---|
| engeve-walk | 40.1k | 2.6-2.8 ms | 3.5-4.6 ms (3.0 / 0.4) | 5.3-5.4 ms |
| fight-728 | 25.5k | 2.2-2.3 ms | 1.7-1.8 ms (1.3 / 0.2) | 2.3 ms |
| battle-2 | 9.0k | 1.5 ms | 0.4 ms | 1.1 ms |

Frames are skipped for time, not for failed pairs:
- Engeve matches 99.99 % of primitives and 100 % of the area. Only 34 primitives over 16 frames were left, all with
  zero area.
- fight-728 matches 94.5 % by count and 95.7 % by area. About 1230 primitives a frame are left, almost all triangles
  in the effect target at FBP 0x70:
  - 54 %: same draw state, other signature, moved over 32 px (particles);
  - 31 %: draw state not in the previous frame (effects starting);
  - 14 %: other signature, moved up to 32 px.
- Those primitives are drawn where they are in the real frame and cause no skip.

Counters from the scratch matcher:
- Draw order is stable. Each pair is the one after the previous pair, `pair[i] == pair[i-1] + 1`:
  - Engeve: 100 % of matched primitives;
  - battle-2: 100 %;
  - fight-728: 92.4 %.
- Trying the previous frame's primitive after the last pair first (same key, same vertex count, within the gate)
  finds the pair for 99.2 % (Engeve), 100 % (battle-2) and 84.6 % (fight-728) of all primitives.
- The hash pass (`Fifo` build and `Take` for every primitive) takes 3.0 of Engeve's 3.4 ms.
- Unmoved primitives (all vertices at the same position): Engeve 82.6 %, battle-2 20.8 %, fight-728 0.8 % (the battle
  camera moves).
- `Moved` copies the 3.3 MB stream and computes every write of every matched vertex again for each pass, unmoved ones
  too. At 120 a 30 frame scene asks up to three passes, so Engeve pays this up to three times a frame.
- `d3_static.py`: whole GIF packets byte-identical to the field one or two before. Engeve while walking 43 %,
  battle-2 12 %, fight-728 2.5 %. A shortcut over identical packets alone saves little.

Options:

| | What | Architecture | Engeve share (now 2 %) | fight-boss share (now 40 %) |
|---|---|---|---|---|
| A | Inside `gif_interp.cpp`. Match: try "after the last pair" first and use the hash tables only for the misses. Patch: build the list of writes whose vertex differs from its pair once a frame, then each pass copies the stream and writes only those. | none (internal, same interface) | likely 50-90 % | about 45-52 % |
| B | A, then parse, match and patch on a worker thread, so the GS thread only sends passes and presents | yes (threads, ownership of segments) | as A, fewer "busy" bypass entries | about +5 points over A |
| C | D4: patch and redraw on the GPU | yes (large) | high | the only option that reaches 80 % or more |

Estimates:
- A, Engeve match: 4.9 ms → about 1 ms on the PC. That is 40k sequential key compares, plus a hash table built only
  if a primitive misses.
- A, Engeve patch: 8 ms → about 2 ms a pass on the PC (17 % of the writes plus a 3.3 MB copy).
- After A, Engeve is limited by the cost of a pass through PCSX2 (send + present of 3.3 MB). That cost was never
  measured on the PC, because the pass was always skipped first. The Engeve range is wide for this reason.
- fight-boss is limited by `(pass + real) > 0.9 field`. A removes only its 12 % of match skips. B does not make
  PCSX2's pass cheaper either.

Risks of A:
- Bit-identical output depends on skipping writes whose lerp gives back the same value. The gate checks it:
  `gif_interp_replay` twice/lerp against ref on the 11 dumps, and m2_gate SIM/load/BYPASS.
- Scenes with a changing draw order fall back to today's hash pass, at today's cost.

Recommendation: A now, offline gate, then one PC run (Engeve, fight-boss, world map) for the share and the pass cost.
B only if the PC shows the GS thread is still the limit after A. C stays the later D4.

## D3 option A: in-order matcher and changed-only patch (2026-11-11, snapshot src-d3-20261111-0208)

Approved by the coordinator with an exactness gate. A frozen snapshot (tree
361bcb0c), from src-b336 (tree 9c4f3f4e). Only `src/render/interp` differs: `gif_interp.cpp`, `gif_interp.h`,
`tools/gif_interp_replay.cpp`. Without `PS2X_FRAME_RATE` the module is not used, so 60 is unchanged.

**Matcher, pass 0 (exact by construction).** The candidate is the previous frame's primitive after the last pair,
j = last + 1. It is taken only when:
- j is the cursor (one past the highest taken index);
- it has the same key;
- no untaken primitive with that key lies behind the cursor (a count per key, `KeyCount`);
- it moved at most the limit and at most half a pixel.

Then j is its key's first untaken entry. The old `Take` scans from that entry and stops at the first score of 0.5
or less, so it would return the same j.

Everything else goes to the old key table. The table is built at the first miss, from the untaken primitives only.
`Take` skips the taken ones (lazy deletion; they are not counted in the window).

The first version switched the fast path off after a bad start (hits·4 < misses after 256 misses). In Engeve this
ended it after about 516 primitives, at 0.3 % hits. Now the switch is per frame: if the previous frame had under
25 % hits, the frame uses the table alone, and every 8th frame tries again. Without any switch, the fast path
finds 93.1 % of the primitives in Engeve and 0.7 % in fight-728 (probe build). `GIF_INTERP_REFERENCE=1` uses the table alone.

**Patch.**
- A frame's first pass also records the writes whose two vertices differ bitwise, or that have a non-finite value.
- Later passes rewrite only those writes. For a finite a, lerp(a, a, t) does not depend on t, so the other bytes are
  the same in every pass.
- Ask path (M3): in place.
- Fixed path: a copy of the first pass, then the changed writes.

**Gate a/b (pairs and bytes): PASS.**
- `GIF_INTERP_CHECK=1` compares every frame against the old matcher (`MatchReference`, verbatim) and every pass
  against the old full patch (`MovedReference`).
- 11 dumps × {`--passes 1`, `--passes 3`, `--ask 3`}: 33/33 runs, 0 pair differences, 0 pass differences over
  1925 passes. Budget stops: 0.
- Re-run on the final code. The run with the old switch also passed, but it hardly exercised the fast path.
- Fuzz (`d3_fuzz`, random segments with duplicates, swaps, drops, inserts, sub-pixel moves, -0/NaN/inf): seeds 1 to
  7, 20k to 50k cases each, about 4.9M pairs and 200k passes per 50k cases. All identical to the reference.

**Mutation check.**

| Mutation | Replay (11 dumps) | Fuzz |
|---|---|---|
| Behind check dropped | not caught (no dump has the case) | caught |
| All writes marked static | caught (32/48 passes differ) | caught |
| ≤ 0.5 rule dropped | caught (6 dumps) | caught |

**Host timing ("tidak bersih": load 8 to 11 on 6 CPUs).** Per-frame minimum of 3 interleaved runs, p50/p90 in ms,
from `state/d3/timing/summary.txt`.

| Scene, passes | match before → after | patch before → after | match+patch before → after |
|---|---|---|---|
| Engeve, 3 | 3.22/3.70 → 2.47/2.79 | 13.60/16.44 → 7.46/10.46 | 16.68/19.58 → 9.93/12.98 |
| Engeve, 1 | 2.80/3.32 → 2.10/2.46 | 4.33/5.31 → 4.98/5.90 | 7.22/7.99 → 7.10/8.29 |
| fight-728, 3 | 1.78/2.40 → 1.73/2.44 | 6.87/8.03 → 6.51/7.42 | 8.74/10.31 → 8.38/9.74 |
| fight-728, 1 | 1.45/2.15 → 1.55/2.20 | 2.25/2.59 → 2.43/2.77 | 3.80/4.55 → 4.02/4.77 |

- With one in-between (120), the first pass pays for the record. Measured in a probe build: 0.26 ms in Engeve
  (4.36 against 4.10) and 0.06 ms in fight-728.
- Parse per field is unchanged (2.2 to 5.6 ms, noise).
- The gain is in the second and later passes: 144 with two in-betweens, and 240.
- With a moving camera (fight-728), almost every vertex differs between frames, so the changed-only patch saves about
  5 %, and the per-frame switch keeps the match at the table's cost.

**Gate c: m2_gate in the game, Linux exe 3816cda7, lib a907ca6c: PASS.** Run with `state/d3/gates.sh`; the
summary is in `state/d3/gates.log`. Real images are byte-identical to 60 in every comparison:

| Run | Identical to 60 |
|---|---|
| First fields after a state load (`--every 1 --after 0`, 60, 60, 120, 120) | 24/24 |
| `PS2X_FRAME_RATE_BYPASS=1` | 16/16 |
| `--cost` with `PS2X_FRAME_RATE_BYPASS_LOG=1`, 3 runs at 120 (72 probe lines) | 32/32 |
| SIM 120/144/240 | 32/32 |

- At SIM, 115 to 118 of every 120 frames are interpolated.
- No log problems are new against run 0 in any run.
- The timing bar is not judged on Linux (lavapipe on a busy host), as for D2.

**Windows build.** toa.exe 3744f14f, pdb 1fd36200, built with `--old-cmake`.
- The main tree had changed after the snapshot (path3 FIFO work: three sources and a new header). The build compiled
  the snapshot's copies and not the new header.
- Packet `packet-d3-1111`: a measurement only, run after D2's PC results, with the same scene matrix and arms a (60)
  and c (120 auto). It is not swapped into the play build.

## D3 profile: where Engeve's 9.9 ms goes (2026-11-11, offline, no code in the game)

Measured with the src-d3 interp copied into a timing probe (a side tree, outside the main tree), replay
`--ask 3`, per-frame minimum of 3 runs, p50. The host was busy (load 4 to 7 on 6 CPUs), so the numbers are not clean.
State: `render-native/state/d3/profile/summary.txt`.

| Engeve walk (30 fps scene, 40.1k primitives, 3.38 MB, 159.7k writes, 26 % moving) | ms per game frame |
|---|---|
| Parse (frame cut into primitives; outside the 9.9 ms) | 4.7 |
| Match | 2.4 |
| First pass: copy 0.35, rewrite of 154.7k writes 4.16 (about 27 ns a write) | 4.5 |
| Each later pass: rewrite of the 40.8k moving writes | 0.95 |
| Packet restore | 0.002 |

- fight-728 (99 % moving): parse 2.2, match 1.6, first pass 0.16 + 2.16, each later pass 1.81.
- The rewrite dominates. `PatchWrite` computed every field (XYZ, colour, UV, ST, fog) for every write.
- **Probe: rewrite per write kind.** Only the fields the write's kind holds are computed, with the same expressions.
  - Exactness: `GIF_INTERP_CHECK=1` on 11 dumps × {`--passes 3`, `--ask 3`}, 22/22 runs, 0 pair and 0 pass differences.
  - Engeve: first-pass rewrite 4.16 → 1.66 ms, each later pass 0.95 → 0.32. fight-728: 2.16 → 0.93 and 1.81 → 0.56.
  - Engeve with 3 passes: match plus patch is estimated at about 5 ms, against 9.9 now.
- **Host profile** (`render-native/d3_profile.py`: replay plus PCSX2 on lavapipe under ptrace): 216 samples in 25 s,
  mostly lavapipe's JIT. It does not show what PCSX2's redraw costs on the PC's GPU.
- **Submit.** PCSX2 redraws the whole frame for each pass on the GS thread. From the M2/D2 PC runs that costs about
  3.5 ms (fight-boss) to 5–6 ms (Engeve) a pass. This is an estimate, not a measurement.
  - At 240 Hz a 30 fps scene needs 7 in-betweens a game frame, so 25 to 40 ms of redraw in a 33 ms frame.
  - On one GS thread that does not fit, whatever the interp costs. The CPU interp is not the limit there.
- **Target (coordinator, 2026-11-11).** For heavy scenes at 30 fps the realistic target is 120 Hz. 240 Hz there is
  limited by PCSX2's redraw per pass, not by the interp.
- **Decision (coordinator, 2026-11-11).** A+ approved as snapshot src-d3b. B waits for the PC results (CPU interp
  against redraw). C is not done.

## D2 on the PC: verdict (packet-d2-1110, exe 8b4d6f96, 2026-11-11, logs only)

Source: `build/pc-runs/d2-1110-pc/summary.md` (c6bbc3ca), its logs and frames.csv. One 90 s run per scene and arm.

**Arm b (120 with `PS2X_FRAME_RATE_BYPASS=1`) is neutral.**
- Its two p99 fails are +0.2 ms. Arm a's own p99 moves by more than that between identical paths: engeve-heavy
  a 27.1 ms against b 19.6 ms.

**engeve-heavy arm c's loss (flips p5 29.8 → 28.9, p99 27.1 → 33.9 ms) is not from D2.**
- Both entries and the probe came in the first 2 s. After that the run was on the 60 path, with 89 checks keeping it
  there.
- The GS thread's 60 path in c is the same code as in b. The only extra is a byte count per field and one check a
  second.
- The long intervals (> 25 ms) pile up in the last 36 s of c: 40, 41, 90 and 101 per 9 s. Arm a has its own burst of
  39 in its first 9 s.
- At a long interval the present follows its vsync by 0.06 ms, the same as at a normal one, and submit is unchanged
  (0.44 ms). The vsync itself came late, which is upstream of the GS thread.
- The EE waited 87 % of its time for a frame kick. Audio time-stretch switched on and off.
- Reading: noise in a single run (host or scene) on an unchanged path. Medium confidence. Two runs per arm would
  settle it.

**What blocks the in-between frames on this PC.**
- PCSX2's cost per pass is small. In the windows that interpolated, an in-between pass took 1.82 ms on average
  (fight-boss), 2.14 ms (user-quick) and 2.16 ms (worldmap-walk). Real passes took 1.9 to 2.0 ms.
  - That figure is PCSX2's part only: sending the pass's GIF data plus the present call (`InterpPass` to the
    present).
  - The rewrite comes on top of it (`patchMs`). On the host it is fight-728 2.3 ms for the first pass and 1.8 for
    each later one, and 0.9 / 0.6 with A+.
- **Correction:** the estimate in "D3 profile" (PCSX2's redraw 3.5 to 6 ms a pass) was too high for these scenes.
  engeve-heavy has no window on the PC (bypassed the whole run), so its pass cost is still not measured.
- The match budget is the blocker:
  - fight-boss match p50 3.13 ms and p99 at the 4 ms budget;
  - user-quick p50 2.88 ms, 21 frames over 4 ms;
  - engeve-heavy p50 4.89 ms in the M2 run.
- D2's check keeps the 60 path while the entry's load, scaled by the bytes per field, stays above 1.2. With the old
  matcher, engeve-heavy (89 checks) and dialogue-night (89) never got a second probe.
- fight-boss also has 30 frames passed through for "no present slot before the frame", plus 10 cost skips.
- The EE is not the limit: frame kick waits are 87–89 % of EE time.
- The entry reasons (busy / cost / match) are not in these logs (`PS2X_FRAME_RATE_BYPASS_LOG` was off).

**What D3 and D3b change.**
- On the host, D3's matcher takes Engeve from 3.2 to 2.5 ms (−23 %). On the PC that is about 4.9 → 3.8 ms, under the
  budget, so the D2 check should probe and interpolate in more frames.
- D3's patch and A+ shorten the pass, the smaller part here.
- Whether engeve-heavy and dialogue-night leave the 60 path is the question for packet-d3-1111.

**Target.** At about 2 ms of PCSX2 per pass, a 30 fps scene at 240 Hz needs 7 in-betweens: about 14 ms of passes,
plus about 3 ms of match and (with A+) 2 to 4 ms of rewrite, in a 33 ms frame. That fits fight-boss-class scenes on one GS thread. Engeve's pass on the PC is not
measured, so 120 stays the safe target for heavy scenes until packet-d3 or packet-d3b measures it.

**Bar for the next PC measurements (robust to one noisy run).**
- Two runs per arm, alternated (a c a c).
- Per scene, c passes when all of these hold:
  - c's better flips p5 >= a's worse - 0.2;
  - c's better EE % min >= a's worse - 1;
  - c's better p99 <= a's worse p99 + 1 ms;
  - the long intervals (> 25 ms), counted over both runs, are at most 1.5 × a's + 10.
- A real regression shows in both c runs. Noise shows in one.
- Scope (user, 11-11): two runs only on the scenes the change can affect (here every in-between scene:
  engeve-heavy, fight-boss, dialogue-night, user-quick). worldmap-walk stays as a one-run smoke check. The full
  matrix runs once per merge or packet.

## D3b: per-kind vertex rewrite (2026-11-11, snapshot src-d3b-20261111-0750)

Snapshot tree 551bfd5f = src-d3-20261111-0208 with only `src/render/interp/gif_interp.cpp` changed (8c3cc968).
- `Interpolator::PatchWrite` computes only the fields of the write's kind, with the same expressions as before.
- The reference patch (`MovedReference`) keeps its own full-field code, so `GIF_INTERP_CHECK` still compares against
  an independent copy.

**Checks** (state: `render-native/state/d3b/`).
- `GIF_INTERP_CHECK=1`, 11 dumps × {`--passes 1`, `--passes 3`, `--ask 3`}: 33/33 runs, 0 pair and 0 byte
  differences, 1925 passes. The pass count is the same as D3's.
- `d3_fuzz` seeds 1–7: identical to the reference.
- Mutants (a side tree, five deliberate faults):
  - A, B, C in the matcher;
  - P: the fog of `RXYZF2` dropped;
  - Q: every colour channel from channel 0.
  - The fuzz catches all five. The dumps catch B (10/11), C (5/11) and Q (11/11).
  - A and P show in no dump: no dump has that case moving. The fuzz covers them.
- Linux exe 9d3bf9ce, built with `--old-cmake` (the main tree has a new `ps2_path3_fifo.h`); lib a907ca6c.
- m2_gate against 60, real images byte-identical:

| Run | Identical to 60 |
|---|---|
| Load | 24/24 |
| `PS2X_FRAME_RATE_BYPASS=1` | 16/16 |
| Cost | 32/32 |
| SIM 120/144/240 | 32/32 |

  - resume-1704's SIM run 0 first took no images (a host audio device failure). Run again alone, it gave 4/4
    identical with 10 images each.
  - No new log problems.
- Windows exe 6cefdc32, pdb e1acde61.

**PC packet `packet-d3ab-1111`** (replaces packet-d3-1111, a measurement only).
- D3 and D3b side by side. Arms:
  - a: 60;
  - c-d3 and c-d3b: 120 with `PS2X_FRAME_RATE_BYPASS_LOG=1`;
  - d: 120 with `PS2X_FRAME_RATE_BYPASS=0` on engeve-heavy and dialogue-night.
- Two rounds on the four interpolated scenes, the second in reverse order. worldmap-walk is a one-run smoke check.
- The bar is the one in "D2 on the PC: verdict".

## Decision Needed (coordinator)

Current: 60 images a second; `PS2X_PRESENT_PACE` holds presents to the game's cadence.

1. **Approach.** A: in-between frames from GS primitives on the PCSX2 path (recommended). B: wait for the native
   renderer. C: image based. Recommendation: A now, C only if PCSX2 fails the two-pass test, B later as a better
   matcher behind the same scheduling.
2. **Files outside `src/render`** that A needs (owners: linux-port for GS present and `Bridge.cpp`):
   - `gs_pcsx2_backend.cpp` (`RawGif`, `VSync`): hand the GIF data and the vsync to the new module instead of
     straight to PCSX2 when the setting is above 60. Proposal: one call each way; the module lives in `src/render`.
   - `GSThreadedBackend::PaceVSync` / `gs_present_pace.h`: the in-between presents need the schedule (who waits,
     and until when). Proposal: the pacer gains "next slot" for sub-frame presents; I write the schedule and its
     test in the present-pace skill, the owner reviews.
   - `pcsx2gs_api.h` / `Bridge.cpp`: probably nothing; if PCSX2 needs to know a present is an extra one, one flag.
   - Launcher and `toa.ini`: `FrameRate=60|120|144|240|unlocked` (allowlist), default 60.
3. **30 frame scenes** (world map): interpolate them too (largest gain, 25 to 29 ms more latency) or leave
   them at 30. Recommendation: interpolate, and judge on the PC.
4. **Order of work** (after approval):
   - M1: the module and an offline test on GIF dumps through `gs_replay` and `libpcsx2gs` (two-pass test on PCSX2,
     pass cost, match rate inside the stream) for the scene matrix. Gate: identical second pass, or the reason
     found.
   - M2: the back end hook and presents at a fixed 120, default off (`PS2X_FRAME_RATE`).
   - M3: clock-driven t, 144 / 240 / unlocked, pacing, fallbacks; frame-time and artefact checks per scene.
   - M4: launcher option, PC packet: 60 stable in every scene, artefact sheet per scene, scale ladder per rate.

## d5r merged (2026-11-12)

D3b, the observe probe and present spacing are in main (see CHANGELOG, Unreleased). Review notes (linux-port), none blocking:
- The observe probe's matching runs on the GS thread, up to the 4 ms budget a vsync for at most 12 vsyncs per try. Backoff is
  reset to 1 s whenever the GIF bytes per field move over 25 %, so a scene whose load swings that much retries about every
  second: a floor on the reset is an option if packet-d5 (r2) shows over-25 intervals from it.
- Spacing drops the catch-up after a late present; the Linux gates cannot see it (the sim clock is excluded), only the PC can
  (presents spaced and hidden counts in the clock summary line).
- The observe probe reads a frame as matched from `FrameStats::why == "no present slot before the frame"`; a changed text
  makes the probe fail safe (never promotes), not wrong.
