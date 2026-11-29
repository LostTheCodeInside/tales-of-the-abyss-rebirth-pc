# 009: The IOP, toward native code

What the emulated IOP spends its instructions on in field, battle and world map, and two ways to replace the
interpreter: native routines inside it (a) and a full HLE of the modules' protocols (b).

## Status (handoff, 2026-11-02 03:40, the PC's before/after added 09:00, `iop-native` on the build host)

- **Next step taken (2026-11-02, `sound-adx`): CRI's whole audio path off the IOP**, [finding 013](013-sound-adx.md):
  `TOA_CRI_AUDIO=native` (off by default) mixes ADXT's PCM on the host with the driver's arithmetic, checked bit for
  bit against the driver (`ps2x/iop/cri_mixer.h`; `native_test --replay` and `--convert`). `PS2X_IOP_CRI_DUMP=<file>`
  writes the driver's mixer output (the saturate routine's passes) for that comparison.
- **CRI mixer native: done, on by default since 03:35** (`PS2X_IOP_NATIVE=0` turns it off). The three loops of the
  mixer pass (31% of all IOP instructions in field and battle) are native blocks bound by code hash ("Native
  routines" below). Evidence, in order:
  - Offline (`iop-profile/native_test.sh`, Linux, no game): 0 mismatches in 1.64 million fuzzed calls against the
    interpreter on five IOP RAM dumps, invalid set-ups declined without a change, every injected mutation caught;
    `--replay` of CRI's mixer pass itself: 40 of 40 passes identical (registers, instruction count, all RAM).
  - In the game (Linux test setup, `native_ab.py`, 00:21-00:56): `PS2X_IOP_NATIVE_VERIFY=50` verified 1,197 calls in
    battle-2 and 900 in resume-1704, 0 mismatches, 0 declined, 31.3% of the IOP's instructions native; resume-2033
    (world map, sequenced music) never enters the loops. Audio: two runs are never bit-identical, not even two with
    the routines off (45% of the samples equal after 10 s), so the check is the loudness envelope after the load:
    off against on correlates 1.000 (battle) and 0.989 (field), same mean RMS, no silent block.
  - Speed (game-thread CPU time, `PS2X_IOP_HOST_TIME`; the IOP runs on the EE thread): battle 102.2 against 88.2 ms
    per IOP second (-13.6%), field 106.5 against 92.4 (-13.2%), two runs each, run-to-run spread about 1.5%; about
    10 ns of game-thread time per instruction the routines take over.
  - Acceptance (coordinator's order, decision of 2026-11-02 delegated by the user): `regress.py --exe
    <baseline exe> --env PS2X_IOP_NATIVE=1` against `state/baseline-linux` (the same exe
    with the routines off): 12 of 12 passed, the same problem lines (`run-20261102-033011`). Then the default was
    flipped (`bindNativeRoutines`) and both builds made again (Windows `toa.exe` and Linux `toa`, 03:35).
- **Black-screen patch: in the tree, on by default; the PC before/after shows no regression from it.** Both patches
  of `blackscreen/state/` are in `iop_emulator.cpp`: `fix.patch` (`PS2X_IOP_RPC_NOWAIT=1` restores the
  old order) and `fix-timeslice.patch` (`PS2X_IOP_TIMESLICE=1` restores the round robin). Before: the PC's baseline
  (`bin-o2` of 20:02, MSVC, no patch, two runs per case). After: the `iop-native-off` snapshot (clang-cl, 00:02: the
  patch, the routines off) on the PC, `build/pc-runs/run-20261102-080331`: 11 of 12 passed, every problem line the
  baseline's (resume-1747 7, resume-1830-unlocked 1, resume-2033 1, the same VU1 lines); the 06:28 build
  (`run-20261102-081016`) 12 of 12 with the same lines. EE speeds are not comparable (clang-cl against MSVC).
  - garden-bridge failed in both its runs (19 s, 51% of the picture changed) and resume-2033 needed a second run:
    the game took input the test never gave. The screenshots are taken at the baseline's frame count and the
    picture is right, but at 19 s Luke has walked off (that case's pad FIFO stays empty), and in resume-2033's first
    run a Cross opened the Save screen within 5 s. Not the patch:
    - the 06:28 build, patch included, did the same in mansion-hall's first run (Luke walked to the exit) and passed
      garden-bridge;
    - on Linux, where no keyboard or gamepad reaches the game, the patch with the routines off (`baseline-linux`,
      the 00:26 build) differs by 0.0% between its two runs in every case but battle-tutorial, and the runs at
      03:30 (that exe, routines on) and 06:24 (the 05:51 build) passed 12 of 12;
    - the hits fall at random times and two of three re-runs straight after passed (garden-bridge's two runs were
      back to back, 08:03:32 and 08:03:57).
  - Likely source: `ps2_host_input.cpp` adds the real devices to `PS2X_PAD_FIFO`'s input, and the keyboard counts
    while the game window has the focus. Without a `toa.ini` (as in `bin-iopnat`) the defaults map WASD to the left
    stick and the Down arrow to Cross, so keys pressed on the PC while a test window has the focus reach the game.
    Not proven: nothing logs host input, and the PC baseline (recorded at 22:20, 24 case runs) had no such hit.
    Closed off since 2026-11-02: with `PS2X_PAD_FIFO` set, the host's devices press nothing (pads stay plugged in).
- **Built, in the tree:** `PS2X_IOP_PROFILE`, IRX names for buffer-loaded modules, the native-routine layer (blocks
  with `exitOffset`; after a verify mismatch a routine's other calls go to the interpreter), `PS2X_IOP_HOST_TIME`.
- **Next steps:** a test run should read only its pad FIFO (`ps2_host_input.cpp`, not this session's file), then
  garden-bridge again on the PC; then the order under "Recommendation" (rest of 0x540a4, the
  interrupt-lock pair, the interpreter's fixed costs: at 102 ms per IOP second in battle the IOP is about a tenth of
  the game thread).

Tools: `iop-profile` (`runs.py` runs the three scenes, `iopprof.py` attributes a profile to modules,
threads and functions, `irxmap.py` names the IRX in a save state).

## Profile

`PS2X_IOP_PROFILE` counts every IOP instruction from the state load on; "busy" is instructions / IOP cycles (one
instruction a cycle; idle time moves the clock without instructions). Build of 22:40, below-normal priority.

| Scene (state) | IOP time | Instructions | Busy | Largest modules (% of instructions) |
|---|---|---|---|---|
| Battle (`battle-2`) | 35 s | 156.1 M | 12.1% | CRI_ADX_Driver 67.6, padman 8.8, SdmLib 8.1, CeiLib 5.0, PfmLib 3.7, modhsyn 3.0 |
| Field (`resume-1704`, Tataroo Valley) | 15 s | 66.9 M | 12.1% | CRI_ADX_Driver 67.5, the rest as in battle |
| World map (`resume-2033`) | 55 s | 148.7 M | 7.3% | modhsyn 22.6, CRI_ADX_Driver 22.6, padman 15.3, SdmLib 13.6, CeiLib 8.2, PfmLib 7.2 |

Field and battle are the same workload: ADX music streamed by CRI. By thread (battle): 46 (CRI mixer, priority 39)
62%, 52 (SdmLib) 9%, 53 (CeiLib) 8%, 13 (ADX server, once a vblank) 6%, padman's threads about 10%. Hottest code:

| Function | Module | Battle | World map | Calls/s | Instr/call | What |
|---|---|---|---|---|---|---|
| 0x540a4 | CRI_ADX_Driver | 36.1% | 3.1% | 187 | 8,555 (world map 442) | mixer pass (PSM): SJ slots, scale, mix, saturate |
| 0x575a8 / 0x575f4 | CRI_ADX_Driver | 3.8 / 5.1% | 2.3 / 3.1% | 9,300 | 18 / 25 | nested interrupt lock (counter at 0x5e4b0, CpuSuspendIntr/CpuResumeIntr at 0 crossings) |
| 0x57d00, 0x57c9c | CRI_ADX_Driver | 3.3, 1.4% | | 2,400 | 60, 25 | SJ ring buffer GetChunk |
| 0x0d24c8 | SdmLib | 2.3% | 3.8% | 3,800 | 27 | |
| 0x6e34c, 0x6dba4 | modhsyn | | 4.5, 4.2% | 240, 1,550 | 511, 73 | SPU2 synthesizer (sequenced music) |

Inside 0x540a4 (battle, % of all IOP instructions): saturate loop 0x55a5c-0x55d30 15.9%, scale-and-add loop
0x555f8-0x55a0c 8.8%, scale loop 0x549e0-0x54cf4 6.7%, slot loop 0x540e8 2.5%, unity-gain loop 0x544c4 1.2%.

Host side (battle, `host-profile` 10 s; only 343 samples on a machine running four games, so rough): the IOP worker
thread is about 47% busy; the interpreter (`executeInstruction`, `step`, `runCpu`, `schedulePendingDma`, the DMA
service, `write32`) takes about 27 points, SPU2 (`runVoice`, `stepAddress`, `reverbFrame`, `mixCore`) 8, audio
output 3, kernel bookkeeping (`cleanupDeadThreads`, `bestReadyPriority`, semaphores, `tolower` in the import
dispatch) 3, the profiler itself 2.6. The interpreter is about 60% of the IOP thread's work, SPU2 about 16%.

## Who is "buffer@0x87b40"

The EE loads each IRX of IRXARC.BIN from a buffer in IOP RAM (`LoadModuleBuffer`), and the runtime named such a
module after the buffer: 0x80000 for sio2man, multitap_manager and mcserv, **0x87b40 for padman, mcman,
Sound_Device_Library (libsd), CRI_ADX_Driver, sdr_driver, SPU2_Synthesizer_Module (modhsyn),
Midi_Sequencer_Module (modmidi) and SE_Sequence_Input_Module**. `PS2X_IOP_PC_HIST` summed its modules by name, so
those eight were one line. The old figures (66%, SDM 13.6, CEI 8.2, PFM 7.2) are the world map's: modhsyn 22.6 +
CRI 22.6 + padman 15.3 + modmidi 3.1 + libsd 2.5 = 66.1%. In field and battle CRI_ADX_Driver alone is 67.6%. New
boots name such modules after the IRX's IOPMOD header; a save state keeps the names it was saved with, so
`irxmap.py` matches each IRX's code in IOP RAM.

| id | Base | IRX (version) | | id | Base | IRX (version) |
|---|---|---|---|---|---|---|
| 1 | 0x10000 | sio2man (0x311) | | 8 | 0x67200 | sdr_driver (0x401) |
| 2 | 0x10d00 | multitap_manager (0x310) | | 9 | 0x68f00 | SPU2_Synthesizer_Module (0x105) |
| 3 | 0x12c00 | padman (0x422) | | 10 | 0x79500 | Midi_Sequencer_Module (0x202) |
| 4 | 0x1cb00 | mcman (0x230) | | 11 | 0x7d400 | SE_Sequence_Input_Module (0x101) |
| 5 | 0x47a00 | mcserv (0x210) | | 12 | 0xc3300 | CeiLib (CEI.IRX) |
| 6 | 0x4b300 | Sound_Device_Library (0x303) | | 13 | 0x151a00 | PfmLib (PFM.IRX) |
| 7 | 0x51000 | CRI_ADX_Driver (0x92c) | | 14 | 0xd1200 | SdmLib (SDM.IRX) |

Modules 5 and 11 match no code window (`votes` 0); they are named by load order and size.

The sound stack: the EE talks to CeiLib (SIF commands) and SdmLib, which drives PfmLib, which plays through Sony's
CSL modules (modmidi, modhsyn, modsein) and libsd on the SPU2; ADX streams go through CRI_ADX_Driver (RPC
0x90000200, SJ ring buffers, the mixer, libsd block transfer into the SPU2's ADMA input). In 80 s of battle the EE
made 1,669 RPCs to 0x80000900 (multitap_manager, function 3) and about 30 to CRI.

## Design

### (a) Native routines inside the interpreter

Built (three routines, "Native routines" below): `native/iop_native.h` describes a routine by module offset, an exit
offset for a block (0: a function), a FNV-1a hash of the code it stands for (as relocated) and a function. After
every module load or unload and every state load, each routine is bound where the code at module base + offset hashes
to its value; a bitmap with a bit per RAM word marks the entries and `step()` tests it before each instruction. At an
entry `runNative` declines when a branch is pending or the entry's first word changed; a load still in the caller's
delay slot is committed first unless the first instruction uses its register. The routine sets registers, hi/lo, a
pending load and RAM as the guest code would (stores marked with `IopMemory::markWritten`, like the interpreter's),
and returns the interpreter's instruction count: the clock moves by as many cycles, so timers, vblank and DMA see the
same time.

`PS2X_IOP_NATIVE_VERIFY=<n>`: every n-th call also runs the guest code in the interpreter from the same state (no
interrupts in between), then the routine; it compares all 32 registers, hi/lo, pc, the pending load, the instruction
count and all 2 MB of RAM, keeps the interpreter's result, logs the first 10 mismatches of a routine (after the
first, its calls that are not verified go to the interpreter) and a line every 20 s of IOP time per routine. A
verified call copies RAM three times, so n of 50 or more in play.
- 2026-11-11 (Linux, exe 0841e576 = PC df450a5a, worldmap-free save on a test card copy): one save calls ecc 128
  9,944 times and xor sum 17,421 times (PS2X_IOP_PROFILE). Save burst: off ~4 s, MCMAN=1 ~4 s, VERIFY=1 ~4 s,
  MCMAN=1 + VERIFY=1 ~8 s (two runs each). So the PC's 70.5 s save (MCMAN=1 + VERIFY=1, against 4.25 s off) is the
  cost of VERIFY=1 on ~27,000 calls, not the native path; the routines only touch IOP RAM, so there are no double
  card writes. The 20 s report line comes from the IOP cycle count, so a short run shows only its first line (stale
  counts). Time the native save with VERIFY unset, or check it with VERIFY=64.

Limits: a routine runs at once, so interrupts and thread switches wait until it ends (1,600-2,100 cycles, 43-57
us, for the mixer loops); routines may touch RAM only and call no imports; a hash mismatch (another game version,
another load base) just leaves the interpreter. The VU1 routines (finding 006) work the same way.

A follow-up of (a), (a'): generate the routines instead of writing them, i.e. recompile the fixed set of 14 IRX
statically as the EE is (R3000A, load delay slots honoured or proven unused), checked by the same verify mode.

### (b) HLE of the modules' protocols

- ADX (CRI_ADX_Driver): serve RPC 0x90000200 (functions 0x400-0x42x seen) and the status the EE library polls in IOP
  memory from host code: read the stream, decode ADX (documented: 18-byte frames of 32 four-bit samples, a scale
  and a two-tap predictor), mix and hand the PCM to the host audio instead of the SPU2's ADMA input. Removes CRI's
  68% in field and battle and SPU2's ADMA path, but CRI's protocol (SJ ring buffers, the mixer's slots, voice
  destroy and the loop and volume calls) is undocumented and wide.
- Sequenced sound (SdmLib, PfmLib, CeiLib, modhsyn, modmidi, modsein): a native sequencer and synthesizer with the
  SPU2's voice behaviour (ADPCM, envelopes, pitch, reverb), i.e. a reimplementation of Namco's three libraries and
  Sony's CSL; the largest piece and the riskiest for sound fidelity.
- CVM: the EE's CRI file layer reads the `*.CVM` packages through the IOP's file services (fileio RPC 0x80000001,
  finding 008); an HLE of that layer takes the IOP out of file streaming (small IOP share; mainly latency).

### Recommendation

1. (a) for the CRI mixer (done: "Native routines" below, 31% of all IOP instructions in field and battle); then
   the rest of 0x540a4 and the interrupt-lock pair 0x575a8/0x575f4 (9%). The pair keeps a nesting counter at
   0x5e4b0: only the outermost lock calls CpuSuspendIntr (intrman 17, result kept at 0x5e4b4) and only the last
   unlock CpuResumeIntr (18). The nested calls touch RAM only and fit the layer as it is; the outer ones need a
   routine that calls an import. The replay (all 12 battle inputs filled) counts 28 such import calls a pass, and
   each call of the pair is only 13-25 instructions, so measure the dispatch cost before writing it.
2. The interpreter's fixed costs, which every scene pays (the world map has no single hot spot): look import stubs
   up in a bitmap instead of reading the word at every pc, fewer checks per `step()`, `cleanupDeadThreads` only when
   a thread ended; SPU2 `runVoice` early outs for silent voices.
3. (a'): static recompilation of the IRX set, verified against the interpreter: native IOP without touching any
   protocol, and the end of the interpreter for this game.
4. (b) only where it gives more than speed, starting with ADX streaming (host audio path, latency); the sequenced
   sound last. After (a') HLE is optional for speed.

## Native routines: the CRI mixer loops

`native/cri_adx_mixer.cpp`, registered in `native/iop_native.cpp`, runs each loop from its head to its exit: a block
(`IopNativeRoutine::exitOffset`), entered at the head with any remaining count, so a declined call, or a pass that
started in the interpreter, comes back to the routine at the next back edge.

| Loop | Entry, exit (from base 0x51000) | Bytes, FNV-1a | Per iteration | Instructions |
|---|---|---|---|---|
| scale into the mix buffer | 0x39e0, 0x3cf8 | 0x318, 0x3e724e1e24ef4465 | 32 x `lh`, `mult a1`, `mflo`, `sra 8`, `sw` | 198 |
| scale and add | 0x45f8, 0x4a10 | 0x418, 0x9e847134bba9cb20 | 32 x `lh`, `mult a1`, `lw`, `sra 8`, `addu`, `sw` | 262 |
| saturate to 16 bits | 0x4a5c, 0x4d34 | 0x2d8, 0x1040181f1bb6e69f | 16 x `sh` of s0 if s0 < x (5), s1 if x < -0x7fff (7), else x (6); 16 loads, 6 more | 22 + sum |

The loop shapes were checked word by word against the disassembly (198, 262 and 182 words, no difference) and the
hashes are the same in five states (battle-2, resume-1704, resume-2033, garden-bridge, menu-cursor-system). Each
routine checks that every access of all iterations is aligned RAM before it changes anything (else it declines),
keeps the guest's order of loads and stores (buffers may overlap), leaves the registers, hi/lo and pc as the last
instruction does (pc in the entry's segment, so a kseg0 alias stays one) and marks its stores written.

Block support in the layer: `verifyNative` ends the interpreter's run at the block's exit with no branch pending (a
function still ends at the return to ra with sp restored); a call the routine declines counts as declined in verify
mode, not as a mismatch; the verify line comes every 20 s of IOP time.

Checks:
- Offline (Linux, no game needed): `iop-profile/native_test.sh` builds `native_test` (the interpreter core and the
  routines, g++) and fuzzes every routine on each `state/*.iop`: random registers (counts 1-64, any volume, kseg0 and
  kseg1 aliases), random buffers (a quarter of the cases inside 0x400 bytes, so they overlap; words near the
  saturation bounds), the interpreter to the exit against the routine, all registers, hi/lo, pc, pending load,
  instruction count and the 2 MB of RAM compared; invalid set-ups (count 0 or above 1024, a misaligned base, a buffer
  outside RAM) must be declined without a change. `--mutate` patches one instruction of each loop's guest code and
  must be seen. Result (2026-11-01): 0 mismatches in 1.64 million compared calls, every mutation seen; per
  instruction the routines take 0.12-0.15 ns (scale-set, scale-add) and 0.60 ns (saturate: random data defeats the
  branch predictor) against 3.4-4.1 ns for the interpreter core alone (g++ -O2, Ryzen 9 9950X).
- Offline, the real caller: `native_test --replay` (part of `native_test.sh`) runs CRI's mixer pass 0x540a4 on each
  mixer object of a dump, 8 passes in a row, once in the interpreter alone and once with the routines entered at
  their heads as the game enters them; import stubs return at once (sysclib memcpy/memmove/memset are done), no
  interrupts. The saved input SJs are drained (the pass ran just before the save), so each pass first fills every
  input ring buffer with the PCM it last held (SJ: +0x0c data, +0x10 free, +0x14/+0x18 positions, +0x1c buffer,
  +0x20 size; GetChunk 0x57d00). Result: all 40 passes agree (registers, instruction count, all RAM). Battle and
  Tataroo Valley (12 inputs): 25,100 instructions a pass, 79.7% of them in the routines (per pass 1 scale-set, 7
  scale-add, 2 saturate), the pass 3.1-3.5x faster on this host; garden, camp menu (3 inputs) 78% and 2.4-2.7x;
  world map (3 inputs, saturate only) 62% and 2.3x. The second mixer object (0x627a8) has no inputs in any dump.
- In the game (Windows PC or the Linux test setup): `iop-profile/native_ab.py` runs battle, field and world map with
  `PS2X_IOP_NATIVE_VERIFY=50`, then `PS2X_IOP_NATIVE=0` and `=1`, both with `PS2X_IOP_HOST_TIME=10`.

`PS2X_IOP_HOST_TIME=<s>` (any host): every <s> of IOP time a line with the host time `runCycles` took (threads,
interrupt work, SPU2) per IOP second and the share of the instructions native routines ran. Wall time of the
calling thread: measure on a quiet machine.

Expected: 31% fewer interpreted instructions in field and battle (about a fifth of the IOP thread's work), nothing on
the world map.

## IOP thread

`PS2X_IOP_THREAD` (on by default) runs the IOP in batches on a worker thread while the EE keeps going
(`runtime/ps2xIOP/src/iop_subsystem.cpp`, `runEeCyclesAsync`). Effects that land on the EE side (writes into EE RAM,
SIF commands, RPC completions) are queued by `DeferringHost` and replayed on the EE thread when it joins the batch;
every other IOP entry point (RPC, SIF DMA, IOP memory) joins first.

### Batches at fixed EE times (2026-11-02)

Before, cycles piled up while the worker was busy (up to 512 batches' worth), so how much IOP time a batch covered,
and at which EE cycle its effects arrived, depended on the host's speed. Now a batch is posted once 8192 EE cycles
have gathered, always after joining the previous one: the IOP and its effects meet the EE at the same EE times on a
fast host and a slow one. `PS2X_IOP_THREAD_LAG=1` brings the old way back. Left: the EE hands the IOP its cycles in
chunks of at least 512 (`EeScheduler::accountCycles`), so a batch's edge can still move by part of a chunk when a
full checkpoint comes at a host-dependent point (events posted from other threads zero the defer budget).

Sync mode (`PS2X_IOP_THREAD=0`) is not deterministic either, for an EE-side reason: `EeScheduler` treats a deadline
as due only when both its EE cycle and its host time have passed (vblank pacing, catch-up, alarms, idle skip,
`PS2X_EE_HOST_PACING`). A cycle-only test mode would be needed there.

### luke-room-free's flaky screenshot (2026-11-05)

With `PS2X_IOP_AOT=1`, 9 of 10 first runs passed; the tenth failed at the 5 s screenshot with 87.5% of the picture
changed. Not the IOP: `iop-profile/cut_probe.py` (screenshots back to back, each with the game frame before and after
the capture) shows the camera cutting from the room overview to the close-up of Luke at game frame 152-154 in all
three runs (AOT on, off, on). The overview is static from frame 90 or earlier up to the cut, the close-up from the
cut to 181. The baseline's 5 s shot was taken at frame 153, on the cut itself; on a loaded host the presented picture
lags the frame counter by a frame or two and shows the overview. The case's first screenshot is now at 4 s (frame
121-123, `CASES` in `regression-test/regress.py`, `baseline-linux` re-recorded for this case with the same snapshot
exe), and the report gives the game frame before and after every capture. Then: 10 of 10 first runs passed with
`PS2X_IOP_AOT=1`, 0.0% changed in every shot, other processes at 14-65% of the CPU.

### Batches on the EE thread when the EE only waits (`PS2X_IOP_INLINE_BATCH=1`, off by default)

During `PS2X_EE_IDLE`'s idle skip, `EeScheduler::skipIdleCycles` advances the EE clock 1024 cycles at a time, so the
EE posts a batch and joins it eight steps later, a few hundred nanoseconds on: it waits for every batch, spinning in
`waitBatchDone` (up to `PS2X_IOP_JOIN_SPIN_US`, 200 us, before sleeping on the flag; a batch takes 3-15 us). On the
PC that wait doubled with the idle skip (build/pc-runs/task4/ee-idle). With `PS2X_IOP_INLINE_BATCH=1`, when the EE
comes back for the next batch within `PS2X_IOP_INLINE_NS` (2000) of handing over the previous one, the batch runs on
the EE thread instead: the same batch (same cycles, effects deferred with `t_onIopWorker` set and drained at the
same join), so only the thread differs. The `[iop-thread]` stats line (`PS2X_IOP_THREAD_STATS=1`) gives the share
of batches run on the EE.

Checked for the switch of thread: the IOP library has one thread-local (`t_onIopWorker`) and no thread ids; its
locks (dbcman, mcserv) are taken and released within a call, none across a batch. The host calls a batch makes
pass through to code that is thread-safe and reaches no EE I/O register or syscall, so nothing runs
`ps2xEeFlushDeferredCycles` (which acts only on the EE thread) inside a batch. CRI's native mix
(`src/cri_audio/rna_native.cpp`, the SPU2's sound input since `setSoundInputSource`) takes `g_mutex` in its pull;
its EE functions hold that lock only around plain EE RAM accesses and never call into the IOP, so a batch run under
it cannot happen.

### The handover's cost and the threading modes (2026-11-05)

A batch is 2.4-4 us of IOP work (Linux), 30-36 thousand batches a second at full speed, 8-11% of a core. With
batches at fixed EE times the EE joins every batch before it posts the next; the worker sleeps 5 us after its last
batch (`PS2X_IOP_WORKER_SPIN_US`), so nearly every post has to wake it (6.7-18 thousand wakes a second), and the EE
waits for that wake in `waitBatchDone`: 13-37% of the EE's wall time on the Linux build host, 7-14% on the PC with
`PS2X_EE_IDLE=0` and 15-25% with it on (build/pc-runs/task4/ee-idle-ab). Knobs for an A/B, all off by default:
`PS2X_IOP_THREAD=0` (the IOP on the EE thread with no deferral, catching up at every call), `PS2X_IOP_INLINE_BATCH=2`
(the threaded mode's batches, run on the EE thread: the same emulation, no worker), `PS2X_IOP_BATCH_CYCLES=<n>`
(EE cycles per batch, default 8192), `PS2X_IOP_WORKER_SPIN_US`.

Linux, `linux-patchA-20261105-1404` (EE idle on), three scenes, two rounds each, host 9-49% idle
(`iop-profile/mode_table.py`, `state/mode-ab-20261105.txt`). GameThread CPU time per emulated second:

| Mode | GameThread / EE second | GameThread + IOPThread | EE join wait |
|---|---|---|---|
| threaded (default) | 0.32-0.65 | 0.48-0.89 | 13-37% |
| `PS2X_IOP_INLINE_BATCH=2` | 0.25-0.46 | the same | 0 |
| `PS2X_IOP_THREAD=0` | 0.25-0.52 | the same | - |
| `PS2X_IOP_BATCH_CYCLES=32768` | 0.24-0.51 | 0.33-0.60 | 11-22% |
| `PS2X_IOP_WORKER_SPIN_US=50` | 0.30-1.51 | 0.50-2.71 | 14-57% |

On this busy host the thread gains nothing: the handover costs more than the 3 us of overlap a batch allows, and a
spinning worker competes for the cores. The PC says otherwise for its bottleneck, the EE thread: batches run there
cost about twice as much as on the worker (8-15% of the EE thread for 51-57% of the batches with
`PS2X_IOP_INLINE_BATCH=1`), and garden-bridge, the CPU-bound scene, fell from 85.9 to 76.8% of full speed. So on the
PC the worker does run the IOP in parallel; what costs is the wake per batch. `PS2X_IOP_INLINE_BATCH=1` stays off.
Calls still catch the IOP up (RPCs and SIF DMA run `flushEeCycles`), so larger batches only coarsen the IOP's
effects between calls (32768 cycles, 111 us of EE time). The default is decided on the PC's numbers.

Risk checks on Linux (same snapshot, `iop-profile/state/mode-risk-20261105.txt`): the regression set against
`baseline-linux` passed 12 of 12 with `PS2X_IOP_THREAD=0`, `PS2X_IOP_INLINE_BATCH=2` and
`PS2X_IOP_BATCH_CYCLES=32768` (the last with battle-tutorial's 19 s shot passing on its second run, 35.3% against a
limit of 34.4%, that case's usual noise); the black-screen check (battle-2, 110 s, `TOA_CRI_AUDIO=cri`, AOT on) found
nothing cutting into CRI's mixer loop in any of the three (15,776-18,230 loops, 5,076-5,861 ADX server passes).

### Default batch: 32768 EE cycles (2026-11-06)

`PS2X_IOP_BATCH_CYCLES` now defaults to 32768 (`PS2X_IOP_BATCH_CYCLES=0` gives the former 8192). Thread mode, no worker
spin, `PS2X_IOP_INLINE_BATCH` off. PC (build/pc-runs/iop-mode/REPORT.md, "iop-native queue"): garden-bridge 91 to 98.5%
of full speed at 2.5 GHz, battle-2 and resume-2033 100%; also better with the process pinned to 2 and 4 logical CPUs
(`mode_ab.ps1 -Affinity 0x3 / 0xF`); 65536 lost in battle-2 on one core; worker wakes a second down 2-7x. Linux:
regression set 12 of 12 and the black-screen check clean with 32768 (above). Cost: IOP effects reach the EE between
calls in steps of up to 111 us of EE time instead of 28 us; RPCs and SIF DMA still catch the IOP up first. Not yet
checked: long audio runs and load times with the new default.

## Loading time (2026-11-06)

Measured with `loadtrace.py` (Linux headless, busy host: the EE ran at 15-30 frames/s).
- CD: no seek or read delay is modelled anywhere. Game data goes through the EE's `sceCdRead` stub
  (`readCdSectors`: a copy from the disc image); the IOP's `sceCdRead`/`sceCdSeek` complete at once; the VFS is not
  used for game data. A map change reads 3-6 MB (tens of ms of host copying).
- Memory card: SIO2 charged 1000 cycles a transfer and 150 a byte; a card check at boot is 59 transfers, about 35 ms of
  emulated time, and the 1.5 s it takes is mcman's own waits. The per-byte cost is now 0 (`PS2X_SIO2_CARD_CYCLES=150`
  restores it); the gain is under 0.3 s per save or load. The MCSERV HLE stays off: it keeps cards in host folders
  (`memcards/mc0`, `mc1`), not in `Mcd001.ps2`, so existing saves would vanish.
- A host profile of four seconds after each of three map warps (73 to 60 and back) shows no hot spot: the game thread
  waits 68-71% of the time, no function is above 4%, the IOP thread is idle. The map id changes 1.5 s after the warp
  every time: loading is frame-bound (a fixed number of game frames of fades, animation and streaming), so it takes as
  long as those frames take. 60 frames/s on the PC means about 0.5-0.8 s; only a higher frame rate shortens it.
- Boot to the first movie is about 15 s (logos counted in game frames); the movie starts at 15.5 s.

### Fast loading: field -> world map through mode 9 (2026-11-10)

`src/fast_load.cpp` (PS2X_FAST_LOAD=1) cuts the loop charge (4 cycles) and the CRI server's sleep while a map loads.
Its gate starts in the field's map load (0x217380) and the world map's set-up (0x2C8240). The main loop's mode 9
(field -> world map; `fieldworld.py` pokes it from garden-bridge) calls neither: gdb on
both and the native LZSS handler saw no call, and a watchpoint on the current map (0x5D7AE0) caught the store of 8000
in the field overlay at 0x69D404 (function 0x69D310, called by 0x65CCD0, which the main loop 0x118A00 calls).

Time line (`mapchange`: `trace.py --mode9`, `wmslots.py`; tree exe ced8b355, lib a907ca6c), in
vblanks because the Linux host does not keep the world map at 60 per second:
- poke -> map 8000: about 32. The field unloads, slot 2 loads its SE bank, about 8 CD reads.
- map 8000 -> the frame counter (0x5D65BC) running: 79-83 at the default loop charge 16, 46 at
  `PS2X_EE_LOOP_CYCLES=4`. The SE slots are already ready, CD reads are 1-3 per 100 ms and the native LZSS is not
  called. The host's game thread waits most of the time: EE work paced by the loop charge.

Change: the server's sleep hook (`fieldToWorld`, bound only when fast loading is on) starts the world map gate when
the current map changes from a field map (below 640) to 8000; it ends as the gate from the set-up does. With it, map
8000 -> frames running takes 27-28 vblanks against 78-79 off (3 runs each; total 1.1-1.3 s against 1.8-2.6 s). The
world map's SE bank is intact (MAP_FIELD00 BD 262/262, `iSE2` header, finding 022). A battle on the world map keeps
map 8000 throughout, and a saved game from the title goes through the set-up (from map 648), so neither starts it.

Not reached in a test: leaving a town on foot (no state at a town exit; engeve-entrance's exit is blocked by the
story) and the Albiore's landing. Other stores of the current map, which would start the gate the same way if they
store 8000 after a field map: 0x2B12C0, 0x2B1240, 0x2B1320, 0x2B1380 (no direct callers: called through pointers),
0x2B3420 and 0x2160B0 (copy the next map from system + 0x3C4; 0x2160B0 is called by 0x118A00 and 0x2B3450, which also
stores the map), 0x261A40 (called by 0x269730), 0x214A90 (called by 0x216BC0) and 0x215A30. If one of them stores
8000 while the world map is not loading, the gate ends 4 game frames later; frames that never run end it after 1200
vblanks. Map change from the world map back to a field (into a town) is not measured: a warp does not leave the world
map and mode 6 from it crashes, so it needs a state at a town's entrance (done: next section).

### Fast loading: world map -> town (2026-11-11)

Entering a town (on foot, or walking in after the Albiore lands) runs no world map code path the gate knew: the
world map's teardown stores 0xFFFFFF as the current map and sets mode 0x80098006 (system + 0x3AC: low half the
current mode 6, high half the previous 9), and mode 6's set-up loads the town through the field's map load
(0x217380). The gate there only started for a field -> field change, so the town loaded at the default loop charge.

Change (`mapLoad` in `src/fast_load.cpp`): also `begin(to, ~0u)` when the old map is 0xFFFFFF, the mode word holds 6
after 9 and the new map is a field map (below 640); it ends as a field map change does. Nothing else stores
0xFFFFFF with that mode pair: a world map battle is mode 8 after 9, a saved game from the title comes from map 648,
mode 9 itself goes to 8000.

Gate (Linux; `mapchange` `wtown_gate.sh`, states at the "Enter" prompt, made with pad input only;
vsyncs from the press to the map current, 3 runs, main off / new off / new on):

| Town (map) | State | Main off | New off | New on |
|---|---|---|---|---|
| Baticul (68) | worldmap-engeve | 145-146 | 146 | 125 |
| Desert Oasis (439) | worldmap-oasis | 139-142 | 138-141 | 119-120 |
| Engeve (60), Albiore landed, walked in | worldmap-albiore-engeve | 148-150 | 149-151 | 128-130 |
| Chesedonia (212), Albiore flown, landed, walked in | worldmap-albiore-chesedonia | 157-158 | 157-158 | 131-132 |

Mode 6 comes at 41-42 vsyncs in every arm (fade), so the load phase is about 20 % shorter (Baticul 105 -> 84,
Chesedonia ~116 -> ~90). SE banks after the load complete in all four (`se_bank_spu.py`; Baticul's SYS.SE2 "BD 0/81"
is the same in the main exe's run). Off is byte-identical to main (fingerprint, worldmap-engeve and battle-2); a world
map battle, the title, field -> field and mode 9 log no world map -> map start.

### Fast loading: battle -> world map (2026-11-11)

Battle transitions measured on Linux (`btrace.py`, 5 ms samples of the mode word, overlay id
and frame counter; vsyncs from the mode word's change until the game's frames run, +4 frames), main exe, off / on:

| Transition | Off | On (before this change) | Waits on |
|---|---|---|---|
| Field -> battle (6 -> 8) | 15-16 | 15-16 | CRI server ~0.5 s, ~8 CD reads |
| Battle -> field (8 -> 6) | 25-26 | 25-26 | 1-2 CD reads, no map reload |
| World map -> battle (9 -> 8) | 21 | 21 | short set-up |
| Battle -> world map (8 -> 9) | 111-122 | 115-125 | frames still ~2 s: EE set-up, ~35 CD reads |

Only the way back to the world map is load-bound. It runs neither the world map's set-up (0x2C8240) nor the field's
map load, and the current map is 8000 before, during and after the battle, so `fieldToWorld` does not see it either.
The game's own world map battles start in the world map loop's teardown (FIELD overlay 0x65AEF0, exit kind 2 at work +
0x84AC1); warp.py's battle poke from the world map stalls and is not that path.

Change (`battleToWorld` in `src/fast_load.cpp`, the server's sleep hook, once a vblank): with no load running, map
8000 current and the mode word holding 9 after 8, and 8 at the last sleep (the edge: the word stays 9 after 8 for the
rest of the visit), `begin(kWorldMap, frame counter)`; it ends as the other world map loads do (frames +4, or 1200
vblanks). While it runs, `guardBanks` restores the game's loop charge whenever a sound slot holds a bank to upload
(the return registers the world map's banks again, finding 020); the server's burst already waits for that.

Gate (Linux, real encounters walked from worldmap-albiore-engeve, 3 runs each, FL=1, vsyncs as above): main 111-122
(12 returns), new 51-55 (12 returns), about 1 s less per world map battle. With `=log` the gate starts once per return,
holds the charge for a bank at 13-14 server sleeps each time and ends after 52-56 vblanks; a field battle
(garden-bridge, 503:27) starts nothing.

### Boot: SkipIntro (2026-11-11)

`toa.ini` `[Game] SkipIntro=1` (`PS2X_SKIP_INTRO`, default 0) presses START on player 1's pad for 4 of every 16 fields
while the mode word (`*(0x5D7808)+0x3AC`) is 0000 (logos and the boot card check) and, when the card in slot 1 holds a
`BASLUS-21386_TOA_<n>` save (read natively: superblock, FAT, root directory), 8005 (the opening movie). Any other mode
ends it for good; the game takes the presses through its own skip path. Linux, save card: the movie is skipped 0.3 s
after it starts, boot -> world map 20.5-22.4 s against 26.3 s without; the logos segment stays 10.7-11.0 s (16.5 s
without presses), the rest being the boot card check. A formatted card without a save keeps the movie. Off is
byte-identical (fingerprint); the card is unchanged after every run (`load-time/skipintro_gates.sh`).
Card screens (2026-11-11): with FastLoad on, the boot card screen (sub_003B0DF0, state +0xA0, timer +0x230) and the Load list (sub_003884A0, +0x884 / +0x88C) start their states 1/3/4 and 1 at timer minimums 90/60/60 and 90 once the card check is done (0x61550C == 2), and SkipIntro ends the first logo's 180-field hold (sub_00117AB0 stage 0, no START there): boot -> world map 12.1-12.9 s with both, card command order and card bytes unchanged (`load-time/cardcheck/cardui_gates.sh`).
