#include "iop_native.h"

#include "cri_adx_mixer.h"
#include "mcman_native.h"

#include <cstdlib>
#include <iterator>

namespace ps2x::iop::detail
{
    uint64_t iopNativeCodeHash(std::span<const uint8_t> bytes)
    {
        uint64_t hash = 0xCBF29CE484222325ull; // FNV-1a 64
        for (const uint8_t byte : bytes)
        {
            hash ^= byte;
            hash *= 0x100000001B3ull;
        }
        return hash;
    }

    std::span<const IopNativeRoutine> iopNativeRoutines()
    {
        // Hashes of the code as loaded at base 0x51000 (the same in every state seen: finding 009, "Prototype").
        static constexpr IopNativeRoutine kRoutines[] = {
            {"cri mixer scale-set", "CRI_ADX_Driver", kCriAdxMixScaleSetEntry, kCriAdxMixScaleSetExit,
             kCriAdxMixScaleSetExit - kCriAdxMixScaleSetEntry, 0x3E724E1E24EF4465ull, criAdxMixScaleSet},
            {"cri mixer scale-add", "CRI_ADX_Driver", kCriAdxMixScaleAddEntry, kCriAdxMixScaleAddExit,
             kCriAdxMixScaleAddExit - kCriAdxMixScaleAddEntry, 0x9E847134BBA9CB20ull, criAdxMixScaleAdd},
            {"cri mixer saturate", "CRI_ADX_Driver", kCriAdxMixClampEntry, kCriAdxMixClampExit,
             kCriAdxMixClampExit - kCriAdxMixClampEntry, 0x1040181F1BB6E69Full, criAdxMixClamp},
            {"cri mixer exec (idle under TOA_CRI_AUDIO=native)", "CRI_ADX_Driver", kCriAdxMixerExec, 0u,
             kCriAdxMixerExecBytes, 0x3D922CB5FE52E857ull, criAdxMixerExecIdle},
            // mcman at base 0x1cb00 (the hashed code holds the ECC table address, 0x301ec).
            {"mcman ecc 128", "mcman", kMcmanEcc128, 0u, kMcmanEcc128Bytes, 0xD29BB3E21C767A9Aull, mcmanEcc128},
            {"mcman xor sum", "mcman", kMcmanXorSum, 0u, kMcmanXorSumBytes, 0xB8D06B3F866B6743ull, mcmanXorSum},
        };
        // The mcman routines (the last two) are on by default (i26, user decision 2026-11-15; proof: i25, 8 in-game runs on 4 card kinds,
        // every call verified, 0 mismatches). PS2X_IOP_NATIVE_MCMAN=0 turns just them off (PS2X_IOP_NATIVE=0 turns all natives off).
        static const bool mcman = [] { const char *v = std::getenv("PS2X_IOP_NATIVE_MCMAN"); return !(v && v[0] == '0' && !v[1]); }();
        return std::span<const IopNativeRoutine>(kRoutines).first(std::size(kRoutines) - (mcman ? 0u : 2u));
    }
}
