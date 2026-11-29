# 010: Native FMV (Sofdec movies without the IPU)

## Status (handoff)

Milestone 2 (2026-11-02, `fmv-native`): the native player is built into `toa.exe` (clang-cl) and the Linux `toa`,
checked on the build host without the game, in the game on Linux (all 30 movies) and on the Windows PC. **It is the
default** from build 09:14/09:15 (2026-11-02), after the user's listening test ("Silakan jadikan native sebagai
default."); `TOA_FMV=ipu` still plays the movies through CRI's player and the emulated IPU, as a fallback. Linux
check of build 09:14 without `TOA_FMV`: "[fmv] movies: native player", the opening 4,440 of 4,441 shown; the
regression set (Linux baseline) 12 of 12.

- **Decision.** Dependency B: libmpeg2 0.5.1 (GPL-2.0-or-later), approved by the user ("Setujui semua", relayed by the
  coordinator, 2026-11-01). Pinned in `cmake/deps.cmake` to Debian's copy of the release archive (upstream's download
  page now answers 404): SHA-256 `dee22e89...61851871d4`, the value in Debian's `mpeg2dec_0.5.1-11.dsc`; the BLAKE2b
  matches Arch's PKGBUILD. Built from its C sources only (`src/fmv/libmpeg2/config.h`: no inline assembly, the same
  code with clang-cl, MSVC, gcc and clang). Benchmark below ("Dependency"): about 1 ms per picture with the colour
  conversion, a third of a millisecond slower than libavcodec, so B is kept.
- **Code** (`src/fmv/`, portable C++20, no Win32): `disc` (a file in a CVM inside the disc image), `sfd` (program
  stream demultiplexer, Sofdec header), `adx` (ADX decoder), `video` (libmpeg2 wrapper, the IPU's CSC into the strip
  layout), `player` (demultiplexer/audio thread, video thread, 4-frame ring, 1 s PCM ring, audio clock, status),
  `audio_out` (raylib stream), `sofdec` (the wrappers), `fmv_core.cmake` (libmpeg2 and the core, shared with the test
  tool). Hooks elsewhere: `src/main.cpp` 2 lines (`toa::fmv::install()` after `installOverlays()`),
  `src/CMakeLists.txt` and `cmake/deps.cmake` appended.
