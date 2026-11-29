# 019: the Albiore turn misses frames on the flat back-edge charge (2026-11-07)

## Symptom

PC (exe 0107), `worldmap-albiore-1`: standing gives 30.0 / 29.8 flips/s (mean / p5), turning with the left stick
27.7 / 22.7, with 109 gaps over 50 ms and frames of 100-174 ms; host GS submit p99 0.9 ms, no shader compiles.
PCSX2 at a nearby spot, by hand: turn 29.25 / 27.1 / 26.0, longest frame 34 ms.

## Measurement (Linux, `PS2X_EE_CYCLE_STATS=1`)

The game frame is two fields while standing: per frame 2.44 M EE cycles of code and 7.40 M skipped in the frame
kick wait (0x1a4508). Turning, about 8-10% of the frames take 3, 4 or 5+ fields:

| frame | code (M cycles) | of it guest calls | idle skip |
| --- | --- | --- | --- |
| 2 fields | 5.3 | 0.36 | 4.5 |
| 3 fields | 13.5-14.3 | 1.0-1.2 | 0.2-1.3 |
| 4 fields | 17.7-19.2 | 1.0-1.4 | 0.4-1.0 |
| 5+ fields | 29-32 | 1.2-1.4 | 0.4-1.9 |

VU1 wait, event idle (CD / IOP / SIF waits) and catch-up are 0 in every frame: the long frames are EE code on guest
thread 1, and almost all of it is the charge of 32 cycles per loop back-edge (`kGeneratedCheckpointCycles`;
generated code has no per-block charge).

Back-edges per long frame / per short frame: 0x3357d8 204-223 k / 50-57 k, 0x335788 87-97 k / 23-25 k,
0x335810 60-67 k / 16-17 k (all `sub_00335560`), 0x281db4 28-34 k / 5 k (`sub_00281D28`, byte copy),
0x32b0b4 23.5 k / 8 k (`sub_0032AFE0`), 0x669d70 / 0x669e38 11 k / 3.4 k, 0x281f7c 10 k / 2.4 k
(`sub_00281EE0`, byte fill).

## The loop

`sub_00335560` is an LZSS decompressor (4 KB ring, `& 0xFFF`, start 0xFEE, flag byte `| 0xFF00`) that runs while
the islands stream in during a turn. Instructions against the charge:

| path | instructions | charged |
| --- | --- | --- |
| match copy, per byte (0x3357d8-0x335808) | 13 | 32 |
| literal token (0x335788 head, 0x335828 body, 0x335810 test) | about 19.5 | 64 (two back-edges) |
| match token, length L (3-18 bytes) | 20 + 13 L | 32 L |
| byte copy 0x281db4, byte fill 0x281f7c | 6 | 32 |

Per long frame: about 63 k literal tokens and 29 k matches of 8.4 bytes, so about 5.0 M instructions charged
11.8 M cycles. The R5900 runs this at about one cycle per instruction (dual issue, ring buffer in the D-cache,
sequential source), so the port charges about 2.4 times the real cost here, about 6.8 M cycles (1.4 fields) too many
per long frame; the copy and fill loops add about 1 M more.

## Test: a lower global charge (env only)

Same state and left-stick script, 600-field reports after the state load:

| `PS2X_EE_LOOP_CYCLES` | frames of 3+ fields per 600 fields | flips/s (emulated) |
| --- | --- | --- |
| 32 (default) | 13-30 | 26.8-29.0 |
| 16 | 2-4 | 29.6-29.9 |
| 12 | 0-1 | 30.0 |

At 12 (close to one cycle per instruction for these loops) the turn has no long frames, as in PCSX2.

## Options (not applied)

- Charge each back-edge by the loop's length in the recompiler: `emitInternalTarget` emits
  `eeCheckpointDue(n)` with n = (source - target) / 4 + 2 (the runtime already takes the argument). LZSS: copy 13,
  literal 15, token 37 (that edge spans the whole body), about 7.1 M per long frame instead of 11.8 M; capped at 32,
  about 6.7 M. Every loop changes timing, so the whole game needs the FPS matrix; regenerate and rebuild.
