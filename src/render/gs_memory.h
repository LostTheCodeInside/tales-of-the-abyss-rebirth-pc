// GS local memory as the native renderer reads it (finding 011): a copy of the 4 MB, the CLUT buffer the GS keeps
// next to it, and texture decoding to RGBA8 (bytes r, g, b, a; alpha as the GS keeps it, 0x80 = 1.0).
#pragma once

#include "runtime/gs/gs_types.h"

#include <array>
#include <bitset>
#include <cstdint>
#include <vector>

namespace toa::render
{
    class GSMemory
    {
    public:
        static constexpr uint32_t kSize = 4u << 20u;

        GSMemory();

        uint8_t *data() { return m_vram.data(); }
        const uint8_t *data() const { return m_vram.data(); }

        // The CLUT buffer: 512 halfwords (32-bit entries split in two halves, as the GS stores them), and the CBP of
        // the last loads (CLD 2-5).
        // Change the buffer through loadClut() / setClut() only: they move clutVersion(), which paletteHash()'s cache keys on.
        std::array<uint16_t, 512> &clut() { return m_clut; }
        std::array<uint32_t, 2> &clutCbp() { return m_clutCbp; }
        // Counts CLUT loads (n5-2 with the palette cache: the loads that changed an entry): a draw's indexed texture is
        // decoded with the CLUT buffer of its own batches.
        uint64_t clutVersion() const { return m_clutVersion; }

        // One pixel of a frame buffer, Z buffer or texture format at (x, y) of the buffer at `block` (64-pixel
        // units of width `bw`): the raw value (32, 24, 16 bits or the index of T8/T4).
        uint32_t read(uint8_t psm, uint32_t block, uint32_t bw, uint32_t x, uint32_t y) const;

        // Writes one pixel (the inverse of read: 32, 24, 16 bits, an index or a nibble of the H formats).
        void write(uint8_t psm, uint32_t block, uint32_t bw, uint32_t x, uint32_t y, uint32_t value);

