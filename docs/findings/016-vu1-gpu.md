# 016: VU1 programs as GPU compute shaders (Task 6)

Run the game's VU1 microcode on the GPU instead of the host CPU: an interpreter of the decoded VU1 program in a
compute shader (approach C, one GPU thread per VU1 run), checked bit for bit against the compiled VU1 code
(`vu1_recomp`, finding 006), as the reference for later data-parallel kernels of the hottest loops (approach B).

## Status (2026-11-02)

| Part | State |
|---|---|
| Shader (C) | Done: `src/render/vu1/`, every VU1 instruction, the runtime's timing (stalls, flag FIFO, FDIV/EFU, XGKICK, branch delay slots, E bit). SPIR-V and DXIL built with DXC, like `gs_draw.hlsl`. |
| Exactness | All 3,295 runs of six recorded scenes (garden, battle, world map, camp menu, arcade, poker) identical to the compiled code on the CPU build of the shader and on Vulkan (lavapipe): registers, flags, VU memory, GIF packets, end pc, VU cycles. On a GTX 1650 (Vulkan and Direct3D 12) the four scenes run there match as well, but for two camp-menu runs measured before D1. |
| Speed | Not faster than the compiled code on the CPU (below): C stays the reference and the shadow checker; the speed has to come from B. |
| Runtime fix (D1) | VU1 runs use FTZ and DAZ (`runLoopWith`): the compiled code leaked denormals without them. |
| In the game (D2) | `PS2X_VU1_GPU=verify` (default off) checks the game's own runs against the shader on a worker thread; the CPU result stays the one that counts. 1.48 million runs on lavapipe and 1.08 million on the GTX 1650 (Direct3D 12, Vulkan): 0 differences. |
| Approach B | The skinning loop of `7c83...` as a per-vertex kernel (`vu1_skin.hlsl`): bit for bit in every scene, faster than the CPU's compiled code for that image on Direct3D 12. Images compiled ahead: stopped (code size, register pressure, one thread a run; "Where B stands"). Per-loop kernels with Task 5's GPU back end. |

## Design

- `vu1_gpu.cpp` decodes an image (16 KB of micro memory) once with the runtime's own decoder
  (`VU1InterpreterAccess::decodePair`) into 8 words a pair (`vu1_layout.hlsli`): operands and lanes, latencies,
  pipeline, the I/E/D/T bits, the branch-read quirk. Timing therefore comes from the same tables as the interpreter.
- Each run is a 512-word record: the state it starts from (the runtime's `TraceState`: registers, ready cycles,
  flag FIFO, FDIV/EFU in flight, branch state), its 16 KB of VU memory, an area for its GIF packets; the shader writes
  the end state, the packets and how the run ended into the same record.
- `vu1_core.hlsli` is written in the common subset of HLSL and C++ (`vu1_common.hlsli`), so the same code is built
  for the CPU (`vu1gpu::runCpu`, the test tool's third back end) and compiled by DXC.
- Float arithmetic is integer code (`vu1_softfloat.hlsli`): GPUs cannot round toward zero everywhere (Direct3D 12 has
  no rounding control). It reproduces SSE under the VU's MXCSR (round toward zero, FTZ, DAZ) bit for bit, and decides
  the FMAC flag classes from the exact value as the compiled code's `fmacExact` does (a double rounded toward zero:
  FLT_MAX plus less than 2^75 is not an overflow).
- The end of a program follows the compiled code (`runFast`): an XGKICK in flight is copied at once, the flags, Q and
  P are committed without a cycle passing (Q after the flag records due by its own ready cycle, as `foldStatusSlow`).
  The interpreter instead lets every pipeline run out cycle by cycle (`END_INTERPRETER`, used for images without
  compiled code).
- Back ends (`vu1_compute.h`): a minimal Vulkan one (loaded at run time, any device, lavapipe on the server) and
  Direct3D 12 (Windows, WARP as a fallback), each with GPU timestamps. Kept apart from `src/render`'s device layer
  until B.

