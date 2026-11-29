# 018: host cost of the EE thread (PC)

## Status

2026-11-05 (`linux-port`): on the PC (i5-10300H, 4 cores / 8 threads) the EE thread is 97-100% busy in fights, so
every point it saves is frame-rate headroom. Done: the guest-call checkpoint (below). Open: `PS2X_MTVU=1` (VU1, VIF1
and the GIF front end off the EE thread), a lean GIF scan in the raw GIF front end.
2026-11-06: why MTVU lost on the PC, and two opt-in run-ahead prototypes (cadence vblank wait, deferred VIF1 DMA
end), checked over every scene of the PC's FPS matrix on Linux; a PC A/B decides the default (section "MTVU waits and
run-ahead").
2026-11-07: both prototypes on by default inside `PS2X_MTVU=1` (MTVU itself stays opt-in); a pending DMA end comes at
every idle skip; `image_changed` counts the game's flips (section "worldmap-turn and the image count").
2026-11-11: the EE's wait for the IOP batch measured on the PC (about 10 % of the time, EE still at real time); inline
batches and a warm worker rejected; the IOP lever is closed (sections "Inline IOP batches, rejected" and "The EE's wait for the IOP batch, measured").

## Scheduler checkpoints

Generated code calls `PS2Runtime::eeCheckpointDue` at every backward branch and `dispatchGuestBranch` at every
guest call. Both charge EE cycles; `EeScheduler::checkpointDue` only adds them to a deferred count while the EE cycle
stays short of the nearest of 256 cycles, the next deadline, the end of the time slice, the pacing check and the next
EE timer event (`PS2X_EE_DEFER_CYCLES`). The remaining room is published as a budget (`g_ps2xEeDeferBudget`) that the
callers check inline, without calling the scheduler (`PS2X_EE_INLINE_CHECKPOINT=0` keeps it at 0).

Before 2026-11-05 only `eeCheckpointDue` checked the budget; `dispatchGuestBranch` called `checkpointDue` at every
guest call (with a 5-register prologue and two atomic loads before its own deferral test). It now checks the budget
too (`PS2X_EE_DISPATCH_FASTPATH=0` turns that off). The places that request a checkpoint on the EE thread
(`queueInvocation`, `requestPreemptionIfHigher`, the end of a vsync wait) zero the budget, so the inline checks see
them at once; an event posted by another thread may be seen up to one window (256 cycles) later, as before.

PC measurement (`host-profile/sched_ab.ps1`, toa.exe 14:04, `build/pc-runs/sched-a/REPORT.md`; the CPU ran at its
2496 MHz base clock throughout, so only variants of that series compare):

| | battle-2 EE speed | garden-bridge EE speed | `checkpointDue`, battle-2 profile |
| --- | --- | --- | --- |
| A, defaults | 99-99.5% | 71.5 / 66.5% | 0.5 / 0.5% |
| B, `PS2X_EE_DISPATCH_FASTPATH=0` | 99-99.5% | 64 / 66% | 1.0 / 0.7% |
| C, `PS2X_EE_INLINE_CHECKPOINT=0` | 99-99.5% | 59% | 1.4% |

battle-2 is capped at full speed in every variant, so no gain shows there. In garden-bridge the guest-call fast path
is worth about +2 to +7 points (noisy), the inline checkpoints as a whole about +10 points.

## PS2X_MTVU=1 (Linux, 2026-11-05)

Linux build host, toa 14:04 (a frozen snapshot); the host was shared (other processes
used 40-56% of the CPU), so EE speed itself does not compare between runs; CPU per emulated second does.

- Regression (`regress.py --env PS2X_MTVU=1`, run-20261105-143456): 12 of 12 pass. Problem lines are only the known
  `[vu1] image ... runs as` notes (resume-1747, -1830-unlocked, -2033), as without MTVU. No VU1 stall or timeout, no
  `[mtvu] lost SIGNAL`, no VIF1 or GS errors; one `[mtvu] vblank waited 100 ms for the VU/GIF workers` (battle-tutorial).
- Determinism: luke-room-free 5 of 5 first runs pass with `PS2X_MTVU=1`, and 5 of 5 with `PS2X_VU1_TIMING_SYNC=1` and
  `PS2X_GS_READ_SYNC=1` added.
- A/B (`hle-check/ee_cpu.py`, eecpu-20261105-144520 and -144847), GameThread CPU (% of a core) per EE speed:

| | default, round 1 / 2 | `PS2X_MTVU=1`, round 1 / 2 |
| --- | --- | --- |
| battle-2 | 0.52 / 0.57 | 0.49 / 0.47 |
| garden-bridge | 0.69 / 0.60 | 0.43 / 0.41 |
| resume-2033 | 0.42 / 0.43 | 0.40 / 0.44 |

  MTVU takes 5-38% off the EE thread per emulated second (most in garden-bridge, none in resume-2033), while the whole
  process uses 0-10% more CPU per emulated second (the hand-off). The VU1 and GIF worker threads were each below the
  sixth-busiest thread (about 15-18% of a core; ee_cpu.py lists only six). The `[ee-idle]` counts are identical in
  both modes. On the PC the EE thread is the bottleneck, so the gain should show there (`host-profile/mtvu_ab.ps1`).

## MTVU waits and run-ahead (Linux, 2026-11-06)

On the PC (garden-bridge, toa 14:04) `PS2X_MTVU=1` ran slower than the default (75-79% against 88-90% speed): the EE
thread was 69% waiting and the VU1 thread 59% busy (`build/pc-runs/mtvu/REPORT.md`). The PC stays at its 2.5 GHz base
clock, so the speed has to come from the EE and VU1 threads running at the same time instead of in turn.

Tools: `PS2X_MTVU_WAIT_STATS=1` (every 5 s: each place the EE thread waited for the workers, count/s, blocked/s, µs
per field, worst wait, per guest register, with the host call stacks; `host-profile/mtvu_wait_stacks.py` names them)
and `PS2X_MTVU_TRACE=<s>` (a timestamped event trace of all threads; `host-profile/mtvu_trace.py` prints a per-field
timeline). `PS2X_MTVU_TEST_VU_SLOW=<factor>` (test only) makes the VU worker take `factor` times its host time per
job, to model the PC's slower VU1 thread on the Linux host, where VU1 fits in a field.

Where the EE waited:

- garden-bridge: GIF_STAT / VIF1_STAT reads 115-125/s (each a full drain of the workers), 0.2-0.5 ms per field; the
  emulated vblank 1.6-3.6 ms per field, worst 25-83 ms; the rest is pacing sleep. The vblank wait (the MTVU timing
  model, PCSX2's) waits at every field for the workers to go idle, but ToA's field maps flip once every 2 fields
  (30 fps): when a frame's VU1 work takes more than a field, the vblank in the middle of the frame holds the EE,
  though on the console VU1 runs on through it.
- Engeve (resume-1747): one poll per rendered frame at 14-17 ms. The game's VIF1 DMA-end handler (0x1A37D8, run from
  the DMAC interrupt) polls D1_CHCR.STR, D2_CHCR.STR, VIF1_STAT & 0x1F000003, VPU_STAT (VBS1) and GIF_STAT & 0xC00
  until all are idle and then kicks the next chain. The runtime ends a VIF1 DMA at the kick (D1_CHCR.STR = 0,
  D_STAT.CIS1 and the interrupt at once), so the handler ran at once and its poll waited out the whole chain's VU time.

Two prototypes, on with `PS2X_MTVU=1` since 2026-11-07 (MTVU itself stays opt-in; `=0` turns either off,
`PS2X_MTVU_VBLANK_WAIT=1` waits at every vblank as plain MTVU did):

