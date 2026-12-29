#pragma once
// PS2X_NATIVE_FRAME_TIMING=1 (native-hfps R0, default off, measurement only): the native back end's frame timing line
// (gs_native_backend.cpp) and the GPU time of the device's submissions, from a timestamp query pair around each
// submission (Vulkan: vk_device.cpp; Direct3D 12 has none, native-dx12 is frozen: GPU column "no device"). The device adds what it read here once a
// submission's fence is done; the back end takes the sums at its field ends. One instance for the process (a static in
// an inline function); atomics, since PS2X_NATIVE_RENDER_THREAD=1 moves the device calls to another thread.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>

#include "thread_cpu.h" // Windows headers and __rdtsc

namespace toa::render
{
    inline bool nativeFrameTimingOn()
    {
        static const bool on = [] {
            const char *v = std::getenv("PS2X_NATIVE_FRAME_TIMING");
            return v && *v >= '1' && *v <= '5';
        }();
        return on;
    }

    // PS2X_NATIVE_FRAME_TIMING=2 (native-hfps R0c, Vulkan device only): the R0b timing plus the time of the device's own
    // call classes. =3 (R0d) adds classes of the GS renderer's per-draw paths; =4 is =3 with the class timers switched on and
    // off in alternate print windows (the observer proof: adjacent windows' exact totals). Exact, no sampling: each class
    // entry reads one clock (the TSC on Windows, steady_clock ns elsewhere), about 10-25 ns. Exclusive: a class that is
    // entered inside another one takes its time from it, so the classes add up to the time spent inside them with nothing
    // counted twice. The classes need the device and the renderer on one thread: off with PS2X_NATIVE_RENDER_THREAD=1.
    inline int nativeFrameTimingMode()
    {
        static const int mode = [] {
            const char *v = std::getenv("PS2X_NATIVE_FRAME_TIMING");
            const int m = v && *v >= '1' && *v <= '5' && v[1] == '\0' ? *v - '0' : 0;
            const char *rt = std::getenv("PS2X_NATIVE_RENDER_THREAD");
            return m >= 2 && rt && *rt == '1' ? 1 : m;
        }();
        return mode;
    }

    inline bool nativeDeviceClassesOn() { return nativeFrameTimingMode() >= 2 && nativeFrameTimingMode() <= 4; }
    inline bool nativeRendererClassesOn() { return nativeFrameTimingMode() == 3 || nativeFrameTimingMode() == 4; }
    // =5 (native-hfps R0e, Vulkan device only): the R0b timing plus the GPU time of each recorded op kind (DeviceCounters::Op) inside a
    // flight, from timestamps written where an op starts recording (no CPU class timers: they stay off), and the present submissions
    // apart from the flights'. Measurement only.
    inline bool nativeGpuKindsOn() { return nativeFrameTimingMode() == 5; }

    inline int64_t classClockNow()
    {
#ifdef _WIN32
        return static_cast<int64_t>(__rdtsc());
#else
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
#endif
    }

    struct NativeDeviceClasses
    {
        enum Class : int
        {
            Draw,         // draw(): binds, push constants, the vkCmdDraw, the vertex copy (the rest of draw below)
            Pipeline,     // pipeline(): the cache lookup
            PipelineMake, // vkCreateGraphicsPipelines
            Vertices,     // beginVertices / endVertices
            Scope,        // beginFrame, endFrame, startRecording (rendering scopes)
            Access,       // access(): ordering of images and GS memory for an op (barriers and batch flushes below)
            Barrier,      // barrier(), order(), settle()
            Flush,        // flushPending(): the batched copies and decodes
            Upload,       // stage(), upload() (nested entries of this class count each)
            DescriptorSet,// allocateSet(), frameSet()
            Submit,       // submit(): record end, vkQueueSubmit, the flight swap (retire and garbage below)
            Retire,       // retire(): fence status and cleanup of a flight
            FenceWait,    // the fence status check and the wait for a fence (a flight's, in retire)
            Timestamps,   // readTiming(): the GPU timestamp query read
            Recycle,      // retire's reuse of a flight: staging frees, upload arena reset, descriptor pool resets
            Garbage,      // the deferred frees
            CreateTexture,
            CreateTarget,
            CreateBuffer,
            WriteTarget,
            Copy,         // copyTargetToTexture
            GsWrite,
            GsRead,
            GsOp,
            GsMerge,
            Readback,
            Present,      // present, presentMerged (not part of the back end's device time)
            RenderFlush,  // R0d, GSRenderer::flush(): a draw's issue (vertex span, scissor, dirty marks; the scope and the device below)
            RenderBind,   // GSRenderer::bind(): the state of a new draw (target lookup, syncs and the texture below)
            RenderTexture,// prepareTexture, texture, refillTexture, texelSources, loadClut: texture and CLUT resolution
            RenderSync,   // sync, store, fetch, flushMasked, uploadMirror, mirrorPass, writePages...: GS memory against the targets
            RenderScope,  // open, close, closeUnless, drop, trim, end: rendering scopes and targets
            Count
        };
        std::atomic<uint64_t> ticks[Count] = {};
        std::atomic<uint64_t> calls[Count] = {};
    };

    inline NativeDeviceClasses &nativeDeviceClasses()
    {
        static NativeDeviceClasses c;
        return c;
    }

    // The thread's current class and when its clock last started; one per device (its calls come from one thread at a
    // time). Single writer: the sums are published with plain load + store, not read-modify-write.
    struct ClassClock
    {
        NativeDeviceClasses *sink = nullptr;
        int cur = -1;
        int64_t from = 0;
        bool enabled = true; // =4 switches it per print window; a scope entered while on is closed in order either way
    };

