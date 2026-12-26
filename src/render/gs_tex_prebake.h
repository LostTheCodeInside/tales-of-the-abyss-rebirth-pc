// toa --prebake-textures: the network's copies of the disc's textures made ahead of play into the disk cache
// (gs_tex_cache.h), so the game finds them on disk instead of waiting for the network. Tier 1 (skits, characters,
// events, fields) is pinned; tier 2 (battles, then the common archive) goes into the cache's evictable part, up to 90 %
// of the cap, where pictures made while playing push it out least recently used first.
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace toa::render
{
    struct DiscTexture;
    class TexDiskCache;

    // The stop handshake of a helper thread that makes a handle (the background bake's tray window) and then waits for a
    // close request (esrall-af-1202: a bake that ended before the tray's window existed posted no WM_CLOSE and joined the
    // tray thread forever). The thread calls ready(handle) once the handle exists: false means stop() came first, so the
    // thread closes it itself. stop() returns the handle to send the close request to, or 0 when the thread had none yet
    // (it then sees the stop in ready()). Sequentially consistent: one of the two always sees the other.
    class PrebakeStopLatch
    {
    public:
        bool ready(intptr_t handle)
        {
            m_handle.store(handle);
            return !m_quit.load();
        }
        intptr_t stop()
        {
            m_quit.store(true);
            return m_handle.load();
        }

    private:
        std::atomic<bool> m_quit{false};
        std::atomic<intptr_t> m_handle{0};
    };

    // The bake's scope (also the game's in-game bake, gs_tex_upscale.cpp): a tier's archives in order (1: SE NPC EV FIELD,
    // pinned; 2: BTL ROOT, evictable up to kPrebakeTier2Percent of the cap), and whether a texture is in it (8..512 both
    // ways, not a font's name, esrgan's texel rules as at run time).
    std::vector<std::string> prebakeTierCvms(int tier);
    bool prebakeInScope(const DiscTexture &t, uint32_t width, uint32_t height);
    // Is the texture made ahead of play, and under which key? The world map's ground (gs_tex_world.h, with `worldOn`) is, whatever the rules say: `world`, its own
    // key. Both bakes make it first, pinned and counted with tier 1.
    bool prebakeKey(const DiscTexture &t, uint32_t width, uint32_t height, bool worldOn, uint64_t &hash, bool &world, bool titleOn = false, bool *title = nullptr);
    // What both bakes make before anything else, as forEachDiscTexture takes it: the title's logo (gs_tex_title.h), the world map's ground.
    std::vector<std::string> prebakeFirstFiles(bool titleOn, bool worldOn);
    constexpr uint64_t kPrebakeTier2Percent = 90u;
    // How far the pinned files may grow: their share of the cap (TexDiskCache::pinnedCap) and, with `worldOn`, the world map's ground on top of it: a cache that the first
    // tier just filled (3 GB at Scale 4) still takes it all. At most kPrebakeGroundPercent of the cap, so they stay under kPinnedOverPercent, where a start makes room again.
    constexpr uint64_t kPrebakeGroundPercent = 8u;
    uint64_t prebakePinnedLimit(const TexDiskCache &disk, uint32_t scale, bool worldOn);
    // "TO7SE.CVM" -> "SE": the pinned pack's tag.
    std::string prebakeTag(const std::string &cvm);
    struct PrebakeOptions
    {
        std::string iso;      // the game's disc image (UTF-8): the textures are read from its CVMs
        std::string cache;    // the disk cache folder (the game's PS2X_NATIVE_TEX_CACHE)
        std::string weights;  // the network (.toaesr)
        uint64_t capBytes = 2048ull << 20u; // the cache's cap: pinned files stop at TexDiskCache::kPinnedPercent of it
        uint32_t scale = 2u;  // the store's scale: the play Scale, 2..4
        // --background: the launcher closed and the bake goes on alone (Windows: a tray icon). It pauses while the game
        // runs or the machine is on battery (the network's GPU memory freed) and resumes after, instead of ending.
        bool background = false;
    };

    // Exit codes. Done: every texture of the scope is on disk. CapReached: the pinned files reached the cap (what fits is
    // there). GameRunning: the game started (a later run resumes). NoNetwork: no GPU the network runs on.
    enum PrebakeExit : int
    {
        PrebakeDone = 0,
        PrebakeError = 1,
        PrebakeCapReached = 3,
        PrebakeGameRunning = 4,
        PrebakeNoNetwork = 5,
        PrebakeRunning = 6, // another bake of this cache folder runs (one at a time)
        PrebakeStopped = 7, // Stop (the tray's menu or <cache>/prebake-control.txt): a later run resumes
    };

    // The bake's state for a launcher that did not start it: <cache>/prebake-progress.txt, replaced whole on each change:
    // "state=<running|paused-game|paused-battery|paused-user|ended> pid=<n>" and then the run's last start, scope,
    // progress and end lines. <cache>/prebake-control.txt holding "pause" or "stop" pauses or stops a running bake.
    constexpr const char *kPrebakeProgressFile = "prebake-progress.txt";
    constexpr const char *kPrebakeControlFile = "prebake-control.txt";

    // Runs the bake at a low priority: the world map's ground, tier 1 in the order SE, NPC, EV, FIELD, then tier 2 (BTL, ROOT); the ones on disk
    // already are skipped (a stopped bake resumes), pinned packs of another scale are unpinned first. Progress goes to
    // stdout as "prebake <event> key=value ..." lines (one per texture at most every 250 ms), details to stderr.
    int prebakeTextures(const PrebakeOptions &options);

    // The game holds <cache>/game.lock while it runs; a bake checks it before each texture and between the network's tiles
    // and ends at once when it is held. The operating system drops the lock with the process, also after a crash.
    class TexCacheGameLock
    {
    public:
        explicit TexCacheGameLock(const std::string &cache); // takes the lock, shared (waits only while a bake checks it)
        ~TexCacheGameLock();
        TexCacheGameLock(const TexCacheGameLock &) = delete;
        TexCacheGameLock &operator=(const TexCacheGameLock &) = delete;

    private:
        intptr_t m_handle = -1;
    };
}
