# 017: The EE's idle loops (Task 4)

Loops of the game's own EE code that only wait for an event. The generated code runs them as written, 32 EE cycles a
turn, so a wait costs host time for every turn until the event comes. `PS2X_EE_IDLE` (on by default, `0` off) watches them
at the generated code's checkpoints: `stats` counts the waits, unset or `1` also advances the EE clock to the event instead of
running the loop.

## Status (2026-11-02, `skit-hle` as Task 4)

- The frame kick's wait (below) is handled. With `PS2X_EE_IDLE=1` the Linux regression set passes 12 of 12
  (`run-20261102-183639`).
- On by default since 2026-11-05 (`PS2X_EE_IDLE=0` turns it off). The first PC run put the skipped time into the IOP
  join's spin; the 12:42 PC run (below) shows the skip alone lowering the EE thread's load 6-8 points and the fastest
  garden-bridge, while inline batches and a 20 us join spin do not help it.
- Code: `runtime/ps2xRuntime/include/runtime/ee_idle_loops.h`, `runtime/ps2xRuntime/src/lib/ee_idle_loops.cpp`, called
  from `PS2Runtime::eeCheckpointDue`'s slow path (`ps2_runtime.cpp`).

## The frame kick's wait (sub_001A4430, 0x1A4508-0x1A4544)

`sub_001A4430` (called from 0x1A61C8 once a frame) kicks the next frame's VIF1 DMA queue. Before that it waits:

```
1a4508  lw    v1, -0x5AE8(gp)     # queue read pointer
1a450c  daddu s0, zero, zero
1a4510  lw    v0, -0x5AE4(gp)     # queue write pointer
1a4514  bnel  v1, v0, 1a452c
1a4518  addiu s0, zero, 1
1a451c  lbu   v0, -0x5AF0(gp)     # busy count
1a4520  beqz  v0, 1a4530
1a4524  lw    v0, -0x6FE8(gp)
1a4528  addiu s0, zero, 1
1a452c  lw    v0, -0x6FE8(gp)     # hook, called each turn if set
1a4530  beqz  v0, 1a4540
1a4534  daddu a0, s0, zero
1a4538  jalr  v0
1a453c  daddu a1, s2, zero
1a4540  bnez  s0, 1a4508
1a4544  lui   s0, 1               # delay slot: $s0 is no longer the condition at the branch
```

- The queue drains through the VIF1 DMA end handler 0x1A37D8 (`AddDmacHandler`, channel 1, installed by 0x1A5AA0).
  It kicks no chain while a flip is pending (gp-0x5B51). The VBlank start handler 0x1A3D48 (`AddIntcHandler`, cause 2)
  does the flip, clears the flag, and the queue moves on.
- So the loop waits for the VBlank, an event the EE scheduler has at a fixed EE cycle.
- The `bc0f` loop at 0x1A4494 (a DMA wait) costs nothing: the generated code takes CPCOND0 as set.

Measured on the Linux toa (`PS2X_EE_IDLE=stats`, 40 s from each state, 5 s windows):

| Scene | Waits | EE cycles each | Share of EE time | Why |
|---|---|---|---|---|
| battle-2 | 60 a second | 4.08 M | 83% | read != write pointer in every check; busy count and hook never |
| garden-bridge | 60 a second | 4.52 M | 92% | same |
| resume-2033 | 60 a second | 4.60 M | 93.5% | same |

The game does its frame in 0.3 to 0.8 M EE cycles and waits for the VBlank the rest of the 4.9 M.

## The skip

At the checkpoint of the loop's backward branch (the slow path, every 256 deferred cycles or so) with the pc at
0x1A4508:

1. The loop's 16 words are checked once against the ones above; other code there is left alone.
2. The queue pointers, the busy count and the hook are read from memory (gp from the context).
3. If the loop still waits and has no hook, `EeScheduler::skipIdleCycles()` advances the clock in steps of up to 1,024
   cycles to the next scheduled event (the VBlank, or an EE timer before it). Timers and the IOP advance with each
   step, as the loop's turns would have moved them. It stops at once when another thread posts an event.
4. It declines inside an interrupt, with guest invocations queued, or with a thread of the same or higher priority
   ready.

The scheduler's checkpoint then sees the event, and the interrupt runs as before.

