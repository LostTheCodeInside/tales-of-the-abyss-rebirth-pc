#pragma once
// TOA_CRI_AUDIO=native: CRI's PS2RNA without the IOP (docs/findings/013-sound-adx.md, "Native path"). ADXT keeps
// decoding into its per-channel ring SJs on the EE; instead of PS2RNA's SJRMT copying them to mirrors in IOP RAM for
// CRI_ADX_Driver, ExecServer moves the PCM into host FIFOs of the same size, and the host mixer (ps2x::iop::cri, the
// driver's arithmetic) mixes the voices with their volume, pan and balance into 48 kHz stereo.
#include <cstddef>
#include <cstdint>

class PS2Runtime;
struct R5900Context;

namespace toa::cri_audio
{
    // Wrappers installed over PS2RNA's functions (cri_audio.cpp installs them for TOA_CRI_AUDIO=native).
    void nativeExecServer(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);   // 0x00201BE0
    void nativeGetNumData(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);   // 0x00201958
    void nativeGetNumRoom(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);   // 0x002019C0
    void nativeSetTransSw(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);   // 0x00201730

    // The mixed output: <frames> stereo frames (left, right) at 48 kHz, as CRI_ADX_Driver would have handed them to
    // the SPU2's ADMA input; silence where no voice plays. Whoever drives the output calls it.
    void pullMix(int16_t *stereo, size_t frames);

    // The output: SPU2 core 0 pulls the mix in place of its ADMA input (IopSubsystem::setSoundInputSource, attached in
    // ExecServer once the IOP exists; before that ExecServer pulls 800 frames per call itself), and
    // TOA_CRI_AUDIO_DUMP=<file.wav> keeps what was pulled.
    void startInterimOutput();
}