- **How it hooks in** (see "The native player" below): wrappers on 10 of the 11 entries (`mwPlyCalcWorkCprmSfd`
  stays CRI's). By default (`TOA_FMV=native`), `mwPlyCreateSofdec` returns a handle of its own (0x7FF0xxx0) and every
  call with it goes to the native player; CRI's handles and `TOA_FMV=ipu` run the original code. With the native
  player CRI's library is never started (from build 09:31): `mwPlyInitSfdFx` returns at once, so the Sofdec server
  procs never run and the IPU is not set up; `mwPlyFinishSfdFx` runs CRI's code only while CRI's own count of starts
  (0x006875B0) is above 0, that is with `TOA_FMV=ipu` or after a save state of it. Linux, build 09:31, without
  `TOA_FMV`: "[fmv] CRI's Sofdec library is not started", and no IPU access at all (no `[ipu]` line); the opening
  ended (4,316 of 4,441 shown, with 73 stalls of the loop on the loaded host) and its replay at the title started;
  S_101 1,361 of 1,367 (4 stalls), FE_000 364 of 364. `TOA_FMV=ipu`: S_101 through CRI's player and the IPU, all
  1,367 frames uploaded. `sofdec_test` checks both modes, a save state of the other mode and a work area too small. On the PC, `toa.exe`
  10:21 (logs in `build/pc-runs/fmv/`): a boot without `TOA_FMV` plays through the native player with the line above and
  no `[ipu]` line, AS_001 4,441 of 4,441 shown, 0 dropped, A/V 0.0 ms, 0 underruns, 0 stalls; S_101 1,367 of 1,367
  (latest 15.8 ms); `TOA_FMV=ipu` S_101 through CRI's player, 1,367 frames uploaded. `TOA_FMV_DUMP=<folder>` (`TOA_FMV_DUMP_EVERY=<n>`, default 30) writes every n-th uploaded frame as a PPM in
  either mode. `TOA_FMV_TEST=<NAME>` (test aid) plays that movie wherever the game starts one, so the boot's opening
  can stand in for any of the 30 (CRI's player too, when the name fits over the caller's string). Log lines start
  with `[fmv]`: which player starts each movie, and how it ends (native: decoded, shown, dropped, lateness against
  the audio clock, underruns; CRI's: seconds and frames uploaded).
- **Checked on the build host** (`fmv_tool`, see "Verification" below): all 30 movies decode completely (pictures =
  the Sofdec header's count, ADX samples = the ADX header's count, no invalid picture, A/V time stamp offset 0 ms in
  every file); audio bit-exact with CRI's own decoder (S_101's ring in guest RAM; ADXT's EE ring of a battle BGM), and with
  FFmpeg's formula (`--ffmpeg-adx 1`) bit-exact with FFmpeg's `adpcm_adx` (AS_001, S_101, FE_000), video within libavcodec's IDCT
  rounding (minimum PSNR 65.2-66.1 dB, largest difference 2-4); the CSC tables equal `csc_pixel` for all 2^24
  inputs; the player against a simulated game (60 Hz polls, fake clock, with and without an audio device, a 3 s
  pause) shows every frame once and ends on time; the wrappers themselves (`sofdec_test`: the movie module's call
  sequence on a fake guest RAM, stub tables and a fake audio device) pass all checks in both modes, and the frames
  they leave in the guest buffer equal the decode bit for bit.
- **In the game, Linux test setup (2026-11-02 00:23-00:45, `movies.py`):** native opening 4,432-4,440 of 4,441 frames,
  status 3 on time, 50/50 dumps bit-identical to the decode; it found that the game passes `mov:AS_001.sfd` (fixed:
  both forms taken). CRI's path (ipu) on the same host: real time, its 50 dumps match the native decode at the same
  frame (PSNR 58-66 dB, largest difference 6). The opening has no fade table; START ends it in either mode (see the
  START runs below). Audio (coordinator's decision A: a runtime null sink, `PULSE_SINK`, muted, stream checked on it, module
  unloaded): sound on, 0 underruns, but 109 dropped frames: the device took 2-4 periods at once. Fixed in `player.cpp`
  (the clock pulled gently toward the audio, the last pull counted from its start): 0 drops in every simulated pull
  pattern, picture -5.7 ms against the sound as heard. Null-sink reruns: build 00:47 (that fix) AS_001 33 dropped,
  S_101 2, FE_000 0, 0 underruns; build 03:35 adds clock and stall statistics to the end line: 186 dropped with 0
  snaps and 0 holds of the clock but 109 polls more than 50 ms apart (longest 135 ms; the host's load rose to 14 on 6
  cores), so the drops are the game's loop stalling on the loaded VM, the way Sofdec drops late frames, not the clock.
  The pull after such a stall was slow (distance to the audio up to 93 ms); build 03:42 lets the clock take up to
  0.2 s per poll and pulls 5x harder beyond 50 ms: in the simulation with stalls (`fmv_tool play --stall`) the
  distance stays at most 21 ms and the picture's mean lag in heavy stalls falls from 29 to 22 ms; bursts unchanged.
  In the game with build 03:42 (null sink, load about 5): AS_001 4,439 of 4,441 shown, 2 dropped with 2 stalls of the
  loop (longest 58 ms), 0 underruns, 0 snaps or holds; the 109 drops of the first run are gone. Every null-sink run:
  the game's stream on the null sink, the module unloaded after it, the desktop sink untouched.
  All 30 movies native in the game (audio off): each ended with frames shown = the Sofdec header's count, wall time
  = length, 581 of 581 dumps bit-identical (`match-dumps` first paired S_106's upload 900 with frame 896: frames
  896-900 of that still scene differ by 1 in 0.5% of the values and tie on the coarse grid; it now takes the frame
  nearest the upload number, and upload 900 is frame 900 exactly). Fades
  with index 9 poked: fade-out starts at frame 4,351 (= 4,441 - 90) in both modes. START 40 s into the opening (08:56-09:00,
  build 05:51): the game's skip flag (gp-0x6E04) reads 1, which the game sets for the opening (the memory card was
  blank, so no save is needed), and the movie stops at 40.3 s natively and 40.4 s with CRI's player; with the flag
  set to 0 first, the movie plays on in both modes (`movies.py --skip-flag`). An earlier version of this file said
  that START cannot skip the opening at boot. That came from a misread log: the START runs of 00:36 and 00:38 had
  stopped at START as well (native 1,367 shown, CRI's after 45.6 s). CRI's player on S_101, FE_000, AS_003: the same frame counts.
- **On the Windows PC** (2026-11-02, build 06:28, GTX 1650, run unattended by the PC's session; summary in
  `build/pc-runs/pc-summary-2026-11-02.md`, logs and dumps in the skill's `state/pc/`):
  - Opening, native: 4,440 of 4,441 frames shown, 1 dropped at the one stall of the game's loop (54 ms), A/V offset
    0.0 ms, 0 underruns. Its 50 dumps are bit-identical to the decode; from upload 2,250 on, each dump is one frame
    ahead of its upload number, which is that drop.
  - Opening, CRI's player: its 50 dumps match the decode at the same frame (PSNR 58.2 dB or more, largest
    difference 6), as on Linux; 4,441 frames in 153.6 s.
  - START at 60 s stops the opening natively (1,279 shown), the same as on Linux.
  - FE_000: 364 of 364 frames.
  - S_101: 1,357 of 1,367, with 10 dropped at 9 stalls of the game's loop (polls more than 50 ms apart, the longest
    77 ms). On Linux (null sink, 09:00-09:12) S_101 shows 1,367 of 1,367 natively with no stall, and CRI's player
    uploads all 1,367, twice (build 09:06 also counts its stalls: 0). A native rerun with one stall of 95 ms (host
    load 4.8) dropped 2. The drops follow the stalls, not the player: when a stall leaves two frames due at one poll,
    the older one is skipped, as Sofdec does, so the picture stays on the sound. CRI's stop line now gives the same
    stall figure, so a rerun of S_101 in both modes on the PC can show whether the stalls come back.
  - The regression set: 12 of 12 (build 06:28).
- **The user's listening test** (Windows PC, the opening, with a game (Valorant) loading the CPU and GPU in both runs;
  logs `state/pc/listen-native.log` and `listen-ipu.log`):
  - Native: steady, no stutter. 4,441 decoded, 3,942 shown, 499 dropped under the load (264 stalls of the game's
    loop over 50 ms, the longest 271 ms), at most 106 ms late, A/V offset 0.0 ms, 0 underruns, 4 snaps of the clock.
  - CRI's player: very slow, at times stuttering. It stopped after 173.7 s, against 153.6 s without the load (13%
    slower).
  - The loudness was enough, and the same in both runs.
  - The native player keeps the movie's time and drops frames; CRI's player slows down with the emulation. On the
    user's word ("Silakan jadikan native sebagai default.") native became the default.
