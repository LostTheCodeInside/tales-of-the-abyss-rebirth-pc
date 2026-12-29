#pragma once
// sharpentry-1226: what a texture holds, wherever it lies in GS memory (gs_tex_share.h's key).
#include "gs_memory.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt4.h"
#include "runtime/gs/ps2_gs_psmt8.h"

#include <cstring>

namespace toa::render
{
    // Its 256-byte blocks in the order of its rows and the palette its draws read. 0: not known this way (texels that share their
    // blocks with other data, or a side smaller than a block).
    inline uint64_t texContentKey(const GSMemory &memory, const GSTex0Reg &t, const GSTexaReg &texa, uint32_t w, uint32_t h)
    {
        uint32_t bw = 0, bh = 0;
        switch (t.psm)
        {
        case GS_PSM_T8: bw = 16u, bh = 16u; break;
        case GS_PSM_T4: bw = 32u, bh = 16u; break;
        case GS_PSM_CT32: bw = 8u, bh = 8u; break;
        case GS_PSM_CT16:
        case GS_PSM_CT16S: bw = 16u, bh = 8u; break;
        default: return 0u;
        }
        if (w < bw || h < bh || w % bw || h % bh)
            return 0u;
        uint64_t k = 0x243F6A8885A308D3ull;
        const auto mix = [&k](uint64_t v) {
            k = (k ^ v) * 0x9E3779B97F4A7C15ull;
            k ^= k >> 29u;
        };
        mix(static_cast<uint64_t>(t.psm) << 32u | w << 16u | h);
        if (t.psm == GS_PSM_T8 || t.psm == GS_PSM_T4)
            for (uint32_t i = 0; i < (t.psm == GS_PSM_T8 ? 256u : 16u); ++i)
                mix(memory.clutEntry(texa, i, t));
        else if (t.psm != GS_PSM_CT32)
            mix(static_cast<uint64_t>(texa.ta0) | static_cast<uint64_t>(texa.ta1) << 8u | (texa.aem ? 1u << 16u : 0u));
        for (uint32_t y = 0; y < h; y += bh)
            for (uint32_t x = 0; x < w; x += bw)
            {
                uint32_t at = 0;
                switch (t.psm)
                {
                case GS_PSM_T8: at = GSPSMT8::addrPSMT8(t.tbp0, t.tbw, x, y); break;
                case GS_PSM_T4: at = GSPSMT4::addrPSMT4(t.tbp0, t.tbw, x, y) >> 1u; break;
                case GS_PSM_CT32: at = GSPSMCT32::addrPSMCT32(t.tbp0, t.tbw, x, y); break;
                case GS_PSM_CT16: at = GSPSMCT16::addrPSMCT16(t.tbp0, t.tbw, x, y); break;
                default: at = GSPSMCT16::addrPSMCT16S(t.tbp0, t.tbw, x, y); break;
                }
                const uint8_t *const p = memory.data() + (at & (GSMemory::kSize - 1u) & ~255u);
                for (uint32_t i = 0; i < 256u; i += 8u)
                {
                    uint64_t v;
                    std::memcpy(&v, p + i, 8u);
                    mix(v);
                }
            }
        return k ? k : 1u;
    }
}