- B3.1 (2026-11-09) turns the vblank wait off by default (`PS2X_MTVU_VBLANK_WAIT` unset or `0`). With the wait on,
  a late vblank catches up at most 2 ms (`EeScheduler::processDueDeadlines`; the scheduler's catch-up is off), so
  every late field's time was lost for good. In albiore-turn the EE slept ~7.4 ms per field (PacingSleep) while the
  game ran at ~54 fields/s. The wait itself cost ~32 us per field. PC run v0-1109 (B3 exe 99fb713b, 2 rounds, 23
  scenes, wait off vs cadence): every scene at or above cadence. albiore-turn 85.1 -> 94.9, engeve-heavy
  89.6 -> 95.0, worldmap-turn 84.6 -> 89.1; the 60 fps fights at 59.9 flips p5; same end screenshots.
- `PS2X_MTVU_VBLANK_WAIT=cadence`: the vblank waits only where the next display flip is due. Flips are DISPFB1/2
  value changes; the cadence is the shortest of the last 8 flip intervals (1-4 fields). The vblank between two flips
  does not wait, the flip's own vblank does, and the DISPFB write drains the workers as before.
- `PS2X_MTVU_DMA_END=1`: a VIF1 DMA the EE starts ends (STR = 0, CIS1, the DMAC interrupt) when the VU worker has run
  its job, as on hardware where the channel ends once VIF1 has taken the data. The worker wakes the EE as for a GS
  interrupt; the EE delivers the end in its event loop, its idle skip and its pacing and vblank waits. A VIF1
  register write, a D1_CHCR / D_STAT read (if the job is done), a save state and a second VIF1 kick end it earlier;
  only the register write and the save wait for the job (`[mtvu-wait] DmaEnd`). A pending end is delivered at once,
  its job done or not, when the EE goes idle (the idle skip, detail 3) and at a vblank that waits for the frame (the
  next flip's; every vblank at 60 fps; detail 4): the handler's status reads then wait for the workers, as at the
  kick without the flag.
- `PS2X_MTVU_QUEUE_ANSWER=1` (2026-11-08, opt-in until the PC A/B): the EE's VIF1 and GIF register reads and
  D2_CHCR are answered without a drain. The PC A/B of 2026-11-07 showed the deferred end did not help: the handler
  (0x1A37D8) still ran while the job was queued and its VIF1_STAT read waited ~7.9 ms per field. The values those
  reads return are the EE's own in this runtime (`m_ioRegisters`; the interpreter's `vif1_regs` are never shown), so
  with or without the drain they are the same. The one bit the worker owns, GIF_STAT.M3P, comes from a scan of the
  queued VIF1 data for MSKPATH3 (the interpreter's command lengths); the worker checks the scan after each job and a
  mismatch (`[mtvu] VIF1 scan out of step`) turns the GIF_STAT read back into a wait. The VIF1 DMA end then comes at
  the kick unless `PS2X_MTVU_DMA_END=1`. Still waiting: VU1 memory, the FIFOs, VIF1 register writes, the flip
  (DISPFB) and the vblank. `[mtvu-wait] QueueAnswer` counts the answered reads (blocked = a wait skipped).

Earlier rejected: answering status polls without a drain, because the polls gate what the game does next (M3P, FQC,
the next chain). They do, but as above the values are the same, so the answer needs no drain.

### Measuring: flips per emulated field

`host-profile/mtvu_matrix.py` runs the 22 scenes of `boot-test/fps_matrix.ps1` per variant (`def`; `mtvu` =
`PS2X_MTVU=1`; `ra` = `mtvu` + both prototypes; `-s2.5` = VU slowed 2.5 times) and reports CPU ms per emulated field
of the EE thread (its CPU, its stalls per site, "EE path" = both), the workers and the process, EE % and the display
flips. `PS2X_FLIP_STATS=1` prints the DISPFB1/2 changes once a second: the game's own frame rate.

- Fields/s is not the frame rate. The first prototype (the DMA end delivered only when its job was done) raised the
  fields/s of the table it replaced (garden-bridge 38-45 to 57, Engeve 33.5 to 54, VU slowed), but the game flipped
  less often per field: flips / (EE % x 59.94) fell from 1.00 to 0.81-0.86 in 60 fps scenes and from 0.50 to 0.36 in
  Engeve (slowed). Cause: the idle skip (`EeScheduler::skipIdleCycles`) moves the emulated clock to the next deadline
  in no host time, so a pending end landed at the vblank, after the game's deadline for the frame, and the frame
  missed its flip. Cadence alone kept the flips per field. Ending the DMA before a waiting vblank restored them;
  waiting for the job there instead cost 60 fps battles 2.3 ms a field. The world map still lost 2.7% of its flips
  until the end came at every idle skip (below).
- `images/s` (`PS2X_FRAME_TIMES` `image_changed`) counted a present with 4 KB of GIF data, so under cadence a 30 fps
  frame drawn across 2 fields counted twice (garden-bridge 58.9 images/s at 29.1 flips/s). Since 2026-11-07 it counts
  the game's flips (below). `boot-test/fps_matrix.py` gates on the lower of EE % p5 and flips % p5
  (`PS2X_FLIP_STATS=1` in `fps_matrix.ps1`).
- EE path overstates the cost on Linux: where the EE thread is not the bottleneck (the CPU GS is), a stall replaces
  pacing sleep. EE % p5 and flips p5 are the measures; EE path ranks the sync points.

### Linux results (toa 20:44, a frozen snapshot)

Flips per emulated field equal `def`'s in every scene and variant of the full matrix
(`host-profile/state/mtvu-matrix-20261106-211418`; worldmap-walk varies between runs in every variant, 0.63-0.90).
Its times are void: another session's game ran beside it (host 9-22% idle). The 10 heaviest scenes again, host 20-60%
idle (`mtvu-matrix-20261106-223523`), EE path ms per field / EE % p5 / flips p5:

| scene | def | mtvu | ra | mtvu, VU slow 2.5 | ra, VU slow 2.5 |
| --- | --- | --- | --- | --- | --- |
| engeve-1747 (30 fps) | 10.4 / 99 / 29.9 | 10.3 / 94 / 28.1 | 5.6 / 97 / 29.5 | 19.0 / 62 / 18.8 | 10.5 / 97 / 28.7 |
| garden-bridge (30) | 8.0 / 82 / 23.6 | 6.9 / 63 / 19.4 | 8.6 / 71 / 21.9 | 15.4 / 60 / 18.3 | 8.6 / 74 / 21.9 |
| dungeon-1730 (30) | 8.1 / 99 / 29.7 | 5.5 / 95 / 29.0 | 4.2 / 97 / 29.4 | 13.7 / 65 / 19.0 | 7.2 / 21 / 9.7 |
| dungeon-1704 (60) | 7.4 / 62 / 37.8 | 8.9 / 61 / 38.5 | 8.9 / 65 / 38.9 | 12.1 / 73 / 43.8 | 14.3 / 68 / 39.8 |
| manor-garden (30) | 6.3 / 97 / 29.2 | 4.5 / 88 / 25.8 | 4.7 / 61 / 19.0 | 10.9 / 70 / 21.2 | 8.2 / 50 / 14.2 |
| camp-1737 (30) | 5.4 / 97 / 30.0 | 3.6 / 98 / 30.0 | 3.0 / 97 / 29.9 | 8.7 / 92 / 27.4 | 3.6 / 98 / 29.8 |
| resume-1700 (30) | 7.1 / 98 / 30.0 | 5.0 / 98 / 30.0 | 5.0 / 98 / 30.0 | 7.8 / 95 / 29.1 | 5.4 / 98 / 29.9 |

resume-1713, worldmap-walk and menu-engeve: the MTVU variants within 1 ms and 2% of each other, at or below `def`.
EE CPU alone (without stalls) is 2.9-5.7 ms in every MTVU variant against `def`'s 5.4-10.4; the process total is
-0.7 to +3.4 ms from `def`'s (the workers).
garden-bridge, dungeon-1704 and manor-garden are bound by the CPU GS on this host (`def` itself under 100%); their
p5 columns move with the host load between runs (garden-bridge `ra` 4.9 ms and `mtvu` 6.8 in the 5-scene run
`mtvu-matrix-20261106-204451`). dungeon-1730's `ra` slowed p5 is 3 vblank waits of 100 ms in 2 s.

Sync points by cost over the scenes (stall ms per field, `mtvu`, VU slowed): the vblank wait (1.4-10 ms in every
scene with VU1 work: cadence takes it off the vblank between flips of a 30 fps scene; 60 fps scenes keep it, 1.4-8.6
ms, the next target), the VIF1 DMA-end handler's polls (Engeve 14.5 ms, the DMA end takes them), the status reads
(under 0.6 ms everywhere).

`[mtvu] vblank waited 100 ms` lines came in every MTVU variant (`mtvu` 8, `ra` 4, `mtvu` slowed 13, `ra` slowed 12
over the three ra5 matrices, none in `def`), with the host loaded: the GIF thread waits for the CPU GS. None in the
gates.

Gates (both flags with `PS2X_MTVU=1`, toa 20:44): regression 12 of 12 (run-20261106-210622; problem lines only the
known `[vu1] image ... runs as` notes; resume-1747 46.2 images/s against the baseline's 29.4), luke-room-free 5 of 5
first runs, no `[mtvu]` line in any of them. Open: the PC A/B (the FPS matrix with flips), then the default.

### worldmap-turn and the image count (Linux, 2026-11-07)

The PC A/B (package 1823: before the end at every idle skip) gave `ra` every FPS-matrix scene at or above `def` but
worldmap-turn (25.8 to 23.8 frames/s, EE % p5 99 to 94). On Linux `ra` costs the world map no EE time; the game
flipped less per field. 3 rounds each, CPU ms per emulated field / flips/s (p5):

| toa | `def` EE | `def` flips | `ra` EE + stalls | `ra` flips |
| --- | --- | --- | --- | --- |
| 23:33 (end before a waiting vblank), `mtvu-matrix-20261106-233308` | 5.68-5.80 | 25.6-25.7 (19.0) | 4.55-4.77 | 24.9-25.0 (16.7-17.9) |
| 00:09 (end at every idle skip), `mtvu-matrix-20261107-003718` | 5.59-5.72 | 25.6-25.7 (19.0) | 4.40-4.43 | 25.4-25.5 (18.0-18.7) |

Each flag alone kept `def`'s flips (`mtvu-matrix-20261106-235437`: cadence 25.5-25.6, DMA end 25.5-25.6). Together the
idle skip ran past the vblank between two flips (cadence: no wait there) with the end pending, so it landed after the
frame's deadline, as in the first prototype. Ending it at every idle skip took the loss from 2.7% to 0.8%.

`image_changed` now counts a present as a new image when the game flipped (the EE's DISPFB1/2 change count advanced)
since the previous present and 4 KB of GIF data came since the flip before; two flips count one now and one at the
next present (a flip that lands just after a vsync); 8 presents without a flip fall back to the old rule. Images/s,
old rule / new / flips/s, toa 00:42 (`mtvu-matrix-20261107-004227`):

| scene | `def` | `ra` |
| --- | --- | --- |
| camp-menu | 60.0 / 60.0 / 59.9 | 60.0 / 60.0 / 59.9 |
| battle-2 | 60.0 / 60.0 / 59.9 | 60.0 / 60.0 / 59.9 |
| luke-room-free | 30.0 / 30.0 / 30.0 | 30.0 / 30.0 / 30.0 |
| garden-bridge | 30.0 / 30.0 / 30.0 | 30.1 / 30.1 / 30.0 |
| engeve-1747 | 30.0 / 30.0 / 30.0 | 30.2 / 30.1 / 29.8 |
| worldmap-turn | 25.7 / 25.7 / 25.7 | 25.4 / 25.4 / 25.4 |

Without the carry battle-2 `def` counted 59.7. The old rule's double count is small with the current code (30.2 at
most, against 58.9 in garden-bridge with the first prototype).

Gates (toa 00:42, `PS2X_MTVU=1` alone, so both prototypes by default): regression 12 of 12 (run-20261107-005059;
problem lines only the known `[vu1] image ... runs as` notes), luke-room-free 5 of 5 first runs, no `[mtvu]` line.
Open: the PC A/B with this code (package 1823 had neither the end at every idle skip nor the new image count).

PC A/B on package 0107 (coordinator, 2026-11-07): worldmap-turn `PS2X_MTVU=1` 62.5 against 65.1 (flips 24.6-24.9
against 25.9), engeve-heavy inconclusive. MTVU stays off by default and opt-in; the work is parked. The log names the
arm once: `[mtvu] on (vblank_wait=..., dma_end=...)`.

## Where the EE thread goes without MTVU (Linux, engeve-1747, 2026-11-07)

`host-profile/ee_split.py`: GameThread's CPU ms per emulated field over 20 s unperturbed, then 20 s of ptrace samples
of GameThread alone (rip, state, return addresses from a stack scan checked against call sites), bucketed by the
innermost frame that has one. toa fddf3e10, three clean runs (one game on the host; `ee-split-20261107-102228`,
`-113700`, `-114628`), 85-97% EE speed (Linux is GS-bound: llvmpipe takes every core, and 18-24% of the samples have
the EE asleep in `GSThreadedBackend::PublishLocked`, the GS queue full; the PC's GS thread waits 86% of the time).

| bucket | CPU ms/field | share |
| --- | --- | --- |
| VU1 (fastBlock code) | 4.04 | 36.5% |
| recompiled EE code and PS2Memory helpers | 2.87 | 25.9% |
| IOP (join spin in `waitBatchDone`, futex wake and wait) | 2.13 | 19.3% |
| GS/GIF front end, GIF arbiter, GS queue | 0.95 | 8.6% |
| scheduler and guest-call dispatch | 0.62 | 5.6% |
| VIF1/DMA | 0.42 | 3.8% |
| PS2 kernel/HLE | 0.02 | 0.2% |
| total (user 10.8 + kernel 0.2) | 11.07 | |

The IOP worker does 10.4-10.8 us per batch (IOP busy 6.8-7.2%), yet the EE waits for it 11.2-11.6% of the wall
time: a batch every 32768 EE cycles, the worker asleep in between (futex wake ~0.5 ms per field), and where EE time
runs ahead of host time (the idle skip, the VU1 status poll of `sub_001A37D8` through `vu1Busy`) batches come back to
back. `PS2X_IOP_INLINE_BATCH=2` (every batch on the EE thread, same batches and effects) takes GameThread to 10.09 /
10.24 ms (IOP 1.08 ms, kernel 0.07); `=1` 11.47, `PS2X_IOP_WORKER_SPIN_US=50` 11.88 (no gain).

The PC profile of engeve-1747 (`build/pc-runs/fps-matrix-1305`): its "`std::_Atomic_integral<u64>::operator++`
11.3%" is VU1 code; in 0107's PDB that symbol covers about 28 KB inside `fastBlock<6004514678024391760,0>`
(llvm-symbolizer), the hottest VU1 block on Linux too. So VU1 is about 53% of the PC's EE thread against 37% on
Linux; IOP 7%, GS/GIF 7%, scheduler 6%, VIF1 4%, EE code about 13%.

### heavy-60-ani_t01e, and what the recompiled code itself spends (2026-11-07)

Same tool on `heavy-60-ani_t01e` (the Engeve heavy spot), three default runs (`ee-split-20261107-120018`, `-120325`,
`-120424`) and two with `PS2X_IOP_INLINE_BATCH=2` (`-120523`, `-120619`); one game on the host each. GameThread 10.83 /
11.51 / 10.81 ms per field (the second run was slower throughout, 75% EE speed); `INLINE_BATCH=2` 10.26 / 10.20 (IOP
1.92 -> 1.09 ms, kernel 0.22 -> 0.07 ms, about -0.6 ms). With it the EE sleeps more in the idle skip
(`skipIdleCycles` 7-10% of the samples against 1%), but on Linux the wall speed follows the GS queue (llvmpipe), so
Linux EE % is not the measure.

`host-profile/ee_classes.py` splits the EE code and dispatch samples by instruction pattern (no debug info in the
binary: estimates, about +-2 points; a sample goes to the instruction before the stopped rip). Mean of the three
default runs, share of GameThread's running time and CPU ms per field:

| part | share | ms/field |
| --- | --- | --- |
| VU1 | 37.9% | 4.18 |
| IOP | 17.4% | 1.92 |
| GS/GIF | 8.8% | 0.97 |
| VIF1/DMA | 4.1% | 0.45 |
| EE code + scheduler + dispatch | 31.7% | 3.50 |
| - guest work (the game's own instructions, guest registers in ctx) | 14.7% | 1.63 |
| - RAM access itself (load/store through rdram; cache misses land here) | 3.5% | 0.38 |
| - guest call dispatch (`dispatchGuestBranch` without its budget check, `hasFunction`, branch trace) | 2.7% | 0.29 |
| - `ctx->pc = <pc>` stores the compiler keeps (one per guest instruction around calls) | 2.2% | 0.25 |
| - scheduler code (`EeScheduler::*`, the idle-loop checkpoint) | 1.7% | 0.18 |
| - address checks of READ*/WRITE* and the `PS2Runtime::Load*/Store*` bodies | 1.4% | 0.16 |
| - cycle and event checks (budget compare, `eeCheckpointDue`) | 0.4% | 0.04 |
| - `ldmxcsr`/`stmxcsr` (FPU round-to-nearest helpers) | 0.2% | 0.02 |
| - PS2Memory I/O helpers and their copies (DMA chain gather `memmove`), colder guest code | 4.9% | 0.54 |

So on this build the cycle checks, the memory checks and MXCSR together are about 2% of the EE thread: the generated
code has no per-block cycle charge (only loop back-edges and guest calls check the budget), the RAM fast path is one
compare against 0x10000000 plus the mask and contiguity compare, and clang keeps the MXCSR switches to the FPU
division and square root helpers. None of these is a lever above 0.2 ms per field. The `ctx->pc` stores (0.25 ms)
and the dispatch (0.29 ms) are the larger overheads of the code itself; the levers stay VU1, the IOP join and the
GS/GIF front end. Not measured: MSVC's code for the same macros on the PC (its MXCSR and address-check code may differ).

## Inline IOP batches, rejected (Linux, 2026-11-11)

Two ways to save the EE's wait for the threaded IOP batch were gated on one exe each against the threaded default
(3 alternating rounds of the 5 FPS-matrix scenes, gate: median paired EE % difference >= -1 point and the minimum no
worse in every scene; fingerprint with tolerance 0; the 12 regression states; the CRI mixer interleave; one map change;
the opening movie). Both keep the same batches and effects, so the fingerprints were identical; both lost on EE speed.

- A, `PS2X_IOP_INLINE_BATCH=2` (every batch on the EE thread): fight-boss -23.4 / -14.9 points (median / min),
  user-quick -15.0 / -15.0, engeve min -1.3. The IOP batch then adds its full run time to the EE thread in the scenes
  where the IOP is busy.
- B', `PS2X_IOP_INLINE_IDLE=<n>` (snapshot `src-joinstats-1111` only, exe `8ad118da`): the batch after one with at most
  n IOP instructions runs on the EE thread, the rest on the worker. With n = 0, 77% of the batches ran inline in
  dialogue-night, and 20% of those turned out busy. night -20.4 / -16.6, worldmap-walk -14.8; the movie dropped 2 and
  4 frames (threaded 0). Fewer waits (540-1240/s against 2000-6300/s), but long ones (p99 about 2.9 ms, max about
  21 ms): after a run of inline batches, the worker is woken from a deep sleep on a loaded host.
- Not done: a worker kept warm (spinning) during the inline runs. It would cost a core on the user's 2.5 GHz PC for
  +1 to +5 points in 3 scenes. Threaded stays the only path in main; the snapshot and the exe stay as a reference.

## The EE's wait for the IOP batch, measured (2026-11-11)

`PS2X_IOP_JOIN_STATS=1` (snapshot `src-joinstats-1111`, one object swapped into the main build; main has no such counters)
prints the EE's waits for the threaded batch every 5 s. The skill `iop-join` holds the runs and the tables.

PC (packet-iopjoin-1111, 60 s per scene, TOA_STATUS=10, Scale 3, pcsx2 GS, card 2de89de4 copy; runs on1, off1, on2):

| scene | stats | EE % med / min | waits/s | wait ms/s (share of time) | batch wait p50 / p99 / max (us) |
|---|---|---|---|---|---|
| engeve-heavy | on1 | 100.1 / 99.8 | 7274 | 101.5 (10.1 %) | 5.5 / 140 / 1468 |
| engeve-heavy | on2 | 100.1 / 99.8 | 7299 | 97.3 (9.7 %) | 5.2 / 126 / 1145 |
| engeve-heavy | off | 99.8 / 99.1 | | | |
| dialogue-night | on1 | 100.1 / 100.0 | 7439 | 111.4 (11.1 %) | 6.0 / 136 / 1363 |
| dialogue-night | on2 | 99.9 / 99.7 | 7449 | 104.4 (10.4 %) | 5.7 / 126 / 1182 |
| dialogue-night | off | 100.1 / 100.0 | | | |

About 8840 batches/s; flips p5 29.7-29.9 (30 flips/s scenes). The stats' own cost is not measurable (on against off).
Linux (6 busy vCPUs, `PS2X_IOP_WORKER_SPIN_US` default 5): 6200-7400 waits/s, 100-130 ms/s, p50 3 us, p99 150-250 us,
max 4-18 ms: the same wait count, but a longer tail from host scheduling.

- The worker's idle spin (`PS2X_IOP_WORKER_SPIN_US`, an existing knob) does not shorten the waits: 0 / 5 / 50 / 150 / 300 us
  on Linux gave the same 6200-7400 waits/s, a p50 of 3 us at every value, a worse EE minimum above 50 us (engeve 74 ->
  34 % at 300) and a worker at 10 / 10 / 14-16 / 20-23 / 25-27 % of a core. No change in main.
- Conclusion: the EE waits on about 10 % of its time, but on the PC it still reaches real time (EE % median 100, minimum
  99.1-100), so the IOP handover is not what drops frames in these scenes. The IOP's own code is small too (IOP busy 3.8 -
  4.9 %, 79-83 % already AOT, no loop above 12 %; the interpreted CRI_ADX_Driver is 15-19 % of the IOP's instructions,
  about 0.35 % of one core). The IOP lever is closed.

## The EE's wait for the display write, measured (PC, 2026-11-11)

Every write to a GS display register (PMODE, SMODE, DISPFB, DISPLAY, BGCOLOR) drained the VU worker and the GIF stage first
(`WaitSite::GsPrivWrite`). The wait is small on average (A below: 221 us per field) but it was the largest EE-side wait left in engeve.
`PS2X_MTVU_GS_ORDERED=1` (default off, test only) skips the drain for the display registers and posts the vblank register snapshot as an
ordered job through the VU worker and the GIF stage, so it still reaches the GS back end behind the GIF data of the earlier kicks.
`PS2X_MTVU_PRIO=tc` (arm C) puts the VU thread alone at TIME_CRITICAL (the PC already runs it at Highest). The knob is rejected and not
in main; the diff and a snapshot are kept in the notes (gsord-merge-1111).

Linux checks of the knob: with it off the fingerprint is identical to main; with it on, EE RAM is identical, the EVU section differs in 4 bytes
(`accounted`, the VU1 timing model sees less completed work when the EE asks), EIOP varies between runs, regress 12/12 on and off.
GsPrivWrite on engeve-heavy fell from 2.4-3.2 to 0.01-0.03 ms per field (loaded host).

### PC result (packet-gsord-1111, build/pc-runs/gsord-1111-pc; A off, B ordered, C ordered + TIME_CRITICAL)

| scene | arm | over-25 per run (mean) | p50 ms | p99 ms | GsPrivWrite us/field | EnqueueFull | audio underruns / dropped | GS behind |
|---|---|---|---|---|---|---|---|---|
| engeve-heavy (3 runs) | A | 41 (39, 49, 35) | 16.7 | 28.1 | 221 (max 1606) | 0 | 0 / 0 | 0 of 9149 |
| engeve-heavy | B | 1516 (1511, 1518, 1519) | 16.0 | 34.5 | 0 | 0 | 0 / 0 | 0 of 9193 |
| engeve-heavy | C | 1504 (1523, 1467, 1523) | 15.7-16.1 | 35.4 | 0 | 0 | 0 / 0 | 0 of 9148 |
| garden-bridge | A / B / C | 32 / 495 / 184 | 16.7 / 15.8 / 18.2 | 26.0 / 33.4 / 29.1 | 308 / 0 / 0 | 0 | 0 / 0 | 0 |
| fight-boss | A / C (the B run failed the busy gate, 38.5 %) | 0 / 0 | 16.7 / 16.7 | 18.1 / 18.2 | 1 / 0 | 0 | 0 / 0 | 2 / 0 |

EE % (98.8-100) and flips p5 (29.8-29.9 on 30 fps scenes) are equal in all arms. B and C remove the wait, but about half of all engeve
presents become over-25 intervals.

### Why the ordered token pairs the presents

- Intervals in B alternate 25 / 8 ms (A: 16-17 ms every present); the mean stays 16.6 ms, so no present is lost. The GS thread is idle 80 %
  of the time (gif 4.6-5.8 ms of 25) and its windows alternate between 2639 ops / 48 chunks and 1 op / 1 chunk (the vblank token alone):
  the stream is [data of the frame][token][token][data]...
- The token is a job behind the VU1 work in the VU job queue, so it reaches the back end at max(EE vblank, time the VU worker finishes the jobs
  before it). Engeve draws one frame per two fields and its VU1 work ends about 8.5 ms after the first vblank: that token is late and the next one,
  posted 16.7 ms later, finds the queue empty and passes at once (arrival gaps 16.7 + 8.5 = 25 and 16.7 - 8.5 = 8). The back end presents at arrival
  (the pacer is off), so the display shows arrival times, not the EE's vblank grid. The snapshot is not late (taken on the EE at its vblank), and
  there are no two flips in one field. C changes nothing: the lag is VU1 work, not preemption.
- Not measured: the lag per token is inferred from the intervals and the stream layout (no post time was logged).

### What is left in arm A

- 35-49 over-25 intervals per 60 s run, all "fed late (EE/VU side)": GS idle 81 %, no queue-full or Drain waits, no GS behind.
- They come in 3-5 bursts per run, 0.15-1.1 s each (5-28 intervals), with every second present 25-40 ms after the last: the same short/long
  pairing, caused at the EE (run 01: 28.9-29.2 s, 42.2-42.4, 54.6-54.9, 59.0-59.1, 60.2-60.8; run 06: 34.3-35.0, 45.9-47.0; run 08: 36.4-37.3, 39.5-39.8).
- In those windows the EE blocks 12-18 ms at the PMODE write for the VU worker: GsPrivWrite is 600-1600 us per field there (worst 18-20 ms,
  5.5 blocked waits/s of 29.9 PMODE writes/s) against 8-47 us in normal windows, and the EE's spare time (PacingSleep) drops from 8.1-8.5 to
  6.9-7.5 ms per field. So the 221 us average is concentrated in these windows. The cause is the VU worker running about a field behind the EE
  in the heavy part of the frame, not the GS or the present. The worker's busy ms per field was not logged in these runs, so that part is inferred.

### Consequences

- The ordered token only pays if the present is decoupled from the token's arrival (hold to the EE vblank time plus a fixed delay). A delay of about 9 ms
  covers the steady lag, not a burst (12-18 ms); not built.
- The lever for the bursts is the VU worker's cost: `PS2X_VU1_NATIVE_AVX2=1` with `PS2X_VU1_NATIVE_ENTRIES=0x19FFF` (packet-vu1b) took
  engeve-heavy over-25 from 292 / 22 to 16 / 8 on the same scene (p99 36-38 to 18.4-18.8 ms), but cutscene-sea-d17 rose from 18 to 51.