## Results

`vu1-gpu/` (`check.py`, `SKILL.md`); reference: the compiled code with `PS2X_VU1_NATIVE=0` (the
native routines of finding 006 do not keep MAC/status).

| Scene | Runs | Images | CPU build | Vulkan (lavapipe) | Vulkan, D3D12 (GTX 1650) |
|---|---|---|---|---|---|
| garden2 | 1,038 | 6 | identical | identical | identical |
| battle | 772 | 7 | identical | identical | identical |
| world map | 795 | 15 (14 run as variants of other images) | identical | identical | identical |
| camp menu | 552 | 1 (a variant) | identical | identical | 550 of 552 (run before D1, below) |
| arcade | 58 | 1 | identical | identical | not run |
| poker | 80 | 1 | identical | identical | not run |

`softfloat`: 9 million random and edge cases of products, sums, quotients, roots and classes, 0 differences.

### Speed checkpoint

The same recorded runs, GPU time from timestamps, against the compiled code on one CPU core (wall time):

| Scene (runs) | Compiled code, CPU | lavapipe | GTX 1650, D3D12 | GTX 1650, Vulkan |
|---|---|---|---|---|
| garden2 (1,038) | 34 ms (server), 100 ms (PC) | 227 ms | 413 ms (175 ms in one dispatch) | 485 ms (149 ms in one dispatch) |
| battle (772) | 53-69 ms (PC) | | 68 ms | 68 ms |
| world map (795) | 70-73 ms (PC) | | 77 ms | 68 ms |
| camp menu (552) | 18 ms (PC) | | 1.3 ms | 1.9 ms |

