// PS2X_NATIVE_TEX_UPSCALE (default off): textures the game loaded into GS memory, scaled 2x on a worker thread.
//
// The renderer hands over a copy of the texture's GS memory pages and the CLUT buffer (a job); the worker decodes them
// with GSMemory::decodeTexture in its own GS memory, looks the texels up in a cache by their content (a texture loaded
// again at another address or on a later visit is not scaled again), scales them and leaves the result for the
// renderer to take. The renderer never waits for it (except with PS2X_NATIVE_TEX_UPSCALE_SYNC, for tests): its draws
// use the 1x texture until the result is there.

#pragma once

#include "gs_memory.h"
#include "gs_tex_esrgan.h"

#include <array>
#include <atomic>
#include <bitset>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace toa::render
{
    class TexDiskCache; // gs_tex_cache.h

    enum class TexUpscaleMode : uint8_t
    {
        Off,
        Xbrz2,   // xBRZ 2x
        Hybrid2, // xBRZ 2x where the texture is flat or has clean edges, bilinear 2x where it is fine noise
        Esrgan,  // the network (gs_tex_esrgan.h) for the item picture and for textures its class rules take (esrganRule, the
                 // renderer's magnification), kept at the renderer's scale in memory and on disk; every other texture xbrz2
    };

    // "off" / "0" / empty: Off; "xbrz2", "hybrid2", "esrgan"; anything else: Off with known = false.
    TexUpscaleMode parseTexUpscaleMode(const char *value, bool &known);
    const char *texUpscaleModeName(TexUpscaleMode mode);
    // True when the xBRZ scaler is built in (else xbrz2 and hybrid2's xBRZ part scale by repeating each texel).
    bool texUpscaleHasXbrz();

    // Bit 0: the texture repeats in U (padded by wrapping before it is scaled), bit 1: in V; else padded by its edge.
    constexpr uint8_t kTexUpscaleWrapU = 1u, kTexUpscaleWrapV = 2u;

    // `width` x `height` RGBA8 texels (R in the low byte) scaled 2x into `out` (2 width x 2 height). The texture is padded by
    // kTexUpscalePad texels on each side first (wrap or edge per axis), so its borders scale as the sampler reads them.
    constexpr uint32_t kTexUpscalePad = 4u;
    void texUpscale2x(TexUpscaleMode mode, const uint32_t *texels, uint32_t width, uint32_t height, uint8_t wrap,
                      std::vector<uint32_t> &out);

    // esrgan's texel rules (the pre-bake applies the same ones): nullptr when the network takes the texture, else the rule
    // that keeps it on xbrz2: "size" (a side outside 8..512), "colours" (not 8-bit palettized and 16 colours or fewer),
    // "alpha" (partial alpha away from the alpha-0 rim on more than 25 % of the visible texels), "font" (grey, two alpha
    // levels, more than 4 islands), "atlas" (more than 4 islands of alpha > 0, each at least 0.5 % of the area), "tiles"
    // (both wrap seams continue the picture: a repeating ground the network would put seams into).
    const char *esrganRule(const uint32_t *texels, uint32_t width, uint32_t height, bool palette8);
    // The network's 4x texels (4 width x 4 height) to `scale` x (2..4) by the area filter: each texel is the mean of the 4x
    // picture over its own footprint (no ringing, no colour outside the picture's, alpha stays in range).
    void texDownscaleArea(const uint32_t *x4, uint32_t width, uint32_t height, uint32_t scale, std::vector<uint32_t> &out);
    // The content hash the caches key on (texels as decoded, RGBA8).
    uint64_t texContentHash(const std::vector<uint32_t> &texels);
    // The disk cache's version string (the network's weights, its code, the area filter): another one is a miss.
    std::string texDiskCacheVersion();

    // The paced runner's budget (esrall-af-1202): each presented frame lets the network spend PS2X_NATIVE_TEX_PACE_MS GPU
    // ms (default: what the GPU has left, tex_pace_rate.h; 0: off, one submit a run as before), banked up to two frames' worth (a slice over the bank runs once
    // the bank is full and leaves a debt the next frames pay). A late present (its interval over 1.3 x the median of the
    // last 32 plus 1 ms) empties the bank and holds the network for 8 presents. With no present for 0.5 s (no game
    // window: the pre-bake, a pause without presents) slices run free. Called by the present thread after each present.
    void texUpscalePresented(double intervalMs);
    // The same from the Vulkan device's show thread (PS2X_FRAME_RATE_WARP_SHOWTHREAD): the interval between two of its real
    // vkQueuePresentKHR calls. While that thread runs, the presenter's own calls are hand-offs and do not feed the budget.
    void texUpscalePresentedShow(double intervalMs);
    // texbudget-1222: a paced run asked for a slice in the last 2 s, the device times its submissions for it (vk_device.cpp timingNow).
    bool texUpscaleWantsGpuTime();
    // Budget in ms per presented frame (0: the paced runner is off).
    double texUpscalePaceMs();

    struct TexUpscaleJob
    {
        bool known = false; // is it one of gs_tex_title.h? (asked once per content, whatever the class rules say)
        std::vector<uint64_t> key; // the renderer's cache key of the texture
        uint64_t tag = 0;          // which cached texture (made again under the same key: another tag)
        uint64_t version = 0;      // its GS memory write count when the pages were copied
        GSTex0Reg tex0{};
        GSTexaReg texa{};
        uint32_t width = 0, height = 0;
        uint8_t wrap = 0;
        bool ai = false;  // Esrgan: the item picture, through the network at once (the worker waits for it)
        bool esr = false; // Esrgan: the renderer's class rules took it: the texel rules, then memory, disk, the network later
        std::bitset<512> pages;
        std::vector<uint8_t> bytes; // those pages, kGsPageBytes each, in page order
        std::array<uint16_t, 512> clut{};
        std::array<uint32_t, 2> clutCbp{};
    };
    constexpr size_t kGsPageBytes = 8192u;

    struct TexUpscaleResult
    {
        std::vector<uint64_t> key;
        uint64_t tag = 0, version = 0;
        uint32_t width = 0, height = 0; // the 1x size
        uint8_t wrap = 0;
        uint8_t scale = 2; // texels per 1x texel: 2, or the store's scale for a network copy
        bool ai = false;      // a network copy
        bool upgrade = false; // a network copy that replaces the copy handed over before for this version
        bool library = false; // known: the title screen's library, not its logo
        uint8_t known = 0;    // the answer to TexUpscaleJob::known. 1: not one of them, 2: its copy, 3: it is, the copy comes later (or never)
        std::shared_ptr<const std::vector<uint32_t>> texels; // scale width x scale height RGBA8; null: not scaled (failed)
        // PS2X_NATIVE_AF_COPY (setLevels): the copy's mip levels 1.. after level 0 (`texels`), each max(1, w >> i) x
        // max(1, h >> i) of level 0's size, one after another; null: level 0 only.
        std::shared_ptr<const std::vector<uint32_t>> mips;
        uint8_t levels = 1;
        bool flatAlpha = false; // afsamp-1222, with levels: every texel of the copy has the same alpha (weighting by it changes nothing)
    };

    // The mip levels of a `width` x `height` RGBA8 copy at `scale` texels per 1x texel, by an exact 2x2 box (rounded) from
    // level 0, while a level holds at least one texel per 1x texel (4: 3 levels, 3 and 2: 2). Levels 1.. into `out`, one
    // after another; returns the level count (1: none).
    uint32_t texCopyLevels(const uint32_t *texels, uint32_t width, uint32_t height, uint32_t scale, std::vector<uint32_t> &out);

    struct TexUpscaleStats
    {
        uint64_t queued = 0, full = 0, done = 0, failed = 0, cacheHits = 0;
        uint64_t cancelled = 0;                 // jobs taken out of the queue before the worker reached them (cancel)
        size_t queueMax = 0, queueBytesMax = 0; // the most jobs / page bytes waiting at once
        uint64_t texelsIn = 0;
        double msP50 = 0, msP99 = 0, msMax = 0; // worker time per scaled texture (cache hits left out)
        size_t hostBytes = 0, hostPeak = 0;     // the content cache
        // esrgan's class: jobs, kept on xbrz2 by a texel rule, network copies from memory / disk / the network (late),
        // network failures, dropped (its queue full), the most waiting at once.
        uint64_t esrJobs = 0, esrRuled = 0, esrMemory = 0, esrDisk = 0, esrNet = 0, esrFailed = 0, esrDropped = 0;
        size_t esrQueueMax = 0;
    };

    class TexUpscaler
    {
    public:
        // hostBudget: bytes of scaled texels the content cache keeps (least recently used go first).
        // aiScale: esrgan's copies are kept at this scale (the renderer's, 2..4).
        TexUpscaler(TexUpscaleMode mode, size_t hostBudget, uint32_t aiScale = 4u);
        ~TexUpscaler();
        TexUpscaler(const TexUpscaler &) = delete;
        TexUpscaler &operator=(const TexUpscaler &) = delete;

        TexUpscaleMode mode() const { return m_mode; }
        // False when the queue is full (kMaxJobs jobs or kMaxJobBytes of pages): the job is not taken.
        bool submit(TexUpscaleJob &&job);
        // The job of this tag leaves the queue if the worker has not started it (its texture was filled again or erased).
        void cancel(uint64_t tag);
        void cancelAll();
        // Results are waiting (take() has something).
        bool ready() const { return m_ready.load(std::memory_order_acquire) != 0u; }
        // The finished results, appended to `out` (in the order they finished).
        void take(std::vector<TexUpscaleResult> &out);
        // PS2X_NATIVE_AF_COPY with anisotropic filtering: results carry their mip levels (made on the worker).
        void setLevels(bool on) { m_levels.store(on, std::memory_order_relaxed); }
        // sharpentry-1226 (kTexEntryWorkers): two more threads take jobs while this is on (made when it first is).
        void setBurst(bool on);
        // Until the queue is empty and the worker idle (PS2X_NATIVE_TEX_UPSCALE_SYNC).
        void waitIdle();
        TexUpscaleStats stats();

        static constexpr size_t kMaxJobs = 64u;
        static constexpr size_t kMaxJobBytes = 16u << 20u;

    private:
        struct CacheKey
        {
            uint64_t hash = 0;
            uint32_t width = 0, height = 0;
            uint8_t wrap = 0;
            bool operator==(const CacheKey &o) const { return hash == o.hash && width == o.width && height == o.height && wrap == o.wrap; }
        };
        struct CacheKeyHash
        {
            size_t operator()(const CacheKey &k) const { return static_cast<size_t>(k.hash ^ (static_cast<uint64_t>(k.width) << 40u) ^ (static_cast<uint64_t>(k.height) << 20u) ^ k.wrap); }
        };
        struct CacheEntry
        {
            CacheKey key;
            std::shared_ptr<const std::vector<uint32_t>> texels;
            size_t bytes = 0;
        };

        struct AiTarget // a renderer's slot that asked for a network copy
        {
            std::vector<uint64_t> key;
            uint64_t tag = 0, version = 0;
            uint8_t wrap = 0;
        };
        struct AiJob // a texture for the network thread (esrgan's class, after a miss in memory and on disk)
        {
            // Who gets the copy, the newest last. net-hold-1223: a texture loaded again while it waits is one job, not one more (the slot it was asked for
            // before is often gone); the oldest go past kMaxAiTargets.
            std::vector<AiTarget> to;
            uint64_t hash = 0;
            uint32_t width = 0, height = 0;
            bool world = false; // the world map's ground (gs_tex_world.h): hash is worldMapKey's, so every `to` has the same wrap
            bool title = false; // the title screen's (gs_tex_title.h), likewise: titleKey
            std::vector<uint32_t> texels;
            std::chrono::steady_clock::time_point asked{}; // texbudget-1222: how long the scene shows it without the network's copy
        };
        struct Urgent // the item picture: the network thread serves it before anything else, also between tiles
        {
            const uint32_t *texels = nullptr;
            uint32_t width = 0, height = 0;
            std::vector<uint32_t> *out = nullptr;
            bool done = false, ok = false;
        };

        void run(bool helper = false);
        void runAi();
        void serveUrgent(std::unique_lock<std::mutex> &lock);
        bool netScale(const uint32_t *texels, uint32_t width, uint32_t height, std::vector<uint32_t> &x4, bool urgent);
        // `border`: a world map texture (gs_tex_world.h)
        bool aiScaled(const uint32_t *texels, uint32_t width, uint32_t height, std::vector<uint32_t> &out, float &ms, const EsrganBorder *border = nullptr, bool strong = true);
        // A network copy made before (`hash`: its key's): memory, then the disk cache; null: none.
        std::shared_ptr<const std::vector<uint32_t>> fromCaches(uint64_t hash, uint32_t width, uint32_t height, const std::vector<uint32_t> &texels, bool &fromDisk);
        void work(TexUpscaleJob &job, GSMemory &memory, std::vector<uint32_t> &decoded);
        std::shared_ptr<const std::vector<uint32_t>> cached(const CacheKey &key);
        void keep(const CacheKey &key, const std::shared_ptr<const std::vector<uint32_t>> &texels);
        EsrganNet *net(); // made on the first network job (network thread only); null: xbrz2 instead
        TexDiskCache *disk(); // esrgan: PS2X_NATIVE_TEX_CACHE's folder, made on first use (either thread); null: off

        const TexUpscaleMode m_mode;
        const size_t m_hostBudget;
        const uint32_t m_aiScale;
        const bool m_world; // esrgan with worldMapOn() (gs_tex_world.h)
        const bool m_title; // esrgan with titleTexOn() (gs_tex_title.h)
        std::mutex m_cacheMutex; // m_lru / m_cache (worker and network thread)
        std::once_flag m_diskOnce;
        // The network thread (esrgan): its queue, the urgent request, whether it works now (all under m_mutex).
        std::deque<AiJob> m_aiJobs;
        size_t m_aiBytes = 0;
        Urgent *m_urgent = nullptr;
        bool m_aiBusy = false, m_aiStarted = false, m_standIn = false;
        std::chrono::steady_clock::time_point m_aiAsked{}; // of the job in work (m_aiBusy)
        double m_waitSum = 0.0, m_waitMax = 0.0, m_waitLeft = 0.0; // seconds: of the copies handed over; the oldest texture still without one at the end
        uint64_t m_waitDone = 0, m_waitOpen = 0;
        std::condition_variable m_aiWake, m_urgentDone;
        std::thread m_aiThread;
        uint64_t m_esrJobs = 0, m_esrRuled = 0, m_esrMemory = 0, m_esrDisk = 0, m_esrNet = 0, m_esrFailed = 0, m_esrDropped = 0;
        size_t m_esrQueueMax = 0;
        uint64_t m_worldMemory = 0, m_worldDisk = 0, m_worldNet = 0; // world map copies handed over
        uint64_t m_titleMade = 0, m_titleCache = 0; // the title screen's: made while playing, from memory or disk
        static constexpr size_t kMaxAiTargets = 64u;
        uint64_t m_esrJoined = 0; // requests that joined a waiting job
        static constexpr size_t kMaxAiJobs = 512u, kMaxAiBytes = 64u << 20u;
        std::mutex m_mutex;
        std::condition_variable m_wake, m_idle;
        std::deque<TexUpscaleJob> m_jobs;
        size_t m_jobBytes = 0;
        uint32_t m_busy = 0; // workers with a job
        bool m_stop = false, m_burst = false;
        std::condition_variable m_helpWake; // the helpers' own: a notify of m_wake always reaches the worker
        uint64_t m_helped = 0;
        std::atomic<bool> m_levels{false};
        void addLevels(TexUpscaleResult &r) const;

        // The in-game bake (esrgan, PS2X_NATIVE_TEX_BAKE: the disc image or a folder of its CVMs; main.cpp sets it from
        // toa.ini [Display] PrebakeWhilePlaying): a feeder thread walks the bake's scope (gs_tex_prebake.h) and hands the
        // network thread the textures not on disk. The network thread runs one only when no runtime job waits, serves
        // runtime jobs between its tiles, paces it like them (spare GPU only) and stores it on disk (no copy to the
        // renderer). A record is written whole or not at all: the game ending mid-texture leaves nothing behind.
        struct BakeJob
        {
            uint64_t hash = 0;
            uint32_t width = 0, height = 0;
            int tier = 1;
            std::string tag;
            bool world = false, title = false; // as AiJob's
            std::vector<uint32_t> texels;
        };
        std::deque<BakeJob> m_bakeJobs;
        std::condition_variable m_bakeRoom;
        std::thread m_bakeThread;
        std::string m_bakeSource;
        bool m_inBake = false; // network thread: a bake job runs (its between-tiles serves runtime jobs)
        bool m_bakeOff = false; // the network failed: no more bake jobs
        // The in-game bake waits while another process writes in the cache folder (a background bake, another game): its
        // job goes back to the queue's front and the network thread tries the writer lock every kBakeWriterRetryMs.
        static constexpr uint32_t kBakeWriterRetryMs = 2000u;
        bool m_bakeWaitWriter = false;
        // esrall-af-1202 round 3: worker time of a copy's disk read (pack segment read + checksum) and of its AF levels
        mutable std::atomic<uint64_t> m_levelsUs{0}, m_levelsMaxUs{0}, m_levelsN{0};
        uint64_t m_diskUs = 0, m_diskMaxUs = 0, m_diskN = 0;
        uint64_t m_bakeWriterWaits = 0, m_esrCut = 0; // waits begun; runtime network jobs cut by the game's end (not failures)
        uint64_t m_bakeStored = 0, m_bakeFailed = 0;
        std::atomic<uint64_t> m_bakeSkipped{0};
        int m_bakeEnd = 0; // feeder: 1 walked the scope, 2 a tier reached its share of the cap
        void runBake();
        void serveAiJob(std::unique_lock<std::mutex> &lock);
        void bakeOne(BakeJob &job);
        std::atomic<bool> m_stopping{false}; // the paced runner's waits end at once (set before m_stop's joins)
        std::vector<TexUpscaleResult> m_results;
        std::atomic<uint32_t> m_ready{0};
        // Worker only, except the counts (under m_mutex).
        std::list<CacheEntry> m_lru; // front: most recently used
        std::unordered_map<CacheKey, std::list<CacheEntry>::iterator, CacheKeyHash> m_cache;
        size_t m_hostBytes = 0, m_hostPeak = 0;
        std::unique_ptr<EsrganNet> m_net;
        std::unique_ptr<TexDiskCache> m_disk;
        bool m_netTried = false;
        bool m_netFailed = false;     // the one failure line is out
        uint32_t m_netScaled = 0u;    // pictures the network scaled (the first one is logged)
        std::vector<float> m_netMs;   // network thread: ms per texture the network scaled (capped), summed up at exit
        uint64_t m_queued = 0, m_full = 0, m_done = 0, m_failed = 0, m_cacheHits = 0, m_texelsIn = 0, m_cancelled = 0;
        size_t m_queueMax = 0, m_queueBytesMax = 0;
        std::vector<float> m_ms; // ring of the latest kMsKept worker times
        size_t m_msNext = 0;
        float m_msMax = 0;
        static constexpr size_t kMsKept = 4096u;
        std::vector<std::thread> m_helpers;
        std::thread m_thread; // last: started when the rest is set up
    };
}