        // GS transfers: BITBLTBUF/TRXPOS/TRXREG/TRXDIR as the front end hands them over. Host to local takes the
        // image data of the following upload() calls (row by row over RRW x RRH); local to local copies at once.
        void beginTransfer(const GSTransferCommand &command);
        void upload(const uint8_t *data, size_t bytes);
        // Counts writes since the start (transfers, uploads, single pixels): texture caches compare it.
        uint64_t writeVersion() const { return m_writeVersion; }
        // The count at the latest write into any of `pages` (a texture is decoded again when it moved).
        uint64_t version(const std::bitset<512> &pages) const;
        uint64_t pageVersion(uint32_t page) const { return m_pageVersion[page & 511u]; }
        // n4-b b6: writes that leave the bytes as they were do not count as writes (default; off = every write does).
        void setSameWrites(bool on) { m_sameWrites = on; }
        uint64_t writes() const { return m_writes; }                   // pixels written (transfers, single pixels)
        uint64_t unchangedWrites() const { return m_unchangedWrites; } // of those, not counted (same bytes)
        // n5-1 (PS2X_NATIVE_FAST_UPLOAD, default off): host-to-local uploads of CT32, CT16, CT16S, T8, T8H, T4, T4HL and
        // T4HH store whole runs of pixels through one loop per format instead of one write() per pixel (the bytes,
        // counters and masks come out the same; the pages a run changed move to one new version at its end).
        void setFastUpload(bool on) { m_fastUpload = on; }
        uint64_t fastUploadPixels() const { return m_fastPixels; } // pixels stored by the fast path
        // n6-1 (PS2X_NATIVE_UPLOAD_SPAN, default off, acts with setFastUpload): the run loop takes one address, page and
        // capture check per group of a block row's pixels (8, 16 or 32 by format) instead of per pixel; the same stores,
        // counters, page versions and masks as n5-1's loop.
        void setUploadSpan(bool on) { m_uploadSpan = on; }
        // upload-1224 (with setUploadSpan): CT32, CT16 and CT16S on whole blocks go a block at a time, the same bytes and versions (the game sends nearly all textures so).
        void setUploadBlocks(bool on) { m_uploadBlocks = on; }
        uint64_t uploadBlocks() const { return m_blocksStored; }
        uint64_t uploadSpanGroups() const { return m_spanGroups; } // groups the n6-1 loop stored
        // n5-2 (PS2X_NATIVE_PALETTE_CACHE, default off): paletteHash() keeps its latest results per CLUT version and
        // the registers it reads, and a CLUT load that leaves every entry as it was keeps clutVersion() (the draw
        // before it goes on).
        void setPaletteCache(bool on) { m_paletteCache = on; }
        uint64_t paletteHashes() const { return m_paletteHashes; }     // paletteHash() calls for indexed formats
        uint64_t paletteHashHits() const { return m_paletteHits; }     // of those, answered from the cache
        uint64_t clutLoads() const { return m_clutLoads; }             // CLUT loads that filled the buffer
        uint64_t clutLoadsSame() const { return m_clutSame; }          // of those, every entry as it was
        // n6-2 (PS2X_NATIVE_CLUT_PAGES, default off): loadClut() keeps its latest loads per load registers (16,
        // direct-mapped) with the entries they read and the versions of the pages they read them from; a repeat load
        // whose pages are unchanged takes the entries from there instead of reading GS memory. paletteHash() reuses
        // the hash of the kept load that filled the buffer last while the buffer is as it left it. Counters and
        // clutVersion() move as without it.
        void setClutPages(bool on)
        {
            if (on && !m_clutPages) // the read-back versions were not kept while off
            {
                for (ClutLoad &entry : m_clutKept)
                    entry.key = UINT64_MAX;
                m_clutLast = -1;
            }
            m_clutPages = on;
        }
        uint64_t clutReplays() const { return m_clutReplays; }         // CLUT loads answered from a kept load
        uint64_t clutHashHits() const { return m_clutHashHits; }       // paletteHash() calls answered by a kept load
        // The bytes of `pages` change behind GSMemory's writes (the GPU copy's read-back into data()): kept CLUT loads
        // from them are void. load() counts its own.
        void rawWritten(const std::bitset<512> &pages);
        // n4-b b7: what moved a page's version last (PageBy).
        enum PageBy : uint8_t { ByWrite, ByCapturedWrite, ByGpu, ByLoad };
        uint8_t pageBy(uint32_t page) const { return m_pageBy[page & 511u]; }
        // The bytes write() just stored there are a target's pixels read back (GSRenderer::sync, no GPU copy of GS memory).
        void wroteTarget(const std::bitset<512> &pages)
        {
            for (size_t page = 0; page < pages.size(); ++page)
                if (pages[page])
                    m_pageBy[page] = ByGpu;
        }
        // Counts `pages` as written now (GSRenderer: a GPU pass changed them in the GPU's copy of GS memory, B5).
        void touch(const std::bitset<512> &pages)
        {
            if (pages.none())
                return;
            ++m_writeVersion;
            for (size_t page = 0; page < pages.size(); ++page)
                if (pages[page])
                {
                    m_pageVersion[page] = m_writeVersion;
                    m_pageBy[page] = ByGpu;
                }
        }

        // Replaces the 4 MB (a save state, the authoritative copy): every page counts as written; drops every capture.
        void load(const uint8_t *vram, size_t bytes);

