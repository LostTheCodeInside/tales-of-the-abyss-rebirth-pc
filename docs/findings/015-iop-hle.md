# 015: The rest of the IOP, toward native code (Task 4)

The IOP modules the interpreter still runs after the CRI mixer went native (finding 009), outside CRI_ADX (Task 2)
and Sony's sound modules with SdmLib (Task 3): what they cost, how they talk to the EE and to each other, and where
to cut them out of the interpreter.

## Status (2026-11-02, `skit-hle` as Task 4)

Decided (the coordinator, 2026-11-02): (A) for the pad group, done and on by default ("Pad HLE" below); CeiLib and PfmLib go to
Task 3 with the rest of Namco's sound stack ("Hand-over to Task 3"); generated native code for the IRX (C) uses
Task 3's generator (A2), which Task 4 wires into the 009 dispatch and verify layer and then applies to the other IRX
("Design (C)").

## What the interpreter still runs

`PS2X_IOP_PROFILE` on the Linux toa (`iop_profile.sh`, 100 s runs from the regression
states; the shares are those of the 22:40 build's profile in finding 009, to the tenth of a percent). The CRI mixer
loops run native (31.4% of all instructions in battle), counted in CRI_ADX_Driver.

| Group | Modules | Battle | World map | Threads (battle share) | Interface |
|---|---|---|---|---|---|
| Pad | padman, multitap_manager, sio2man | 11.6% | 20.1% | padman 6 (t19 3.1, t20 2.5, t22 2.0, t29/35/41 2.5), mtapman t4 1.5 | RPC 0x80000100/0x80000101 (padman), 0x80000900 (mtapman); pad frames sent to EE RAM by SIF DMA every vblank |
| CEI, PFM | CeiLib, PfmLib | 8.7% | 15.4% | CeiLib t53 8.0 (world map 35.4), t48 1.8, t49 1.7 | CeiLib: own SIF commands (sifcmd 6, 7, 8, 10, 11, 12, 28), no RPC; PfmLib: none (a library) |
| File I/O, CVM | none | 0 | 0 | | fileio 0x80000001 and libcdvd are replaced EE functions (finding 008): the IOP is not involved |
| Memory card | mcman, mcserv | ~0 | ~0 | | RPC 0x80000400, only while the game reads or writes the card |

The profile is flat: 80% of the pad group's instructions are spread over 21 functions (world map 24), of CEI and
PFM's over 14 (17); the largest single function is PfmLib 0x152354 (1.3%, 2.2% in the world map: 25 instructions,
2,400 calls a second).

CEI and PFM are the middle of Namco's sound stack, not separate services:

- SdmLib (Task 3) calls 9 CeiLib and 31 PfmLib exports; PfmLib calls Sony's Midi_Sequencer (7), SPU2_Synthesizer
  (7) and SE_Sequence_Input (10) modules; CeiLib calls libsd (6) and timrman (4).
- CeiLib's thread t53 runs the sequencer: in the world map 35.4% of all IOP instructions run on it, most of them
  in PfmLib and SPU2_Synthesizer code.
- The EE talks to the stack only through CeiLib's SIF commands, so a protocol cut has to replace the whole stack
  (CeiLib, PfmLib, SdmLib, the three Sony modules, libsd).

Imports per module (all libraries): padman sio2man 7, thbase 7, thevent 6, timrman 6, sifman 5, sifcmd 5,
intrman 5, sysclib 4, thsemap 4, vblank 2; multitap_manager sio2man 7, thbase 6, ...; CeiLib sifcmd 7, thbase 7,
libsd 6, thsemap 4, timrman 4; PfmLib modsein 10, modmidi 7, modhsyn 7, thsemap 3. Host input enters at the emulated
DualShock 2 on the SIO2 (`runtime/ps2xIOP/src/emulator/devices/iop_dualshock2.cpp`).

### After the pad HLE and the AOT (2026-11-02, 14:59 build)