- A lower global `PS2X_EE_LOOP_CYCLES` default (16 or 12): one line, but every loop speeds up the same, and short
  polling loops that `PS2X_EE_IDLE` does not cover reach the budget check more often.
- A native `sub_00335560` (and the byte copy and fill) charging one cycle per guest instruction: only these loops
  change, and the host does the decompression faster too; needs a fuzz test against the recompiled function.

## Applied: per-loop charge behind `PS2X_EE_LOOP_CYCLES=auto` (2026-11-07, Linux)

`emitInternalTarget` (`control_flow_emitter.cpp`) now emits `eeCheckpointDue(n)` with n = (branch - target) / 4 + 2
(at most 0xFFFF). Only the checkpoint arguments of the EE code changed: 22021 back-edges in 4665 files, 8683 of them
loops under 32 instructions, 13196 over. The runtime (`Kernel/EeScheduler.cpp`, `ps2_runtime.cpp`) reads the switch
once before `main`:

| `PS2X_EE_LOOP_CYCLES` | charge per back-edge |
| --- | --- |
| unset (default) | 32, n ignored (as before) |
| a number | that number, n ignored |
| `auto` | n, at most 32 |
| `auto:<cap>` | n, at most cap (`auto:0`: no cap) |

One `[ee] PS2X_EE_LOOP_CYCLES=...` line is printed when the switch is set. The default stays 32 until the PC A/B.

Gates (build dd649a95 against the build before it, 53594989; one exe for both arms):

- Default arm, same output: `regression-test/fingerprint.py` from heavy-60, battle-2 and worldmap-albiore-1, 600
  fields, 2-3 runs each, in the deterministic configuration (`PS2X_MTVU=0 PS2X_VU1_TIMING_SYNC=1
  PS2X_VU1_HOST_PACING=0 PS2X_GS_READ_SYNC=1 PS2X_IOP_INLINE_BATCH=2`): EE RAM and every state section but GS VRAM
  and the scheduler and runtime timing fields identical to the old build. (In the default configuration heavy-60's
  RAM diverged in 1 of 3 runs of the old build alone: host timing.)
- `auto`: regress 12/12, luke-room-free 5/5, fresh boot to the opening movie, warp test 24 maps (23 ok, 480 san_d06
  redirects to 479 as with 32) and battles 0, 99, ... 989 (11/11), FMV AS_001 twice per arm (4441 of 4441 frames
  shown, 0 dropped, 0 underruns, 149 s both), load-time warp 60 / 73 from garden-bridge 1.27 / 1.01 s (32: 1.75 /
  1.50 s).
- FPS matrix, 24 scenes, 1 round, EE ms per emulated field 32 -> auto: lower or equal in 22 scenes (camp-menu -3.2%,
  engeve-1747 11.01 -> 10.74). Higher in worldmap-turn 6.97 -> 7.76 and albiore-turn 8.88 -> 9.62: there the game
  finishes 14% and 8% more frames per field (worldmap-turn flips/s 25.5 -> 28.8, p5 19.0 -> 25.8), and per game frame
  the cost is -2.2% and +0.5%. Frames of 3+ fields per 600 fields (`PS2X_EE_CYCLE_STATS=1`): worldmap-turn 37 -> 10,
  albiore-turn 26 -> 6.
- Polling loops outside `ee_idle` spin more host iterations per emulated time. Worst seen: `sub_0032BCE0`
  (0x32BCE8, n = 7), a wait until the word at `*(gp-0x54C4)` changes, in the load frame of menu-worldmap-1830:
  2.66 M -> 9.36 M iterations (x3.5); the scene's EE ms/field +0.4% to +1.2%. It is not in the field or battle frames
  measured. A candidate for `ee_idle`.

