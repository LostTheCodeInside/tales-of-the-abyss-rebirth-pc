#pragma once
// texpack-native-1208 S1: the name PCSX2 gives a replaceable texture (GSTextureReplacements / GSTextureCache::HashCacheKey),
// computed from the native renderer's copy of GS memory, so that one PCSX2-format pack works on both renderers.
// Base level only (PCSX2 also streams the mip levels into the hash when a draw is mipmapped; native draws level 0).
//
//   name   = <tex hash>[-<clut hash>][-r<W>x<H>]-<bits>   (lower-case hex, no padding; bits %08x)
//   bits   = PSM:6 | TW:4 << 6 | TH:4 << 10 | TA0:8 << 15 | AEM << 23 | TA1:8 << 24   (TEXA only for 24/16-bit formats)
//   tex    = XXH3-64 (seed 0) over the raw 256-byte GS blocks of the texture in block-row order, or, for small textures,
//            formats that leave bits unused and regions, over the expanded texels (1 byte index or RGBA8 with TEXA),
//            with PCSX2's start offset in bytes (not texels) inside the first block (copied as it is)
//   clut   = XXH3-64 over the 16 / 256 expanded 32-bit CLUT entries (CT32 / CT24 raw words, CT16 with TEXA)
//   region = PCSX2's SourceRegion::Create from CLAMP (REGION_CLAMP / REGION_REPEAT)

#include "gs_memory.h"
#include "runtime/gs/gs_types.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt4.h"
#include "runtime/gs/ps2_gs_psmt8.h"

#define XXH_INLINE_ALL
#define XXH_STATIC_LINKING_ONLY
#include "xxhash.h"