| Scene | Skipped EE time | Loop checkpoints per 5 s |
|---|---|---|
| battle-2 | 82% | 4.78 M → 34 k |
| garden-bridge | 91% | 5.30 M → 38 k |
| resume-2033 | 92.6% | 5.39 M → 38 k |

The event lands at the scheduled cycle instead of at the first loop checkpoint past it (up to about 256 cycles
earlier). Pixel identity cannot judge that: two runs with the same setting already differ (finding 015, the async
IOP thread). The regression set's screenshots and problem lines are the check.

## Host CPU (Linux toa, `hle-check/ee_cpu.py`, 20 s after the load, `eecpu-20261102-183332`)

| Scene | GameThread, off | GameThread, on |
|---|---|---|
| battle-2 | 54.8% | 53.3% |
| garden-bridge | 56.0% | 56.3% |
| resume-2033 | 46.4% | 42.1% |

The server's EE runs ahead of real time and paces itself with sleeps, so the skipped turns mostly become sleep that
was already there; the loop's turns were cheap (a deferred checkpoint each).

## The PC: the skipped time goes to the IOP join (2026-11-05)

PC run (toa.exe 18:42:57, host-profile 15 s per state, `build/pc-runs/task4/ee-idle/REPORT.md`):

| Scene | EE thread busy, off → on | sub_001A4430 | IopSubsystem waitBatch |
|---|---|---|---|
| battle-2 | 98.9% → 95.0% | 8.3% → 0% | 10.9% → 18.7% |
| garden-bridge | 100% → 100% | 7.0% → 0% | 7.9% → 14.8% |
| resume-2033 | 69.1% → 60.4% | 11.0% → 0% | 13.6% → 23.7% |

The loop is gone, but the EE thread stays busy: it reaches the IOP's next batch sooner and spins in
`waitBatchDone` (`PS2X_IOP_JOIN_SPIN_US`, 200 us, against batches of about 15 us) instead of running the loop.

Linux check (toa 12:27, inline batches off, `ee_cpu.py --profile 15`, `eecpu-20261105-121910`; the host was 1-17%
idle, so the EE speeds are noisy; waitBatchDone is its share of GameThread's wall-time samples):

| Scene | GameThread CPU, off → on | EE speed, off → on | CPU per emulated second | waitBatchDone |
|---|---|---|---|---|
| battle-2 | 33.7% → 44.6 / 41.7% | 44.7% → 71.3 / 63.4% | 0.75 → 0.63 / 0.66 | 15.6% → 16.4 / 17.4% |
| garden-bridge | 47.3% → 41.7 / 40.1% | 63.4% → 53.0 / 53.3% | 0.75 → 0.79 / 0.75 | 14.3% → 16.7 / 16.3% |
| resume-2033 | 35.6% → 33.4 / 33.4% | 66.7% → 64.3 / 65.0% | 0.53 → 0.52 / 0.51 | 22.0% → 24.8 / 22.6% |

- The Linux EE is not CPU-bound: the loop is 0.2-0.9% of GameThread with the skip off, and GameThread spends 55-65%
  of its time in libc (asleep). So the skip changes little there, and waitBatchDone grows by 1-3 points.
- waitBatchDone's own samples (the spin) are already 14-22% of GameThread's time with the skip off: 30-60% of its CPU.
- The next PC run was to check whether a shorter join wait (the IOP batch run on the EE thread,
  `PS2X_IOP_INLINE_BATCH=1`, or a shorter spin, `PS2X_IOP_JOIN_SPIN_US`) helps the skip: it does not (below).

## The PC with a shorter join wait (2026-11-05)

PC run (toa.exe 12:42:10, `ee_idle_ab.ps1`, one run per variant, `build/pc-runs/task4/ee-idle-ab/`; EE busy = the
EE thread outside kernel waits, join = waitBatchDone in the profile, on EE / join wait from `PS2X_IOP_THREAD_STATS`):

| Variant | EE speed, battle / garden / resume | EE busy | join | IOP on EE | on EE | join wait |
|---|---|---|---|---|---|---|
| off | 100.1 / 80.1 / 100.1% | 97.3 / 97.7 / 68.5% | 11.6 / 7.3 / 14.0% | 0.9 / 0.5 / 0.7% | 0% | 11.1 / 9.1 / 14.1% |
| off + inline | 100.1 / 83.5 / 100.1% | 94.2 / 98.4 / 71.3% | 10.7 / 7.1 / 16.4% | 0.7 / 0.4 / 0.6% | 0% | 10.4 / 8.8 / 14.6% |
| on | 100.1 / 85.9 / 100.1% | 91.0 / 97.8 / 60.8% | 19.4 / 15.0 / 24.6% | 0 / 0.1 / 0.2% | 0% | 18.6 / 16.8 / 24.1% |
| on + inline | 100.1 / 76.8 / 100.1% | 95.9 / 96.6 / 74.6% | 15.2 / 10.6 / 21.1% | 10.3 / 8.3 / 15.3% | 51 / 57 / 55% | 15.1 / 12.6 / 20.9% |
| on + join spin 20 us | 100.1 / 80.5 / 100.1% | 87.8 / 93.1 / 59.3% | 14.0 / 11.0 / 17.7% | 0.3 / 0.2 / 0.4% | 0% | 21.9 / 18.9 / 28.2% |

- The skip alone (on) lowers the EE thread's load where the EE has headroom (battle 97.3 → 91.0%, resume 68.5 →
  60.8%) and runs garden-bridge, the only CPU-bound scene, fastest (80.1 → 85.9%).