- **Not checked:** A/V sync with an instrument (only by ear); S_101 in both modes on the PC (optional, below).
- **Next steps.** (1) Optional: S_101 in both modes on the PC (step 3, the last two runs; build 09:06 or later), to
  see whether the PC's stalls repeat. (2) Optional: SIMD for the CSC (0.55 ms of the 1 ms). (3) Open points at the
  end.
- **Tools** (local, `fmv-native/`): the Python scripts of milestone 1 and `tool/` (`fmv_tool`, built
  natively on the build host); usage in its `SKILL.md`. Their `state/` holds game data and stays local.

How the game plays its movies today, measurements of the emulated path against a native decoder, and the design
for decoding the movies natively (milestone 1: analysis and a local prototype; nothing in `src/` or `runtime/`
changed). Local tooling: `fmv-native/` (not in the repository).

## The movies

`TO7MOV.CVM` holds 30 `.SFD` files (784 MB). The executable names 33 (`mov/AS_001.sfd` ... at 0x005734C0;
`ss0000`, `AS_010` and `ep02_005c` are not on the disc). All are MPEG-1 program streams of 2,048-byte packs:

| Stream | Contents |
|---|---|
| 0xE0 | video, 512x448, 4:2:0 |
| 0xC0 | CRI ADX: type 3, 18-byte frames, 4 bit, stereo, 48,000 Hz, cutoff 500 Hz (coefficients 7400, -3342; FFmpeg rounds to -3343), version 4, not encrypted |
| 0xBF | private stream 2: Sofdec header (`SofdecStream`, version bytes `02 1A`, file name and a date, e.g. `as_001  .sfd200607`) |
| 0xBE, 0xBB, 0xB9 | padding, system header, end |

| Files | Video |
|---|---|
| `AS_001`-`AS_008` | MPEG-2 MP@ML, 30.000 fps |
| `AS_009`, `S_101`-`S_109` | MPEG-2 MP@ML, 29.97 fps |
| `FE_000`-`FE_009`, `EP02_005B`, `EP02_005D` | MPEG-1, 30 fps (variable bit rate) |

`AS_001` (the opening, 149 s; in the runs below it plays at boot before the title screen, and again after some
minutes at the title; the movie after NEW GAME of finding 005 was not identified): 4,441 pictures (I 327, P 1,215, B 2,899), all progressive frame pictures (no field
pictures, no repeat_first_field), 327 GOPs, intra DC precision 10 bits, 4.5 Mbit/s maximum, VBV 1,441,792 bits.
Within the file, audio leads video by -0.14 to +1.14 s.

