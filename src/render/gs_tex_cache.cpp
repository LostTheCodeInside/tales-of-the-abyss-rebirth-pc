// PS2X_NATIVE_TEX_CACHE: gs_tex_cache.h.
#include "gs_tex_cache.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstring>
#include <fstream>
#include <random>
#include <system_error>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/statvfs.h>
#include <unistd.h>
#endif

namespace toa::render
{
    namespace fs = std::filesystem;

    namespace
    {
        constexpr char kPackMagic[8] = {'T', 'O', 'A', 'T', 'E', 'X', 'P', '2'};
        constexpr char kRecordMagic[4] = {'T', 'O', 'A', 'R'};
        constexpr size_t kRecordHead = 48u;
        constexpr uint32_t kMaxSide = 4096u;
        constexpr uint64_t kMaxPayload = 96ull << 20u; // larger than a 512x512 texture at 8x with its 1x texels

        void put32(std::vector<uint8_t> &b, uint32_t v)
        {
            for (int i = 0; i < 4; ++i)
                b.push_back(static_cast<uint8_t>(v >> (8 * i)));
        }
        void put64(std::vector<uint8_t> &b, uint64_t v)
        {
            for (int i = 0; i < 8; ++i)
                b.push_back(static_cast<uint8_t>(v >> (8 * i)));
        }
        uint32_t get32(const uint8_t *p)
        {
            return static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8u | static_cast<uint32_t>(p[2]) << 16u | static_cast<uint32_t>(p[3]) << 24u;
        }
        uint64_t get64(const uint8_t *p) { return static_cast<uint64_t>(get32(p)) | static_cast<uint64_t>(get32(p + 4)) << 32u; }

        void putTexels(std::vector<uint8_t> &b, const uint32_t *t, size_t n)
        {
            for (size_t i = 0; i < n; ++i)
                put32(b, t[i]);
        }

        int64_t nowSeconds()
        {
            return std::chrono::duration_cast<std::chrono::seconds>(fs::file_time_type::clock::now().time_since_epoch()).count();
        }
        int64_t seconds(fs::file_time_type t) { return std::chrono::duration_cast<std::chrono::seconds>(t.time_since_epoch()).count(); }

        uint64_t payloadBytes(uint32_t w, uint32_t h, uint32_t s)
        {
            const uint64_t n1 = static_cast<uint64_t>(w) * h;
            return n1 * 4u + n1 * s * s * 4u;
        }

        // <16 hex>_<w>x<h>x<s>.tc: a file of format 1.
        bool formatOneName(const std::string &n)
        {
            if (n.size() < 24u || n.compare(n.size() - 3u, 3u, ".tc") != 0 || n[16] != '_')
                return false;
            for (size_t i = 0; i < 16u; ++i)
                if (!std::isxdigit(static_cast<unsigned char>(n[i])))
                    return false;
            int xs = 0;
            for (size_t i = 17; i + 3u < n.size(); ++i)
            {
                if (n[i] == 'x')
                    ++xs;
                else if (!std::isdigit(static_cast<unsigned char>(n[i])))
                    return false;
            }
            return xs == 2;
        }

        // <p|r>-s<scale>-<tag>-<id>.tcp
        bool packName(const std::string &n, bool &pinned, uint32_t &scale)
        {
            if (n.size() < 10u || (n[0] != 'p' && n[0] != 'r') || n.compare(1, 2, "-s") != 0 || n.compare(n.size() - 4u, 4u, ".tcp") != 0)
                return false;
            pinned = n[0] == 'p';
            scale = 0;
            size_t i = 3;
            for (; i < n.size() && std::isdigit(static_cast<unsigned char>(n[i])) && scale < 100u; ++i)
                scale = scale * 10u + static_cast<uint32_t>(n[i] - '0');
            return i > 3 && i < n.size() && n[i] == '-' && scale >= 2u && scale <= 8u;
        }

        std::FILE *openFile(const fs::path &p, bool append)
        {
#ifdef _WIN32
            return _wfopen(p.c_str(), append ? L"ab" : L"wb");
#else
            return std::fopen(p.c_str(), append ? "ab" : "wb");
#endif
        }