The same runs with the pad HLE on, `TOA_CRI_AUDIO=native` and `PS2X_IOP_AOT=1` (`hle-check/state/iopprof-20261102-145904`;
the profile counts AOT runs as `aot` lines, `iopprof.py` splits AOT from the interpreter):

| | Battle (90 s) | Field (80 s) | World map (45 s) |
|---|---|---|---|
| IOP busy (instructions / cycles) | 3.5% | 3.5% | 4.8% |
| AOT (Namco's sound stack, Sony's CSL, libsd, SE module) | 70.0% | 70.2% | 85.5% |
| Interpreted | 29.8% | 29.7% | 14.5% |
| of it CRI_ADX_Driver | 28.0% | 27.9% | 12.7% |
| Interpreted instructions per IOP second | 0.38 M | 0.38 M | 0.26 M |

The pad modules no longer run (0.0%). What the interpreter still runs is CRI_ADX_Driver's own code (its threads t46
and t13, functions 0x56fb8, 0x575f4, 0x575a8, 0x52140, 0x58fa8, ...; the mixer loops are finding 009's routines and
idle under the native CRI audio) and about 1% kernel and interrupt context. At 10 to 30 ns an interpreted
instruction (an estimate, not measured) that is 4 to 11 ms of host time per IOP second, of the IOP's 78 to 80 ms
(Task 3's `PS2X_IOP_HOST_TIME` with the AOT on): most of the IOP's host time is now outside the guest instructions.

## Where to cut (the decision)

- (A) Protocol HLE: host code serves the module's interface and the IRX does not run. Pad group: libpad's RPC and
  pad frames are documented outside Sony (ps2sdk's padman-compatible modules); removes 11.6-20.1% of the IOP's
  instructions and its seven polling threads; host input goes straight into the pad frames. CEI and PFM: only
  together with Task 3's modules (above).
- (B) Hand-written native routines (finding 009's layer, bound by code hash, `PS2X_IOP_NATIVE_VERIFY`): exact, but
  the layer cannot call imports, which most of the pad group's code does, and a 25-instruction function gains
  little over the routine's entry cost.
- (C) Generated native code for every IRX (finding 009's (a')): the same layer, routines generated per block between
  calls and imports instead of written by hand, checked by the same verify mode; takes every module off the
  interpreter, including Task 2's and Task 3's.

## Pad HLE (`runtime/ps2xIOP/src/emulator/services/iop_pad_hle.*`)

`PS2X_IOP_HLE_PAD`: unset or 1 on (the default since 2026-11-02), 0 off (the modules run); `shadow` keeps padman and multitap_manager running and checks every
frame they send, every multitap connection buffer and every RPC reply against the HLE's ("[pad-hle] shadow
mismatch" lines, the first ten; "[pad-hle] shadow: N frames, ... checked, D differences" every 20 s); 1 serves the
pads from host code. With 1 both IRX are loaded but not started (the IOP memory layout stays the same), the HLE
answers 0x80000100, 0x80000101 and 0x80000900, and writes padman's frames and multitap_manager's buffer into EE RAM
at each vblank. A state saved with the modules running is taken over at padman's next frame DMA that does not wake
multitap_manager (no SIO2 transfer is running then): the HLE adopts padman's per-slot state from IOP RAM, then the
emulator removes the modules' threads, RPC servers and vblank handlers. A state saved while the HLE serves the pads
has an IPAD section and keeps the HLE on whatever the variable says (the modules never ran in it).

What padman 0x422 does, as the HLE reproduces it (disassembly checked against ps2sdk's freepad, which follows
XPADMAN 3.6; the differences are 0x422's):

- Per open port and slot a padState of 0x1C4 bytes at padman+0x8440 (port stride 0x710) and task threads:
  update (polls), query (identifies the pad: PadIsSupported, enter config, model, actuators, combinations, modes,
  actuator alignment, button mask when the model has pressure, exit config, PadIsSupported), set main mode, set
  actuator alignment, set button info (then 12 vref commands), set vref. Every SIO2 command waits for a vblank.
- The main loop each vblank: the commands prepared last time go out (after VblankStart), each slot's task handles
  its answer in port and slot order, all open slots' frames go to the EE in one sceSifSetDma, then the loop top
  (every third time it wakes multitap_manager) and each slot's task prepares its next command; an RPC's change
  (main mode, alignment, ...) starts its task at the next loop top. A query started while answers are handled runs
  its prologue when the main loop next waits for a later slot, else after the DMA.
- The 128-byte frame is freepad's ee_paddata_t, the 0x422 differences: the half (padArea or +0x80) is chosen by the
  frame number before its increment; actAlign is 6 bytes and the state's 2 bytes follow it; bytes 0x75-0x7C are
  buttonInfo and buttonMask. No connection buffer goes to the EE (freepad's 128-byte sif_buffer).
- RPC commands 1-18 as XPADMAN; OPEN returns 0 for an open slot and puts padState+0x80 into word 5: libpad's
  scePadSetActDirect writes 32-byte records there (EE to IOP DMA, two alternating, a counter at +0, +4 set while
  new, the motors at +12), which the update task takes at its loop top. 20 sets the debug level, 24 the interrupt
  mode (frames announced by SIF command 0x80000019; this game never asks; the HLE logs it).
- Poll commands send 0 for a motor whose alignment is 0xFF (freepad: 0xFF).
- multitap_manager 0x310: one RPC server, functions 1 port open, 2 close, 3 connection (the game calls it every
  frame), 5 version, 6 the EE buffer that gets {counter, 1, open[4], connected[4], slots[4]} after each update.
- The pads themselves are the emulated SIO2's VirtualDualShock2 model; the HLE feeds its own copy with the host's
  input (on) or with the input each of padman's polls read (shadow).

Results (Linux toa, `pad_hle.py`, 2026-11-02):

- Shadow from boot: 14,400 frames, 1,200 multitap buffers and 2,064 RPC replies, 0 differences. Shadow from three
  states (about 14,500 frames each): 3 differences each, port 1 frames in the adoption's own DMA batch (no
  expected frame was set for them); fixed, the three states again (`pad-20261102-134356`): 4,915 to 9,715 frames
  each, 0 differences.
- On from `garden-bridge`: taken over at padman's next frame, 0 problem lines. The regression set with
  `PS2X_IOP_HLE_PAD=1` (`run-20261102-133711`): 12 of 12, taken over in all 13 runs, the camp menu's
  "lock ok cursor ok" (input through the HLE); battle-2 passed on its second run (EE speed on a loaded host).
- The PC (Windows build, `build/pc-runs/task4/launcher-e2e/`): launcher-shots `e2e.mjs` with the variable set, all
  checks passed (the Cross to K remap: Down does nothing, K opens the submenu), the game log shows the takeover. The
  default went to on after this; the regression set with no variable (`run-20261102-141208`, build 14:10): 12 of
  12, taken over in all 12. A state saved with the HLE on has an IPAD section, which builds before it cannot
  read.

### Fresh boot black screen (2026-11-06)

Symptom (Linux and PC): a boot with no state stops after IRX id=11; the EE retries `sceSifBindRpc` of sid 0x80000900
(multitap_manager) for ever, no "[pad-hle] ... served by the HLE" line, no SIO2 line. `PS2X_IOP_HLE_PAD=0` boots
normally; states were not affected.

Cause: `replacesModule` checked padman's version word (0x422 at +0x8FF4) at load time, but that word is written by
padman's own start (module bss), so it is 0 in a module that has not run. multitap_manager (loaded first, its version
is in .data) passed and was not started; padman failed, so it ran and `noteModule` never set `m_active`. The HLE then
served no sid (`servesSid` needs `m_active`), padman's own RPC server did not answer 0x80000900 either, and the bind
never completed. States hid it: the modules were started in the boot before the load and the takeover path does not
use `replacesModule`.

Fix: padman is recognised by name, size and the relocated RPC table pointer (base + 0x7910); the version word counts
only when it is set (0x422 or 0). `replacesModule` logs a warning with the values it read when a module of the right
name and size is rejected, so a half-replaced pair cannot be silent again.

Checked (Linux build 08:00): fresh boot 95 s, 3600 fields and 1219.8 MB of GIF data, "[pad-hle] ... served by the HLE"
and SIO2 pad lines; `battle-2` state: taken over at the next frame; `ps2_iop_pad_hle_tests` passed.

## Design (C): generated native code for the IRX (proposal, 2026-11-02; not built)

Superseded the same day: Task 3's prototype generator (`irxgen.py` with
`snd_gen_rt.*`, finding 014, "A2") already followed this design (functions that exit at every call, return,
register jump and import; code relative to the module base; the interpreter's load delay; exceptions) and matched
the interpreter on three states, so it became the only IOP generator (the coordinator, 2026-11-02). No C1 code was
written. Review against the requirements below, sent to Task 3: bind on a hash of the module image (the prototype
binds by name only); end a run after `mtc0`, `rfe` and any access outside RAM and keep its budget within the
interpreter's slice (the interpreter takes interrupts and schedules DMA after every instruction); count the run in
the IOP clock and instruction totals. Task 4 keeps the dispatch and verify side (finding 009's layer, `step()`,
`runNative`, `PS2X_IOP_AOT=0`, `PS2X_IOP_AOT_VERIFY=<n>`) and uses the generator for the other IRX after the sound
modules.

Task 3 then wired it in itself (`tools/iop_recomp.py`, `native/iop_aot.*`, `bindAot`/`runAot` in `step()`; finding
014, "IOP AOT"), with the image hash and relocated fields checked at binding, runs ending at hardware and COP0
accesses, the clock brought up to date at each, and the budget held to the next DMA completion. Review of that
(2026-11-02, sent to Task 3): a branch on the budget's last instruction still runs its delay slot (`AOT_DELAY` does
not check the budget), so a run can end one instruction past runCpu's slice, event target or DMA completion where the
interpreter stops with the branch pending, and the verify mode replays the same count and cannot see it; the verify
switch is `PS2X_IOP_NATIVE_VERIFY` (shared with finding 009) instead of `PS2X_IOP_AOT_VERIFY`; about 9.5% of the
sampled runs touch hardware and are not verified (a record and replay of their hardware reads would cover them);
`step()` sees finding 009's entries only where a run starts, which is fine while no module has both. Task 3 fixed
the first two the same day (a run whose budget ends on a branch now stops with the branch pending, as the
interpreter does: `csl.py ... --budgetcheck`, 140,948 runs with random budgets, 0 differences; `PS2X_IOP_AOT_VERIFY`)
and warns about finding 009 entries inside generated text. With its ABI 3 (2026-11-02) the generated code stops
before every hardware access, COP0 write, `rfe`, syscall, break and exception and the interpreter runs that
instruction, so every AOT run can be verified (the "touched hardware" case is gone). The dispatch and verify side in `iop_emulator.cpp` is Task 4's from here; the generator,
`native/iop_aot.*` and `generated/iop` stay Task 3's.

Task 4's side so far: the profile counts AOT runs (`aot` lines, `iopprof.py` splits AOT from the interpreter) and
`PS2X_IOP_AOT_ONLY=<name>,...` binds only the named modules. The default stays off (2026-11-02): the regression set
without variables on the 15:25 build failed luke-room-free in both runs (at 5 s the camera is on the room instead of
the close-up of Luke, 87.5% of the picture; at 19 s the same again). That scene has two outcomes that depend on host
timing: with `PS2X_IOP_AOT=1` it failed in 3 of 10 runs (once with `TOA_CRI_AUDIO=cri`, Task 3's run), with the AOT
off in none of about 8. The async IOP thread (`PS2X_IOP_THREAD`, on by default) lets EE cycles pile up while the
worker is busy, so its batches depend on host speed, and the AOT makes the worker faster. Even with
`PS2X_IOP_THREAD=0` two runs with the AOT off differ in up to 97,445 pixels from each other, so pixel identity
cannot judge the AOT; its check is the verify mode (no difference in about 113,000 runs in three scenes).
On by default since 2026-11-05 (`PS2X_IOP_AOT=0` turns it off): batches now start at fixed EE times, and the
remaining failure was the 5 s screenshot falling on the scene's camera cut at game frame 153, so the case's first
screenshot moved to 4 s. Then luke-room-free passed 10 of 10 with `PS2X_IOP_AOT=1` and the regression set 12 of 12
(finding 009, "IOP thread").

Asked by the coordinator for Task 3's sound modules (CeiLib, SdmLib, PfmLib and Sony's CSL: 57% of the IOP's
instructions on the world map, about 20% in battle, about 20,000 MIPS instructions to transcribe by hand otherwise).
Implementation waits for the decision.

**The interpreter keeps the control; generated code runs between its decisions.** The IOP interpreter
(`IopEmulator::Impl::step`) delivers interrupts, dispatches imports (an import stub is a `jr ra` it decodes) and
switches threads only between steps; finding 009's native layer already enters a routine at a bound entry (a bit per
RAM word, `runNative`) with a defined contract (registers, hi/lo, a load still in its delay slot, RAM, pc, the
instruction count for the clock). The generated code is that layer's routines, written by a tool instead of by hand:

1. **Unit: a region.** A region starts at a function entry, a branch target or a return point and runs straight-line
   code and loops of one function until the next call (`jal`/`jalr`, imports included), return or computed jump
   (`jr`), `syscall`/`break`, COP0 instruction, or the end of the slice budget at a loop's back edge. Every block start
   is an entry, so execution that arrives anywhere (an interrupt return, a jump table) continues natively. Calls go
   back through `step()`: the callee's own region (bound) or the interpreter (an import, which may block and switch
   threads). No guest frame ever lives on the host stack, so a thread switch never has to unwind native code (the
   EE's recompiler needs resumable labels and `EeDispatcherTransfer` for that; the IOP does not).
2. **Preemption and interrupts: at region exits only.** A region checks the remaining slice (`runCpu`'s budget, 256
   instructions by default) at each back edge and exits at the loop head when it is used up, so a thread still loses
   the CPU after at most about a slice; interrupts are taken by `step()` at the next region entry (the hand-written
   mixer routines already hold them for up to 2,100 cycles).
3. **R3000A details, matching the interpreter (`core/iop_cpu.cpp`).** 32-bit registers; the load delay as the
   interpreter has it (the value is committed after the next instruction, a write of the same register by that
   instruction wins, `lwl`/`lwr` merge with a pending value): the generator emits a plain write when the next
   instruction neither reads nor writes the register, a temporary when it reads it, nothing when it overwrites it,
   and leaves a pending load in `cpu` when the region ends in a delay slot; overflow traps (`add`, `addi`, `sub`),
   misaligned accesses and unusual cases exit to the interpreter at that instruction. No COP1/COP2, no 64-bit or
   128-bit paths, no MMI.
4. **Binding by hash, base-independent code.** Bases move between builds (CeiLib 0xC3300, now 0xC3800), so the code
   adds the module base to every relocated value (from the IRX's REL sections: R_MIPS_26, HI16/LO16, 32). A module
   binds when its image hashes to the value the code was generated from; any other IRX keeps the interpreter.
5. **Verify mode, finding 009's pattern.** `PS2X_IOP_AOT_VERIFY=<n>`: every n-th region call runs on a copy first,
   then the interpreter steps the same number of instructions from the original state (no interrupts) and registers,
   hi/lo, pending load, pc, count and all 2 MB of RAM must agree; a mismatch is logged, the interpreter's result
   kept and the region unbound. Offline, the `native_test` tool (`iop-profile`) runs every region against the
   interpreter on IOP RAM dumps with random registers. `PS2X_IOP_AOT=0` turns it off.

**Reuse of `ps2xRecomp`.** Its R5900 decoder and control-flow ideas carry over; its emitter and runtime model do not
(64- and 128-bit registers, MMI/FPU/VU, `R5900Context`, `dispatchGuestBranch`, fixed load addresses, no load delay).
An R3000A target inside it would cost about as much as a small generator of its own and puts the EE pipeline at risk,
so: `tools/iop_aot.py` (Python, like `funcmap.py` and `hle_scan.py`, which already read the IRX and their
relocations) writes `generated/iop/<module>.cpp` and a table {module hash, regions}.

**Coverage and effort (one agent).** All 14 IRX of the disc (about 530 KB of code, 130,000 instructions); the sound
stack first. Generator about 3 days, runtime binding and the multi-exit verify about 1.5 days (small, anchored edits
in finding 009's native layer and `step()`), offline tests and build integration about 1.5 days, game checks
(verify mode in battle, field, world map, the regression set) about 1 day: about 7 days, the sound modules verified
after about 4-5. Expected gain: the interpreter's per-instruction work (about 10 ns) replaced by native code, with a
dispatch of some tens of nanoseconds per region (calls are frequent in this code, regions are short): several times
less host time for the code it covers.

## Hand-over to Task 3: CeiLib and PfmLib

- Load (2026-11-02 build): CEI.IRX at 0xC3800 (0xD200 bytes), PFM.IRX at 0x151F00 (0xB700), SDM.IRX at 0xD1700
  (0x2100); bases moved since finding 009's table, so look them up in the log (`[IOP] loaded IRX`).
- The EE reaches the stack only through CeiLib's SIF commands (it imports sifcmd 6, 7, 8, 10, 11, 12 and 28:
  sceSifSendCmdIntr, whose completion handler the HLE schedules since finding 008's gap 2); no RPC server. Its
  handlers are added through a wrapper at +0x66C (sceSifAddCmdHandler), its commands to the EE go through wrappers
  at +0xBCC (sceSifSendCmdIntr) and +0xBF0 (sceSifSendCmd), the command id from the caller; +0x904 sends system
  command 0x80000001 (an SREG write, 0x18-byte packet). `PS2X_SIF_CMD_LOG=1` lists every command id once with the
  IOP code that sends it (EE to IOP ids with the handler).
- Calls between the modules: SdmLib imports 9 CeiLib and 31 PfmLib functions; PfmLib imports modmidi 7, modhsyn 7,
  modsein 10; CeiLib imports libsd 6 and timrman 4 (its tick), thbase 7, thsemap 4.
- Threads: CeiLib t53 (entry +0x23D4, priority 31) runs the sequencer, 8.0% of the IOP's instructions in battle and
  35.4% on the world map (most of it in PfmLib and SPU2_Synthesizer code); CeiLib t48 (+0xCE0) and t49 (+0xF6C) about
  2% each.
- Hottest functions (percent of all IOP instructions, battle / world map): PfmLib 0x152354 1.3 / 2.2 (25
  instructions a call, 2,400 calls a second), PfmLib 0x154C9C 1.0 / 1.6 (61), CeiLib 0x0C43A0 0.8 / 1.3 (38),
  PfmLib 0x152310 0.5 / 0.9 (98); 80% of the two modules' instructions are in 14 (world map 17) functions. These are
  the 22:40 build's addresses (bases 0xC3300, 0x151A00), so subtract those bases.
- `irxdis.py cei|pfm|sdm` disassembles them with the imports named; `iop_profile.sh` gives
  the profile per scene.
