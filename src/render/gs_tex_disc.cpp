#include "gs_tex_disc.h"
#include "gs_memory.h"

#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <new>
#include <unordered_set>
#include <utility>

namespace toa::render
{
    namespace
    {
        // A path as UTF-8 text (gs_tex_disc.h); path::string() is the ANSI code page on Windows and throws outside it.
        std::string utf8Text(const std::filesystem::path &path)
        {
            const std::u8string text = path.u8string();
            return std::string(text.begin(), text.end());
        }

        constexpr uint64_t kSector = 2048u;
        constexpr uint64_t kCvmImage = 0x1800u;        // the ISO9660 image inside a CVM (after its CVMH and ZONE headers)
        constexpr uint64_t kMaxDiscFile = 256ull << 20;    // larger files are left out (the disc's largest is 84 MB)
        constexpr uint64_t kMaxDirectory = 16ull << 20; // one directory's records
        constexpr uint32_t kMaxUnpacked = 96u << 20;   // the largest size an LZSS header may give
        constexpr int kMaxDepth = 4;                   // nesting of packed blobs and archives below a file
        constexpr int kMaxDirDepth = 32;
        constexpr uint32_t kRwClutBlock = 0x3000u;     // where a RenderWare raster's CLUT goes when its data names no place
        constexpr uint32_t kTim2ClutBlock = 0x3000u;   // where a TIM2 picture's CLUT goes (its texels start at block 0)