## Applied: default 16, weighted `auto`, native routines (2026-11-07, Linux build a1ab550d)

- `PS2X_EE_LOOP_CYCLES` defaults to 16 (the PC scene matrix, `build/pc-runs/ee-loop-matrix/matrix.md`: 16 no worse
  than 32 in any of 19 scenes). Under `auto` the recompiler passes each back-edge the weighted cost of the cheapest
  path from the loop head through that edge, per instruction class in eighths of a cycle (ALU 9, branch 11,
  load/store 14, MULT/MADD 16, DIV 112, MMI 14, MMI multiply 24, MMI divide 176, COP1 7, MUL.S 32, DIV.S/SQRT.S 48,
  RSQRT.S 64, COP2 9), rounded up, at least 2; 32 when the path cannot be measured. LZSS: copy 13 -> 17, token 37 ->
  25, literal 15 -> 25; byte copy 7 -> 10, byte fill 7 -> 9.
- `TOA_EE_NATIVE=1` (default off): `src/ee_native.cpp` replaces sub_00335560, sub_00281D28 and sub_00281EE0. Every
  back-edge keeps the generated code's charge and budget test; on the slow path the real scheduler runs, and a
  decode the scheduler unwinds resumes natively at its loop head (the six LZSS heads are bound in the function
  table). Addresses that are not plain RAM go back to the recompiled code at the loop head.
- `ee-native/ee_native_fuzz` (20000 cases per phase with seed 7, 200000 with seed 11): context, RAM, deferred and scheduler cycles
  identical to the recompiled functions with the fast path, the scheduler on every edge, verify on a copy, and an
  unwind + resume (~18000 LZSS cases per phase reach the scheduler and unwind). A mutated copy fails every phase but
  verify.
- `TOA_EE_NATIVE=verify` in the game (warp test 11 maps, albiore-turn, garden-bridge, worldmap-turn): memcpy ~340000
  calls, memset ~20000, 0 mismatches.
- Same output: `regression-test/fingerprint.py` (deterministic configuration, `PS2X_EE_LOOP_CYCLES=32`, 600 fields,
  2 runs) from heavy-60, battle-2 and worldmap-albiore-1 with `TOA_EE_NATIVE=0` and `=1` against dd649a95: identical;
  Albiore turning (`PS2X_PAD_SCRIPT`, 900 fields) native 1 against native 0: identical. This also covers host fixes
  #6 (branch trace test inline) and #8 (GIF arbiter sorts only mixed paths).
- Regress 12/12 with the default and with `TOA_EE_NATIVE=1`.
- Linux matrix (2 rounds, EE ms per emulated field, images/s), 16 / `auto` / `auto:0`: albiore-turn 8.70, 8.61 (23.0,
  22.9) / 8.73, 8.63 (21.6, 22.6) / 8.92, 8.82 (19.6, 20.5); worldmap-turn 7.53, 7.19 / 7.19, 7.04 / 7.09, 6.92;
  engeve-1747 10.63, 10.17 / 10.29, 10.03 / 10.26, 10.31; garden-bridge 8.09, 7.93 / 8.04, 7.97 / 8.15, 8.15. The
  weighted charge is not clearly better than 16 (the differences are inside the spread between rounds; albiore shows
  fewer images), and `auto:0` is worse on the Albiore turn. 16 stays the default, `auto` behind the switch.
- `PS2X_EE_CYCLE_STATS=1`, 600 fields: frames of 3+ fields albiore-turn 2 with 16, 6 with `auto`; worldmap-turn 10
  and 13. Code cycles per field of a 2-field frame 1.62 / 1.94 M (albiore), 1.97 / 2.17 M (worldmap) of 4.92 M.
- Host fixes #6 and #8 (`host-profile/ee_split.py`, engeve-1747, against dd649a95): `dispatchGuestBranch` 0.230 ->
  0.220 ms per field, the arbiter's sort 2-5 samples -> 0: about 0.01 ms per field each.

