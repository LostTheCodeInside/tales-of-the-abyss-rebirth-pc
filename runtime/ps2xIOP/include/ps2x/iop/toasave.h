#pragma once

// ToA save store (PS2X_SAVE_FORMAT=toasave, off by default): the saves live as one file per save directory in
// <exe folder>/savedata/SLUS-21386/ instead of one 8 MB card image, while the game keeps seeing a normal card.
//
//  - open: the card image (superblock, FAT, directories, ECC) is built in memory from the .toasave files, each save
//    at the clusters and root entry it had on the card it was last read from (its layout section), so the image holds
//    every directory and file where the game's card had it: a save state carries mcman's cache of card clusters and
//    only matches a card with that layout. A save without a usable layout, or whose clusters collide with another's,
//    goes to the lowest free clusters (logged); with no layouts at all the allocation is fresh and contiguous (root at
//    cluster 0, then each save's directory and files).
//  - commit (the existing card commit points: mcserv's RPC reply, the exit commit): the image is decoded, and each
//    save directory whose content changed is written to its own file (temp + fsync + rename); the previous version
//    is kept as <name>.bak. A directory the game deleted becomes <name>.bak. A directory that does not decode (in the
//    middle of a write) is skipped: its last good file stays.
//  - import: once per card file (marker savedata/import.marker holds its SHA-256): its saves go into free slots, an occupied
//    slot (file or .bak) is kept as it is; nothing is overwritten (the card file is only read).
//  - export: exportCard() writes a PCSX2-compatible 8 MB .ps2 from the folder (toa --export-card <out.ps2>).
//  - PS2X_SAVE_JSON=1 (off by default): next to each save-NNN.toasave a save-NNN.json with the slot's place, play time, gald,
//    encounters, hits and party (name, level, HP, TP), written in the same commit; display only (see saveInfoJson).
//
// File names: BASLUS-21386_TOA_NNN -> save-NNN.toasave, BASLUS-21386_TOASYS -> system.toasave, any other directory
// -> dir-<name, characters outside [A-Za-z0-9_-] as %XX>.toasave. Each file is self-contained (its icons included).
//
// .toasave layout (little endian): a 96-byte header
//   0 "TOASAVE\0", 8 u16 version (1), 10 u16 header size (96), 12 u32 flags (0), 16 game code[16] ("SLUS-21386"),
//   32 u32 order (the directory's index in the card's root when written), 36 u32 slot (NNN, 0xFFFFFFFF otherwise),
//   40 i64 save time (unix seconds, UTC), 48 u64 payload length, 56 SHA-256 of header bytes 0..55 + payload,
//   88 8 reserved bytes (0)
// then the payload: the directory's own 512-byte entry in the root, u32 entry count, and per entry its raw 512-byte
// directory entry, u32 flags (1 = a file whose data follows), u32 data length, the data. The fields a card's
// allocation decides are stored as 0 (canonical(): the directory's first cluster, "."'s parent cluster and index, each
// file's first cluster) and set when the card is built; names, modes, attributes, times and data stay as they were.
// After the content, inside the payload (so under the SHA-256), the layout section (encodeLayout): "TLAY", the root
// entry index, the root's entry count, then u32 length + clusters for the root's chain, the directory's chain and,
// after a u32 count, each file with data in entry order. A layout section that does not read is ignored (logged).
//
// Header-only, no runtime dependencies (the launcher can use it as well). Not thread-safe: one SaveStore per card,
// used under the card's lock.

