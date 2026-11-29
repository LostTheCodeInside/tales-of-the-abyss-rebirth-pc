# 014: Namco's sound stack on the IOP, toward a native sound engine (Task 3)

What the game's sequenced music and sound effects run through on the IOP (SdmLib, PfmLib, CeiLib, Sony's CSL modules,
libsd, the SPU2), the data they play, what it costs, and the native engine that is to replace them.

## Status (2026-11-02 14:00, `sound-native` as Task 3)

- Decided by the coordinator: the whole sound stack leaves the IOP interpreter (A), through generated code (A2:
  `tools/iop_recomp.py`, the only IOP generator, also for Task 4's other IRX), with the state in the guest's own
  structures; stage 1 (the native SPU2 engine) may become the default after the Linux regression and a timing gain.
- **Stage 1 on by default since 15:1x:** `runtime/ps2xIOP/src/emulator/native/snd_engine.{h,cpp}`, bit-exact with
  `IopSpu2` (`PS2X_SND_NATIVE=0` goes back to `IopSpu2`'s mixer, `PS2X_SND_NATIVE_VERIFY=1` compares).
  - Offline (`ps2_iop_spu2_tests`): the SPU2 tests in all three modes, the host-input test, and the differential fuzz
    (24 seeds, 4,000 random register, DMA, ADMA and host-source steps each): equal output, reads, RAM and voices.
  - In the game (Linux, `snd_ab.py`, builds of 09:57 and 10:12): world map 5.76 M and 3.84 M frames, battle 3.84 M
    twice, field 3.84 M and 2.88 M: no difference in output, register reads (up to 320,418 a run) or state checks.
  - Host time per IOP second (median, Linux, quiet host): world map 96.7 -> 89.5 ms, battle 93.5 -> 89.0, field
    92.3 -> 88.8 (4-7%). Regression set with `PS2X_SND_NATIVE=1` against `baseline-linux`: 12 of 12 (13:3x).
- **Host PCM input** (`IopSpu2::setInputSource`, public `IopSubsystem::setSoundInputSource`): built for Task 2's
  native CRI audio, in every mode (below).
- **IOP AOT (A2) integrated, on by default since 2026-11-05 (`PS2X_IOP_AOT=0` turns it off; finding 009, "IOP
  thread"; `PS2X_IOP_AOT_VERIFY=<n>`; `PS2X_IOP_TRACE_PC` leaves only a module with a traced pc unbound)**: generator,
  runtime and emulator hooks (below); the sound modules give the same SPU2 writes (cycles included), RAM and
  instruction count as the interpreter in the tick test tool. In the game (Linux, 14:16 build,
  `PS2X_IOP_AOT_VERIFY=50`): world map 51,252,
  battle 31,254, field 31,266 runs verified against the interpreter, none differs (123 M, 54 M, 54 M instructions
  native in 100 s). Regression set with `PS2X_IOP_AOT=1 PS2X_SND_NATIVE=1`: 12 of 12. Host time per IOP second,
  runs interleaved on a loaded host (load 10-14): world map 82.9 and 83.6 ms off, 76.0 and 79.2 with AOT and the
  engine (about 7%); battle 82.3 and 80.6 against 81.8 and 78.4 (about 2%). The runs average 43 instructions (each
  call to an import, each SPU2 access goes back to `step()`), so the dispatch, not the code, now limits the gain.

## The stack

Module bases are those of the regression states (finding 009's table); offsets below are module-relative, as
`snddis.py` prints them.

```
EE game -- SIF command, CEI channel 2 --> SdmLib (21 commands) --> PfmLib (38 exports, thin wrappers)
        `- SIF command, CEI channel 1 --> CeiLib transfer service (sceSdVoiceTrans into SPU2 RAM, effect)
PfmLib --> Midi_Sequencer_Module (modmidi: SQ songs)
       --> SE_Sequence_Input_Module (modsein: sound effects)
       --> SPU2_Synthesizer_Module (modhsyn: HD/BD instruments) --> libsd --> SPU2 registers (IopSpu2)
CeiLib timer thread (240 Hz) --> PfmLib.6 --> the three CSL modules' ATick
CRI_ADX_Driver (separate: ADX streams) --> libsd sceSdBlockTrans (ADMA) --> SPU2 core input
```

| Module | Size | Exports | Imports (calls) |
|---|---|---|---|
| CeiLib (CEI.IRX) | 0x2ba0 | 21 | sifcmd 6, 7, 8, 10, 12, 28; sifman 8; thbase; thsemap; timrman 4, 20, 22, 23; libsd SetParam (7), SetCoreAttr, VoiceTrans, VoiceTransStatus (2), SetEffectAttr |
| SdmLib (SDM.IRX) | 0x1dc0 | 6 | CeiLib 6, 7, 9, 10, 12, 13, 14, 19, 20; PfmLib (31 exports); thsemap (22 waits) |
| PfmLib (PFM.IRX) | 0x3ae0 | 38 | modmidi 4, 5, 6, 14-17; modhsyn 4, 5, 6, 10, 13, 14, 18; modsein 4, 5, 6, 9, 11-16; thsemap (32 waits) |
| modhsyn 0x105 | 0xc4a0 | 30 | libsd (19 functions, each called once: through a table) |
| modmidi 0x202 | 0x3ed0 | 26 | stdio, sysclib |
| modsein 0x101 | 0x1e70 | 20 | none but intrman |
| libsd 0x303 | 0x5680 | 34 | |

libsd 0x303 has no `sceSdQuit`: ordinal 4 is `sceSdInit`, 5 `sceSdSetParam`, 6 `sceSdGetParam`, 7 `sceSdSetSwitch`
(checked by code: 5 stores a halfword at the register of `entry`, 7 stores two). CRI_ADX_Driver also calls libsd
(SetParam 11 times, VoiceTrans 5, BlockTrans 2); sdr_driver (the `sceSdRemote` RPC server 0x80000701) imports almost
all of libsd but this game's EE is not known to call it.

### CeiLib: SIF transport and the tick

- Channels: SIF user command ids 0-31, one 12-byte record and a 0x70-byte buffer each (0x2c2c, 0x2db0).
  `CeiLib.12(channel, handler)` registers a handler (`sceSifAddCmdHandler`), `CeiLib.10(channel, ?, buffer)` sends a
  command to the EE (`sceSifSendCmd`, `sceSifSendCmdIntr` when a completion callback is given; finding 008 gap 2),
  `CeiLib.6`/`.7` lock and unlock, `CeiLib.9` waits on a SIF register.
- Channel 1 is CeiLib's own service (0x1a6c: buffer 0x4080, handler 0x1bb4); channel 2 is SdmLib's.
- `CeiLib.13(period_us, priority, stack)` makes the tick: thread 0x23d4 (t53), a 32-bit hardware timer on the system
  clock (`AllocHardTimer(1, 32, 1)`, compare = `USec2SysClock(period)`, the handler 0x23a8 wakes the thread and returns
  the period as the next compare). `CeiLib.14(fn)` adds one of 8 callbacks the thread calls each tick.
- SdmLib starts it with a period of 4166 us (240 Hz) and adds `PfmLib.6` (the CSL ticks). The runtime's timrman
  restarts the counter at each compare, so the period is the returned value: 240 Hz of IOP time.
  Measured: the once-a-tick functions run 20,381 times in 85.0 s of IOP time (iop-profile, 09:25 world map run), 239.8 Hz.

### The tick chain

CeiLib's thread 0x23d4 sleeps until the timer handler wakes it, takes its semaphore (0xc150) and calls its 8 callback
slots (0xc160); SdmLib's callback 0x528 jumps to `PfmLib.6` (0x280), which runs, each under PfmLib's semaphores:
0x2900 (`modmidi.5`, the SQ sequencer's ATick, then 0x329c), 0xc8c (`modsein.5`, the SE input's ATick, then 0x16f8,
SE slot state) and 0x4b8 (`modhsyn.5`, the synthesizer's ATick, then 0x910/0x954: voice status through `modhsyn.10`
and `.13`). `modhsyn.5` (0x18a0) refreshes the voice mix masks of its reserved voices through libsd (`sceSdGetSwitch`
of VMIXL/VMIXR/VMIXEL/VMIXER, 0xa6ac), then 0x17b0 (the MIDI streams the sequencer and the SE input wrote), 0x3dec,
0x544c (per-voice update: the hottest function, 537 instructions a tick on the world map), 0x268 and 0x5750. It reads
each voice's envelope (`sceSdGetParam`, about 10 a tick) and ENDX (`sceSdGetSwitch`, 2) and writes through
`sceSdSetParam`/`SetSwitch`/`SetAddr`. One world-map tick: about 4,700-6,200 instructions; a tick with no note
change about 1,400 (battle, field).

### SdmLib: the command list

SdmLib.5 (thread t52): `PfmLib.4(3, 7, 4166)` (CSL set-up), `CeiLib.13(4166, 31, 0x400)`, `CeiLib.14(0x528)`, then a
loop of `DelayThread(4166)` and its jobs (0x83c commands, 0x187c, 0xd14, 0x13ec status).

- The EE sends SIF command 2 with a 16-byte descriptor after the 16-byte packet header; the handler (0x8f4) copies it to
  0x1e40. Descriptor: +4 sequence number, +8 IOP address of a command list, +12 number of commands.
- Each loop (0x83c) takes a copy (0x1e1c); when the sequence number is new it runs the list (0x94c): entries of 16
  bytes, `u16 command, u16 argument, 12 bytes of payload`, dispatched through a table of 22 handlers (0x1dc4, set by
  0x878), then acknowledges with `CeiLib.10(2, 0, 0x1e80)`: a status word and the descriptor's three words.
- Each loop also polls its 7 song slots (0x1f20, 20 bytes) and 16 SE slots (0x1ea0, 8 bytes) through PfmLib, under
  two semaphores (0xd14: most of SdmLib's cost), and sends a 16-byte status on CEI channel 3 (0x13ec, 0x1fc0): +0
  bit 3+n = song slot n playing, +4 two bits per SE slot, +8 four bits per stream slot (3), +12 a bit per stream slot.
- CeiLib channel 1 (0x1ccc): a 32 KB ring at 0x4080 (state at 0x405c) that the EE fills; CeiLib moves it into SPU2
  RAM in pieces of up to 16 KB (0x2008, 0xe2c, 0xf00, `sceSdVoiceTrans`), states 2 (start) and 3 (moving).
- Commands (handler, what it unpacks; p = payload bytes, w = payload words, a = argument & 0xff):

| Id | Handler | Calls |
|---|---|---|
| 1 | 0x538 | 0xac8(a, w0, w1, w2) |
| 2 | 0x558 | 0xc28(a) |
| 3 | 0x568 | 0xebc(p0, p5, p6.h, p2, (s8)p3, p1) |
| 4, 5 | 0x5b0, 0x5c0 | 0x1110(p0), 0x1184(p0) |
| 6, 7, 8 | 0x5d0, 0x5e4, 0x600 | 0x1080(p0, p8.h), 0x11f8(p0, p2, p8.h), 0x1260(p0, (s8)p3, p8.h) |
| 9 | 0x61c | 0xabc(p2) |
| 10, 11 | 0x62c, 0x640 | CeiLib.19(p3, p2), CeiLib.20(p3, p0) |
| 12, 13 | 0x654, 0x674 | 0x15e0(a, w0, w1, w2), 0x17e8(a, w2) |
| 14-17 | 0x68c-0x6c4 | 0x1a0c(p0), 0x1a8c(p0, w1), 0x1af8(p0, w1), 0x1b64(p0) |
| 18, 19 | 0x6d4, 0x6dc | 0x1738(a), 0x1be8(p0, p1, w1) |
| 20 | 0x6f8 | PfmLib.36(w0) |
| 21 | 0x530 | nothing |

## Data

Sony's CSL formats (chunk tags little-endian, read backwards: `IECSsreV` = "SCEIVers"):

- Sequenced music: `TO7BGM.CVM` `TOA_SFXBGM_MD00`-`MD02` `.HD` (header: Vers, Head, Vagi, Smpl, Sset, Prog),
  `.BD` (PS-ADPCM bodies), `.SQ` (Vers, Sequ, Midi: Sony's compressed MIDI); `MD03`, `MD05`, `MD06` are SQ only.
- Sound effects: 158 `.SE2` files in `TO7SE.CVM` (`BTL.SE2` 555 KB, most 224 bytes): Namco's `iSE2` header, an `iTSP`
  block, an HD whose last chunk is `Setb` (SE timbres), and the BD. Also `NTS_SEDATATABLE.SDT` (`isdt`), `SKIT.SB7`
  and 538 `.SKT` skit packages.
- The ADX music and voices (`TO7BGM.CVM` `*.ADX`) go through CRI (finding 009, Task 2), not this stack.

## Cost

iop-profile, the regression states (finding 009's 22:40 profile):

| Scene | SPU2_Synthesizer | SdmLib | CeiLib | PfmLib | modmidi | libsd | Sum |
|---|---|---|---|---|---|---|---|
| World map (`resume-2033`) | 22.6% | 13.6% | 8.2% | 7.2% | 3.1% | 2.5% | 57% of IOP instructions |
| Battle (`battle-2`) | 3.0% | 8.1% | 5.0% | 3.7% | | | about 20% |

Hottest (world map, iop-profile run of 09:25, 85 s): modhsyn 0x544c (4.7%, 537 instructions a call, once a tick) and 0x4ca4 (4.4%, 73, 7 a tick),
SdmLib 0x12c8 (3.7%, 27, the lock pair), SdmLib 0xd14 (3.0%, 344, once a loop). On the host the SPU2 itself
(`runVoice`, `stepAddress`, `reverbFrame`, `mixCore`) was about 16% of the IOP thread's work (finding 009).

## Native engine (stage 1)

`SndEngine` keeps the SPU2's state with `IopSpu2`'s fields (registers, 2 MB RAM, voices, decoders, interpolation
histories) and renders a block between two register accesses: each voice for the whole block (envelope, pitch
counter, ADPCM blocks, interpolation), then the mix sample by sample (voice masks and volumes, MMIX, ADMA and external
input, reverb, master volume). The arithmetic is `IopSpu2`'s, step for step.

- A block renders a voice ahead of the reverb unit's writes, so when an active voice could read the reverb work area
  during the block (its next or loop address within the area, by the distance its pitch covers) that block is
  rendered sample by sample in `IopSpu2`'s order (core 0 voices, core 0 reverb, core 1 voices, core 1 reverb). Only
  the fuzz makes such blocks.
- `IopSpu2` modes (`setEngineMode`, or the environment at construction): Off (default, unchanged); Native (the engine
  holds the state, `IopSpu2` passes registers and DMA through and keeps the audio buffer, sink and dump); Verify (both
  run; every output sample and register read compared, the whole state once a second of SPU2 time and after a
  difference; the first 20 differences are logged as `[snd-native] verify mismatch`, then the engine is resynchronised
  from `IopSpu2`; a summary line every 20 s of SPU2 time; `IopSpu2`'s output is kept).
- Save states hold `IopSpu2`'s fields in every mode (Native copies the engine's state out before saving and in after
  loading), so states move between modes.
- The same environment switches apply (`PS2X_AUDIO_OFF`, `PS2X_SPU2_REVERB`, `PS2X_ADMA_COPY`, `PS2X_ADMA_HOLD`);
  `PS2X_AUDIO_DUMP` too (the output buffer stays `IopSpu2`'s). The diagnostics `PS2X_SPU2_LOG` and `PS2X_ADMA_DUMP`
  only come from `IopSpu2`'s own mixer (off or verify mode).

## Host PCM input (for the native CRI audio)

`IopSpu2::setInputSource(core, SndPcmSource)`, reachable as `IopSubsystem::setSoundInputSource`: a source of 48 kHz
stereo s16 frames takes the place of the core's ADMA stream while set. The core pulls 256 frames when its block is
used up (`SndPcmInput`), on the thread that runs the IOP, in IOP time; the frames enter the mix where ADMA does (BVOL,
MMIX dry and wet bits, reverb), an underrun holds the last frame, an empty function goes back to ADMA. Off and
verify mode pull in `IopSpu2`; native mode in the engine; in verify mode the engine replays each pull of `IopSpu2`
(its frames and size, an underrun's 0 included), so the comparison stays exact. Not part of a save state.

## IOP AOT: the modules' code generated (A2)

`irxgen.py` translates an IRX's text into C++ with the interpreter's semantics instruction for instruction (load delay:
registers read before a pending load commits and the instruction's own write wins; branch delay slots; overflow and
address-error exceptions; HI16/LO16 and R_MIPS_26 relocations applied to the module's load base at run time, so the
code binds wherever the module is loaded). Every instruction is enterable (a switch per function) and control
returns to the dispatcher (`snd_gen_rt.h`, `GenRunner`) at calls, returns, register jumps, exceptions and when the
instruction budget ends; import stubs are not generated, the interpreter runs them. The seven modules give 170,000
lines (modhsyn 67,700).

Checked with `csl.py --native` (the tick in the interpreter against the generated code, same save state): 960 ticks
from `resume-2033` (5.97 M instructions, 99.6% in generated code), `battle-2` and `resume-1704` (1.32 M each): the
same SPU2 write stream, RAM hash and instruction count. With the runtime's version (hardware accesses checked, the
clock as the emulator counts it, kept in a local of each generated function and synced at hardware accesses) 480
ticks of `resume-2033` give the same 586 SPU2 writes at the same cycles: 1.5 ns an instruction against the test tool
interpreter's 4.8 (3.2x); `battle-2` 1.3 against 4.8 (3.8x).

libsd is generated too. Since ABI 3 (16:2x) the generated code leaves every instruction that would access hardware
to the interpreter, so libsd's SPU2 register accesses reach `IopSpu2` (or the native engine) exactly as before and
the generated stack drives the stage 1 engine without a separate libsd hook; about 12 such instructions a tick on
the world map, interpreted (98.7% of the tick's instructions stay native).

Parts:

- `tools/iop_recomp.py <modules> --out DIR`: per module `iop_<name>.cpp` (functions, relocation table, image hash)
  and `iop_modules.cpp` (registers them at start-up). Each file asserts `PS2X_IOP_AOT_ABI` (iop_aot.h), so code
  generated for an older runtime fails to compile with "run tools/iop_recomp.py" (13:56-14:10 the stale files broke
  the build). Without `generated/iop` the game still links (no module registered, nothing binds). `tools/generate.sh` writes the sound modules to `generated/iop`
  through `build/recomp-out/iop`; `src/CMakeLists.txt` builds them as the object library `toa_iop_aot`.
- `runtime/ps2xIOP/src/emulator/native/iop_aot.{h,cpp}`: the module registry, the binding check, the dispatcher
  (`aot::Runner`), the generated code's helpers and macros.
- `iop_emulator.cpp` (the dispatch is Task 4's from 14:15, by the coordinator's division; it was written here and
  reviewed by Task 4): `bindAot` (with the native routines, after every module load or unload and every state load),
  the hook in `step()` (after the 009 routines; not while `PS2X_IOP_PROFILE`, `PS2X_IOP_PC_HIST` or
  `PS2X_IOP_TRACE_PC` need every instruction), `runAot` (budget, verify), `reportAot`.

How the conditions of finding 015's design (C) are met:

- **No guest frame on the host stack across imports, syscalls and thread switches.** A generated function returns
  to the dispatcher at every call (jal, jalr), return and register jump, and the dispatcher returns to `step()` when
  the pc reaches anything not generated: an import stub (the emulator dispatches it as for the interpreter, thread
  switches included), a thread or call sentinel, another module. syscall and break stop the run before them and the
  interpreter runs them. Calls between generated functions also go through the dispatcher, never a host
  call, so a thread can block anywhere the interpreter's could and resume at its saved pc.
- **Safe preemption and interrupt delivery.** The interpreter checks interrupts before each instruction and services
  DMA completions and guest callbacks after each one; their state changes only at hardware accesses, COP0 writes and
  the cycle a DMA completes. So a run stops before any instruction that would access hardware (anything outside
  RAM), write COP0, run rfe, syscall or break, or raise an exception (overflow, misalignment), in the interpreter's
  state (also in a delay slot: pc at the delay slot, the branch pending), and the interpreter runs that instruction
  with all its side effects (ABI 3; ABI 2 did the access itself with the clock adjusted, which the verify mode could
  not repeat). A run also ends at the next DMA completion's cycle and at the end of `runCpu`'s slice, and does not
  start while guest callbacks are pending. Each run is therefore the instructions the interpreter would have run with no check
  firing in between: threads, slices and interrupts land on the same instruction. When the budget ends on a branch,
  the run leaves before the delay slot in the interpreter's state (pc at the delay slot, `branchPending` and
  `branchTarget` for a taken branch), as `runCpu` stops there; the same when the delay slot is not in the function.
  `csl.py --budgetcheck` gives every run a random budget of 1-24 and compares it with the interpreter stepping as
  many instructions: 144,798 runs on the three states (ABI 3), 19,131 of them stopping before a delay slot, no
  difference.
- **Base independence.** The R_MIPS_26 and HI16/LO16 fields are computed at run time from the base the module is
  bound at (`hi16(base + AHL)`, `lo16(...)`, `pcBase + target`); branch targets are relative.
- **Binding per image hash.** A module binds at a loaded module's base when the FNV-1a of its text with every
  relocated field cleared equals the generated value and every relocated field holds what the loader writes for that
  base (`aot::matches`); another game version, another build of the IRX or an image not loaded where it is checked
  leaves the interpreter.
- **Verify.** `PS2X_IOP_AOT_VERIFY=<n>`: every n-th run, the generated code from a snapshot, then the interpreter
  for as many instructions from the same snapshot: all registers, hi/lo, pc, branch and load state, COP0 and the 2 MB
  of RAM compared, the interpreter's result kept, the first 10 differences logged (`[IOP] AOT verify MISMATCH`), a
  line every 20 s of IOP time. Since ABI 3 every run is RAM and registers only, so every sampled run is checked.

## Host audio queue (the PC's stutter)

`PS2AudioBackend` (`runtime/ps2xRuntime/src/lib/ps2_audio.cpp`, the queue logic in `ps2_audio_queue.h`): the SPU2's
PCM, made in IOP time, goes into a ring that the sound card's callback (512 frames) reads in real time, with a rate
control of up to 0.5% and, below full speed, a WSOLA time-stretch. The PC (build/pc-runs/audio-perf/REPORT.md) ran at
95-100% with dips of 2-8% for a second or two: the stretch only started below 0.97 (smoothed over 0.5 s windows) and
the 85 ms queue ran dry in between (5-19 underruns a run). `audio_sim.cpp` simulates the queue (speed 0.97-1.0, with
and without dips, bursts of 512-frame buffers every 2-16 ms, four seeds of 120 s):

| Configuration | Underruns at 1.0 / 0.995 / 0.99 / 0.98 / 0.97 without dips | with dips | Stretch at a steady 1.0 |
|---|---|---|---|
| before: target 85 ms, prime 43 ms, stretch below 0.97 | 0 / 43 / 147 / 291 / 16 | 54 / 77 / 93 / 14 / 15 | never |
| target 150 ms only | 0 / 25 / 120 / 291 / 16 | 19 / 19 / 35 / 13 / 14 | never |
| target 150 ms, prime 100 ms, stretch below half the target too (now) | 0 / 0 / 0 / 0 / 0 | 0 / 0 / 0 / 0 / 0 | never |

The prime above the 55 ms the stretch holds when it starts matters: with the old 43 ms prime the level trigger itself
caused an underrun at start-up. At a steady full speed the path is the same as before (no stretch, the same rate
control); the samples are not bit-identical (the resampler's phase follows the queue level) and the sound comes about
65 ms later.

PC, battle-2 (build/pc-runs/audio-queue/REPORT.md, toa.exe 16:16): 0 underruns, queue 117-159 ms, no stretch; the EE
stayed at 100%, so no dip was tested there. Linux, the same state with the game's CPU limited
(`audio_dip.py`: `CPUQuota` on its systemd scope, 30 s phases; `PS2X_AUDIO_NULL_SINK=1`,
since the build host has no sound device and miniaudio opens none, so a thread pulls 512 frames every 10.67 ms of real
time). The host was shared with another session's game, so even the free phases ran below full speed:

| Run 2026-11-05 12:22 | EE % (10 s) | produced / 48000 | underruns | missing frames |
|---|---|---|---|---|
| free, 40-55 s | 84, 91 | 0.76-0.88 | 0 | 0 |
| CPU limited, 55-85 s | 78, 68, 67 | 0.66-0.81 | 0 | 0 |
| free, 85-105 s | 73, 82 | 0.68-0.86 | 0 | 0 |
| CPU limited harder, 105-135 s | 64, 46, 50 | 0.34-0.55 | 18 | 135051 (2.8 s) |

The stretch ran from the start (the queue level trigger) and switched off at 151 s, when the speed came back to 1.00:
it covered speeds down to about 0.65 without a gap (its tempo floor is 0.5), far below the PC's dips of 2-8%. Below that,
and when the host stalls the game for longer than the queue holds (a run at 12:42 on a busier host: free phases at
0.44-0.72 in bursts, the queue swinging 20-300 ms within 2 s, underruns in most windows), it cannot help.

### Latency knob and the adaptive queue (2026-11-12)

The host queue is most of the delay between a sound call and the speaker. An SE takes about 20-35 ms from the pad press to the SPU2's output
(the game reacts in 1-2 fields, the IOP handles the command in the same batch, key-on follows within one SdmLib tick, the 512-frame flush adds
10-20 ms); the queue ahead of it is 180-290 ms at the default (target 150 ms, prime grown by every underrun up to 250 ms, never lowered).
`[Audio] Latency=<ms>` (40..300, default off) fixes the target at that value, the prime 30 ms below it, and drains an excess with the stretch.
SE call to speaker, Linux, queue included: menu cursor 309 ms (off) / 167 (120) / 132 (80) / 74 (60); battle 319 / 213 / 137 / 108.
Safety: 120 is the lowest value proven clean (0 underruns in the PC steps of packet-selat-1111); 80 and 60 underrun in the loaded scenes.

Adaptive queue tried (`PS2X_AUDIO_LATENCY_MS=auto[:MIN:MAX]`, snapshot only, **not adopted**): starts at MIN (80), rises at once by 40 ms on an
underrun and 20 ms on a near-empty queue, falls 10 ms every 3 s after a calm stretch, drain stretch at most every 3 s, up to MAX (160).
- Simulation on the PC frame times (fps-matrix-1305): on 8 healthy traces auto's mean queue is 113 ms against 119 for fixed 120, with 16 underruns
  against 17; it reaches about 85 ms in 3 of the 8 and sits at 120-150 in the others. With load stalls it sits near 150-170 like a fixed 150.
- Linux, same host load, 16 runs (safety, movie, menu, battle; fixed 120 against auto): auto goes to 160 ms within seconds in every scene but the movie,
  underruns and silence within the run-to-run noise of 120, no stretch storm. No latency gain: the PC lever stays the fixed value.
- Battle voice: first data to play is 2394-2403 frames (50 ms) in every run and arm. It is the CRI driver's own start buffer on the EE side (it plays once
  1920 samples are buffered), not a host stage. Play to the first non-zero mix pass is 2-15 ms (one pass is 256 frames, 5.3 ms); the first sample is inside the
  first pass in 181 of 181 starts. Shortening the 50 ms would be a game-side patch (EE timing), not a host knob.

## Resident bank (the world-map whine, 2026-11-05)

On the PC (toa 12:42) the world map played "a long ngiiing" instead of its music, and dialogue blips and the inn's
sleep jingle sounded broken, with the native SPU2 engine on or off and with CRI's own path too
(build/pc-runs/task4/ee-idle-ab/, build/pc-runs/audio-tone/).

- The sound: pure tones of 5.3 to 7.1 kHz with their harmonics, changing every few seconds (a melody played on
  one-block loops of non-sample data). `audio_check.py` finds them in every Linux capture of `resume-2033` (native,
  `PS2X_SND_NATIVE=0`, `TOA_CRI_AUDIO=cri`, both off, AOT on or off), in an 11-02 00:38 dump made before the native
  engine, the AOT code and the host queue changes, and in the test tool alone (`CSL_RENDER=1 csl.py`: the state's IOP
  sound modules and SPU2, no EE, no CRI, no host queue).
- The cause is the state's SPU2 RAM. The sequencer's voices start at the samples of `TOA_SFXBGM_MD00` (all 11 start
  addresses match its Vagi table with the bank at halfword 0x2820). The game loads MD00.BD there at boot and keeps it:
  every clean state holds all 103 probes of it at 0x2820. In `resume-1747`, `resume-1830-unlocked` and `resume-2033`
  most of the lower 1 MB of SPU2 RAM (0x00000-0xD2A60, 0xD4DEB-0xF861C, 0xFC410-0xFFFFF differ from a clean state) holds data of TO7FIELD.CVM instead (texture-like words, the text
  "@Map #2K19"; found on the disc at sectors 1959600 and 1694641, inside TO7FIELD.CVM), the same bytes as an EE RAM
  buffer near 0x8DC000. 6-57% of its 16-byte blocks parse as PS-ADPCM, against 100% elsewhere.
- When: between the user's states of 2026-11-01 17:37 (`resume-1737`, map 66: MD00 intact) and 17:47 (`resume-1747`,
  Engeve: gone), with that day's build; every later state carries it. The regression set's other 9 states are clean
  (`bank_check.py --regress`). Loading `resume-1737` with the 2026-11-05 build and changing to Engeve (map 60) keeps
  the bank intact, so what overwrote it then (an event, a skit, a movie?) is not reproduced yet.
- So the PC's whine, dialogue noise and broken jingle from `resume-1747`/`resume-2033` are the poisoned states, not a
  regression of the native engine, the CRI mix, the AOT code or the host queue. Listening tests of those places need a
  clean state (`resume-1737` or earlier, or a memory-card save). `PS2X_SPU2_XFER_LOG=1` logs every DMA into SPU2 RAM
  (halfword range, size, IOP pc/ra, first 8 bytes) to catch the transfer if it happens again.

Repair (2026-11-06): the lower 1 MB of SPU2 RAM is byte-identical in all 10 clean regression states, so
`sound-native/fix_state.py` copies it from `resume-1737` into the three poisoned states (the scene banks in the upper
1 MB stay as they were). `bank_check.py` then finds MD00 103/103 in each; the 12 regression cases pass with the repaired
states (images as before) and `audio_check.py` of `resume-2033` finds no steady tone (longest 0.3 s) and no clicks. The
originals are `build/states/*.state.poisoned`. A missing MD00 is now a FAIL in `regress.py`. Three more states lack the
bank altogether (`stuck-save`, `resume-1830-stuck`, `menu-system-engeve`: no MD0x probe at all, taken before it was
loaded), as does `stuck-deci2`; none is a regression case and none was touched.

Upper end, SYS.SE2 (2026-11-11): the same event also filled byte 0x1bbb40-0x1fffff with TO7FIELD.CVM data (ISO
sectors 1959454-1959558, next to the ones above), right over the resident system bank SYS.SE2's BD (slot 0, 81 blocks;
the menu and system SE). The 11-06 repair copied the lower 1 MB only, so all 14 states descended from that session
(the three above, `menu-system-engeve`, `resume-1830-stuck`, `stuck-save`, `stuck-deci2`, `fight-231`, `fight-728`,
`heavy-59/60-*`, `engeve-entrance`, `engeve-heavy`, `worldmap-engeve`) still showed SYS.SE2 `BD 0/81 WRONG`, with
byte-identical data there. The other 39 states hold SYS.SE2's BD byte for byte. No current build writes there: with
main 01a3b2f0, garden-bridge -> Engeve 59 and resume-1737 -> Engeve 60 keep SYS 81/81 for 133-137 s with no SPU2 DMA
above halfword 0xDDDA0 (`sys_se_trace.py`). Repair: `fix_state.py --sys` copies SYS.SE2's BD from a clean state and
zeroes the reverb-only rest (0x1d0000 up); all 14 swapped into `build/states` on 2026-11-11 (originals kept as `*.state.sys-poisoned`; PC bundle staged separately).

## Stereo lanes (the garden clicks, 2026-11-06)

`garden-bridge` clicked on the PC at EE 100% with turbo too (every run logs "6 playing voice channels short of a pass").
Linux captures of the state: 114 clicks (spu2.wav) / 73 (out.wav) and 6 short channels per minute; battle-2 and
resume-2033 have none.

- The clicks fall on a grid of 8192 samples (±8) at 48 kHz, the size of an ADXT ring SJ (0x4000 bytes), and the
  right channel repeats the same 18 samples there: 0x401c bytes into ring 1, past its end, in the 0xC0 "extra" bytes
  PutChunk keeps equal to the ring's start. In ring 1 they hold stale data (24 of 96 halfwords equal), in ring 0 and in
  every clean state they are equal (96 of 96).
- The state's voice 0 has its two lanes out of step: lane 1 written 0x90 bytes (or 0x1C behind) and read 0xBC0 bytes ahead
  of lane 0, holding 0x2C bytes while lane 0 holds 0x33DC. The native take() moves both lanes by the smaller of the two,
  so the skew never heals and the mixer finds lane 1 short.
- `sound-native/rna_sync.py --sync` copies lane 0's positions and counters onto lane 1: the capture of the repaired
  `garden-bridge` has 0 clicks (spu2 and out) and 0 short channels. 12 states had it (garden-bridge, garden-pere,
  garden-pere2, manor-garden, mansion-hall, entrance-hall, entrance-hall-right, menu-cursor-system, minigame-arcade,
  minigame-poker, resume-1713, stuck-deci2); repaired in `build/states/` (originals `*.state.desync`), `regress.py` fails
  a state with desynchronised lanes.
- Where it comes from: the states are from the 2026-11-01 session, made before the native CRI path became the default.
  The driver path (`TOA_CRI_AUDIO=cri`) leaves the lanes skewed by itself: from the repaired state, 4 of 4 save/load
  rounds of CRI's own path give the same pattern (lane 1 behind, data 0x2800 against 0x33DC). The native path keeps
  them in step: 6 save/load rounds at different points, and 3 warps to map 60, from the repaired state, all in sync
  (`desync_origin.py`). So a save made with the build of today is clean; an old save loaded into the native path keeps its
  skew. Not done (the binaries are frozen): `nativeExecServer`'s first look at a voice (a new voice or a loaded state)
  could realign lane 1 to lane 0 as `rna_sync.py` does, which would also cure the user's own old saves.

## Dialogue voices: static from PHMADH (2026-11-06)

The voiced dialogue of the field (AHX, mono 48 kHz, SCE_xx / CHT / SYS AFS in TO7EV.CVM) played "like a TV with no
signal" on the PC with every variant (default, `PS2X_SND_NATIVE=0`, `TOA_CRI_AUDIO=cri`), also in free play without a state
load. State `dialogue-pc-20261106.state` (map 424) shows it on the Linux host too.

- Not the mixers and not the disc: the voice (PS2RNA slot 1) is created and plays; its stream buffer in EE RAM equals the
  disc file for 16 KB (header 80 00 00 20 11 ... 48000 Hz, then MPEG layer II frames); the PCM in its ring (ADXT's
  output SJ) was white noise: rms 27,500 of 32,768, spectral flatness 0.55, 15% of the energy below 4 kHz. The
  PC's spu2.wav spectrograms show broadband blocks exactly where the voice plays.
- The decoder is the EE's AHX library (`AHX/PS2EE Ver.1.44`, about 0x1EC000-0x1F4000, `ADXT_AttachAHX` sets its
  callbacks; attached in every state). Its synthesis (`sub_001F0370`) is the only code in the game that uses PHMADH (12
  times, as `lq / lq / phmadh / paddw`).
- The recompiler's `translatePHMADH` was wrong: it multiplied halfwords with `_mm_mullo_epi16` (16-bit results), took
  the wrong halfwords with 32-bit shuffles and added everything into one 64-bit scalar. PHMADH gives four separate words,
  each the sum of two signed 16x16 products (LO[31:0], HI[31:0], LO[95:64], HI[95:64]; no accumulation), and rd is
  {LO[31:0], HI[31:0], LO[95:64], HI[95:64]}. Now `_mm_madd_epi16` plus `lo`, `hi`, `lo1`, `hi1` and rd.
- After regenerating (`sub_001F0370` has 12 `madd_epi16` and no `mullo_epi16`): the same state's v1 ring is rms 9,158 and
  124, flatness 0.001-0.010, 94-98% of the energy below 4 kHz; the spectrogram of spu2.wav shows harmonics with
  moving formants (speech) where the voice plays. Not judged by ear.
- The same file has PMADDH, PMSUBH, PHMSBH and PMULTH translations with the same kind of error (sums into one scalar). The
  game uses none of them (0 uses in generated/ and the four overlays); left as they are.

## Decision

Sent to the coordinator 2026-11-02 09:5x:

- (A) Cut at the protocol (SIF channels 1 and 2): CeiLib, SdmLib, PfmLib, the CSL modules, libsd and the SPU2 native;
  the IOP runs no sound code (CRI aside). State kept in the guest's own structures in IOP RAM (the functions
  transcribed), so save states stay compatible and a verify mode compares registers and RAM per call as finding 009's
  routines do. Largest (about 20,000 MIPS instructions). Stages: (1) the engine, (2) the tick chain, (3) the command
  handlers and CeiLib's service.
- (B) Cut at libsd / the SPU2 registers: the engine behind libsd; everything above stays interpreted (57% of the world
  map's IOP instructions remain).
- (C) Hybrid at the CSL API (PfmLib's 24 call sites): CeiLib, SdmLib and PfmLib interpreted (about 29% in the world
  map), the CSL modules, libsd and the SPU2 native.
- (A2), sent 10:2x and recommended: the modules' code generated (above) instead of transcribed by hand, exact by
  construction and checked by the test tool and the in-game verify; then, if wanted, the hot protocol parts (SdmLib's
  slot polling, the lock pairs) replaced by lighter native handlers. Finding 015's (C) for the other modules would
  reuse the generator.
- Decided: (A2), the generated code (IOP AOT, default ON). The native SdmLib handlers that were to follow were
  cancelled on 2026-11-05: with the AOT code SdmLib's whole loop is about 850 instructions and 12 semaphore imports a
  tick (the slot polling, 0xd14, 348 instructions and 4 imports; test tool on the world map state), about 1 ms per IOP
  second, some 1% of the IOP's host time (about 77 ms per IOP second on the world map). The 8-14% above date from
  when the modules were interpreted. A 1% gain did not pay for the state logic, a per-tick verify mode and its risk.
- Task 2 interface (proposed): the engine owns the final mix; Task 2's CRI PCM (48 kHz stereo s16, pulled per block)
  enters where the ADMA input does (BVOL, MMIX dry and wet, so reverb stays as now); one host output.

## HD audio (2026-11-11, default on)

Two knobs, both on by default since the merge (the user's pick C on the PC, after A off / B sinc16 / C sinc16 + ADX
sinc on fight-503 and engeve):

- `[Audio] Interp` / `PS2X_SPU2_INTERP`: how a SPU2 voice reads its ADPCM samples. `sinc16` (default): a 16-tap
  Kaiser-windowed sinc over a wider history (`SndWideHistory`), cutoff lowered for pitches above 0x1000; the wide
  sample goes through envelope and volume and saturates at the voice-sum mix as the hardware does. `gauss`: the
  SPU2's 4-tap table, bit-exact with the model before. Also `hermite`, `sinc8`. Unknown values play sinc16 and are
  named in the `[spu2] interp` line (logged once when the variable is set).
- `[Audio] AdxResample` / `PS2X_ADX_RESAMPLE`: CRI voices below 48 kHz (24 kHz voices, most of the dialogue).
  `sinc` (default): `src/cri_audio/adx_hd_upsampler.h`, a 32-tap Kaiser sinc with the driver's own timing (which
  output sample reads which input), mixed wide and saturated where the driver saturates (`mixWide`). `off` (or
  `linear`): the driver's converter, unchanged.
- `PS2X_SPU2_SHADOW=<mode>` (debug only, allocates nothing unless set): renders a second mode beside the played one
  and dumps it, for offline A/B.

Figures (offline pilot, gauss -> sinc16): passband droop at 0.4 fs -8.6 -> -1.1 dB, worst image -20.8 -> -65.1 dB,
alias -2.8 -> -28.5 dB; host cost about 2.2 % of one core for 48 voices against 0.85 % (Linux build host), ADX sinc
0.1-0.2 % per voice; in the game the audio functions stay at 0.4-1.4 % of one core in every arm (audio_cost.py,
host not quiet). Save states are unchanged (the sinc history is seeded from the 4-sample history on load).

Merge checks (main 62f1a15a + the patch): with `gauss` + `off`, interp_golden's 24 seeds equal the pre-merge build's
hashes, iop_spu2_tests pass, shadow_check 12/12, adx_hd_fuzz 0 differences (2000 cases); the in-game gates are in
the CHANGELOG entry.

## Tools

`sound-native/`: `snddis.py` (the sound modules disassembled with SDK names for kernel and libsd
imports, cross-module exports resolved, functions with their calls and strings), `cvmget.py` (files out of a CVM into
`state/disc/`, never published), `build_tests.sh` (the SPU2 tests with g++, `SND_BENCH=1` the benchmark),
`snd_ab.py` (in-game verify and host time), `irxgen.py` + `snd_gen_rt.{h,cpp}` (option A2's generator and its
runtime), `csl.py` + a C++ tick test (the CSL tick, `PfmLib.6`, run in the
interpreter on a save state's IOP RAM and SPU2: per tick the instructions and the SPU2 register writes; imports of
game modules resolved through their export tables as the runtime does, kernel imports return at once). From
`resume-2033.state`: 4,700 instructions a tick, 258 SPU2 writes in 240 ticks (notes every 60 ticks), libsd
`sceSdGetParam` 10 times a tick (envelopes) and `sceSdGetSwitch` twice (ENDX).