    // The one clock of the process (the device and the renderer share it, so their classes nest exclusively), null when the
    // mode is below 2.
    inline ClassClock *nativeClassClock()
    {
        static ClassClock clock = [] {
            ClassClock c;
            c.sink = &nativeDeviceClasses();
            return c;
        }();
        return nativeDeviceClassesOn() ? &clock : nullptr;
    }

    inline ClassClock *nativeClassClockR() { return nativeRendererClassesOn() ? nativeClassClock() : nullptr; }

    struct ClassScope
    {
        ClassClock *c;
        int prev = -1;
        ClassScope(ClassClock *clock, int cls) : c(clock)
        {
            if (!c || !c->enabled)
            {
                c = nullptr;
                return;
            }
            const int64_t now = classClockNow();
            if (c->cur >= 0)
                add(c->cur, now - c->from);
            prev = c->cur;
            c->cur = cls;
            c->from = now;
            auto &n = c->sink->calls[cls];
            n.store(n.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
        }
        ~ClassScope()
        {
            if (!c)
                return;
            const int64_t now = classClockNow();
            add(c->cur, now - c->from);
            c->cur = prev;
            c->from = now;
        }
        ClassScope(const ClassScope &) = delete;
        ClassScope &operator=(const ClassScope &) = delete;

    private:
        void add(int cls, int64_t ticks)
        {
            if (ticks <= 0)
                return;
            auto &t = c->sink->ticks[cls];
            t.store(t.load(std::memory_order_relaxed) + static_cast<uint64_t>(ticks), std::memory_order_relaxed);
        }
    };

    struct NativeGpuTiming
    {
        std::atomic<uint64_t> ns{0};          // GPU time of the timed submissions read so far
        std::atomic<uint64_t> timed{0};       // submissions whose pair was read
        std::atomic<uint64_t> untimed{0};     // submissions whose pair could not be read (counted, not added)
        std::atomic<uint64_t> submitCpuNs{0}; // the device's own CPU time in its frame submissions (flush, submit, retire)
        std::atomic<uint64_t> submits{0};     // those submissions
        std::atomic<bool> wantShadows{false}; // PS2X_NATIVE_SHADOWS: the shadows' guard reads ns: stamps on
        std::atomic<int> state{0};            // 0 no device yet, 1 timestamps on, 2 not supported (no GPU numbers)
        // =5 (R0e): the timed submissions split. flightNs / presentNs: the GPU time of flight submissions and of present submissions
        // (their sum is ns). kindNs / kindSegs: inside flights, the time from one op's first stamp to the next stamp, by
        // DeviceCounters::Op (index kGpuKindStart: from the submission's start stamp to the first op's stamp, which holds the staged
        // uploads), and the number of segments. stampOverflow: ops that found the flight's stamps full (their time joins the previous one).
        static constexpr int kGpuKinds = 16;
        static constexpr int kGpuKindStart = 15;
        std::atomic<uint64_t> flightNs{0};
        std::atomic<uint64_t> presentNs{0};
        std::atomic<uint64_t> kindNs[kGpuKinds] = {};
        std::atomic<uint64_t> kindSegs[kGpuKinds] = {};
        std::atomic<uint64_t> stampOverflow{0};
        // nft-warp: flightNs / presentNs and their submission counts are kept with the stamps-only timestamps too (no CPU observer): the frame-rate
        // wrapper's log line reads the GPU ms of the flights (the real field, plus the warp keep) and of the present submissions (a warp show) from them.
        std::atomic<uint64_t> flightCount{0}, presentCount{0};
        // nft-warp (PS2X_WARP_STAMPS=1): inside the flights, the time of the warp keep's stages: 0 merge into the ring, 1 luma, 2 flow 1, 3 flow 2, 4 flow filter.
        std::atomic<uint64_t> warpNs[8] = {};
        std::atomic<uint64_t> warpSegs[8] = {};
        // L1 (PS2X_NATIVE_SUBMIT_CHUNK_MS; the measure also with PS2X_WARP_STAMPS=1, knob off: the reference). chunkMode 1: chunks on with the
        // flush-to-end measure (the late-show policy reads postNs / postCount then). postNs / postCount / postHist (0.5 ms bins) / postMaxNs
        // (since the last line): a field's flush (the present's or the warp keep's submission) from its vkQueueSubmit to its end on the GPU,
        // the work the chunks before it left queued included. chunkNs / chunkCount: the timed chunk submissions' own GPU time. chunkSubmits:
        // chunk submissions made; chunkBusy: chunk points passed (once per submission) because another seat was still on the GPU.
        // The tail: leadNs / leadCount: from a field's last chunk submission to its flush's (host clock), flushes with a chunk before them;
        // flushNoChunk: flushes without one; flushSpanNs / flushSpanCount: the flush's own GPU time (its first to its last stamp).
        static constexpr int kPostBins = 64;
        std::atomic<int> chunkMode{0};
        std::atomic<uint64_t> postNs{0}, postCount{0}, postMaxNs{0}, chunkNs{0}, chunkCount{0}, chunkSubmits{0}, chunkBusy{0};
        std::atomic<uint64_t> leadNs{0}, leadCount{0}, flushNoChunk{0}, flushSpanNs{0}, flushSpanCount{0};
        std::atomic<uint32_t> postHist[kPostBins] = {};
    };

    inline NativeGpuTiming &nativeGpuTiming()
    {
        static NativeGpuTiming t;
        return t;
    }

    // The field's map now, for the light of the characters' shadows (gs_shadow.h): the game thread writes it once a tick, the GS thread reads it.
    inline std::atomic<uint32_t> &shadowMapNumber()
    {
        static std::atomic<uint32_t> number{0};
        return number;
    }
}
