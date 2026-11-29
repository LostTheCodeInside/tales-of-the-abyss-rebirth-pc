# 013: CRI's music and voices without the IOP driver (native ADX streaming)

Stage 1 of native sound (coordinator's plan of 2026-11-02, Task 2 `sound-adx`): CRI's streamed audio (ADX music and
sound effects, AHX voices) leaves the emulated IOP. Decided: option C (host output at CRI's PS2RNA layer), the FMV
decoder swap (B) only if CRI's EE decode costs 1% of a core or more.

## Status

2026-11-02 (`sound-adx`): **the native path is the default since the PC's listening test (coordinator's decision);
`TOA_CRI_AUDIO=cri` is CRI's own path. Every piece checked bit for bit against CRI_ADX_Driver; the mix plays through
the SPU2.**

- The native path (`src/cri_audio/rna_native.cpp`) replaces PS2RNA's transfer: ADXT's PCM goes to host buffers and is
  mixed with the driver's own arithmetic (`ps2x/iop/cri_mixer.h`: volume, rate conversion, mixer pass); SPU2 core 0
  pulls the mix in place of its ADMA input (`IopSubsystem::current()->setSoundInputSource`, finding 014).
- Checks, all against the driver's code: slot scales 66 of 66 (five IOP RAM dumps), mixer passes 80 of 80
  (`iop-profile/native_test --replay`), rate converters 1:2 and linear on 2.6 million output samples
  (`native_test --convert`), and in the game (battle-2, Linux): the native mix equals the driver's mixer output sample
  for sample for 32.8 s on both channels (`cri-audio/compare_mix.py`; only the first 0.14 s of the dump differ).
- With the mix on the SPU2 (battle-2, `cri-audio/spu2_ab.py`): the SPU2's output has the music at the same level as
  on CRI's path (RMS 3404 / 3735 against 3412 / 3768), no silent block; regression 12 of 12 with
  `--env TOA_CRI_AUDIO=native` against `baseline-linux`, the same problem lines, before and after the idle driver.
- IOP in a battle (battle-2, `PS2X_IOP_HOST_TIME`, thread CPU time): with the native path the driver still ran its
  mixer passes over empty slots (54% of the IOP's instructions, `PS2X_IOP_PROFILE`); a native routine at its
  MixerExec (0x55ddc) now returns at once while `cri::driverIdle()` (set when the mix is attached to the SPU2; IOP RAM
  untouched, so states load on either path). 1.29 against 4.46 million instructions per IOP second (-71%), 65 against
  90 ms of host time per IOP second (-28%); the mix and the SPU2's output as before (RMS 3415 / 3766).
- Option B (src/fmv's decoder in CRI's EE decode) is not worth it: all of CRI's EE library is about 0.3% of the game
  thread in a battle (`host-profile`, 20 s), its decode functions each below 0.1%; the coordinator's bar was 1%.
- The mix as the SPU2 pulls it (`TOA_CRI_AUDIO_DUMP` with the source attached) equals the driver's mixer output for
  all 43.1 s of the run on both channels: no gap. The SPU2 outputs' loudness correlates only 0.80 / 0.70 between a
  run on each path because the rest of the sound (battle effects, sequenced voices) differs from run to run.
- A state loaded in the middle of music (`cri-audio/midload.py`: quick save after 20 s of the mix, quick load at
  40 s): the native path sees the load at once and the music goes on from where it was at the save, +197 ms (the host
  buffers it drops, up to 170 ms, and a frame or two before the save), no silence.
- Listening on the PC (toa.exe 14:55, battle-2 and resume-1704, each on both paths): the user hears no difference
  between CRI's path and the native one. Both stutter alike: the game ran below full speed there (about 47 s of sound
  in 60 s), so the host stream ran short; the dumps themselves have no gap (`build/pc-runs/sound-adx/`).
- Known risk: the AHX voices of skits and events were not compared between the two paths in the game (no state with a
  voiced skit); they take the same path (PCM decoded on the EE, the same mixer). To do when such a state exists:
  `spu2_ab.py` and a `compare_mix.py` pair on it.
- Open (optional): answering the driver's boot and voice RPCs locally (they still reach it at boot and when a voice
  is created or destroyed).