#include "ps2x/iop/pngenc.h"
#include <mutex>
#include <functional>
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <ctime>
#include <filesystem>
#include <initializer_list>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace ps2x::toasave
{
    // A path as UTF-8 text, for logs and notes. path::string() converts to the Windows code page there and throws on
    // a name that page cannot hold (a save folder under a non-ASCII user name, a stray file in it).
    inline std::string pathText(const std::filesystem::path &path)
    {
        const std::u8string text = path.u8string();
        return std::string(reinterpret_cast<const char *>(text.data()), text.size());
    }
    inline bool asciiName(std::string_view name)
    {
        return std::all_of(name.begin(), name.end(), [](char c) { return static_cast<unsigned char>(c) < 0x80u; });
    }

    inline constexpr std::string_view kGameCode = TOA_S("SLUS-21386");
    inline constexpr std::string_view kSlotPrefix = TOA_S("BASLUS-21386_TOA_");
    inline constexpr std::string_view kSystemDir = TOA_S("BASLUS-21386_TOASYS");
    inline constexpr std::string_view kExtension = ".toasave";
    inline constexpr std::string_view kImportMarker = "import.marker"; // sha256 of the imported card file, the time
    inline constexpr std::string_view kParkedExt = ".parked"; // a toasave file kept aside (never read as a slot): <stem>-card-<stamp>.parked

    inline constexpr uint32_t kPage = 512u;
    inline constexpr uint32_t kRawPage = 528u;
    inline constexpr uint32_t kPages = 16384u;
    inline constexpr uint32_t kCluster = 1024u;
    inline constexpr uint32_t kClusters = 8192u;
    inline constexpr uint32_t kEntry = 512u;
    inline constexpr uint64_t kImageSize = uint64_t{kRawPage} * kPages;
    inline constexpr uint32_t kFirstIfc = 8u;
    inline constexpr uint32_t kFatClusters = 32u;
    inline constexpr uint32_t kAllocOffset = 41u;
    inline constexpr uint32_t kBackup1 = 1023u;
    inline constexpr uint32_t kBackup2 = 1022u;
    inline constexpr uint32_t kAllocEnd = 8135u;
    inline constexpr uint32_t kFatFree = 0x7FFFFFFFu;
    inline constexpr uint32_t kFatEnd = 0xFFFFFFFFu;
    inline constexpr uint16_t kExists = 0x8000u;
    inline constexpr uint16_t kDirectory = 0x0020u;
    inline constexpr uint32_t kHeaderSize = 96u;
    inline constexpr uint16_t kVersion = 1u;
    inline constexpr uint32_t kEntryData = 1u;
    inline constexpr uint32_t kNoSlot = 0xFFFFFFFFu;
    inline constexpr uint32_t kGameSlots = 50u; // the saves the game lists (sub_002E08E0 sets the count, the same in both releases), numbered from 0 in the directory names
    // The number the game's autosave writes to (autosave_card.h kSlot, the last row of the Load list). It stays off while a save of the
    // player's is there, so an import leaves it free. The Japanese release has no autosave.
    inline constexpr uint32_t kAutosaveSlot = kGameCode.substr(0, 4) == "SLUS" ? kGameSlots - 1u : kNoSlot;
    inline constexpr uint64_t kMaxFile = 32ull << 20; // a card holds 8 MB; anything larger is not a save file

    inline bool enabled()
    {
        static const bool on = []
        {
            const char *value = std::getenv("PS2X_SAVE_FORMAT");
            return value && std::string_view(value) == "toasave";
        }();
        return on;
    }

    // <exe folder>/savedata/SLUS-21386 for the card folder <exe folder>/memcards.
    inline std::filesystem::path folderFor(const std::filesystem::path &memcards)
    {
        return memcards.parent_path() / "savedata" / std::string(kGameCode);
    }

    inline void log(const char *format, ...)
    {
        char text[1024];
        va_list args;
        va_start(args, format);
        std::vsnprintf(text, sizeof(text), format, args);
        va_end(args);
        std::fprintf(stderr, "[toasave] %s\n", text);
    }

    // ---- bytes -------------------------------------------------------------------------------------------------
    inline uint16_t rd16(const uint8_t *p) { return uint16_t(p[0] | p[1] << 8); }
    inline uint32_t rd32(const uint8_t *p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
    inline uint64_t rd64(const uint8_t *p) { return uint64_t(rd32(p)) | uint64_t(rd32(p + 4)) << 32; }
    inline void wr16(uint8_t *p, uint16_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
    inline void wr32(uint8_t *p, uint32_t v)
    {
        for (int i = 0; i < 4; ++i)
            p[i] = uint8_t(v >> (8 * i));
    }
    inline void wr64(uint8_t *p, uint64_t v)
    {
        wr32(p, uint32_t(v));
        wr32(p + 4, uint32_t(v >> 32));
    }
    inline void put32(std::vector<uint8_t> &out, uint32_t v)
    {
        uint8_t b[4];
        wr32(b, v);
        out.insert(out.end(), b, b + 4);
    }

    // ---- SHA-256 (FIPS 180-4) ----------------------------------------------------------------------------------
    class Sha256
    {
    public:
        void update(const void *data, size_t size)
        {
            const uint8_t *p = static_cast<const uint8_t *>(data);
            m_bits += uint64_t(size) * 8u;
            while (size > 0u)
            {
                const size_t take = (std::min)(size, size_t{64} - m_used);
                std::memcpy(m_buffer + m_used, p, take);
                m_used += take;
                p += take;
                size -= take;
                if (m_used == 64u)
                {
                    block(m_buffer);
                    m_used = 0u;
                }
            }
        }
        std::array<uint8_t, 32> finish()
        {
            const uint64_t bits = m_bits;
            const uint8_t one = 0x80u, zero = 0u;
            update(&one, 1u);
            while (m_used != 56u)
                update(&zero, 1u);
            uint8_t length[8];
            for (int i = 0; i < 8; ++i)
                length[i] = uint8_t(bits >> (56 - 8 * i));
            update(length, 8u);
            std::array<uint8_t, 32> out{};
            for (int i = 0; i < 8; ++i)
                for (int j = 0; j < 4; ++j)
                    out[size_t(4 * i + j)] = uint8_t(m_h[i] >> (24 - 8 * j));
            return out;
        }

    private:
        static uint32_t rotr(uint32_t x, int r) { return x >> r | x << (32 - r); }
        void block(const uint8_t *p)
        {
            static constexpr uint32_t k[64] = {
                0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
                0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
                0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
                0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
                0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
                0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
                0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
                0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
            uint32_t w[64];
            for (int i = 0; i < 16; ++i)
                w[i] = uint32_t(p[4 * i]) << 24 | uint32_t(p[4 * i + 1]) << 16 | uint32_t(p[4 * i + 2]) << 8 | p[4 * i + 3];
            for (int i = 16; i < 64; ++i)
            {
                const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
                const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
                w[i] = w[i - 16] + s0 + w[i - 7] + s1;
            }
            uint32_t a = m_h[0], b = m_h[1], c = m_h[2], d = m_h[3], e = m_h[4], f = m_h[5], g = m_h[6], h = m_h[7];
            for (int i = 0; i < 64; ++i)
            {
                const uint32_t t1 = h + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
                const uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
                h = g;
                g = f;
                f = e;
                e = d + t1;
                d = c;
                c = b;
                b = a;
                a = t1 + t2;
            }
            m_h[0] += a;
            m_h[1] += b;
            m_h[2] += c;
            m_h[3] += d;
            m_h[4] += e;
            m_h[5] += f;
            m_h[6] += g;
            m_h[7] += h;
        }
        uint32_t m_h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
        uint8_t m_buffer[64] = {};
        size_t m_used = 0u;
        uint64_t m_bits = 0u;
    };

    // ---- card ECC: the Hamming code of each 128-byte quarter of a page (tools/mcformat.py's ecc()) ---------------
    inline void ecc128(const uint8_t *chunk, uint8_t out[3])
    {
        struct Tables
        {
            uint8_t parity[256];
            uint8_t column[256];
        };
        static const Tables t = []
        {
            Tables r{};
            const uint8_t masks[7] = {0x55, 0x33, 0x0F, 0x00, 0xAA, 0xCC, 0xF0};
            for (int b = 0; b < 256; ++b)
            {
                const auto parity = [](int v)
                {
                    int n = 0;
                    for (; v; v &= v - 1)
                        ++n;
                    return uint8_t(n & 1);
                };
                r.parity[b] = parity(b);
                uint8_t column = 0u;
                for (int i = 0; i < 7; ++i)
                    column = uint8_t(column | parity(b & masks[i]) << i);
                r.column[b] = column;
            }
            return r;
        }();
        uint8_t column = 0x77u, line0 = 0x7Fu, line1 = 0x7Fu;
        for (int i = 0; i < 128; ++i)
        {
            column ^= t.column[chunk[i]];
            if (t.parity[chunk[i]])
            {
                line0 ^= uint8_t(~i & 0x7F);
                line1 ^= uint8_t(i);
            }
        }
        out[0] = uint8_t(column & 0x77u);
        out[1] = line0;
        out[2] = line1;
    }

    // A programmed page: 512 data bytes, 12 bytes of ECC, 4 zero bytes (as a format writes them).
    inline void program(uint8_t *raw)
    {
        for (uint32_t q = 0; q < 4u; ++q)
            ecc128(raw + 128u * q, raw + kPage + 3u * q);
        std::memset(raw + kPage + 12u, 0, 4u);
    }

    // ---- the logical content of one save directory ---------------------------------------------------------------
    struct Entry
    {
        std::array<uint8_t, kEntry> raw{};
        uint32_t flags = 0u;       // kEntryData: a file whose data is stored (its cluster is set when the card is built)
        std::vector<uint8_t> data; // the file's bytes (its length field)
    };

    struct Dir
    {
        std::array<uint8_t, kEntry> self{}; // the directory's entry in the root
        std::vector<Entry> entries;         // "." and ".." first, as on the card (deleted entries kept as they are)
        bool operator==(const Dir &o) const
        {
            if (self != o.self || entries.size() != o.entries.size())
                return false;
            for (size_t i = 0; i < entries.size(); ++i)
                if (entries[i].raw != o.entries[i].raw || entries[i].flags != o.entries[i].flags || entries[i].data != o.entries[i].data)
                    return false;
            return true;
        }
    };

    inline std::string entryName(const uint8_t *entry)
    {
        const char *name = reinterpret_cast<const char *>(entry + 0x40);
        return std::string(name, strnlen(name, 32u));
    }

    // The file name a directory is stored under (one name per directory name, and back).
    inline std::string fileNameFor(const std::string &dir)
    {
        if (dir.size() == kSlotPrefix.size() + 3u && dir.compare(0, kSlotPrefix.size(), kSlotPrefix) == 0 &&
            std::all_of(dir.end() - 3, dir.end(), [](char c) { return c >= '0' && c <= '9'; }))
            return "save-" + dir.substr(kSlotPrefix.size()) + std::string(kExtension);
        if (dir == kSystemDir)
            return "system" + std::string(kExtension);
        std::string out = "dir-";
        for (const unsigned char c : dir)
        {
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')
                out += char(c);
            else
            {
                char hex[4];
                std::snprintf(hex, sizeof(hex), "%%%02X", c);
                out += hex;
            }
        }
        return out + std::string(kExtension);
    }

    inline uint32_t slotOf(const std::string &dir)
    {
        const std::string file = fileNameFor(dir);
        return file.compare(0, 5, "save-") == 0 ? uint32_t(std::stoul(file.substr(5, 3))) : kNoSlot;
    }

    // The directory name of the lowest free number, the autosave's only when no other one is free; empty: all are taken.
    // taken(file name): that save file, or what is left of one, is there.
    template <typename Taken>
    std::string freeSlotName(const Taken &taken)
    {
        for (const bool autosave : {false, true})
            for (uint32_t n = 0u; n < kGameSlots; ++n)
            {
                char number[12];
                std::snprintf(number, sizeof(number), "%03u", n);
                const std::string name = std::string(kSlotPrefix) + number;
                if ((n == kAutosaveSlot) == autosave && !taken(fileNameFor(name)))
                    return name;
            }
        return {};
    }

    // ---- reading a card image ------------------------------------------------------------------------------------
    class CardView
    {
    public:
        // rawPage / pages: the game's card (8 MB with ECC) unless the launcher's import reads another size.
        CardView(const uint8_t *data, size_t size, uint32_t rawPage = kRawPage, uint32_t pages = kPages)
            : m_d(data), m_n(size), m_raw(rawPage), m_pages(pages) {}

        bool parse()
        {
            if (m_n < uint64_t{m_raw} * m_pages || std::memcmp(m_d, "Sony PS2 Memory Card Format ", 28) != 0)
                return false;
            const uint8_t *sb = m_d;
            if (rd16(sb + 0x28) != kPage || rd16(sb + 0x2A) != 2u || rd16(sb + 0x2C) != 16u)
                return false;
            m_clusters = rd32(sb + 0x30);
            m_allocOffset = rd32(sb + 0x34);
            m_allocEnd = rd32(sb + 0x38);
            m_root = rd32(sb + 0x3C);
            m_backup2 = rd32(sb + 0x44);
            // alloc_end is relative to the allocation start on a 1.0 card (8135 of 8192 clusters) but an absolute end on the
            // 1.1.0.0 cards PCSX2 makes (8176 with alloc_offset 41), so it is only held to the card size; every cluster
            // index that is read is bounded by inRange() instead (an index past the file fails that one read).
            if (m_clusters == 0u || m_clusters > m_pages / 2u || m_allocOffset >= m_clusters || m_allocEnd > m_clusters ||
                !inRange(m_root))
                return false;
            for (uint32_t i = 0; i < 32u; ++i)
                m_ifc[i] = rd32(sb + 0x50 + 4u * i);
            return true;
        }

        // A cluster index relative to the allocation start that is inside the allocatable area and inside the file.
        bool inRange(uint32_t rel) const { return rel < m_allocEnd && uint64_t{rel} + m_allocOffset < m_clusters; }

        uint32_t root() const { return m_root; }
        uint32_t allocEnd() const { return m_allocEnd; }
        const uint8_t *page(uint32_t p) const { return p < m_pages ? m_d + size_t{p} * m_raw : nullptr; }
        const uint8_t *half(uint32_t rel, uint32_t index) const { return page((rel + m_allocOffset) * 2u + index); }

        // A non-erased first page in backup block 2: mcman was in the middle of a block rewrite.
        bool backupPending() const
        {
            const uint8_t *p = page(m_backup2 * 16u);
            return p && std::any_of(p, p + kPage, [](uint8_t b) { return b != 0xFFu; });
        }

        // `count` clusters of the chain from `first`, each one marked in use; false when the chain is shorter or
        // leaves the card.
        bool chain(uint32_t first, uint32_t count, std::vector<uint32_t> &out) const
        {
            out.clear();
            uint32_t c = first;
            for (uint32_t k = 0; k < count; ++k)
            {
                uint32_t v = 0u;
                if (!inRange(c) || !fat(c, v) || !(v & 0x80000000u))
                    return false;
                out.push_back(c);
                if (k + 1u < count)
                {
                    if (v == kFatEnd)
                        return false;
                    c = v & 0x7FFFFFFFu;
                }
            }
            // a cluster twice in one chain is a loop (a real FAT never does that): the data would be one cluster repeated
            std::vector<uint32_t> sorted(out);
            std::sort(sorted.begin(), sorted.end());
            if (std::adjacent_find(sorted.begin(), sorted.end()) != sorted.end())
                return out.clear(), false;
            return true;
        }

        bool entries(uint32_t first, uint32_t count, std::vector<std::array<uint8_t, kEntry>> &out,
                     std::vector<uint32_t> *chainOut = nullptr) const
        {
            std::vector<uint32_t> local;
            std::vector<uint32_t> &clusters = chainOut ? *chainOut : local;
            if (count > m_allocEnd * 2u || !chain(first, (count + 1u) / 2u, clusters))
                return false;
            out.resize(count);
            for (uint32_t i = 0; i < count; ++i)
                std::memcpy(out[i].data(), half(clusters[i / 2u], i % 2u), kEntry);
            return true;
        }

        bool file(uint32_t first, uint32_t length, std::vector<uint8_t> &out, std::vector<uint32_t> *chainOut = nullptr) const
        {
            const uint64_t need = (uint64_t{length} + kCluster - 1u) / kCluster;
            std::vector<uint32_t> local;
            std::vector<uint32_t> &clusters = chainOut ? *chainOut : local;
            if (need > m_allocEnd || !chain(first, uint32_t(need), clusters))
                return false;
            out.resize(length);
            for (uint32_t i = 0; i < length; i += kPage)
            {
                const uint32_t at = i / kPage;
                std::memcpy(out.data() + i, half(clusters[at / 2u], at % 2u), (std::min)(kPage, length - i));
            }
            return true;
        }

        // What the console's card driver gives out: it fills a card up to whole thousands of clusters (8000 of the 8135 on
        // an 8 MB card), the rest stays free for good. A game is told this number.
        uint32_t freeClusters() const
        {
            const uint32_t usable = m_allocEnd / 1000u * 1000u;
            uint32_t used = 0u, v = 0u;
            for (uint32_t c = 0; inRange(c); ++c)
                used += !fat(c, v) || (v & 0x80000000u) != 0u;
            return usable > used ? usable - used : 0u;
        }

    private:
        bool word(uint32_t cluster, uint32_t index, uint32_t &v) const
        {
            if (cluster >= m_clusters)
                return false;
            v = rd32(page(cluster * 2u + index / 128u) + (index % 128u) * 4u);
            return true;
        }
        bool fat(uint32_t rel, uint32_t &v) const
        {
            const uint32_t index = rel / 256u;
            uint32_t fatCluster = 0u;
            return index / 256u < 32u && word(m_ifc[index / 256u], index % 256u, fatCluster) && word(fatCluster, rel % 256u, v);
        }

        const uint8_t *m_d;
        size_t m_n;
        uint32_t m_raw, m_pages;
        uint32_t m_clusters = 0u, m_allocOffset = 0u, m_allocEnd = 0u, m_root = 0u, m_backup2 = 0u;
        std::array<uint32_t, 32> m_ifc{};
    };

    // Where a directory sat on the card it was read from (cluster numbers relative to the allocatable area). A card
    // is built with each directory at these clusters when they fit together, so the image the game gets back holds
    // every cluster where the card had it: a save state carries mcman's IOP-side state (its cache of card clusters),
    // and that state only matches a card with the same layout.
    struct Layout
    {
        bool valid = false;
        uint32_t index = 0u;                     // the directory's entry in the root
        uint32_t rootCount = 0u;                 // the root's entry count on that card
        std::vector<uint32_t> root;              // the root's cluster chain on that card
        std::vector<uint32_t> dir;               // the directory's own chain (its entries)
        std::vector<std::vector<uint32_t>> files; // each file with data (in entry order): its chain
        // the directory's own placement (the root's is the card's, the same in every directory of it)
        bool samePlace(const Layout &o) const { return valid == o.valid && index == o.index && dir == o.dir && files == o.files; }
    };

    struct Decoded
    {
        bool formatted = false;     // a superblock the store can read
        bool rootClean = false;     // the root and every live entry in it read back
        bool backupPending = false; // backup block 2 holds data (mcman inside a block rewrite)
        std::vector<Dir> dirs;      // the save directories that decode, in root order
        std::vector<Layout> layouts; // per directory: where it sat
        std::vector<uint32_t> order;
        std::vector<std::string> damaged; // live root entries that do not decode (names)
    };

    // The allocation fields to 0 (see the head of this file): the same save gives the same payload on any card.
    inline void canonical(Dir &d)
    {
        wr32(d.self.data() + 0x10, 0u);
        if (!d.entries.empty())
        {
            wr32(d.entries[0].raw.data() + 0x10, 0u);
            wr32(d.entries[0].raw.data() + 0x14, 0u);
        }
        for (Entry &e : d.entries)
            if ((e.flags & kEntryData) && !e.data.empty())
                wr32(e.raw.data() + 0x10, 0u);
    }

    inline bool decodeDir(const CardView &card, const uint8_t *self, Dir &out, Layout &where)
    {
        std::memcpy(out.self.data(), self, kEntry);
        const uint32_t count = rd32(self + 4);
        std::vector<std::array<uint8_t, kEntry>> raw;
        where.files.clear();
        if (count < 2u || !card.entries(rd32(self + 0x10), count, raw, &where.dir))
            return false;
        if ((rd16(raw[0].data()) & (kExists | kDirectory)) != (kExists | kDirectory))
            return false;
        out.entries.clear();
        out.entries.reserve(count);
        for (uint32_t i = 0; i < count; ++i)
        {
            Entry e;
            e.raw = raw[i];
            const uint16_t mode = rd16(e.raw.data());
            if (i >= 2u && (mode & kExists))
            {
                // A "directory" inside a save directory is not something a PS2 save holds; on the game's cards it is
                // an erased entry page (all 0xFF: mode 0xFFFF) left by an interrupted write. Kept byte for byte,
                // without data, so the rebuilt directory is the one the card held.
                if (mode & kDirectory)
                {
                    out.entries.push_back(std::move(e));
                    continue;
                }
                const uint32_t length = rd32(e.raw.data() + 4);
                if (length > 0u)
                {
                    where.files.emplace_back();
                    if (!card.file(rd32(e.raw.data() + 0x10), length, e.data, &where.files.back()))
                        return false;
                }
                e.flags = kEntryData;
            }
            out.entries.push_back(std::move(e));
        }
        canonical(out);
        return true;
    }

    inline Decoded decodeCard(const uint8_t *image, size_t size)
    {
        Decoded r;
        CardView card(image, size);
        if (!card.parse())
            return r;
        r.formatted = true;
        r.backupPending = card.backupPending();
        const uint8_t *dot = card.half(card.root(), 0u);
        const uint32_t count = rd32(dot + 4);
        std::vector<std::array<uint8_t, kEntry>> root;
        std::vector<uint32_t> rootChain;
        if ((rd16(dot) & (kExists | kDirectory)) != (kExists | kDirectory) || count < 2u ||
            !card.entries(card.root(), count, root, &rootChain))
            return r;
        r.rootClean = true;
        std::set<std::string> names;
        for (uint32_t i = 2; i < count; ++i)
        {
            const uint8_t *e = root[i].data();
            const uint16_t mode = rd16(e);
            if (!(mode & kExists))
                continue;
            const std::string name = entryName(e);
            Dir dir;
            Layout where;
            if (!(mode & kDirectory) || name.empty() || !names.insert(name).second || !decodeDir(card, e, dir, where))
            {
                r.damaged.push_back(name);
                r.rootClean = false;
                continue;
            }
            where.valid = true;
            where.index = i;
            where.rootCount = count;
            where.root = rootChain;
            r.dirs.push_back(std::move(dir));
            r.layouts.push_back(std::move(where));
            r.order.push_back(i);
        }
        return r;
    }

    // ---- building a card image -----------------------------------------------------------------------------------
    struct Built
    {
        std::vector<uint8_t> image;
        std::vector<bool> placed;    // per input directory: on the card (false: no room)
        std::vector<bool> relocated; // per input directory: its layout did not fit, so it got other clusters
        std::vector<Layout> layouts; // per input directory: where it is on this image (valid when placed)
    };

    inline uint32_t clustersOf(const Dir &d)
    {
        uint32_t n = uint32_t((d.entries.size() + 1u) / 2u);
        for (const Entry &e : d.entries)
            if (e.flags & kEntryData)
                n += uint32_t((e.data.size() + kCluster - 1u) / kCluster);
        return n;
    }

    // The layout has a chain of the right length for the directory's entries and for each of its files.
    inline bool layoutFits(const Dir &d, const Layout &l)
    {
        if (!l.valid || l.dir.size() != (d.entries.size() + 1u) / 2u)
            return false;
        size_t f = 0u;
        for (const Entry &e : d.entries)
        {
            if (!(e.flags & kEntryData) || e.data.empty())
                continue;
            if (f >= l.files.size() || l.files[f].size() != (e.data.size() + kCluster - 1u) / kCluster)
                return false;
            ++f;
        }
        return f == l.files.size();
    }

    // layouts (optional; parallel to dirs, null entries allowed): where each directory sat. The root takes the
    // largest root a layout knows (a root only grows on a card); a directory goes to its layout's clusters and root
    // entry when they are free and of the right length, otherwise to the lowest free clusters and the first free root
    // entry (relocated). Without a usable root layout every directory is placed afresh: the root at cluster 0, then
    // each directory's entries and files, in input order, contiguous.
    inline Built buildCard(const std::vector<const Dir *> &dirs, const std::vector<const Layout *> *layouts = nullptr)
    {
        Built out;
        const size_t count = dirs.size();
        out.placed.assign(count, false);
        out.relocated.assign(count, false);
        out.layouts.assign(count, Layout{});
        const auto hint = [&](size_t i) -> const Layout *
        {
            const Layout *l = layouts && i < layouts->size() ? (*layouts)[i] : nullptr;
            return l && l->valid ? l : nullptr;
        };
        std::vector<uint8_t> used(kAllocEnd, 0u);
        uint32_t freeCount = kAllocEnd;
        // all of the chains, or none (a chain that leaves the area or meets a taken cluster, even its own)
        const auto claim = [&](std::initializer_list<const std::vector<uint32_t> *> chains, const std::vector<std::vector<uint32_t>> *more)
        {
            std::vector<uint32_t> taken;
            bool ok = true;
            const auto one = [&](const std::vector<uint32_t> &chain)
            {
                for (const uint32_t c : chain)
                {
                    if (c >= kAllocEnd || used[c])
                        return false;
                    used[c] = 1u;
                    taken.push_back(c);
                }
                return true;
            };
            for (const std::vector<uint32_t> *chain : chains)
                ok = ok && one(*chain);
            if (more)
                for (const std::vector<uint32_t> &chain : *more)
                    ok = ok && one(chain);
            if (!ok)
                for (const uint32_t c : taken)
                    used[c] = 0u;
            else
                freeCount -= uint32_t(taken.size());
            return ok;
        };
        uint32_t cursor = 0u;
        const auto take = [&](uint32_t k) // the k lowest free clusters (the caller checked freeCount)
        {
            std::vector<uint32_t> chain;
            while (chain.size() < k)
            {
                while (used[cursor])
                    ++cursor;
                used[cursor] = 1u;
                chain.push_back(cursor);
            }
            freeCount -= k;
            return chain;
        };

        const Layout *rootHint = nullptr;
        for (size_t i = 0; i < count; ++i)
        {
            const Layout *l = hint(i);
            if (l && l->rootCount >= 2u && l->rootCount <= kAllocEnd * 2u && l->root.size() == (l->rootCount + 1u) / 2u &&
                (!rootHint || l->rootCount > rootHint->rootCount))
                rootHint = l;
        }
        if (rootHint && !claim({&rootHint->root}, nullptr))
            rootHint = nullptr;
        std::vector<uint32_t> rootChain;
        std::vector<int64_t> owner; // per root entry: the input directory (-1: free, -2: "." and "..")
        if (rootHint)
        {
            rootChain = rootHint->root;
            owner.assign(rootHint->rootCount, -1);
            owner[0] = owner[1] = -2;
            for (size_t i = 0; i < count; ++i)
            {
                const Layout *l = hint(i);
                if (!l || !layoutFits(*dirs[i], *l) || l->index < 2u || l->index >= owner.size() || owner[l->index] != -1 ||
                    !claim({&l->dir}, &l->files))
                    continue;
                owner[l->index] = int64_t(i);
                out.placed[i] = true;
                out.layouts[i] = *l;
            }
        }
        for (size_t i = 0; i < count; ++i)
            out.relocated[i] = hint(i) && !out.placed[i];

        std::vector<size_t> fresh;
        for (size_t i = 0; i < count; ++i)
            if (!out.placed[i])
                fresh.push_back(i);
        if (!rootHint)
        {
            uint32_t total = uint32_t((2u + fresh.size() + 1u) / 2u);
            uint32_t placedCount = 0u;
            for (const size_t i : fresh)
            {
                const uint64_t need = clustersOf(*dirs[i]);
                if (total + need <= kAllocEnd)
                {
                    total += uint32_t(need);
                    out.placed[i] = true;
                    ++placedCount;
                }
            }
            rootChain = take((2u + placedCount + 1u) / 2u);
            owner.assign(2u + placedCount, -1);
            owner[0] = owner[1] = -2;
        }
        for (const size_t i : fresh)
        {
            const Dir &d = *dirs[i];
            uint32_t index = 2u;
            while (index < owner.size() && owner[index] != -1)
                ++index;
            if (rootHint)
            {
                const uint32_t grow = index / 2u >= rootChain.size() ? 1u : 0u;
                if (uint64_t{clustersOf(d)} + grow > freeCount)
                    continue;
                if (grow)
                    rootChain.push_back(take(1u)[0]);
                if (index >= owner.size())
                    owner.resize(index + 1u, -1);
                out.placed[i] = true;
            }
            else if (!out.placed[i])
                continue;
            owner[index] = int64_t(i);
            Layout &l = out.layouts[i];
            l = Layout{};
            l.valid = true;
            l.index = index;
            l.dir = take(uint32_t((d.entries.size() + 1u) / 2u));
            for (const Entry &e : d.entries)
                if ((e.flags & kEntryData) && !e.data.empty())
                    l.files.push_back(take(uint32_t((e.data.size() + kCluster - 1u) / kCluster)));
        }
        const uint32_t rootCount = uint32_t(owner.size());
        for (size_t i = 0; i < count; ++i)
            if (out.placed[i])
            {
                out.layouts[i].rootCount = rootCount;
                out.layouts[i].root = rootChain;
            }

        std::vector<uint8_t> &img = out.image;
        img.assign(size_t(kImageSize), 0xFFu);
        std::vector<uint8_t> programmed(kPages, 0u);
        const auto pageData = [&](uint32_t p)
        {
            programmed[p] = 1u;
            return img.data() + size_t{p} * kRawPage;
        };
        const auto putHalf = [&](uint32_t rel, uint32_t index, const uint8_t *data, size_t size)
        {
            uint8_t *p = pageData((rel + kAllocOffset) * 2u + index);
            if (size)
                std::memcpy(p, data, size);
        };
        std::vector<uint32_t> fat(kFatClusters * 256u, kFatEnd);
        std::fill(fat.begin(), fat.begin() + kAllocEnd, kFatFree);
        const auto link = [&](const std::vector<uint32_t> &chain)
        {
            for (size_t k = 0; k < chain.size(); ++k)
                fat[chain[k]] = k + 1u < chain.size() ? 0x80000000u | chain[k + 1u] : kFatEnd;
        };
        // every page of an allocated cluster is programmed (0xFF padding past the data, as the card shows)
        const auto putEntries = [&](const std::vector<uint32_t> &chain, const std::vector<std::array<uint8_t, kEntry>> &entries)
        {
            const uint32_t n = uint32_t(entries.size());
            for (uint32_t i = 0; i < (n + 1u) / 2u * 2u; ++i)
                putHalf(chain[i / 2u], i % 2u, i < n ? entries[i].data() : nullptr, i < n ? kEntry : 0u);
        };

        std::vector<std::array<uint8_t, kEntry>> root(rootCount); // free entries: all 0 (mode 0, not in use)
        const auto dotEntry = [](std::array<uint8_t, kEntry> &e, uint16_t mode, uint32_t length, const char *name)
        {
            e.fill(0u);
            wr16(e.data(), mode);
            wr32(e.data() + 4, length);
            // created / modified: a fixed time (2000-01-01 00:00:00), so the same saves give the same image
            const uint8_t tod[8] = {0, 0, 0, 0, 1, 1, 0xD0, 0x07};
            std::memcpy(e.data() + 0x08, tod, 8);
            std::memcpy(e.data() + 0x18, tod, 8);
            std::memcpy(e.data() + 0x40, name, std::strlen(name));
        };
        dotEntry(root[0], 0x8427u, rootCount, ".");
        dotEntry(root[1], 0xA426u, 0u, "..");
        wr32(root[0].data() + 0x10, rootChain[0]);
        for (uint32_t index = 2u; index < rootCount; ++index)
        {
            if (owner[index] < 0)
                continue;
            const Dir &d = *dirs[size_t(owner[index])];
            const Layout &l = out.layouts[size_t(owner[index])];
            const uint32_t n = uint32_t(d.entries.size());
            std::vector<std::array<uint8_t, kEntry>> entries(n);
            size_t f = 0u;
            for (uint32_t k = 0; k < n; ++k)
            {
                const Entry &e = d.entries[k];
                entries[k] = e.raw;
                if (!(e.flags & kEntryData) || e.data.empty())
                    continue;
                const std::vector<uint32_t> &chain = l.files[f++];
                const uint32_t length = uint32_t(e.data.size());
                wr32(entries[k].data() + 0x10, chain[0]);
                link(chain);
                for (uint32_t at = 0; at < uint32_t(chain.size()) * 2u; ++at)
                {
                    const uint32_t from = at * kPage;
                    putHalf(chain[at / 2u], at % 2u, e.data.data() + (std::min)(from, length),
                            from < length ? (std::min)(kPage, length - from) : 0u);
                }
            }
            // "." of a directory: the parent's cluster and this directory's index in it
            wr32(entries[0].data() + 0x10, rootChain[0]);
            wr32(entries[0].data() + 0x14, index);
            link(l.dir);
            putEntries(l.dir, entries);
            root[index] = d.self;
            wr32(root[index].data() + 4, n);
            wr32(root[index].data() + 0x10, l.dir[0]);
        }
        link(rootChain);
        putEntries(rootChain, root);

        // superblock, indirect FAT, FAT
        uint8_t *sb = pageData(0u);
        std::memcpy(sb, "Sony PS2 Memory Card Format ", 28);
        std::memcpy(sb + 28, "1.2.0.0\0\0\0\0\0", 12);
        wr16(sb + 0x28, uint16_t(kPage));
        wr16(sb + 0x2A, 2u);
        wr16(sb + 0x2C, 16u);
        wr16(sb + 0x2E, 0xFF00u);
        wr32(sb + 0x30, kClusters);
        wr32(sb + 0x34, kAllocOffset);
        wr32(sb + 0x38, kAllocEnd);
        wr32(sb + 0x3C, rootChain[0]);
        wr32(sb + 0x40, kBackup1);
        wr32(sb + 0x44, kBackup2);
        std::memset(sb + 0x48, 0, 8);
        for (uint32_t i = 0; i < 32u; ++i)
            wr32(sb + 0x50 + 4u * i, i == 0u ? kFirstIfc : 0u);
        std::memset(sb + 0xD0, 0xFF, 128);
        sb[0x150] = 2u;
        sb[0x151] = 0x52u;
        sb[0x152] = sb[0x153] = 0u;
        std::vector<uint32_t> ifc(256u, kFatEnd);
        for (uint32_t i = 0; i < kFatClusters; ++i)
            ifc[i] = kFirstIfc + 1u + i;
        const auto putWords = [&](uint32_t cluster, const uint32_t *words)
        {
            for (uint32_t h = 0; h < 2u; ++h)
            {
                uint8_t *p = pageData(cluster * 2u + h);
                for (uint32_t w = 0; w < 128u; ++w)
                    wr32(p + 4u * w, words[128u * h + w]);
            }
        };
        putWords(kFirstIfc, ifc.data());
        for (uint32_t i = 0; i < kFatClusters; ++i)
            putWords(kFirstIfc + 1u + i, fat.data() + 256u * i);
        for (uint32_t p = 0; p < kPages; ++p)
            if (programmed[p])
                program(img.data() + size_t{p} * kRawPage);
        return out;
    }

    // ---- .toasave files ------------------------------------------------------------------------------------------
    inline std::vector<uint8_t> encodePayload(const Dir &d)
    {
        std::vector<uint8_t> out(d.self.begin(), d.self.end());
        put32(out, uint32_t(d.entries.size()));
        for (const Entry &e : d.entries)
        {
            out.insert(out.end(), e.raw.begin(), e.raw.end());
            put32(out, e.flags);
            put32(out, uint32_t(e.data.size()));
            out.insert(out.end(), e.data.begin(), e.data.end());
        }
        return out;
    }

    // end: where the directory's content ends (bytes after it are allowed); null: the content fills `size`.
    inline bool decodePayload(const uint8_t *p, size_t size, Dir &d, std::string &why, size_t *end = nullptr)
    {
        size_t at = 0u;
        const auto take = [&](size_t n) { return size - at >= n; };
        if (!take(kEntry + 4u))
            return why = "payload too short", false;
        std::memcpy(d.self.data(), p, kEntry);
        at += kEntry;
        const uint32_t count = rd32(p + at);
        at += 4u;
        if ((rd16(d.self.data()) & (kExists | kDirectory)) != (kExists | kDirectory) || entryName(d.self.data()).empty())
            return why = "not a save directory", false;
        if (count < 2u || count > kAllocEnd * 2u)
            return why = "bad entry count", false;
        d.entries.assign(count, Entry{});
        for (uint32_t i = 0; i < count; ++i)
        {
            Entry &e = d.entries[i];
            if (!take(kEntry + 8u))
                return why = "payload too short", false;
            std::memcpy(e.raw.data(), p + at, kEntry);
            e.flags = rd32(p + at + kEntry);
            const uint32_t length = rd32(p + at + kEntry + 4u);
            at += kEntry + 8u;
            if (!take(length))
                return why = "payload too short", false;
            e.data.assign(p + at, p + at + length);
            at += length;
            const uint16_t mode = rd16(e.raw.data());
            if (e.flags & ~kEntryData)
                return why = "unknown entry flags", false;
            if ((e.flags & kEntryData) && (i < 2u || !(mode & kExists) || (mode & kDirectory) || rd32(e.raw.data() + 4) != length))
                return why = "file entry does not match its data", false;
            if (!(e.flags & kEntryData) && length != 0u)
                return why = "data on an entry without a file", false;
            if (i >= 2u && (mode & kExists) && !(mode & kDirectory) && !(e.flags & kEntryData))
                return why = "live entry without data", false;
        }
        if ((rd16(d.entries[0].raw.data()) & (kExists | kDirectory)) != (kExists | kDirectory))
            return why = "first entry is not \".\"", false;
        if (!end && at != size)
            return why = "trailing bytes in the payload", false;
        if (end)
            *end = at;
        canonical(d);
        return true;
    }

    // The layout section after the content: "TLAY", index, root count, then the root's, the directory's and each
    // file's chain (u32 length + clusters). It only says where the directory sat; a file without it is placed afresh.
    inline constexpr uint32_t kLayoutMagic = 0x59414C54u; // "TLAY"

    inline std::vector<uint8_t> encodeLayout(const Layout &l)
    {
        std::vector<uint8_t> out;
        if (!l.valid)
            return out;
        const auto chain = [&](const std::vector<uint32_t> &c)
        {
            put32(out, uint32_t(c.size()));
            for (const uint32_t v : c)
                put32(out, v);
        };
        put32(out, kLayoutMagic);
        put32(out, l.index);
        put32(out, l.rootCount);
        chain(l.root);
        chain(l.dir);
        put32(out, uint32_t(l.files.size()));
        for (const std::vector<uint32_t> &f : l.files)
            chain(f);
        return out;
    }

    // False: a section that does not read (the layout is then left out; the save itself is fine).
    inline bool decodeLayout(const uint8_t *p, size_t size, Layout &l)
    {
        l = Layout{};
        if (size == 0u)
            return true;
        size_t at = 0u;
        const auto word = [&](uint32_t &v)
        {
            if (size - at < 4u)
                return false;
            v = rd32(p + at);
            at += 4u;
            return true;
        };
        const auto chain = [&](std::vector<uint32_t> &c)
        {
            uint32_t n = 0u;
            if (!word(n) || n > kAllocEnd || uint64_t{n} * 4u > size - at)
                return false;
            c.resize(n);
            for (uint32_t &v : c)
                if (!word(v) || v >= kAllocEnd)
                    return false;
            return true;
        };
        uint32_t magic = 0u, files = 0u;
        if (!word(magic) || magic != kLayoutMagic || !word(l.index) || !word(l.rootCount) || !chain(l.root) ||
            !chain(l.dir) || !word(files) || files > kAllocEnd)
            return l = Layout{}, false;
        l.files.resize(files);
        for (std::vector<uint32_t> &f : l.files)
            if (!chain(f))
                return l = Layout{}, false;
        if (at != size)
            return l = Layout{}, false;
        l.valid = true;
        return true;
    }

    inline std::array<uint8_t, 32> fileDigest(const uint8_t *header, const uint8_t *payload, size_t size)
    {
        Sha256 h;
        h.update(header, 56u);
        h.update(payload, size);
        return h.finish();
    }

    inline std::vector<uint8_t> encodeFile(const Dir &d, const Layout &where, uint32_t order, int64_t saveTime)
    {
        std::vector<uint8_t> payload = encodePayload(d);
        const std::vector<uint8_t> layout = encodeLayout(where);
        payload.insert(payload.end(), layout.begin(), layout.end());
        std::vector<uint8_t> out(kHeaderSize, 0u);
        std::memcpy(out.data(), "TOASAVE\0", 8);
        wr16(out.data() + 8, kVersion);
        wr16(out.data() + 10, uint16_t(kHeaderSize));
        std::memcpy(out.data() + 16, kGameCode.data(), kGameCode.size());
        wr32(out.data() + 32, order);
        wr32(out.data() + 36, slotOf(entryName(d.self.data())));
        wr64(out.data() + 40, uint64_t(saveTime));
        wr64(out.data() + 48, payload.size());
        const auto digest = fileDigest(out.data(), payload.data(), payload.size());
        std::memcpy(out.data() + 56, digest.data(), 32);
        out.insert(out.end(), payload.begin(), payload.end());
        return out;
    }

    struct FileInfo
    {
        uint32_t order = 0u;
        uint32_t slot = kNoSlot;
        int64_t saveTime = 0;
        size_t contentSize = 0u; // the directory's content (the rest of the payload is the layout section)
        Layout layout;           // valid when the file has a layout section that reads
        bool layoutBad = false;  // a layout section that does not read (ignored)
    };

    inline bool decodeFile(const std::vector<uint8_t> &bytes, Dir &d, FileInfo &info, std::string &why)
    {
        const uint8_t *h = bytes.data();
        if (bytes.size() < kHeaderSize)
            return why = "shorter than its header (" + std::to_string(bytes.size()) + " bytes)", false;
        if (std::memcmp(h, "TOASAVE\0", 8) != 0)
            return why = "not a .toasave file", false;
        if (rd16(h + 8) != kVersion || rd16(h + 10) != kHeaderSize)
            return why = "version " + std::to_string(rd16(h + 8)) + " is not supported", false;
        char game[17] = {};
        std::memcpy(game, h + 16, 16);
        if (std::string_view(game) != kGameCode)
            return why = std::string("a save of another game (") + game + ")", false;
        const uint64_t length = rd64(h + 48);
        if (length != bytes.size() - kHeaderSize)
            return why = (length > bytes.size() - kHeaderSize ? "cut short: " : "longer than its header says: ") +
                         std::to_string(bytes.size() - kHeaderSize) + " of " + std::to_string(length) + " payload bytes",
                   false;
        if (std::memcmp(fileDigest(h, h + kHeaderSize, size_t(length)).data(), h + 56, 32) != 0)
            return why = "checksum mismatch (the file was changed or damaged)", false;
        size_t end = 0u;
        if (!decodePayload(h + kHeaderSize, size_t(length), d, why, &end))
            return false;
        info.contentSize = end;
        info.layoutBad = !decodeLayout(h + kHeaderSize + end, size_t(length) - end, info.layout);
        info.order = rd32(h + 32);
        info.slot = rd32(h + 36);
        info.saveTime = int64_t(rd64(h + 40));
        return true;
    }

    // The text of errno (strerror is deprecated on MSVC).
    inline std::string errnoText()
    {
        return std::error_code(errno, std::generic_category()).message();
    }

    // ---- save-NNN.png: the picture of a save (sf-thumb) ----------------------------------------------------------------
    // The place where the save was made: toa.exe takes one field frame when the game opens its menu (src/save_thumb.cpp
    // hooks sub_00341180) and keeps it here (setPending); the commit that writes a save slot writes it next to the file
    // as save-NNN.png (320x224 RGB, no text chunks, same temp + rename), and the json says where it came from
    // ("field", or "menu" when no field frame was kept and the frame at the commit (the menu on screen) was used).
    // PS2X_SAVE_THUMB=0 turns it off. An import never writes or changes a picture.
    namespace picture
    {
        struct Frame
        {
            std::vector<uint8_t> rgb; // width * height * 3
            uint32_t width = 0u;
            uint32_t height = 0u;
            uint64_t epoch = 0u; // the capturer's state-load count: a frame of before a state load is not used after it
        };
        using Source = std::function<bool(Frame &)>; // a frame of the screen now (the fallback at a commit), or false

        inline std::mutex &lock()
        {
            static std::mutex m;
            return m;
        }
        inline Frame &pendingFrame()
        {
            static Frame f;
            return f;
        }
        inline Source &source()
        {
            static Source s;
            return s;
        }
        using Epoch = std::function<uint64_t()>;
        inline Epoch &epochOf()
        {
            static Epoch e;
            return e;
        }
        inline void setEpoch(Epoch e)
        {
            std::lock_guard<std::mutex> guard(lock());
            epochOf() = std::move(e);
        }
        inline void setPending(Frame frame)
        {
            std::lock_guard<std::mutex> guard(lock());
            pendingFrame() = std::move(frame);
        }
        inline void clearPending() // a state load: the field frame belongs to the session before it
        {
            std::lock_guard<std::mutex> guard(lock());
            pendingFrame() = Frame{};
        }
        inline void setSource(Source s)
        {
            std::lock_guard<std::mutex> guard(lock());
            source() = std::move(s);
        }
        inline bool enabled()
        {
            static const bool on = []
            {
                const char *value = std::getenv("PS2X_SAVE_THUMB");
                return !(value && std::string_view(value) == "0");
            }();
            return on;
        }
        inline bool takePending(Frame &out) // a copy; the frame stays for the next save of the same menu session
        {
            std::lock_guard<std::mutex> guard(lock());
            if (pendingFrame().rgb.empty() || (epochOf() && pendingFrame().epoch != epochOf()()))
                return false;
            out = pendingFrame();
            return true;
        }
        inline std::string fileFor(const std::string &file) // save-NNN.toasave -> save-NNN.png (empty for other files)
        {
            if (file.size() != 8u + kExtension.size() || file.compare(0, 5, "save-") != 0)
                return {};
            return file.substr(0, 8) + ".png";
        }
    } // namespace picture

    // ---- save-NNN.json: a readable summary of a save slot (PS2X_SAVE_JSON=1, off by default) --------------------------
    // Display only: the game never reads it and a missing or bad one never blocks anything. Written in the same
    // commit as the slot's .toasave (temp + fsync + rename), removed when the game deletes the slot. Only fields
    // that the game's own Load screen shows (checked against screenshots of it) are written; the rest of the game
    // file is not interpreted.
    //   game file BASLUS-21386_TOA_NNN, 49096 bytes, little endian:
    //     0x2c u32 gald      0x30 u32 play time in frames (60 per second)      0x38 u32 encounters      0x3c u32 hits
    //     0x4c NUL-ended place name (72 bytes)
    //     0x94 + 48 * i, i < 6: a party member: +0x04 name (16 bytes, NUL-ended; empty = no member), +0x14 level,
    //                           +0x20 HP, +0x24 TP (the current values the Load screen shows)
    inline constexpr size_t kGameFileSize = 49096u;
    inline constexpr size_t kPlaceAt = 0x4Cu, kPlaceSize = 72u, kMemberAt = 0x94u, kMemberSize = 48u, kMembers = 6u;

    inline bool jsonEnabled()
    {
        static const bool on = []
        {
            const char *value = std::getenv("PS2X_SAVE_JSON");
            return value && std::string_view(value) == "1";
        }();
        return on;
    }

    // save-001.toasave -> save-001.json ("" for a file that is not a slot).
    inline std::string jsonFileFor(const std::string &file)
    {
        if (file.compare(0, 5, "save-") != 0 || file.size() != 5u + 3u + kExtension.size())
            return {};
        return file.substr(0, 8) + ".json";
    }

    // The UTC time as ISO 8601 (days-from-civil, no time zone database).
    inline std::string isoTime(int64_t t)
    {
        int64_t days = t / 86400, rest = t % 86400;
        if (rest < 0)
            rest += 86400, --days;
        const int64_t z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097, doe = z - era * 146097;
        const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
        const int64_t mp = (5 * doy + 2) / 153, d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9;
        const int64_t y = yoe + era * 400 + (m <= 2 ? 1 : 0);
        char text[96];
        std::snprintf(text, sizeof(text), "%04lld-%02lld-%02lldT%02lld:%02lld:%02lldZ", (long long)y, (long long)m, (long long)d,
                      (long long)(rest / 3600), (long long)(rest / 60 % 60), (long long)(rest % 60));
        return text;
    }

    // The summary of a save directory, "" when it is not a slot whose game file reads (an empty or cut slot).
    inline std::string saveInfoJson(const Dir &dir, int64_t savedAt)
    {
        const std::string name = entryName(dir.self.data());
        const uint32_t slot = slotOf(name);
        if (slot == kNoSlot)
            return {};
        const Entry *game = nullptr;
        for (const Entry &e : dir.entries)
            if ((e.flags & kEntryData) && entryName(e.raw.data()) == name)
                game = &e;
        if (!game || game->data.size() != kGameFileSize)
            return {};
        const uint8_t *d = game->data.data();
        const auto u32 = [&](size_t at) { return uint32_t(d[at]) | uint32_t(d[at + 1]) << 8 | uint32_t(d[at + 2]) << 16 | uint32_t(d[at + 3]) << 24; };
        // printable ASCII up to a NUL inside `size` bytes
        const auto text = [&](size_t at, size_t size, std::string &out)
        {
            out.clear();
            for (size_t i = 0; i < size; ++i)
            {
                const uint8_t c = d[at + i];
                if (c == 0u)
                    return true;
                if (c < 0x20u || c > 0x7Eu)
                    return false;
                out += char(c);
            }
            return false;
        };
        const auto quote = [](const std::string &v)
        {
            std::string q = "\"";
            for (const char c : v)
            {
                if (c == '"' || c == '\\')
                    q += '\\';
                q += c;
            }
            return q + "\"";
        };
        std::string place;
        if (!text(kPlaceAt, kPlaceSize, place) || place.empty())
            return {};
        char head[512];
        std::snprintf(head, sizeof(head),
                      "{\n  \"slot\": %u,\n  \"saved_at\": \"%s\",\n  \"saved_at_unix\": %lld,\n  \"place\": %s,\n  \"play_time_seconds\": %u,\n"
                      "  \"gald\": %u,\n  \"encounters\": %u,\n  \"hits\": %u,\n  \"party\": [",
                      slot, isoTime(savedAt).c_str(), (long long)savedAt, quote(place).c_str(), u32(0x30) / 60u, u32(0x2C), u32(0x38), u32(0x3C));
        std::string out = head;
        bool first = true;
        for (size_t i = 0; i < kMembers; ++i)
        {
            const size_t at = kMemberAt + i * kMemberSize;
            std::string member;
            if (d[at + 4] == 0u || !text(at + 4, 16, member))
                break;
            char row[160];
            std::snprintf(row, sizeof(row), "%s\n    {\"name\": %s, \"level\": %u, \"hp\": %u, \"tp\": %u}", first ? "" : ",",
                          quote(member).c_str(), u32(at + 0x14), u32(at + 0x20), u32(at + 0x24));
            out += row;
            first = false;
        }
        out += first ? "]\n}\n" : "\n  ]\n}\n";
        return out;
    }

    // ---- files: whole reads, atomic replacement -------------------------------------------------------------------
    inline bool readFile(const std::filesystem::path &path, std::vector<uint8_t> &out, uint64_t limit, std::string &why)
    {
        std::error_code error;
        const uint64_t size = std::filesystem::file_size(path, error);
        if (error)
            return why = error.message(), false;
        if (size > limit)
            return why = "too large (" + std::to_string(size) + " bytes)", false;
        std::FILE *f = nullptr;
#if defined(_WIN32)
        f = _wfopen(path.c_str(), L"rb");
#else
        f = std::fopen(path.c_str(), "rb");
#endif
        if (!f)
            return why = errnoText(), false;
        out.resize(size_t(size));
        const size_t got = size ? std::fread(out.data(), 1u, out.size(), f) : 0u;
        std::fclose(f);
        if (got != out.size())
            return why = "read error", false;
        return true;
    }

    // Makes a rename or a new file in `folder` durable (Linux; Windows renames are flushed by the file system).
    inline void syncFolder(const std::filesystem::path &folder)
    {
#if !defined(_WIN32)
        const int fd = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd >= 0)
        {
            (void)::fsync(fd);
            ::close(fd);
        }
#else
        (void)folder;
#endif
    }

    // path.tmp written + flushed to the disk, then renamed over path; path is either the old or the new file.
    inline bool writeAtomic(const std::filesystem::path &path, const std::vector<uint8_t> &bytes, std::string &why)
    {
        std::filesystem::path temporary = path;
        temporary += ".tmp";
        bool ok = true;
#if defined(_WIN32)
        const int fd = _wopen(temporary.c_str(), _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY, _S_IREAD | _S_IWRITE);
        if (fd < 0)
            return why = "create " + pathText(temporary) + ": " + errnoText(), false;
        for (size_t at = 0; ok && at < bytes.size();)
        {
            const int done = _write(fd, bytes.data() + at, unsigned((std::min)(bytes.size() - at, size_t{1} << 30)));
            ok = done > 0;
            at += ok ? size_t(done) : 0u;
        }
        ok = ok && _commit(fd) == 0;
        if (!ok)
            why = "write " + pathText(temporary) + ": " + errnoText();
        ok = _close(fd) == 0 && ok;
#else
        int fd;
        do
            fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        while (fd < 0 && errno == EINTR);
        if (fd < 0)
            return why = "create " + pathText(temporary) + ": " + errnoText(), false;
        for (size_t at = 0; ok && at < bytes.size();)
        {
            const ssize_t done = ::write(fd, bytes.data() + at, bytes.size() - at);
            if (done < 0 && errno == EINTR)
                continue;
            ok = done > 0;
            at += ok ? size_t(done) : 0u;
        }
        int synced;
        do
            synced = ok ? ::fsync(fd) : -1;
        while (ok && synced != 0 && errno == EINTR);
        ok = ok && synced == 0;
        if (!ok)
            why = "write " + pathText(temporary) + ": " + errnoText();
        ok = ::close(fd) == 0 && ok;
#endif
        std::error_code error;
        if (!ok)
        {
            std::filesystem::remove(temporary, error); // our own partial temp file
            if (why.empty())
                why = "close " + pathText(temporary) + " failed";
            return false;
        }
        std::filesystem::rename(temporary, path, error);
        if (error)
        {
            why = "rename " + pathText(temporary) + ": " + error.message();
            std::filesystem::remove(temporary, error);
            return false;
        }
        syncFolder(path.parent_path());
        return true;
    }

    // ---- the autosave's slot: whose save is in it -----------------------------------------------------------------
    // The game writes the autosave to slot kAutosaveSlot and records in autosave.json (next to the saves) the hash of
    // what it wrote: "sha256", and while a write is on its way also "next" with "pending": true. The slot's file is the
    // autosave when its content hash is one of those; anything else (a save the player made there, an imported one) is
    // the player's. The game (which save it may write over, the "Autosave" mark in its lists) and the launcher (the mark
    // in its Saves page) both decide with autosaveOwns, so they always agree.
    namespace autosave
    {
        inline constexpr const char *kNoteName = "autosave.json";

        inline std::string hexOf(const std::array<uint8_t, 32> &digest)
        {
            static const char *digits = "0123456789abcdef";
            std::string hex;
            for (const uint8_t b : digest)
            {
                hex += digits[b >> 4];
                hex += digits[b & 15u];
            }
            return hex;
        }

        // Of what a slot's file holds, without its time and its place on the card: both change when the same save is
        // written again (the card puts a save at free clusters when an imported one has taken its own). Empty: not a
        // whole save file.
        inline std::string contentHash(const std::vector<uint8_t> &file)
        {
            Dir dir;
            FileInfo info;
            std::string why;
            if (!decodeFile(file, dir, info, why))
                return {};
            Sha256 sha;
            sha.update(file.data() + kHeaderSize, size_t(info.contentSize));
            return hexOf(sha.finish());
        }

        struct Note
        {
            std::string sha256; // of what the slot file held after the last write; empty: none yet
            bool pending = false;
            std::string next; // pending: of the slot file that goes to the disk now
        };

        inline Note parseNote(const std::string &s)
        {
            const auto hash = [&s](std::string_view key) -> std::string
            {
                const size_t at = s.find(key);
                const size_t from = at + key.size();
                return at != std::string::npos && s.size() >= from + 64u && s.find('"', from) == from + 64u ? s.substr(from, 64u) : std::string();
            };
            Note note;
            note.sha256 = hash("\"sha256\": \"");
            note.next = hash("\"next\": \"");
            note.pending = s.find("\"pending\": true") != std::string::npos;
            return note;
        }

        inline bool owns(const Note &note, const std::string &hash)
        {
            return hash.size() == 64u && (hash == note.sha256 || (note.pending && hash == note.next));
        }

        inline std::filesystem::path slotPath(const std::filesystem::path &folder)
        {
            char name[32];
            std::snprintf(name, sizeof name, "save-%03u.toasave", kAutosaveSlot);
            return folder / name;
        }

        // True: the autosave slot's file in `folder` is the autosave. The answer is kept with the size and time of the
        // slot file and of the note and a sum of the slot file; while none changes, the hash is not worked out again.
        // Thread-safe. A release without an autosave slot never has one.
        inline bool autosaveOwns(const std::filesystem::path &folder)
        {
            if constexpr (kAutosaveSlot == kNoSlot)
                return (void)folder, false;
            struct Stamp
            {
                uint64_t size = ~uint64_t{0};
                std::filesystem::file_time_type time{};
                bool operator==(const Stamp &o) const { return size == o.size && time == o.time; }
            };
            const auto stamp = [](const std::filesystem::path &path)
            {
                std::error_code error;
                Stamp s;
                const uint64_t size = std::filesystem::file_size(path, error);
                if (error)
                    return Stamp{};
                const auto time = std::filesystem::last_write_time(path, error);
                if (error)
                    return Stamp{};
                s.size = size;
                s.time = time;
                return s;
            };
            static std::mutex m;
            static std::filesystem::path cachedFolder;
            static Stamp cachedSlot, cachedNote;
            static uint64_t cachedSum = 0u;
            static bool cachedAnswer = false;
            const std::filesystem::path slot = slotPath(folder), notePath = folder / kNoteName;
            const Stamp slotStamp = stamp(slot), noteStamp = stamp(notePath);
            std::lock_guard<std::mutex> guard(m);
            if (slotStamp.size == ~uint64_t{0} || noteStamp.size == ~uint64_t{0})
                return cachedFolder.clear(), false; // no slot file or no note: not ours
            // The slot file is read every time (a player save of the same size and time would keep the stamp): only its
            // cheap sum decides whether the note's hash is worked out again.
            std::vector<uint8_t> file, text;
            std::string why;
            if (!readFile(slot, file, 8u << 20, why))
                return cachedFolder.clear(), false;
            uint64_t sum = 0xCBF29CE484222325ull; // FNV-1a
            for (const uint8_t byte : file)
                sum = (sum ^ byte) * 0x100000001B3ull;
            if (folder == cachedFolder && slotStamp == cachedSlot && noteStamp == cachedNote && sum == cachedSum)
                return cachedAnswer;
            bool answer = false;
            if (readFile(notePath, text, 64u * 1024u, why))
                answer = owns(parseNote(std::string(text.begin(), text.end())), contentHash(file));
            cachedFolder = folder, cachedSlot = slotStamp, cachedNote = noteStamp, cachedSum = sum, cachedAnswer = answer;
            return answer;
        }
    } // namespace autosave

    // The slot's save-NNN.json in `folder` (PS2X_SAVE_JSON): written for a readable slot, removed otherwise. Display
    // only: a failure is logged and never changes the save.
    inline void writeInfo(const std::filesystem::path &folder, const std::string &file, const Dir &dir, int64_t savedAt,
                          const char *pictureKind = nullptr)
    {
        const std::string name = jsonFileFor(file);
        if (name.empty())
            return;
        std::string text = saveInfoJson(dir, savedAt);
        if (pictureKind && !text.empty())
        {
            const size_t close = text.rfind('}');
            const size_t bracket = text.rfind(']', close);
            // after the party array's "]": "],\n  \"picture\": ...\n}" (not "]\n,\n  ...")
            if (close != std::string::npos && bracket != std::string::npos)
                text.insert(bracket + 1u, std::string(",\n  \"picture\": \"") + pictureKind + "\"");
        }
        std::error_code error;
        if (text.empty())
        {
            std::filesystem::remove(folder / name, error);
            return;
        }
        std::string why;
        if (!writeAtomic(folder / name, std::vector<uint8_t>(text.begin(), text.end()), why))
            log("%s not written (%s): the save is not affected", name.c_str(), why.c_str());
    }

    inline void removeInfo(const std::filesystem::path &folder, const std::string &file)
    {
        const std::string name = jsonFileFor(file);
        std::error_code error;
        if (!name.empty())
            std::filesystem::remove(folder / name, error);
    }

    inline bool renameDurable(const std::filesystem::path &from, const std::filesystem::path &to, std::string &why)
    {
        std::error_code error;
        std::filesystem::rename(from, to, error);
        if (error)
            return why = "rename " + pathText(from) + ": " + error.message(), false;
        syncFolder(to.parent_path());
        return true;
    }

    // ---- the folder ------------------------------------------------------------------------------------------------
    struct LoadedSlot
    {
        std::string file;
        bool good = false;
        std::string why; // when not good
        FileInfo info;
        Dir dir;
        std::vector<uint8_t> payload;
        std::vector<uint8_t> bytes; // the file as read
    };

    // Every <name>.toasave of the folder, sorted by file name. A file that does not check out is returned with
    // good = false (and logged when `report`); it is never changed here.
    inline std::vector<LoadedSlot> loadSlots(const std::filesystem::path &folder, bool report)
    {
        std::vector<LoadedSlot> out;
        std::error_code error;
        std::filesystem::directory_iterator it(folder, error), end;
        for (; !error && it != end; it.increment(error))
        {
            const std::string name = pathText(it->path().filename());
            if (!asciiName(name))
                continue; // not a name this store writes (all ASCII), and not one to make a path from again
            std::error_code typeError;
            if (name.size() <= kExtension.size() || name.compare(name.size() - kExtension.size(), kExtension.size(), kExtension) != 0 ||
                !it->is_regular_file(typeError))
                continue;
            LoadedSlot s;
            s.file = name;
            if (readFile(it->path(), s.bytes, kMaxFile, s.why) && decodeFile(s.bytes, s.dir, s.info, s.why))
            {
                const std::string expected = fileNameFor(entryName(s.dir.self.data()));
                if (expected != name)
                    s.why = "it holds " + entryName(s.dir.self.data()) + ": rename it to " + expected;
                else
                {
                    s.good = true;
                    s.payload.assign(s.bytes.begin() + kHeaderSize, s.bytes.begin() + kHeaderSize + s.info.contentSize);
                }
            }
            if (!s.good)
                s.dir = Dir{};
            out.push_back(std::move(s));
        }
        std::sort(out.begin(), out.end(), [](const LoadedSlot &a, const LoadedSlot &b) { return a.file < b.file; });
        if (report)
        {
            for (const LoadedSlot &s : out)
            {
                if (!s.good)
                    log("%s refused: %s - the game does not see this save; the file is left as it is, and its previous "
                        "version (if any) is %s.bak: rename that to %s to use it",
                        s.file.c_str(), s.why.c_str(), s.file.c_str(), s.file.c_str());
                else if (s.info.layoutBad)
                    log("%s: its layout section does not read; the save is used and placed at free clusters", s.file.c_str());
            }
        }
        return out;
    }

    // The good slots, in card order (stored root index, then file name).
    inline std::vector<const LoadedSlot *> cardOrder(const std::vector<LoadedSlot> &slots)
    {
        std::vector<const LoadedSlot *> good;
        for (const LoadedSlot &s : slots)
            if (s.good)
                good.push_back(&s);
        std::stable_sort(good.begin(), good.end(), [](const LoadedSlot *a, const LoadedSlot *b) { return a->info.order < b->info.order; });
        return good;
    }

    // The folder holds a game save (save-NNN.toasave that checks out): the title screen's "continue" case.
    inline bool hasGameSave(const std::filesystem::path &folder)
    {
        for (const LoadedSlot &s : loadSlots(folder, false))
            if (s.good && s.info.slot != kNoSlot)
                return true;
        return false;
    }

    // A PCSX2-compatible card image of the folder (export). False with `why` when it cannot be written.
    inline bool exportCard(const std::filesystem::path &folder, const std::filesystem::path &out, std::string &why,
                           size_t *count = nullptr)
    {
        std::error_code error;
        if (!std::filesystem::is_directory(folder, error))
            return why = pathText(folder) + " does not exist", false;
        const std::vector<LoadedSlot> slots = loadSlots(folder, true);
        const std::vector<const LoadedSlot *> good = cardOrder(slots);
        std::vector<const Dir *> dirs;
        std::vector<const Layout *> where;
        for (const LoadedSlot *s : good)
        {
            dirs.push_back(&s->dir);
            where.push_back(&s->info.layout);
        }
        const Built built = buildCard(dirs, &where);
        size_t placed = 0u;
        for (size_t i = 0; i < good.size(); ++i)
        {
            if (built.placed[i])
                ++placed;
            else
                log("no room on the 8 MB card for %s: left out of the export", good[i]->file.c_str());
        }
        if (count)
            *count = placed;
        return writeAtomic(out, built.image, why);
    }

    // ---- parked system data (sf3) ----------------------------------------------------------------------------------
    // When a card directory that is not a game slot (the system data BASLUS-21386_TOASYS, the backup copy, other names) meets a file of
    // the same name in savedata with other content, the card's copy is not dropped: it is written next to it as
    // <stem>-card-<UTC stamp>.parked (a normal toasave file under another extension, so the store never reads it as a slot) with a
    // <stem>-card-<stamp>.json that says where it came from. The savedata copy stays the one in use. The launcher offers to swap them.
    inline std::string fileStamp(int64_t t)
    {
        std::string out = isoTime(t); // 2026-11-17T11:50:12Z
        out.erase(std::remove_if(out.begin(), out.end(), [](char c) { return c == '-' || c == ':'; }), out.end());
        return out;
    }

    // system-card-<stamp>.parked or system-before-swap-<stamp>.parked: the only names a swap may take (no separators, no "..").
    inline bool isParkedSystemName(const std::string &name)
    {
        const auto has = [&](std::string_view prefix)
        { return name.size() > prefix.size() + kParkedExt.size() && name.compare(0, prefix.size(), prefix) == 0; };
        if (!(has("system-card-") || has("system-before-swap-")))
            return false;
        if (name.compare(name.size() - kParkedExt.size(), kParkedExt.size(), kParkedExt) != 0 || name.size() > 80u)
            return false;
        return std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isalnum(c) || c == '-' || c == '.' || c == '_'; }) &&
               name.find("..") == std::string::npos;
    }

    // The card's system data (or what a swap parked) becomes savedata/system.toasave; the file it replaces is kept as
    // system-before-swap-<stamp>.parked, so a swap is undone by swapping again. Two renames; the second failing puts the first back.
    // The caller makes sure the game is not running. `kept` = the name the old system file got (empty when there was none).
    inline bool swapParkedSystem(const std::filesystem::path &folder, const std::string &parked, std::string &kept, std::string &why)
    {
        kept.clear();
        if (!isParkedSystemName(parked))
            return why = "not a parked system file", false;
        const std::string systemFile = fileNameFor(std::string(kSystemDir));
        const std::filesystem::path from = folder / parked, active = folder / systemFile;
        std::error_code error;
        if (!std::filesystem::is_regular_file(from, error))
            return why = parked + " is not there", false;
        std::vector<uint8_t> bytes;
        Dir dir;
        FileInfo info;
        std::string reason;
        if (!readFile(from, bytes, kMaxFile, reason) || !decodeFile(bytes, dir, info, reason) ||
            entryName(dir.self.data()) != kSystemDir)
            return why = parked + " does not check out (" + reason + ")", false;
        std::filesystem::path away;
        if (std::filesystem::exists(active, error))
        {
            const std::string base = "system-before-swap-" + fileStamp(static_cast<int64_t>(std::time(nullptr)));
            kept = base + std::string(kParkedExt);
            // two swaps in the same second (swapping back at once): a counter keeps the names apart
            for (int n = 2; n < 100 && std::filesystem::exists(folder / kept, error); ++n)
                kept = base + "-" + std::to_string(n) + std::string(kParkedExt);
            away = folder / kept;
            if (std::filesystem::exists(away, error))
                return why = kept + " exists", false;
            std::filesystem::rename(active, away, error);
            if (error)
                return why = "cannot move system.toasave aside: " + error.message(), false;
        }
        std::filesystem::rename(from, active, error);
        if (error)
        {
            why = "cannot put " + parked + " in use: " + error.message();
            if (!away.empty())
            {
                std::error_code back;
                std::filesystem::rename(away, active, back);
            }
            kept.clear();
            return false;
        }
        syncFolder(folder);
        return true;
    }

    // The store behind one card: builds its image, writes back what the game changed.
    // What the caller says about a slot's file right before it goes to the disk.
    enum class FileStep
    {
        Write,
        Keep,  // the file on the disk stays, and these bytes are not offered again
        Refuse // as a disk that refuses: the commit failed, the next one tries again
    };

    // A save that the card worker writes (iop_memcard.h finishCardSaveInBackground).
    struct CardSave
    {
        bool failed = false; // the game's job did not end well: no file goes, and `keep` is not written at all
        std::string keep;
        std::function<FileStep(const std::string &file, const std::vector<uint8_t> &bytes)> beforeFile;
        std::function<void()> late;                              // the disk refused, and a later commit wrote the files
        std::function<void(bool written, bool waits)> after;     // waits: the disk refused, the next commit tries again
    };

    // The new content may take the place of the one in the file: no entry of it is broken, and every file of the old save is
    // there, not empty (a save of one slot always has the same files) and, after a save job that failed, not cut short. An
    // old one that is broken itself gives way to anything.
    inline bool mayReplace(const Dir &old, const Dir &now, bool failed)
    {
        const auto broken = [](const Dir &d)
        {
            for (size_t i = 2; i < d.entries.size(); ++i)
                if (const uint16_t mode = rd16(d.entries[i].raw.data()); (mode & kExists) && (mode & kDirectory))
                    return true;
            return false;
        };
        if (broken(old))
            return true;
        if (broken(now))
            return false;
        for (const Entry &was : old.entries)
        {
            if (!(was.flags & kEntryData))
                continue;
            const std::string name = entryName(was.raw.data());
            const size_t least = failed ? was.data.size() : (std::min)(was.data.size(), size_t{1});
            if (std::none_of(now.entries.begin(), now.entries.end(), [&](const Entry &e)
                             { return (e.flags & kEntryData) && e.data.size() >= least && entryName(e.raw.data()) == name; }))
                return false;
        }
        return true;
    }

    class SaveStore
    {
    public:
        struct CommitInfo
        {
            uint32_t written = 0u;  // slot files written
            uint32_t removed = 0u;  // slots the game deleted (main file -> .bak)
            uint32_t skipped = 0u;  // directories that did not decode (kept as last written)
            bool unformatted = false;
            bool backupPending = false;
            bool background = false; // in: on the card worker; no picture is asked from the game then
            bool failed = false;     // in: the game's save job failed: a directory that is gone was deleted to be written again
            std::string keep;        // in: this file stays as it is
            std::function<FileStep(const std::string &file, const std::vector<uint8_t> &bytes)> beforeFile; // in
            uint32_t kept = 0u;      // files that stay although the card holds something else now
            uint32_t broken = 0u;    // ... of these, because the card's save is not whole (see mayReplace)
            std::string error;
        };

        // PS2X_SAVE_JSON for this store (tests); the default is the environment's.
        void setJson(bool on) { m_json = on; }

        // folder: savedata/SLUS-21386; importCard: memcards/Mcd001.ps2 (read only, when the folder is missing).
        SaveStore(std::filesystem::path folder, std::filesystem::path importCard)
            : m_folder(std::move(folder)), m_import(std::move(importCard)) {}

        std::vector<uint8_t> open()
        {
            importIfNeeded();
            const std::vector<LoadedSlot> slots = loadSlots(m_folder, true);
            const std::vector<const LoadedSlot *> good = cardOrder(slots);
            std::vector<const Dir *> dirs;
            std::vector<const Layout *> where;
            for (const LoadedSlot *s : good)
            {
                dirs.push_back(&s->dir);
                where.push_back(&s->info.layout);
            }
            Built built = buildCard(dirs, &where);
            m_slots.clear();
            for (const LoadedSlot &s : slots)
            {
                if (m_json && s.good)
                {
                    std::error_code error;
                    const std::string name = jsonFileFor(s.file);
                    if (!name.empty() && !std::filesystem::exists(m_folder / name, error))
                        writeInfo(m_folder, s.file, s.dir, s.info.saveTime);
                }
                Slot &slot = m_slots[s.file];
                slot.onDisk = true;
                slot.good = s.good;
                slot.bytes = s.bytes;
                slot.payload = s.payload;
            }
            size_t placed = 0u;
            for (size_t i = 0; i < good.size(); ++i)
            {
                if (built.placed[i])
                {
                    Slot &slot = m_slots[good[i]->file];
                    slot.onCard = true;
                    slot.layout = built.layouts[i];
                    ++placed;
                    if (built.relocated[i])
                    {
                        // The clusters this file remembers were taken (a merge brings saves from another card) or do not fit: it got
                        // free ones. The placement goes into the file (same content, layout section only, temp + rename), so the next
                        // start finds it where it is and the card the game sees stays the same; before this it was redone and logged
                        // at every start. A save state made with the old placement does not match this card, once.
                        const LoadedSlot &ls = *good[i];
                        std::vector<uint8_t> moved = encodeFile(ls.dir, built.layouts[i], ls.info.order, ls.info.saveTime);
                        std::string why;
                        if (writeAtomic(m_folder / ls.file, moved, why))
                        {
                            slot.bytes = std::move(moved);
                            log("%s: its clusters on the card were taken or did not match it: placed at free clusters, and the placement is "
                                "kept in the file (this is logged once; a save state made with the old layout does not match this card)",
                                ls.file.c_str());
                        }
                        else
                            log("%s: its clusters on the card are taken or do not match it: placed at free clusters (the placement is not "
                                "kept: %s)", ls.file.c_str(), why.c_str());
                    }
                }
                else
                    log("no room on the 8 MB card for %s: the game does not see it (the file is kept)", good[i]->file.c_str());
            }
            log("%s: %zu save file%s on the card%s", pathText(m_folder).c_str(), placed, placed == 1u ? "" : "s",
                slots.size() > placed ? " (others refused, see above)" : "");
            return std::move(built.image);
        }

        // The next commit looks at this file's save again, also when the card still holds what was left out before.
        void forgetRefused(const std::string &file)
        {
            if (const auto it = m_slots.find(file); it != m_slots.end())
                it->second.refused.clear();
        }

        bool commit(const uint8_t *image, size_t size, CommitInfo &info)
        {
            m_background = info.background;
            m_beforeFile = info.beforeFile;
            const Decoded card = decodeCard(image, size);
            info.backupPending = card.backupPending;
            if (!card.formatted)
            {
                info.unformatted = true;
                return true; // in the middle of a format, or the game wiped the card: the files stay
            }
            const auto now = std::chrono::steady_clock::now();
            std::set<std::string> present;
            bool ok = true;
            for (size_t i = 0; i < card.dirs.size(); ++i)
            {
                const Dir &dir = card.dirs[i];
                const std::string file = fileNameFor(entryName(dir.self.data()));
                present.insert(file);
                std::vector<uint8_t> payload = encodePayload(dir);
                Slot &slot = m_slots[file];
                if (slot.onCard && slot.good && slot.payload == payload && slot.layout.samePlace(card.layouts[i]))
                    continue;
                if (!slot.refused.empty() && slot.refused == payload)
                    continue; // said once
                if (file == info.keep || !mayFollow(slot, dir, info.failed))
                {
                    info.broken += file != info.keep;
                    if (file != info.keep)
                        log("%s: the card holds a broken save now: the file keeps the whole one", file.c_str());
                    slot.refused = std::move(payload);
                    ++info.kept;
                    continue;
                }
                m_keptByCaller = false;
                if (!writeSlot(file, dir, card.layouts[i], card.order[i], std::move(payload), slot, now, info.error))
                {
                    if (m_keptByCaller)
                        ++info.kept;
                    else
                        ok = false;
                    continue;
                }
                ++info.written;
            }
            for (const std::string &name : card.damaged)
            {
                present.insert(fileNameFor(name));
                ++info.skipped;
            }
            if (card.rootClean)
            {
                for (auto &[file, slot] : m_slots)
                {
                    if (!slot.onCard || present.count(file) || slot.missing)
                        continue;
                    if (info.failed || file == info.keep)
                    {
                        log("%s: the save that was to take its place failed: the file stays", file.c_str());
                        slot.missing = true;
                        ++info.kept;
                        continue;
                    }
                    std::string why;
                    if (!renameDurable(m_folder / file, m_folder / (file + ".bak"), why))
                    {
                        info.error = why;
                        ok = false;
                        continue;
                    }
                    if (m_json)
                        removeInfo(m_folder, file);
                    if (const std::string pic = picture::fileFor(file); !pic.empty())
                    {
                        std::error_code pictureError; // the picture goes with its save: kept as .png.bak, like the save
                        std::filesystem::rename(m_folder / pic, m_folder / (pic + ".bak"), pictureError);
                    }
                    slot = Slot{};
                    ++info.removed;
                }
            }
            return ok;
        }

    private:
        struct Slot
        {
            bool onDisk = false; // <file> exists
            bool good = false;   // ... and checked out (bytes / payload are its content)
            bool onCard = false; // ... and the card holds its directory
            bool wroteThisRun = false;
            std::chrono::steady_clock::time_point lastWrite{};
            std::vector<uint8_t> bytes;
            std::vector<uint8_t> payload; // the directory's content
            Layout layout;                // where the card holds it
            std::vector<uint8_t> refused; // what the card holds and the file must not get
            bool missing = false;         // the card lost the directory in a save that failed, the file stays
        };

        // (bytes are what the file holds)
        bool mayFollow(const Slot &slot, const Dir &dir, bool failed) const
        {
            if (!slot.onDisk || !slot.good)
                return true;
            Dir old;
            FileInfo info;
            std::string why;
            return !decodeFile(slot.bytes, old, info, why) || mayReplace(old, dir, failed);
        }

        // A burst of commits (the game writes a save with several card commands) is one version: the .bak is taken
        // from the file as it was before the burst, not from an in-between state.
        static constexpr std::chrono::seconds kBurst{10};

        bool writeSlot(const std::string &file, const Dir &dir, const Layout &where, uint32_t order, std::vector<uint8_t> payload, Slot &slot,
                       std::chrono::steady_clock::time_point now, std::string &why)
        {
            std::error_code error;
            std::filesystem::create_directories(m_folder, error);
            bool tookBackup = false; // the version before this burst went to .bak: its picture goes with it
            const std::filesystem::path main = m_folder / file;
            if (slot.onDisk && !slot.good)
            {
                // a refused file: kept under another name, never deleted
                std::filesystem::path aside = main;
                aside += ".bad-" + std::to_string(static_cast<long long>(std::time(nullptr)));
                if (!renameDurable(main, aside, why))
                    return false;
                log("%s did not check out and the game saved over it: the old file is kept as %s", file.c_str(),
                    pathText(aside.filename()).c_str());
                slot.onDisk = false;
            }
            else if (slot.onDisk && slot.good && (!slot.wroteThisRun || now - slot.lastWrite > kBurst))
            {
                std::filesystem::path backup = main;
                backup += ".bak";
                if (!writeAtomic(backup, slot.bytes, why))
                    return false;
                tookBackup = true;
            }
            const int64_t savedAt = static_cast<int64_t>(std::time(nullptr));
            std::vector<uint8_t> bytes = encodeFile(dir, where, order, savedAt);
            const FileStep say = m_beforeFile ? m_beforeFile(file, bytes) : FileStep::Write;
            if (say == FileStep::Keep)
            {
                m_keptByCaller = true;
                slot.refused = std::move(payload);
                return false;
            }
            if (say == FileStep::Refuse)
            {
                why = "the note of the autosave was not written";
                return false;
            }
            if (!writeAtomic(main, bytes, why))
                return false;
            const char *pictureKind = writePicture(file, tookBackup);
            if (m_json)
                writeInfo(m_folder, file, dir, savedAt, pictureKind);
            slot.onDisk = slot.good = slot.onCard = slot.wroteThisRun = true;
            slot.lastWrite = now;
            slot.bytes = std::move(bytes);
            slot.payload = std::move(payload);
            slot.layout = where;
            slot.refused.clear();
            slot.missing = false;
            return true;
        }

        // The picture of the save just written (see namespace picture): "field", "menu", or nullptr when there is none (the
        // knob is off, no frame, not a game slot, a write failed: the save is never affected).
        const char *writePicture(const std::string &file, bool tookBackup)
        {
            const std::string name = picture::fileFor(file);
            if (name.empty() || !picture::enabled())
                return nullptr;
            picture::Frame frame;
            const char *kind = "field";
            if (!picture::takePending(frame))
            {
                picture::Source source;
                {
                    std::lock_guard<std::mutex> guard(picture::lock());
                    source = picture::source();
                }
                kind = "menu";
                if (m_background || !source || !source(frame))
                    return nullptr;
            }
            if (frame.width == 0u || frame.height == 0u || frame.rgb.size() != size_t{frame.width} * frame.height * 3u)
                return nullptr;
            const std::vector<uint8_t> png = pngenc::encodeRgb(frame.rgb.data(), frame.width, frame.height);
            if (png.empty())
                return nullptr;
            std::string why;
            const std::filesystem::path target = m_folder / name;
            if (tookBackup)
            {
                std::error_code error;
                std::filesystem::path backup = target;
                backup += ".bak";
                std::filesystem::rename(target, backup, error); // the version before this burst (a missing file is fine)
            }
            if (!writeAtomic(target, png, why))
            {
                log("%s not written (%s): the save is not affected", name.c_str(), why.c_str());
                return nullptr;
            }
            return kind;
        }

        // The card file is merged into savedata (never the other way round; the card file is only read):
        //  - once per card file, keyed by its SHA-256 in savedata/<kImportMarker>; a card file that changed is merged again;
        //  - per save directory, keyed by the SHA-256 of its content (the marker lists every directory merged so far, with
        //    the file it went to), so a second run imports nothing, also when the player has played on since;
        //  - a directory whose slot file is free goes in under its own name; the same content as the save in that slot is
        //    skipped; another content under a taken slot goes to the lowest free slot (both saves are kept; the system
        //    directory and other names are never renamed, a taken one is skipped and logged);
        //  - nothing in savedata is overwritten or deleted; before the first write into a folder that has files, the folder
        //    is copied once to <folder>.pre-import-<time> (temp name + rename).
        static std::string hexOf(const std::array<uint8_t, 32> &d)
        {
            static const char digits[] = "0123456789abcdef";
            std::string out;
            for (const uint8_t b : d)
            {
                out += digits[b >> 4];
                out += digits[b & 15u];
            }
            return out;
        }

        static std::string dirHash(const Dir &d)
        {
            const std::vector<uint8_t> payload = encodePayload(d);
            Sha256 hash;
            hash.update(payload.data(), payload.size());
            return hexOf(hash.finish());
        }

    public:
        // The directory under another slot name: its entry and the game file inside carry the name.
        static Dir renamedDir(Dir d, const std::string &from, const std::string &to)
        {
            const auto setName = [&](uint8_t *entry)
            {
                std::memset(entry + 0x40, 0, 32);
                std::memcpy(entry + 0x40, to.data(), std::min<size_t>(to.size(), 31u));
            };
            setName(d.self.data());
            for (Entry &e : d.entries)
                if ((e.flags & kEntryData) && entryName(e.raw.data()) == from)
                    setName(e.raw.data());
            return d;
        }

    private:
        static bool slotTaken(const std::filesystem::path &folder, const std::string &file, const std::set<std::string> &claimed)
        {
            std::error_code e1, e2;
            return claimed.count(file) != 0 || std::filesystem::exists(folder / file, e1) || e1 ||
                   std::filesystem::exists(folder / (file + ".bak"), e2) || e2;
        }

        // A <stem>-card-*.parked or <stem>-before-swap-*.parked file of savedata holds this directory's content already.
        bool parkedHolds(const std::string &stem, const Dir &dir) const
        {
            const std::vector<uint8_t> want = encodePayload(dir);
            std::error_code error;
            for (std::filesystem::directory_iterator it(m_folder, error), end; !error && it != end; it.increment(error))
            {
                const std::string name = pathText(it->path().filename());
                if (!asciiName(name))
                    continue;
                if (name.size() <= kParkedExt.size() || name.compare(name.size() - kParkedExt.size(), kParkedExt.size(), kParkedExt) != 0 ||
                    name.compare(0, stem.size(), stem) != 0)
                    continue;
                std::vector<uint8_t> bytes;
                Dir other;
                FileInfo info;
                std::string why;
                if (readFile(it->path(), bytes, kMaxFile, why) && decodeFile(bytes, other, info, why) && encodePayload(other) == want)
                    return true;
            }
            return false;
        }

        // <stem>-card-<stamp>.json next to a parked file: where it came from and the card entry's own modified time (the card's clock).
        void writeParkedNote(const std::string &parked, const std::string &dirName, const Dir &dir, int64_t importedAt)
        {
            const uint8_t *e = dir.self.data() + 0x18; // modified: 0, sec, min, hour, day, month, year (u16)
            char card[48];
            std::snprintf(card, sizeof(card), "%04u-%02u-%02u %02u:%02u:%02u", unsigned(e[6] | e[7] << 8), unsigned(e[5]), unsigned(e[4]),
                          unsigned(e[3]), unsigned(e[2]), unsigned(e[1]));
            std::string text = "{\n  \"kind\": \"parked\",\n  \"directory\": \"" + dirName + "\",\n  \"source\": \"card\",\n  \"card\": \"" +
                               pathText(m_import.filename()) + "\",\n  \"card_entry_modified\": \"" + card +
                               "\",\n  \"parked_at\": \"" + isoTime(importedAt) + "\",\n  \"parked_at_unix\": " +
                               std::to_string(static_cast<long long>(importedAt)) + "\n}\n";
            std::string why;
            const std::string stem = parked.substr(0, parked.size() - kParkedExt.size());
            if (!writeAtomic(m_folder / (stem + ".json"), std::vector<uint8_t>(text.begin(), text.end()), why))
                log("%s.json not written (%s): the parked file itself is fine", stem.c_str(), why.c_str());
        }

        // savedata/<name> copied to <name>.pre-import-<time>; false: the merge must not write (the folder is untouched).
        bool backupFolder(std::string &why)
        {
            std::error_code error;
            std::filesystem::directory_iterator it(m_folder, error);
            if (error || it == std::filesystem::directory_iterator())
                return true; // missing or empty: nothing to lose
            const std::string stamp = std::to_string(static_cast<long long>(std::time(nullptr)));
            std::filesystem::path done = m_folder.parent_path() / m_folder.filename();
            done += ".pre-import-" + stamp;
            std::filesystem::path tmp = done;
            tmp += ".tmp";
            std::filesystem::remove_all(tmp, error);
            std::filesystem::copy(m_folder, tmp, std::filesystem::copy_options::recursive, error);
            if (error)
            {
                why = "backup copy: " + error.message();
                std::filesystem::remove_all(tmp, error);
                return false;
            }
            std::filesystem::rename(tmp, done, error);
            if (error)
            {
                why = "backup rename: " + error.message();
                return false;
            }
            log("import: savedata copied to %s before the first merge write", pathText(done).c_str());
            return true;
        }

        void importIfNeeded()
        {
            std::error_code error;
            if (!std::filesystem::exists(m_import, error))
                return; // a new player: the folder is made at the first save
            std::vector<uint8_t> image;
            std::string why;
            if (!readFile(m_import, image, kImageSize, why) || image.size() != kImageSize)
            {
                log("%s not imported (%s): the file is left as it is", pathText(m_import).c_str(),
                    why.empty() ? "not an 8 MB card" : why.c_str());
                return;
            }
            Sha256 hash;
            hash.update(image.data(), image.size());
            const std::string sha = hexOf(hash.finish());
            const std::filesystem::path marker = m_folder / std::string(kImportMarker);
            std::string markerText; // the lines of earlier merges, kept
            {
                std::vector<uint8_t> old;
                std::string ignored;
                if (readFile(marker, old, 1u << 20, ignored))
                    markerText.assign(old.begin(), old.end());
                if (markerText.find("sha256 " + sha) != std::string::npos)
                    return; // this card file was merged before
            }
            const Decoded card = decodeCard(image.data(), image.size());
            if (!card.formatted)
            {
                log("%s is not a formatted card: nothing imported; the file is left as it is", pathText(m_import).c_str());
                return;
            }
            // the saves already in savedata (for "same content")
            const std::vector<LoadedSlot> have = loadSlots(m_folder, false);
            std::set<std::string> claimed;
            std::string newLines;
            size_t imported = 0u, renamed = 0u, skipped = 0u, parkedCount = 0u;
            bool backedUp = false, foldered = false;
            // the saves whose own slot is free first, so a renamed one never takes the slot of another card save
            std::vector<size_t> order;
            for (int pass = 0; pass < 2; ++pass)
                for (size_t i = 0; i < card.dirs.size(); ++i)
                {
                    const bool taken = slotTaken(m_folder, fileNameFor(entryName(card.dirs[i].self.data())), std::set<std::string>());
                    if (taken == (pass == 1))
                        order.push_back(i);
                }
            for (const size_t i : order)
            {
                const std::string name = entryName(card.dirs[i].self.data());
                const std::string dh = dirHash(card.dirs[i]);
                if (markerText.find("dir " + dh) != std::string::npos || newLines.find("dir " + dh) != std::string::npos)
                {
                    log("import: %s: already merged earlier (same content), skipped", name.c_str());
                    ++skipped;
                    continue;
                }
                std::string file = fileNameFor(name);
                bool same = false;
                {
                    const std::vector<uint8_t> want = encodePayload(card.dirs[i]);
                    for (const LoadedSlot &s : have)
                    {
                        if (!s.good)
                            continue;
                        const std::string have_name = entryName(s.dir.self.data());
                        // the same save under the same name, or kept under another slot name by an earlier merge
                        const bool comparable = have_name == name || (slotOf(have_name) != kNoSlot && slotOf(name) != kNoSlot);
                        if (comparable && (have_name == name ? s.payload == want : encodePayload(renamedDir(s.dir, have_name, name)) == want))
                            same = true;
                    }
                }
                if (same)
                {
                    log("import: %s: a save in savedata has the same content, skipped", name.c_str());
                    newLines += "dir " + dh + " " + file + " same\n";
                    ++skipped;
                    continue;
                }
                {
                    std::error_code e1, e2;
                    if (!std::filesystem::exists(m_folder / file, e1) && !e1 && claimed.count(file) == 0 &&
                        std::filesystem::exists(m_folder / (file + ".bak"), e2))
                    {
                        log("import: %s (%s): the player deleted this slot (.bak kept): skipped", file.c_str(), name.c_str());
                        ++skipped;
                        continue; // a deleted save is not brought back
                    }
                }
                Dir dir = card.dirs[i];
                Layout where = card.layouts[i];
                bool moved = false, parkedCopy = false;
                if (slotTaken(m_folder, file, claimed))
                {
                    if (slotOf(name) == kNoSlot)
                    {
                        // never dropped silently: the card's copy is kept aside next to the one in use (see the parked notes above)
                        const std::string stem = file.substr(0, file.size() - kExtension.size());
                        if (parkedHolds(stem, card.dirs[i]))
                        {
                            log("import: %s: the card's copy is already kept aside (same content): skipped", name.c_str());
                            newLines += "dir " + dh + " " + file + " same\n";
                            ++skipped;
                            continue;
                        }
                        const std::string stamp = fileStamp(static_cast<int64_t>(std::time(nullptr)));
                        file = stem + "-card-" + stamp + std::string(kParkedExt);
                        if (slotTaken(m_folder, file, claimed))
                        {
                            log("import: %s (%s): not a game slot, the name is taken and %s exists: skipped", name.c_str(),
                                name.c_str(), file.c_str());
                            ++skipped;
                            continue;
                        }
                        where = Layout{};
                        parkedCopy = true;
                        log("import: %s differs from the %s in use: the card's copy is kept aside as %s (the launcher's Saves page offers "
                            "to use it instead)", name.c_str(), stem.c_str(), file.c_str());
                    }
                    else
                    {
                    const std::string freeName = freeSlotName([&](const std::string &f) { return slotTaken(m_folder, f, claimed); });
                    if (freeName.empty())
                    {
                        // not counted as done: the card is checked again at the next start, when a number may be free
                        log("import: %s (%s): all %u save numbers are taken: left on the card, the next start tries again", file.c_str(),
                            name.c_str(), kGameSlots);
                        continue;
                    }
                    dir = renamedDir(std::move(dir), name, freeName);
                    where = Layout{}; // placed wherever it fits
                    file = fileNameFor(freeName);
                    log("import: %s (%s on the card) differs from the save in its slot: kept as %s (%s)",
                        name.c_str(), name.c_str(), file.c_str(), freeName.c_str());
                    moved = true;
                    }
                }
                if (!foldered)
                {
                    std::filesystem::create_directories(m_folder, error);
                    if (error)
                    {
                        log("import of %s failed (%s): the card file is left as it is", pathText(m_import).c_str(),
                            error.message().c_str());
                        return;
                    }
                    foldered = true;
                }
                if (!backedUp)
                {
                    if (!backupFolder(why))
                    {
                        log("import of %s stopped (%s): savedata is unchanged, the next start tries again",
                            pathText(m_import).c_str(), why.c_str());
                        return;
                    }
                    backedUp = true;
                }
                const int64_t savedAt = static_cast<int64_t>(std::time(nullptr));
                if (!writeAtomic(m_folder / file, encodeFile(dir, where, card.order[i], savedAt), why))
                {
                    log("import of %s failed at %s (%s): the card file is left as it is, and the next start tries again",
                        pathText(m_import).c_str(), file.c_str(), why.c_str());
                    break; // no card marker; the lines of the directories that went in are written below
                }
                if (parkedCopy)
                    writeParkedNote(file, name, card.dirs[i], savedAt);
                else if (m_json)
                    writeInfo(m_folder, file, dir, savedAt);
                claimed.insert(file);
                newLines += "dir " + dh + " " + file + (parkedCopy ? " parked\n" : "\n");
                ++imported;
                if (moved)
                    ++renamed;
                if (parkedCopy)
                    ++parkedCount;
            }
            for (const std::string &name : card.damaged)
                log("%s on %s does not read back: not imported", name.c_str(), pathText(m_import).c_str());
            if (foldered)
                syncFolder(m_folder);
            const bool all = (imported + skipped) == card.dirs.size();
            std::string text = markerText;
            if (!text.empty() && text.back() != '\n')
                text += '\n';
            if (all)
                text += "sha256 " + sha + "\ncard " + pathText(m_import.filename()) + "\ntime " +
                        std::to_string(static_cast<long long>(std::time(nullptr))) + "\nimported " + std::to_string(imported) +
                        " renamed " + std::to_string(renamed) + " skipped " + std::to_string(skipped) + "\n";
            text += newLines;
            if ((all || !newLines.empty()) && foldered &&
                !writeAtomic(marker, std::vector<uint8_t>(text.begin(), text.end()), why))
                log("import marker not written (%s): the import is checked again at the next start", why.c_str());
            else if ((all || !newLines.empty()) && !foldered && all)
            {
                // nothing to write into savedata (all skipped): still keep the marker so the card is not read again
                std::filesystem::create_directories(m_folder, error);
                if (!error && !writeAtomic(marker, std::vector<uint8_t>(text.begin(), text.end()), why))
                    log("import marker not written (%s): the import is checked again at the next start", why.c_str());
            }
            log("merged %zu save director%s from %s (left unchanged) into %s, %zu renamed to a free slot, %zu kept aside (system data), %zu skipped", imported,
                imported == 1u ? "y" : "ies", pathText(m_import).c_str(), pathText(m_folder).c_str(), renamed, parkedCount, skipped);
        }

        std::filesystem::path m_folder;
        std::filesystem::path m_import;
        bool m_background = false; // the commit that runs is the card worker's
        std::function<FileStep(const std::string &, const std::vector<uint8_t> &)> m_beforeFile; // CommitInfo::beforeFile of that commit
        bool m_keptByCaller = false; // ... said Keep
        std::map<std::string, Slot> m_slots;
        bool m_json = jsonEnabled();
    };
}
