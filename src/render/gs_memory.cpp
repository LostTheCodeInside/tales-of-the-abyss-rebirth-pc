#include "gs_memory.h"

#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt4.h"
#include "runtime/gs/ps2_gs_psmt8.h"

#include <array>
#include <bit>
#include <cstdlib>
#include <type_traits>
#include <algorithm>
#include <cstring>

namespace toa::render
{
    namespace
    {
        constexpr uint32_t kByteMask = GSMemory::kSize - 1u;

        // PSMZ32/PSMZ24: the PSMCT32 layout with the block number inside a page XOR 24.
        uint32_t addrPSMZ32(uint32_t block, uint32_t width, uint32_t x, uint32_t y)
        {
            const uint32_t pagesPerRow = width != 0u ? width : 1u;
            const uint32_t page = (block >> 5u) + (y >> 5u) * pagesPerRow + (x >> 6u);
            const uint32_t blockId = (block & 0x1Fu) + (GSPSMCT32::blockTable32[(y >> 3u) & 3u][(x >> 3u) & 7u] ^ 24u);
            return (page << 13u) + ((blockId >> 5u) << 13u) + (blockId & 0x1Fu) * 256u +
                   static_cast<uint32_t>(GSPSMCT32::columnTable32[y & 7u][x & 7u]) * 4u;
        }

        // The address of the pixel of format Psm at (x, y): bytes (unmasked), nibbles for T4.
        template <uint8_t Psm> inline uint32_t addressOf(uint32_t block, uint32_t bw, uint32_t x, uint32_t y)
        {
            if constexpr (Psm == GS_PSM_CT16)
                return GSPSMCT16::addrPSMCT16(block, bw, x, y);
            else if constexpr (Psm == GS_PSM_CT16S)
                return GSPSMCT16::addrPSMCT16S(block, bw, x, y);
            else if constexpr (Psm == GS_PSM_Z32 || Psm == GS_PSM_Z24)
                return addrPSMZ32(block, bw, x, y);
            else if constexpr (Psm == GS_PSM_Z16)
                return GSPSMCT16::addrPSMZ16(block, bw, x, y);
            else if constexpr (Psm == GS_PSM_Z16S)
                return GSPSMCT16::addrPSMZ16S(block, bw, x, y);
            else if constexpr (Psm == GS_PSM_T8)
                return GSPSMT8::addrPSMT8(block, bw, x, y);
            else if constexpr (Psm == GS_PSM_T4)
                return GSPSMT4::addrPSMT4(block, bw, x, y);
            else
            {
                static_assert(Psm == GS_PSM_CT32 || Psm == GS_PSM_CT24 || Psm == GS_PSM_T8H || Psm == GS_PSM_T4HL ||
                                  Psm == GS_PSM_T4HH,
                              "addressOf: a format write() does not store");
                return GSPSMCT32::addrPSMCT32(block, bw, x, y);
            }
        }

        // One pixel of format Psm at `address` (addressOf<Psm>) into `vram` (write()'s stores; n5-1 and n6-1 share them
        // with the fast upload paths): touched = the byte written, bits = the bits written in touched's 32-bit word;
        // returns whether the bytes changed.
        template <uint8_t Psm>
        inline bool storeAt(uint8_t *vram, uint32_t address, uint32_t value, uint32_t &touched, uint32_t &bits)
        {
            const auto store32 = [&](uint32_t v, uint32_t mask)
            {
                touched = address & kByteMask;
                bits = mask;
                uint32_t old;
                uint8_t *p = vram + (address & kByteMask & ~3u);
                std::memcpy(&old, p, 4);
                const uint32_t now = (old & ~mask) | (v & mask);
                std::memcpy(p, &now, 4);
                return now != old;
            };
            const auto store16 = [&](uint32_t v)
            {
                touched = address & kByteMask;
                bits = 0xFFFFu << ((touched & 2u) * 8u);
                const uint16_t h = static_cast<uint16_t>(v);
                uint8_t *p = vram + (address & kByteMask & ~1u);
                uint16_t old;
                std::memcpy(&old, p, 2);
                std::memcpy(p, &h, 2);
                return old != h;
            };
            if constexpr (Psm == GS_PSM_CT32 || Psm == GS_PSM_Z32)
                return store32(value, 0xFFFFFFFFu);
            else if constexpr (Psm == GS_PSM_CT24 || Psm == GS_PSM_Z24)
                return store32(value, 0x00FFFFFFu);
            else if constexpr (Psm == GS_PSM_CT16 || Psm == GS_PSM_CT16S || Psm == GS_PSM_Z16 || Psm == GS_PSM_Z16S)
                return store16(value);
            else if constexpr (Psm == GS_PSM_T8)
            {
                touched = address & kByteMask;
                bits = 0xFFu << ((touched & 3u) * 8u);
                const bool changed = vram[touched] != static_cast<uint8_t>(value);
                vram[touched] = static_cast<uint8_t>(value);
                return changed;
            }
            else if constexpr (Psm == GS_PSM_T4)
            {
                const uint32_t nibble = address & (kByteMask * 2u + 1u);
                touched = nibble >> 1;
                uint8_t &b = vram[nibble >> 1];
                const uint32_t shift = (nibble & 1u) * 4u;
                bits = 0xFu << ((touched & 3u) * 8u + shift);
                const uint8_t now = static_cast<uint8_t>((b & ~(0xFu << shift)) | ((value & 0xFu) << shift));
                const bool changed = now != b;
                b = now;
                return changed;
            }
            else if constexpr (Psm == GS_PSM_T8H)
                return store32(value << 24, 0xFF000000u);
            else if constexpr (Psm == GS_PSM_T4HL)
                return store32(value << 24, 0x0F000000u);
            else
            {
                static_assert(Psm == GS_PSM_T4HH, "storeAt: a format write() does not store");
                return store32(value << 28, 0xF0000000u);
            }
        }

        // One pixel of format Psm at (x, y) into `vram` (storeAt at addressOf).
        template <uint8_t Psm>
        inline bool storeAs(uint8_t *vram, uint32_t block, uint32_t bw, uint32_t x, uint32_t y, uint32_t value, uint32_t &touched,
                            uint32_t &bits)
        {
            return storeAt<Psm>(vram, addressOf<Psm>(block, bw, x, y), value, touched, bits);
        }