        std::vector<uint8_t> packHeader(const std::string &version)
        {
            std::vector<uint8_t> b(kPackMagic, kPackMagic + 8);
            put32(b, TexDiskCache::kFormat);
            put32(b, static_cast<uint32_t>(version.size()));
            b.insert(b.end(), version.begin(), version.end());
            put64(b, texCacheChecksum(b.data(), b.size()));
            return b;
        }
    }

    uint64_t texCacheChecksum(const void *bytes, size_t size, uint64_t seed)
    {
        const auto *p = static_cast<const uint8_t *>(bytes);
        uint64_t h = seed;
        for (size_t i = 0; i < size; ++i)
            h = (h ^ p[i]) * 0x100000001b3ull;
        return h;
    }

    TexDiskCache::TexDiskCache(fs::path folder, std::string version, uint64_t capBytes)
        : m_folder(std::move(folder)), m_version(std::move(version)), m_cap(capBytes)
    {
        std::random_device rd;
        m_idSerial = (static_cast<uint64_t>(rd()) << 32u) ^ rd();
    }

    TexDiskCache::~TexDiskCache()
    {
        for (auto &[name, w] : m_writers)
            closeWriter(w);
        dropWriter();
    }

    bool TexDiskCache::takeWriter(bool now)
    {
        if (m_writeLock != -1)
            return true;
        const int64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        if (!now && ms - m_lastTry < 1000)
            return false;
        m_lastTry = ms;
        std::error_code ec;
        fs::create_directories(m_folder, ec);
        const fs::path file = m_folder / "writer.lock";
#ifdef _WIN32
        HANDLE h = CreateFileW(file.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        m_lockRefused = h == INVALID_HANDLE_VALUE;
        if (m_lockRefused)
            return false;
        OVERLAPPED at{};
        if (!LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &at))
        {
            CloseHandle(h);
            m_wasReader = true;
            return false;
        }
        m_writeLock = reinterpret_cast<intptr_t>(h);
#else
        const int fd = ::open(file.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        m_lockRefused = fd < 0;
        if (m_lockRefused)
            return false;
        if (::flock(fd, LOCK_EX | LOCK_NB) != 0)
        {
            ::close(fd);
            m_wasReader = true;
            return false;
        }
        m_writeLock = fd;
#endif
        if (m_wasReader) // a reader so far: the process that wrote here let the folder go
            std::fprintf(stderr, "[tex-cache] %s: this process writes here now (the other writer let the folder go)\n", m_folder.string().c_str());
        m_wasReader = false;
        return true;
    }

    void TexDiskCache::dropWriter()
    {
        if (m_writeLock == -1)
            return;
#ifdef _WIN32
        CloseHandle(reinterpret_cast<HANDLE>(m_writeLock)); // the lock goes with the handle
#else
        ::close(static_cast<int>(m_writeLock)); // and with the descriptor
#endif
        m_writeLock = -1;
    }

    bool TexDiskCache::writer()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return takeWriter(false);
    }