Uploads and readback come on top (wall time 138-1,158 ms on the PC); the first pipeline build took 10-13 s (the
driver's compiler, cached afterwards). One GPU thread per run is the wrong shape: a garden run takes 2,000-4,000 VU
cycles in sequence, a frame has about a thousand runs (fewer threads than the GPU has lanes), each thread holds about
2 KB of VU state (local memory, not registers) and the threads branch apart. Only short, uniform runs (the camp menu)
gain. Hence B: kernels that run the hottest loops (the skinned renderer `7c830d1530c39ac7`, the strip output
`2ced9483c45ba747`) one vertex per thread, checked against C.

## Approach B: the skinning loop as a per-vertex kernel

Where the cycles go (`vu1_gpu_check --profile`, the shader's CPU build, garden2: 3.43 million VU cycles): the strip
renderer `2ced9483c45ba747` takes 1.67 million, spread over many loops (0x1388-0x13F0 12% of its cycles, 0x0238-0x02C0
10%, 0x0F10-0x0FB8 6%, five more of 4-6%); in the skinned renderer `7c830d1530c39ac7` the skinning loop 0x0268-0x0350
takes 60% (30 pairs a vertex, no stall, about 40 vertices a run).

`vu1_skin.hlsl`/`vu1_skin.hlsli`: the interpreter stops a run at 0x0268 of an image whose bytes there are the skinning
loop's (`kernelPcFor`, a hash of 0x0238-0x0368; `RS_KERNEL_PC`), once the loop's entry is safe to hand over (whole
vertices, the first reads ready so nothing stalls, no XGKICK or branch in flight, the cycles in the budget), and
commits the flag writes in flight in their order (nothing in the loop reads a flag). A workgroup of 64 threads then
takes the run, a thread a vertex:

- The loop loads the next vertex while it transforms this one, so vertex k's inputs are its 5-qword record (the
  first's: the registers the set-up loaded). The records are read into shared memory before any thread stores: the
  loop writes its output (4 qwords a vertex) over the input (5 a vertex), and a record is read only before the stores
  that reach it in the loop's own order, which the kernel checks (else, or when a bone row of a vertex lies where the
  loop stores, the run goes back to the interpreter: `RS_KERNEL_SKIP`).
- Each FMAC is the interpreter's (`vu1_fmac.hlsli`, shared with the core): the same rounding, classes and flags. The
  flag writes the loop commits are ORed into the sticky status; the last committed one sets MAC and status; the three
  of the last vertex's last four cycles stay in flight with their ready cycles.
- The thread of the last vertex writes what the loop leaves: the registers (with the loads of the vertex after the
  last, whose bone rows the loop's own stores may already have reached), VI pointers, ready cycles from the decoded
  program, 30 cycles a vertex; the run goes on at 0x0358 in the interpreter.

Back ends: `dispatch(..., kernelRounds)` records interpreter, kernel, interpreter in one submission (`--kernels R` in
the test tool: R rounds, the last interpreter pass without stops). All scenes stay identical with it (cpu and lavapipe):
205 runs of the garden, 278 of the battle and 75 of the world map go through the kernel, none handed back.

Timing (lavapipe, the server, under load from other sessions): the skinned renderer's runs alone take 23.5 ms instead
of 33.8 (CPU build 15.7 instead of 24.1); the whole garden takes longer (324 ms against 282), as every batch of runs
pays for the extra passes. GTX 1650 (GPU timestamps, the skinned renderer's runs alone): Direct3D 12 21.3 -> 6.8 ms in
the garden (the compiled code on the CPU: 12.1 ms) and 28.5 -> 12.3 ms in the battle (9.2); Vulkan 22.1 -> 18.7 and
35.1 -> 28.4. Taking 60% of the image's cycles out of the interpreter took 68% of its GPU time away on Direct3D 12:
straight-line code costs next to nothing beside the interpreter, which waits on its register file (an array indexed
at run time, so in the GPU's local memory). Whole traces gain nothing yet: a batch of mixed images waits for its
longest run, and the kernel's passes add to it.

### Compiling images ahead, first tries

- One switch case per pc, each calling the interpreter's step with the pair's decoded words as constants
  (`vu1_gpu_check --emit-hlsl`, `imageHlsl`): exact by construction, but every case inlines the whole step, soft-float
  included: DXC gives up on the skinned renderer's 1,860 pairs ("ID overflow" in SPIR-V).
- The register file in GPU registers (32 separate uint4s that a switch picks, the flag queue and P slots at constant
  indices): no array is left in the DXIL, the runs stay identical (lavapipe, `--image-shaders`), but DXC's SPIR-V path
  needed over 11 GB and 10 minutes while the state's load and store still went through the switches (the host ran out
  of memory on 2026-11-02 with a build compiling it); written out register by register it compiles in 12 s and 2.5 GB.
  Kept out of the build until it pays: on lavapipe it is 25 times slower (a switch whose lanes pick different
  registers runs every case). GTX 1650 (PC #4, identical in all 8 runs): 17-20 times
  slower (garden 419 -> 7,066 ms GPU on Direct3D 12, battle 54 -> 1,109), and the driver took 3.5-4.8 minutes to make
  the first pipeline. With the whole VU state (32 VF and their ready cycles, VI, ACC, the flag queue) live in registers
  the GPU spills or runs one warp at a time: local memory was not the interpreter's main cost.
- Operating on fetched operand values (`state/variants/vu1_core.exec-values.hlsli`, the first step of a per-image
  design with per-pc switches for operands and write-back around one shared copy of the arithmetic): identical on the
  CPU and with `-O0`, but with `-O1` or more the SPIR-V on lavapipe loses the packet count (`RS_PACKETS` 0 while the
  packet table is written). The upper half alone and the lower half alone are both correct: an optimizer bug (DXC,
  spirv-opt or lavapipe's LLVM) the shape of the code triggers, not undefined behaviour in either half. Not taken
  further.

### Where B stands

Compiling images ahead does not get past three walls on this GPU class: the code (soft-float inlined at each pair:
DXC overflows), the registers (the whole VU state live at the dispatch loop: PC #4) and the parallelism (one thread a
run gives about a thousand threads a frame; the longest run's chain of soft-float operations sets the time). The one
change that beat the CPU's compiled code is the kernel that runs a loop one vertex a thread (the skinned renderer on
Direct3D 12, 6.8 against 12.1 ms). Per the coordinator's condition (B must beat the CPU's compiled code), the work
stops at C, the checker (`PS2X_VU1_GPU=verify`). Per-loop kernels are the way on, together with Task 5's GPU back end
(a GPU that consumes the packets it makes), for the loops that hold most cycles of the top images (2ced: 94% of its
cycles are in loops).

## The compiled code and FTZ (D1)

Two camp-menu runs (image `7313c840abbe00a1`) left `0x0000F66D` where the shader left 0. The compiled code's fast
FMACs (`fmacFastImpl`, used in segments whose flags nothing reads: 68 of 161 images) assume SSE flushes denormals,
as PCSX2's microVU sets up; the game thread's MXCSR (round toward zero only, `ps2_runtime.cpp`) did not, so a
denormal reached a register. `runLoopWith` now sets FTZ and DAZ (0x8040) with the rounding for each VU run and restores
the caller's MXCSR afterwards; the soft-float follows (a result below FLT_MIN is 0 of its sign, a denormal operand
0). The exact paths (`fmacExact`, doubles) are unaffected: a product or sum of floats is never a denormal double.

## Random programs

`fuzz_aot.py`: 300 random programs (every instruction but JR/JALR/XGKICK, random registers, flags and memory)
compiled by `vu1_recomp` and run against the shader. The game's programs never reach these cases; they show where the
compiled code departs from the interpreter's rules, which the shader follows:

- Now (seed 1): 287 of 300 programs identical in everything. The other 13 differ only in sticky status bits
  (underflow and overflow, once sign): in segments whose flags nothing reads, the compiled code accumulates the sticky
  zero and sign bits but not underflow and overflow (`fmacFastImpl`). The game's programs do not read them: every
  recorded run matches, status included.
- Fixed on the way: denormals in registers (the compiled code's fast FMACs, D1); ACC one unit in the last place off
  (a denormal product subtracted under round toward zero, D1); VU cycles where a DIV was still in flight at the end
  (the shader waited for it, the compiled code commits Q at once; the shader now does the same, and the recorded scenes
  still match).

Against the interpreter (`vu1_gpu_check --fuzz`) about 0.2% of the programs differ: the interpreter's long double
draws the overflow line at 2^63 above FLT_MAX instead of 2^75, and it reads a lane the decoder did not declare
(OPMSUB's crossed lanes) before a pending write lands, where the compiled code and the shader see the new value.

## Runs and the VU memory they carry

A VU1 run is not self-contained: VU memory keeps what earlier runs and the VIF left there (matrices and light lists
uploaded once per frame, the other half of a double buffer, tables a pre-pass wrote for the next program), and the
registers carry over (VI pointers, TOP/ITOP, ACC, Q/P, flags in flight).

- C as checker (now): each run is captured on the CPU when it starts (`TraceState` and all 16 KB of VU memory), after
  the VIF has written its input; the shader runs from that snapshot. Whatever earlier runs left is in the snapshot by
  construction, so runs are independent of each other and run in parallel. Cost: 16 KB up and down per run (17 MB for
  the garden's 1,038 runs).
- GPU authority (B): the CPU no longer runs the programs, so it has no snapshot. VU memory and the registers have to
  live on the GPU and runs execute in their order: per field a chain of runs on one queue, with the VIF's writes
  between them (UNPACK, STCYCL/STROW masks applied on the CPU, uploaded as qword ranges) and the MSCAL/MSCNT entry points
  replayed in order. Parallelism then comes from inside a run (B's per-vertex kernels), not across runs. A run the CPU
  must see the result of (the game reading VU1 memory back, which the traces have not shown) would have to wait for
  the GPU; the shadow checker can tell before B goes live whether chained GPU state ever drifts from the CPU's.

## In the game: PS2X_VU1_GPU=verify

`src/render/vu1/vu1_verify.cpp`, linked into `toa`; `ps2_vu1_core.cpp` calls an observer before and after each VU1
run when one is registered (`ps2xSetVu1RunObserver`), and nothing else changes. At the start of a run the observer
takes the snapshot above and lets the run's GIF packets through to the GS while keeping copies; at the end it queues
the run with what it left. A worker thread checks the queue in batches of 1,024 on Vulkan or Direct3D 12
(`PS2X_VU1_GPU_API`, `PS2X_VU1_GPU_DEVICE`) and prints `[vu1-gpu]` lines: each mismatch (the first 20, then every
1,000th), a summary every 2,000 runs and at exit. At most 4,096 runs wait; more are counted as dropped. With the native
routines on, their runs differ in MAC/status/clip only, which is counted apart.

Linux, lavapipe, `PS2X_VU1_NATIVE=0`, the regression states for 40 s after the load (the boot before it included);
lavapipe falls behind in the field and battle, so many runs there are dropped rather than checked:

| State | Runs checked | Differ | Dropped |
|---|---|---|---|
| garden-bridge | 124,000 | 0 | 508,308 |
| luke-room-free | 140,000 | 0 | 330,464 |
| battle-2 | 282,000 | 0 | 163,356 |
| resume-2033 (world map) | 484,000 | 0 | 0 |
| menu-system (camp menu) | 446,000 | 0 | 0 |

On the PC (GTX 1650, `toa.exe` of 14:55), Direct3D 12 checked 36,000 runs in the garden, 88,000 in Luke's room,
166,000 in the battle, 310,000 on the world map and 442,000 in the camp menu, and Vulkan 36,000 in the garden: 0
differences, no device errors (the rest dropped: the shader as it is cannot keep up with the game).

D1 in the game: the Linux regression set passes 12 of 12 (one case only on its second run: the state did not load
within 300 s on the busy host). `PS2X_VU1_VERIFY=obs` (compiled code against the interpreter) finds 0 mismatches in
16,384 runs each on the world map and in the camp menu, and in the garden and Luke's room the same 10,790 and 13,701
MAC-only differences with and without D1 (the native routines, which do not keep MAC).

2026-11-06: on that day's traces (worldmap-turn, garden-bridge, battle-2) the CPU backend differs from the reference
in MAC/status only when the reference runs with `--native` (e.g. 355 of 720 runs of 4fc2... on worldmap-turn); without
`--native` all three are identical. It is the same cause as above (the older native routines do not keep MAC), not a
shader difference. GIF packets are identical either way.

## Files

| File | |
|---|---|
| `src/render/vu1/vu1_exec.hlsl`, `vu1_core.hlsli`, `vu1_fmac.hlsli`, `vu1_softfloat.hlsli`, `vu1_layout.hlsli`, `vu1_common.hlsli` | the shader |
| `src/render/vu1/vu1_skin.hlsl`, `vu1_skin.hlsli` | the skinning loop's kernel (B) |
| `src/render/vu1/vu1_gpu.cpp/.h`, `vu1_run.h` | decoder, CPU build, run records and comparison |
| `src/render/vu1/vu1_vk.cpp`, `vu1_d3d12.cpp`, `vu1_compute.h` | compute back ends |
| `src/render/vu1/vu1_verify.cpp` | `PS2X_VU1_GPU=verify` |
| `src/render/vu1/tools/vu1_gpu_check.cpp`, `softfloat_test.cpp` | test tool |
| `runtime/ps2xRuntime/src/lib/vu/ps2_vu1_core.cpp` | FTZ/DAZ in `runLoopWith`, the run observer |