Title screen (PC checklist of 2026-11-06, triaged on the Linux host): the title's background is map 648 `title`, a 3D
scene drawn by the GS, not a movie; no movie is playing while the menu is up. The two short `AS_001` runs in the user's
log (142 and 66 pictures, 0 dropped, 0 underruns) are the opening and its replay at the title, each ended by the
player's START (the game calls stop). The cyan and magenta speckles on the floor and shelves appear alike with
`TOA_FMV=ipu` (CRI's player) and with `TOA_FMV=native`, and with PCSX2's GS and `native-vk`: not a movie, decoder or
renderer fault. State: `build/states/title-menu.state` (game data, local only).

## How a movie plays now

**Main executable** (movie module, CodeWarrior code): `0x002AE030(fname)` starts a movie (called from
0x0011A050 and 0x002B0334); `0x002ADDC0` runs once per game frame; `0x002ADF80` stops; `0x002AD3D0` fades in and
out by movie frame number (`movie fade in start! [movie frame:%d/fade time:%d]`); `0x002ADBC0` uploads a frame.
It calls 11 functions of the SFD overlay directly (the overlay segments are part of the executable's link):

| Address | Function (from its error strings) | Use |
|---|---|---|
| 0x0065D240 | `mwPlyInitSfdFx(iprm)` | iprm at 0x005F6470: refresh 59.94 Hz, 1, 1; sets up the Sofdec server (0x0065D3F8 names `MWSFSVR_VsyncThrdProc`, `MainThrdProc`, `IdleThrdProc`) |
| 0x0065A158 | `mwPlyCalcWorkCprmSfd(cprm)` | cprm at 0x005F6490: file type 1 (SFD), 6,000,000 bit/s, 512x448, 1 frame in the pool, buffer format 1; the game `malloc`s the size (0x0032AAB0) into cprm+0x18/+0x1C |
| 0x0065B0B0 | `mwPlyCreateSofdec(cprm)` | handle kept at gp-0x58BC |
| 0x0065DE50 | `mwPlyStartFname(ply, fname)` | e.g. `mov:AS_001.sfd` (the executable's strings read `mov/`) |
| 0x0065BE50 | `mwPlySetFrmSync(ply, 0)` | |
| 0x0065C008 | `mwPlyGetCurFrm(ply, frm)` | frm: 0x90 bytes; the game reads +0x00 (buffer, 0 = no frame yet), +0x0C (512) and +0x10 (448) |
| 0x0065C928 | `mwPlyRelCurFrm(ply)` | after the upload |
| 0x0065F318 | `mwPlyGetStat(ply)` | 2 playing, 3 ended, 4 error: 3 and 4 end the movie, as does START when the movie may be skipped |
| 0x0065CB80 | the movie's frame count: tail call to 0x0065D078, which returns +0x0C of the 20-byte entry `(ply+0xB8) % 8` at ply+0xC0 (one per file; ply+0xB8 is the current frame's file number, frm+0x30), the Sofdec header's count | the debug line `total frame %d`; fade-table entries below zero count back from it |
| 0x0065B630 | `mwPlyDestroy(ply)` | |
| 0x0065D5F8 | `mwPlyFinishSfdFx()` | destroys what is left (calls 0x0065B630) and ends the server |

**The per-frame call** `0x002ADDC0` loops until it has a frame: `mwPlyGetCurFrm`; no frame: `0x001E18C8` (one
display frame), `mwPlyGetStat` (3 or 4 end the movie; so does START when the byte gp-0x6E04 is set (the game sets it for the
opening), or the word at 0x00615670 is, or bit 0 of byte 0x3BC of the structure at gp-0x5CE8), again. With
a frame: upload, `mwPlyRelCurFrm`, the game's own count of shown frames (gp-0x58B4) + 1. The fades (`0x002AD3D0`) compare
that count with the movie's fade table (pointer at `0x00539680 + 4 * movie`, 12-byte entries: start in fields, type,
fade time as a float); an entry below zero counts from the end: frame count + entry / 2, taken only while the status
is 2. The handle at gp-0x58BC is used by these five functions only, and only passed on, never read through.

**Frame format.** `0x002ADBC0(buf, w, h)` builds a DMA chain at 0x005F64C0 of 32 GIF IMAGE transfers, one per
16-pixel column (TRXREG 16x448, TRXPOS x = 0, 16, ... 496), each a `ref` tag to `buf + n * h * 64`: the frame is
512x448 RGBA32 stored as 32 vertical strips of 16x448 pixels (macroblock columns), written straight into the frame
buffer. Alpha is 0x80 everywhere: the decoder sets the IPU thresholds to TH0 = TH1 = 0 (`SETTH`), and
`csc_pixel` in `runtime/ps2xRuntime/src/lib/ipu/ps2_ipu.c` then gives 0x80.

**SFD overlay** (GCC 2.96, SCE 3.0.2, built 1 March 2005): MWSFD 3.50 (`mwPly*` API) over SFD 1.958, MPS 1.924
(program stream), MPV and M2V 1.958 (video), SFH 1.19, SFX 2.29 (frame conversion), CFT 1.72, SUD 0.05, and Sony's
libmpeg and libipu linked inside the video decoder (`sceMpegGetPicture` core 0x00684AC8, `sceMpegCreate`
0x006846C8, `_sceMpegSliceA0` 0x00683278). Decoding runs on an EE thread of priority 1 (entry 0x001E06A8) that calls
into the Sofdec server. The call chain to the picture decoder is 0x0066C550 ->
0x0066CAB0 -> 0x0066D2E0 -> 0x0066F758 -> 0x00672E68 -> 0x00685368 / 0x006853B0 -> 0x00684AC8.

**IPU use** (`PS2X_IPU_TRACE`, `PS2X_IPU_STATS`, the whole of `AS_001`): `BCLR`, `SETIQ`, `SETVQ`, `SETTH(0, 0)` at
the start; per picture about 3 `BCLR`, 850 `FDEC` (headers and fixed-length fields), 2,670 `VDEC`, 610 `BDEC` (one
per coded macroblock, RAW16 output, 768 bytes, to the scratchpad at 0x1800 through fromIPU) and one `CSC` of 896
macroblocks to RGB32.
toIPU takes the bitstream from EE RAM (chain mode). Motion compensation is EE code (libmpeg). Audio: the 0xC0
stream goes to CRI ADXT and the IOP's ADX driver, which plays it through the SPU2; Sofdec takes its clock from the
ADXT playback time.

**The runtime's libmpeg HLE** (`runtime/ps2xRuntime/src/lib/Kernel/Stubs/MPEG.cpp`) serves Sony's `sceMpeg*` API
for games that link libmpeg in the main executable and feed it PSS streams (`sceMpegDemuxPss*`). Here libmpeg sits
inside CRI's decoder in an overlay, gets its bitstream from CRI's demultiplexer through libmpeg callbacks, and is
driven macroblock by macroblock, so that HLE does not apply. Its FFmpeg wrapper (`MpegFfmpegDecoder`) and
frame writer could be reused.

## Measurements

The emulated path, from a boot with `PS2X_IPU_STATS=1` (`build/bin-o2/toa.exe`, below-normal priority, the machine
busy with four other `toa.exe` and builds); the native decoder, FFmpeg's libavcodec (`ffmpeg -benchmark`) on the
same machine:

| | Per picture |
|---|---|
| IPU emulation, host time of the commands (4,438 pictures) | 12.3 ms: `BDEC` 5.4, `CSC` 5.3, `VDEC` 1.1, `FDEC` 0.3 |
| libavcodec MPEG-2 decode, one thread, CPU time | 0.98 ms (4.36 s for 4,441 pictures) |
| libavcodec decode and conversion to RGBA, one thread, CPU time | 1.25 ms |
| ADX decode | negligible: 24.6 s in pure Python for 149 s of audio |

The game took about 383 s to show the 148 s of video (11.6 pictures/s) on that machine. A host profile of the EE
thread during the movie (`host-profile`, 40 s): waiting 19 %, IPU emulation 17.5 %, guest memory access 16 %,
dispatch and scheduler 16 %, SFD overlay code 13.7 %, IOP and SPU2 7 %, main executable 4.6 %. Most of the memory
and dispatch time is the recompiled Sofdec and libmpeg code, so the decoder costs the EE thread well over half of its
busy time, against about 1 ms per picture on a host thread natively.

**Pictures.** Seven screenshots of the game during the opening, each against every frame of the native decode
(`match_frames.py`: the 640x480 client area scaled back to 512x448): every one found its frame (980, 1090, 1155,
1215, 1280, 1348, 1436) with RGB PSNR 34.8 to 44.1 dB and SSIM 0.972 to 0.992; what differs is the window scaling.
Not checked yet: bit-exact equality of the decoded frame buffer (needs a dump of the frame at `frm+0`).

**Audio.** The native ADX decoder (`sfd_probe.py`, 60 lines) gives the same samples as FFmpeg's `adpcm_adx` for
`AS_001`, `S_101` and `FE_000` (0 of 14.3 million differ). Against the game's output (`PS2X_AUDIO_DUMP`) the movie
starts 18.07 s into the dump; 100 ms windows once a second for 120 s match with median correlation 0.99 and gain
1.00 +- 0.02 (one window at +96 s does not match: a dropout). The emulated output runs 271 ppm slow against the ADX
timeline (13 samples a second); the residual after the gain (median 17 dB) comes from that drift within a window.

## Integration design

### Where to intercept

| | Intercept | Removes | Keeps | Verdict |
|---|---|---|---|---|
| A | the 11 `mwPly*` functions above (player level) | IPU, Sofdec and libmpeg on the EE, ADX streaming over the IOP and SPU2 for movies | the game's movie module, its fades and its frame upload | chosen |
| B | libmpeg's picture decode in the overlay (0x00684AC8) | IPU and motion compensation | CRI demux, timing and the ADX path | bitstream arrives through libmpeg callbacks and SJ ring buffers, decode runs per macroblock count; more coupling, keeps most EE cost |
| C | IPU commands (status quo, faster emulation) | nothing | everything | not native |

A replaces a narrow, documented-by-strings API used from one module, and the game sees the same results: a frame
buffer in its own memory, a status, a frame number.

### The native player

As built in milestone 2 (`src/fmv/`):

- **Install.** `toa::fmv::install()` after `installOverlays()` puts wrappers into the SFD overlay's function table
  (`g_ps2RecompiledFunctionTable_sfd`, `(address - 0x0064B8C0) / 4`) for 10 entries and keeps the originals;
  `mwPlyCalcWorkCprmSfd` stays CRI's (the game allocates the work area that size). `mwPlyInitSfdFx` and
  `mwPlyFinishSfdFx` reach CRI's code only with `TOA_FMV=ipu` (see "How it hooks in"). Only the entry slots change: the resume entries further into those functions keep the original code.
- **Routing.** The EE scheduler may unwind a guest function midway and resume it later from the function table, so a
  wrapper can pass a call on to the original function only as its last act; it cannot call CRI's Create and then
  decide. The choice is therefore made in `mwPlyCreateSofdec`: by default (`TOA_FMV=native`) it returns a handle of
  its own (0x7FF00000 + serial * 16: above RAM, never one of CRI's) when the work area holds a frame, and every later call with
  that handle goes to the native player. A work area without room for a frame gets a native handle without a player
  (status 4: the game ends the movie), or CRI's Create when a save state of `TOA_FMV=ipu` left CRI's library
  started; with `TOA_FMV=ipu`, CRI's code runs. CRI's Create never runs
  for a native movie, so the whole work area (cprm+0x18, size cprm+0x1C) is free: the frame buffer is its first
  917,504 bytes (64-byte aligned). A movie that fails later reports status 4 and the game ends it as on a Sofdec error.
  All 30 movies decode completely offline, so that path should not be taken on this disc.
- **File.** The name the game passes, `mov:AS_001.sfd` (CRI's device form; the executable holds `mov/AS_001.sfd`,
  and both forms are taken), is looked up (upper case) in `TO7MOV.CVM`'s inner ISO9660 root and read from the user's
  disc image (`PS2Runtime::getIoPaths().cdImage`) with its own file handle, in 256 KB reads, as far as the PCM ring
  and the video queue allow; the guest's CD state is not touched.
- **Demux and audio.** Pack and PES parsing (MPEG-1 and MPEG-2 headers), stream 0xE0 to the video queue, 0xC0 to the
  ADX decoder, the private stream 2 header to the frame count. PCM (1 s ring) goes to a raylib audio stream of its own
  (48 kHz stereo, unity gain), so `SetMasterVolume` and `PS2X_AUDIO_MUTE` apply as to the SPU2 output.
- **Video.** A thread decodes the elementary stream with libmpeg2 and converts each picture with the IPU's CSC
  (tables equal to `csc_pixel`) into the strip layout, into a ring of 4 frames.
- **Clock and sync.** The frames the audio callback has taken, less 1,024 frames of device latency, interpolated up
  to the next callback; a movie without audio, or once its audio has ended or the device takes nothing for 0.5 s, runs
  on the steady time between the game's polls. A frame is due at (its video time stamp - the first audio time stamp)
  + the sum of the durations before it (fields * frame period / 2). `mwPlyGetCurFrm` copies the newest due frame into
  the guest buffer and drops older ones, as Sofdec skips late frames; otherwise it returns no frame. The first frame
  waits for the first audio packet, which fixes the offset (0 in all 30 files).
- **Status and frame count.** 1 until the first frame is taken, 2 while playing, 3 once the last frame's display time
  has passed and the audio has drained, 4 on an error. 0x0065CB80 returns the Sofdec header's frame count (the
  decoded count without one), so fades counted from the end start where CRI's player would start them.
- **Pause and states.** No poll for 200 ms (window inactive, debugger): the audio holds and the clock stops. A handle
  of the native kind that this session did not make (a save state taken during a native movie) reports status 3, so
  the game ends that movie. A new Create ends a native movie left behind.
- **Scheduler.** No change: `ps2xIpuActiveRecently()` lets late vblanks catch up while the IPU decodes; a native movie
  keeps time by its audio clock, whatever the vblanks do.

The IPU emulation stays: CRI's path, and nothing else in the game is known to use it.

### Verification

Every movie in both modes: the frame of the guest buffer against the native decode (bit-exact or a PSNR bound), the
fade frames, the END status and the frame count, START to skip, the audio offset of the native stream against the
video PTS (within one frame), and the regression set.

**1. Decoding, offline** (`fmv_tool decode <iso> all`, build host, 2026-11-02; `state/decode-all.txt`): all 30
movies decode completely. For each: pictures = the Sofdec header's count (AS_001 4,441 ... AS_009 13,140), no
invalid picture, no byte skipped by the demultiplexer, ADX samples = the ADX header's count, prediction coefficients
7400 and -3343 (FFmpeg's formula at the time; CRI's is below), first video and first audio time stamp equal (offset 0 ms), first displayed picture an I picture.
Against FFmpeg 8.0.1 (`compare-yuv`, `-fps_mode passthrough`; FFmpeg's constant-rate output repeats frames where
FE_000 and S_101 repeat time stamps): AS_001 4,441 frames, PSNR min 66.0 / mean 68.0 dB, largest difference 4;
S_101 1,367 frames, 66.1 / 68.8 dB, 2; FE_000 (MPEG-1) 364 frames, 65.2 / 69.1 dB, 2 (IDCT rounding: MPEG decoders
are not bit-exact with each other). Audio, with FFmpeg's formula: identical samples on all three (FFmpeg decodes a few samples past the
header's count, the native decoder stops at it). `csc-check`: the CSC tables give `csc_pixel`'s result for all
16,777,216 Y'CbCr values.

**ADX against CRI's own decoder.** CRI's EE decoder (ADXF/PS2EE 7.30) differs from FFmpeg's `adpcm_adx` in two
places, found by iop-native (Task 2) and taken over as the default of `src/fmv/adx`: a sample is
`clamp(d * (scale + 1) + ((c1 * s1 + c2 * s2) >> 12))` (FFmpeg: `d * scale`), and the coefficients are truncated.
Their derivation is SLUS 0x1DA118 (`(cutoff, rate, &c1, &c2)`, called through 0x1ED740 by `ADXB_DecodeHeaderAdx`):
in single precision, `s = sqrt(2)`, `a = s - cos(cutoff * 2pi / rate)` with 2pi as 0x40C90FDA, `b = s - 1`,
`c = (a - sqrt((a + b) * (a - b))) / b`, then `c1 = (c + c) * 4096` and `c2 = -c * c * 4096` by `cvt.w.s` (toward zero).
`AdxDecoder::coefficients` follows it step by step. Every ADX stream on the disc has a cut-off of 500 Hz:

| Rate | Streams | CRI | FFmpeg |
|---|---|---|---|
| 48,000 Hz | the movies (`TO7MOV`), `TO7BGM` (136), `TO7EV/SE.AFS` (611 mono, 230 stereo), `TO7BTL/BTL.AFS` (27), `TO7ROOT/BTL.AFS` (251) | 7400, -3342 | 7400, -3343 |
| 24,000 Hz | `TO7BTL/BTL.AFS` (1,985), `TO7ROOT/BTL.AFS` (1,761), mono battle voices | 6687, -2729 | 6688, -2730 |
| 22,050 Hz | `TO7EV/SE.AFS` (184, mono) | 6569, -2634 | 6569, -2634 |

For these the result is the same in double, in single precision rounding to nearest (the host) and toward zero (the
EE); over cut-offs 1-2,000 Hz at nine rates 242 of 18,000 pairs differ by one unit between the three. Checked with
`fmv_tool match-pcm` (runs of 32+ equal samples of the decode found in a dump): S_101 through CRI's player
(`movies.py S_101 --mode ipu --ram-at 15 30`, Linux, build 13:36): in the guest RAM at 15 s and 30 s each channel's
ring (8,288 samples, stream time 13.4 s and 28.3 s) equals the decode with CRI's formula, none with FFmpeg's; the
battle BGM `TOA_SFXBGM_B012.ADX` in ADXT's EE rings (iop-native's `battle-2-eering-A/B.pcm`): 8,192 of 8,192 samples
per channel with CRI's formula, none with FFmpeg's; a 24,000 Hz battle voice, `TO7BTL/BTL.AFS#179`, in the rings of
two save states (`fmv-native/ee_rings.py` lists PS2RNA's voices and writes their rings): 8,192 of 8,192 samples in
`battle-2` (stream samples 207,584 to the end) and in `stuck-deci2` (from 188,416) with CRI's formula, none with
FFmpeg's. At the end of a stream CRI's decoder writes the last frame whole: its 12 samples past the header's count
were in the ring too (`AdxDecoder` stops at the count). Not checked against CRI: the 22,050 Hz streams. No save
state plays one, nor did 238 maps warped to (`rna_watch.py` over `warp.py --settle 8`, map ids 1-247, 2026-11-05:
voices at 48,000 and 24,000 Hz only); they are probably event sounds. Their coefficients are the same with every
rounding, so only the decoder's rate-independent part, checked at the other two rates, decides their samples.

**2. The player against a simulated game** (`fmv_tool play`: one frame and one status call per 1/59.94 s of a fake
clock, an audio device taking 512 frames per 512 samples of fake time with 1,024 frames of latency):

| Run | Frames shown / dropped | Status 3 at | Lateness against the clock | Underruns |
|---|---|---|---|---|
| AS_003, no audio device | 1,241 / 0 | 41.375 s (the video's 41.37 s) | max 14.7 ms, mean 5.9 ms | - |
| AS_003, audio | 1,241 / 0 | 41.425 s (after the audio's 41.42 s) | max 14.7 ms, mean 7.0 ms | 0 |
| FE_000, audio, no polls from 5 to 8 s | 363 / 1 | 14.965 s (12.15 s + the pause less 0.2 s) | max 173 ms (the frame after the pause) | 0 |

The audio holds 200 ms after the last poll, which is the 0.2 s the clock moved during the pause and the frame dropped
after it. A lateness below one poll interval is the polling's granularity, not drift.

**2b. The wrappers** (`sofdec_test`, real time, 59.94 Hz polls as 0x002ADDC0 makes them): native EP02_005B 157 of
157 frames, status 1 -> 2 after one display frame -> 3 at 5.24 s (its video is 5.23 s), frame count 157; native
with a fake audio device and `TOA_FMV_TEST=FE_002` over `mov/AS_001.sfd`: 161 of 161, status 3 at 6.01 s (its audio
is 6.00 s); frame records point at the work area's 64-byte-aligned start, 512x448, and are zeroed while there is no
frame; the dumped frames (`TOA_FMV_DUMP`) match the decode with 0 differing values; a destroyed or unknown native
handle reports status 3, no frame and no count; CRI's handles and every call with `TOA_FMV=ipu` reach the original
functions; `TOA_FMV_TEST` writes `mov/S_101.sfd` over `mov/AS_001.sfd` for CRI's player and leaves a longer name.

**3. In the game** (Windows PC; run on 2026-11-02 except the listening, results under "Status"; from the repository root with the build fetched from the host;
`$env:BOOT_TEST_EXE = 'build\bin-clang\toa.exe'`). The opening (AS_001) starts about 20 s after boot.

```powershell
$S = "tools/local/fmv-native/state"
python tools\local\boot-test\boot.py 200 TOA_FMV=native TOA_FMV_DUMP=$S/dump-native TOA_FMV_DUMP_EVERY=90
python tools\local\boot-test\boot.py 420 TOA_FMV=ipu TOA_FMV_DUMP=$S/dump-ipu TOA_FMV_DUMP_EVERY=90
python tools\local\boot-test\boot.py 90 TOA_FMV=native PS2X_PAD_SCRIPT=60:start:0.3
python tools\local\boot-test\boot.py 120 TOA_FMV=native TOA_FMV_TEST=S_101
python tools\local\boot-test\boot.py 60 TOA_FMV=native TOA_FMV_TEST=FE_000
python tools\local\regression-test\regress.py --exe build\bin-clang\toa.exe
python tools\local\boot-test\boot.py 120 TOA_FMV=native TOA_FMV_TEST=S_101
python tools\local\boot-test\boot.py 120 TOA_FMV=ipu TOA_FMV_TEST=S_101
scp -r $S/dump-native $S/dump-ipu <build-host>:toa/port/tools/local/fmv-native/state/pc/
```

Then the logs of these runs (the five newest `boot-test\state\boot-*.log`) to the same folder. On the build host:
`fmv_tool match-dumps <iso> state/pc/dump-native` (expect 0 differing values: the guest buffer holds the decode) and
`.../dump-ipu` (CRI's frames against the native decode: expect a PSNR like the 65 dB above if the IPU's IDCT is
close, and the same colours). From the logs: `[fmv] mov/AS_001.sfd: native player (... sound on)` and the `ended:`
line (dropped frames, lateness, underruns), the fade lines (`movie fade in start! [movie frame:...]`, if the runtime
logs the game's debug output) in both modes. The person at the PC watches and listens to the first two runs (the opening, from about
20 s after start, 2.5 min each; the second is CRI's player, for comparison): the voices and music start with the
picture and stay with it to the end (lips, cuts on the beat), no stutter, clicks, gaps or echo (an echo would mean
both players' sound), the same loudness in both runs; if the sound runs early or late, roughly by how much (a frame is
33 ms). (START at 60 s ends the boot's opening in both modes: the game makes the opening skippable.) The last two runs
(added after the first PC runs) compare S_101 in both modes: each stop line gives the game loop's stalls over 50 ms.
The regression set
(no movies; CRI's path is unchanged, the wrappers only pass its calls on) should match its baseline. The two
`TOA_FMV_TEST` runs cover the other kinds of movie on the PC's GPU: S_101 (MPEG-2 at 29.97 fps), FE_000 (MPEG-1).

**4. Every movie in the game** (Linux test setup of finding 012, once it runs; also on the PC with the skill copied):
`python3 tools/local/fmv-native/movies.py --mode native --dump` plays each of the 30 in the opening's place, stops
the game when the movie ends and lists per movie the player, the end (ended / stopped / error), frames shown and
dropped, lateness and wall time against the length, then matches the dumps against the decode; `--mode ipu` does the
same through CRI's player (the movies whose name is longer than `AS_001`'s, `EP02_005B` and `EP02_005D`, play the
opening there).

## Dependency (decided: B)

Demux, ADX and CSC need no library. The MPEG-1/2 video decoder does:

| | Library | Licence | Size | Build | Measured |
|---|---|---|---|---|---|
| A | FFmpeg 7.1 prebuilt DLLs, as `runtime/ps2xRuntime/CMakeLists.txt` already names (`System233/ffmpeg-msvc-prebuilt` `n7.1-241205` LGPL, `PS2X_ENABLE_FFMPEG`) | LGPL-2.1+ | five DLLs (avcodec, avformat, avutil, swresample, swscale), size not checked | none; the ExternalProject has no `URL_HASH` today, a pin with SHA-256 is needed | libavcodec: yes (above) |
| B | libmpeg2 0.5.1, source tarball, static | GPL-2.0+ (fits GPL-3.0-or-later) | about 0.1-0.2 MB of code (estimate) | a small CMake target; MSVC builds the C code only (its SIMD is GCC inline assembly) | no |
| C | FFmpeg 7.1 source, static, only `mpeg1video`/`mpeg2video` | LGPL-2.1+ | about 1-2 MB (estimate) | `configure` under MSYS2 or bash, with nasm for SIMD, also for the clang-cl build | libavcodec: yes |
| D | none: own picture, slice and motion compensation layer over the IPU's VLC, IDCT and CSC in `ps2_ipu.c` | GPL | small | none | no; most code to write and verify |

Recommendation in the hand-over: B, pinned in `cmake/deps.cmake` with its SHA-256 like the other dependencies,
measured against the libavcodec numbers before it is kept; A if libmpeg2 turns out too slow or does not build with
clang-cl. The user approved B (2026-11-01). It builds with clang-cl (the Windows exe) and gcc/clang (Linux, the test
tool and finding 012's build) from the C sources alone, and is fast enough:

| Per picture, one thread, build host (Ryzen 9 9950X VM) | ms |
|---|---|
| libmpeg2 0.5.1, portable C, gcc -O3: AS_001 (all 30 movies) | 0.40 (0.23-0.47) |
| the IPU's CSC into the strip layout, scalar C++ | 0.57 (0.51-0.57) |
| libavcodec (FFmpeg 8.0.1), `-threads 1 -f null` | 0.26 |
| libavcodec and swscale to RGBA | 0.36 |
| milestone 1: IPU emulation alone (Windows laptop, other load) | 12.3 |

About 1 ms of a 33 ms frame on a thread of its own; libmpeg2's MMX/SSE2 code (GCC inline assembly, x86 only) and a
SIMD CSC are not needed.


## Open

- The `FE_*` movies (MPEG-1) decode natively (above) but were not seen in the game: where they appear and whether
  they go through the same module is not checked.
- `mwPlySetFrmSync(ply, 0)` and the 0x90-byte frame record are only partly read (the game uses three fields; the
  native player fills +0x00, +0x04, +0x0C, +0x10 and ignores the frame sync mode).
- The 1,024-frame latency the native clock subtracts is an estimate from raylib's stream and miniaudio's period, not
  measured; an error there shifts the picture against the sound by that much (21 ms per 1,024 frames).
- Whether anything else in the game uses the IPU.
- The emulated audio's 271 ppm drift: SPU2 or ADX playback rate in the runtime (not needed for the native path).