## Applied: heap check and collision natives behind `TOA_EE_NATIVE_EXTRA` (2026-11-12, in main)

The p8 profile of albiore-turn and worldmap-turn (EE-bound, EE 90 / 94.6 %) named a flat list. The candidates taken
here are the pool walker sub_0032AFE0 (2.6-2.8 % of the EE thread, about 0.24 ms per field) and the collision
cluster (about 2.2-2.6 %, about 0.2 ms per field).

- `TOA_EE_NATIVE_EXTRA=1` (default off; only together with `TOA_EE_NATIVE=1` or `verify`) binds three more routines
  in `src/ee_native.cpp`:
  - sub_0032AFE0, the heap check. It checks the pool table at gp-0x54E0, then walks the pool's used list and its
    free list (range, 16-byte alignment, size >= 0x20, back links, sums) and returns the free bytes or -1. Each part
    is computed on a register copy. Before the assert printer sub_00105B88, or before an address that is not plain
    RAM, it goes back to the recompiled code at that part's start with the guest state of that point.
  - sub_00291F80, segment against triangle. It uses the cross-product sign tests, saves s0-s4 and ra in a 0xC0 frame,
    and calls sub_00292150.
  - sub_00292150, the segment-plane crossing. It returns 0, 2 or 1 and writes the point to a0.
- The float code uses the same runtime FPU helpers as the generated code (`ps2FpuAdd` / `ps2FpuSub`, `ps2FpuClamp` on
  products, `ps2FpuDivide` with its fcr31 flags, `ps2FpuCompareKey` for c.eq / c.lt), in the generated code's operation
  order, with ACC and fcr31 carried as the generated code does.
- Charges are kept everywhere:
  - every back-edge keeps the generated charge and budget test (with the real scheduler on the slow path, and an
    unwind resumes at the loop head);
  - sub_00291F80's call of sub_00292150 charges the 8 cycles of `dispatchGuestBranch`'s DirectCall;
  - sub_00292150's return is a plain `pc = ra` in the generated code, so it is not charged.
- sub_00292250 is left out: 413 instructions with 27 calls to 5 callees that are not native, for about 0.3 % of the
  thread.
- `ee-native/ee_native_fuzz` (context, RAM, deferred and scheduler cycles; free / slow / verify / vslow / unwind):
  - inputs: valid pool lists in half the cases and one of the 18 checks broken in the others; random segments and
    triangles, with denormals, infinities, NaN patterns and +-0 mixed in;
  - results: 20000 cases per phase with seed 1 and seed 2, 0 mismatches. In the heap check about 11000 cases per
    phase reach the assert; 842 are unwound. sub_00291F80 unwinds in all 20000;
  - control: a mutated copy fails every phase but verify / vslow (sub_00292150 has no loop and passes).
- `TOA_EE_NATIVE=verify TOA_EE_NATIVE_EXTRA=1` in the game, 30 s each, 0 mismatches:

  | scene | sub_00291F80 calls (via the scheduler) | sub_00292150 calls | heap check |
  | --- | --- | --- | --- |
  | albiore-turn | 737280 (52974) | 737280 | >= 1 |
  | worldmap-turn | 884736 (63378) | 884736 | >= 1 |
  | engeve-heavy | 1105920 (62960) | 1105920 | >= 1 |
  | battle-1655 | - | - | >= 1 |
  | dungeon-1704 | - | - | >= 1 |

  - "Not compared" (stopped or unwound) were 405 / 471 / 464 calls of sub_00291F80.
  - The verify summary is printed on the first call and then every 4096 calls, so the heap check had 1-4096 calls per
    run. Each call walks a long list.
