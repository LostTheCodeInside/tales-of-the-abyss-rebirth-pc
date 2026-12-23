// PS2X_NATIVE_TEX_CACHE (esrgan only): the network's pictures kept on disk, so a texture scaled once is read back in
// later visits and later sessions instead of going through the network again (texcache-1201, esrgan-all-1202,
// esrall-af-1202: pack files).
//
// Pictures live in a few large pack files, not one file each: a file system rounds every file up to its cluster (2 MB
// on some drives), so thousands of small files took several times their size. A pack is
// <kind>-s<scale>-<tag>-<id>.tcp: a header (magic, format, the network's version) and then records, appended one after
// another: a record header (size, scale, content hash, payload length and checksum, its own checksum), the 1x texels it
// was made from (compared on a read, so a hash collision is a miss) and the scaled texels, little-endian, uncompressed.
// Kind "p" is pinned (the pre-bake's first tier): never removed by the size cap. Kind "r" holds everything else (the
// pictures made while playing and the pre-bake's second tier), in segments of about 64 MB; past the cap the least
// recently used segments are removed whole (a picture still in use is made or read again later).
//
// One writer per folder: the process that holds <folder>/writer.lock (taken exclusive, never waiting) appends records,
// removes packs past the cap, renames packs and clears the older format; every other process only reads (its stores are
// skipped and counted) and tries for the lock again at most once a second, so it takes over when the writer pauses
// (releaseWriter: a background bake that waits for the game) or ends (the operating system drops the lock with the
// process, also after a crash). The writer appends one whole record per write; a record is in the store once its write
// ended. A pack that ends inside a record (a writer stopped while writing) is read up to that record. The index is
// built by reading the record headers when the store is first used (rescan() reads them again). The size cap counts
// the space the files take on the drive (rounded up to its cluster). Folders of the older one-file-per-picture format
// are cleared (their .tc files only). Thread safe (one lock).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

namespace toa::render
{
    struct TexDiskCacheStats
    {
        uint64_t read = 0, readBaked = 0, written = 0, rejected = 0, evicted = 0, writeFailed = 0, unpinned = 0;
        uint64_t notWriter = 0;   // stores skipped: another process writes in this folder
        uint64_t bytes = 0;       // the packs' space on the drive (pinned ones included)
        uint64_t pinnedBytes = 0; // of those, the pinned packs
        uint64_t pictures = 0;    // records in the index
        uint64_t packs = 0;       // pack files
    };

    class TexDiskCache
    {
    public:
        // `version`: what made the pictures (the network's weights SHA-256 and its scaler version); another version is a miss.
        TexDiskCache(std::filesystem::path folder, std::string version, uint64_t capBytes);
        ~TexDiskCache();
        TexDiskCache(const TexDiskCache &) = delete;
        TexDiskCache &operator=(const TexDiskCache &) = delete;

        // The `scale`x texels of `src` (width x height RGBA8) when the store holds them for this version; false otherwise.
        bool load(uint64_t hash, uint32_t width, uint32_t height, uint32_t scale, const uint32_t *src, std::vector<uint32_t> &out);
        // Keeps `scaled` (scale width x scale height) for `src`: in a pinned pack named after `tag` (the pre-bake's disc
        // file) when `pin`, else in the current runtime segment. False when it could not be written (counted; the picture
        // stays in memory).
        bool store(uint64_t hash, uint32_t width, uint32_t height, uint32_t scale, const uint32_t *src, const std::vector<uint32_t> &scaled,
                   bool pin = false, const char *tag = nullptr);
        // A pinned record of this key is in the index (the pre-bake's resume; a bad one is rejected when it is loaded).
        bool pinned(uint64_t hash, uint32_t width, uint32_t height, uint32_t scale);
        // Any record of this key (pinned or not).
        bool has(uint64_t hash, uint32_t width, uint32_t height, uint32_t scale);
        // Pinned packs of any other scale become runtime packs (the cap may remove them): after the scale changed.
        // Returns how many records moved.
        uint64_t unpinOtherScales(uint32_t scale);
        // Reads the record headers of every pack again (records another process appended meanwhile).
        void rescan();
        // This process writes in the folder (takes the write lock when it is free; tried at most once a second).
        bool writer();
        // The lock file could not be opened: the folder takes nothing from this process (read-only, no rights), nobody else writes there for it.
        bool refusesWriting();
        // Closes this process's packs and drops the write lock (taken again by the next store when it is free).
        void releaseWriter();

