#pragma once

#include "iop_native.h"

namespace ps2x::iop::detail
{
    // CRI_ADX_Driver's mixer loops (cri_adx_mixer.cpp). Offsets from the module's base (0x51000 in this game).
    inline constexpr uint32_t kCriAdxMixScaleSetEntry = 0x39E0u;
    inline constexpr uint32_t kCriAdxMixScaleSetExit = 0x3CF8u;
    inline constexpr uint32_t kCriAdxMixScaleAddEntry = 0x45F8u;
    inline constexpr uint32_t kCriAdxMixScaleAddExit = 0x4A10u;
    inline constexpr uint32_t kCriAdxMixClampEntry = 0x4A5Cu;
    inline constexpr uint32_t kCriAdxMixClampExit = 0x4D34u;

    inline constexpr uint32_t kCriAdxMixerExec = 0x4DDCu; // MixerExec(mixer object): the passes the output has room for
    inline constexpr uint32_t kCriAdxMixerExecBytes = 0xDCu;
    bool criAdxMixerExecIdle(IopNativeCall &call);
    bool criAdxMixScaleSet(IopNativeCall &call);
    bool criAdxMixScaleAdd(IopNativeCall &call);
    bool criAdxMixClamp(IopNativeCall &call);
}