- Same output (`regression-test/fingerprint.py`, 600 fields, 2 runs):
  - heavy-60, knob off: equal to main's reference (RAM ba9634b1b060);
  - heavy-60, worldmap-albiore-1, and worldmap-albiore-1 with an Albiore turn: `TOA_EE_NATIVE=1
    TOA_EE_NATIVE_EXTRA=1` equals knob off. The turn was `PS2X_PAD_SCRIPT` with field-timed steps from field 14800
    (RAM 0e382664dfcf, unlike the 7ff7761c7efd of no input).
  - A `v` step counts the absolute vsync, not the fields since the load.
- Regress 12/12 with the default, and 12/12 with `TOA_EE_NATIVE=1 TOA_EE_NATIVE_EXTRA=1`.
- Linux A/B (EE path ms per emulated field, 3 rounds, 30 s; load average 10-13 on 6 cores).
  - Off / `TOA_EE_NATIVE=1` / + EXTRA: albiore-turn 9.87, 10.23, 8.74 / 8.56, 8.52, 8.67 / 8.57, 10.61, 10.31;
    worldmap-turn 8.10, 9.12, 8.92 / 10.04, 9.06, 8.10 / 8.47, 8.97, 7.64.
  - The EE run-queue wait (4.8-16.2 ms per field) sets most of the spread. Fitted to a run queue of 6 ms (common
    slope 0.2, residual sd 0.2): albiore-turn 8.86 / 8.66 / 8.80, worldmap-turn 8.25 / 7.92 / 7.70.
  - EXTRA's gain is within the noise on albiore-turn and about -0.2 ms per field on worldmap-turn (about the
    collision share). A PC arm would decide it.
- PC arm (eextra-1115, 2026-11-15, main toa.exe 873ff1bf, arms A default / E `TOA_EE_NATIVE=1` / X + EXTRA, slots A E X X E A, 60 s, 12 runs):
  EXTRA has no effect on the over-25 present intervals, X against E +1.3 % on albiore-turn (noise 10 %) and -7.2 % on worldmap-turn (noise 20.7 %); EE about 100 % in all
  arms. `TOA_EE_NATIVE_EXTRA` stays default off.

## The 30 flips/s scenes and the gate (2026-11-10)

- PC b3-1109 (a-D, B3 default): 17 of the 23 scenes run at about 30 flips/s with the EE at full speed (EE % p5 89-99.9, ms per
  field 16.7), the 60-flip scenes are camp-menu, battle-results and the fights. worldmap-walk mixes: median 59.8 flips/s, p5 28.8,
  min 22.0, EE % p5 99.3. The Linux world map sweep (finding 019, 66 land spots) measured 30.1 flips per emulated second standing and
  25.8 in a 360-degree turn at 6.6-10.1 ms of GameThread per field. A 30-flip second is the game's own frame (a frame of its loop
  takes more than one field of emulated time), not a host limit; the dips below 30 in the turns are emulated time (above).
- The gate no longer reads the flips target from the median or the second for the scenes on `boot-test/fps_matrix.py` `FLIPS30_SCENES`
  (explicit list; target 30, so a full-speed 30-flip scene reads about 100 and a real drop below 30 fails). Rule for the list: only
  scenes whose median is 35 or less in every recorded run. All 266 runs under build/pc-runs were scanned: the 17 scenes on the list have
  a worst median of 30.0; worldmap-walk reached 59.9, so it is NOT on the list and keeps the median/second rule: its 60 -> 30 dips
  (p5 28.8, min 22 at EE % p5 99.3) stay visible in the gate (48.0 in b3-1109). Re-scored b3-1109 leg a (D): no scene changes.
- Open question (2026-11-10): are those dips the game's own choice or our EE cycle accounting making it think a frame ran over
  budget (loop charge, above)? See the experiment below when done.
