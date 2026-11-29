# 006: The field renderer's VU1 microcode

In the field (Luke's room) the EE thread spends about 80% of its host time in compiled VU1 code
(`PS2X_VU1_STATS=1`: image `8ff111b3f39efa91`, entered at 0x2AA8, 75% of the host time, about 2,400 runs a second,
2,700 VU cycles each). `tools/vudis.py` disassembles the captured image (`build/vu1-capture/`).

## Layout

| Address | What |
|---|---|
| 0x2AA8 | Entry of every run (`MSCAL`): `JR vi15`. vi15 is 0x27 when the previous run ended, so runs start at 0x138 |
| 0x0138 | Batch set-up: `XTOP`/`XITOP` give the batch (4 qwords a vertex: position, ST, colour, a fourth), vi10 = end, vi12 = the stage chosen by the batch header (1023.y) |
| 0x01B8-0x0D18 | Lighting and transform stages (hot: 0x03B0-0x07A8 and 0x0C00-0x1000, about 27% of the host time) |
| 0x0D20 | `JR vi12`: to the output stage |
| 0x1400 | Strip output without clipping (vi03 = 0): two vertices a loop, 0x1480-0x1508 |
| 0x1520 | Strip output with clipping (about 45% of the host time), below |
| 0x2A98 | The only end (E bit): vi15 = 0x27 |

## Strip output with clipping (0x1520-0x1EC8)

- Input: vertices from vi06 to vi10, 4 qwords each. Constants: vf02 screen offset (xyz) and fog minimum (w),
  vf23 fog factors, vf25 clip scale (guard band), vf26.z, vf31.z, I = fog maximum.
- Each new vertex closes a triangle with the two before it. The clip vector of a vertex is
  `(x*vf25.x, y*vf25.y, vf26.z + vf25.z*w, w*vf25.w)`; three `CLIPw` per triangle fill 18 bits of the clip flags.
  - `FCAND 0x03FFFF` = 0: accepted (0x1CC0). With vi05 set (strip restart) the three vertices are written, the
    first two with ADC (bit 15 of XYZ2's w); otherwise only the new one.
  - `FCOR 0xFDF7DF`: all three have -z: rejected (0x1E18), the next accepted triangle restarts the strip.
  - Otherwise the clipper (0x15C8-0x1CB8) clips plane by plane into vi14+0x91 and writes a fan.
- Output vertex: 3 qwords: ST `(s*q, t*q, q, w)`, RGBA `FTOI0(colour)`, XYZ2
  `FTOI4(vf02.xyz + pos.xyz*q)` with w = fog `FTOI4(clamp(vf23.w*vf23.x + w*vf23.z))` (vf23.x = -vf23.z),
  where q = 1/w (`DIV`, each vertex its own).
- Packets: vi14 is the buffer being filled (vi13 the other), its GIF tag at vi14+0 (x = EOP | NLOOP), vertices from
  vi14+1, at most 46 (vi09 counts from -0x2E). A full packet is closed, kicked (`XGKICK`), the buffers swapped,
  and the strip goes on in the new packet from two vertices back (0x1EB8: back to 0x1520 with vi06 - 8).
- Side effects: 0x1560-0x15A8 copy the first triangle's vertices to vi14+140..144 (for the clipper).

## Lighting (0x03B0-0x07C8)

- The batch set-up (0x0138-0x03A8) leaves vi01 = XTOP, vi10 = the batch's end, vi11 = the end rounded up to four
  vertices, vi02 = 0x3D4 (the light list, after the matrix in 0x3D0-0x3D3: vf08-vf11), vi04 = 1, vi05 = 2, vf03 the
  light scales (M[1020]) and vf25 = (1, 1, 1, 1).
- 0x03B0 reads a command: its type is the integer in the first qword's w (`ILWR.w`); the qword is the colour (vf04),
  the next one a vector (vf05) that the dispatch transforms by vf08-vf11 on the way: as a direction into vf07, as a
  position into vf05.
- Type 2: ambient, one qword. colour += vf04 * vf03.x, four vertices a loop.
- Type 1: directional, two qwords. colour += vf04 * vf03.z * max(N.L, 0) with L = vf07 * -vf11.w; four vertices a
  loop, each dot product summed in its own order ((x + z) + y, (y + x) + z, (z + y) + x, x + (y + z)).
- Type 0x80: point light, two qwords (vf05.w = range, scaled by vf08.w). With D = light - position:
  colour = max(colour + vf04 * vf03.z * max(N.D, 0) * (1/|D| - 1/range), colour); two vertices a loop. 1/|D| is an
  `RSQRT` issued 13 pairs before the `MADDq` that reads it, exactly its latency; 1/range is a `DIV` read by `SUBq`.
- Types 0x81 and 0x82 take three qwords (0x07D0 and 0x09B8, not native).
- Any other type ends the list (0x0418): colour = min(colour, 255) * M[1019] for all four lanes, then 0x0D20.
- The loops over four vertices read and write up to vi11, past the batch's end.

Luke's room uses one ambient command per batch and no other light.

## Strip stage before the clipper (0x1300-0x1518)

The stage of key 0x260 (`JR vi12` at 0x0D20 with vi12 = 0x260) starts with a pre-pass over the batch, two vertices
a loop (0x1388-0x13F0): each position goes through vf28-vf31 (xyw; z is left 0) and is stored back in place, then
`CLIPw.xyz` judges it with the clip scale vf25 = (M[1021].y, M[1022].y, M[1022].z, 1) and z = M[1021].z + vf25.z * w.
The `FCGET` four pairs after each CLIP (the flags' latency exactly) ANDs the vertex's flags into vi02 and ORs them
into vi03. A plane that all vertices are outside of drops the batch (0x1400: to the end); any flag sends it to the
clipper (0x1410: to 0x1520). Otherwise 0x1420-0x1518 draws it as a strip without clipping: q = 1/w from a `DIV`
seven pairs before the `MADDq` that reads it, XYZ2 = FTOI4(pos * q + vf02.xyz) with the fog
(vf02.w + (w - vf23.w) * vf23.z) clamped between vf02.w and 255, ST * q, the colour; then `XGKICK` and the end.
The same code sits at 0x13A8 and 0x15D0 in other images.

## Images made of several uploads

The game loads each renderer's program over the start of VU1's code memory and leaves the rest as it was: the field
renderer ends at 0x2AB8, the character renderer at 0x3968, and after a program's end sits what an earlier one left
there. The runtime knew compiled programs by a hash of the whole 16 KB, so the same renderer after another scene's
programs was a new image and ran in the interpreter: in the manor's garden, the first area after Luke's room, four
such images (`2ced9483c45ba747` is image `ee0be5c92477c789` with 21 different pairs at 0x2AB8-0x2B60, past its end)
took the game to 5-10% of full speed.

An image without its own compiled code now runs as compiled images, block by block. `vu1_recomp` writes, next to
each image's code, its pairs and for each block table entry the pairs that entry may run before it returns to the
table (`vu1_<hash>_map.cpp`): from the entry, the block's fall-through, static branch targets and delay slots inside
the block, and a native routine's ranges at its entries. At each table entry the run enters the closest compiled
image whose pairs there all equal the image's (`Vu1RunArgs::interpret` marks the others, where that image's code
returns); where none holds the code, the interpreter runs it. Between table entries the registers and pipelines are
in the interpreter's form, so a run can move between images there: `dfcc71ec90e8b0e8` runs its set-up (0x0138) in
`7229fbeb37a51503` and the rest in the closer `9b6e61bd8f75b4f9`, whose set-up differs. A poor match costs speed,
never correctness: with those three images compiled on their own as well, `PS2X_VU1_VARIANT_VERIFY=1` ran every image
of the garden both ways, 418,000 runs with no difference in registers, VU memory, GS packets or VU cycles. The capture (`PS2X_VU1_CAPTURE`) writes an image only once a run of it interpreted code, so images
that differ only in such leftovers are no longer captured and compiled.

## Native versions (src/vu1_native.cpp)

`vu1_recomp` puts a native routine into the block table of every captured image whose code at the routine's
addresses hashes to the expected value (`kNativeRoutines`). The four field images share all four routines below;
other renderers hold the lighting and the pre-pass at other addresses (the code uses relative branches only, and the
native routine takes its base from the pc it is entered at): all but a few captured images use at least one. Each
image is also registered without them, so `PS2X_VU1_NATIVE_VERIFY=1` runs every program twice (with and without, on
copies) and compares registers, VU memory and GS packets: 0 differences over 416,000 runs in the field with all four.

| Routine | Entries | What it covers |
|---|---|---|
| Strip output with clipping | 0x1520, 0x15A0, 0x1E40 | The whole batch: accepted triangles, rejects, the clipper (six planes) and its strip of the clipped polygon |
| Strip output with a transform | 0x0E50 | Matrix vf28-vf31, q = vf27.z/w, fog clamp, two vertices a loop |
| Lighting | 0x03B0 (0x03B8, 0x0410) | The light list: dispatch, ambient, directional and point lights, the end's clamp; 0x81 and 0x82 handed to the compiled code |
| Strip pre-pass | 0x1300 (0x13A8, 0x15D0) | Transform and CLIP of the batch, the cull and clip decision, the strip output without the clipper |
| Character strip output with clipping | 0x2320, 0x2398, 0x2C58 | The strip output above in the character renderer (below) |
| Strip output with clipping, smaller packets | 0x15C8 (44 vertices), 0x17F0 (20) | The field's routine in other renderers: images `7229fbeb37a51503`, `9b6e61bd8f75b4f9`, `dfcc71ec90e8b0e8` and `7c830d1530c39ac7`, `8d50140db708f8af` |
| Skinning | 0x0268 | Images `7c83...`, `8d50...`: per vertex four bone matrices (rows 696-699 of each bone's block) blended by its weights, the position and normal transformed |
| Strip output without clipping | 0x0D30 (0x0DD8, 0x1000, 0x10A8) | The stage's first mode (`JR vi12` at 0x0D20): matrix vf28-vf31, q = 1/w, the `WAITQ` before the loop, two vertices a loop; 33 captured images, the skinned renderers' main path |
| Strip output with the ADC bit from CLIP | 0x1118 (0x11C0, 0x13E8) | Matrix with w scaled by vf27.z, fog clamped to [vf22.w, vf27.w], CLIP per vertex and `FCAND 0x3FFFF` choosing vf19 or vf22 (the ADC bit in w); 33 images |

The strip output's copies in other renderers differ from the field's only in the packet's size: `ISUBIU vi09, vi00,
0x2E` (46 vertices) becomes 0x2C or 0x14, and the clipper's buffers after the packet move with it (vi14+0x8B and
0x91 become 0x85/0x8B or 0x3E/0x44, the triangle's copy at the first plus one to five). The native routine reads the
layout from its entry. `vu1_recomp` starts a block at every entry of a native routine, so that the compiled code reaches
it through the block table rather than running into it from the pair before (the skinning loop follows its set-up).

The character renderer (images `89c8c88aee2e1b47`, `63513141c17b23e0`, `f306906bf57785a1`; key 0x3FF, its stage at
0x1FF8) runs its own pre-pass, which also tests each triangle's orientation (`OPMULA`/`OPMSUB`, `FMAND`) and writes a
cull flag into the w of the vertex's ST; in Luke's room every one of its batches then takes the clipping path. That
path is the field renderer's strip output with clipping 0xE00 later, with the flag read for each triangle
(`ILW.w vi15, 1(vi06)`; a culled triangle goes the way of a rejected one) and a few pairs moved: the native routine
takes both, telling them apart by the entry.

Some of these batches have garbage ST values with NaN bit patterns. The runtime's FMACs keep the SSE result in a NaN
lane (`fmacExact` only corrects underflow and overflow), so which NaN comes out of an ADD of two NaNs depends on the
operand order the compiler picked at that call site: the compiled code and the native routines give different NaN
payloads there (the real VU has no NaN; the interpreter, which turns such patterns into numbers, gives finite values).
`PS2X_VU1_NATIVE_VERIFY` and the local replay therefore count two NaN patterns as equal.

The lighting routine counts cycles as the compiled code does (the stalls where a handler reads what the dispatch or
its own set-up just wrote; the loops have none), so a run takes the same number of VU cycles either way. The
directional and point lights do not occur in Luke's room; a local test (`vu1-native-test`) runs the
stage on random batches and light lists of all five kinds, with the native routine and without, and compares
registers, Q and the divide in flight, cycle counts and VU memory: 0 differences in 100,000 cases (and it reports a
routine that loses a single cycle). There the native stage takes a sixth of the compiled code's host time.

Things the compiled code models that the native code has to keep:

- CLIP shifts into the *working* clip flags (`m_workingClip`); the visible ones follow 4 cycles later. A native
  routine that hands over must write both, or the next compiled CLIP shifts from a stale value.
- Some flag tests rely on that latency on purpose: after the `CLIP vf00` in 0x15E0's delay slot, `FCAND` at 0x16A8
  and `FCOR` at 0x16B8 still see the triangle's flags unshifted, `FCAND` at 0x16C8 sees them shifted.
- `FMAND` reads the MAC flags of the ADD/SUB four cycles before it (the edge test in each clipping loop).
- Q: the transform loop reads Q two cycles after a DIV (the previous vertex's Q) and seven cycles after (the new
  one); the native code counts pairs like the compiled code (the loop has no stalls).
- Upper and lower instructions of a pair read their registers before either writes (`SQ vf14` beside
  `MSUBx vf14` stores the old vf14).

- A divide waits for the one in flight (`DIV` after an `RSQRT` that is not done stalls); a read of Q does not wait,
  it takes the last finished result.
- `FCGET` reads the visible clip flags: the pre-pass reads each vertex's flags exactly four cycles after its CLIP.

MSVC does not inline the routines' small helper lambdas once a function is this large: each FMAC, load and store
was a call. `[[msvc::forceinline]]` on every helper took a third off the native routines' host time.

Measuring without the game: `PS2X_VU1_TRACE=<file>:<first field>:<fields>` records every VU1 run (its state and its
VU memory as changes), and a local tool (`vu1-native-test`, `vu1_replay`) replays one image's runs:
interpreted with the VU cycles counted per pc, or with and without the native routines, everything compared and the
CPU cycles counted. Over 30 fields of Luke's room (7,530 runs of the field image) the native routines run its
programs in a fifteenth of the compiled code's CPU time, with no difference in registers, memory or GS packets.

Speed in Luke's room, on an idle machine: 114 M EE cycles/s (39% of real time) without the native routines,
295 M (full speed, held there by the frame pacing) with them; the EE thread then waits a sixth to a third of the time,
depending on what else runs on the machine. What is left: the batch set-up (0x0138-0x03A8), the GS packet path
(`GifArbiter::submit`), the game's own EE code (`sub_001A4430`).

### Routines that keep the flags (2026-11)

The two strip outputs added last keep MAC and status exactly as the compiled code leaves them, not only the registers,
memory, packets and cycles: the sticky zero/sign bits of every FMAC accumulate in two vectors (`fmacV`, as
`vu1_recomp`'s fast segments do; the exact path adds U/O), and only the loop's last pass takes the full flags of its
final FMACs, the last one the flag pipeline has passed at the hand-over and the one still in it (pushed to the
compiled code's FIFO). Their entry checks only the registers they read before writing (vf02, vf28-vf31, and vf19/vf20
whose w the strip output stores as it is; vi01, vi09, vi10, vi14) and a DIV in flight that their own would wait for.

Checked with `native_fuzz.sh`: every recorded scene plus 40 perturbed copies of each run
(vertex words, the constants at 1012-1023, VF registers), the reference's outcome hashed with and without the routines
(`vu1_gpu_check --perturb --hash-out`): 0 differences over about 178,000 runs.

What the measurements showed (`vu1_gpu_check --repeat`, image `7c83...` of the battle trace): the compiled code's
per-pair overhead (stall checks, ready cycles, the budget test) costs little; the host time of these loops is the FMAC
emulation, and a first version that recorded each FMAC's flags in a ring (as `pushFmacFlags` does) was no faster than
the compiled code. With plain SSE operations the strip output ran 3.5 times faster, with `fmacF` and dead flags almost
as fast, with the sticky vectors about 1.5 times: 7c83's runs take 12% less host time (ee0b's 10%), the skinning loop
(42%) and the strip output (35%, before) being most of it. In the game that is about 1% of the EE thread in a battle,
below what the shared build host can measure (the same case varied by a quarter between rounds). The larger lever is
in `vu1_recomp`: about 65% of the FMACs in the generated code are the per-pair path's full `fmac` (exact flags pushed
to the FIFO), where the dead-flag analysis only reaches the fast segments.

### Loads and the interpreter

`vu1_recomp` used to keep loaded qwords unnormalized as the operand copy FMACs read (`gRawLoads`, from the Urban
Reign port, where FMACs alone consumed them). In the manor's garden the skinned renderer (`7c830d1530c39ac7`) clamps
vertex colours read from VU memory with `MINIi` (0x05B8-0x0600); some hold exponent-255 patterns (0xFFFFFFAE) or
denormals. SSE's `minps` returns the other operand for a NaN and keeps a denormal, where the VU treats them as a huge
value and 0: the gardener Pere, whose colours went that way, vanished up close. Found by running each image of the
spot in the interpreter in turn (`PS2X_VU1_RECOMP_SKIP=<hash,...>`) and then the replay's `diverge` mode, which steps
the interpreter pair by pair and stops the compiled code at the same cycle (first difference after 0x05E8). Loads are
normalized again (`VU1_RECOMP_RAW_LOADS=1` restores the old way), and the native routines normalize what they load:
`PS2X_VU1_VERIFY=obs` (compiled against the interpreter) then finds 0 differences in 49,152 runs there (27,416 before),
and the garden runs faster, as finite operands keep the FMACs off their exact path.

### VU cycles of the strip output

The strip output's native routine left what the compiled code leaves but took fewer VU cycles: 198,240 over the 1,425
runs of the field image in Luke's room, 9 a run on average in the manor's garden, where the in-game verify showed it.
The comparisons had not counted cycles as a difference; the replay's `compare` now does, and the routine is exact again
in both places (and `PS2X_VU1_NATIVE_VERIFY` in the game: 1,020,000 runs in the garden, 636,000 in Luke's room, 0.0
cycles apart). Found with the replay's per-pair profile (cycles and runs per pc, so the stalls show) and its counts of
pc transitions (edges the garden takes and Luke's room does not):

- The fan output's loop counted 10 pairs for each of its halves, which have 11 (0x1BC0-0x1C10) and 15 (0x1C18-0x1C88).
- The clipper's stalls were not counted: in each plane's loop, the `MULq vf14` and `MULq vf21` of an edge that crosses
  the plane read what the `MSUBx` pairs just before them wrote (one cycle each; the near plane's loop three, and two
  where both ends are outside, in 0x1690 reading the vf16 of its branch's delay slot).
- In the character renderer, an accepted triangle's first pair (0x2AC8 `MINIi.w vf12`) reads vf12.w three pairs after
  0x23B0 wrote it (a stall the field's code, one pair longer there, does not have).

The near plane (0x15E8-0x16A0) is crossed in the garden and never in Luke's room; the far plane's loop (0x16E8) in
neither, so its stall (0x1740, one cycle) comes from the same latency rule, unchecked against the compiled code.

With clang-cl the compiled code is fast enough that the native routines save less: they take about half its CPU time
in the replay (a tenth with MSVC); the skinning loop only a tenth less, as the compiled loop has no stall to model and
most of the time goes to the FMACs themselves (`fmacExact`, the exact path for operands near the ends of the range or
results that cancel, about a fifth of the skinned renderer's time).


### The skinning loop two vertices at a time (2026-11-10)

Host profile of the reference (compiled code with the native routines, `vu1_gpu_check --native --repeat`, every
image of a recorded scene): the strip output with clipping and the skinning loop are the two largest items, 18-20% and
13-18% of the VU1 time in Engeve, 18% and 12% in the first battle, 24% and 9% on the garden's bridge, and the skinning
loop alone 19-21% in a later fight (no clipped strip output there).

The skinning loop now has a second path, off by default (`PS2X_VU1_NATIVE_AVX2=1`: taken where CPUID and XCR0
report AVX2 with the OS saving YMM state; unset or `0` is the SSE loop as before, `verify` runs both on every pair). It takes two vertices in the two
128-bit lanes of 256-bit registers: the same operations in the same order per lane as the SSE loop, each FMAC with the
lean path's own test (`vu1_lean::productSum`, operands and result in the range where plain multiply and add under
round-toward-zero, FTZ and DAZ give the VU's bits). Nothing is stored before all of the pair's multiply-adds (the
four blended matrix rows, the position and the normal) have passed that test in every lane; a pair that fails it is left to the SSE loop, whose FMACs fall
back to the exact routine one by one. The eight stores of a pair go out in the SSE loop's order and with its cycle
(the vertex's first pair of instructions plus 30 for the second vertex), since each store first lets a running XGKICK
catch up to that cycle. The loop carries no state between vertices but the registers (the next vertex's stream words
and bone rows are loaded one vertex ahead, as the microcode does), so a pair is skipped only where its output (eight
qwords) overlaps what the lanes loaded ahead: the next vertex's five stream qwords or one of its bone rows (addresses
wrap at 1024 qwords). After two failed tries in a row the rest of the call stays on the SSE loop. The file is still
compiled for SSE4.1; only that one lambda carries `target("avx2")`, and the Windows object (clang-cl) holds YMM
instructions nowhere else.

Checked with `avx2_ab.sh` on the build host (AVX2): the 23 recorded scenes plus 10
perturbed copies of each run (399,344 runs), the outcome of each run hashed (registers, MAC/status/clip, VU memory,
GIF packets, end pc, VU cycles): the AVX2 path against the SSE path, and the compiled code alone against both
(without MAC/status, which the natives do not keep): no run differs. On the final default-off build a second pass (3 perturbed copies, another seed, 145,216 runs) compared the unset default, `=1`, `=verify` and the compiled code: no run differs.

Vertices on the AVX2 path (per 20,000 calls, `PS2X_VU1_NATIVE_LOG=1`): Engeve 1,614,000 of 1,616,440 (80 stops for
overlapping stores), the first battle 820,400 of 821,080, map sea_d17 825,840 of 826,120, the later fight 763,200 of
827,160 (8,840 stops on an operation outside the lean range, after which the rest of that call ran on the SSE loop).

CPU time of the whole reference per pass of a trace (`avx2_time.sh`: user CPU time at 200 passes minus at 1, smallest
of three alternating rounds; build host, clang 19, both sides the same binary):

| Scene | SSE loop, ms | AVX2, ms | |
|---|---|---|---|
| fight 231 | 10.85 | 10.10 | -6.9% |
| Engeve (heavy view) | 12.86 | 12.01 | -6.6% |
| first battle | 10.65 | 10.40 | -2.4% |
| garden bridge | 11.21 | 10.60 | -5.4% |
| sea_d17 | 11.81 | 10.95 | -7.2% |

The loop's own share of the samples went from 17.9% to 9.1% in Engeve and from 18.7% to 12.7% in the fight: 1.6 to
2.2 times faster, not more, because half of the lane work is the lean test itself (the masks cost about as much as the
arithmetic), and the loads of 2 x 16 bone rows and the eight stores stay scalar. This is VU1 time only (the EE thread
without MTVU, the VU1 worker with it); in the game it is a few percent of that thread at most.

The strip output with clipping did not get such a path. Its instruction profile is flat (the routine's 20% spread
over 183 clusters of addresses, the largest 2.8%), and the hot part is not a per-vertex loop: half or more of it is
the clipper's plane loop (per edge an FMAC for the distances, a DIV, the intersection and stores whose target and
cycle count depend on which side each end lies), over polygons of 3 to 7 vertices, and the accepted triangles take a
path that depends on the triangle before. Two edges or two triangles in two lanes would need both lanes to take the
same branches. What could still be saved there is scalar: the intersection's DIV and products for edges that do not
cross the plane (an estimated 3% of the VU1 time at most, with the stalls of 2026-11 to keep). The per-vertex loops
that would take the skinning loop's scheme directly are the strip pre-pass, the lighting and the vertex unpack.

### The clipper that fills a buffer

The Engeve and garden renderers (images 9c8f and 4598; 46 of the 481 captured images hold the code, 24 at 0x1510 and
22 at 0x15B8) do not kick a packet per strip. Their clipper at 0x1510 writes each triangle's vertices, four qwords
each, into a buffer at 0x319: the position in clip space, with z = 2048 on the first two vertices of a strip and 0
after, and the vertex's two attribute qwords. A triangle inside the view volume is copied, one outside a plane is
dropped, and the others go through the same six planes as the field renderer's clipper (the same instructions 0x10
later, except that the -z pass keeps z). The clipped polygon then goes out from its two ends alternately, each
vertex with attributes weighted by the barycentric coordinates the planes carried along. At 29 vertices, or at the
end of the batch, 0x1D20 calls the output subroutine (0x2778), which does the perspective divide and the kicks, and
comes back to 0x1510.

`fastBlock<kClipBufferKey>` is that code as a native routine: one entry (0x1510), the planes shared with
`fastBlock<kStripClipKey>`, everything else written from the listing. It has no stall anywhere outside the planes
(the program's NOP pairs sit exactly where a store would otherwise read a register too early), reads only vi10, vi11,
vi14 and the x of vf17 and vf19 from before, and leaves at the output subroutine's call, at the program's end or,
when a GIF packet is still being read or the budget is near, at the init, a triangle's head, a plane's edge or a
polygon round. It is off by default (`PS2X_VU1_NATIVE_ENTRIES` bit 32768; 65536 for the copy at 0x15B8, which no
recorded scene enters).

Checked against the compiled code on the 23 recorded scenes and perturbed copies of their runs, lean and exact, with
forced hand-overs: no run differs (numbers in the changelog). The VU1 reference's CPU time per pass drops by 16-18%
on the two Engeve scenes, 10% on Engeve's entrance, 12% on the garden bridge and 2% on the first battle.

It has no AVX2 path. With the routine on it is 4.5% of the reference's samples on Engeve heavy; 67% of that is the
x/y planes' edge loop, 8% the -z plane, 7% the polygon output, 7% the triangle's end. The hottest lines are the
planes' MADD/MSUB for the distances and the ADD whose MAC flags the edge test reads: one vec4 operation after
another, with a branch per edge. Only the polygon output's two attribute sums would pair up in 256-bit registers
(0.3% of the samples). What is left to save there is scalar and shared with the strip+clip routine: the x/y stage
picks its sign and component at run time for every operation.

The checks named for this step were `vu1_native_test` and `vu1_replay`. The first fuzzes only the lighting routine
and the second has no target in the Linux build, so the proof is `vu1_gpu_check` on the recorded scenes (the routine
on, off and the compiled code alone) and `PS2X_VU1_NATIVE_VERIFY=1` in the game: on Engeve heavy, Engeve's entrance,
the garden bridge and the first battle 7,792,000 runs were checked with none differing, 740,000 of them taken by the
routine. Regress against `baseline-linux-gf` passes 12 of 12 with the routine on and off; the first battle's 5 s
screenshot fails its first run on both sides.

### What a scalar speed-up of the clipper's planes gives

The x/y planes' MADD/MSUB lines are about 23% of the strip+clip routine's samples. Nearly all of that is
`vu1_lean::productSum`'s range test (some twenty SSE operations a call), not the choice of sign and component per
plane: with that choice made branchless (the sign xor-ed onto the product, the component picked by a mask) the
reference's time per pass moved by -0.6% and -1.3%, inside the +-2% two runs of one build differ by on the shared
host, and the change was dropped. Returning from `productSum` as soon as the range test passes (the zero-operand and
zero-result cases are looked at only when it fails; the predicate is the same) takes 3-4% off the garden bridge
and the 17:30 field scene and nothing measurable off Engeve, the fight and the first battle.


### AVX2 paths of the strip pre-pass, the vertex unpack loop and the lighting (2026-11-11)

Profiles of the VU1 reference with every native on (five scenes, `bench_profile.sh`) put the strip pre-pass at
7.7-16.5% of the samples, the lighting at 5.3-10.4% and the vertex unpack loop at 2.8-5.5%. Each got a second path
under the skinning loop's knob (`PS2X_VU1_NATIVE_AVX2=1`, off by default).

**Strip pre-pass** (0x1388-0x13F0, 13.3 of the routine's 16.4 points on the 17:30 field scene). A pass of the loop
is two halves of seven pairs, a vertex each; the ten FMACs of a pass read only the loop's constants (vf28-vf30,
vf25, and ACC, which every half starts with: vf31's xyw and vf26.z), the two vertices and the transformed vertex
before each (its clip vector is made a half later). `prepassPair` does them with the first half in the lower lane
and the second in the upper one, with `vu1_lean::productSum`'s test on the lanes each operation writes; the loop
then runs the pass's stores, loads, FCGET and CLIP at their cycles with those values. The second vertex is what the
first half's LQ loads: it is read before that half's SQ, which writes 12 qwords before it. A pass with an operation
outside the lean range, the batch's last half and the exact-FMAC build stay on the SSE loop. `verify` runs the SSE
pass and compares vf03, vf04, vf15 and vf16 with the pair's values. On the recorded scenes 99.7-99.95% of the passes
take the AVX2 path. Alone this path gave -3.7% on the 17:30 field scene and nothing measurable elsewhere: the
stores, loads and clip judgement of a pass cost more than its arithmetic.

**Vertex unpack loop.** A loop turns four vertices' qwords 2 (ITOF0) and 3 (ITOF0 times I) in place, with the
values a loop behind in vf12-vf23. `unpackBlocks` does the loops between the first and the last straight from
memory, a vertex (two neighbouring qwords) per 256-bit operation, while no XGKICK is copying a packet (the SQs then
only write), the batch plus a block either side fits VU memory without overlapping itself, and the block does not
cross the memory's end. The first loop keeps its exact MULi (vf16-vf19 come from before the routine), the last one
the registers and flags the routine leaves; the loop after the blocks gets vf16-vf19 from memory, which nothing has
written yet. 87-88% of the blocks take this path on the recorded scenes.

**Lighting.** The ambient loop (colour.xyz += vf04) and the final loop (colour = min(colour, 255) * M[1019]) are
both four vertices a pass with the next pass's colours loaded ahead. `lightColours` does all passes but the last
straight from memory, two vertices per operation, under the same conditions as the unpack loop (and the lean build
only: these loops' ADD and MUL are then the plain operations); the last pass finds its registers as the pass before
would have left them. The directional and point light loops are 0.2% and 0.4% of the samples and stay as they are.

Checked with `avx2_ab.sh` (`MODES="sse avx2 verify compiled"`, 3 perturbed copies of every run, seed 23): 23 scenes,
145,216 runs, none differ between the SSE path, the AVX2 path, the in-routine verify and the compiled code alone.
VU1 reference CPU time per pass, the build before this step against this one, both with `PS2X_VU1_NATIVE_AVX2=1`
(`avx2_time.sh 1000 5`; the host's A/A noise is about 2%):

| Scene | Before, ms | After, ms | |
|---|---|---|---|
| 17:30 field scene | 10.18 | 9.22 | -9.4% |
| Garden bridge | 8.07 | 7.39 | -8.4% |
| Engeve heavy | 8.46 | 8.10 | -4.3% |
| First battle | 8.03 | 7.32 | -8.9% |
| Fight 231 | 8.66 | 8.19 | -5.4% |
| Engeve entrance | 8.07 | 7.65 | -5.2% |

Not counted: whether a recorded scene has a block or batch that wraps around VU memory's end, or a packet still
being copied when these loops start (both take the SSE code). Not built or run on Windows.

The whole knob on the final build, `PS2X_VU1_NATIVE_AVX2=0` against `1` (skinning, clip-to-buffer strip, pre-pass,
unpack and lighting paths together; 1000 passes, 5 rounds, `PS2X_VU1_NATIVE_ENTRIES=0x9FFF`). The host ran other
sessions' jobs during this run (load average about 8 on 6 cores), so the absolute times are higher than in the table
above; the two sides alternate, so the change column is still comparable:

| Scene | Knob 0 ms/pass | Knob 1 ms/pass | Change |
|---|---|---|---|
| Resume 1730 | 11.13 | 9.11 | -18.2% |
| Garden bridge | 8.63 | 7.56 | -12.4% |
| Engeve heavy | 9.68 | 8.40 | -13.2% |
| Battle tutorial | 8.87 | 7.57 | -14.7% |
| Fight 231 | 9.62 | 8.39 | -12.8% |
| Engeve entrance | 9.18 | 7.79 | -15.2% |

A second comparison with 10 perturbed copies of each recorded run (seed 41; 36,304 recorded runs, 399,344 runs in all,
23 scenes): the SSE code, the AVX2 paths and the compiled code alone give the same registers, VU memory, GIF packets,
end pc and VU cycles in every run.

In the game (Linux build host, private exe from `relink_toa.py`, PCSX2 GS library D beside it):
`PS2X_VU1_NATIVE_VERIFY=1 PS2X_VU1_NATIVE_AVX2=1`, 90 s from each save state, every native run against the compiled
code. The counters are the last `PS2X_VU1_NATIVE_LOG` line of each run (one line per 20,000 calls). Fight 231 does
not call the strip pre-pass in this stretch (its strips go through the strip output routine).

| State | Runs checked | Differ | Pre-pass passes, AVX2 / SSE | Unpack blocks, AVX2 / SSE | Lighting vertices by AVX2 (ambient, end) |
|---|---|---|---|---|---|
| engeve-heavy | 2,578,000 | 0 | 28,705,507 / 132,617 | 17,041,642 / 2,557,898 | 73,278,160 each |
| garden-bridge | 2,018,000 | 0 | 38,739,852 / 21,160 | 23,047,219 / 3,192,272 | 98,557,964 each |
| battle-tutorial | 2,234,000 | 0 | 38,708,317 / 32,885 | 22,778,470 / 3,152,900 | 97,405,480 each |
| resume-1730 | 4,578,000 | 0 | 75,547,971 / 42,466 | 44,464,589 / 6,114,674 | 190,077,052 each |
| fight-231 | 3,006,000 | 0 | not called | 23,101,617 / 3,199,552 | 98,804,676 each |

The regression test against `baseline-linux-gf` passes 12 of 12 with the knob at 1 and 12 of 12 with it unset, each
with one case passing on its second run only: battle-tutorial with the knob at 1 (screenshot 5 s 31.6 % changed, limit
18.4 %), resume-1730 with it unset (the first run timed out in the queue for a game slot, the game did not run).

## Update 2026-11-15: AVX2 paths and clip-to-buffer entries on by default (a9)

The text above (the "off by default" remarks at lines 235 and 337 for the AVX2 paths, and at line 301 for the clip-to-buffer
entries) records the state when they were written. After packet-vu1combo3 (VC at or below A on all 11 PC scenes) the user
chose them on by default. `PS2X_VU1_NATIVE_AVX2` unset now means on where the CPU and the OS support AVX2 (`0` = the SSE
paths, `verify` as before), and the default `PS2X_VU1_NATIVE_ENTRIES` mask is 0x19FFF (the clip-to-buffer entries 32768 and
65536 added; the textured transform 8192 and the skinned lighting 16384 stay off). `PS2X_VU1_NATIVE_AVX2=0` with
`PS2X_VU1_NATIVE_ENTRIES=0x1FFF` gives the previous behaviour.

## Update 2026-11-18: projected strip and clipper pre-pass natives on by default (v1bc)

Two more native entries: the projected strip at 0x2778 (block 12, `PS2X_VU1_NATIVE_ENTRIES` bit 131072, counter `projected strip`) and the
clipper's pre-pass at 0x1390 (block 6, bit 262144, counter `pre-pass proj`). The default mask is now 0x79FFF (the 0x19FFF of the
update above plus both); `PS2X_VU1_NATIVE_ENTRIES=0x19FFF` gives the previous behaviour. Fuzz against the compiled code: 0 differ on 10
recorded scenes. vu1_replay, VU ms/field 0x19FFF -> 0x79FFF: plaza 1.260 -> 1.153, gchok 2.650 -> 2.518. PC packet-v1bc-1117, over-25
presents per 90 s run D / +12 / +12+6: gchok-1335 353 / 268 / 186, plaza-1341 51 / 43 / 34, with no clock dips and no time-stretch.

## Update 2026-11-18: skinned lighting native on by default (v1bf)
The default `PS2X_VU1_NATIVE_ENTRIES` mask is 0x7DFFF: the skinned lighting (16384) joins the defaults; the textured transform (8192) stays off. Fuzz against the compiled code on 11 recorded scenes 0 differ, fingerprint --det = refs, regress 12/12. Timing: PC A/B 0x79FFF vs 0x7DFFF on gchok + plaza in the next packet.
