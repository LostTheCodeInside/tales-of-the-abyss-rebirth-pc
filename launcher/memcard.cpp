#include "memcard.h"

#include "util.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <optional>

namespace toa
{
    namespace
    {
        constexpr uint32_t kPage = 512u;
        constexpr uint32_t kRawPage = 528u;
        constexpr uint32_t kPages = 16384u;
        constexpr uint32_t kCluster = 1024u; // two pages
        constexpr uint32_t kEntriesPerCluster = kCluster / 4u;
        constexpr uint32_t kChainEnd = 0x7FFFFFFFu;
        constexpr uint32_t kAllocated = 0x80000000u;
        constexpr uint16_t kExists = 0x8000u;
        constexpr uint16_t kDirectory = 0x0020u;

        uint16_t le16(const unsigned char *p) { return static_cast<uint16_t>(p[0] | p[1] << 8); }
        uint32_t le32(const unsigned char *p)
        {
            return static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8 | static_cast<uint32_t>(p[2]) << 16 |
                   static_cast<uint32_t>(p[3]) << 24;
        }

        // Shift-JIS (icon.sys titles) to UTF-8, full-width letters made plain.
        std::string fromShiftJis(const unsigned char *text, size_t size)
        {
            size = std::find(text, text + size, '\0') - text;
            if (size == 0)
                return {};
            const char *bytes = reinterpret_cast<const char *>(text);
#ifdef _WIN32
            int length = MultiByteToWideChar(932, 0, bytes, static_cast<int>(size), nullptr, 0);
            std::wstring wide(static_cast<size_t>(std::max(length, 0)), L'\0');
            MultiByteToWideChar(932, 0, bytes, static_cast<int>(size), wide.data(), length);
            length = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_HALFWIDTH, wide.c_str(), static_cast<int>(wide.size()),
                                   nullptr, 0, nullptr, nullptr, 0);
            if (length > 0)
            {
                std::wstring half(static_cast<size_t>(length), L'\0');
                LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_HALFWIDTH, wide.c_str(), static_cast<int>(wide.size()),
                              half.data(), length, nullptr, nullptr, 0);
                wide = half;
            }
            while (!wide.empty() && (wide.back() == L' ' || wide.back() == L'\0'))
                wide.pop_back();
            return narrow(wide);
#else
            return fromShiftJisHalfwidth(std::string_view(bytes, size));
#endif
        }

        class Card
        {
        public:
            explicit Card(std::string data) : m_data(std::move(data)) {}

            bool readSuperblock(std::string &error)
            {
                const unsigned char *super = page(0);
                if (std::memcmp(super, "Sony PS2 Memory Card Format ", 28) != 0)
                {
                    error = "not a formatted PS2 memory card";
                    return false;
                }
                if (le16(super + 40) != kPage || le16(super + 42) != 2u)
                {
                    error = "unsupported page or cluster size";
                    return false;
                }
                m_clusters = std::min<uint32_t>(le32(super + 48), kPages / 2u);
                m_allocOffset = le32(super + 52);
                m_allocEnd = le32(super + 56);
                m_root = le32(super + 60);
                for (uint32_t i = 0; i < 32u; ++i)
                    m_indirect[i] = le32(super + 80 + 4 * i);
                // 1.0 cards: alloc_end counts from alloc_offset (8135); 1.1.0.0 cards from PCSX2: an absolute end (8176 with
                // offset 41). Only the card size bounds it here; chain() bounds every cluster it reads.
                if (m_allocOffset >= m_clusters || m_allocEnd > m_clusters)
                {
                    error = "damaged superblock";
                    return false;
                }
                return true;
            }

            // FAT entry of a cluster relative to the allocation start (mymc's lookup_fat).
            std::optional<uint32_t> fat(uint32_t cluster) const
            {
                const uint32_t index = cluster / kEntriesPerCluster;
                const uint32_t indirectIndex = index / kEntriesPerCluster;
                if (indirectIndex >= 32u)
                    return std::nullopt;
                const auto fatCluster = word(m_indirect[indirectIndex], index % kEntriesPerCluster);
                if (!fatCluster)
                    return std::nullopt;
                return word(*fatCluster, cluster % kEntriesPerCluster);
            }

            // The data of a file or folder: its cluster chain, up to size bytes.
            std::optional<std::string> chain(uint32_t first, uint64_t size) const
            {
                std::string out;
                uint32_t cluster = first;
                for (uint32_t steps = 0; out.size() < size; ++steps)
                {
                    if (steps > m_clusters || cluster >= m_allocEnd || uint64_t{cluster} + m_allocOffset >= m_clusters)
                        return std::nullopt;
                    const auto bytes = clusterData(cluster + m_allocOffset);
                    if (!bytes)
                        return std::nullopt;
                    out.append(*bytes);
                    const auto entry = fat(cluster);
                    if (!entry || !(*entry & kAllocated))
                        return std::nullopt;
                    const uint32_t next = *entry & ~kAllocated;
                    if (next == kChainEnd)
                        break;
                    cluster = next;
                }
                if (out.size() > size)
                    out.resize(static_cast<size_t>(size));
                return out;
            }

            // The 512-byte entries of a folder. A save folder's count is in its entry in the root; the root's own count
            // is in its first entry, "." (count 0 here).
            std::optional<std::vector<std::string>> folder(uint32_t first, uint32_t count = 0) const
            {
                if (count == 0)
                {
                    const auto head = chain(first, kCluster);
                    if (!head || head->size() < kPage)
                        return std::nullopt;
                    count = le32(reinterpret_cast<const unsigned char *>(head->data()) + 4);
                }
                count = std::min<uint32_t>(count, 4096u);
                const auto data = chain(first, uint64_t{count} * kPage);
                if (!data)
                    return std::nullopt;
                std::vector<std::string> entries;
                for (size_t offset = 0; offset + kPage <= data->size(); offset += kPage)
                    entries.push_back(data->substr(offset, kPage));
                return entries;
            }

            uint32_t root() const { return m_root; }
            uint64_t capacityBytes() const { return uint64_t{usableEnd()} * kCluster; }

            uint64_t freeBytes() const
            {
                uint64_t free = 0;
                for (uint32_t cluster = 0; cluster < usableEnd(); ++cluster)
                    if (const auto entry = fat(cluster); entry && !(*entry & kAllocated))
                        free += kCluster;
                return free;
            }

        private:
            // alloc_end bounded by the file (a 1.1.0.0 card's is an absolute end)
            uint32_t usableEnd() const { return std::min<uint32_t>(m_allocEnd, m_clusters - m_allocOffset); }

            const unsigned char *page(uint32_t index) const
            {
                return reinterpret_cast<const unsigned char *>(m_data.data()) + size_t{index} * kRawPage;
            }

            std::optional<std::string> clusterData(uint32_t cluster) const
            {
                if (cluster >= m_clusters || uint64_t{cluster} * 2u + 1u >= kPages)
                    return std::nullopt;
                std::string bytes(reinterpret_cast<const char *>(page(cluster * 2u)), kPage);
                bytes.append(reinterpret_cast<const char *>(page(cluster * 2u + 1u)), kPage);
                return bytes;
            }

            std::optional<uint32_t> word(uint32_t cluster, uint32_t index) const
            {
                const auto bytes = clusterData(cluster);
                if (!bytes)
                    return std::nullopt;
                return le32(reinterpret_cast<const unsigned char *>(bytes->data()) + 4u * index);
            }

            std::string m_data;
            uint32_t m_clusters = 0;
            uint32_t m_allocOffset = 0;
            uint32_t m_allocEnd = 0;
            uint32_t m_root = 0;
            uint32_t m_indirect[32] = {};
        };

        struct Entry
        {
            uint16_t mode;
            uint32_t length;
            uint32_t cluster;
            std::string name;
            std::string modified;
        };

        Entry parseEntry(const std::string &raw)
        {
            const auto *p = reinterpret_cast<const unsigned char *>(raw.data());
            Entry entry{le16(p), le32(p + 4), le32(p + 16), {}, {}};
            const char *name = reinterpret_cast<const char *>(p + 64);
            entry.name.assign(name, strnlen(name, 32));
            // unused, second, minute, hour, day, month, year (16-bit): the PS2's clock, which runs on Japan time
            const unsigned char *tod = p + 24;
            const unsigned year = le16(tod + 6);
            if (year >= 1990u && year <= 2200u && tod[5] >= 1u && tod[5] <= 12u && tod[4] >= 1u && tod[4] <= 31u &&
                tod[3] < 24u && tod[2] < 60u && tod[1] < 60u)
            {
                char text[40];
                std::snprintf(text, sizeof(text), "%04u-%02u-%02uT%02u:%02u:%02u+09:00", year, unsigned{tod[5]},
                              unsigned{tod[4]}, unsigned{tod[3]}, unsigned{tod[2]}, unsigned{tod[1]});
                entry.modified = text;
            }
            return entry;
        }
    }

    CardInfo readCard(const fs::path &image)
    {
        CardInfo info;
        std::string error;
        auto data = readFile(image, kCardImageSize, error);
        if (!data)
        {
            info.error = error;
            return info;
        }
        if (data->size() != kCardImageSize)
        {
            info.error = "not an 8 MB card image (" + std::to_string(data->size()) + " bytes)";
            return info;
        }
        if (std::all_of(data->begin(), data->begin() + kRawPage, [](char ch) { return static_cast<unsigned char>(ch) == 0xFFu; }))
        {
            info.blank = true;
            return info;
        }
        Card card(std::move(*data));
        if (!card.readSuperblock(info.error))
            return info;
        info.formatted = true;
        info.freeBytes = card.freeBytes();
        info.capacityBytes = card.capacityBytes();
        const auto root = card.folder(card.root());
        if (!root)
        {
            info.error = "the root folder cannot be read";
            return info;
        }
        for (const std::string &raw : *root)
        {
            const Entry entry = parseEntry(raw);
            if (!(entry.mode & kExists) || !(entry.mode & kDirectory) || entry.name == "." || entry.name == "..")
                continue;
            CardSave save;
            save.folder = bytesToUtf8(entry.name);
            save.modified = entry.modified;
            if (const auto files = card.folder(entry.cluster, entry.length))
            {
                for (const std::string &fileRaw : *files)
                {
                    const Entry file = parseEntry(fileRaw);
                    if (!(file.mode & kExists) || (file.mode & kDirectory))
                        continue;
                    save.bytes += file.length;
                    if (file.name != "icon.sys")
                        continue;
                    // icon.sys: "PS2D", the offset of the title's second line (bytes) at 6, the title at 0xC0.
                    const auto icon = card.chain(file.cluster, std::min<uint32_t>(file.length, 964u));
                    if (!icon || icon->size() < 0xC0u + 68u || icon->compare(0, 4, "PS2D") != 0)
                        continue;
                    const auto *p = reinterpret_cast<const unsigned char *>(icon->data());
                    const size_t lineBreak = std::min<size_t>(le16(p + 6), 68u);
                    save.title = fromShiftJis(p + 0xC0, lineBreak ? lineBreak : 68u);
                    if (lineBreak)
                        save.subtitle = fromShiftJis(p + 0xC0 + lineBreak, 68u - lineBreak);
                }
            }
            info.saves.push_back(std::move(save));
        }
        return info;
    }
    namespace
    {
        void put16(unsigned char *p, uint32_t v) { p[0] = static_cast<unsigned char>(v); p[1] = static_cast<unsigned char>(v >> 8); }
        void put32(unsigned char *p, uint32_t v)
        {
            for (int i = 0; i < 4; ++i)
                p[i] = static_cast<unsigned char>(v >> (8 * i));
        }
        int parity(unsigned v)
        {
            int bits = 0;
            for (; v; v &= v - 1u)
                ++bits;
            return bits & 1;
        }

        // The card's Hamming code of 128 bytes: column parity, then the two line parities (mcformat.py ecc()).
        void eccOf(const unsigned char *chunk, unsigned char *out)
        {
            static const unsigned char kMasks[7] = {0x55, 0x33, 0x0F, 0x00, 0xAA, 0xCC, 0xF0};
            unsigned column = 0x77, line0 = 0x7F, line1 = 0x7F;
            for (unsigned i = 0; i < 128u; ++i)
            {
                const unsigned b = chunk[i];
                unsigned c = 0;
                for (unsigned m = 0; m < 7u; ++m)
                    c |= static_cast<unsigned>(parity(b & kMasks[m])) << m;
                column ^= c;
                if (parity(b))
                {
                    line0 ^= ~i & 0x7Fu;
                    line1 ^= i;
                }
            }
            out[0] = static_cast<unsigned char>(column & 0x77u);
            out[1] = static_cast<unsigned char>(line0);
            out[2] = static_cast<unsigned char>(line1);
        }

        // One directory entry (512 bytes): mode, length, created and modified time (the same), name.
        void dirent(unsigned char *p, uint16_t mode, uint32_t length, const char *name, const std::tm &now)
        {
            put16(p, mode);
            put32(p + 4, length);
            for (unsigned char *tod : {p + 8, p + 24})
            {
                tod[1] = static_cast<unsigned char>(now.tm_sec);
                tod[2] = static_cast<unsigned char>(now.tm_min);
                tod[3] = static_cast<unsigned char>(now.tm_hour);
                tod[4] = static_cast<unsigned char>(now.tm_mday);
                tod[5] = static_cast<unsigned char>(now.tm_mon + 1);
                put16(tod + 6, static_cast<uint32_t>(now.tm_year + 1900));
            }
            std::memcpy(p + 64, name, std::strlen(name));
        }
    }

    std::vector<unsigned char> formattedCardImage(const std::tm &now)
    {
        constexpr uint32_t kPagesPerCluster = 2u, kPagesPerBlock = 16u, kClusters = kPages / kPagesPerCluster;
        constexpr uint32_t kBlocks = kPages / kPagesPerBlock, kFirstIfc = 0x2000u / kCluster;
        constexpr uint32_t kFatClusters = (kClusters - (kFirstIfc + 2u) + kEntriesPerCluster - 1u) / kEntriesPerCluster; // 32
        constexpr uint32_t kIfcClusters = (kFatClusters + kEntriesPerCluster - 1u) / kEntriesPerCluster;               // 1
        constexpr uint32_t kAllocOffset = kFirstIfc + kIfcClusters + kFatClusters;                                     // 41
        constexpr uint32_t kBackup1 = kBlocks - 1u, kBackup2 = kBlocks - 2u;
        constexpr uint32_t kAllocEnd = kBackup2 * (kPagesPerBlock / kPagesPerCluster) - kAllocOffset; // 8135
        constexpr uint32_t kFree = 0x7FFFFFFFu, kEnd = 0xFFFFFFFFu;

        std::vector<unsigned char> data(static_cast<size_t>(kPages) * kPage, 0);
        std::vector<bool> used(kPages, false);
        const auto page = [&](uint32_t index) { used[index] = true; return data.data() + static_cast<size_t>(index) * kPage; };
        const auto cluster = [&](uint32_t index) { page(index * 2u + 1u); return page(index * 2u); };

        unsigned char *sb = page(0);
        std::memset(sb, 0xFF, kPage);
        std::memset(sb, 0, 340);
        std::memcpy(sb, "Sony PS2 Memory Card Format ", 28);
        std::memcpy(sb + 28, "1.2.0.0", 7);
        put16(sb + 40, kPage);
        put16(sb + 42, kPagesPerCluster);
        put16(sb + 44, kPagesPerBlock);
        put16(sb + 46, 0xFF00u);
        put32(sb + 48, kClusters);
        put32(sb + 52, kAllocOffset);
        put32(sb + 56, kAllocEnd);
        put32(sb + 60, 0);
        put32(sb + 64, kBackup1);
        put32(sb + 68, kBackup2);
        for (uint32_t i = 0; i < kIfcClusters; ++i)
            put32(sb + 80 + 4u * i, kFirstIfc + i);
        std::memset(sb + 208, 0xFF, 128); // bad block list: none
        sb[336] = 2;                      // a PS2 card
        sb[337] = 0x52;                   // flags as the card reports them

        const uint32_t fatFirst = kFirstIfc + kIfcClusters;
        unsigned char *ifc = cluster(kFirstIfc);
        for (uint32_t i = 0; i < kEntriesPerCluster; ++i)
            put32(ifc + 4u * i, i < kFatClusters ? fatFirst + i : kEnd);
        for (uint32_t c = 0; c < kFatClusters; ++c)
        {
            unsigned char *fat = cluster(fatFirst + c);
            for (uint32_t i = 0; i < kEntriesPerCluster; ++i)
            {
                const uint32_t entry = c * kEntriesPerCluster + i;
                put32(fat + 4u * i, entry == 0 || entry >= kAllocEnd ? kEnd : kFree);
            }
        }
        unsigned char *root = cluster(kAllocOffset);
        dirent(root, 0x8427u, 2, ".", now);         // read/write/execute, directory, 0400, exists
        dirent(root + kPage, 0xA426u, 0, "..", now); // write/execute, directory, 0400, hidden, exists

        std::vector<unsigned char> image(static_cast<size_t>(kCardImageSize), 0xFF);
        for (uint32_t p = 0; p < kPages; ++p)
        {
            if (!used[p])
                continue;
            unsigned char *raw = image.data() + static_cast<size_t>(p) * kRawPage;
            std::memcpy(raw, data.data() + static_cast<size_t>(p) * kPage, kPage);
            for (unsigned chunk = 0; chunk < 4u; ++chunk)
                eccOf(raw + 128u * chunk, raw + kPage + 3u * chunk);
            std::memset(raw + kPage + 12u, 0, 4);
        }
        return image;
    }

    bool formatBlankCard(const fs::path &image, std::string &error)
    {
        const std::string name = utf8(image.filename());
        const auto bytes = readFile(image, kCardImageSize, error);
        if (!bytes)
            return false;
        if (bytes->size() != kCardImageSize || bytes->find_first_not_of('\xFF') != std::string::npos)
        {
            error = name + " is not a blank card: formatting it would delete what it holds, so it was left as it is";
            return false;
        }
        std::time_t seconds = std::time(nullptr);
        std::tm now{};
#ifdef _WIN32
        localtime_s(&now, &seconds);
#else
        localtime_r(&seconds, &now);
#endif
        const std::vector<unsigned char> card = formattedCardImage(now);
        // writeFileAtomic: a temporary file next to the card, flushed, then renamed over it.
        if (!writeFileAtomic(image, std::string_view(reinterpret_cast<const char *>(card.data()), card.size()), error))
        {
            error += "; the card was left as it was";
            return false;
        }
        return true;
    }
}