- Answer (2026-11-10, Linux, worldmap-free state, 90 s, `PS2X_EE_CYCLE_STATS=1`, charge 32/16/12/auto):
  - walk: after the first ~10 s emulated (30 flips/s at every charge: state-load/map entry) it is 60 flips/s (600/600 one-field
    frames) at every charge. No dips from the charge.
  - turn: 94-97 % of frames stay 2 fields (30 flips/s) at every charge, also at 12 where 3+ field frames are ~0; frame code is
    ~1.7 M cycles vs a 4.92 M field, idle skip ~8 M. So the game picks 30 itself while turning; the charge only adds 3+ field
    frames (32: 40 of 600 fields' frames, 16: 5-8, 12: 1-6).
  - Deciding variable (static, ghidra-ee + generated code; no game run):
    - The VBlank-start handler `FUN_001a3d48` (INTC cause 2) counts vblanks in the byte gp-0x5adf and flips (`DISPFB1/DISPLAY1`,
      clears the flip flag gp-0x5b51) only once that count reaches the byte `gp-0x6fe4` (0x5d650c) = frame interval in vblanks
      (`0xff` = never). So 1 = 60 flips/s, 2 = 30. `FUN_001a37d8`/`FUN_001a4430` (the GS/VIF1 DMA queue and its kick) are not
      the decision; gp-0x5af0 there is an outstanding-DMA counter.
    - `gp-0x6fe4` is written only by `FUN_001a60a8(n)`, called from `FUN_0032e140` with `n = byte[obj+0x68] + 1`
      (obj = `*DAT_005d802c`; it also sets obj+0x6c = 1/(fps/n) and obj+0x70 = 60/fps*n). `byte[obj+0x68]` is the game's
      "skip" value: `FUN_002b1c30`, `FUN_0032d900` and `FUN_00341180` set 0 (60 flips/s), `FUN_002160b0` / `FUN_00217380` set 1
      (30), a mode init loads it from the table at 0x5f4eb4 (fps 60.0, byte 1, dt 0.0333) through `FUN_002154f0`, and
      `FUN_00341500` copies a saved one back (+0x118b4). Callers of `FUN_0032e140`: `FUN_00118a00`, `FUN_0011a270`,
      `FUN_00215a30`, `FUN_002160b0`, `FUN_00217380`, `FUN_002c8240`.
    - `worldmap-free.state`: byte 0x5d650c = 2, obj+0x68 = 1, DAT_005d8074 = 15, DAT_005d8070 = 4. So the standing/turning
      world map runs interval 2 by design; the 60 flips/s while walking means the game switches obj+0x68 to 0 when the
      player moves. Which function does that switch (the walk-mode caller) is not identified; next step: a gdb/guest-watch
      write watch on 0x5d650c in a walk (needs a game slot) or the five `FUN_00118a00` call sites.
    - Field overlay writers of obj+0x68 (generated/ovl_field, not yet in Ghidra): `field_sub_00652AD0` at 0x654ce4 (sets 1, then
      `FUN_0032e140`), `field_sub_0065CCD0` at 0x65cd48 (from $a0), `field_sub_0069B490` at 0x69ba94/0x69c050/0x69c1a8/0x69c2a8
      (copy `*(*(gp-0x44E8)+0x84C28)` = 1 in `worldmap-free.state`: a per-mode data word). The walk-mode switch to 0 is probably
      one of these (0x65CCD0 takes the value as an argument); open: import `build/OV_PDVD_FIELD_US.elf` into Ghidra (~100 s,
      heavy.sh) and read their callers, or watch 0x5d650c in a walk.
    - Consequence: nothing in our timing picks 30 there; it is a game data value (`0x5d650c`/obj+0x68). Forcing 60 while
      turning = patch that byte (or `FUN_0032e140`'s `n`), which also changes game-speed constants derived from obj+0x6c/+0x70
      (dt 1/30 -> 1/60, `DAT_005d8074/70` 15/4 -> 30/8), i.e. risk of double-speed or desync if only the interval is patched.

## Skin sub_0011FE80 behind `TOA_EE_NATIVE_SKIN` (2026-11-19, ee1747, not in main)

The bone palette routine (14.5 % of the EE in resume-1747 on the Mac, `ee1747-mac-1119`) generated from the recompiled
function (`gen_local.py`, `Skin11FE80`), default off. Fuzz: 6 seeds x 20000 cases per phase and loop charge, 0
mismatches, also under ASan/UBSan (`san_build.sh`); `300 3 mutate` fails as it must. In-game `TOA_EE_NATIVE=verify`
on Linux: 0 mismatches (resume-1747 24576 calls, battle-2 and garden-bridge over 4096 each, 60 s each).

- Known limitation: the sign of a VU add or multiply with two NaN operands is undefined in both paths. SSE returns the
  first operand's NaN and the compiler may swap the operands per site, so `ps2VuClampVector` gives +-0x7F7FFFFF by
  codegen (the fuzz found 7f7ffffe vs ff7ffffe in vf1.y). The fuzz therefore has no NaN patterns in VU inputs; one
  case in eight has exactly one NaN input (deterministic, clean). The VU and FPU never make NaN, so only NaN bit
  patterns already in memory reach this; the game's verify showed none.
- Idea, no work: VU NaN as a PS2 large normal (clamp the operands before VADD/VSUB/VMUL). It would make both paths
  deterministic and closer to the hardware, but it touches the shared runtime on a hot path and changes fingerprints.
- Mac A/B (2026-11-20, exe 457a6e5453ae, resume-1747, nativo): `eenat-skin-1` showed B with fewer presents/s
  (-1.5/s), but every arm ran macOS `sample` (EE % ~25 vs ~40 without it). The clean re-run `eenat-skin-2` (no
  `sample`, warm-up A + ABABABAB) shows no effect on presents/s or EE % (B at the top of A's range). The game thread
  is -2.3 pp CPU in B (`ps -M`). Verify: 0 mismatches over 12288 calls. Verdict: safe, CPU gain, no FPS gain here.
- resume-1747 on nativo is GS-bound on the Mac (one thread, likely the GS worker, at 96-98 % in every run), so an
  EE saving cannot show in EE % or presents/s. Later Mac perf gates for EE work need a scene that is not
  GS-saturated, or native-vk. Do not run `sample` in A/B arms; it perturbs the game far more than the change.

## Collision query sub_0022D2E0 behind `TOA_EE_NATIVE_COLL` (2026-11-20, ee1747, not in main)

Generated from the recompiled function like the skin routine (`gen_local.py`, `Coll22D2E0`), default off, needs
`TOA_EE_NATIVE=1` or `verify`. The quad path (part type not 1 or 2) calls 0x2930C0, which ends in `j 0x18F768`: a
direct jump the native code cannot follow, so that call unwinds into the recompiled code (about a third of fuzz
cases, nearly all in-game calls). `ee_native.cpp` gained `EN_RD16` (lhu).

- Fuzz: 6 seeds x 20000 cases per phase, 0 mismatches, also under ASan/UBSan; `mutate` fails in every phase except
  verify/vslow (the mutated charge now also reaches the native resume). The builder points gp at a word in the
  0x537000 window, because 0x18F768 -> 0x189C40 reads gp-0x5BC8 as an offset into the record table at 0x5E8C28.
- In-game `TOA_EE_NATIVE=verify` (60 s each): 0 mismatches on garden-bridge, battle-2 and resume-1747 (491520 calls,
  11221 identical, the rest unwound and not compared; nearly all identical ones went through the scheduler, so
  their cycles were not compared). The unwound path's in-game proof is the regress fingerprint with the knob on.
- Regress 12/12 with the knob on (baseline `coll-off` = `TOA_EE_NATIVE=1`, same exe).
- Mac A/B (2026-11-20, exe 457a6e5453ae, resume-1747, nativo): faster despite the unwinds. `eenat-coll-1` (with
  `sample`) showed fewer presents/s in B, a profiler artifact as for skin. The clean `eenat-coll-2` shows the game
  thread at -4.2 pp CPU (20.2-20.6 % -> 16.2-16.4 %), with presents/s and EE % flat to slightly up (GS-bound scene, see
  skin). Verify: 0 mismatches over 315392 calls, of which 308193 unwound and were not compared. Verdict: safe, CPU
  gain, no loss.

## ADPCM decoders sub_001DACD0 behind `TOA_EE_NATIVE_ADPCM` (2026-11-20, ee1747, not in main)

Generated from the recompiled function (`gen_local.py`, `Adpcm1DACD0`), default off, needs `TOA_EE_NATIVE=1` or
`verify`. The function holds three block decoders (mono at 0x1DACD0, two-stream at 0x1DAEB0 and 0x1DB278), bound at
all 9 entries. `ee_native.cpp` gained `EN_WR16` (sh) and `EN_BREAK` (the `break 7` after a div by the constant 10,
dead code: handleBreak on the context, the copy stops); gen_local gained `hi1`/`lo1` (mult1, madd).

- Fuzz: 6 seeds x 20000 cases per phase, 0 mismatches for sub_001DACD0, also under ASan/UBSan (no sanitizer hits);
  `mutate` fails in every phase except verify/vslow. The nibble table at 0x56CDF0 got its own fuzz window.
- The ASan/UBSan run (seed 1) showed one mismatch in the skin routine sub_0011FE80 (free phase, case 16529, RAM
  0x103323 0x7f vs 0xff), not in the release-flag build of the same seed: the known two-NaN sign limitation above
  (codegen-dependent), reached because the new window shifted the random RAM. Not fixed here.
- In-game `TOA_EE_NATIVE=verify` (60 s each): 0 mismatches on garden-bridge (4096 calls, 3488 identical), battle-2
  (4096, 3446) and resume-1747 (2, 1); the rest stopped at a scheduler unwind and were not compared; nearly all
  identical calls went through the scheduler, so their cycles were not compared.
- Regress 12/12 with the knob on (baseline `adpcm-off` = `TOA_EE_NATIVE=1`, same exe); the knob bound in all 12.
- Mac A/B (2026-11-20, exe 457a6e5453ae, nativo, clean `eenat-adpcm-2` without `sample`): the game thread is about
  -1 pp CPU in both scenes (garden-bridge 11.4-12.2 % -> 10.5-10.6 %, battle-2 13.5-13.8 % -> 12.5-12.8 %). EE % is
  flat and battle-2 presents/s flat. garden-bridge presents/s are bimodal per run (p50 39 / 45 ms); B was in the fast
  mode in 3 of 4 runs and A in 0 of 4 (p ~0.17 by chance), so +2 presents/s is not attributed to the decoder.
  Verify: 180 s on garden-bridge, 4096 calls, 0 mismatches. Verdict: safe, small CPU gain, no loss.

## Merge of SKIN, COLL and ADPCM (2026-11-20, ee1747)

All three knobs go to main default off (`TOA_EE_NATIVE_SKIN`, `TOA_EE_NATIVE_COLL`, `TOA_EE_NATIVE_ADPCM`, each with
`TOA_EE_NATIVE=1` or `verify`). Mac verdict for all three: safe, a game-thread CPU gain (skin -2.3 pp, coll -4.2 pp,
ADPCM about -1 pp), no FPS change. Every Mac scene used here (resume-1747, battle-2, garden-bridge on nativo) is
GS-bound, so EE savings cannot show as FPS there. Later perf gates for EE work should use a scene that is not
GS-saturated, or the native-vk renderer.

Verify mode now prints one final line per bound routine at process exit (atexit; `TOA_EE_NATIVE=verify` only, the
`=1` and knob-off paths are unchanged):
`[ee-native] verify <name> at exit: N calls, I identical (W of them through the scheduler: cycles not compared), S
not compared (stopped or unwound), M mismatches`. The counters are atomic (written by the EE thread only) so the
summary may read them while the EE thread still runs.