        // Masked writes (s4g, PS2X_NATIVE_MASKED_WRITE): on the captured pages (their GPU copy is newer, the CPU
        // copy stale) write() also records, per 32-bit word, the bits it wrote (a PSMT4 nibble, a byte for T8 and
        // T8H, the top nibble for T4HL/T4HH, 3 bytes for 24-bit, a halfword for 16-bit); GSRenderer merges just
        // those bits into the GPU copy instead of reading the page back first.
        void captureWrites(const std::bitset<512> &pages);
        const std::bitset<512> &maskedPages() const { return m_maskDirty; } // captured pages with recorded bits
        const uint32_t *writtenMask(uint32_t page) const { return m_mask.data() + static_cast<size_t>(page & 511u) * 2048u; }
        // texpack-native: the bits write() wrote since the GPU's last store, per 32-bit word (null before the first capture).
        const uint32_t *validWords() const { return m_valid.empty() ? nullptr : m_valid.data(); }
        void clearWritten(const std::bitset<512> &pages);   // the masks of `pages` to zero (merged)
        void releaseWrites(const std::bitset<512> &pages);  // clearWritten and no more capture (the CPU copy is whole)
        // CLUT loads without a read-back (n4-2): of a captured page the bits write() wrote since the GPU last stored
        // into it are true in the CPU copy too (the rest of the page is stale). GSRenderer calls gpuWrote() for the
        // pages of every target store; clutSource() tells whether a CLUT load with these registers reads only such
        // bits in the pages `stale` (pages outside it count as whole), so it needs no fetch of them.
        void gpuWrote(const std::bitset<512> &pages);
        enum class ClutSource
        {
            Stale,   // reads bits only the GPU's copy has: fetch first
            Written, // every texel it reads is true in the CPU copy
            NoLoad,  // these registers load nothing (CLD 0, 6, 7; CLD 4, 5 with the same CBP; no CLUT format)
        };
        ClutSource clutSource(const GSTex0Reg &tex0, const GSTexClutReg &texclut, const std::bitset<512> &stale) const;
        // PS2X_NATIVE_CLUT_CPU=verify: whether the texels loadClut() would read from the pages in `stale` are the same
        // in `gpu`, a copy of the GPU's GS memory (kSize bytes; only the pages in `stale` need to be filled).
        bool clutMatches(const GSTex0Reg &tex0, const GSTexClutReg &texclut, const std::bitset<512> &stale, const uint8_t *gpu) const;
        // The CLUT buffer and CBPs of a save state.
        void setClut(const std::array<uint16_t, 512> &clut, const std::array<uint32_t, 2> &cbp);
        // A host to local transfer a save state left half done, `copied` of its pixels already in memory.
        void resumeTransfer(const GSTransferCommand &command, uint32_t copied);
        // The latest transfer command and how far a host-to-local one got (GSCpuBackend's GetTransferSnapshot and
        // export; a GPU-authoritative back end answers from here, finding 011 section 3.19).
        const GSTransferCommand &transfer() const { return m_transfer; }
        GSTransferSnapshot transferSnapshot() const
        {
            GSTransferSnapshot s;
            if (m_transferActive)
            {
                const uint32_t w = m_transfer.trxreg.rrw;
                s.direction = 0u;
                s.totalPixels = w * m_transfer.trxreg.rrh;
                s.copiedPixels = m_transferY * w + m_transferX;
                s.x = m_transfer.trxpos.dsax + m_transferX;
                s.y = m_transfer.trxpos.dsay + m_transferY;
            }
            return s;
        }

        // The 8 KB pages the rectangle (x, y, w, h) of a buffer of `psm` at `block` (64-pixel width bw) touches.
        static std::bitset<512> pagesOf(uint8_t psm, uint32_t block, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h);

        // A TEX0 write with CLD set: loads the CLUT buffer (GS rules: CLD 0-7, CSM1/CSM2, CSA, CT32/CT16).
        void loadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut);

        // The texture TEX0 names, width x height texels (2^TW x 2^TH), through the CLUT buffer for indexed formats.
        // Returns false (and magenta texels) for a format it does not decode.
        bool decodeTexture(const GSTex0Reg &tex0, const GSTexaReg &texa, uint32_t width, uint32_t height,
                           std::vector<uint32_t> &out) const;

        // Hash of the CLUT entries an indexed texture with these registers reads (0 for direct formats): part of the
        // texture cache key.
        uint64_t paletteHash(const GSTex0Reg &tex0) const;

        // One palette entry as decodeTexture expands it (TEXA applied for 16-bit CLUTs): the GPU decode's palette.
        uint32_t clutEntry(const GSTexaReg &texa, uint32_t index, const GSTex0Reg &tex0) const;

    private:

        std::vector<uint8_t> m_vram;
        std::array<uint16_t, 512> m_clut{};
        std::array<uint32_t, 2> m_clutCbp{};
        uint64_t m_clutVersion = 0;
        uint64_t m_writeVersion = 0;
        std::array<uint64_t, 512> m_pageVersion{}; // m_writeVersion at each page's latest write
        bool m_sameWrites = true;
        std::array<uint8_t, 512> m_pageBy{};
        uint64_t m_writes = 0, m_unchangedWrites = 0;
        std::vector<uint32_t> m_mask;              // masked writes: bits written per word (1M words, made on first capture)
        std::bitset<512> m_capturePages, m_maskDirty;
        std::vector<uint32_t> m_valid;             // captured pages: bits written since the GPU's last store (with m_mask)
        std::bitset<512> m_validAny;               // pages with bits in m_valid
        bool m_fastUpload = false;                 // n5-1
        uint64_t m_fastPixels = 0;
        bool m_uploadSpan = false;                 // n6-1
        bool m_uploadBlocks = true;                // upload-1224
        uint64_t m_blocksStored = 0;
        uint64_t m_spanGroups = 0;
        bool m_paletteCache = false;               // n5-2
        uint64_t m_clutLoads = 0, m_clutSame = 0;
        // n5-2: paletteHash() results, direct-mapped; key = CLUT version and the registers the hash reads.
        struct PaletteSlot
        {
            uint64_t version = UINT64_MAX, hash = 0;
            uint32_t key = 0;
        };
        mutable std::array<PaletteSlot, 8> m_paletteSlots{};
        mutable uint64_t m_paletteHashes = 0, m_paletteHits = 0;
        // n6-2: kept CLUT loads (setClutPages).
        struct ClutLoad
        {
            uint64_t key = UINT64_MAX, key2 = 0;  // clutLoadKey() of the load (every register it reads), UINT64_MAX: empty
            uint32_t paletteKey = 0;              // paletteKeyOf() of its TEX0
            uint32_t pageCount = 0;
            std::array<uint16_t, 8> pages{};      // the pages its texels are on
            std::array<uint64_t, 8> version{}, raw{}; // their m_pageVersion and m_rawVersion when it read them
            uint32_t first = 0, count = 0, mask = 0; // slots (first + i) & mask, i < count
            bool high = false;                    // 32-bit: also slot + 256
            std::array<uint16_t, 256> low{}, hi{};
            uint64_t appliedVersion = UINT64_MAX; // m_clutVersion after it filled the buffer last
            mutable bool hashValid = false;       // paletteHash() of paletteKey over its entries
            mutable uint64_t hash = 0;
        };
        bool m_clutPages = false;
        std::array<ClutLoad, 16> m_clutKept{};
        int m_clutLast = -1;                      // the kept load that filled the buffer last
        std::array<uint64_t, 512> m_rawVersion{};
        uint64_t m_rawCounter = 0, m_clutReplays = 0;
        mutable uint64_t m_clutHashHits = 0;
        static void clutLoadKey(const GSTex0Reg &tex0, const GSTexClutReg &texclut, uint64_t &key, uint64_t &key2);
        static uint32_t paletteKeyOf(const GSTex0Reg &tex0);
        // The bookkeeping of one pixel write() stored: `touched` its byte, `bits` the bits of touched's word, `changed`
        // whether the bytes moved (n5-1 shares it with the fast upload path).
        void noteWrite(uint32_t touched, uint32_t bits, bool changed);
        // n5-1: stores the whole pixels of `bytes` (at most to the transfer's end) in the format Psm; returns the bytes used.
        template <uint8_t Psm> size_t uploadRun(const uint8_t *data, size_t bytes);
        // n6-1: uploadRun with an address per group of a block row (SpanLayout in gs_memory.cpp).
        template <uint8_t Psm> size_t uploadSpan(const uint8_t *data, size_t bytes);
        bool clutLoadWanted(const GSTex0Reg &tex0) const; // CLD and CBP say load (no state change)
        // The 32-bit word (byte address) read() loads a CLUT texel from, and the bits of it the texel uses.
        static void clutWord(const GSTex0Reg &tex0, uint32_t bw, uint32_t x, uint32_t y, uint32_t &address, uint32_t &bits);
        // Calls fn(slot, bw, x, y) for every CLUT buffer slot a load fills, with the texel it reads.
        template <typename F> void clutTexels(const GSTex0Reg &tex0, const GSTexClutReg &texclut, F &&fn) const;
        GSTransferCommand m_transfer{};
        uint32_t m_transferX = 0, m_transferY = 0;
        bool m_transferActive = false;
        uint32_t m_pendingBits = 0, m_pendingCount = 0; // leftover bits of a pixel split across uploads
    };

    bool isIndexedPsm(uint8_t psm);
}
