#pragma once
// CRI's audio output (ADXT's PCM, the ADX and AHX streams: music and voices) without the emulated IOP driver
// (docs/findings/013-sound-adx.md). TOA_CRI_AUDIO selects the path:
//   native   (the default) PS2RNA's transfer goes to host buffers instead of the IOP, mixed with CRI_ADX_Driver's
//            arithmetic and pulled by SPU2 core 0 in place of its ADMA input (rna_native.h); TOA_CRI_AUDIO_DUMP=
//            <file.wav> keeps the mix
//   cri      CRI's own: the EE's PS2RNA sends the PCM over DTX to CRI_ADX_Driver on the IOP, which mixes it into
//            the SPU2's ADMA input
//   trace    CRI's own, and every call of CRI's RNA interface (the ADXRNA layer ADXT calls) is logged
namespace toa::cri_audio
{
    // Reads TOA_CRI_AUDIO and installs the wrappers it needs; call after the recompiled function table is set up.
    void install();
}