        uint16_t le16(const uint8_t *p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
        uint32_t le32(const uint8_t *p)
        {
            return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
                   (static_cast<uint32_t>(p[3]) << 24);
        }
        uint64_t le64(const uint8_t *p) { return static_cast<uint64_t>(le32(p)) | (static_cast<uint64_t>(le32(p + 4)) << 32); }

        // A view of disc data; slice() cuts a range to the data (an empty view past its end).
        struct Bytes
        {
            const uint8_t *p = nullptr;
            size_t n = 0;

            Bytes slice(uint64_t at, uint64_t len) const
            {
                if (at >= n)
                    return {p, 0};
                return {p + at, static_cast<size_t>(std::min<uint64_t>(len, n - at))};
            }
        };

        // ---- The game's LZSS ----

        // The 4 KB window both decoders start from: 256 runs of (i, 0) x 4, then 256 runs of i, 255, i, 255, i, 255, i,
        // the rest zero.
        const std::array<uint8_t, 4096> &lzWindow()
        {
            static const std::array<uint8_t, 4096> window = []
            {
                std::array<uint8_t, 4096> w{};
                size_t p = 0;
                for (uint32_t i = 0; i < 256u; ++i, p += 8)
                    for (uint32_t k = 0; k < 8u; ++k)
                        w[p + k] = (k & 1u) ? 0u : static_cast<uint8_t>(i);
                for (uint32_t i = 0; i < 256u; ++i, p += 7)
                    for (uint32_t k = 0; k < 7u; ++k)
                        w[p + k] = (k & 1u) ? 0xFFu : static_cast<uint8_t>(i);
                return w;
            }();
            return window;
        }

        // sub_00335560 (type 1, window position 0xFEE) / sub_003351E0 (type 3, 0xFEF, plus runs): a flag byte, LSB first
        // (1 = literal); a pair b0 b1 copies (b1 & 15) + 3 bytes of the window from b0 | (b1 & 0xF0) << 4. Type 3 with
        // b1 & 15 = 15 is a run: v = b0 | (b1 & 0xF0) << 4; v < 0x100: v + 19 times the next byte, else (v >> 8) + 3
        // times v & 0xFF. The 8 items of a flag byte are decoded whole (the output may run past `size`): true when it
        // ends at exactly `size` bytes.
        bool lzss(Bytes src, size_t start, size_t end, uint32_t size, uint8_t kind, std::vector<uint8_t> &out)
        {
            std::array<uint8_t, 4096> win = lzWindow();
            uint32_t wp = kind == 1u ? 4078u : 4079u;
            out.clear();
            out.reserve(size);
            const auto put = [&](uint8_t c)
            {
                out.push_back(c);
                win[wp] = c;
                wp = (wp + 1u) & 4095u;
            };
            size_t i = start;
            while (i < end && out.size() < size)
            {
                if (i >= src.n) // the header's length reaches past the data
                    return false;
                uint32_t flags = src.p[i++];
                for (int item = 0; item < 8; ++item, flags >>= 1)
                {
                    if (i >= end)
                        break;
                    if (flags & 1u)
                    {
                        if (i >= src.n)
                            return false;
                        put(src.p[i++]);
                        continue;
                    }
                    if (i + 1u >= end)
                    {
                        i = end;
                        break;
                    }
                    if (i + 1u >= src.n)
                        return false;
                    const uint32_t b0 = src.p[i], b1 = src.p[i + 1u];
                    i += 2;
                    const uint32_t off = b0 | ((b1 & 0xF0u) << 4);
                    if (kind == 3u && (b1 & 15u) == 15u)
                    {
                        uint8_t c = 0;
                        uint32_t n;
                        if (off < 0x100u)
                        {
                            if (i < end)
                            {
                                if (i >= src.n)
                                    return false;
                                c = src.p[i];
                            }
                            n = off + 19u;
                            ++i;
                        }
                        else
                        {
                            c = static_cast<uint8_t>(off & 0xFFu);
                            n = (off >> 8) + 3u;
                        }
                        for (uint32_t k = 0; k < n; ++k)
                            put(c);
                        continue;
                    }
                    for (uint32_t k = 0; k < (b1 & 15u) + 3u; ++k)
                        put(win[(off + k) & 4095u]);
                }
            }
            return out.size() == size;
        }

        // A packed blob's header at `at`: u8 type (1 or 3), u32 packed size, u32 unpacked size, with the sizes in the
        // ranges the game's files use.
        bool packedAt(Bytes b, size_t at, uint32_t &comp, uint32_t &size)
        {
            if (b.n < 9u || at > b.n - 9u)
                return false;
            const uint8_t kind = b.p[at];
            if (kind != 1u && kind != 3u)
                return false;
            comp = le32(b.p + at + 1);
            size = le32(b.p + at + 5);
            return comp >= 16u && comp <= b.n - at && size >= comp / 2u && static_cast<uint64_t>(size) <= 64ull * comp &&
                   size <= kMaxUnpacked;
        }

        bool unpackAt(Bytes b, size_t at, std::vector<uint8_t> &out)
        {
            uint32_t comp = 0, size = 0;
            if (!packedAt(b, at, comp, size))
                return false;
            return lzss(b, at + 9u, at + 9u + comp, size, b.p[at], out);
        }

        // ---- Archives ----

        // The entries (offset, size) of an AFS archive, or of an FPS2 / FPS3 container (entries whose data lies inside).
        bool archiveEntries(Bytes b, std::vector<std::pair<uint32_t, uint32_t>> &out)
        {
            out.clear();
            if (b.n < 8u)
                return false;
            if (std::memcmp(b.p, "AFS\0", 4) == 0)
            {
                const uint32_t n = le32(b.p + 4);
                if (n > 100000u)
                    return false;
                for (uint64_t i = 0; i < n && 16u + 8u * i <= b.n; ++i)
                    out.emplace_back(le32(b.p + 8u + 8u * i), le32(b.p + 12u + 8u * i));
                return true;
            }
            if (std::memcmp(b.p, "FPS3", 4) == 0 || std::memcmp(b.p, "FPS2", 4) == 0)
            {
                if (b.n < 18u)
                    return false;
                const uint32_t n = le32(b.p + 4), headerSize = le32(b.p + 8);
                const uint32_t entrySize = le16(b.p + 16);
                if (n > 100000u || entrySize < 8u || entrySize > 64u)
                    return false;
                for (uint64_t i = 0; i < n; ++i)
                {
                    const uint64_t o = headerSize + i * entrySize;
                    if (o + 8u > b.n)
                        break;
                    const uint32_t off = le32(b.p + o), size = le32(b.p + o + 4);
                    if (off != 0xFFFFFFFFu && size != 0u && static_cast<uint64_t>(off) + size <= b.n)
                        out.emplace_back(off, size);
                }
                return true;
            }
            return false;
        }

        // ---- GIF uploads ----

        // One IMAGE packet with the BITBLTBUF / TRXPOS / TRXREG the A+D packets before it set.
        struct GifUpload
        {
            uint32_t dbp = 0, dbw = 1, dpsm = 0, x = 0, y = 0, w = 0, h = 0;
            bool place = false; // a BITBLTBUF came: dbp, dbw and dpsm are the data's own
            Bytes data;
            bool fresh = true; // A+D data came since the IMAGE before: a new transfer (else it goes on with the open one)
        };

        // GIF PACKED tags (every register taken as A+D: BITBLTBUF 0x50, TRXPOS 0x51, TRXREG 0x52) and IMAGE tags.
        void gifUploads(Bytes blob, std::vector<GifUpload> &out)
        {
            GifUpload state;
            size_t p = 0;
            while (p + 16u <= blob.n)
            {
                const uint64_t lo = le64(blob.p + p), hi = le64(blob.p + p + 8);
                const uint64_t nloop = lo & 0x7FFFu, flg = (lo >> 58) & 3u, nreg = (lo >> 60) & 15u;
                p += 16;
                if (lo == 0u && hi == 0u)
                    continue;
                if (flg == 0u)
                {
                    const uint64_t count = nloop * (nreg != 0u ? nreg : 16u);
                    for (uint64_t k = 0; k < count && p + 16u * k + 16u <= blob.n; ++k)
                    {
                        const uint64_t v = le64(blob.p + p + 16u * k);
                        switch (blob.p[p + 16u * k + 8u])
                        {
                        case 0x50u:
                            state.dbp = static_cast<uint32_t>((v >> 32) & 0x3FFFu);
                            state.dbw = static_cast<uint32_t>((v >> 48) & 0x3Fu);
                            state.dpsm = static_cast<uint32_t>((v >> 56) & 0x3Fu);
                            state.place = true;
                            break;
                        case 0x51u:
                            state.x = static_cast<uint32_t>((v >> 32) & 0x7FFu);
                            state.y = static_cast<uint32_t>((v >> 48) & 0x7FFu);
                            break;
                        case 0x52u:
                            state.w = static_cast<uint32_t>(v & 0xFFFu);
                            state.h = static_cast<uint32_t>((v >> 32) & 0xFFFu);
                            break;
                        default:
                            break;
                        }
                    }
                    p += 16u * count;
                    state.fresh = true;
                }
                else if (flg == 2u)
                {
                    GifUpload upload = state;
                    upload.data = blob.slice(p, nloop * 16u);
                    out.push_back(upload);
                    state.fresh = false;
                    p += nloop * 16u;
                }
                else
                    break;
            }
        }

        // A RenderWare raster on the disc has no BITBLTBUF: the game writes it when it loads the texture. The format follows from the
        // bytes a pixel (T8 texels go up as CT32 of half the size each way, T4 texels as CT16), the width from the texture's TBW.
        // Without this only textures of one page's width in the upload's format came out right (disc-place-1223).
        void placeUploads(std::vector<GifUpload> &list, uint32_t psm, uint32_t tbw)
        {
            for (size_t i = 0; i < list.size(); ++i)
            {
                GifUpload &u = list[i];
                if (!u.fresh || u.place || u.w == 0u || u.h == 0u)
                    continue;
                uint64_t bytes = u.data.n; // with the IMAGE packets that go on with it
                for (size_t k = i + 1u; k < list.size() && !list[k].fresh; ++k)
                    bytes += list[k].data.n;
                const uint64_t bits = bytes * 8u / (static_cast<uint64_t>(u.w) * u.h);
                u.dpsm = bits >= 32u ? GS_PSM_CT32 : bits >= 16u ? GS_PSM_CT16 : bits >= 8u ? GS_PSM_T8 : GS_PSM_T4;
                const bool swizzled = (psm == GS_PSM_T8 || psm == GS_PSM_T4) && u.dpsm != psm;
                u.dbw = std::max(1u, swizzled ? tbw / 2u : tbw);
            }
        }

        bool uploadFormat(uint32_t psm)
        {
            return psm == GS_PSM_CT32 || psm == GS_PSM_CT24 || psm == GS_PSM_CT16 || psm == GS_PSM_CT16S || psm == GS_PSM_T8 ||
                   psm == GS_PSM_T4;
        }

        GSTransferCommand hostToLocal(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
        {
            GSTransferCommand c;
            c.bitbltbuf.dbp = dbp;
            c.bitbltbuf.dbw = static_cast<uint8_t>(dbw);
            c.bitbltbuf.dpsm = static_cast<uint8_t>(dpsm);
            c.trxpos.dsax = static_cast<uint16_t>(x);
            c.trxpos.dsay = static_cast<uint16_t>(y);
            c.trxreg.rrw = static_cast<uint16_t>(w);
            c.trxreg.rrh = static_cast<uint16_t>(h);
            c.direction = 0u;
            return c;
        }

        uint32_t bitLength(uint32_t v)
        {
            uint32_t n = 0;
            for (; v != 0u; v >>= 1)
                ++n;
            return n;
        }

        // CSM1 order of a 256-entry CLUT: bits 3 and 4 of the index swapped.
        uint32_t csm1Index(uint32_t i) { return (i & 0xE7u) | ((i & 8u) << 1) | ((i & 16u) >> 1); }

        // ---- Disc reading ----

        class Reader
        {
        public:
            bool open(const std::filesystem::path &path, std::string &error)
            {
                m_name = utf8Text(path);
                m_in.open(path, std::ios::binary);
                std::error_code ec;
                const uintmax_t size = std::filesystem::file_size(path, ec);
                if (!m_in || ec)
                {
                    error = "cannot open " + m_name;
                    return false;
                }
                m_size = size;
                return true;
            }
            uint64_t size() const { return m_size; }
            // `bytes` at `offset` (inside the file) into `out`.
            bool read(uint64_t offset, size_t bytes, std::vector<uint8_t> &out, std::string &error)
            {
                out.resize(bytes);
                if (bytes == 0u)
                    return true;
                m_in.clear();
                m_in.seekg(static_cast<std::streamoff>(offset));
                m_in.read(reinterpret_cast<char *>(out.data()), static_cast<std::streamsize>(bytes));
                if (!m_in || static_cast<size_t>(m_in.gcount()) != bytes)
                {
                    error = "read failed in " + m_name;
                    return false;
                }
                return true;
            }

        private:
            std::ifstream m_in;
            uint64_t m_size = 0;
            std::string m_name;
        };

        // A byte range of the source file (a CVM).
        struct Extent
        {
            uint64_t begin = 0, end = 0;
        };

        bool sameName(const std::string &a, const std::string &b)
        {
            if (a.size() != b.size())
                return false;
            for (size_t i = 0; i < a.size(); ++i)
                if (std::toupper(static_cast<unsigned char>(a[i])) != std::toupper(static_cast<unsigned char>(b[i])))
                    return false;
            return true;
        }

        // An ISO9660 name as text: bytes above 0x7F as U+FFFD, the ";1" version cut.
        std::string isoName(const uint8_t *p, size_t n)
        {
            std::string s;
            for (size_t i = 0; i < n; ++i)
            {
                if (p[i] == ';')
                    break;
                if (p[i] < 0x80u)
                    s += static_cast<char>(p[i]);
                else
                    s += "\xEF\xBF\xBD";
            }
            return s;
        }

        struct DirEntry
        {
            uint32_t lba = 0, size = 0;
            bool directory = false;
            std::string name;
        };

        // The records of one directory's data (zero length: on to the next sector; "\0" and "\1" left out).
        void dirRecords(const std::vector<uint8_t> &data, std::vector<DirEntry> &out)
        {
            out.clear();
            size_t i = 0;
            while (i < data.size())
            {
                const uint32_t len = data[i];
                if (len == 0u)
                {
                    i = (i / kSector + 1u) * kSector;
                    continue;
                }
                const size_t recLen = std::min<size_t>(len, data.size() - i);
                const uint8_t *rec = data.data() + i;
                i += len;
                if (recLen < 34u)
                    break;
                const size_t nameLen = std::min<size_t>(rec[32], recLen - 33u);
                if (nameLen == 1u && (rec[33] == 0u || rec[33] == 1u))
                    continue;
                DirEntry e;
                e.lba = le32(rec + 2);
                e.size = le32(rec + 10);
                e.directory = (rec[25] & 2u) != 0u;
                e.name = isoName(rec + 33, nameLen);
                out.push_back(std::move(e));
            }
        }

        // The data of the directory at `lba` of the ISO9660 image at `image`, cut to `limit`.
        bool readDirectory(Reader &in, uint64_t image, Extent limit, uint32_t lba, uint32_t size, std::vector<uint8_t> &out,
                           bool &cut, std::string &error)
        {
            const uint64_t at = image + static_cast<uint64_t>(lba) * kSector;
            uint64_t bytes = std::min<uint64_t>(size, kMaxDirectory);
            cut = bytes != size;
            if (at >= limit.end)
            {
                out.clear();
                cut = true;
                return true;
            }
            if (bytes > limit.end - at)
            {
                bytes = limit.end - at;
                cut = true;
            }
            return in.read(at, static_cast<size_t>(bytes), out, error);
        }

        // The root directory record of the ISO9660 image at `image` (primary volume descriptor at sector 16).
        bool isoRoot(Reader &in, uint64_t image, Extent limit, uint32_t &lba, uint32_t &size, std::string &error)
        {
            const uint64_t at = image + 16u * kSector;
            std::vector<uint8_t> pvd;
            if (at + kSector > limit.end)
            {
                error = "no ISO9660 image";
                return false;
            }
            if (!in.read(at, kSector, pvd, error))
                return false;
            if (std::memcmp(pvd.data() + 1, "CD001", 5) != 0)
            {
                error = "no ISO9660 image";
                return false;
            }
            lba = le32(pvd.data() + 156 + 2);
            size = le32(pvd.data() + 156 + 10);
            return true;
        }

        struct CvmFile
        {
            uint64_t offset = 0, size = 0;
            std::string path;
        };

        // ---- The walk ----

        class Walker
        {
        public:
            Walker(const std::function<bool(DiscTexture &&)> &each, DiscTexStats &stats) : m_each(each), m_stats(stats)
            {
                m_gs = std::make_unique<GSMemory>();
            }

            bool stopped() const { return m_stop; }

            bool cvm(Reader &in, const std::string &name, Extent extent, std::string &error)
            {
                const size_t slash = name.find('/');
                m_cvm = name.substr(0, slash);
                const std::string only = slash == std::string::npos ? std::string() : name.substr(slash + 1u);
                const uint64_t image = extent.begin + kCvmImage;
                uint32_t rootLba = 0, rootSize = 0;
                if (!isoRoot(in, image, extent, rootLba, rootSize, error))
                {
                    error = name + ": " + error;
                    return false;
                }
                std::vector<CvmFile> files;
                std::unordered_set<uint32_t> seen;
                if (!walkDirectory(in, image, extent, rootLba, rootSize, "", 0, seen, files, error))
                    return false;
                std::vector<uint8_t> data;
                for (const CvmFile &file : files)
                {
                    if (m_stop)
                        return true;
                    if (skippedKind(file.path) || (!only.empty() && !sameName(file.path.substr(file.path.rfind('/') + 1u), only)))
                        continue;
                    uint64_t bytes = file.size;
                    const uint64_t at = image + file.offset;
                    if (bytes > kMaxDiscFile)
                    {
                        ++m_stats.corrupt;
                        continue;
                    }
                    if (at >= extent.end)
                        bytes = 0;
                    else if (bytes > extent.end - at)
                        bytes = extent.end - at;
                    if (bytes != file.size)
                        ++m_stats.corrupt;
                    if (!in.read(at, static_cast<size_t>(bytes), data, error))
                        return false;
                    blob(file.path, Bytes{data.data(), data.size()}, 0);
                    ++m_stats.files;
                }
                return true;
            }

        private:
            const std::function<bool(DiscTexture &&)> &m_each;
            DiscTexStats &m_stats;
            std::unique_ptr<GSMemory> m_gs;
            uint64_t m_gsMark = 0;
            std::string m_cvm;
            bool m_stop = false;

            // The CVM's files in directory record order, a subdirectory's files where its record stands.
            bool walkDirectory(Reader &in, uint64_t image, Extent extent, uint32_t lba, uint32_t size, const std::string &path,
                               int depth, std::unordered_set<uint32_t> &seen, std::vector<CvmFile> &files, std::string &error)
            {
                if (depth > kMaxDirDepth || !seen.insert(lba).second)
                {
                    ++m_stats.corrupt;
                    return true;
                }
                std::vector<uint8_t> data;
                bool cut = false;
                if (!readDirectory(in, image, extent, lba, size, data, cut, error))
                    return false;
                if (cut)
                    ++m_stats.corrupt;
                std::vector<DirEntry> entries;
                dirRecords(data, entries);
                data = {};
                for (DirEntry &e : entries)
                {
                    const std::string full = path + "/" + e.name;
                    if (e.directory)
                    {
                        if (!walkDirectory(in, image, extent, e.lba, e.size, full, depth + 1, seen, files, error))
                            return false;
                    }
                    else
                        files.push_back({static_cast<uint64_t>(e.lba) * kSector, e.size, listPath(full)});
                }
                return true;
            }

            // The path as the texture rows name it: white space at both ends and leading slashes cut.
            static std::string listPath(const std::string &path)
            {
                const auto space = [](unsigned char c) { return c == ' ' || (c >= 0x09u && c <= 0x0Du) || (c >= 0x1Cu && c <= 0x1Fu); };
                size_t a = 0, b = path.size();
                while (a < b && space(static_cast<unsigned char>(path[a])))
                    ++a;
                while (b > a && space(static_cast<unsigned char>(path[b - 1])))
                    --b;
                while (a < b && path[a] == '/')
                    ++a;
                return path.substr(a, b - a);
            }

            // Sound, movie, overlay and text files hold no textures.
            static bool skippedKind(const std::string &path)
            {
                const size_t dot = path.rfind('.');
                const std::string ext = dot == std::string::npos ? path : path.substr(dot + 1);
                static const char *const kinds[] = {"ADX", "SFD", "SQ", "HD", "BD", "OVL", "TXT", "CNF", "ON"};
                for (const char *k : kinds)
                    if (ext == k)
                        return true;
                return false;
            }

            void emit(DiscTexture &&t)
            {
                if (!m_each(std::move(t)))
                    m_stop = true;
            }

            // GS memory as a fresh one: the pages written since the last reset back to zero, the CLUT buffer cleared.
            GSMemory &freshGs()
            {
                GSMemory &gs = *m_gs;
                for (uint32_t page = 0; page < 512u; ++page)
                    if (gs.pageVersion(page) > m_gsMark)
                        std::memset(gs.data() + static_cast<size_t>(page) * 8192u, 0, 8192u);
                m_gsMark = gs.writeVersion();
                gs.setClut(std::array<uint16_t, 512>{}, std::array<uint32_t, 2>{});
                gs.beginTransfer(GSTransferCommand{});
                return gs;
            }

            void blob(const std::string &path, Bytes b, int depth)
            {
                if (m_stop || depth > kMaxDepth)
                    return;
                uint32_t comp = 0, size = 0;
                const bool packed = packedAt(b, 0, comp, size);
                // One packed blob that fills the data (up to the 2048-byte padding of its last sector).
                if (packed && static_cast<int64_t>(comp) + 9 >= static_cast<int64_t>(b.n) - 2048)
                {
                    std::vector<uint8_t> u;
                    if (!unpackAt(b, 0, u))
                        ++m_stats.unpackFail;
                    else
                    {
                        ++m_stats.unpacked;
                        m_stats.bytesIn += b.n;
                        m_stats.bytesOut += u.size();
                        blob(path + ">lz", Bytes{u.data(), u.size()}, depth + 1);
                        return;
                    }
                }
                // A chain of packed blobs, each at a 2048-byte boundary (the field .PKF files).
                if (packed && depth == 0)
                {
                    size_t at = 0;
                    uint32_t k = 0;
                    while (at + 9u < b.n && packedAt(b, at, comp, size))
                    {
                        std::vector<uint8_t> u;
                        if (!unpackAt(b, at, u))
                        {
                            ++m_stats.unpackFail;
                            break;
                        }
                        ++m_stats.unpacked;
                        m_stats.bytesIn += comp + 9u;
                        m_stats.bytesOut += u.size();
                        blob(path + ">c" + std::to_string(k), Bytes{u.data(), u.size()}, depth + 1);
                        if (m_stop)
                            return;
                        at = (at + 9u + comp + 2047u) / 2048u * 2048u;
                        ++k;
                    }
                    if (k != 0u)
                        return;
                }
                // AFS archives are walked entry by entry; FPS2 / FPS3 containers are scanned whole (their entry
                // layouts differ).
                if (b.n >= 4u && std::memcmp(b.p, "AFS\0", 4) == 0)
                {
                    std::vector<std::pair<uint32_t, uint32_t>> entries;
                    if (archiveEntries(b, entries) && !entries.empty())
                    {
                        for (size_t k = 0; k < entries.size() && !m_stop; ++k)
                            blob(path + ">" + std::to_string(k), b.slice(entries[k].first, entries[k].second), depth + 1);
                        return;
                    }
                }
                scanRw(path, b);
                scanTim2(path, b);
            }

            // ---- RenderWare PS2 texture natives ----

            // Chunk 0x15 (texture native), its version, then a struct chunk of 8 bytes with the platform "PS2\0".
            static bool rwHeaderAt(const uint8_t *q)
            {
                return le32(q) == 0x15u && le32(q + 12) == 1u && le32(q + 16) == 8u && std::memcmp(q + 24, "PS2\0", 4) == 0;
            }

            void scanRw(const std::string &path, Bytes b)
            {
                if (b.n < 28u)
                    return;
                size_t s = 0;
                const size_t last = b.n - 28u;
                while (s <= last && !m_stop)
                {
                    const void *hit = std::memchr(b.p + s, 0x15, last - s + 1u);
                    if (!hit)
                        break;
                    s = static_cast<size_t>(static_cast<const uint8_t *>(hit) - b.p);
                    if (!rwHeaderAt(b.p + s))
                    {
                        ++s;
                        continue;
                    }
                    if (!rwTexture(path, b, s))
                        ++m_stats.rwFail;
                    s += 28u;
                }
            }

            // The texture native at b[at]: its name (the first string chunk) and raster (the last struct chunk of more
            // than 64 bytes holding a header chunk of 64 bytes or more and a data chunk): w, h, TEX0, the texel and
            // CLUT byte counts; the data's GIF packets replayed into GS memory, then TEX0 decoded.
            bool rwTexture(const std::string &path, Bytes b, size_t at)
            {
                const uint64_t end = std::min<uint64_t>(b.n, at + 12u + static_cast<uint64_t>(le32(b.p + at + 4)));
                bool haveName = false, haveRaster = false;
                std::string rawName;
                Bytes header, data;
                for (uint64_t p = at + 12u; p + 12u <= end;)
                {
                    const uint32_t type = le32(b.p + p);
                    const uint64_t a2 = p + 12u, b2 = a2 + le32(b.p + p + 4);
                    if (b2 > end)
                        break;
                    if (type == 2u && !haveName)
                    {
                        const uint8_t *s = b.p + a2;
                        const uint8_t *z = static_cast<const uint8_t *>(std::memchr(s, 0, static_cast<size_t>(b2 - a2)));
                        rawName.assign(reinterpret_cast<const char *>(s), z ? static_cast<size_t>(z - s) : static_cast<size_t>(b2 - a2));
                        haveName = true;
                    }
                    if (type == 1u && b2 - a2 > 64u)
                    {
                        Bytes sub[2];
                        int found = 0;
                        for (uint64_t q = a2; q + 12u <= b2 && found < 2;)
                        {
                            const uint64_t qa = q + 12u, qb = qa + le32(b.p + q + 4);
                            if (qb > b2)
                                break;
                            sub[found++] = Bytes{b.p + qa, static_cast<size_t>(qb - qa)};
                            q = qb;
                        }
                        if (found == 2 && sub[0].n >= 64u)
                        {
                            header = sub[0];
                            data = sub[1];
                            haveRaster = true;
                        }
                    }
                    p = b2;
                }
                if (!haveRaster)
                    return false;
                const uint32_t width = le32(header.p), height = le32(header.p + 4);
                const uint64_t tex0 = le64(header.p + 16);
                const uint32_t texelBytes = le32(header.p + 48), clutBytes = le32(header.p + 52);
                std::vector<GifUpload> uploads, clut;
                gifUploads(data.slice(0, texelBytes), uploads);
                gifUploads(data.slice(texelBytes, clutBytes), clut);

                GSTex0Reg reg;
                reg.tbp0 = static_cast<uint32_t>(tex0 & 0x3FFFu);
                reg.tbw = static_cast<uint8_t>((tex0 >> 14) & 0x3Fu);
                reg.psm = static_cast<uint8_t>((tex0 >> 20) & 0x3Fu);
                reg.tw = static_cast<uint8_t>((tex0 >> 26) & 15u);
                reg.th = static_cast<uint8_t>((tex0 >> 30) & 15u);
                reg.tcc = static_cast<uint8_t>((tex0 >> 34) & 1u);
                reg.tfx = static_cast<uint8_t>((tex0 >> 35) & 3u);
                reg.cbp = static_cast<uint32_t>((tex0 >> 37) & 0x3FFFu);
                reg.cpsm = static_cast<uint8_t>((tex0 >> 51) & 15u);
                reg.csm = static_cast<uint8_t>((tex0 >> 55) & 1u);
                reg.csa = static_cast<uint8_t>((tex0 >> 56) & 31u);
                reg.cld = 1u;
                const bool indexed = reg.psm == GS_PSM_T8 || reg.psm == GS_PSM_T4;
                if (!uploadFormat(reg.psm) || reg.tw > 10u || reg.th > 10u || (uploads.empty() && clut.empty()))
                    return false;
                placeUploads(uploads, reg.psm, reg.tbw);
                if (indexed && !clut.empty() && !clut.front().place)
                {
                    // Nor has the CLUT a place of its own then: a block behind any texture, in its upload's order.
                    placeUploads(clut, GS_PSM_CT32, 1u);
                    for (GifUpload &c : clut)
                    {
                        c.dbp = kRwClutBlock;
                        c.x = c.y = 0u;
                    }
                    reg.cbp = kRwClutBlock;
                }
                else if (indexed && !clut.empty())
                {
                    // RW leaves TEX0.CBP 0: the CLUT sits where its upload put it (after the texels).
                    const GifUpload &c = clut.front();
                    if (c.x % 8u || c.y % 8u)
                        return false;
                    uint32_t address;
                    if (c.dpsm == GS_PSM_CT32)
                        address = GSPSMCT32::addrPSMCT32(c.dbp, c.dbw, c.x, c.y);
                    else if (c.dpsm == GS_PSM_CT16)
                        address = GSPSMCT16::addrPSMCT16(c.dbp, c.dbw, c.x, c.y);
                    else if (c.dpsm == GS_PSM_CT16S)
                        address = GSPSMCT16::addrPSMCT16S(c.dbp, c.dbw, c.x, c.y);
                    else
                        return false;
                    reg.cbp = (address & (GSMemory::kSize - 1u)) / 256u;
                }

                GSMemory &gs = freshGs();
                for (const std::vector<GifUpload> *list : {&uploads, &clut})
                    for (const GifUpload &u : *list)
                    {
                        if (u.fresh)
                            gs.beginTransfer(uploadFormat(u.dpsm) ? hostToLocal(u.dbp, u.dbw, u.dpsm, u.x, u.y, u.w, u.h)
                                                                  : GSTransferCommand{});
                        else
                            ++m_stats.imageContinued;
                        gs.upload(u.data.p, u.data.n);
                    }
                if (indexed)
                    gs.loadClut(reg, GSTexClutReg{});
                DiscTexture t;
                if (!gs.decodeTexture(reg, texa(), 1u << reg.tw, 1u << reg.th, t.texels))
                    return false;
                ++m_stats.rw;
                t.cvm = m_cvm;
                t.path = path;
                t.kind = "rw";
                t.name = rowName(rawName);
                t.width = width;
                t.height = height;
                t.tw = reg.tw;
                t.th = reg.th;
                t.psm = reg.psm;
                emit(std::move(t));
                return true;
            }

            static GSTexaReg texa()
            {
                GSTexaReg t;
                t.ta0 = 0u;
                t.aem = false;
                t.ta1 = 0x80u;
                return t;
            }

            // Latin-1 bytes as UTF-8, tabs as spaces, "-" for no name.
            static std::string rowName(const std::string &raw)
            {
                std::string s;
                for (const char ch : raw)
                {
                    const auto c = static_cast<unsigned char>(ch);
                    if (c == '\t')
                        s += ' ';
                    else if (c < 0x80u)
                        s += static_cast<char>(c);
                    else
                    {
                        s += static_cast<char>(0xC0u | (c >> 6));
                        s += static_cast<char>(0x80u | (c & 0x3Fu));
                    }
                }
                return s.empty() ? std::string("-") : s;
            }

            // ---- TIM2 ----

            struct Tim2Picture
            {
                uint32_t w = 0, h = 0, psm = 0, tw = 0, th = 0, ctype = 0;
                bool known = false; // a picture format with a PSM
                Bytes image, clut;
            };

            // The pictures of the TIM2 file at d[at] (header 16 bytes, 128 with format 1; at most 256 pictures; each
            // 1..1024 x 1..1024). TW/TH come from the picture's TEX0 when they cover it, else from its size.
            static bool tim2Pictures(Bytes d, size_t at, std::vector<Tim2Picture> &out)
            {
                out.clear();
                if (at + 8u > d.n)
                    return false;
                const uint32_t format = d.p[at + 5], count = le16(d.p + at + 6);
                uint64_t p = at + (format == 1u ? 128u : 16u);
                for (uint32_t k = 0; k < std::min(count, 256u); ++k)
                {
                    if (p + 48u > d.n)
                        break;
                    const uint8_t *q = d.p + p;
                    const uint32_t total = le32(q), clutSize = le32(q + 4), imageSize = le32(q + 8), headerSize = le16(q + 12);
                    const uint32_t ctype = q[18], itype = q[19], w = le16(q + 20), h = le16(q + 22);
                    const uint64_t tex0 = le64(q + 24);
                    if (total == 0u || w == 0u || h == 0u || w > 1024u || h > 1024u)
                        break;
                    Tim2Picture pic;
                    pic.w = w;
                    pic.h = h;
                    pic.ctype = ctype;
                    pic.image = d.slice(p + headerSize, imageSize);
                    pic.clut = d.slice(p + headerSize + static_cast<uint64_t>(imageSize), clutSize);
                    static const int kPsm[6] = {-1, GS_PSM_CT16, GS_PSM_CT24, GS_PSM_CT32, GS_PSM_T4, GS_PSM_T8};
                    pic.known = itype >= 1u && itype <= 5u;
                    pic.psm = pic.known ? static_cast<uint32_t>(kPsm[itype]) : 0u;
                    pic.tw = static_cast<uint32_t>((tex0 >> 26) & 15u);
                    pic.th = static_cast<uint32_t>((tex0 >> 30) & 15u);
                    if (!pic.known || (1u << pic.tw) < w || (1u << pic.th) < h)
                    {
                        pic.tw = bitLength(w - 1u);
                        pic.th = bitLength(h - 1u);
                    }
                    out.push_back(pic);
                    p += total;
                }
                return true;
            }

            void scanTim2(const std::string &path, Bytes b)
            {
                std::vector<Tim2Picture> pics;
                for (size_t s = 0; s + 5u <= b.n && !m_stop;)
                {
                    const void *hit = std::memchr(b.p + s, 'T', b.n - 4u - s);
                    if (!hit)
                        break;
                    s = static_cast<size_t>(static_cast<const uint8_t *>(hit) - b.p);
                    if (std::memcmp(b.p + s, "TIM2", 4) != 0 || (b.p[s + 4] != 3u && b.p[s + 4] != 4u))
                    {
                        ++s;
                        continue;
                    }
                    // A picture format without a PSM leaves out the whole file.
                    if (!tim2Pictures(b, s, pics) ||
                        std::any_of(pics.begin(), pics.end(), [](const Tim2Picture &p) { return !p.known; }))
                        ++m_stats.tim2Fail;
                    else
                        for (size_t k = 0; k < pics.size() && !m_stop; ++k)
                            for (int swapped = 0; swapped < (pics[k].psm == GS_PSM_T8 ? 2 : 1) && !m_stop; ++swapped)
                            {
                                DiscTexture t;
                                if (!decodeTim2(pics[k], swapped != 0, t.texels))
                                    continue;
                                if (!swapped)
                                    ++m_stats.tim2;
                                t.cvm = m_cvm;
                                t.path = path;
                                t.kind = swapped ? "tim2alt" : "tim2";
                                t.name = std::to_string(k);
                                t.width = pics[k].w;
                                t.height = pics[k].h;
                                t.tw = pics[k].tw;
                                t.th = pics[k].th;
                                t.psm = pics[k].psm;
                                emit(std::move(t));
                            }
                    s += 5u;
                }
            }

            // The picture's data uploaded linearly at block 0 (TBW from TW, T4 at an even TBW of 2 or more), its CLUT
            // (CT32, CT16, or CT24 as CT32 with alpha 0x80; 8x2 or 16x16; `swapped`: the 256 entries in the other order)
            // at kTim2ClutBlock, then decoded. Alpha above 0x80 anywhere: TIM2 alpha is 0..255 on disc and the game
            // uploads 0..0x80, so every alpha is halved as the game does it: rounded down, 255 to 0x80 (tim2-alpha-1224; rounded up, a prepared copy was never found).
            bool decodeTim2(const Tim2Picture &pic, bool swapped, std::vector<uint32_t> &texels)
            {
                if (pic.tw > 10u || pic.th > 10u)
                    return false;
                uint32_t tbw = std::max(1u, ((1u << pic.tw) + 63u) / 64u);
                if (pic.psm == GS_PSM_T4)
                    tbw = std::max(2u, tbw + (tbw & 1u));
                GSMemory &gs = freshGs();
                gs.beginTransfer(hostToLocal(0u, tbw, pic.psm, 0u, 0u, pic.w, pic.h));
                gs.upload(pic.image.p, pic.image.n);
                GSTex0Reg reg;
                reg.tbp0 = 0u;
                reg.tbw = static_cast<uint8_t>(tbw);
                reg.psm = static_cast<uint8_t>(pic.psm);
                reg.tw = static_cast<uint8_t>(pic.tw);
                reg.th = static_cast<uint8_t>(pic.th);
                reg.cbp = kTim2ClutBlock;
                reg.cpsm = GS_PSM_CT32;
                reg.cld = 1u;
                const bool indexed = pic.psm == GS_PSM_T8 || pic.psm == GS_PSM_T4;
                if (indexed)
                {
                    const uint32_t ct = pic.ctype & 0x3Fu;
                    uint32_t cpsm = ct == 3u ? GS_PSM_CT32 : ct == 1u ? GS_PSM_CT16 : GS_PSM_CT24;
                    const uint32_t bpp = cpsm == GS_PSM_CT32 ? 4u : cpsm == GS_PSM_CT16 ? 2u : 3u;
                    const uint32_t n = pic.psm == GS_PSM_T4 ? 16u : 256u;
                    const Bytes c = pic.clut.slice(0, static_cast<uint64_t>(n) * bpp);
                    std::vector<uint8_t> entries;
                    if (n == 256u && swapped)
                        for (uint32_t i = 0; i < 256u; ++i)
                        {
                            const Bytes e = c.slice(static_cast<uint64_t>(csm1Index(i)) * bpp, bpp);
                            entries.insert(entries.end(), e.p, e.p + e.n);
                        }
                    else
                        entries.assign(c.p, c.p + c.n);
                    if (cpsm == GS_PSM_CT24)
                    {
                        std::vector<uint8_t> wide;
                        const Bytes all{entries.data(), entries.size()};
                        for (uint32_t i = 0; i < n; ++i)
                        {
                            const Bytes e = all.slice(i * 3u, 3u);
                            wide.insert(wide.end(), e.p, e.p + e.n);
                            wide.push_back(0x80u);
                        }
                        entries.swap(wide);
                        cpsm = GS_PSM_CT32;
                    }
                    gs.beginTransfer(hostToLocal(kTim2ClutBlock, 1u, cpsm, 0u, 0u, n == 16u ? 8u : 16u, n == 16u ? 2u : 16u));
                    gs.upload(entries.data(), entries.size());
                    reg.cpsm = static_cast<uint8_t>(cpsm);
                    gs.loadClut(reg, GSTexClutReg{});
                }
                if (!gs.decodeTexture(reg, texa(), 1u << pic.tw, 1u << pic.th, texels))
                    return false;
                uint32_t alpha = 0;
                for (const uint32_t c : texels)
                    alpha = std::max(alpha, c >> 24);
                if (alpha > 0x80u)
                    for (uint32_t &c : texels)
                        c = (c & 0x00FFFFFFu) | ((c >> 24 == 255u ? 0x80u : c >> 25) << 24);
                return true;
            }
        };

        // The CVM `name` in the root of the disc image (the extent of its file), or the file of that name in a folder.
        bool openCvm(const std::filesystem::path &source, bool folder, const std::string &name, Reader &in, Extent &extent,
                     std::string &error)
        {
            if (folder)
            {
                std::error_code ec;
                std::filesystem::directory_iterator it(source, ec), end;
                for (; !ec && it != end; it.increment(ec))
                    if (sameName(utf8Text(it->path().filename()), name) && it->is_regular_file(ec))
                    {
                        if (!in.open(it->path(), error))
                            return false;
                        extent = {0u, in.size()};
                        return true;
                    }
                error = name + " not found in " + utf8Text(source);
                return false;
            }
            if (!in.open(source, error))
                return false;
            const Extent whole{0u, in.size()};
            uint32_t rootLba = 0, rootSize = 0;
            if (!isoRoot(in, 0u, whole, rootLba, rootSize, error))
            {
                error = utf8Text(source) + ": " + error;
                return false;
            }
            std::vector<uint8_t> data;
            bool cut = false;
            if (!readDirectory(in, 0u, whole, rootLba, rootSize, data, cut, error))
                return false;
            std::vector<DirEntry> entries;
            dirRecords(data, entries);
            for (const DirEntry &e : entries)
                if (!e.directory && sameName(e.name, name))
                {
                    const uint64_t begin = static_cast<uint64_t>(e.lba) * kSector;
                    if (begin >= in.size())
                        break;
                    extent = {begin, std::min<uint64_t>(in.size(), begin + e.size)};
                    return true;
                }
            error = name + " not found in the disc image";
            return false;
        }
    }

    bool forEachDiscTexture(const std::string &source, const std::vector<std::string> &cvms,
                            const std::function<bool(DiscTexture &&)> &each, std::string &error, DiscTexStats *stats)
    {
        error.clear();
        try
        {
            DiscTexStats local;
            DiscTexStats &s = stats ? *stats : local;
            std::error_code ec;
            const std::filesystem::path path(std::u8string(source.begin(), source.end())); // UTF-8 (gs_tex_disc.h)
            const bool folder = std::filesystem::is_directory(path, ec);
            Walker walker(each, s);
            for (const std::string &name : cvms)
            {
                Reader in;
                Extent extent;
                if (!openCvm(path, folder, name.substr(0, name.find('/')), in, extent, error))
                    return false;
                if (!walker.cvm(in, name, extent, error))
                    return false;
                if (walker.stopped())
                    break;
            }
            return true;
        }
        catch (const std::bad_alloc &)
        {
            error = "out of memory";
        }
        catch (const std::exception &e)
        {
            error = e.what();
        }
        catch (...)
        {
            error = "unknown failure";
        }
        return false;
    }
}