- Inline batches need the skip: without it the EE never comes back within the 2000 ns gap (0% on the EE). With it,
  half the batches run on the EE thread; the join wait falls 3-4 points, but the batches cost 8-15% there, so the
  EE thread is busier and garden-bridge slower (76.8%).
- A 20 us join spin frees the most CPU (busy 3-5 points below on) but the EE waits longer for the futex wake-up
  (join wait +2-4 points) and garden-bridge is slower (80.5%).
- One run per variant: a few points, garden-bridge's speed above all, may be noise.
- The sound faults heard in these runs (garden-bridge clicks, a long tone instead of the world map's music in
  resume-2033) were the same in all five variants.

## The rest of the game's code on the EE thread (2026-11-05)

Is any other recompiled function worth a native routine? From the PC profiles (`build/pc-runs/audio-perf/`
profile-20261102-152913.txt, battle-2, all entries; `task4/ee-idle/resume-2033-*.txt`, top entries only):

- Recompiled game code (`sub_*`, `btl_sub_*`) is 22.4% of the EE thread in battle-2: the frame kick's loop 10.1%, and
  the other 191 functions 12.3% together, none above 0.6%. VU1 (27% or more), the EE scheduler's checkpoints and
  dispatch (about 11%), VIF1/GIF processing (6.7%) and the IOP join are larger.
- The hottest four are the game's DMA packet code, the same in both scenes:

| Function | Size | Share, battle-2 / resume-2033 | What it does |
|---|---|---|---|
| sub_001BF198 | 260 instructions, no loop | 0.6% / 1.1-1.2% | writes a packet of 12 quadwords through sub_001A5028, then calls a function pointer |
| sub_001BB9B8 | 172 instructions, 3 loops | 0.4% / 1.1-1.4% | copies quadwords (lq/sq) into VIF UNPACK packets, 16 at a time, at the packet pointer gp-0x5B60; calls 0x1BA8F0 and a function pointer |
| sub_001A5028 | 302 instructions, 1 loop | 0.6% / 0.8-1.0% | reserves space in the packet buffer; when gp-0x5B20 has less than the size * 16 + 0xC0, it calls the frame kick sub_001A4430 and tries again |
| sub_001A6518 | 669 instructions, no loop | 0.6% / 0.7-1.0% | sets up a draw: 13 calls to sub_001A5028, then sub_001BF198 and sub_001BFE00 |

- A native version would save their recompiled code's overhead (context registers, memory access, checkpoints),
  perhaps half of it: about 1% of the EE thread in battle-2 and 2% in resume-2033 for all four. They share the
  packet buffer's state with the frame kick and the VIF1 DMA end handler and call function pointers, so each would
  need the same output in guest memory, byte for byte. Not done: the gain is too small for that risk.

## Tools

- `PS2X_EE_IDLE=stats|1|0` (unset = 1): a line every 5 s of EE time: waits, cycles each, share of EE time, why, skipped share.
- `ee_cpu.py`: CPU per game thread from `/proc`, per case and variant.
- `ee_idle_ab.ps1` (PC) + `ee_idle_ab.py`: five settings of the skip and the IOP join per
  scene, with a summary per run.
