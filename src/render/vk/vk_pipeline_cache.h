// The native Vulkan renderer's pipeline cache kept on disk (pipecache-1208; on by default, PS2X_NATIVE_PIPELINE_CACHE=0 off).
//
// File <data folder>/shadercache/native-vk.bin = our 64-byte header + the driver's VkPipelineCache data:
//   "TOAVKPC1" | u32 header size (64) | u32 format (1) | u64 build id | u64 data size | sha256 of the data (32 bytes)
// The build id is a hash of every SPIR-V module of this exe (and the format), so a build with other shaders starts empty.
// Loading refuses (and the renderer starts with an empty cache, one log line): a missing, short, oversized or torn file,
// another build id, a checksum mismatch, and a driver header (VkPipelineCacheHeaderVersionOne) of another vendor, device or
// pipelineCacheUUID (a driver update). Saving writes a temp file next to it, flushes it and renames it over the old one.
// No Vulkan type in here: the unit test (pipecache_test.cpp) builds it alone.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace toa::render::vkpc
{
    // ---- sha256 (FIPS 180-4) ------------------------------------------------------------------------------------------
    class Sha256
    {
    public:
        void update(const uint8_t *p, size_t n)
        {
            m_bits += uint64_t(n) * 8u;
            while (n)
            {
                const size_t take = std::min(n, size_t(64) - m_fill);
                std::memcpy(m_block + m_fill, p, take);
                m_fill += take;
                p += take;
                n -= take;
                if (m_fill == 64)
                {
                    block(m_block);
                    m_fill = 0;
                }
            }
        }
        std::array<uint8_t, 32> finish()
        {
            const uint64_t bits = m_bits;
            const uint8_t one = 0x80u, zero = 0u;
            update(&one, 1);
            while (m_fill != 56)
                update(&zero, 1);
            uint8_t len[8];
            for (int i = 0; i < 8; ++i)
                len[i] = uint8_t(bits >> (56 - 8 * i));
            update(len, 8);
            std::array<uint8_t, 32> out{};
            for (int i = 0; i < 8; ++i)
                for (int b = 0; b < 4; ++b)
                    out[size_t(i * 4 + b)] = uint8_t(m_h[i] >> (24 - 8 * b));
            return out;
        }
        static std::array<uint8_t, 32> of(const uint8_t *p, size_t n)
        {
            Sha256 s;
            s.update(p, n);
            return s.finish();
        }

    private:
        static uint32_t rotr(uint32_t x, int r) { return (x >> r) | (x << (32 - r)); }
        void block(const uint8_t *b)
        {
            static const uint32_t k[64] = {
                0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
                0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
                0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
                0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
                0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
                0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
                0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
            uint32_t w[64];
            for (int i = 0; i < 16; ++i)
                w[i] = uint32_t(b[4 * i]) << 24 | uint32_t(b[4 * i + 1]) << 16 | uint32_t(b[4 * i + 2]) << 8 | uint32_t(b[4 * i + 3]);
            for (int i = 16; i < 64; ++i)
            {
                const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
                const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
                w[i] = w[i - 16] + s0 + w[i - 7] + s1;
            }
            uint32_t a = m_h[0], bb = m_h[1], c = m_h[2], d = m_h[3], e = m_h[4], f = m_h[5], g = m_h[6], h = m_h[7];
            for (int i = 0; i < 64; ++i)
            {
                const uint32_t t1 = h + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
                const uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & bb) ^ (a & c) ^ (bb & c));
                h = g;
                g = f;
                f = e;
                e = d + t1;
                d = c;
                c = bb;
                bb = a;
                a = t1 + t2;
            }
            m_h[0] += a;
            m_h[1] += bb;
            m_h[2] += c;
            m_h[3] += d;
            m_h[4] += e;
            m_h[5] += f;
            m_h[6] += g;
            m_h[7] += h;
        }
        uint32_t m_h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
        uint8_t m_block[64] = {};
        size_t m_fill = 0;
        uint64_t m_bits = 0;
    };

    // ---- file format ----------------------------------------------------------------------------------------------------
    constexpr char kMagic[8] = {'T', 'O', 'A', 'V', 'K', 'P', 'C', '1'};
    constexpr uint32_t kHeaderSize = 64u;
    constexpr uint32_t kFormat = 1u;
    constexpr uint64_t kDefaultCap = uint64_t(64) << 20u; // 64 MB of driver data: over it the file is dropped (start fresh)
    constexpr uint32_t kVkHeaderMin = 32u;                // VkPipelineCacheHeaderVersionOne: 4 x u32 + 16-byte UUID

    struct Identity
    {
        uint32_t vendorID = 0;
        uint32_t deviceID = 0;
        std::array<uint8_t, 16> uuid{};
        uint64_t buildId = 0;
    };

    enum class Load
    {
        Ok,
        Missing,
        ReadError,
        TooBig,
        Short,
        Magic,
        Format,
        BuildId,
        Size,
        Checksum,
        VkHeader,
        VkVersion,
        Vendor,
        Device,
        Uuid,
    };

    inline const char *loadText(Load l)
    {
        switch (l)
        {
        case Load::Ok: return "loaded";
        case Load::Missing: return "no file yet";
        case Load::ReadError: return "cannot be read";
        case Load::TooBig: return "over the size cap";
        case Load::Short: return "shorter than its header";
        case Load::Magic: return "not a pipeline cache file";
        case Load::Format: return "another file format";
        case Load::BuildId: return "made by another build";
        case Load::Size: return "data size does not match (torn file)";
        case Load::Checksum: return "checksum does not match (torn or edited file)";
        case Load::VkHeader: return "driver header too short";
        case Load::VkVersion: return "driver header version unknown";
        case Load::Vendor: return "made on another GPU vendor";
        case Load::Device: return "made on another GPU";
        case Load::Uuid: return "made by another driver (pipelineCacheUUID)";
        }
        return "unknown";
    }

    inline uint32_t rd32(const uint8_t *p)
    {
        uint32_t v;
        std::memcpy(&v, p, 4); // host order: the driver header is in host order (the spec), ours too (same host)
        return v;
    }
    inline uint64_t rd64(const uint8_t *p)
    {
        uint64_t v;
        std::memcpy(&v, p, 8);
        return v;
    }

    // FNV-1a 64 over (format, then each blob's size and bytes): the build id of a set of SPIR-V modules.
    inline uint64_t buildId(std::initializer_list<std::pair<const void *, size_t>> blobs)
    {
        uint64_t h = 0xcbf29ce484222325ull;
        const auto mix = [&](const uint8_t *p, size_t n)
        {
            for (size_t i = 0; i < n; ++i)
                h = (h ^ p[i]) * 0x100000001b3ull;
        };
        const uint32_t format = kFormat;
        mix(reinterpret_cast<const uint8_t *>(&format), 4);
        for (const auto &[data, size] : blobs)
        {
            const uint64_t n = size;
            mix(reinterpret_cast<const uint8_t *>(&n), 8);
            mix(static_cast<const uint8_t *>(data), size);
        }
        return h;
    }

    // The driver's own header at the start of its data against this device.
    inline Load checkVkHeader(const uint8_t *data, size_t n, const Identity &id)
    {
        if (n < kVkHeaderMin)
            return Load::VkHeader;
        const uint32_t headerSize = rd32(data), version = rd32(data + 4);
        if (headerSize < kVkHeaderMin || headerSize > n)
            return Load::VkHeader;
        if (version != 1u) // VK_PIPELINE_CACHE_HEADER_VERSION_ONE
            return Load::VkVersion;
        if (rd32(data + 8) != id.vendorID)
            return Load::Vendor;
        if (rd32(data + 12) != id.deviceID)
            return Load::Device;
        if (std::memcmp(data + 16, id.uuid.data(), 16) != 0)
            return Load::Uuid;
        return Load::Ok;
    }

    // A whole file's bytes -> the driver data to hand to vkCreatePipelineCache (empty unless Ok).
    inline Load parse(const std::vector<uint8_t> &file, const Identity &id, uint64_t cap, std::vector<uint8_t> &vkData)
    {
        vkData.clear();
        if (file.size() < kHeaderSize)
            return Load::Short;
        const uint8_t *p = file.data();
        if (std::memcmp(p, kMagic, 8) != 0)
            return Load::Magic;
        if (rd32(p + 8) != kHeaderSize || rd32(p + 12) != kFormat)
            return Load::Format;
        if (rd64(p + 16) != id.buildId)
            return Load::BuildId;
        const uint64_t size = rd64(p + 24);
        if (size > cap)
            return Load::TooBig;
        if (size != file.size() - kHeaderSize)
            return Load::Size;
        const std::array<uint8_t, 32> sum = Sha256::of(p + kHeaderSize, size_t(size));
        if (std::memcmp(sum.data(), p + 32, 32) != 0)
            return Load::Checksum;
        if (const Load v = checkVkHeader(p + kHeaderSize, size_t(size), id); v != Load::Ok)
            return v;
        vkData.assign(file.begin() + kHeaderSize, file.end());
        return Load::Ok;
    }

    inline std::vector<uint8_t> wrap(const Identity &id, const uint8_t *data, size_t n)
    {
        std::vector<uint8_t> out(kHeaderSize + n);
        uint8_t *p = out.data();
        std::memcpy(p, kMagic, 8);
        const uint32_t hs = kHeaderSize, fmt = kFormat;
        const uint64_t bid = id.buildId, size = n;
        std::memcpy(p + 8, &hs, 4);
        std::memcpy(p + 12, &fmt, 4);
        std::memcpy(p + 16, &bid, 8);
        std::memcpy(p + 24, &size, 8);
        const std::array<uint8_t, 32> sum = Sha256::of(data, n);
        std::memcpy(p + 32, sum.data(), 32);
        if (n)
            std::memcpy(p + kHeaderSize, data, n);
        return out;
    }

    // Reads at most cap + header + 1 bytes (a larger file is TooBig without reading it all).
    inline Load readFile(const std::filesystem::path &path, uint64_t cap, std::vector<uint8_t> &out)
    {
        out.clear();
        std::error_code ec;
        if (!std::filesystem::exists(path, ec))
            return ec ? Load::ReadError : Load::Missing;
        const uintmax_t size = std::filesystem::file_size(path, ec);
        if (ec)
            return Load::ReadError;
        if (size > cap + kHeaderSize)
            return Load::TooBig;
#ifdef _WIN32
        FILE *f = _wfopen(path.c_str(), L"rb");
#else
        FILE *f = std::fopen(path.c_str(), "rb");
#endif
        if (!f)
            return Load::ReadError;
        out.resize(size_t(size));
        const size_t got = size ? std::fread(out.data(), 1, out.size(), f) : 0;
        const bool more = std::fgetc(f) != EOF; // grew while reading: refuse, the next save rewrites it
        std::fclose(f);
        if (got != out.size() || more)
        {
            out.clear();
            return Load::ReadError;
        }
        return Load::Ok;
    }

    // temp file (pid + counter) next to the target, flushed to disk, then renamed over it. false + why on failure; the
    // temp file never stays behind.
    inline bool writeAtomic(const std::filesystem::path &path, const std::vector<uint8_t> &bytes, std::string &why)
    {
        static std::atomic<uint32_t> serial{0};
#ifdef _WIN32
        const unsigned long pid = static_cast<unsigned long>(_getpid());
#else
        const unsigned long pid = static_cast<unsigned long>(getpid());
#endif
        std::filesystem::path tmp = path;
        tmp += ".tmp-" + std::to_string(pid) + "-" + std::to_string(serial.fetch_add(1));
        std::error_code ec;
#ifdef _WIN32
        FILE *f = _wfopen(tmp.c_str(), L"wb");
#else
        FILE *f = std::fopen(tmp.c_str(), "wb");
#endif
        if (!f)
        {
            why = "cannot create the temp file";
            return false;
        }
        bool ok = bytes.empty() || std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
        ok = ok && std::fflush(f) == 0;
#ifdef _WIN32
        ok = ok && _commit(_fileno(f)) == 0;
#else
        ok = ok && fsync(fileno(f)) == 0;
#endif
        ok = (std::fclose(f) == 0) && ok;
        if (!ok)
        {
            std::filesystem::remove(tmp, ec);
            why = "write failed (disk full?)";
            return false;
        }
#ifdef _WIN32
        if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        {
            std::filesystem::remove(tmp, ec);
            why = "rename failed";
            return false;
        }
#else
        if (std::rename(tmp.c_str(), path.c_str()) != 0)
        {
            std::filesystem::remove(tmp, ec);
            why = "rename failed";
            return false;
        }
#endif
        return true;
    }

    // ---- the store: load once, save after new pipelines (rate-limited, on its own thread) and at the end ----------------
    class Store
    {
    public:
        using Fetch = std::function<bool(std::vector<uint8_t> &)>; // the driver's data now (vkGetPipelineCacheData)

        Store(std::filesystem::path path, Identity id, uint64_t cap = kDefaultCap) : m_path(std::move(path)), m_id(id), m_cap(cap) {}
        ~Store() { stopWorker(); }
        Store(const Store &) = delete;
        Store &operator=(const Store &) = delete;

        // The driver data to create the cache with (empty: start empty). One log line either way.
        std::vector<uint8_t> load()
        {
            std::vector<uint8_t> file, data;
            Load l = readFile(m_path, m_cap, file);
            if (l == Load::Ok)
                l = parse(file, m_id, m_cap, data);
            m_loadedBytes = data.size();
            m_lastSaved = data.size();
            m_load = l;
            if (l == Load::Ok)
                std::fprintf(stderr, "[gs] native pipeline cache: loaded %zu bytes from %s\n", data.size(), m_path.string().c_str());
            else
                std::fprintf(stderr, "[gs] native pipeline cache: %s (%s): starting empty\n", loadText(l), m_path.string().c_str());
            return data;
        }

        // Render thread, after each new pipeline: a save on the worker once >= kBatch are new and >= kGap since the last.
        void noteNew(const Fetch &fetch)
        {
            ++m_pending;
            const auto now = std::chrono::steady_clock::now();
            if (m_pending < kBatch || now - m_lastRequest < kGap || m_full.load())
                return;
            m_pending = 0;
            m_lastRequest = now;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_fetch = fetch;
                m_request = true;
                if (!m_worker.joinable())
                    m_worker = std::thread([this] { work(); });
            }
            m_cv.notify_one();
        }

        // The end (device idle, before the cache is destroyed): the worker stops, then one last save here.
        void finish(const Fetch &fetch)
        {
            stopWorker();
            save(fetch);
        }

        uint64_t loadedBytes() const { return m_loadedBytes; }
        uint64_t savedBytes() const { return m_written; } // bytes of driver data written this run (0: none)
        unsigned saves() const { return m_saves.load(); }
        Load loadResult() const { return m_load; }

        static constexpr unsigned kBatch = 8u;
        static constexpr std::chrono::seconds kGap{10};

    private:
        void stopWorker()
        {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_stop = true;
            }
            m_cv.notify_one();
            if (m_worker.joinable())
                m_worker.join();
        }
        void work()
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            for (;;)
            {
                m_cv.wait(lock, [this] { return m_stop || m_request; });
                if (m_stop)
                    return;
                m_request = false;
                const Fetch fetch = m_fetch;
                lock.unlock();
                save(fetch);
                lock.lock();
            }
        }
        // Worker or finish (never both: finish joins the worker first).
        void save(const Fetch &fetch)
        {
            if (m_full.load() || !fetch)
                return;
            std::vector<uint8_t> data;
            if (!fetch(data) || data.empty())
            {
                if (!m_warned.exchange(true))
                    std::fprintf(stderr, "[gs] native pipeline cache: not saved (the driver gave no data)\n");
                return;
            }
            if (const Load h = checkVkHeader(data.data(), data.size(), m_id); h != Load::Ok)
            {
                if (!m_warned.exchange(true)) // never write a blob this device could not load back
                    std::fprintf(stderr, "[gs] native pipeline cache: not saved (the driver's data: %s)\n", loadText(h));
                return;
            }
            if (data.size() == m_lastSaved)
                return; // nothing new (same size as the file)
            if (data.size() > m_cap)
            {
                m_full = true;
                std::error_code ec;
                std::filesystem::remove(m_path, ec);
                std::fprintf(stderr, "[gs] native pipeline cache: %zu bytes is over the cap (%llu bytes): file dropped, the next start begins fresh\n",
                             data.size(), static_cast<unsigned long long>(m_cap));
                return;
            }
            std::error_code ec;
            std::filesystem::create_directories(m_path.parent_path(), ec);
            std::string why;
            if (!writeAtomic(m_path, wrap(m_id, data.data(), data.size()), why))
            {
                if (!m_warned.exchange(true))
                    std::fprintf(stderr, "[gs] native pipeline cache: not saved (%s, %s)\n", why.c_str(), m_path.string().c_str());
                return;
            }
            m_lastSaved = data.size();
            m_written = data.size();
            ++m_saves;
        }

        const std::filesystem::path m_path;
        const Identity m_id;
        const uint64_t m_cap;
        std::mutex m_mutex;
        std::condition_variable m_cv;
        std::thread m_worker;
        Fetch m_fetch;
        bool m_request = false, m_stop = false;
        unsigned m_pending = 0;                                // render thread only
        std::chrono::steady_clock::time_point m_lastRequest{}; // render thread only
        std::atomic<bool> m_full{false}, m_warned{false};
        std::atomic<unsigned> m_saves{0};
        std::atomic<uint64_t> m_lastSaved{0}; // the file's driver data size (loaded or last written): equal = nothing new
        std::atomic<uint64_t> m_written{0};
        uint64_t m_loadedBytes = 0;
        Load m_load = Load::Missing;
    };
} // namespace toa::render::vkpc