        TexDiskCacheStats stats();
        uint64_t cap() const { return m_cap; }
        // texbudget-1222: the pinned packs' share of the cap. The disc's first tier is 2.0 GB at Scale 4: under the default cap of 2 GB nothing made while
        // playing could stay, and its textures went through the network again after every start.
        // Over kPinnedOverPercent a start makes room, down to the share: a bake ends a few textures over it (those in work when it was reached, whole clusters).
        static constexpr uint64_t kPinnedPercent = 70u, kPinnedOverPercent = 80u;
        uint64_t pinnedCap() const { return m_cap / 100u * kPinnedPercent; }
        const std::filesystem::path &folder() const { return m_folder; }

        static constexpr uint32_t kFormat = 2u;
        static constexpr uint64_t kSegmentBytes = 64ull << 20u; // a runtime segment is closed past this (or past 1/16 of the cap)

    private:
        struct Pack
        {
            std::filesystem::path path;
            uint64_t size = 0;      // bytes on file (up to the last whole record for others' packs)
            uint32_t scale = 0;
            bool pinned = false;
            bool dead = false;      // removed (evicted, rejected header) or renamed away
            int64_t touched = 0;    // last read / write (seconds), the least recently used order
        };
        struct Writer
        {
            std::FILE *file = nullptr;
            size_t pack = 0;
        };
        struct Where
        {
            size_t pack = 0;
            uint64_t offset = 0; // of the record header
            uint64_t payload = 0;
        };
        using Key = std::tuple<uint64_t, uint32_t, uint32_t, uint32_t>; // hash, width, height, scale

        void open();                                  // first use: clear format 1, read every pack
        void scanPack(const std::filesystem::path &file);
        bool readRecord(const Where &at, const Key &key, const uint32_t *src, std::vector<uint32_t> &out);
        Writer *writerFor(bool pin, uint32_t scale, const std::string &tag);
        void closeWriter(Writer &w);
        bool unpinPack(size_t pack);                  // a pinned pack becomes a runtime pack (renamed)
        void unpinOverShare();                        // pinned packs over kPinnedOverPercent: the least recently used become runtime packs, down to pinnedCap()
        void evict();                                 // past the cap: least recently used runtime packs, down to 90 % of it
        void recount();
        void drop(size_t pack);
        uint64_t allocated(const Pack &p) const;
        void rejectRecord(const Where &at, const Key &key, const char *why);
        bool takeWriter(bool now);                    // the write lock: held, or taken when free (now: without the 1 s wait)
        void dropWriter();

        std::mutex m_mutex;
        std::filesystem::path m_folder;
        std::string m_version;
        uint64_t m_cap;
        uint64_t m_cluster = 4096;
        bool m_opened = false;
        bool m_lockRefused = false; // takeWriter: the lock file could not be opened
        uint32_t m_logged = 0;
        uint64_t m_idSerial = 0;
        intptr_t m_writeLock = -1;                    // writer.lock: a HANDLE (Windows) or a descriptor, -1 when not the writer
        bool m_wasReader = false;                     // a writer lock attempt failed: the next success is said once
        int64_t m_lastTry = 0;                        // the last attempt (steady milliseconds)
        std::vector<Pack> m_packs;
        std::map<Key, Where> m_index;
        std::map<std::string, Writer> m_writers; // "p<scale>-<tag>" / "r<scale>"
        TexDiskCacheStats m_stats;
    };

    // 64-bit FNV-1a over `bytes` (the record checksums).
    uint64_t texCacheChecksum(const void *bytes, size_t size, uint64_t seed = 0xcbf29ce484222325ull);
}