        // n6-1: the pixels of one block row that share their page and block (Group pixels from an x that is a multiple of
        // Group) have addresses that differ only by the column table's entry: column(y, i) = that entry of the group's
        // i-th pixel in row y (bytes, nibbles for T4), so pixel i's address = addressOf(group's first pixel) -
        // column(y, 0) + column(y, i). 2048 is a multiple of every Group, so a group never wraps.
        template <uint8_t Psm> struct SpanLayout
        {
            static constexpr uint32_t Group = Psm == GS_PSM_T4 ? 32u
                                              : (Psm == GS_PSM_CT16 || Psm == GS_PSM_CT16S || Psm == GS_PSM_T8) ? 16u
                                                                                                                : 8u;
            static uint32_t column(uint32_t y, uint32_t i)
            {
                if constexpr (Psm == GS_PSM_CT16 || Psm == GS_PSM_CT16S)
                    return static_cast<uint32_t>(GSPSMCT16::columnTable16[y & 1u][i]) * 2u; // ((y >> 1) & 3) * 64 is the base's
                else if constexpr (Psm == GS_PSM_T8)
                    return GSPSMT8::columnTable8[y & 15u][i];
                else if constexpr (Psm == GS_PSM_T4)
                    return GSPSMT4::columnTable4[y & 15u][i];
                else // CT32 and the H formats (in its layout)
                    return static_cast<uint32_t>(GSPSMCT32::columnTable32[y & 7u][i]) * 4u;
            }
            // The byte an address (addressOf<Psm>) falls in.
            static uint32_t byteOf(uint32_t address)
            {
                if constexpr (Psm == GS_PSM_T4)
                    return (address & (kByteMask * 2u + 1u)) >> 1;
                else
                    return address & kByteMask;
            }
        };

        bool fourBit(uint8_t psm)
        {
            return psm == GS_PSM_T4 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH;
        }

        uint32_t rgba5551(uint16_t c)
        {
            return ((c & 0x1Fu) << 3) | (((c >> 5) & 0x1Fu) << 11) | (((c >> 10) & 0x1Fu) << 19) | ((c & 0x8000u) ? 0x80000000u : 0u);
        }

        // TEXA: alpha of 24- and 16-bit texels (and CLUT entries).
        uint32_t applyTexa(const GSTexaReg &texa, uint8_t psm, uint32_t texel)
        {
            const bool rgbZero = (texel & 0x00FFFFFFu) == 0u;
            uint32_t a = texel >> 24;
            if (psm == GS_PSM_CT24)
                a = texa.aem && rgbZero ? 0u : texa.ta0;
            else if (psm == GS_PSM_CT16 || psm == GS_PSM_CT16S)
                a = (a & 0x80u) ? texa.ta1 : (texa.aem && rgbZero ? 0u : texa.ta0);
            else
                return texel;
            return (texel & 0x00FFFFFFu) | (a << 24);
        }

        uint64_t fnv1a(const void *data, size_t size, uint64_t hash = 1469598103934665603ull)
        {
            const auto *p = static_cast<const uint8_t *>(data);
            for (size_t i = 0; i < size; ++i)
                hash = (hash ^ p[i]) * 1099511628211ull;
            return hash;
        }
    }

    bool isIndexedPsm(uint8_t psm)
    {
        return fourBit(psm) || psm == GS_PSM_T8 || psm == GS_PSM_T8H;
    }

    GSMemory::GSMemory() : m_vram(kSize, 0u) {}

    uint32_t GSMemory::read(uint8_t psm, uint32_t block, uint32_t bw, uint32_t x, uint32_t y) const
    {
        const auto load32 = [&](uint32_t address)
        {
            uint32_t v;
            std::memcpy(&v, m_vram.data() + (address & kByteMask & ~3u), 4);
            return v;
        };
        const auto load16 = [&](uint32_t address)
        {
            uint16_t v;
            std::memcpy(&v, m_vram.data() + (address & kByteMask & ~1u), 2);
            return static_cast<uint32_t>(v);
        };
        switch (psm)
        {
        case GS_PSM_CT32:
            return load32(GSPSMCT32::addrPSMCT32(block, bw, x, y));
        case GS_PSM_CT24:
            return load32(GSPSMCT32::addrPSMCT32(block, bw, x, y)) & 0x00FFFFFFu;
        case GS_PSM_CT16:
            return load16(GSPSMCT16::addrPSMCT16(block, bw, x, y));
        case GS_PSM_CT16S:
            return load16(GSPSMCT16::addrPSMCT16S(block, bw, x, y));
        case GS_PSM_Z32:
            return load32(addrPSMZ32(block, bw, x, y));
        case GS_PSM_Z24:
            return load32(addrPSMZ32(block, bw, x, y)) & 0x00FFFFFFu;
        case GS_PSM_Z16:
            return load16(GSPSMCT16::addrPSMZ16(block, bw, x, y));
        case GS_PSM_Z16S:
            return load16(GSPSMCT16::addrPSMZ16S(block, bw, x, y));
        case GS_PSM_T8:
            return m_vram[GSPSMT8::addrPSMT8(block, bw, x, y) & kByteMask];
        case GS_PSM_T4:
        {
            const uint32_t nibble = GSPSMT4::addrPSMT4(block, bw, x, y) & (kByteMask * 2u + 1u);
            return (m_vram[nibble >> 1] >> ((nibble & 1u) * 4u)) & 0xFu;
        }
        case GS_PSM_T8H:
            return load32(GSPSMCT32::addrPSMCT32(block, bw, x, y)) >> 24;
        case GS_PSM_T4HL:
            return (load32(GSPSMCT32::addrPSMCT32(block, bw, x, y)) >> 24) & 0xFu;
        case GS_PSM_T4HH:
            return load32(GSPSMCT32::addrPSMCT32(block, bw, x, y)) >> 28;
        default:
            return 0u;
        }
    }