    bool TexDiskCache::refusesWriting()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_writeLock == -1 && m_lockRefused;
    }

    void TexDiskCache::releaseWriter()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto &[name, w] : m_writers)
            closeWriter(w);
        dropWriter();
    }

    uint64_t TexDiskCache::allocated(const Pack &p) const { return p.size ? (p.size + m_cluster - 1u) / m_cluster * m_cluster : 0u; }

    void TexDiskCache::open()
    {
        if (m_opened)
            return;
        m_opened = true;
        std::error_code ec;
        fs::create_directories(m_folder, ec);
#ifdef _WIN32
        {
            const fs::path root = fs::absolute(m_folder, ec).root_path();
            DWORD spc = 0, bps = 0, freeC = 0, totalC = 0;
            if (!root.empty() && GetDiskFreeSpaceW(root.c_str(), &spc, &bps, &freeC, &totalC) && spc && bps)
                m_cluster = static_cast<uint64_t>(spc) * bps;
        }
#else
        {
            struct statvfs v
            {
            };
            if (statvfs(m_folder.c_str(), &v) == 0 && v.f_frsize)
                m_cluster = v.f_frsize;
        }
#endif
        // Format 1 (one .tc file per picture under <two hex digits>/ and baked/<two hex digits>/): its files and then its
        // folders once empty, by the writer only. Nothing else is touched (the folder may be one the player picked).
        const bool writes = takeWriter(true);
        const auto old = fs::file_time_type::clock::now() - std::chrono::minutes(10);
        std::vector<fs::path> dirs;
        uint64_t cleared = 0;
        for (fs::recursive_directory_iterator it(m_folder, ec), end; writes && !ec && it != end; it.increment(ec))
        {
            std::error_code e2;
            const std::string name = it->path().filename().string();
            if (it->is_directory(e2))
            {
                if (it.depth() > 1)
                    it.disable_recursion_pending();
                else if (name == "baked" || (name.size() == 2u && std::isxdigit(static_cast<unsigned char>(name[0])) &&
                                             std::isxdigit(static_cast<unsigned char>(name[1]))))
                    dirs.push_back(it->path());
                else
                    it.disable_recursion_pending();
                continue;
            }
            if (it.depth() == 0)
                continue;
            if (formatOneName(name) || (name.rfind(".tmp-", 0) == 0 && fs::last_write_time(it->path(), e2) < old && !e2))
                cleared += fs::remove(it->path(), e2) && !e2 ? 1u : 0u;
        }
        std::sort(dirs.begin(), dirs.end(), [](const fs::path &a, const fs::path &b) { return a.native().size() > b.native().size(); });
        for (const fs::path &d : dirs)
            fs::remove(d, ec); // only when empty
        if (cleared)
            std::fprintf(stderr, "[tex-upscale] esrgan disk cache: %llu files of the older format removed\n", static_cast<unsigned long long>(cleared));

        for (fs::directory_iterator it(m_folder, ec), end; !ec && it != end; it.increment(ec))
        {
            std::error_code e2;
            if (it->is_regular_file(e2) && it->path().extension() == ".tcp")
                scanPack(it->path());
        }
        recount();
        if (writes)
            unpinOverShare();
        if (writes && m_stats.bytes > m_cap)
            evict();
    }

    void TexDiskCache::unpinOverShare()
    {
        // A cache made before the share, or a lowered cap. Nothing is removed here: past the cap evict() takes them like the other runtime packs.
        if (m_stats.pinnedBytes <= m_cap / 100u * kPinnedOverPercent)
            return;
        std::vector<size_t> order;
        for (size_t i = 0; i < m_packs.size(); ++i)
            if (!m_packs[i].dead && m_packs[i].pinned)
                order.push_back(i);
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return m_packs[a].touched < m_packs[b].touched; });
        uint64_t files = 0, bytes = 0;
        for (size_t i : order)
        {
            if (m_stats.pinnedBytes <= pinnedCap())
                break;
            if (!unpinPack(i))
                continue; // in use by another process: tried again at the next start
            ++files;
            bytes += allocated(m_packs[i]);
            recount();
        }
        if (files)
            std::fprintf(stderr, "[tex-upscale] esrgan disk cache: %llu files (%llu MB) of prepared textures may be removed again: together they took more than %llu %% of the cap\n",
                         static_cast<unsigned long long>(files), static_cast<unsigned long long>(bytes >> 20u), static_cast<unsigned long long>(kPinnedPercent));
    }

    bool TexDiskCache::unpinPack(size_t pack)
    {
        Pack &p = m_packs[pack];
        for (auto &[name, w] : m_writers)
            if (w.file && w.pack == pack)
                closeWriter(w);
        std::string name = p.path.filename().string();
        name[0] = 'r';
        const fs::path to = p.path.parent_path() / name;
        std::error_code ec;
        fs::rename(p.path, to, ec);
        if (ec)
            return false;
        p.path = to;
        p.pinned = false;
        return true;
    }

    void TexDiskCache::scanPack(const fs::path &file)
    {
        bool pinned = false;
        uint32_t scale = 0;
        if (!packName(file.filename().string(), pinned, scale))
            return;
        std::error_code ec;
        const uint64_t fileSize = fs::file_size(file, ec);
        if (ec)
            return;
        std::ifstream in(file, std::ios::binary);
        if (!in)
            return;
        const std::vector<uint8_t> want = packHeader(m_version);
        std::vector<uint8_t> head(want.size());
        const bool whole = fileSize >= head.size() && in.read(reinterpret_cast<char *>(head.data()), static_cast<std::streamsize>(head.size()));
        if (!whole || head != want)
        {
            // another network version, or not a pack: removed once it is not being made (a header is one write)
            const auto old = fs::file_time_type::clock::now() - std::chrono::minutes(10);
            in.close();
            if (m_writeLock != -1 && fs::last_write_time(file, ec) < old && !ec && fs::remove(file, ec))
            {
                if (m_logged++ < 4u)
                    std::fprintf(stderr, "[tex-upscale] esrgan disk cache: %s: %s, removed\n", file.filename().string().c_str(),
                                 whole && std::memcmp(head.data(), kPackMagic, 8u) == 0 ? "another version" : "not a pack");
            }
            return;
        }
        Pack p;
        p.path = file;
        p.scale = scale;
        p.pinned = pinned;
        p.touched = seconds(fs::last_write_time(file, ec));
        const size_t id = m_packs.size();
        uint64_t at = head.size();
        uint8_t r[kRecordHead];
        while (at + kRecordHead <= fileSize && in.read(reinterpret_cast<char *>(r), kRecordHead))
        {
            const uint32_t w = get32(r + 4), h = get32(r + 8), s = get32(r + 12);
            const uint64_t payload = get64(r + 24);
            if (std::memcmp(r, kRecordMagic, 4u) != 0 || texCacheChecksum(r, 40u) != get64(r + 40) || s != scale || w == 0u || h == 0u ||
                w > kMaxSide || h > kMaxSide || payload != payloadBytes(w, h, s) || payload > kMaxPayload || at + kRecordHead + payload > fileSize)
                break; // the end of what was written whole
            const Key key{get64(r + 16), w, h, s};
            auto found = m_index.find(key);
            if (found == m_index.end() || pinned || !m_packs[found->second.pack].pinned)
                m_index[key] = Where{id, at, payload};
            at += kRecordHead + payload;
            in.seekg(static_cast<std::streamoff>(at));
        }
        p.size = at;
        m_packs.push_back(std::move(p));
    }

    void TexDiskCache::recount()
    {
        uint64_t total = 0, pinnedTotal = 0, live = 0;
        for (const Pack &p : m_packs)
            if (!p.dead)
            {
                total += allocated(p);
                pinnedTotal += p.pinned ? allocated(p) : 0u;
                ++live;
            }
        m_stats.bytes = total;
        m_stats.pinnedBytes = pinnedTotal;
        m_stats.packs = live;
        m_stats.pictures = m_index.size();
    }

    void TexDiskCache::drop(size_t pack)
    {
        m_packs[pack].dead = true;
        for (auto it = m_index.begin(); it != m_index.end();)
            it = it->second.pack == pack ? m_index.erase(it) : std::next(it);
        for (auto &[name, w] : m_writers)
            if (w.file && w.pack == pack)
                closeWriter(w);
    }

    void TexDiskCache::closeWriter(Writer &w)
    {
        if (w.file)
            std::fclose(w.file);
        w.file = nullptr;
    }

    TexDiskCache::Writer *TexDiskCache::writerFor(bool pin, uint32_t scale, const std::string &tag)
    {
        const std::string slot = (pin ? "p" : "r") + std::to_string(scale) + (pin ? "-" + tag : std::string());
        Writer &w = m_writers[slot];
        if (w.file && !m_packs[w.pack].dead && (pin || m_packs[w.pack].size < std::min<uint64_t>(kSegmentBytes, std::max<uint64_t>(m_cap / 16u, 1u))))
            return &w;
        closeWriter(w);
        char name[96];
        std::snprintf(name, sizeof name, "%s-s%u-%s-%016llx.tcp", pin ? "p" : "r", scale, pin ? tag.c_str() : "rt",
                      static_cast<unsigned long long>(m_idSerial++));
        const fs::path file = m_folder / name;
        std::error_code ec;
        fs::create_directories(m_folder, ec);
        std::FILE *f = openFile(file, false);
        if (!f)
            return nullptr;
        const std::vector<uint8_t> head = packHeader(m_version);
        if (std::fwrite(head.data(), 1u, head.size(), f) != head.size() || std::fflush(f) != 0)
        {
            std::fclose(f);
            fs::remove(file, ec);
            return nullptr;
        }
        Pack p;
        p.path = file;
        p.size = head.size();
        p.scale = scale;
        p.pinned = pin;
        p.touched = nowSeconds();
        w.file = f;
        w.pack = m_packs.size();
        m_packs.push_back(std::move(p));
        return &w;
    }

    TexDiskCacheStats TexDiskCache::stats()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        open();
        recount();
        return m_stats;
    }

    bool TexDiskCache::pinned(uint64_t hash, uint32_t width, uint32_t height, uint32_t scale)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        open();
        const auto it = m_index.find(Key{hash, width, height, scale});
        return it != m_index.end() && m_packs[it->second.pack].pinned;
    }

    bool TexDiskCache::has(uint64_t hash, uint32_t width, uint32_t height, uint32_t scale)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        open();
        return m_index.count(Key{hash, width, height, scale}) != 0u;
    }

    void TexDiskCache::rejectRecord(const Where &at, const Key &key, const char *why)
    {
        ++m_stats.rejected;
        m_index.erase(key);
        if (m_logged++ < 4u)
            std::fprintf(stderr, "[tex-upscale] esrgan disk cache: %s at %llu: %s, computed again\n", m_packs[at.pack].path.filename().string().c_str(),
                         static_cast<unsigned long long>(at.offset), why);
    }

    bool TexDiskCache::readRecord(const Where &at, const Key &key, const uint32_t *src, std::vector<uint32_t> &out)
    {
        Pack &p = m_packs[at.pack];
        std::vector<uint8_t> b(static_cast<size_t>(kRecordHead + at.payload));
        {
            std::ifstream in(p.path, std::ios::binary);
            if (!in)
            {
                std::error_code ec;
                if (!fs::exists(p.path, ec) && !ec) // removed by another process (its cap)
                    drop(at.pack);
                return false;
            }
            if (!in.seekg(static_cast<std::streamoff>(at.offset)) || !in.read(reinterpret_cast<char *>(b.data()), static_cast<std::streamsize>(b.size())))
                return false; // being replaced or unreadable now: a miss (not rejected)
        }
        const auto [hash, w, h, s] = key;
        if (std::memcmp(b.data(), kRecordMagic, 4u) != 0 || texCacheChecksum(b.data(), 40u) != get64(b.data() + 40) || get32(b.data() + 4) != w ||
            get32(b.data() + 8) != h || get32(b.data() + 12) != s || get64(b.data() + 16) != hash || get64(b.data() + 24) != at.payload)
        {
            rejectRecord(at, key, "header");
            return false;
        }
        const uint8_t *t = b.data() + kRecordHead;
        if (texCacheChecksum(t, static_cast<size_t>(at.payload)) != get64(b.data() + 32))
        {
            rejectRecord(at, key, "checksum");
            return false;
        }
        const size_t n1 = static_cast<size_t>(w) * h;
        for (size_t i = 0; i < n1; ++i)
            if (get32(t + i * 4u) != src[i])
                return false; // another picture with the same hash: a miss; this one replaces it when it is stored
        t += n1 * 4u;
        out.resize(n1 * s * s);
        for (size_t i = 0; i < out.size(); ++i)
            out[i] = get32(t + i * 4u);
        const int64_t now = nowSeconds();
        if (now - p.touched >= 60)
        {
            std::error_code ec;
            fs::last_write_time(p.path, fs::file_time_type::clock::now(), ec); // other processes' order (a failure only ages it)
        }
        p.touched = now;
        return true;
    }

    bool TexDiskCache::load(uint64_t hash, uint32_t width, uint32_t height, uint32_t scale, const uint32_t *src, std::vector<uint32_t> &out)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        open();
        const Key key{hash, width, height, scale};
        const auto it = m_index.find(key);
        if (it == m_index.end())
            return false;
        const Where at = it->second;
        if (m_packs[at.pack].dead || !readRecord(at, key, src, out))
            return false;
        ++m_stats.read;
        m_stats.readBaked += m_packs[at.pack].pinned ? 1u : 0u;
        return true;
    }

    bool TexDiskCache::store(uint64_t hash, uint32_t width, uint32_t height, uint32_t scale, const uint32_t *src,
                             const std::vector<uint32_t> &scaled, bool pin, const char *tag)
    {
        const size_t n1 = static_cast<size_t>(width) * height;
        if (scaled.size() != n1 * scale * scale || scale < 2u || scale > 8u || width == 0u || height == 0u || width > kMaxSide ||
            height > kMaxSide || payloadBytes(width, height, scale) > kMaxPayload)
            return false;
        std::string safeTag;
        for (const char *c = tag ? tag : "misc"; *c && safeTag.size() < 16u; ++c)
            if (std::isalnum(static_cast<unsigned char>(*c)))
                safeTag.push_back(*c);
        if (safeTag.empty())
            safeTag = "misc";
        const uint64_t payload = payloadBytes(width, height, scale);
        std::vector<uint8_t> b;
        b.reserve(static_cast<size_t>(kRecordHead + payload));
        b.insert(b.end(), kRecordMagic, kRecordMagic + 4);
        put32(b, width);
        put32(b, height);
        put32(b, scale);
        put64(b, hash);
        put64(b, payload);
        put64(b, 0u); // payload checksum, below
        put64(b, 0u); // header checksum
        putTexels(b, src, n1);
        putTexels(b, scaled.data(), scaled.size());
        const uint64_t sum = texCacheChecksum(b.data() + kRecordHead, static_cast<size_t>(payload));
        for (int i = 0; i < 8; ++i)
            b[32 + i] = static_cast<uint8_t>(sum >> (8 * i));
        const uint64_t hsum = texCacheChecksum(b.data(), 40u);
        for (int i = 0; i < 8; ++i)
            b[40 + i] = static_cast<uint8_t>(hsum >> (8 * i));

        std::lock_guard<std::mutex> lock(m_mutex);
        open();
        if (!takeWriter(false))
        {
            if (m_stats.notWriter++ == 0u)
                std::fprintf(stderr, "[tex-upscale] esrgan disk cache: another process writes in %s; this one only reads it\n",
                             m_folder.string().c_str());
            return false;
        }
        Writer *w = writerFor(pin, scale, safeTag);
        bool ok = w != nullptr;
        if (ok)
        {
            ok = std::fwrite(b.data(), 1u, b.size(), w->file) == b.size() && std::fflush(w->file) == 0;
            if (!ok)
                closeWriter(*w); // the pack ends inside this record: read up to the one before; the next store opens a new pack
        }
        if (!ok)
        {
            if (m_stats.writeFailed++ == 0u)
                std::fprintf(stderr, "[tex-upscale] esrgan disk cache: cannot write in %s; pictures stay in memory only\n",
                             m_folder.string().c_str());
            return false;
        }
        Pack &p = m_packs[w->pack];
        m_index[Key{hash, width, height, scale}] = Where{w->pack, p.size, payload};
        p.size += b.size();
        p.touched = nowSeconds();
        ++m_stats.written;
        recount();
        if (m_stats.bytes > m_cap)
            evict();
        return true;
    }

    uint64_t TexDiskCache::unpinOtherScales(uint32_t scale)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        open();
        uint64_t moved = 0;
        if (!takeWriter(true))
            return 0; // the writer's job (another process writes now)
        for (size_t i = 0; i < m_packs.size(); ++i)
        {
            Pack &p = m_packs[i];
            if (p.dead || !p.pinned || p.scale == scale)
                continue;
            if (!unpinPack(i))
                continue; // in use by another process: tried again next time
            for (const auto &[key, at] : m_index)
                moved += at.pack == i ? 1u : 0u;
        }
        m_stats.unpinned += moved;
        recount();
        if (m_stats.bytes > m_cap)
            evict();
        return moved;
    }

    void TexDiskCache::rescan()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto &[name, w] : m_writers)
            closeWriter(w);
        m_writers.clear();
        m_packs.clear();
        m_index.clear();
        m_opened = false;
        open();
    }

    void TexDiskCache::evict()
    {
        if (m_writeLock == -1)
            return; // only the writer removes packs
        std::vector<size_t> order;
        for (size_t i = 0; i < m_packs.size(); ++i)
        {
            const Pack &p = m_packs[i];
            bool writing = false;
            for (const auto &[name, w] : m_writers)
                writing = writing || (w.file && w.pack == i);
            if (!p.dead && !p.pinned && !writing)
                order.push_back(i);
        }
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return m_packs[a].touched < m_packs[b].touched; });
        const uint64_t target = m_cap / 10u * 9u;
        for (size_t i : order)
        {
            if (m_stats.bytes <= target)
                break;
            std::error_code ec;
            if (fs::remove(m_packs[i].path, ec) && !ec)
            {
                ++m_stats.evicted;
                drop(i);
                recount();
            }
        }
    }
}
