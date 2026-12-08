// Texture pack import (texpack.h): own zip reader (central directory, ZIP64, stored + deflate, CRC-32), folder walk
// without following links, checked relative paths, staging folder + two-phase rename with rollback and a journal.

#include "texpack.h"

#include "util.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <system_error>
#include <thread>

#ifdef _WIN32
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace toa::texpack
{
    namespace
    {
        constexpr uint64_t kMaxCentralBytes = 256ull << 20;
        constexpr size_t kMaxWalk = 2000000; // folder entries looked at, textures or not

        // ---- files --------------------------------------------------------------------------------------------
        struct FileCloser
        {
            void operator()(std::FILE *file) const
            {
                if (file)
                    std::fclose(file);
            }
        };
        using File = std::unique_ptr<std::FILE, FileCloser>;

        File openRead(const fs::path &path, bool noFollow)
        {
#ifdef _WIN32
            (void)noFollow; // the caller checked symlink_status; Windows has no O_NOFOLLOW for fopen
            return File(_wfopen(path.c_str(), L"rb"));
#else
            const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | (noFollow ? O_NOFOLLOW : 0));
            if (fd < 0)
                return File();
            std::FILE *file = ::fdopen(fd, "rb");
            if (!file)
                ::close(fd);
            return File(file);
#endif
        }

        // Exclusive create: a name that is there already (a second pack file the file system takes for the same
        // name, or anything planted in staging) fails with EEXIST instead of being overwritten or followed.
        File openWrite(const fs::path &path)
        {
#ifdef _WIN32
            return File(_wfopen(path.c_str(), L"wbx"));
#else
            const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
            if (fd < 0)
                return File();
            std::FILE *file = ::fdopen(fd, "wb");
            if (!file)
                ::close(fd);
            return File(file);
#endif
        }

        // Data and name of a written file on the disk before the next step relies on it (the journal).
        bool syncFile(std::FILE *file)
        {
            if (std::fflush(file) != 0)
                return false;
#ifdef _WIN32
            return _commit(_fileno(file)) == 0;
#else
            return ::fsync(fileno(file)) == 0;
#endif
        }

        bool seekTo(std::FILE *file, uint64_t offset)
        {
#ifdef _WIN32
            return _fseeki64(file, static_cast<__int64>(offset), SEEK_SET) == 0;
#else
            return fseeko(file, static_cast<off_t>(offset), SEEK_SET) == 0;
#endif
        }

        bool readAt(std::FILE *file, uint64_t offset, void *data, size_t size)
        {
            return seekTo(file, offset) && std::fread(data, 1, size, file) == size;
        }

        uint16_t le16(const uint8_t *p) { return static_cast<uint16_t>(p[0] | p[1] << 8); }
        uint32_t le32(const uint8_t *p)
        {
            return static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8 | static_cast<uint32_t>(p[2]) << 16 |
                   static_cast<uint32_t>(p[3]) << 24;
        }
        uint64_t le64(const uint8_t *p) { return le32(p) | static_cast<uint64_t>(le32(p + 4)) << 32; }

        // ---- CRC-32 (zip polynomial) ----------------------------------------------------------------------------
        const std::array<uint32_t, 256> &crcTable()
        {
            static const std::array<uint32_t, 256> table = [] {
                std::array<uint32_t, 256> t{};
                for (uint32_t n = 0; n < 256; ++n)
                {
                    uint32_t c = n;
                    for (int k = 0; k < 8; ++k)
                        c = (c & 1u) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
                    t[n] = c;
                }
                return t;
            }();
            return table;
        }

        uint32_t crcUpdate(uint32_t crc, const uint8_t *data, size_t size)
        {
            const auto &table = crcTable();
            crc = ~crc;
            while (size--)
                crc = table[(crc ^ *data++) & 0xFFu] ^ (crc >> 8);
            return ~crc;
        }

        // ---- output: a file with the CRC taken on the way and a hard size limit ---------------------------------
        class Sink
        {
        public:
            Sink(std::FILE *file, uint64_t limit, Progress *progress = nullptr)
                : m_file(file), m_limit(limit), m_progress(progress), m_window(32768)
            {
                m_buffer.reserve(1u << 16);
            }
            bool put(uint8_t byte)
            {
                if (m_total >= m_limit)
                    return m_over = true, false;
                m_window[m_total & 32767u] = byte;
                ++m_total;
                m_buffer.push_back(byte);
                return m_buffer.size() < (1u << 16) || flush();
            }
            bool copy(uint32_t distance, uint32_t length)
            {
                if (distance == 0 || distance > 32768u || distance > m_total)
                    return false;
                while (length--)
                    if (!put(m_window[(m_total - distance) & 32767u]))
                        return false;
                return true;
            }
            bool write(const uint8_t *data, size_t size)
            {
                if (size > m_limit - m_total)
                    return m_over = true, false;
                if (!flush() || cancelled())
                    return false;
                for (size_t i = 0; i < size; ++i)
                    m_window[(m_total + i) & 32767u] = data[i];
                m_total += size;
                m_crc = crcUpdate(m_crc, data, size);
                if (std::fwrite(data, 1, size, m_file) != size)
                    return m_writeFailed = true, false;
                if (m_progress)
                    m_progress->bytes += size;
                return true;
            }
            bool flush()
            {
                if (m_buffer.empty())
                    return true;
                if (cancelled())
                    return false;
                m_crc = crcUpdate(m_crc, m_buffer.data(), m_buffer.size());
                const bool ok = std::fwrite(m_buffer.data(), 1, m_buffer.size(), m_file) == m_buffer.size();
                if (ok && m_progress)
                    m_progress->bytes += m_buffer.size();
                m_buffer.clear();
                if (!ok)
                    m_writeFailed = true;
                return ok;
            }
            bool cancelled()
            {
                if (m_progress && m_progress->cancel)
                    m_cancelled = true;
                return m_cancelled;
            }
            uint64_t total() const { return m_total; }
            uint32_t crc() const { return m_crc; }
            bool over() const { return m_over; }
            bool writeFailed() const { return m_writeFailed; }
            bool wasCancelled() const { return m_cancelled; }

        private:
            std::FILE *m_file;
            uint64_t m_limit;
            Progress *m_progress;
            uint64_t m_total = 0;
            uint32_t m_crc = 0;
            bool m_over = false, m_writeFailed = false, m_cancelled = false;
            std::vector<uint8_t> m_window;
            std::vector<uint8_t> m_buffer;
        };

        // ---- input: at most `left` bytes of a file, buffered ----------------------------------------------------
        class Source
        {
        public:
            Source(std::FILE *file, uint64_t left) : m_file(file), m_left(left), m_buffer(1u << 16) {}
            int get()
            {
                if (m_pos == m_len && !refill())
                    return -1;
                return m_buffer[m_pos++];
            }
            // Up to size bytes straight from the buffer / file (stored blocks).
            size_t take(uint8_t *data, size_t size)
            {
                size_t done = 0;
                while (done < size)
                {
                    if (m_pos == m_len && !refill())
                        break;
                    const size_t n = std::min(size - done, m_len - m_pos);
                    std::memcpy(data + done, m_buffer.data() + m_pos, n);
                    m_pos += n;
                    done += n;
                }
                return done;
            }
            bool readFailed() const { return m_readFailed; }

        private:
            bool refill()
            {
                if (m_left == 0)
                    return false;
                const size_t want = static_cast<size_t>(std::min<uint64_t>(m_buffer.size(), m_left));
                m_len = std::fread(m_buffer.data(), 1, want, m_file);
                m_pos = 0;
                if (m_len == 0)
                    return m_readFailed = true, false;
                m_left -= m_len;
                return true;
            }
            std::FILE *m_file;
            uint64_t m_left;
            std::vector<uint8_t> m_buffer;
            size_t m_pos = 0, m_len = 0;
            bool m_readFailed = false;
        };

        // ---- inflate (RFC 1951), canonical Huffman decoding ----------------------------------------------------
        struct Huffman
        {
            uint16_t count[16];
            uint16_t symbol[320];
        };

        // 0 complete, > 0 incomplete, < 0 over-subscribed.
        int construct(Huffman &h, const uint16_t *length, int n)
        {
            std::memset(h.count, 0, sizeof h.count);
            for (int s = 0; s < n; ++s)
                h.count[length[s]]++;
            if (h.count[0] == n)
                return 0;
            int left = 1;
            for (int len = 1; len < 16; ++len)
            {
                left <<= 1;
                left -= h.count[len];
                if (left < 0)
                    return left;
            }
            uint16_t offs[16];
            offs[1] = 0;
            for (int len = 1; len < 15; ++len)
                offs[len + 1] = static_cast<uint16_t>(offs[len] + h.count[len]);
            for (int s = 0; s < n; ++s)
                if (length[s] != 0)
                    h.symbol[offs[length[s]]++] = static_cast<uint16_t>(s);
            return left;
        }

        class Inflater
        {
        public:
            Inflater(Source &in, Sink &out) : m_in(in), m_out(out) {}

            bool run()
            {
                int last = 0;
                do
                {
                    int type = 0;
                    if (!bits(1, last) || !bits(2, type))
                        return false;
                    bool ok = false;
                    if (type == 0)
                        ok = stored();
                    else if (type == 1)
                        ok = fixed();
                    else if (type == 2)
                        ok = dynamic();
                    if (!ok)
                        return false;
                } while (!last);
                return m_out.flush();
            }

        private:
            bool bits(int need, int &value)
            {
                uint32_t val = m_bitBuf;
                while (m_bitCount < need)
                {
                    const int byte = m_in.get();
                    if (byte < 0)
                        return false;
                    val |= static_cast<uint32_t>(byte) << m_bitCount;
                    m_bitCount += 8;
                }
                m_bitBuf = val >> need;
                m_bitCount -= need;
                value = static_cast<int>(val & ((1u << need) - 1u));
                return true;
            }

            int decode(const Huffman &h)
            {
                int code = 0, first = 0, index = 0;
                for (int len = 1; len < 16; ++len)
                {
                    int bit = 0;
                    if (!bits(1, bit))
                        return -1;
                    code |= bit;
                    const int count = h.count[len];
                    if (code - count < first)
                        return h.symbol[index + (code - first)];
                    index += count;
                    first += count;
                    first <<= 1;
                    code <<= 1;
                }
                return -1;
            }

            bool stored()
            {
                m_bitBuf = 0;
                m_bitCount = 0;
                uint8_t head[4];
                if (m_in.take(head, 4) != 4)
                    return false;
                const uint16_t len = le16(head), nlen = le16(head + 2);
                if (len != static_cast<uint16_t>(~nlen))
                    return false;
                uint8_t chunk[4096];
                size_t left = len;
                while (left)
                {
                    const size_t n = std::min(left, sizeof chunk);
                    if (m_in.take(chunk, n) != n)
                        return false;
                    for (size_t i = 0; i < n; ++i)
                        if (!m_out.put(chunk[i]))
                            return false;
                    left -= n;
                }
                return true;
            }

            bool codes(const Huffman &lencode, const Huffman &distcode)
            {
                static const uint16_t lbase[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                                   31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
                static const uint8_t lext[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                                 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
                static const uint16_t dbase[30] = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,
                                                   33,  49,  65,  97,  129, 193,  257,  385,  513,  769,
                                                   1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
                static const uint8_t dext[30] = {0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                                 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
                for (;;)
                {
                    int symbol = decode(lencode);
                    if (symbol < 0)
                        return false;
                    if (symbol < 256)
                    {
                        if (!m_out.put(static_cast<uint8_t>(symbol)))
                            return false;
                        continue;
                    }
                    if (symbol == 256)
                        return true;
                    symbol -= 257;
                    if (symbol >= 29)
                        return false;
                    int extra = 0;
                    if (!bits(lext[symbol], extra))
                        return false;
                    const uint32_t length = lbase[symbol] + static_cast<uint32_t>(extra);
                    symbol = decode(distcode);
                    if (symbol < 0 || symbol >= 30)
                        return false;
                    if (!bits(dext[symbol], extra))
                        return false;
                    const uint32_t distance = dbase[symbol] + static_cast<uint32_t>(extra);
                    if (!m_out.copy(distance, length))
                        return false;
                }
            }

            bool fixed()
            {
                static Huffman lencode, distcode;
                static const bool built = [] {
                    uint16_t lengths[288];
                    int s = 0;
                    for (; s < 144; ++s)
                        lengths[s] = 8;
                    for (; s < 256; ++s)
                        lengths[s] = 9;
                    for (; s < 280; ++s)
                        lengths[s] = 7;
                    for (; s < 288; ++s)
                        lengths[s] = 8;
                    construct(lencode, lengths, 288);
                    for (s = 0; s < 30; ++s)
                        lengths[s] = 5;
                    construct(distcode, lengths, 30);
                    return true;
                }();
                (void)built;
                return codes(lencode, distcode);
            }

            bool dynamic()
            {
                static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
                int nlen = 0, ndist = 0, ncode = 0;
                if (!bits(5, nlen) || !bits(5, ndist) || !bits(4, ncode))
                    return false;
                nlen += 257;
                ndist += 1;
                ncode += 4;
                if (nlen > 286 || ndist > 30)
                    return false;
                uint16_t lengths[320] = {};
                for (int i = 0; i < ncode; ++i)
                {
                    int v = 0;
                    if (!bits(3, v))
                        return false;
                    lengths[order[i]] = static_cast<uint16_t>(v);
                }
                Huffman lencode, distcode;
                if (construct(lencode, lengths, 19) != 0)
                    return false;
                int index = 0;
                while (index < nlen + ndist)
                {
                    int symbol = decode(lencode);
                    if (symbol < 0)
                        return false;
                    if (symbol < 16)
                    {
                        lengths[index++] = static_cast<uint16_t>(symbol);
                        continue;
                    }
                    uint16_t len = 0;
                    int repeat = 0;
                    if (symbol == 16)
                    {
                        if (index == 0)
                            return false;
                        len = lengths[index - 1];
                        if (!bits(2, repeat))
                            return false;
                        repeat += 3;
                    }
                    else if (symbol == 17)
                    {
                        if (!bits(3, repeat))
                            return false;
                        repeat += 3;
                    }
                    else
                    {
                        if (!bits(7, repeat))
                            return false;
                        repeat += 11;
                    }
                    if (index + repeat > nlen + ndist)
                        return false;
                    while (repeat--)
                        lengths[index++] = len;
                }
                if (lengths[256] == 0)
                    return false;
                int err = construct(lencode, lengths, nlen);
                if (err < 0 || (err > 0 && nlen - lencode.count[0] != 1))
                    return false;
                err = construct(distcode, lengths + nlen, ndist);
                if (err < 0 || (err > 0 && ndist - distcode.count[0] != 1))
                    return false;
                return codes(lencode, distcode);
            }

            Source &m_in;
            Sink &m_out;
            uint32_t m_bitBuf = 0;
            int m_bitCount = 0;
        };

        // ---- names ----------------------------------------------------------------------------------------------
        std::string lower(std::string_view text)
        {
            std::string out(text);
            for (char &ch : out)
                if (ch >= 'A' && ch <= 'Z')
                    ch = static_cast<char>(ch + 32);
            return out;
        }

        bool isTexture(std::string_view name)
        {
            if (name.size() < 5)
                return false;
            const std::string ext = lower(name.substr(name.size() - 4));
            return ext == ".png" || ext == ".dds";
        }

        // A name from the zip for a message: printable ASCII only, at most 80 characters.
        std::string files(size_t n)
        {
            return std::to_string(n) + (n == 1 ? " file" : " files");
        }

        std::string shown(std::string_view raw)
        {
            std::string out;
            for (const char ch : raw.substr(0, 80))
                out += (ch >= 0x20 && ch < 0x7F) ? ch : '?';
            if (raw.size() > 80)
                out += "...";
            return out;
        }

        std::string joined(const std::vector<std::string> &parts, size_t from)
        {
            std::string out;
            for (size_t i = from; i < parts.size(); ++i)
                out += (out.empty() ? "" : "/") + parts[i];
            return out;
        }

        fs::path below(const fs::path &root, const std::string &rel)
        {
            fs::path out = root;
            size_t start = 0;
            while (start <= rel.size())
            {
                const size_t end = std::min(rel.find('/', start), rel.size());
                out /= pathFromUtf8(rel.substr(start, end - start));
                start = end + 1;
            }
            return out;
        }

        // macOS zips carry __MACOSX/ folders and ._name AppleDouble files: resource data, never a texture.
        bool appleJunk(const std::vector<std::string> &parts)
        {
            for (const std::string &part : parts)
                if (lower(part) == "__macosx")
                    return true;
            return !parts.empty() && parts.back().rfind("._", 0) == 0;
        }

        // Each part of rel that exists below replacements must be a real folder (not a link, a junction or a file:
        // a link would move the write out of replacements), and the file itself absent or a regular file. exists
        // tells whether the file is there.
        bool checkParents(const fs::path &replacements, const std::string &rel, bool &exists, std::string &error)
        {
            exists = false;
            fs::path at = replacements;
            size_t start = 0;
            for (;;)
            {
                const size_t slash = rel.find('/', start);
                at /= pathFromUtf8(rel.substr(start, slash == std::string::npos ? std::string::npos : slash - start));
                std::error_code ec;
                const fs::file_status st = fs::symlink_status(at, ec);
                if (st.type() == fs::file_type::not_found)
                    return true; // the rest gets made
                if (ec)
                {
                    error = "The texture pack folder cannot be read at " + shown(rel) + ".";
                    return false;
                }
                if (slash == std::string::npos)
                {
                    if (st.type() == fs::file_type::directory)
                    {
                        error = "A folder in the texture pack folder has the name of a file in the pack: " + shown(rel) + ".";
                        return false;
                    }
                    if (st.type() != fs::file_type::regular)
                    {
                        error = "The texture pack folder has a link (or other special file) where the pack puts " +
                                shown(rel) + ": remove it first.";
                        return false;
                    }
                    exists = true;
                    return true;
                }
                if (st.type() != fs::file_type::directory) // MSVC reports a junction as junction, not directory
                {
                    error = "The texture pack folder has a link or a file where the pack needs a folder (" +
                            shown(rel.substr(0, slash)) + "): remove it first.";
                    return false;
                }
                start = slash + 1;
            }
        }

        // The staged copy (.import-tmp/new/<rel>, .import-tmp/old/<rel>) is the longest path the import makes; on
        // Windows it must stay under MAX_PATH, elsewhere under PATH_MAX.
        bool pathTooLong(const fs::path &texRoot, const std::string &rel)
        {
#ifdef _WIN32
            constexpr size_t kMax = 259;
#else
            constexpr size_t kMax = 4095;
#endif
            return below(texRoot / ".import-tmp" / "new", rel).native().size() > kMax;
        }

        // Packs are often zipped with their folder: drop the leading folders up to and with a "replacements" folder
        // all files share (textures/SLUS-21386/replacements/...), else a shared leading "SLUS-21386".
        size_t sharedPrefix(const std::vector<std::vector<std::string>> &all)
        {
            if (all.empty())
                return 0;
            size_t common = all[0].size() - 1; // folders only
            for (const auto &parts : all)
            {
                size_t n = 0;
                while (n < common && n + 1 < parts.size() && lower(parts[n]) == lower(all[0][n]))
                    ++n;
                common = n;
            }
            for (size_t i = common; i-- > 0;)
                if (lower(all[0][i]) == "replacements")
                    return i + 1;
            if (common >= 1 && lower(all[0][0]) == "slus-21386")
                return 1;
            return 0;
        }

        bool finish(Plan &plan, std::vector<std::vector<std::string>> &parts, const fs::path &texRoot, std::string &error)
        {
            if (plan.entries.empty())
            {
                error = plan.zip ? "The zip has no .png or .dds files." : "The folder has no .png or .dds files.";
                return false;
            }
            const size_t strip = sharedPrefix(parts);
            std::set<std::string> seen;
            const fs::path replacements = texRoot / "replacements";
            for (size_t i = 0; i < plan.entries.size(); ++i)
            {
                Entry &entry = plan.entries[i];
                entry.rel = joined(parts[i], strip);
                if (!seen.insert(lower(entry.rel)).second)
                {
                    error = "Two files in the pack have the same name: " + shown(entry.rel) + ".";
                    return false;
                }
                if (pathTooLong(texRoot, entry.rel))
                {
                    error = "The path of " + shown(entry.rel) +
                            " is too long for this computer: move the game to a shorter folder, or use a pack with shorter folder names.";
                    return false;
                }
                bool exists = false;
                if (!checkParents(replacements, entry.rel, exists, error))
                    return false;
                if (exists)
                    ++plan.replace;
            }
            std::error_code ec;
            fs::path probe = texRoot;
            while (!probe.empty() && !fs::exists(probe, ec) && probe.has_parent_path() && probe.parent_path() != probe)
                probe = probe.parent_path();
            const fs::space_info space = fs::space(probe, ec);
            if (!ec && space.available < plan.bytes + kSpareBytes)
            {
                error = "Not enough free disk space: the pack needs " + std::to_string((plan.bytes + kSpareBytes) >> 20) +
                        " MB, the disk has " + std::to_string(space.available >> 20) + " MB free.";
                return false;
            }
            return true;
        }

        bool addTexture(Plan &plan, std::vector<std::vector<std::string>> &parts, Entry entry,
                        std::vector<std::string> path, std::string &error)
        {
            if (entry.size > kMaxFileBytes)
            {
                error = shown(joined(path, 0)) + " is larger than " + std::to_string(kMaxFileBytes >> 20) + " MB.";
                return false;
            }
            if (plan.entries.size() >= kMaxFiles)
            {
                error = "The pack has more than " + std::to_string(kMaxFiles) + " pictures.";
                return false;
            }
            plan.bytes += entry.size;
            if (plan.bytes > kMaxTotalBytes)
            {
                error = "The pack is larger than " + std::to_string(kMaxTotalBytes >> 30) + " GB.";
                return false;
            }
            plan.entries.push_back(std::move(entry));
            parts.push_back(std::move(path));
            return true;
        }

        // ---- zip ------------------------------------------------------------------------------------------------
        bool scanZip(Plan &plan, const fs::path &texRoot, std::string &error)
        {
            const std::string bad = "This file is not a zip the launcher can read";
            std::error_code ec;
            if (!fs::is_regular_file(plan.source, ec))
            {
                error = "The zip file cannot be opened.";
                return false;
            }
            const uint64_t fileSize = fs::file_size(plan.source, ec);
            File file = openRead(plan.source, false);
            if (ec || !file)
            {
                error = "The zip file cannot be opened.";
                return false;
            }
            if (fileSize < 22)
            {
                error = bad + ".";
                return false;
            }
            const size_t tailSize = static_cast<size_t>(std::min<uint64_t>(fileSize, 22 + 65535));
            std::vector<uint8_t> tail(tailSize);
            if (!readAt(file.get(), fileSize - tailSize, tail.data(), tailSize))
            {
                error = "The zip file cannot be read.";
                return false;
            }
            size_t eocd = SIZE_MAX;
            for (size_t i = tailSize - 22 + 1; i-- > 0;)
                if (le32(&tail[i]) == 0x06054B50u && i + 22 + le16(&tail[i + 20]) <= tailSize)
                {
                    eocd = i;
                    break;
                }
            if (eocd == SIZE_MAX)
            {
                error = bad + ".";
                return false;
            }
            const uint8_t *e = &tail[eocd];
            uint64_t entries = le16(e + 10), cdSize = le32(e + 12), cdOffset = le32(e + 16);
            uint32_t disk = le16(e + 4), cdDisk = le16(e + 6);
            const uint64_t eocdPos = fileSize - tailSize + eocd;
            if (entries == 0xFFFFu || cdSize == 0xFFFFFFFFu || cdOffset == 0xFFFFFFFFu)
            {
                uint8_t loc[20], rec[56];
                if (eocdPos < 20 || !readAt(file.get(), eocdPos - 20, loc, 20) || le32(loc) != 0x07064B50u)
                {
                    error = bad + " (damaged ZIP64 end record).";
                    return false;
                }
                const uint64_t recPos = le64(loc + 8);
                if (fileSize < 56 || recPos > fileSize - 56 || !readAt(file.get(), recPos, rec, 56) || le32(rec) != 0x06064B50u)
                {
                    error = bad + " (damaged ZIP64 end record).";
                    return false;
                }
                disk = le32(rec + 16);
                cdDisk = le32(rec + 20);
                entries = le64(rec + 32);
                cdSize = le64(rec + 40);
                cdOffset = le64(rec + 48);
            }
            if (disk != 0 || cdDisk != 0)
            {
                error = "Split zips (.z01, .z02, ...) are not supported: join the parts into one zip first.";
                return false;
            }
            if (entries > kMaxZipEntries || cdSize > kMaxCentralBytes || cdOffset > fileSize || cdSize > fileSize - cdOffset)
            {
                error = bad + " (it lists too many files, or its file list is damaged).";
                return false;
            }
            std::vector<uint8_t> cd(static_cast<size_t>(cdSize));
            if (cdSize && !readAt(file.get(), cdOffset, cd.data(), cd.size()))
            {
                error = "The zip file cannot be read.";
                return false;
            }
            std::vector<std::vector<std::string>> parts;
            size_t pos = 0;
            for (uint64_t n = 0; n < entries; ++n)
            {
                if (pos + 46 > cd.size() || le32(&cd[pos]) != 0x02014B50u)
                {
                    error = bad + " (its file list is damaged).";
                    return false;
                }
                const uint8_t *c = &cd[pos];
                const uint16_t madeBy = le16(c + 4), flags = le16(c + 8), method = le16(c + 10);
                const uint32_t crc = le32(c + 16);
                uint64_t comp = le32(c + 20), size = le32(c + 24);
                const uint16_t nameLen = le16(c + 28), extraLen = le16(c + 30), commentLen = le16(c + 32);
                const uint32_t extAttr = le32(c + 38);
                uint64_t local = le32(c + 42);
                const size_t next = pos + 46u + nameLen + extraLen + commentLen;
                if (next > cd.size())
                {
                    error = bad + " (its file list is damaged).";
                    return false;
                }
                const std::string raw(reinterpret_cast<const char *>(c + 46), nameLen);
                // ZIP64 extra field: the values that are 0xFFFFFFFF in the record follow in this order.
                const uint8_t *x = c + 46 + nameLen, *xEnd = x + extraLen;
                while (x + 4 <= xEnd)
                {
                    const uint16_t id = le16(x), len = le16(x + 2);
                    if (x + 4 + len > xEnd)
                        break;
                    if (id == 0x0001u)
                    {
                        const uint8_t *f = x + 4, *fEnd = f + len;
                        if (size == 0xFFFFFFFFu && f + 8 <= fEnd)
                            size = le64(f), f += 8;
                        if (comp == 0xFFFFFFFFu && f + 8 <= fEnd)
                            comp = le64(f), f += 8;
                        if (local == 0xFFFFFFFFu && f + 8 <= fEnd)
                            local = le64(f), f += 8;
                    }
                    x += 4 + len;
                }
                pos = next;

                std::string name = raw;
                const bool directory = !name.empty() && (name.back() == '/' || name.back() == '\\');
                if (directory)
                    name.pop_back();
                std::vector<std::string> path;
                if (!cleanRelative(name, path))
                {
                    error = "The zip has an unsafe file name (" + shown(raw) + "): nothing was copied.";
                    return false;
                }
                if (directory)
                    continue;
                if (appleJunk(path))
                {
                    ++plan.skipped;
                    continue;
                }
                const bool unixHost = (madeBy >> 8) == 3;
                const uint32_t type = (extAttr >> 16) & 0170000u;
                if (unixHost && type != 0 && type != 0100000u)
                {
                    ++plan.skipped; // symlink, device, ...: never written
                    continue;
                }
                if (!isTexture(name))
                {
                    ++plan.skipped;
                    continue;
                }
                if (!validUtf8(name))
                {
                    error = "The zip has a file name that is not UTF-8 (" + shown(raw) + ").";
                    return false;
                }
                if (flags & 0x0001u)
                {
                    error = "The zip is password-protected: unpack it and import the folder instead.";
                    return false;
                }
                if (method != 0 && method != 8)
                {
                    error = "The zip uses a compression the launcher cannot read (method " + std::to_string(method) +
                            "): repack it as a normal zip, or unpack it and import the folder.";
                    return false;
                }
                if ((method == 0 && comp != size) || local > cdOffset || comp > cdOffset - local)
                {
                    error = bad + " (" + shown(raw) + " is damaged).";
                    return false;
                }
                Entry entry;
                entry.size = size;
                entry.compressed = comp;
                entry.localOffset = local;
                entry.crc = crc;
                entry.method = method;
                if (!addTexture(plan, parts, std::move(entry), std::move(path), error))
                    return false;
            }
            return finish(plan, parts, texRoot, error);
        }

        // ---- folder ---------------------------------------------------------------------------------------------
        bool inside(const fs::path &child, const fs::path &parent)
        {
            auto c = child.begin();
            for (auto p = parent.begin(); p != parent.end(); ++p, ++c)
                if (c == child.end() || *c != *p)
                    return false;
            return true;
        }

        bool scanFolder(Plan &plan, const fs::path &texRoot, std::string &error)
        {
            std::error_code ec;
            const fs::path root = fs::canonical(plan.source, ec);
            if (ec || !fs::is_directory(root, ec))
            {
                error = "The folder cannot be opened.";
                return false;
            }
            const fs::path tex = fs::weakly_canonical(texRoot, ec);
            if (!ec && (inside(root, tex) || inside(tex, root)))
            {
                error = "Pick a folder outside the game's textures folder.";
                return false;
            }
            std::vector<std::vector<std::string>> parts;
            size_t walked = 0;
            fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
            if (ec)
            {
                error = "The folder cannot be read.";
                return false;
            }
            for (; it != end; it.increment(ec))
            {
                if (ec)
                {
                    error = "The folder cannot be read.";
                    return false;
                }
                if (++walked > kMaxWalk)
                {
                    error = "The folder holds too many files: pick the pack's own folder.";
                    return false;
                }
                const fs::file_status st = it->symlink_status(ec);
                if (ec)
                    continue;
                if (fs::is_symlink(st))
                {
                    ++plan.skipped; // not followed (the iterator does not enter linked folders either)
                    continue;
                }
                const std::string name = utf8(it->path().filename());
                if (fs::is_directory(st))
                {
                    if (lower(name) == "__macosx")
                    {
                        ++plan.skipped;
                        it.disable_recursion_pending();
                    }
                    continue;
                }
                if (!fs::is_regular_file(st) || !isTexture(name) || name.rfind("._", 0) == 0)
                {
                    ++plan.skipped;
                    continue;
                }
                const std::string rel = utf8(it->path().lexically_relative(root));
                std::vector<std::string> path;
                if (!cleanRelative(rel, path))
                {
                    error = "The folder has a file name the game folder cannot take (" + shown(rel) + ").";
                    return false;
                }
                Entry entry;
                entry.source = it->path();
                entry.size = it->file_size(ec);
                if (ec)
                {
                    error = shown(rel) + " cannot be read.";
                    return false;
                }
                if (!addTexture(plan, parts, std::move(entry), std::move(path), error))
                    return false;
            }
            return finish(plan, parts, texRoot, error);
        }

        // ---- copy -----------------------------------------------------------------------------------------------
        const char *const kCancelled = "Import cancelled. Nothing was changed.";
        const char *const kJournalHead = "toa-texpack-journal 1";

        std::string writeError(const std::string &rel)
        {
            const int code = errno;
            if (code == ENOSPC)
                return "The disk is full: " + shown(rel) + " could not be written. Nothing was changed.";
            return shown(rel) + " could not be written (" + systemMessage(static_cast<SystemError>(code)) +
                   "). Nothing was changed.";
        }

        std::string clashError(const std::string &rel)
        {
            return "Two files in the pack have the same name on this computer (they differ only in upper / lower case "
                   "or accents): " + shown(rel) + ". Nothing was changed.";
        }

        // openWrite failed: EEXIST is a second pack file with a name the file system takes as the same.
        std::string openError(const std::string &rel)
        {
            return errno == EEXIST ? clashError(rel) : writeError(rel);
        }

#ifdef TOA_TEXPACK_TESTING
        // Test hooks (the unit test's build only): TOA_TEXPACK_FAIL_RENAME / TOA_TEXPACK_CRASH_AT = comma list of
        // rename numbers (counted per run() / recover(), the folder probe not counted) that fail / end the process;
        // TOA_TEXPACK_TEST_FOLD=1 stages under a case-folded name (Latin-1 letters too), as NTFS would;
        // TOA_TEXPACK_LOCK_RENAME = rename numbers whose first TOA_TEXPACK_LOCK_TIMES (default 1) tries are refused as
        // "in use" (the retry path).
        std::atomic<long> g_testRenames{0};

        bool testListed(const char *name, long number)
        {
            const char *value = std::getenv(name);
            for (const char *at = value; at && *at;)
            {
                char *end = nullptr;
                const long listed = std::strtol(at, &end, 10);
                if (end == at)
                    break;
                if (listed == number)
                    return true;
                at = *end == ',' ? end + 1 : end;
            }
            return false;
        }
#endif

        fs::path stagedPath(const fs::path &dir, const std::string &rel)
        {
#ifdef TOA_TEXPACK_TESTING
            if (const char *fold = std::getenv("TOA_TEXPACK_TEST_FOLD"); fold && *fold == '1')
            {
                std::string folded = lower(rel);
                for (size_t i = 1; i < folded.size(); ++i)
                {
                    const unsigned char lead = static_cast<unsigned char>(folded[i - 1]), byte = static_cast<unsigned char>(folded[i]);
                    if (lead == 0xC3u && byte >= 0x80u && byte <= 0x9Eu && byte != 0x97u)
                        folded[i] = static_cast<char>(byte + 0x20u);
                }
                return below(dir, folded);
            }
#endif
            return below(dir, rel);
        }

        // One rename that never replaces: false (code set) when to exists, or on another disk (no copy fallback).
        bool moveOnce(const fs::path &from, const fs::path &to, SystemError &code)
        {
#ifdef _WIN32
            if (MoveFileExW(from.c_str(), to.c_str(), 0)) // no MOVEFILE_REPLACE_EXISTING, no MOVEFILE_COPY_ALLOWED
                return true;
            code = GetLastError();
            return false;
#else
#if defined(__linux__) && defined(RENAME_NOREPLACE)
            if (::renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0)
                return true;
            if (errno != EINVAL && errno != ENOSYS)
                return code = errno, false;
#elif defined(__APPLE__)
            if (::renamex_np(from.c_str(), to.c_str(), RENAME_EXCL) == 0)
                return true;
            if (errno != ENOTSUP && errno != EINVAL)
                return code = errno, false;
#endif
            // a file system without an exclusive rename: check, then rename (the textures folder is ours meanwhile)
            std::error_code ec;
            if (fs::symlink_status(to, ec).type() != fs::file_type::not_found)
                return code = EEXIST, false;
            if (::rename(from.c_str(), to.c_str()) == 0)
                return true;
            return code = errno, false;
#endif
        }

        // A refusal that passes: a virus scanner, an indexer or a backup tool holds the file for a moment.
        bool transient(SystemError code)
        {
#ifdef _WIN32
            return code == ERROR_SHARING_VIOLATION || code == ERROR_ACCESS_DENIED || code == ERROR_LOCK_VIOLATION;
#else
            return code == EBUSY;
#endif
        }

        // moveOnce, retried 5 times 100 ms apart while the refusal is transient (forward moves and undo alike).
        bool moveNoReplace(const fs::path &from, const fs::path &to, SystemError &code, bool counted = true)
        {
            constexpr int kTries = 6; // the first try and 5 retries
            long locked = 0;
#ifdef TOA_TEXPACK_TESTING
            if (counted)
            {
                const long number = ++g_testRenames;
                if (testListed("TOA_TEXPACK_CRASH_AT", number))
                    std::_Exit(3);
                if (testListed("TOA_TEXPACK_FAIL_RENAME", number))
                {
                    code = static_cast<SystemError>(EACCES);
                    return false;
                }
                if (testListed("TOA_TEXPACK_LOCK_RENAME", number))
                {
                    const char *times = std::getenv("TOA_TEXPACK_LOCK_TIMES");
                    locked = times && *times ? std::strtol(times, nullptr, 10) : 1;
                }
            }
#else
            (void)counted;
#endif
            for (int attempt = 1;; ++attempt)
            {
                if (attempt <= locked)
                {
#ifdef _WIN32
                    code = ERROR_SHARING_VIOLATION;
#else
                    code = EBUSY;
#endif
                }
                else if (moveOnce(from, to, code))
                    return true;
                if (attempt >= kTries || !transient(code))
                    return false;
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }

        // The folder's entries on the disk: a rename is durable on POSIX once its folder is synced (NTFS logs it).
        void syncFolder(const fs::path &dir)
        {
#ifdef _WIN32
            (void)dir;
#else
            const int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (fd >= 0)
            {
                (void)::fsync(fd);
                ::close(fd);
            }
#endif
        }

        bool otherDisk(SystemError code)
        {
#ifdef _WIN32
            return code == ERROR_NOT_SAME_DEVICE;
#else
            return code == EXDEV;
#endif
        }

        // The staged file's folders below dir; a pack file in the way (a file and a folder of the same name) is a
        // name clash.
        bool makeStagingFolders(const fs::path &dir, const fs::path &folder, const std::string &rel, std::string &error)
        {
            std::error_code ec;
            fs::create_directories(folder, ec);
            if (!ec)
                return true;
            for (fs::path at = folder; at != dir && at.has_parent_path() && at.parent_path() != at; at = at.parent_path())
            {
                std::error_code ignore;
                const fs::file_type type = fs::symlink_status(at, ignore).type();
                if (type != fs::file_type::not_found && type != fs::file_type::directory)
                {
                    error = clashError(rel);
                    return false;
                }
            }
            error = shown(rel) + " could not be written (" + ec.message() + "). Nothing was changed.";
            return false;
        }

        bool stageZipEntry(std::FILE *zip, uint64_t zipSize, const Entry &entry, const fs::path &target, std::string &error,
                           Progress *progress)
        {
            uint8_t head[30];
            if (!readAt(zip, entry.localOffset, head, 30) || le32(head) != 0x04034B50u)
            {
                error = "The zip is damaged at " + shown(entry.rel) + ". Nothing was changed.";
                return false;
            }
            const uint64_t data = entry.localOffset + 30 + le16(head + 26) + le16(head + 28);
            if (data > zipSize || entry.compressed > zipSize - data || !seekTo(zip, data))
            {
                error = "The zip is damaged at " + shown(entry.rel) + ". Nothing was changed.";
                return false;
            }
            File out = openWrite(target);
            if (!out)
            {
                error = openError(entry.rel);
                return false;
            }
            Source in(zip, entry.compressed);
            Sink sink(out.get(), entry.size, progress);
            bool ok;
            if (entry.method == 0)
            {
                std::vector<uint8_t> chunk(1u << 20);
                ok = true;
                for (uint64_t left = entry.size; ok && left;)
                {
                    const size_t n = in.take(chunk.data(), static_cast<size_t>(std::min<uint64_t>(chunk.size(), left)));
                    ok = n != 0 && sink.write(chunk.data(), n);
                    left -= n;
                }
            }
            else
                ok = Inflater(in, sink).run();
            ok = ok && sink.flush();
            const bool written = std::fflush(out.get()) == 0 && !sink.writeFailed();
            out.reset();
            if (sink.wasCancelled())
            {
                error = kCancelled;
                return false;
            }
            if (!written)
            {
                error = writeError(entry.rel);
                return false;
            }
            if (!ok || sink.over() || sink.total() != entry.size || sink.crc() != entry.crc || in.readFailed())
            {
                error = "The zip is damaged at " + shown(entry.rel) + " (its check sum does not match). Nothing was changed.";
                return false;
            }
            return true;
        }

        bool stageFile(const Entry &entry, const fs::path &target, std::string &error, Progress *progress)
        {
            std::error_code ec;
            if (fs::is_symlink(fs::symlink_status(entry.source, ec)))
            {
                error = shown(entry.rel) + " became a link while importing. Nothing was changed.";
                return false;
            }
            File in = openRead(entry.source, true);
            if (!in)
            {
                error = shown(entry.rel) + " cannot be read. Nothing was changed.";
                return false;
            }
            File out = openWrite(target);
            if (!out)
            {
                error = openError(entry.rel);
                return false;
            }
            std::vector<uint8_t> chunk(1u << 20);
            uint64_t total = 0;
            bool cancelled = false;
            for (;;)
            {
                if (progress && progress->cancel)
                {
                    cancelled = true;
                    break;
                }
                const size_t n = std::fread(chunk.data(), 1, chunk.size(), in.get());
                if (n == 0)
                    break;
                total += n;
                if (total > entry.size || std::fwrite(chunk.data(), 1, n, out.get()) != n)
                    break;
                if (progress)
                    progress->bytes += n;
            }
            const bool readOk = !std::ferror(in.get());
            const bool written = std::fflush(out.get()) == 0 && !std::ferror(out.get());
            out.reset();
            if (cancelled)
            {
                error = kCancelled;
                return false;
            }
            if (!written)
            {
                error = writeError(entry.rel);
                return false;
            }
            if (!readOk || total != entry.size)
            {
                error = shown(entry.rel) + " changed while importing. Nothing was changed.";
                return false;
            }
            return true;
        }

        // Folders of rel below replacements, made part by part (each existing part a real folder); made gets the new
        // ones, for the rollback.
        bool makeFolders(const fs::path &replacements, const std::string &rel, std::vector<fs::path> &made, std::string &error)
        {
            fs::path at = replacements;
            for (size_t start = 0, slash; (slash = rel.find('/', start)) != std::string::npos; start = slash + 1)
            {
                at /= pathFromUtf8(rel.substr(start, slash - start));
                std::error_code ec;
                const fs::file_type type = fs::symlink_status(at, ec).type();
                if (type == fs::file_type::directory)
                    continue;
                if (type != fs::file_type::not_found)
                {
                    error = "The texture pack folder has a link or a file where the pack needs a folder (" +
                            shown(rel.substr(0, slash)) + ").";
                    return false;
                }
                if (!fs::create_directory(at, ec) || ec)
                {
                    error = "A folder for " + shown(rel) + " could not be made (" + ec.message() + ").";
                    return false;
                }
                made.push_back(at);
            }
            return true;
        }

        // Puts every rel back as it was before the import. State per rel, kept by the rename order: new/<rel> missing
        // = the import's file is at its place; old/<rel> there = the replaced file waits to go back. Returns the
        // files that could not be put back (staging must then stay).
        size_t undo(const fs::path &staging, const fs::path &replacements, const std::vector<std::string> &rels)
        {
            size_t failed = 0;
            for (auto it = rels.rbegin(); it != rels.rend(); ++it)
            {
                const fs::path fresh = stagedPath(staging / "new", *it), aside = stagedPath(staging / "old", *it);
                const fs::path dest = below(replacements, *it);
                std::error_code ec;
                const bool placed = fs::symlink_status(fresh, ec).type() == fs::file_type::not_found;
                const bool movedAside = fs::symlink_status(aside, ec).type() != fs::file_type::not_found;
                SystemError code{};
                if (placed && fs::symlink_status(dest, ec).type() == fs::file_type::regular && !moveNoReplace(dest, fresh, code))
                {
                    ++failed; // the import's file stays; the old one (if any) waits in old/
                    continue;
                }
                if (movedAside && !moveNoReplace(aside, dest, code))
                    ++failed;
            }
            return failed;
        }

        bool readJournal(const fs::path &path, std::vector<std::string> &rels)
        {
            File file = openRead(path, true);
            if (!file)
                return false;
            std::string text;
            char buffer[65536];
            for (size_t n; (n = std::fread(buffer, 1, sizeof buffer, file.get())) != 0;)
            {
                text.append(buffer, n);
                if (text.size() > (64ull << 20))
                    return false;
            }
            size_t start = 0, line = 0;
            while (start < text.size())
            {
                const size_t end = text.find('\n', start);
                if (end == std::string::npos)
                    return false; // cut short: never trusted
                const std::string item = text.substr(start, end - start);
                if (line++ == 0)
                {
                    if (item != kJournalHead)
                        return false;
                }
                else
                    rels.push_back(item);
                start = end + 1;
            }
            return line > 0;
        }

        // A rel (from the journal or old/) that may be used below replacements: clean, and no link or file on the way.
        bool safeRel(const fs::path &replacements, const std::string &rel, bool &exists)
        {
            std::vector<std::string> parts;
            std::string message;
            exists = false;
            return cleanRelative(rel, parts) && joined(parts, 0) == rel && checkParents(replacements, rel, exists, message);
        }

        struct Aside
        {
            fs::path file;     // in old/
            fs::path relative; // below old/, as found (never through a link)
            std::string rel;   // the same, '/'-separated UTF-8
        };

        // The files left in old/ after any undo: each goes back when its place in replacements is empty, so a replaced
        // texture is never deleted while nothing stands in its place. failed = could not go back (or an unsafe name);
        // taken = a file is in its place already. False when old/ could not be read in full (a folder error, or more
        // than kMaxWalk entries): the files never reached are in neither list, so the caller must keep .import-tmp.
        bool putBackMissing(const fs::path &staging, const fs::path &replacements, std::vector<Aside> &failed,
                            std::vector<Aside> &taken)
        {
            const fs::path old = staging / "old";
            std::vector<Aside> found;
            std::error_code ec;
            bool complete = true;
            const fs::file_type oldType = fs::symlink_status(old, ec).type();
            if (ec && oldType != fs::file_type::not_found)
                complete = false; // old/ cannot even be looked at
            ec.clear();
            if (oldType == fs::file_type::directory)
            {
                size_t cap = kMaxWalk;
                long failAt = -1;
#ifdef TOA_TEXPACK_TESTING
                // TOA_TEXPACK_WALK_CAP = entries looked at before the cap; TOA_TEXPACK_WALK_FAIL = the entry number
                // whose step to the next one fails (the unit test's stand-ins for a huge or unreadable old/)
                if (const char *value = std::getenv("TOA_TEXPACK_WALK_CAP"); value && *value)
                    cap = static_cast<size_t>(std::strtoull(value, nullptr, 10));
                if (const char *value = std::getenv("TOA_TEXPACK_WALK_FAIL"); value && *value)
                    failAt = std::strtol(value, nullptr, 10);
#endif
                fs::recursive_directory_iterator it(old, fs::directory_options::none, ec), end;
                size_t seen = 0;
                for (; !ec && it != end && seen < cap; it.increment(ec), ++seen)
                {
                    if (static_cast<long>(seen) == failAt)
                    {
                        ec = std::make_error_code(std::errc::io_error);
                        break;
                    }
                    std::error_code fileError;
                    if (it->symlink_status(fileError).type() == fs::file_type::directory)
                        continue;
                    Aside aside;
                    aside.file = it->path();
                    aside.relative = it->path().lexically_relative(old);
                    aside.rel = utf8(aside.relative);
                    std::replace(aside.rel.begin(), aside.rel.end(), '\\', '/');
                    found.push_back(std::move(aside));
                }
                if (ec || (seen >= cap && it != end))
                    complete = false;
                ec.clear();
            }
            if (!complete)
                return false; // nothing moved: old/ stays as it is
            for (Aside &aside : found)
            {
                bool exists = false;
                std::vector<fs::path> made;
                std::string message;
                SystemError code{};
                if (fs::symlink_status(aside.file, ec).type() != fs::file_type::regular ||
                    !safeRel(replacements, aside.rel, exists))
                    failed.push_back(std::move(aside));
                else if (exists)
                    taken.push_back(std::move(aside));
                else if (!makeFolders(replacements, aside.rel, made, message) ||
                         !moveNoReplace(aside.file, below(replacements, aside.rel), code))
                    failed.push_back(std::move(aside));
            }
            return complete;
        }

        std::mutex g_countLock;
        std::map<fs::path, std::pair<std::chrono::steady_clock::time_point, Count>> g_counts;
    }

    bool cleanRelative(std::string_view raw, std::vector<std::string> &parts)
    {
        parts.clear();
        if (raw.empty() || raw.front() == '/' || raw.front() == '\\')
            return false;
        size_t start = 0;
        while (start <= raw.size())
        {
            size_t end = raw.find_first_of("/\\", start);
            if (end == std::string_view::npos)
                end = raw.size();
            const std::string_view part = raw.substr(start, end - start);
            if (!validFileName(part)) // also "", ".", "..", "C:", control characters, device names
                return false;
            parts.emplace_back(part);
            start = end + 1;
        }
        return !parts.empty();
    }

    bool scan(const fs::path &source, bool zip, const fs::path &texRoot, Plan &plan, std::string &error)
    {
        plan = Plan();
        plan.zip = zip;
        plan.source = source;
        plan.name = utf8(source.filename());
        return zip ? scanZip(plan, texRoot, error) : scanFolder(plan, texRoot, error);
    }

    bool run(const Plan &plan, const fs::path &texRoot, Result &result, std::string &error, Progress *progress)
    {
        result = Result();
#ifdef TOA_TEXPACK_TESTING
        g_testRenames = 0;
#endif
        std::error_code ec;
        const fs::path staging = texRoot / ".import-tmp", fresh = staging / "new", old = staging / "old";
        const fs::path replacements = texRoot / "replacements";
        if (progress)
        {
            progress->files = 0;
            progress->bytes = 0;
            progress->filesTotal = plan.entries.size();
            progress->bytesTotal = plan.bytes;
        }
        if (fs::symlink_status(staging / "journal", ec).type() != fs::file_type::not_found)
        {
            error = "An earlier import was interrupted; its old textures are in textures/SLUS-21386/.import-tmp/old. "
                    "Restart the launcher to put them back, or use Discard the interrupted import. Nothing was changed.";
            return false;
        }
        fs::remove_all(staging, ec);
        ec.clear();
        fs::create_directories(fresh, ec);
        if (!ec)
            fs::create_directories(old, ec);
        if (!ec)
            fs::create_directories(replacements, ec);
        if (ec)
        {
            error = "The textures folder cannot be written (" + ec.message() + "). Nothing was changed.";
            return false;
        }
        auto fail = [&](std::string message) {
            std::error_code ignore;
            fs::remove_all(staging, ignore);
            error = std::move(message);
            return false;
        };
        const fs::space_info space = fs::space(staging, ec);
        if (!ec && space.available < plan.bytes + kSpareBytes)
            return fail("Not enough free disk space: the pack needs " + std::to_string((plan.bytes + kSpareBytes) >> 20) +
                        " MB, the disk has " + std::to_string(space.available >> 20) + " MB free.");

        // replacements on another disk (a linked folder) cannot take a rename: refuse before copying anything.
        {
            const fs::path probe = staging / "probe", inPlace = replacements / ".toa-import-probe";
            if (!openWrite(probe))
                return fail("The textures folder cannot be written. Nothing was changed.");
            if (fs::symlink_status(inPlace, ec).type() == fs::file_type::regular)
                fs::remove(inPlace, ec);
            SystemError code{};
            if (!moveNoReplace(probe, inPlace, code, false))
                return fail(otherDisk(code)
                                ? "The replacements folder is on another disk than textures/SLUS-21386 (a linked folder), "
                                  "where the import cannot keep your old textures safe. Link the whole SLUS-21386 folder "
                                  "instead. Nothing was changed."
                                : "The texture pack folder cannot be written (" + systemMessage(code) + "). Nothing was changed.");
            if (!moveNoReplace(inPlace, probe, code, false))
                fs::remove(inPlace, ec);
        }

        File zip;
        uint64_t zipSize = 0;
        if (plan.zip)
        {
            zipSize = fs::file_size(plan.source, ec);
            zip = openRead(plan.source, false);
            if (ec || !zip)
                return fail("The zip file cannot be opened. Nothing was changed.");
        }
        for (const Entry &entry : plan.entries)
        {
            if (progress && progress->cancel)
                return fail(kCancelled);
            const fs::path target = stagedPath(fresh, entry.rel);
            std::string message;
            if (!makeStagingFolders(fresh, target.parent_path(), entry.rel, message))
                return fail(message);
            if (!(plan.zip ? stageZipEntry(zip.get(), zipSize, entry, target, message, progress)
                           : stageFile(entry, target, message, progress)))
                return fail(message);
            if (progress)
                ++progress->files;
        }
        zip.reset();
        if (progress && progress->cancel)
            return fail(kCancelled);
        if (progress)
            progress->placing = true;

        // The journal (every rel) is on the disk before the first rename, so recover() can undo after a crash.
        std::vector<std::string> rels;
        rels.reserve(plan.entries.size());
        {
            std::string text = std::string(kJournalHead) + "\n";
            for (const Entry &entry : plan.entries)
            {
                rels.push_back(entry.rel);
                text += entry.rel + "\n";
            }
            File journal = openWrite(staging / "journal.part");
            bool ok = journal && std::fwrite(text.data(), 1, text.size(), journal.get()) == text.size() &&
                      syncFile(journal.get());
            journal.reset();
            SystemError code{};
            ok = ok && moveNoReplace(staging / "journal.part", staging / "journal", code, false);
            if (ok)
                syncFolder(staging); // the journal's name too, before the first rename relies on it
            if (!ok)
                return fail("The textures folder cannot be written (import journal). Nothing was changed.");
        }

        std::vector<fs::path> made;
        auto rollback = [&](const std::string &why) {
            const size_t left = undo(staging, replacements, rels);
            std::error_code ignore;
            for (auto it = made.rbegin(); it != made.rend(); ++it)
                fs::remove(*it, ignore); // empty folders only
            result = Result();
            if (left == 0)
            {
                fs::remove_all(staging, ignore);
                error = why + " Nothing was changed.";
            }
            else
                error = why + " " + files(left) + " could not be put back yet; your old textures are kept in textures/SLUS-21386/.import-tmp/old "
                        "and the launcher puts them back when it starts next time (or use Discard the interrupted import).";
            return false;
        };
        // Phase 1: every file the pack replaces moves aside to old/<rel>.
        for (const Entry &entry : plan.entries)
        {
            bool exists = false;
            std::string message;
            if (!checkParents(replacements, entry.rel, exists, message))
                return rollback(message);
            if (!exists)
                continue;
            const fs::path aside = stagedPath(old, entry.rel);
            fs::create_directories(aside.parent_path(), ec);
            SystemError code{};
            if (ec)
                return rollback(shown(entry.rel) + " could not be moved aside (" + ec.message() + ").");
            if (!moveNoReplace(below(replacements, entry.rel), aside, code))
                return rollback(shown(entry.rel) + " could not be moved aside (" + systemMessage(code) +
                                "; is the game or another program using it?).");
            ++result.replaced;
        }
        // Phase 2: the new files move in.
        for (const Entry &entry : plan.entries)
        {
            std::string message;
            if (!makeFolders(replacements, entry.rel, made, message))
                return rollback(message);
            SystemError code{};
            if (!moveNoReplace(stagedPath(fresh, entry.rel), below(replacements, entry.rel), code))
                return rollback(shown(entry.rel) + " could not be moved into place (" + systemMessage(code) + ").");
            ++result.copied;
        }
        // Done: without the journal there is nothing to undo; "done" covers a journal that cannot be deleted.
        if (!fs::remove(staging / "journal", ec) || ec)
            openWrite(staging / "done");
        fs::remove_all(staging, ec);
        return true;
    }

    bool recover(const fs::path &texRoot, std::string &note)
    {
        note.clear();
        const fs::path staging = texRoot / ".import-tmp", replacements = texRoot / "replacements";
        std::error_code ec;
        const fs::file_type type = fs::symlink_status(staging, ec).type();
        if (type == fs::file_type::not_found)
            return true;
        if (type != fs::file_type::directory)
        {
            fs::remove(staging, ec); // a link or file in its place: removed, never followed
            note = "texture import: removed a stray .import-tmp";
            return !ec;
        }
#ifdef TOA_TEXPACK_TESTING
        g_testRenames = 0;
#endif
        const bool done = fs::symlink_status(staging / "done", ec).type() != fs::file_type::not_found;
        const bool hasJournal = fs::symlink_status(staging / "journal", ec).type() != fs::file_type::not_found;
        size_t undone = 0;
        if (!done && hasJournal)
        {
            std::vector<std::string> rels;
            if (!readJournal(staging / "journal", rels))
            {
                note = "texture import: the journal in .import-tmp is damaged; the folder is kept (Discard the "
                       "interrupted import on the Settings page puts back what it can)";
                return false;
            }
            std::vector<std::string> safe;
            size_t refused = 0;
            for (const std::string &rel : rels)
            {
                bool exists = false;
                if (safeRel(replacements, rel, exists))
                    safe.push_back(rel);
                else
                    ++refused;
            }
            const size_t failed = undo(staging, replacements, safe) + refused;
            if (failed)
            {
                note = "texture import: " + files(failed) + " of an interrupted import could not be put back; "
                       ".import-tmp is kept";
                return false;
            }
            undone = rels.size();
        }
        // Whatever the journal said: an old file whose place is empty goes back before anything is deleted.
        std::vector<Aside> failed, taken;
        if (!putBackMissing(staging, replacements, failed, taken))
        {
            note = "texture import: textures/SLUS-21386/.import-tmp/old could not be read in full; nothing was deleted";
            return false;
        }
        if (!failed.empty())
        {
            note = "texture import: " + files(failed.size()) + " in .import-tmp/old could not be put back; .import-tmp is kept";
            return false;
        }
        if (undone)
            note = "texture import: undid an interrupted import (" + files(undone) + "), the old textures are back";
        else
            note = "texture import: removed the temporary files of an unfinished import";
        fs::remove_all(staging, ec);
        return !ec;
    }

    bool interrupted(const fs::path &texRoot)
    {
        std::error_code ec;
        return fs::symlink_status(texRoot / ".import-tmp", ec).type() != fs::file_type::not_found;
    }

    bool discard(const fs::path &texRoot, std::string &message)
    {
        message.clear();
        const fs::path staging = texRoot / ".import-tmp", replacements = texRoot / "replacements";
        std::error_code ec;
        const fs::file_type type = fs::symlink_status(staging, ec).type();
        if (type == fs::file_type::not_found)
        {
            message = "There is no interrupted import.";
            return true;
        }
        if (type != fs::file_type::directory)
        {
            fs::remove(staging, ec);
            message = ec ? "textures/SLUS-21386/.import-tmp cannot be deleted (" + ec.message() + ")."
                         : "Discarded the interrupted import.";
            return !ec;
        }
#ifdef TOA_TEXPACK_TESTING
        g_testRenames = 0;
#endif
        const bool done = fs::symlink_status(staging / "done", ec).type() != fs::file_type::not_found;
        // 1. A readable journal undoes what it can (the import's files out, the old ones back).
        std::vector<std::string> rels;
        if (!done && readJournal(staging / "journal", rels))
        {
            std::vector<std::string> safe;
            for (const std::string &rel : rels)
            {
                bool exists = false;
                if (safeRel(replacements, rel, exists))
                    safe.push_back(rel);
            }
            undo(staging, replacements, safe);
        }
        // 2. Old files whose place is empty go back.
        std::vector<Aside> failed, taken;
        if (!putBackMissing(staging, replacements, failed, taken))
        {
            message = "textures/SLUS-21386/.import-tmp/old could not be read in full; nothing was deleted.";
            return false;
        }
        // 3. The rest is kept beside replacements (never loaded from there), unless the import had finished: then a
        // taken place holds the pack's file and the old one was meant to go.
        std::vector<Aside> keep = std::move(failed);
        if (!done)
            keep.insert(keep.end(), std::make_move_iterator(taken.begin()), std::make_move_iterator(taken.end()));
        std::string kept;
        if (!keep.empty())
        {
            fs::path folder;
            for (int n = 1; n <= 100 && folder.empty(); ++n)
            {
                const fs::path at = texRoot / (n == 1 ? std::string("import-leftovers") : "import-leftovers-" + std::to_string(n));
                if (fs::create_directory(at, ec) && !ec) // a new folder of ours: nothing planted in it
                    folder = at;
                ec.clear();
            }
            size_t left = keep.size();
            if (!folder.empty())
                for (const Aside &aside : keep)
                {
                    const fs::path to = folder / aside.relative;
                    fs::create_directories(to.parent_path(), ec);
                    SystemError code{};
                    if (!ec && moveNoReplace(aside.file, to, code))
                        --left;
                    ec.clear();
                }
            if (left)
            {
                message = files(left) + " could not be moved out of textures/SLUS-21386/.import-tmp/old, so the folder is "
                          "kept: your old textures are there. Close programs that may use them and try again.";
                return false;
            }
            const size_t n = keep.size();
            kept = " " + std::to_string(n) + (n == 1 ? " old texture" : " old textures") + " could not go back to "
                   "replacements (another file is in the way); see textures/SLUS-21386/" + utf8(folder.filename()) + ".";
        }
        fs::remove_all(staging, ec);
        if (ec)
        {
            message = "textures/SLUS-21386/.import-tmp cannot be deleted (" + ec.message() + "); nothing in it is needed now.";
            return false;
        }
        message = "Discarded the interrupted import." + kept;
        return true;
    }

    Count countFiles(const fs::path &folder, bool fresh)
    {
        constexpr uint64_t kScanCap = 200000; // entries looked at: a huge folder still answers
        constexpr auto kKeep = std::chrono::seconds(30);
        const auto now = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> lock(g_countLock);
            const auto found = g_counts.find(folder);
            if (!fresh && found != g_counts.end() && now - found->second.first < kKeep)
                return found->second.second;
        }
        Count count;
        uint64_t seen = 0;
        std::error_code ec;
        fs::recursive_directory_iterator it(folder, fs::directory_options::skip_permission_denied, ec), end;
        for (; !ec && it != end && seen < kScanCap; it.increment(ec), ++seen)
        {
            std::error_code fileError;
            if (it->is_regular_file(fileError) && isTexture(utf8(it->path().filename())))
                ++count.files;
        }
        count.capped = seen >= kScanCap;
        std::lock_guard<std::mutex> lock(g_countLock);
        if (g_counts.size() > 8)
            g_counts.clear();
        g_counts[folder] = {now, count};
        return count;
    }

    void forgetCount()
    {
        std::lock_guard<std::mutex> lock(g_countLock);
        g_counts.clear();
    }
}