    void GSMemory::write(uint8_t psm, uint32_t block, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
    {
        uint32_t touched = UINT32_MAX; // the byte written (its page's version moves)
        uint32_t bits = 0;             // the bits written in touched's 32-bit word (masked writes)
        bool changed = true;           // n4-b b6: the write changed the bytes it covers
        uint8_t *vram = m_vram.data();
        switch (psm)
        {
        case GS_PSM_CT32: changed = storeAs<GS_PSM_CT32>(vram, block, bw, x, y, value, touched, bits); break;
        case GS_PSM_CT24: changed = storeAs<GS_PSM_CT24>(vram, block, bw, x, y, value, touched, bits); break;
        case GS_PSM_CT16: changed = storeAs<GS_PSM_CT16>(vram, block, bw, x, y, value, touched, bits); break;
        case GS_PSM_CT16S: changed = storeAs<GS_PSM_CT16S>(vram, block, bw, x, y, value, touched, bits); break;
        case GS_PSM_Z32: changed = storeAs<GS_PSM_Z32>(vram, block, bw, x, y, value, touched, bits); break;
        case GS_PSM_Z24: changed = storeAs<GS_PSM_Z24>(vram, block, bw, x, y, value, touched, bits); break;
        case GS_PSM_Z16: changed = storeAs<GS_PSM_Z16>(vram, block, bw, x, y, value, touched, bits); break;
        case GS_PSM_Z16S: changed = storeAs<GS_PSM_Z16S>(vram, block, bw, x, y, value, touched, bits); break;
        case GS_PSM_T8: changed = storeAs<GS_PSM_T8>(vram, block, bw, x, y, value, touched, bits); break;
        case GS_PSM_T4: changed = storeAs<GS_PSM_T4>(vram, block, bw, x, y, value, touched, bits); break;
        case GS_PSM_T8H: changed = storeAs<GS_PSM_T8H>(vram, block, bw, x, y, value, touched, bits); break;
        case GS_PSM_T4HL: changed = storeAs<GS_PSM_T4HL>(vram, block, bw, x, y, value, touched, bits); break;
        case GS_PSM_T4HH: changed = storeAs<GS_PSM_T4HH>(vram, block, bw, x, y, value, touched, bits); break;
        default:
            break;
        }
        if (touched == UINT32_MAX)
            return;
        noteWrite(touched, bits, changed);
    }

    void GSMemory::noteWrite(uint32_t touched, uint32_t bits, bool changed)
    {
        ++m_writes;
        // n4-b b6 (PS2X_NATIVE_SAME_WRITES): a write that leaves the bytes as they were is not a change, so textures
        // and the GPU's copy made from the page stay valid (PS2 games send the same texels again each field). Not on a
        // captured page: its CPU copy is stale there, and the bits written still go into the GPU's copy.
        if (!changed && m_sameWrites && !m_capturePages[touched >> 13])
        {
            ++m_unchangedWrites;
            return;
        }
        m_pageVersion[touched >> 13] = ++m_writeVersion;
        m_pageBy[touched >> 13] = m_capturePages[touched >> 13] ? ByCapturedWrite : ByWrite;
        if (m_capturePages[touched >> 13])
        {
            m_mask[touched >> 2] |= bits;
            m_maskDirty[touched >> 13] = true;
            m_valid[touched >> 2] |= bits;
            m_validAny[touched >> 13] = true;
        }
    }

    void GSMemory::load(const uint8_t *vram, size_t bytes)
    {
        std::memcpy(m_vram.data(), vram, std::min<size_t>(bytes, kSize));
        m_pageVersion.fill(++m_writeVersion);
        m_rawVersion.fill(++m_rawCounter); // n6-2
        m_pageBy.fill(ByLoad);
        releaseWrites(std::bitset<512>().set());
    }

    void GSMemory::captureWrites(const std::bitset<512> &pages)
    {
        if (pages.none())
            return;
        if (m_mask.empty())
        {
            m_mask.assign(kSize / 4u, 0u);
            m_valid.assign(kSize / 4u, 0u);
        }
        m_capturePages |= pages;
    }

    void GSMemory::clearWritten(const std::bitset<512> &pages)
    {
        const std::bitset<512> dirty = pages & m_maskDirty;
        for (size_t page = 0; dirty.any() && page < 512; ++page)
            if (dirty[page])
                std::fill_n(m_mask.begin() + static_cast<std::ptrdiff_t>(page * 2048u), 2048u, 0u);
        m_maskDirty &= ~pages;
    }

    void GSMemory::releaseWrites(const std::bitset<512> &pages)
    {
        clearWritten(pages);
        gpuWrote(pages); // the page is whole: nothing to track
        m_capturePages &= ~pages;
    }

    void GSMemory::rawWritten(const std::bitset<512> &pages)
    {
        if (!m_clutPages || pages.none()) // off: setClutPages() drops every kept load when it turns on
            return;
        ++m_rawCounter;
        for (size_t page = 0; page < 512; ++page)
            if (pages[page])
                m_rawVersion[page] = m_rawCounter;
    }

    void GSMemory::setClut(const std::array<uint16_t, 512> &clut, const std::array<uint32_t, 2> &cbp)
    {
        m_clut = clut;
        m_clutCbp = cbp;
        ++m_clutVersion;
    }

    void GSMemory::resumeTransfer(const GSTransferCommand &command, uint32_t copied)
    {
        beginTransfer(command.direction == 0u ? command : GSTransferCommand{});
        if (!m_transferActive)
            return;
        m_transferX = copied % command.trxreg.rrw;
        m_transferY = copied / command.trxreg.rrw;
        m_transferActive = m_transferY < command.trxreg.rrh;
    }

    uint64_t GSMemory::version(const std::bitset<512> &pages) const
    {
        uint64_t latest = 0;
        for (size_t page = 0; page < pages.size(); ++page)
            if (pages[page])
                latest = std::max(latest, m_pageVersion[page]);
        return latest;
    }

    namespace
    {
        // pageruns-1224: pagesOf sets a row's pages as one run of bits, and rows that touch as one. PS2X_NATIVE_PAGE_RUNS=0: page by page, as before (A/B).
        const bool g_pageRuns = [] { const char *v = std::getenv("PS2X_NATIVE_PAGE_RUNS"); return !v || *v != '0'; }();

        void setRun(std::array<uint64_t, 8> &words, uint32_t first, uint64_t count) // pages first.. (mod 512)
        {
            count = std::min<uint64_t>(count, 512u);
            while (count)
            {
                first &= 511u;
                const uint32_t bit = first & 63u, n = static_cast<uint32_t>(std::min<uint64_t>(count, 64u - bit));
                words[first >> 6] |= (~0ull >> (64u - n)) << bit;
                first += n;
                count -= n;
            }
        }
    }

    std::bitset<512> GSMemory::pagesOf(uint8_t psm, uint32_t block, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
    {
        // Pages are 64 x 32 (32-bit), 64 x 64 (16-bit), 128 x 64 (8-bit) or 128 x 128 (4-bit) pixels, bw / (page width
        // / 64) to a row.
        uint32_t pw = 64, ph = 32;
        switch (psm)
        {
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            ph = 64;
            break;
        case GS_PSM_T8:
            pw = 128;
            ph = 64;
            break;
        case GS_PSM_T4:
            pw = 128;
            ph = 128;
            break;
        default: // 32-bit, 24-bit and the H formats (in a 32-bit layout)
            break;
        }
        std::bitset<512> pages;
        if (w == 0 || h == 0)
            return pages;
        const uint32_t perRow = std::max<uint32_t>(std::max<uint32_t>(bw, 1u) * 64u / pw, 1u);
        const uint32_t base = block >> 5, extra = (block & 31u) ? 1u : 0u; // a buffer not on a page spills over
        if (g_pageRuns)
        {
            std::array<uint64_t, 8> words{};
            static_assert(sizeof(words) == sizeof(pages) && std::is_trivially_copyable_v<std::bitset<512>>);
            const uint32_t row0 = y / ph, row1 = (y + h - 1) / ph, col0 = x / pw, col1 = (x + w - 1) / pw;
            if (row1 < row0 || col1 < col0)
                return pages;
            const uint64_t across = static_cast<uint64_t>(col1 - col0) + 1u + extra;
            if (perRow <= across)
                setRun(words, base + row0 * perRow + col0, static_cast<uint64_t>(row1 - row0) * perRow + across);
            else
                for (uint32_t row = row0; row <= row1; ++row)
                    setRun(words, base + row * perRow + col0, across);
            return std::bit_cast<std::bitset<512>>(words);
        }
        for (uint32_t row = y / ph; row <= (y + h - 1) / ph; ++row)
            for (uint32_t col = x / pw; col <= (x + w - 1) / pw; ++col)
                for (uint32_t e = 0; e <= extra; ++e)
                    pages.set((base + row * perRow + col + e) & 511u);
        return pages;
    }

    namespace
    {
        uint32_t transferBits(uint8_t psm)
        {
            switch (psm)
            {
            case GS_PSM_CT32:
            case GS_PSM_Z32:
                return 32;
            case GS_PSM_CT24:
            case GS_PSM_Z24:
                return 24;
            case GS_PSM_CT16:
            case GS_PSM_CT16S:
            case GS_PSM_Z16:
            case GS_PSM_Z16S:
                return 16;
            case GS_PSM_T8:
            case GS_PSM_T8H:
                return 8;
            default: // T4, T4HL, T4HH
                return 4;
            }
        }
    }

    void GSMemory::beginTransfer(const GSTransferCommand &command)
    {
        m_transfer = command;
        m_transferX = m_transferY = 0;
        m_pendingBits = m_pendingCount = 0;
        m_transferActive = command.direction == 0u && command.trxreg.rrw != 0u && command.trxreg.rrh != 0u;
        if (command.direction == 2u)
        {
            // Local to local: the source rectangle to the destination, pixel by pixel in the formats' own layouts.
            const GSBitBltBuf &b = command.bitbltbuf;
            const GSTrxPos &p = command.trxpos;
            for (uint32_t y = 0; y < command.trxreg.rrh; ++y)
                for (uint32_t x = 0; x < command.trxreg.rrw; ++x)
                    write(b.dpsm, b.dbp, b.dbw, (p.dsax + x) & 2047u, (p.dsay + y) & 2047u,
                          read(b.spsm, b.sbp, b.sbw, (p.ssax + x) & 2047u, (p.ssay + y) & 2047u));
        }
    }

    template <uint8_t Psm> size_t GSMemory::uploadRun(const uint8_t *data, size_t bytes)
    {
        constexpr uint32_t kBits = (Psm == GS_PSM_CT32) ? 32u : (Psm == GS_PSM_CT16 || Psm == GS_PSM_CT16S) ? 16u
                                 : (Psm == GS_PSM_T8 || Psm == GS_PSM_T8H) ? 8u : 4u;
        const GSBitBltBuf &b = m_transfer.bitbltbuf;
        const uint32_t w = m_transfer.trxreg.rrw, h = m_transfer.trxreg.rrh;
        const uint64_t left = static_cast<uint64_t>(h - m_transferY) * w - m_transferX;
        uint64_t n = std::min<uint64_t>(left, static_cast<uint64_t>(bytes) * 8u / kBits);
        if constexpr (kBits == 4u)
            n &= ~uint64_t{1}; // whole bytes only: an odd last pixel goes through the byte loop
        if (n == 0u)
            return 0u;
        uint8_t *vram = m_vram.data();
        const uint32_t block = b.dbp, bw = b.dbw, dx = m_transfer.trxpos.dsax, dy = m_transfer.trxpos.dsay;
        std::bitset<512> moved; // pages outside capture this run changed (one new version at the end)
        uint32_t lo = 512u, hi = 0u;
        uint64_t writes = 0u, same = 0u;
        for (uint64_t k = 0; k < n; ++k)
        {
            uint32_t value;
            if constexpr (kBits == 32u)
            {
                const uint8_t *q = data + k * 4u;
                value = q[0] | (static_cast<uint32_t>(q[1]) << 8) | (static_cast<uint32_t>(q[2]) << 16) | (static_cast<uint32_t>(q[3]) << 24);
            }
            else if constexpr (kBits == 16u)
            {
                const uint8_t *q = data + k * 2u;
                value = q[0] | (static_cast<uint32_t>(q[1]) << 8);
            }
            else if constexpr (kBits == 8u)
                value = data[k];
            else
                value = (data[k >> 1] >> ((k & 1u) * 4u)) & 0xFu;
            uint32_t touched = 0u, bits = 0u;
            const bool changed = storeAs<Psm>(vram, block, bw, (dx + m_transferX) & 2047u, (dy + m_transferY) & 2047u, value, touched, bits);
            const uint32_t page = touched >> 13;
            if (m_capturePages[page])
                noteWrite(touched, bits, changed); // per pixel, as write(): the masks of captured pages
            else
            {
                ++writes;
                if (!changed && m_sameWrites)
                    ++same;
                else
                {
                    moved[page] = true;
                    lo = std::min(lo, page);
                    hi = std::max(hi, page);
                }
            }
            if (++m_transferX == w)
            {
                m_transferX = 0;
                ++m_transferY;
            }
        }
        m_writes += writes;
        m_unchangedWrites += same;
        m_fastPixels += n;
        if (lo <= hi)
        {
            ++m_writeVersion;
            for (uint32_t page = lo; page <= hi; ++page)
                if (moved[page])
                {
                    m_pageVersion[page] = m_writeVersion;
                    m_pageBy[page] = ByWrite;
                }
        }
        return static_cast<size_t>(n * kBits / 8u);
    }

    // n6-1 (PS2X_NATIVE_UPLOAD_SPAN, acts with PS2X_NATIVE_FAST_UPLOAD): uploadRun's pixels in its order, one address,
    // page and capture check per group of a block row (SpanLayout) instead of per pixel; every store, count, page version
    // and mask comes out as uploadRun's.
    template <uint8_t Psm> size_t GSMemory::uploadSpan(const uint8_t *data, size_t bytes)
    {
        using L = SpanLayout<Psm>;
        constexpr uint32_t kBits = (Psm == GS_PSM_CT32) ? 32u : (Psm == GS_PSM_CT16 || Psm == GS_PSM_CT16S) ? 16u
                                 : (Psm == GS_PSM_T8 || Psm == GS_PSM_T8H) ? 8u : 4u;
        const GSBitBltBuf &b = m_transfer.bitbltbuf;
        const uint32_t w = m_transfer.trxreg.rrw, h = m_transfer.trxreg.rrh;
        const uint64_t left = static_cast<uint64_t>(h - m_transferY) * w - m_transferX;
        uint64_t n = std::min<uint64_t>(left, static_cast<uint64_t>(bytes) * 8u / kBits);
        if constexpr (kBits == 4u)
            n &= ~uint64_t{1}; // whole bytes only: an odd last pixel goes through the byte loop
        if (n == 0u)
            return 0u;
        const auto valueAt = [data](uint64_t k)
        {
            if constexpr (kBits == 32u)
            {
                const uint8_t *q = data + k * 4u;
                return q[0] | (static_cast<uint32_t>(q[1]) << 8) | (static_cast<uint32_t>(q[2]) << 16) | (static_cast<uint32_t>(q[3]) << 24);
            }
            else if constexpr (kBits == 16u)
            {
                const uint8_t *q = data + k * 2u;
                return static_cast<uint32_t>(q[0] | (static_cast<uint32_t>(q[1]) << 8));
            }
            else if constexpr (kBits == 8u)
                return static_cast<uint32_t>(data[k]);
            else
                return static_cast<uint32_t>((data[k >> 1] >> ((k & 1u) * 4u)) & 0xFu);
        };
        uint8_t *vram = m_vram.data();
        const uint32_t block = b.dbp, bw = b.dbw, dx = m_transfer.trxpos.dsax, dy = m_transfer.trxpos.dsay;
        std::bitset<512> moved; // pages outside capture this run changed (one new version at the end)
        uint32_t lo = 512u, hi = 0u;
        uint64_t writes = 0u, same = 0u, groups = 0u;
        for (uint64_t k = 0; k < n;)
        {
            const uint32_t y = (dy + m_transferY) & 2047u;
            if constexpr (Psm == GS_PSM_CT32 || Psm == GS_PSM_CT16 || Psm == GS_PSM_CT16S)
            {
                constexpr uint32_t W = L::Group, Bpp = 32u / W; // a block: 8 x 8 pixels of 4 bytes, 16 x 8 of 2
                if (m_uploadBlocks && m_transferX == 0u && ((dx | w) & (W - 1u)) == 0u && (y & 7u) == 0u && n - k >= static_cast<uint64_t>(w) * 8u && dx + w <= 2048u)
                {
                    // Eight whole rows: each block is 256 bytes in a row. CT32: its pixels two by two in the format's own order; 16 bit:
                    // 8 bytes hold pixels i, i + 8, i + 1, i + 9 of a row.
                    bool captured = false;
                    for (uint32_t bx = 0; bx < w && !captured; bx += W)
                        captured = m_capturePages[L::byteOf(addressOf<Psm>(block, bw, dx + bx, y)) >> 13];
                    if (!captured)
                    {
                        const uint8_t *from = data + k * Bpp;
                        const size_t pitch = static_cast<size_t>(w) * Bpp;
                        for (uint32_t bx = 0; bx < w; bx += W)
                        {
                            const uint32_t at = L::byteOf(addressOf<Psm>(block, bw, dx + bx, y));
                            uint64_t was[32], now[32], other = 0u;
                            std::memcpy(was, vram + at, sizeof(was));
                            for (uint32_t r = 0; r < 8u; ++r)
                            {
                                const uint8_t *row = from + r * pitch + bx * Bpp;
                                for (uint32_t c = 0; c < 4u; ++c)
                                    if constexpr (Bpp == 4u)
                                        std::memcpy(&now[L::column(r, c * 2u) >> 3], row + c * 8u, 8u);
                                    else
                                    {
                                        uint32_t left, right;
                                        std::memcpy(&left, row + c * 4u, 4u);
                                        std::memcpy(&right, row + 16u + c * 4u, 4u);
                                        const auto apart = [](uint64_t v) { return (v | v << 16) & 0x0000FFFF0000FFFFull; };
                                        now[(r >> 1) * 8u + (L::column(r, c * 2u) >> 3)] = apart(left) | apart(right) << 16;
                                    }
                            }
                            for (uint32_t i = 0; i < 32u; ++i)
                                other |= was[i] ^ now[i];
                            if (other)
                                std::memcpy(vram + at, now, sizeof(now));
                            if (m_sameWrites)
                            {
                                if (!other)
                                    same += W * 8u;
                                else
                                    for (uint32_t i = 0; i < 32u; ++i)
                                        for (uint32_t bit = 0; bit < 64u; bit += Bpp * 8u)
                                            same += static_cast<uint32_t>((was[i] ^ now[i]) >> bit << (64u - Bpp * 8u) >> (64u - Bpp * 8u)) ? 0u : 1u;
                            }
                            if (!m_sameWrites || other)
                            {
                                const uint32_t page = at >> 13;
                                moved[page] = true;
                                lo = std::min(lo, page);
                                hi = std::max(hi, page);
                            }
                        }
                        const uint64_t pixels = static_cast<uint64_t>(w) * 8u;
                        writes += pixels;
                        groups += pixels / L::Group;
                        m_blocksStored += w / W;
                        k += pixels;
                        m_transferY += 8u;
                        continue;
                    }
                }
            }
            const uint64_t rowEnd = k + std::min<uint64_t>(n - k, w - m_transferX); // this row's pixels in the run
            while (k < rowEnd)
            {
                const uint32_t x = (dx + m_transferX) & 2047u;
                const uint32_t first = x & (L::Group - 1u);
                const uint32_t count = static_cast<uint32_t>(std::min<uint64_t>(rowEnd - k, L::Group - first));
                const uint32_t base = addressOf<Psm>(block, bw, x - first, y) - L::column(y, 0u);
                const uint32_t page = L::byteOf(base + L::column(y, first)) >> 13;
                uint32_t touched = 0u, bits = 0u;
                if (m_capturePages[page])
                    for (uint32_t i = first; i < first + count; ++i, ++k)
                    {
                        const bool changed = storeAt<Psm>(vram, base + L::column(y, i), valueAt(k), touched, bits);
                        noteWrite(touched, bits, changed); // per pixel, as write(): the masks of captured pages
                    }
                else
                {
                    uint32_t unchanged = 0u;
                    for (uint32_t i = first; i < first + count; ++i, ++k)
                        unchanged += storeAt<Psm>(vram, base + L::column(y, i), valueAt(k), touched, bits) ? 0u : 1u;
                    writes += count;
                    if (m_sameWrites)
                        same += unchanged;
                    if (!m_sameWrites || unchanged < count)
                    {
                        moved[page] = true;
                        lo = std::min(lo, page);
                        hi = std::max(hi, page);
                    }
                }
                m_transferX += count;
                ++groups;
            }
            if (m_transferX == w)
            {
                m_transferX = 0;
                ++m_transferY;
            }
        }
        m_writes += writes;
        m_unchangedWrites += same;
        m_fastPixels += n;
        m_spanGroups += groups;
        if (lo <= hi)
        {
            ++m_writeVersion;
            for (uint32_t page = lo; page <= hi; ++page)
                if (moved[page])
                {
                    m_pageVersion[page] = m_writeVersion;
                    m_pageBy[page] = ByWrite;
                }
        }
        return static_cast<size_t>(n * kBits / 8u);
    }

    void GSMemory::upload(const uint8_t *data, size_t bytes)
    {
        if (!m_transferActive)
            return;
        const GSBitBltBuf &b = m_transfer.bitbltbuf;
        const uint32_t bits = transferBits(b.dpsm);
        const uint32_t w = m_transfer.trxreg.rrw, h = m_transfer.trxreg.rrh;
        // n5-1: the formats with a run loop of their own (not 24-bit, not Z: those keep one write() per pixel).
        // n6-1: with m_uploadSpan, uploadSpan (the same stores, an address per group of a block row).
        size_t (GSMemory::*run)(const uint8_t *, size_t) = nullptr;
        if (m_fastUpload)
            switch (b.dpsm)
            {
            case GS_PSM_CT32: run = m_uploadSpan ? &GSMemory::uploadSpan<GS_PSM_CT32> : &GSMemory::uploadRun<GS_PSM_CT32>; break;
            case GS_PSM_CT16: run = m_uploadSpan ? &GSMemory::uploadSpan<GS_PSM_CT16> : &GSMemory::uploadRun<GS_PSM_CT16>; break;
            case GS_PSM_CT16S: run = m_uploadSpan ? &GSMemory::uploadSpan<GS_PSM_CT16S> : &GSMemory::uploadRun<GS_PSM_CT16S>; break;
            case GS_PSM_T8: run = m_uploadSpan ? &GSMemory::uploadSpan<GS_PSM_T8> : &GSMemory::uploadRun<GS_PSM_T8>; break;
            case GS_PSM_T8H: run = m_uploadSpan ? &GSMemory::uploadSpan<GS_PSM_T8H> : &GSMemory::uploadRun<GS_PSM_T8H>; break;
            case GS_PSM_T4: run = m_uploadSpan ? &GSMemory::uploadSpan<GS_PSM_T4> : &GSMemory::uploadRun<GS_PSM_T4>; break;
            case GS_PSM_T4HL: run = m_uploadSpan ? &GSMemory::uploadSpan<GS_PSM_T4HL> : &GSMemory::uploadRun<GS_PSM_T4HL>; break;
            case GS_PSM_T4HH: run = m_uploadSpan ? &GSMemory::uploadSpan<GS_PSM_T4HH> : &GSMemory::uploadRun<GS_PSM_T4HH>; break;
            default: break;
            }
        // Pixels are packed little-endian; 4-bit pixels low nibble first.
        for (size_t i = 0; i < bytes && m_transferY < h; ++i)
        {
            // n5-1: while no pixel is split across uploads, the whole pixels go through the run loop; the bytes of a
            // pixel the data ends inside (and a 4-bit transfer's odd last pixel) take the byte loop below.
            if (run && m_pendingCount == 0u)
            {
                i += (this->*run)(data + i, bytes - i);
                if (i >= bytes || m_transferY >= h)
                    break;
            }
            m_pendingBits |= static_cast<uint32_t>(data[i]) << m_pendingCount;
            m_pendingCount += 8;
            while (m_pendingCount >= bits && m_transferY < h)
            {
                const uint32_t value = bits == 32 ? m_pendingBits : (m_pendingBits & ((1u << bits) - 1u));
                write(b.dpsm, b.dbp, b.dbw, (m_transfer.trxpos.dsax + m_transferX) & 2047u,
                      (m_transfer.trxpos.dsay + m_transferY) & 2047u, value);
                m_pendingBits = bits == 32 ? 0u : m_pendingBits >> bits;
                m_pendingCount -= bits;
                if (++m_transferX == w)
                {
                    m_transferX = 0;
                    ++m_transferY;
                }
            }
        }
        if (m_transferY >= h)
            m_transferActive = false;
    }

    void GSMemory::gpuWrote(const std::bitset<512> &pages)
    {
        const std::bitset<512> any = pages & m_validAny;
        if (any.none())
            return;
        for (uint32_t page = 0; page < 512; ++page)
            if (any[page])
                std::fill_n(m_valid.begin() + static_cast<std::ptrdiff_t>(page * 2048u), 2048u, 0u);
        m_validAny &= ~pages;
    }

    bool GSMemory::clutLoadWanted(const GSTex0Reg &tex0) const
    {
        if (!isIndexedPsm(tex0.psm))
            return false;
        switch (tex0.cld)
        {
        case 1u:
        case 2u:
        case 3u:
            return true;
        case 4u:
            return m_clutCbp[0] != tex0.cbp;
        case 5u:
            return m_clutCbp[1] != tex0.cbp;
        default: // 0, 6, 7: no load
            return false;
        }
    }

    template <typename F> void GSMemory::clutTexels(const GSTex0Reg &tex0, const GSTexClutReg &texclut, F &&fn) const
    {
        const bool sixteen = tex0.cpsm == GS_PSM_CT16 || tex0.cpsm == GS_PSM_CT16S;
        const uint32_t entries = fourBit(tex0.psm) ? 16u : 256u;
        const uint32_t base = (static_cast<uint32_t>(tex0.csa) & (sixteen ? 0x1Fu : 0x0Fu)) << 4u;
        // CSM1, 256 32-bit entries: only the entries from CSA on are loaded (the GS's CLUT buffer halves).
        const bool suffix = tex0.csm == 0u && !sixteen && entries == 256u;
        for (uint32_t entry = suffix ? base : 0u; entry < entries; ++entry)
        {
            uint32_t x, y, bw = 1u;
            if (tex0.csm == 0u)
            {
                // CSM1: 8 x 2 blocks of entries; with 256 entries bits 3 and 4 of the index are swapped.
                const uint32_t i = (entry & ~0x18u) | ((entry & 0x08u) << 1u) | ((entry & 0x10u) >> 1u);
                x = i & 0x0Fu;
                y = i >> 4u;
            }
            else
            {
                bw = texclut.cbw != 0u ? texclut.cbw : 1u;
                x = (static_cast<uint32_t>(texclut.cou) << 4u) + entry;
                y = texclut.cov;
            }
            fn((suffix ? entry : base + entry) & (sixteen ? 0x1FFu : 0x0FFu), bw, x, y);
        }
    }

    void GSMemory::clutWord(const GSTex0Reg &tex0, uint32_t bw, uint32_t x, uint32_t y, uint32_t &address, uint32_t &bits)
    {
        if (tex0.cpsm == GS_PSM_CT16 || tex0.cpsm == GS_PSM_CT16S)
        {
            address = (tex0.cpsm == GS_PSM_CT16 ? GSPSMCT16::addrPSMCT16(tex0.cbp, bw, x, y) : GSPSMCT16::addrPSMCT16S(tex0.cbp, bw, x, y)) &
                      kByteMask & ~1u;
            bits = 0xFFFFu << ((address & 2u) * 8u);
        }
        else
        {
            address = GSPSMCT32::addrPSMCT32(tex0.cbp, bw, x, y) & kByteMask & ~3u;
            bits = tex0.cpsm == GS_PSM_CT24 ? 0x00FFFFFFu : 0xFFFFFFFFu;
        }
    }

    GSMemory::ClutSource GSMemory::clutSource(const GSTex0Reg &tex0, const GSTexClutReg &texclut, const std::bitset<512> &stale) const
    {
        const bool sixteen = tex0.cpsm == GS_PSM_CT16 || tex0.cpsm == GS_PSM_CT16S;
        const bool thirtyTwo = tex0.cpsm == GS_PSM_CT32 || tex0.cpsm == GS_PSM_CT24;
        if (!clutLoadWanted(tex0) || (!sixteen && !thirtyTwo))
            return ClutSource::NoLoad;
        if (stale.none())
            return ClutSource::Written;
        if (m_valid.empty())
            return ClutSource::Stale;
        bool written = true;
        clutTexels(tex0, texclut, [&](uint32_t, uint32_t bw, uint32_t x, uint32_t y)
        {
            if (!written)
                return;
            uint32_t address, bits;
            clutWord(tex0, bw, x, y, address, bits);
            if (stale[address >> 13] && (m_valid[address >> 2] & bits) != bits)
                written = false;
        });
        return written ? ClutSource::Written : ClutSource::Stale;
    }

    bool GSMemory::clutMatches(const GSTex0Reg &tex0, const GSTexClutReg &texclut, const std::bitset<512> &stale, const uint8_t *gpu) const
    {
        bool same = true;
        clutTexels(tex0, texclut, [&](uint32_t, uint32_t bw, uint32_t x, uint32_t y)
        {
            uint32_t address, bits, cpu, other;
            clutWord(tex0, bw, x, y, address, bits);
            if (!stale[address >> 13])
                return;
            address &= ~3u;
            std::memcpy(&cpu, m_vram.data() + address, 4);
            std::memcpy(&other, gpu + address, 4);
            if ((cpu ^ other) & bits)
                same = false;
        });
        return same;
    }

    void GSMemory::clutLoadKey(const GSTex0Reg &tex0, const GSTexClutReg &texclut, uint64_t &key, uint64_t &key2)
    {
        // Every register value clutTexels() and read() take, unmasked (exact); TEXCLUT only for CSM2.
        key = static_cast<uint64_t>(tex0.cbp) | (static_cast<uint64_t>(tex0.cpsm) << 32u) | (static_cast<uint64_t>(tex0.csa) << 40u) |
              (static_cast<uint64_t>(tex0.csm) << 48u) | (static_cast<uint64_t>(fourBit(tex0.psm) ? 1u : 0u) << 56u);
        key2 = tex0.csm != 0u ? static_cast<uint64_t>(texclut.cbw) | (static_cast<uint64_t>(texclut.cou) << 8u) |
                                    (static_cast<uint64_t>(texclut.cov) << 16u)
                              : 0u;
    }

    uint32_t GSMemory::paletteKeyOf(const GSTex0Reg &tex0)
    {
        return (fourBit(tex0.psm) ? 1u : 0u) | (static_cast<uint32_t>(tex0.cpsm) << 1) | (static_cast<uint32_t>(tex0.csm) << 9) |
               (static_cast<uint32_t>(tex0.csa) << 17);
    }

    void GSMemory::loadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
    {
        if (!clutLoadWanted(tex0))
            return;
        if (tex0.cld == 2u || tex0.cld == 4u)
            m_clutCbp[0] = tex0.cbp;
        else if (tex0.cld == 3u || tex0.cld == 5u)
            m_clutCbp[1] = tex0.cbp;
        const bool sixteen = tex0.cpsm == GS_PSM_CT16 || tex0.cpsm == GS_PSM_CT16S;
        const bool thirtyTwo = tex0.cpsm == GS_PSM_CT32 || tex0.cpsm == GS_PSM_CT24;
        if (!sixteen && !thirtyTwo)
            return;
        ++m_clutLoads;
        bool moved = false;
        // n6-2: a kept load of the same registers whose pages kept their versions (no write, no read-back since) read
        // the same bytes: its entries are this load's.
        ClutLoad *kept = nullptr;   // the entry replayed or filled by this load
        ClutLoad *record = nullptr; // the entry this full load fills
        bool layoutKnown = false;   // record's pages, slot order and count are this key's already (only bytes changed)
        size_t keptIndex = 0;
        if (m_clutPages)
        {
            uint64_t key, key2;
            clutLoadKey(tex0, texclut, key, key2);
            keptIndex = static_cast<size_t>((key * 0x9E3779B97F4A7C15ull ^ key2 * 0xC2B2AE3D27D4EB4Full) >> 60u);
            ClutLoad &entry = m_clutKept[keptIndex];
            const bool sameKey = entry.key == key && entry.key2 == key2;
            bool same = sameKey;
            for (uint32_t i = 0; same && i < entry.pageCount; ++i)
                same = m_pageVersion[entry.pages[i]] == entry.version[i] && m_rawVersion[entry.pages[i]] == entry.raw[i];
            if (same)
            {
                ++m_clutReplays;
                for (uint32_t i = 0; i < entry.count; ++i)
                {
                    const uint32_t slot = (entry.first + i) & entry.mask;
                    moved |= m_clut[slot] != entry.low[i];
                    m_clut[slot] = entry.low[i];
                    if (entry.high)
                    {
                        moved |= m_clut[slot + 256u] != entry.hi[i];
                        m_clut[slot + 256u] = entry.hi[i];
                    }
                }
                kept = &entry;
            }
            else
            {
                record = &entry;
                // The pages, the slot order and the count follow from the registers alone: a load of the same key
                // only takes the new entries (copied from the buffer below).
                layoutKnown = sameKey;
                if (!sameKey)
                {
                    entry.key = key;
                    entry.key2 = key2;
                    entry.paletteKey = paletteKeyOf(tex0);
                    entry.pageCount = 0;
                    entry.count = 0;
                    entry.first = (static_cast<uint32_t>(tex0.csa) & (sixteen ? 0x1Fu : 0x0Fu)) << 4u; // clutTexels' slot order
                    entry.mask = sixteen ? 0x1FFu : 0x0FFu;
                    entry.high = !sixteen;
                }
                entry.appliedVersion = UINT64_MAX;
                entry.hashValid = false;
            }
        }
        bool overflow = false;
        uint32_t lastPage = UINT32_MAX;
        if (!kept)
            clutTexels(tex0, texclut, [&](uint32_t slot, uint32_t bw, uint32_t x, uint32_t y)
            {
                // A new key's layout: the word clutWord() names (read()'s address and bits for these formats) gives the
                // texel and its page.
                const bool layout = record && !layoutKnown && !overflow;
                uint32_t raw, address = 0, bits = 0;
                if (layout)
                {
                    clutWord(tex0, bw, x, y, address, bits);
                    if (sixteen)
                    {
                        uint16_t v;
                        std::memcpy(&v, m_vram.data() + address, 2);
                        raw = v;
                    }
                    else
                    {
                        std::memcpy(&raw, m_vram.data() + address, 4);
                        raw &= bits;
                    }
                }
                else
                    raw = read(tex0.cpsm, tex0.cbp, bw, x, y);
                const uint16_t low = static_cast<uint16_t>(raw), high = static_cast<uint16_t>(raw >> 16);
                moved |= m_clut[slot] != low;
                m_clut[slot] = low;
                if (!sixteen)
                {
                    moved |= m_clut[slot + 256u] != high;
                    m_clut[slot + 256u] = high;
                }
                if (!layout)
                    return;
                if (record->count >= 256u || ((record->first + record->count) & record->mask) != slot)
                {
                    overflow = true; // not the slot order the replay assumes (never expected)
                    return;
                }
                ++record->count;
                const uint32_t page = (address >> 13) & 511u;
                if (page == lastPage)
                    return;
                lastPage = page;
                bool known = false;
                for (uint32_t i = record->pageCount; !known && i-- > 0;)
                    known = record->pages[i] == page;
                if (known)
                    return;
                if (record->pageCount == record->pages.size())
                {
                    overflow = true;
                    return;
                }
                record->pages[record->pageCount++] = static_cast<uint16_t>(page);
            });
        if (record)
        {
            if (overflow)
                record->key = UINT64_MAX; // not kept
            else
            {
                // Distinct slots (consecutive, count <= mask + 1): the buffer holds exactly what this load wrote.
                for (uint32_t i = 0; i < record->count; ++i)
                {
                    const uint32_t slot = (record->first + i) & record->mask;
                    record->low[i] = m_clut[slot];
                    if (record->high)
                        record->hi[i] = m_clut[slot + 256u];
                }
                for (uint32_t i = 0; i < record->pageCount; ++i)
                {
                    record->version[i] = m_pageVersion[record->pages[i]];
                    record->raw[i] = m_rawVersion[record->pages[i]];
                }
                kept = record;
            }
        }
        if (!moved)
            ++m_clutSame;
        // n5-2: a load that left every entry as it was keeps the version (the buffer is the one the open draw used).
        if (moved || !m_paletteCache)
            ++m_clutVersion;
        if (kept)
        {
            kept->appliedVersion = m_clutVersion;
            m_clutLast = static_cast<int>(keptIndex);
        }
    }

    uint32_t GSMemory::clutEntry(const GSTexaReg &texa, uint32_t index, const GSTex0Reg &tex0) const
    {
        const bool sixteen = tex0.cpsm == GS_PSM_CT16 || tex0.cpsm == GS_PSM_CT16S;
        const uint32_t base = (static_cast<uint32_t>(tex0.csa) & (sixteen ? 0x1Fu : 0x0Fu)) << 4u;
        const uint32_t source = fourBit(tex0.psm) ? (index & 0x0Fu) : index;
        uint32_t slot = (base + source) & (sixteen ? 0x1FFu : 0x0FFu);
        if (!sixteen && tex0.csm == 0u && !fourBit(tex0.psm))
            slot = std::min((source & 0xF0u) + base, 240u) + (source & 0x0Fu);
        switch (tex0.cpsm)
        {
        case GS_PSM_CT32:
            return static_cast<uint32_t>(m_clut[slot]) | (static_cast<uint32_t>(m_clut[slot + 256u]) << 16u);
        case GS_PSM_CT24:
            return applyTexa(texa, GS_PSM_CT24,
                             (static_cast<uint32_t>(m_clut[slot]) | (static_cast<uint32_t>(m_clut[slot + 256u]) << 16u)) & 0x00FFFFFFu);
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            return applyTexa(texa, tex0.cpsm, rgba5551(m_clut[slot]));
        default:
            return 0xFFFF00FFu;
        }
    }

    uint64_t GSMemory::paletteHash(const GSTex0Reg &tex0) const
    {
        if (!isIndexedPsm(tex0.psm))
            return 0u;
        ++m_paletteHashes;
        // n5-2: the hash depends on the CLUT buffer (its version) and, of the registers, on 4-bit or not, CPSM, CSM, CSA.
        PaletteSlot *cached = nullptr;
        const uint32_t key = paletteKeyOf(tex0);
        if (m_paletteCache)
        {
            cached = &m_paletteSlots[(key ^ (key >> 9) ^ (key >> 17)) & 7u];
            if (cached->version == m_clutVersion && cached->key == key)
            {
                ++m_paletteHits;
                return cached->hash;
            }
        }
        // n6-2: the slots clutEntry reads for these registers are among those a load with the same CPSM, CSM, CSA and
        // 4-bit or not filled: while the buffer is as the kept load left it, its hash is this hash.
        const ClutLoad *kept = m_clutPages && m_clutLast >= 0 ? &m_clutKept[static_cast<size_t>(m_clutLast)] : nullptr;
        if (kept && (kept->appliedVersion != m_clutVersion || kept->paletteKey != key))
            kept = nullptr;
        if (kept && kept->hashValid)
        {
            ++m_clutHashHits;
            if (cached)
            {
                cached->version = m_clutVersion;
                cached->key = key;
                cached->hash = kept->hash;
            }
            return kept->hash;
        }
        // The entries clutEntry reads: every slot a 4- or 8-bit index can reach with this CSA/CPSM/CSM.
        GSTexaReg texa{};
        uint64_t hash = 1469598103934665603ull;
        const uint32_t entries = fourBit(tex0.psm) ? 16u : 256u;
        for (uint32_t i = 0; i < entries; ++i)
        {
            const uint32_t c = clutEntry(texa, i, tex0);
            hash = fnv1a(&c, sizeof(c), hash);
        }
        if (cached)
        {
            cached->version = m_clutVersion;
            cached->key = key;
            cached->hash = hash;
        }
        if (kept)
        {
            kept->hashValid = true;
            kept->hash = hash;
        }
        return hash;
    }

    bool GSMemory::decodeTexture(const GSTex0Reg &tex0, const GSTexaReg &texa, uint32_t width, uint32_t height,
                                 std::vector<uint32_t> &out) const
    {
        out.assign(static_cast<size_t>(width) * height, 0xFFFF00FFu);
        const uint32_t bw = tex0.tbw;
        std::array<uint32_t, 256> palette{};
        const bool indexed = isIndexedPsm(tex0.psm);
        if (indexed)
            for (uint32_t i = 0; i < (fourBit(tex0.psm) ? 16u : 256u); ++i)
                palette[i] = clutEntry(texa, i, tex0);
        switch (tex0.psm)
        {
        case GS_PSM_CT32:
        case GS_PSM_CT24:
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z32:
        case GS_PSM_Z24:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
        case GS_PSM_T8:
        case GS_PSM_T4:
        case GS_PSM_T8H:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
            break;
        default:
            return false;
        }
        for (uint32_t y = 0; y < height; ++y)
            for (uint32_t x = 0; x < width; ++x)
            {
                const uint32_t raw = read(tex0.psm, tex0.tbp0, bw, x, y);
                uint32_t c;
                if (indexed)
                    c = palette[raw & 0xFFu];
                else if (tex0.psm == GS_PSM_CT16 || tex0.psm == GS_PSM_CT16S)
                    c = applyTexa(texa, tex0.psm, rgba5551(static_cast<uint16_t>(raw)));
                else if (tex0.psm == GS_PSM_Z16 || tex0.psm == GS_PSM_Z16S)
                    c = rgba5551(static_cast<uint16_t>(raw)); // as the port's GS: no TEXA for Z formats
                else if (tex0.psm == GS_PSM_CT24)
                    c = applyTexa(texa, GS_PSM_CT24, raw);
                else
                    c = raw;
                out[static_cast<size_t>(y) * width + x] = c;
            }
        return true;
    }
}
