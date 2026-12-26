// The picture of a save (sf-thumb): see save_thumb.h. The hook is a wrapper of the game's "open a menu scene" function,
// sub_00341180 (found with guest-watch + Ghidra, N/sf-thumb-hook-1117.md): it runs the original unchanged and only reads
// guest memory and takes one GS frame before it; no guest state or timing changes, so the game's output stays the same.
#include "save_thumb.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_fast_forward.h"
#include "runtime/ps2_save_state.h"
#include "ps2x/iop/toasave.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

void sub_00341180_0x341180(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

namespace toa::save_thumb
{
namespace
{
    constexpr uint32_t kEntry = TOA_A(0x341180u);       // open a menu scene (a0 = the menu manager, a1 = the scene, ...)
    constexpr uint32_t kMenuManager = TOA_A(0x638A00u); // the camp menu's manager (also used by the shops and the other menus)
    // manager + this: the scene that is open (0 = no menu yet: the first open)
#ifdef TOA_REGION_JP
    constexpr uint32_t kScene = 0x11C80u;
#else
    constexpr uint32_t kScene = 0x118B0u;
#endif
    constexpr uint32_t kWidth = 320u;
    constexpr uint32_t kHeight = 224u;

    PS2Runtime *g_runtime = nullptr;

    // RGBA8 of any size -> 320x224 RGB, each target pixel the average of the source block it covers.
    bool reduce(const std::vector<uint8_t> &rgba, uint32_t width, uint32_t height, ps2x::toasave::picture::Frame &out)
    {
        if (width == 0u || height == 0u || rgba.size() < size_t{width} * height * 4u)
            return false;
        out.width = kWidth;
        out.height = kHeight;
        out.rgb.assign(size_t{kWidth} * kHeight * 3u, 0u);
        for (uint32_t y = 0; y < kHeight; ++y)
        {
            const uint32_t y0 = static_cast<uint32_t>(uint64_t{y} * height / kHeight);
            const uint32_t y1 = std::max(y0 + 1u, static_cast<uint32_t>(uint64_t{y + 1u} * height / kHeight));
            for (uint32_t x = 0; x < kWidth; ++x)
            {
                const uint32_t x0 = static_cast<uint32_t>(uint64_t{x} * width / kWidth);
                const uint32_t x1 = std::max(x0 + 1u, static_cast<uint32_t>(uint64_t{x + 1u} * width / kWidth));
                uint32_t sum[3] = {0u, 0u, 0u};
                for (uint32_t sy = y0; sy < y1 && sy < height; ++sy)
                    for (uint32_t sx = x0; sx < x1 && sx < width; ++sx)
                    {
                        const uint8_t *p = rgba.data() + (size_t{sy} * width + sx) * 4u;
                        sum[0] += p[0];
                        sum[1] += p[1];
                        sum[2] += p[2];
                    }
                const uint32_t count = (std::min(y1, height) - y0) * (std::min(x1, width) - x0);
                uint8_t *dst = out.rgb.data() + (size_t{y} * kWidth + x) * 3u;
                for (int c = 0; c < 3; ++c)
                    dst[c] = static_cast<uint8_t>(count ? (sum[c] + count / 2u) / count : 0u);
            }
        }
        return true;
    }

    // The screen as RGBA8 and the state-load count it belongs to. The GS call is the only part that runs on the thread that asks.
    struct Raw
    {
        std::vector<uint8_t> rgba;
        uint32_t width = 0u;
        uint32_t height = 0u;
        uint64_t epoch = 0u;
    };

    // What the EE thread takes at the menu open: the VRAM copy and the display request; the decode into RGBA is the worker's.
    struct Snapshot
    {
        GS::DisplayCapture capture;
        uint64_t epoch = 0u;
    };

    bool grab(Raw &raw)
    {
        if (!g_runtime)
            return false;
        raw.epoch = ps2x::savestate::loadCount();
        return g_runtime->gs().captureDisplayRgba(raw.rgba, raw.width, raw.height);
    }

    // The fallback at a commit (the IOP thread already waits for the write): grab, reduce, return.
    bool captureNow(ps2x::toasave::picture::Frame &frame)
    {
        Raw raw;
        if (!grab(raw) || !reduce(raw.rgba, raw.width, raw.height, frame))
            return false;
        frame.epoch = raw.epoch;
        return true;
    }

    // The reduction runs off the EE thread: the hook hands the grabbed screen over (the newest wins) and goes on.
    class Worker
    {
    public:
        Worker() : m_thread([this] { run(); }) { m_thread.detach(); }
        void post(Snapshot raw)
        {
            {
                std::lock_guard<std::mutex> guard(m_mutex);
                m_job = std::move(raw);
            }
            m_wake.notify_one();
        }

    private:
        void run()
        {
            for (;;)
            {
                Snapshot job;
                {
                    std::unique_lock<std::mutex> lock(m_mutex);
                    m_wake.wait(lock, [this] { return m_job.has_value(); });
                    job = std::move(*m_job);
                    m_job.reset();
                }
                Raw raw;
                raw.epoch = job.epoch;
                ps2x::toasave::picture::Frame frame;
                if (GS::decodeDisplay(job.capture, raw.rgba, raw.width, raw.height) && reduce(raw.rgba, raw.width, raw.height, frame))
                {
                    frame.epoch = raw.epoch;
                    ps2x::toasave::picture::setPending(std::move(frame));
                }
            }
        }
        std::mutex m_mutex;
        std::condition_variable m_wake;
        std::optional<Snapshot> m_job;
        std::thread m_thread;
    };
    std::atomic<double> g_gsQueueMs{0.0}, g_gsWorkMs{0.0}; // the last finished capture on the GS thread
    std::atomic<uint32_t> g_skipped{0u};                    // opens whose marker was not queued (the GS queue was busy or full)
    Worker *g_worker = nullptr; // never destroyed: the process ends with it blocked in wait()

    void capture(const char *what)
    {
        const auto begin = std::chrono::steady_clock::now();
        // The EE only queues a marker into the GS stream (no Flush, no Sync): the GS thread copies the screen as it stands
        // before the menu's first draw, and the worker decodes it.
        // A cutscene skip drops the draws: the screen is old then, so the frame gets an epoch that never matches (not used).
        const uint64_t epoch = ps2x::ff::discardDraws() ? ~uint64_t{0} : ps2x::savestate::loadCount();
        const bool queued = g_runtime->gs().requestDisplayCapture(
            [epoch](GS::DisplayCapture &&capture)
            {
                g_gsQueueMs.store(capture.queueMs, std::memory_order_relaxed);
                g_gsWorkMs.store(capture.workMs, std::memory_order_relaxed);
                Snapshot snap;
                snap.capture = std::move(capture);
                snap.epoch = epoch;
                if (g_worker)
                    g_worker->post(std::move(snap));
            });
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
        if (!queued)
            g_skipped.fetch_add(1u, std::memory_order_relaxed);
        std::fprintf(stderr, "[save-thumb] %s: capture %s, %.3f ms on the EE thread (GS thread of the previous open: %.2f ms queued, %.2f ms work)\n", what,
                     queued ? "queued in the GS stream" : "skipped (the GS state lock or queue is busy: the EE never waits; a save made now has no kept frame)", ms,
                     g_gsQueueMs.load(std::memory_order_relaxed), g_gsWorkMs.load(std::memory_order_relaxed));
        if (!queued)
            std::fprintf(stderr, "[save-thumb] %u open(s) skipped so far\n", g_skipped.load(std::memory_order_relaxed));
    }

    void handler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        // A resume inside the function (a state saved there) is not an open: only a call at the entry is looked at.
        if (ctx->pc == kEntry && GPR_U32(ctx, 4) == kMenuManager && READ32(ADD32(kMenuManager, kScene)) == 0u) [[unlikely]]
        {
            capture("menu opened");
        }
        sub_00341180_0x341180(rdram, ctx, runtime);
    }
} // namespace

void captureForSave()
{
    if (g_runtime)
        capture("autosave");
}

void install(PS2Runtime &runtime)
{
    if (!ps2x::toasave::picture::enabled() || !ps2x::toasave::enabled())
        return;
    g_runtime = &runtime;
    g_worker = new Worker();
    ps2x::toasave::picture::setEpoch([] { return static_cast<uint64_t>(ps2x::savestate::loadCount()); });
    ps2x::toasave::picture::setSource([](ps2x::toasave::picture::Frame &frame) { return captureNow(frame); });
    const bool bound = runtime.replaceFunction(kEntry, &handler);
    std::fprintf(stderr, "[save-thumb] the picture of a save: 320x224 at the menu open (sub_00341180)%s\n", bound ? "" : " (NOT bound)");
}
} // namespace toa::save_thumb