## Where CRI's audio runs

| Step | Where | What |
|---|---|---|
| ACSSND | EE | the game's sound layer: start/stop, fades, track volume, AHX attach |
| ADXT 9.44, ADXB, ADXSJD, AHX | EE | file reading (ADXF from the CVMs/AFS), decoding into one ring SJ per channel (16 KB) |
| ADXRNA wrappers 0x001E2170-0x001E2577 | EE | one jump per RNA function to PS2RNA's |
| PS2RNA 1.32 | EE | voices at 0x00530990 (16 x 0x64); ExecServer 0x00201BE0 once per tick |
| SJRMT, DTX | EE | SJRMT (0x00525A78, 32 x 0x40) copies each ring's new data by SIF DMA to a 16 KB mirror in IOP RAM; DTX sends a 2176-byte packet per tick of changed voice fields |
| CRI_ADX_Driver | IOP (base 0x51000) | DTX commands, a rate converter per channel (mirror to a 0x400-byte mixer ring), the mixer pass 0x540a4 every 256 samples, libsd block transfer |
| SPU2 | IOP | core 0's ADMA input (BVOL, MMIX, reverb) |

RPCs to the driver (0x90000200, function 0x400 + command) come only at boot and when PS2RNA creates or destroys a
voice (0x408 / 0x409); in play the traffic is the DTX packets and the SJRMT copies (`PS2X_RPC_LOG`,
`PS2X_EE_SIFDMA_LOG`, `TOA_CRI_AUDIO=trace`: in a battle only ExecServer runs, 46 times a second).

The disc's streams: TO7BGM.CVM 136 ADX (type 3, stereo, 48 kHz, version 4, 133 with loop points); BTL.AFS battle
voices ADX mono 24 kHz and 48 kHz; SE.AFS ADX mono and stereo, 48 kHz and 22.05 kHz; CHT, SCE_xx and SYS.AFS (about
13,000 skit, event and system voices) AHX (type 0x11), which the FMV decoder cannot play.

## CRI's ADX decoder

ADXT decodes on the EE (recompiled code). Its output, read from ADXT's ring SJs in the battle-2 state (music
TOA_SFXBGM_B012.ADX), equals this decoder from the file's start, 8192 of 8192 samples on both channels:

- coefficients (0x001DA118, single precision, the R5900's `cvt.w.s` truncates): `s2 = sqrtf(2)`,
  `a = s2 - cosf(cutoff * 6.283185f / rate)`, `b = s2 - 1`, `c = (a - sqrtf((a + b) * (a - b))) / b`,
  `c1 = (int)(c * 8192)`, `c2 = (int)(-c * c * 4096)`: 7400 and -3342 for 500 Hz at 48 kHz;
- per sample: `clamp(d * (scale + 1) + ((c1 * s1 + c2 * s2) >> 12))`.

FFmpeg's `adpcm_adx` (and so `src/fmv/adx` until fmv-native changes it) uses `scale` and rounds c2 to -3343: 3 of
3072 samples equal, about 0.2 dB louder than CRI's. Check: `cri_decode_check.cpp`.

## The RNA interface

PS2RNA's voice (0x64 bytes): +0 active, +4 channels, +0x08 mirror objects, +0x10 SJRMT objects, +0x18 ADXT's ring SJs,
+0x20 the driver's voice, +0x2c mirror size (0x4000), +0x30 / +0x34 sample rate (requested / sent), +0x38 / +0x3c
volume in 0.1 dB (0 to -999), +0x40 / +0x48 pan per channel (-15..15), +0x50 / +0x51 play switch, +0x52 channels,
+0x54, +0x56 (commands 0xa, 0xc, not seen set), +0x58 transfer switch, +0x59 stopped, +0x5a / +0x5b clear request,
+0x5c / +0x60 balance. The setters only store the requested field; ExecServer's DTX packet sends the changed ones
(command 2 play, 3 channels, 4 rate, 5 volume as the EE table 0x0052D590 maps 0.1 dB to 0..256, 8 clear, 9 pan,
0xa, 0xc, 0xd balance, 0xb a global at 0x0052E564).

Functions ADXT uses (wrapper -> PS2RNA): Init 0x00200A18, Finish 0x00201140, Create 0x00201200 (ring SJs, channels),
Destroy 0x002015A0, stop 0x002016D0, SetTransSw 0x00201730, SetPlaySw 0x002017C8, GetNumData 0x00201958 (samples in
channel 0's mirror not yet taken by the driver), GetNumRoom 0x002019C0, ExecServer 0x00201BE0, SetSfreq 0x00201D00,
SetOutVol 0x00201D78, SetOutPan 0x00201DB8, SetOutBalance 0x00201E08, the getters, a few "not implemented" stubs.
ADXT's playing time is its decoded count less what GetNumData reports.

A ring SJ (SJRBF, EE GetChunk 0x00203128): +0x0c data (lane 1), +0x10 room (lane 0), +0x14 / +0x18 the lanes'
positions, +0x1c buffer, +0x20 size, +0x24 extra bytes past the end that PutChunk keeps equal to the start,
+0x28 / +0x30 taken from lane 0 / 1, +0x2c / +0x34 put to lane 0 / 1.

## The driver's arithmetic (`ps2x/iop/cri_mixer.h`)

- Volume: V = the EE table's value clamped to 0..255 (0x53998). A slot's scale per output channel (0x537e4):
  `V * pan[p + 15] * balance[b + 15] * 10 / 65025`, rounded half up at the tenth, clamped to 0..255; right takes the
  tables at 15 - p and 15 - b. Tables (31 entries) at driver +0xD310 and +0xD38C.
- Rate conversion (0x5a650 sets it up, 0x56f4c runs it before each mixer pass): 1:1 copy; 1:2 (0x5b3bc) the midpoint
  then the sample, the stream starting with one 0; other upsampling (0x5bca8) linear with a Q15 phase stepping by
  (in << 15) / out after halving both rates to 0x8000 or less (22050 Hz: 15052). 1:3, 1:4, 2:3 and downsampling have
  routines of their own, not mapped (no stream on the disc uses them).
- Mixer pass (0x540a4, 256 samples per output channel): every slot whose ring holds a pass adds `sample * scale >> 8`
  (scale 255: the sample itself; 0: nothing), the sums saturate to -0x7fff..0x7fff. Two mixer objects (0x62610, the
  other has no inputs); output object 0x62940 feeds SPU2 core 0.

## Native path

`TOA_CRI_AUDIO=native`, the default (`src/cri_audio`; `cri`: CRI's own path, `trace`: CRI's path with the RNA calls
logged) replaces four PS2RNA functions and keeps the rest (Create, Destroy, the
setters, the RPCs at boot): ExecServer moves each voice's new data out of ADXT's ring SJs (lane 1 to lane 0, as SJRMT's
completed copy) into a host mirror of 0x4000 bytes, GetNumData / GetNumRoom report that mirror, SetTransSw stops as
PS2RNA does. The mixer converts each mirror into a 512-sample ring and runs the driver's pass on the voices' current
volume, pan, balance and play switch. A state load is seen as a ring position this code did not move: that voice's
host buffers are dropped (at most 0x4000 bytes, 170 ms at 48 kHz). A state saved on CRI's own path loads too (an
SJRMT copy still in flight is completed). The driver itself still runs, with no data. Output: SPU2 core 0's sound
input (CRI's output object 0x62940 feeds core 0), attached once the IOP exists; the mixer counts, once a minute of
output, the playing voice channels that were short of a pass.

## Checks

- `native_test.sh`: `--replay` also compares `cri::mixChannel` with every pass the
  interpreter runs; `native_test <dump> --convert` the converters.
- `cri-audio/`: `adx_match`, `adx_decode`, `cri_decode_check` (the decoder), `compare_mix.py` (a
  `PS2X_IOP_CRI_DUMP` of the driver's mixer output against a `TOA_CRI_AUDIO_DUMP` of the native mix), `spu2_ab.py`
  (the SPU2's output on each path), `midload.py` (a quick save and load through the pad FIFO in the middle of music).