#include <algorithm>
#include <cinttypes>
#include <bitset>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace toa::render::texpack
{
    struct PsmInfo
    {
        bool known = false;
        uint32_t bsx = 8, bsy = 8; // block size in texels
        uint32_t pal = 0;          // CLUT entries (0: not indexed)
        bool full = false;         // every bit of the stored word is texture data (PCSX2's fmsk == 0xFFFFFFFF)
        bool texa = false;         // 24- or 16-bit colour or Z (PCSX2's pal == 0 && fmt > 0)
    };

    inline PsmInfo psmInfo(uint8_t psm)
    {
        PsmInfo p;
        p.known = true;
        switch (psm)
        {
        case GS_PSM_CT32:
        case GS_PSM_Z32:
            p.full = true;
            break;
        case GS_PSM_CT24:
        case GS_PSM_Z24:
            p.texa = true;
            break;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            p.bsx = 16, p.texa = true;
            break;
        case GS_PSM_T8:
            p.bsx = 16, p.bsy = 16, p.pal = 256, p.full = true;
            break;
        case GS_PSM_T4:
            p.bsx = 32, p.bsy = 16, p.pal = 16, p.full = true;
            break;
        case GS_PSM_T8H:
            p.pal = 256;
            break;
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
            p.pal = 16;
            break;
        default:
            p.known = false;
        }
        return p;
    }

    // PCSX2's SourceRegion: x = [minX, maxX), y = [minY, maxY); "has" = the 32-bit half is not 0.
    struct Region
    {
        int32_t minX = 0, maxX = 0, minY = 0, maxY = 0;
        bool hasX = false, hasY = false;
        int32_t width() const { return maxX - minX; }
        int32_t height() const { return maxY - minY; }
    };

    // SourceRegion::Create (GSTextureCache.cpp): CLAMP = WMS 0-1, WMT 2-3, MINU 4-13, MAXU 14-23, MINV 24-33, MAXV 34-43.
    inline Region makeRegion(const GSTex0Reg &tex0, uint64_t clamp)
    {
        Region r;
        const uint32_t wms = clamp & 3u, wmt = (clamp >> 2) & 3u;
        const uint32_t minu = (clamp >> 4) & 0x3FFu, maxu = (clamp >> 14) & 0x3FFu;
        const uint32_t minv = (clamp >> 24) & 0x3FFu, maxv = (clamp >> 34) & 0x3FFu;
        const uint32_t tw = 1u << (tex0.tw & 15u), th = 1u << (tex0.th & 15u);
        const auto setX = [&](uint32_t mn, uint32_t mx) { r.minX = static_cast<int16_t>(mn), r.maxX = static_cast<int16_t>(mx), r.hasX = (mn | (mx << 16)) != 0u; };
        const auto setY = [&](uint32_t mn, uint32_t mx) { r.minY = static_cast<int16_t>(mn), r.maxY = static_cast<int16_t>(mx), r.hasY = (mn | (mx << 16)) != 0u; };
        if (wms == 2u && maxu >= minu)
        {
            const uint32_t rw = maxu - minu + 1u;
            if (rw < tw || maxu >= tw)
                setX(minu, maxu + 1u);
        }
        else if (wms == 3u && minu != 0u)
        {
            const uint32_t rw = ((minu | maxu) - maxu) + 1u;
            if (rw < tw || (maxu != 0u && rw <= tw))
                setX(maxu, (minu | maxu) + 1u);
        }
        if (wmt == 2u && maxv >= minv)
        {
            const uint32_t rh = maxv - minv + 1u;
            if (rh < th || maxv >= th)
                setY(minv, maxv + 1u);
        }
        else if (wmt == 3u && minv != 0u)
        {
            const uint32_t rh = ((minv | maxv) - maxv) + 1u;
            if (rh < th || (maxv != 0u && rh <= th))
                setY(maxv, (minv | maxv) + 1u);
        }
        return r;
    }

    // The byte address of the 256-byte block holding texel (x, y), as GSLocalMemory::BlockPtr(bn) (4 MB wrap).
    inline uint32_t blockAddress(uint8_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y)
    {
        uint32_t a = 0;
        switch (psm)
        {
        case GS_PSM_CT32:
            a = GSPSMCT32::addrPSMCT32(bp, bw, x, y);
            break;
        case GS_PSM_Z32:
        {
            const uint32_t pagesPerRow = bw != 0u ? bw : 1u;
            const uint32_t page = (bp >> 5u) + (y >> 5u) * pagesPerRow + (x >> 6u);
            const uint32_t blockId = (bp & 0x1Fu) + (GSPSMCT32::blockTable32[(y >> 3u) & 3u][(x >> 3u) & 7u] ^ 24u);
            a = (page << 13u) + ((blockId >> 5u) << 13u) + (blockId & 0x1Fu) * 256u;
            break;
        }
        case GS_PSM_T8:
            a = GSPSMT8::addrPSMT8(bp, bw, x, y);
            break;
        case GS_PSM_T4:
            a = GSPSMT4::addrPSMT4(bp, bw, x, y) >> 1u;
            break;
        default:
            break;
        }
        return a & (GSMemory::kSize - 1u) & ~255u;
    }

    // One expanded texel as PCSX2's rtx / rtxP write it: the index (1 byte) for indexed formats, else RGBA8 (TEXA applied).
    inline uint32_t expandTexel(const GSMemory &m, const GSTex0Reg &t, const GSTexaReg &texa, uint32_t x, uint32_t y)
    {
        const uint32_t v = m.read(t.psm, t.tbp0, t.tbw, x, y);
        switch (t.psm)
        {
        case GS_PSM_CT24:
        case GS_PSM_Z24:
        {
            const uint32_t c = v & 0x00FFFFFFu;
            const uint32_t a = (texa.aem && c == 0u) ? 0u : texa.ta0;
            return c | (a << 24);
        }
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
        {
            const uint32_t c = v & 0xFFFFu;
            uint32_t a = (c & 0x8000u) ? texa.ta1 : texa.ta0;
            if (texa.aem && c == 0u)
                a = 0u;
            return ((c & 0x1Fu) << 3) | (((c >> 5) & 0x1Fu) << 11) | (((c >> 10) & 0x1Fu) << 19) | (a << 24);
        }
        default:
            return v; // CT32 / Z32 raw; T8, T4, T8H, T4HL, T4HH: GSMemory::read gives the index
        }
    }

    // The alpha of the game's own texture as its draws see it (0x80 = opaque): the largest and the mean. A large texture is read at every third
    // texel of every third row, or whole when that finds hardly any alpha (thin lines).
    struct AlphaRange
    {
        uint32_t max = 0;
        float mean = 0.0f;
    };
    inline AlphaRange alphaRange(const GSMemory &m, const GSTex0Reg &t, const GSTexaReg &texa)
    {
        const uint32_t w = 1u << (t.tw & 15u), h = 1u << (t.th & 15u), entries = psmInfo(t.psm).pal;
        uint8_t palette[256] = {};
        for (uint32_t i = 0; i < entries; ++i)
            palette[i] = static_cast<uint8_t>(m.clutEntry(texa, i, t) >> 24);
        AlphaRange r;
        for (uint32_t step = w * h > 128u * 128u ? 3u : 1u;; step = 1u)
        {
            uint64_t sum = 0;
            uint32_t count = 0, some = 0;
            r.max = 0;
            for (uint32_t y = 0; y < h; y += step)
                for (uint32_t x = 0; x < w; x += step)
                {
                    const uint32_t v = expandTexel(m, t, texa, x, y), a = entries ? palette[v & 255u] : v >> 24;
                    sum += a;
                    ++count;
                    some += a != 0u ? 1u : 0u;
                    r.max = std::max(r.max, a);
                }
            r.mean = static_cast<float>(sum) / static_cast<float>(count);
            if (step == 1u || some >= 64u)
                return r;
        }
    }

    struct Key
    {
        bool valid = false;
        uint64_t tex = 0, clut = 0;
        uint32_t regionW = 0, regionH = 0, bits = 0;
        bool palette = false;
        bool expanded = false; // hashed from expanded texels (else raw blocks)
    };

    // GSTextureCache::HashTextureLevel for level 0, into st.
    inline void hashLevel(const GSMemory &m, const GSTex0Reg &t, const GSTexaReg &texa, const Region &region, XXH3_state_t &st, bool &expanded,
                          std::vector<uint8_t> &temp)
    {
        const PsmInfo p = psmInfo(t.psm);
        const int32_t tw = region.hasX ? region.width() : (1 << (t.tw & 15u));
        const int32_t th = region.hasY ? region.height() : (1 << (t.th & 15u));
        // rect = region.GetRect(tw, th); block_rect = rect aligned outward to the block size.
        const int32_t rl = region.hasX ? region.minX : 0, rt = region.hasY ? region.minY : 0;
        const int32_t rr = region.hasX ? region.maxX : tw, rb = region.hasY ? region.maxY : th;
        const int32_t bsx = static_cast<int32_t>(p.bsx), bsy = static_cast<int32_t>(p.bsy);
        const auto down = [](int32_t v, int32_t a) { return v >= 0 ? v / a * a : -((-v + a - 1) / a) * a; };
        const int32_t bl = down(rl, bsx), bt = down(rt, bsy), br = -down(-rr, bsx), bb = -down(-rb, bsy);
        if (tw < bsx || th < bsy || !p.full || (region.hasX ? region.maxX : 0) > 0 || (region.hasY ? region.minY : 0) > 0)
        {
            expanded = true;
            const bool pal = p.pal != 0u;
            const uint32_t bpp = pal ? 1u : 4u;
            const uint32_t pitch = static_cast<uint32_t>(br - bl) * bpp; // the row stride does not change the hashed bytes
            temp.assign(static_cast<size_t>(pitch) * static_cast<uint32_t>(bb - bt) + 4u, 0u);
            for (int32_t y = bt; y < bb; ++y)
                for (int32_t x = bl; x < br; ++x)
                {
                    const uint32_t v = expandTexel(m, t, texa, static_cast<uint32_t>(x), static_cast<uint32_t>(y));
                    uint8_t *d = temp.data() + static_cast<size_t>(y - bt) * pitch + static_cast<size_t>(x - bl) * bpp;
                    if (pal)
                        d[0] = static_cast<uint8_t>(v);
                    else
                        d[0] = static_cast<uint8_t>(v), d[1] = static_cast<uint8_t>(v >> 8), d[2] = static_cast<uint8_t>(v >> 16), d[3] = static_cast<uint8_t>(v >> 24);
                }
            // PCSX2 offsets the start by (rect.left - block_rect.left) BYTES, also for 4-byte texels.
            const uint8_t *ptr = temp.data() + static_cast<size_t>(rt - bt) * pitch + static_cast<size_t>(rl - bl);
            const uint32_t rowSize = static_cast<uint32_t>(tw) * bpp;
            for (int32_t y = 0; y < th; ++y, ptr += pitch)
                XXH3_64bits_update(&st, ptr, rowSize);
        }
        else
        {
            for (int32_t y = bt; y < bb; y += bsy)
                for (int32_t x = bl; x < br; x += bsx)
                    XXH3_64bits_update(&st, m.data() + blockAddress(t.psm, t.tbp0, t.tbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y)), 256u);
        }
    }

    // The 32-bit word (byte address, 4-aligned) and the bits in it that texel (x, y) of `psm` occupies, as GSMemory::write()
    // records them for masked writes. False for the Z formats (not looked up without a read-back).
    inline bool texelWord(uint8_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t &word, uint32_t &bits)
    {
        constexpr uint32_t kMask = GSMemory::kSize - 1u;
        uint32_t a = 0;
        switch (psm)
        {
        case GS_PSM_CT32: a = GSPSMCT32::addrPSMCT32(bp, bw, x, y); bits = 0xFFFFFFFFu; break;
        case GS_PSM_CT24: a = GSPSMCT32::addrPSMCT32(bp, bw, x, y); bits = 0x00FFFFFFu; break;
        case GS_PSM_T8H: a = GSPSMCT32::addrPSMCT32(bp, bw, x, y); bits = 0xFF000000u; break;
        case GS_PSM_T4HL: a = GSPSMCT32::addrPSMCT32(bp, bw, x, y); bits = 0x0F000000u; break;
        case GS_PSM_T4HH: a = GSPSMCT32::addrPSMCT32(bp, bw, x, y); bits = 0xF0000000u; break;
        case GS_PSM_CT16: a = GSPSMCT16::addrPSMCT16(bp, bw, x, y) & kMask; bits = 0xFFFFu << ((a & 2u) * 8u); break;
        case GS_PSM_CT16S: a = GSPSMCT16::addrPSMCT16S(bp, bw, x, y) & kMask; bits = 0xFFFFu << ((a & 2u) * 8u); break;
        case GS_PSM_T8: a = GSPSMT8::addrPSMT8(bp, bw, x, y) & kMask; bits = 0xFFu << ((a & 3u) * 8u); break;
        case GS_PSM_T4:
        {
            const uint32_t nibble = GSPSMT4::addrPSMT4(bp, bw, x, y) & (kMask * 2u + 1u);
            a = nibble >> 1;
            bits = 0xFu << ((a & 3u) * 8u + (nibble & 1u) * 4u);
            break;
        }
        default:
            return false;
        }
        word = (a & kMask) >> 2;
        return true;
    }

    // Whether every bit makeKey() hashes from GS memory is true in the CPU copy: pages outside `stale` are whole; in a stale
    // page only the bits `valid` (GSMemory::validWords, per word) marks. Same texels as hashLevel (block rect, raw blocks whole).
    inline bool cpuCurrent(const uint32_t *valid, const std::bitset<512> &stale, const GSTex0Reg &t, uint64_t clamp)
    {
        if (!valid)
            return false;
        const PsmInfo p = psmInfo(t.psm);
        if (!p.bsx || !p.bsy)
            return false;
        const Region region = makeRegion(t, clamp);
        const int32_t tw = region.hasX ? region.width() : (1 << (t.tw & 15u));
        const int32_t th = region.hasY ? region.height() : (1 << (t.th & 15u));
        const int32_t rl = region.hasX ? region.minX : 0, rt = region.hasY ? region.minY : 0;
        const int32_t rr = region.hasX ? region.maxX : tw, rb = region.hasY ? region.maxY : th;
        const int32_t bsx = static_cast<int32_t>(p.bsx), bsy = static_cast<int32_t>(p.bsy);
        const auto down = [](int32_t v, int32_t a) { return v >= 0 ? v / a * a : -((-v + a - 1) / a) * a; };
        const int32_t bl = down(rl, bsx), bt = down(rt, bsy), br = -down(-rr, bsx), bb = -down(-rb, bsy);
        const bool expanded = tw < bsx || th < bsy || !p.full || (region.hasX ? region.maxX : 0) > 0 || (region.hasY ? region.minY : 0) > 0;
        if (!expanded)
        {
            for (int32_t y = bt; y < bb; y += bsy)
                for (int32_t x = bl; x < br; x += bsx)
                {
                    const uint32_t a = blockAddress(t.psm, t.tbp0, t.tbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y));
                    if (!stale[a >> 13])
                        continue;
                    for (uint32_t w = a >> 2, e = w + 64u; w < e; ++w)
                        if (valid[w] != 0xFFFFFFFFu)
                            return false;
                }
            return true;
        }
        for (int32_t y = bt; y < bb; ++y)
            for (int32_t x = bl; x < br; ++x)
            {
                uint32_t w, bits;
                if (!texelWord(t.psm, t.tbp0, t.tbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y), w, bits))
                    return false;
                if (stale[w >> 11] && (valid[w] & bits) != bits)
                    return false;
            }
        return true;
    }

    // GSClut's m_buff32 for the draw (16 or 256 entries): CT32 / CT24 raw words, CT16 / CT16S expanded with TEXA.
    inline void clutEntries(const GSMemory &m, const GSTex0Reg &t, const GSTexaReg &texa, uint32_t n, uint32_t *out)
    {
        const std::array<uint16_t, 512> &clut = const_cast<GSMemory &>(m).clut();
        for (uint32_t i = 0; i < n; ++i)
        {
            if (t.cpsm == GS_PSM_CT24)
            {
                // GSMemory::clutEntry applies TEXA to CT24; PCSX2 keeps the stored word (slot as clutEntry's).
                const uint32_t base = (static_cast<uint32_t>(t.csa) & 0x0Fu) << 4u;
                const bool four = n == 16u;
                const uint32_t source = four ? (i & 0x0Fu) : i;
                uint32_t slot = (base + source) & 0x0FFu;
                if (t.csm == 0u && !four)
                    slot = std::min((source & 0xF0u) + base, 240u) + (source & 0x0Fu);
                out[i] = static_cast<uint32_t>(clut[slot]) | (static_cast<uint32_t>(clut[slot + 256u]) << 16u);
            }
            else
                out[i] = m.clutEntry(texa, i, t);
        }
    }

    // The name's bits field (TEXA only for 24- / 16-bit formats).
    inline uint32_t nameBits(const GSTex0Reg &t, const GSTexaReg &texa)
    {
        const PsmInfo p = psmInfo(t.psm);
        const uint32_t ta0 = p.texa ? texa.ta0 : 0u, aem = p.texa && texa.aem ? 1u : 0u, ta1 = p.texa ? texa.ta1 : 0u;
        return (t.psm & 0x3Fu) | ((t.tw & 15u) << 6) | ((t.th & 15u) << 10) | (ta0 << 15) | (aem << 23) | (ta1 << 24);
    }

    inline Key makeKey(const GSMemory &m, const GSTex0Reg &t, const GSTexaReg &texa, uint64_t clamp, std::vector<uint8_t> &temp)
    {
        Key k;
        const PsmInfo p = psmInfo(t.psm);
        if (!p.known)
            return k;
        const Region region = makeRegion(t, clamp);
        k.palette = p.pal != 0u;
        k.regionW = static_cast<uint16_t>(region.width());
        k.regionH = static_cast<uint16_t>(region.height());
        k.bits = nameBits(t, texa);
        if (k.palette)
        {
            uint32_t entries[256];
            clutEntries(m, t, texa, p.pal, entries);
            k.clut = XXH3_64bits(entries, p.pal * 4u);
        }
        XXH3_state_t st;
        XXH3_64bits_reset(&st);
        hashLevel(m, t, texa, region, st, k.expanded, temp);
        k.tex = XXH3_64bits_digest(&st);
        k.valid = true;
        return k;
    }

    // GSTextureReplacements::GetDumpFilename for level 0 (without the folder).
    inline std::string dumpName(const Key &k)
    {
        char s[96];
        const bool region = k.regionW != 0u || k.regionH != 0u;
        if (region && k.palette)
            std::snprintf(s, sizeof s, "%" PRIx64 "-%" PRIx64 "-r%ux%u-%08x.png", k.tex, k.clut, k.regionW, k.regionH, k.bits);
        else if (region)
            std::snprintf(s, sizeof s, "%" PRIx64 "-r%ux%u-%08x.png", k.tex, k.regionW, k.regionH, k.bits);
        else if (k.palette)
            std::snprintf(s, sizeof s, "%" PRIx64 "-%" PRIx64 "-%08x.png", k.tex, k.clut, k.bits);
        else
            std::snprintf(s, sizeof s, "%" PRIx64 "-%08x.png", k.tex, k.bits);
        return s;
    }
}
