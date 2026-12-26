#include "runtime/vu_load.h"
#include "runtime/ps2_async_vif.h"
#include "runtime/ps2_memory.h"
#include "runtime/ee_scheduler.h"
#include "runtime/ps2_fast_forward.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/gs/gs_frontend.h"
#include "ThreadPriority.h"
#include "ThreadNaming.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <algorithm>
#include <array>
#include <map>
#include <unordered_map>
#include <xmmintrin.h>
#if defined(__linux__)
#include <dlfcn.h>
#include <execinfo.h>
#include <pthread.h>
#include <time.h>
#elif defined(_WIN32)
// ThreadNaming.h declares its own HANDLE/HMODULE/GetProcAddress, which clash with <windows.h>, so the few kernel32
// calls the thread CPU column needs are declared here the same way.
extern "C"
{
    struct Ps2xFileTime
    {
        unsigned long dwLowDateTime;
        unsigned long dwHighDateTime;
    };
    __declspec(dllimport) HANDLE WINAPI GetCurrentProcess(void);
    __declspec(dllimport) int WINAPI DuplicateHandle(HANDLE, HANDLE, HANDLE, HANDLE *, unsigned long, int, unsigned long);
    __declspec(dllimport) int WINAPI CloseHandle(HANDLE);
    __declspec(dllimport) int WINAPI GetThreadTimes(HANDLE, Ps2xFileTime *, Ps2xFileTime *, Ps2xFileTime *, Ps2xFileTime *);
    __declspec(dllimport) int WINAPI QueryThreadCycleTime(HANDLE, unsigned long long *);
}
#endif

void ps2xGsReleaseStall();
bool ps2xGsStallNeedsRelease();
bool ps2xStateRequestPending();           // ps2_save_state.cpp
uint64_t ps2xGsChunksExecuted();          // gs/gs_threaded_backend.cpp
void ps2xWakeEeForGsInterrupt() noexcept; // Kernel/EeScheduler.cpp
void ps2xRequestEeCheckpoint() noexcept;  // Kernel/EeScheduler.cpp
extern thread_local int g_gsTracePath; // gs_frontend.cpp

namespace ps2x::asyncvif
{
    namespace
    {
        constexpr size_t kMaxQueuedJobs = 64u;

        // PS2X_MTVU_POOL=1 (gc-vu-a, default 0): the job buffers and GIF chunks are kept instead of freed. Without it
        // a job that carries one more buffer than was taken (a VIF1 FIFO write next to the frame's DMA chain) makes
        // the worker free the chain's buffer (4.5 MB in Grand Chokmah) and the EE allocate it again, every job, and
        // the GIF stage frees most 256 KB chunks the worker then allocates anew (about 1400 a second there): on
        // Windows each is a commit / decommit (NtFreeVirtualMemory) plus the page faults of the first write.
        bool poolEnabled()
        {
            static const bool enabled = [] { const char *v = std::getenv("PS2X_MTVU_POOL"); return v && *v == '1'; }();
            return enabled;
        }
        constexpr size_t kPoolBuffers = 32u;
        constexpr size_t kPoolMinBytes = 4096u;   // smaller buffers are not worth a slot
        constexpr size_t kPoolGifChunks = 128u;   // 8 without the knob
        constexpr size_t kMaxQueuedGifBytes = 8u * 1024u * 1024u;

        struct Job
        {
            std::vector<Item> items;
            uint32_t mxcsr = 0u;
            uint32_t fbrst = 0u;
            // PS2X_MTVU_QUEUE_ANSWER: the VIF1 state scanVif1 expects after this job; the worker checks it.
            bool shadowCheck = false;
            bool shadowPath3Masked = false;
            uint32_t shadowCycle = 0u;
            uint64_t seq = 0u; // its number in s_kicks
        };

        // PS2X_MTVU_QUEUE_ANSWER: the part of the VIF1 state the EE can read back (GIF_STAT.M3P), plus what it takes
        // to find the commands (STCYCL, for UNPACK lengths), as it is once every queued job has run. EE thread only.
        struct Vif1Shadow
        {
            uint32_t cycle = 0u;
            bool path3Masked = false;
        };
        Vif1Shadow s_shadow;
        std::atomic<bool> s_shadowBroken{false}; // a job left another state than scanVif1 said: back to syncing

        // Walks one VIF1 item like PS2Memory::processVIF1Data (ps2_vif1_interpreter.cpp) does, without running it:
        // each item starts on a command, and the command lengths and the cases that end the item early are the
        // interpreter's. Only STCYCL and MSKPATH3 change `shadow`. A change to the interpreter's lengths that is not
        // made here shows up as "[mtvu] VIF1 scan out of step" (run() checks every job) and turns the GIF_STAT answer
        // back into a wait.
        // From the command at <pos>; returns where the first command starts that does not fit in <size> (the state is as
        // before that one), so a stream that is still growing can go on from there.
        uint32_t scanVif1(const uint8_t *data, uint32_t size, Vif1Shadow &shadow, uint32_t pos = 0u)
        {
            uint32_t start = pos;
            while (pos + 4u <= size)
            {
                start = pos;
                uint32_t cmd;
                std::memcpy(&cmd, data + pos, sizeof(cmd));
                pos += 4u;
                const uint32_t opcode = (cmd >> 24) & 0x7Fu;
                const uint32_t num = (cmd >> 16) & 0xFFu;
                const uint32_t imm = cmd & 0xFFFFu;
                switch (opcode)
                {
                case 0x01u: // STCYCL
                    shadow.cycle = imm;
                    continue;
                case 0x06u: // MSKPATH3
                    shadow.path3Masked = (imm & 0x8000u) != 0u;
                    continue;
                case 0x20u: // STMASK
                    if (pos + 4u > size)
                        return start;
                    pos += 4u;
                    continue;
                case 0x30u: // STROW
                case 0x31u: // STCOL
                    if (pos + 16u > size)
                        return start;
                    pos += 16u;
                    continue;
                case 0x4Au: // MPG
                    pos += (num == 0u ? 256u : num) * 8u;
                    if (pos > size)
                        return start;
                    continue;
                case 0x50u: // DIRECT
                case 0x51u: // DIRECTHL
                {
                    const uint32_t qwords = imm == 0u ? 65536u : imm;
                    if (qwords > (size - pos) / 16u)
                        return start; // cut short: the interpreter sends what is there and ends the item
                    pos += qwords * 16u;
                    continue;
                }
                default:
                    break;
                }
                if ((opcode & 0x60u) != 0x60u)
                    continue; // a one-word command (NOP, OFFSET, BASE, ITOP, STMOD, MARK, FLUSH*, MSCAL*, MSCNT, unknown)
                // UNPACK: the vectors read from the stream (CL < WL writes some from the row/column registers).
                const uint32_t vn = (opcode >> 2) & 3u;
                const uint32_t vl = opcode & 3u;
                const uint32_t bitsPerComponent = vl == 0u ? 32u : vl == 1u ? 16u : vl == 2u ? 8u : (vn == 3u ? 4u : 16u);
                const uint32_t bitsPerVector = (vl == 3u && vn == 3u) ? 16u : (vn + 1u) * bitsPerComponent;
                const uint32_t bytesPerVector = (bitsPerVector + 7u) / 8u;
                const uint32_t written = num == 0u ? 256u : num;
                const uint32_t cl = std::max<uint32_t>(shadow.cycle & 0xFFu, 1u);
                const uint32_t wl = std::max<uint32_t>((shadow.cycle >> 8) & 0xFFu, 1u);
                const uint32_t read = cl < wl ? (written / wl) * cl + std::min(written % wl, cl) : written;
                pos += (read * bytesPerVector + 3u) & ~3u;
                if (pos > size)
                    return start;
            }
            return pos;
        }

        // scanAheadBegin / scanAhead: how far the chain being put together has been read, and the states before and there.
        struct ScanAhead
        {
            const uint8_t *data = nullptr;
            uint32_t pos = 0u, size = 0u;
            Vif1Shadow from, at;
        };
        ScanAhead s_ahead;
        constexpr uint32_t kScanAheadBytes = 8u * 1024u; // read in pieces of this size: they are still in the first cache

        struct GifPacketRef
        {
            uint32_t offset = 0u;
            uint32_t size = 0u;
            uint32_t mxcsr = 0u;
            int path = -1; // GIF path that produced it (g_gsTracePath), for PS2X_GS_TRACE and PS2X_MTVU_TRACE
        };

        struct GifChunk
        {
            std::vector<uint8_t> data;
            std::vector<GifPacketRef> packets;
            uint64_t completesJob = 0u; // PS2X_MTVU_DMA_END: once this chunk is processed, jobs 1..n have their GIF output done
        };

        struct GifStage
        {
            std::mutex mutex;
            std::condition_variable workCv;
            std::condition_variable idleCv;
            std::deque<GifChunk> chunks;
            std::vector<GifChunk> spare;
            size_t queuedBytes = 0u;
            bool busy = false;
            bool stop = false;
            GifChunk current;
            uint64_t inFlightCompletes = 0u; // completesJob for the work running now (the queue was empty at the job's end)
            std::thread thread;
        };

        constexpr size_t kGifChunkBytes = 256u * 1024u;

        // PS2X_GS_FLIP_INBAND: a display register write in the GIF stream (GifPacketRef::path), 24 bytes: gsdisp
        // index, value, the EE's time at the write (steady clock, ns), the sequence number of the job that carries it.
        constexpr int kPrivPath = -2;
        std::atomic<uint64_t> s_inbandQueued{0u};  // EE thread
        std::atomic<uint64_t> s_inbandApplied{0u}; // GIF stage thread
        std::atomic<uint64_t> s_inbandOrderErrors{0u};
        // GIF packets the GIF stage has passed on (written by the GIF stage thread only, so a plain load + store): the
        // progress settleInband watches inside a chunk, e.g. while the GS thread takes the packets slowly.
        std::atomic<uint64_t> s_gifPacketsPassed{0u};

        // PS2X_MTVU_DMA_END: jobs 1..n have their GIF output processed (n <= s_jobsDone). A deferred VIF1 DMA end is
        // delivered once its job is here, so the game's DMA-end handler (0x1A37D8), which polls VIF1_STAT and GIF_STAT
        // until idle, finds the GIF idle instead of draining it. GIF data the GS defers at a SIGNAL does not hold it.
        std::atomic<uint64_t> s_gifJobsDone{0u};
        std::atomic<uint64_t> s_dmaEndJob{0u};  // PS2X_MTVU_DMA_END: the job a deferred VIF1 DMA end waits for

        void gifJobDone(uint64_t seq)
        {
            uint64_t current = s_gifJobsDone.load(std::memory_order_acquire);
            while (current < seq && !s_gifJobsDone.compare_exchange_weak(current, seq, std::memory_order_acq_rel))
            {
            }
            const uint64_t waiting = s_dmaEndJob.load(std::memory_order_acquire);
            if (waiting != 0u && seq >= waiting)
                ps2xRequestEeCheckpoint();
        }

        // GIF stage thread, stage.mutex held through `lock`: a busy section ended (a chunk whose marker is `completes`,
        // or a SIGNAL replay); publishes the job markers it carried. Unlocks while it wakes the EE.
        void gifJobsDoneAfter(GifStage &stage, std::unique_lock<std::mutex> &lock, uint64_t completes)
        {
            const uint64_t seq = std::max(completes, stage.inFlightCompletes);
            stage.inFlightCompletes = 0u;
            if (seq == 0u)
                return;
            lock.unlock();
            gifJobDone(seq);
            lock.lock();
        }

        // VU worker, after a job's publishGif: job `seq`'s GIF output is done once the last chunk queued now is
        // processed, or the work in flight ends; with nothing queued or running it is done now.
        void markGifJobDone(GifStage &stage, uint64_t seq)
        {
            {
                std::lock_guard<std::mutex> lock(stage.mutex);
                if (!stage.chunks.empty())
                {
                    stage.chunks.back().completesJob = seq;
                    return;
                }
                if (stage.busy)
                {
                    stage.inFlightCompletes = seq;
                    return;
                }
            }
            gifJobDone(seq);
        }

        void publishGif(GifStage &stage)
        {
            if (stage.current.packets.empty())
                return;
            GifChunk next;
            {
                std::unique_lock<std::mutex> lock(stage.mutex);
                if (stage.queuedBytes >= kMaxQueuedGifBytes && waitStatsEnabled())
                {
                    const auto start = std::chrono::steady_clock::now();
                    stage.idleCv.wait(lock, [&]
                                      { return stage.queuedBytes < kMaxQueuedGifBytes; });
                    lock.unlock();
                    noteWait(WaitSite::GifQueueFull, 0u, std::chrono::steady_clock::now() - start, true);
                    lock.lock();
                }
                stage.idleCv.wait(lock, [&]
                                  { return stage.queuedBytes < kMaxQueuedGifBytes; });
                stage.queuedBytes += stage.current.data.size();
                stage.chunks.push_back(std::move(stage.current));
                if (!stage.spare.empty())
                {
                    next = std::move(stage.spare.back());
                    stage.spare.pop_back();
                }
            }
            stage.workCv.notify_one();
            stage.current = std::move(next);
            stage.current.data.clear();
            stage.current.packets.clear();
            stage.current.completesJob = 0u;
        }

        struct Worker
        {
            PS2Memory *memory = nullptr;
            std::mutex mutex;
            std::condition_variable workCv;
            std::condition_variable idleCv;
            std::deque<Job> jobs;
            std::vector<std::vector<uint8_t>> spare;
            bool busy = false;
            bool stop = false;
            // PS2X_VIF_SCAN_LAZY, under `mutex`: the job the thread runs (its buffers stay as they are until busy goes
            // false), the VIF1 state it started from, and the last answer given for a job that had not run yet.
            const Job *running = nullptr;
            Vif1Shadow runningFrom;
            uint64_t askedJob = 0u;
            Vif1Shadow asked;
            std::thread thread;
            GifStage gif;
        };

        // PS2X_VIF_SCAN_LAZY (default on; 0: every job is scanned when it is queued; verify: both, and compared): the game
        // reads GIF_STAT with VIF1 work queued once in many frames, so the queue is only scanned then.
        enum class ScanLazy { Off, On, Verify };
        ScanLazy scanLazy()
        {
            static const ScanLazy mode = [] {
                const char *v = std::getenv("PS2X_VIF_SCAN_LAZY");
                const ScanLazy m = v && *v == '0' ? ScanLazy::Off : v && std::strcmp(v, "verify") == 0 ? ScanLazy::Verify : ScanLazy::On;
                std::fprintf(stderr, "[mtvu] VIF1 jobs are scanned %s (PS2X_VIF_SCAN_LAZY)\n",
                             m == ScanLazy::Off ? "when they are queued" : m == ScanLazy::On ? "when GIF_STAT is read" : "at both times, and compared");
                return m;
            }();
            return mode;
        }

        // worker.mutex held, a job running or queued: the state once they have all run.
        Vif1Shadow scanQueue(Worker &worker)
        {
            const uint64_t last = worker.jobs.empty() ? worker.running->seq : worker.jobs.back().seq;
            if (worker.askedJob == last) // the game polls the register
                return worker.asked;
            Vif1Shadow state = worker.runningFrom;
            const auto scan = [&](const Job &job)
            {
                for (const Item &item : job.items)
                    if (item.kind == ItemKind::Vif1)
                        scanVif1(item.data.data(), static_cast<uint32_t>(item.data.size()), state);
            };
            if (worker.busy)
                scan(*worker.running);
            else
                state = Vif1Shadow{worker.memory->vif1_regs.cycle & 0xFFFFu, worker.memory->isPath3Masked()};
            for (const Job &job : worker.jobs)
                scan(job);
            state.cycle &= 0xFFFFu;
            worker.askedJob = last, worker.asked = state;
            return state;
        }

        std::function<void(const uint8_t *, uint32_t)> s_gifProcessor;
        thread_local bool t_onGifStage = false;
        std::atomic<bool> s_stallReleaseRequested{false}; // postGifStallRelease -> runGif

        // Default on since B3 (2026-11-09, PC qa-1109: engeve-heavy gate +15.6, cutscene-van +9.7); PS2X_MTVU=0 turns it off.
        std::atomic<bool> s_defaultEnabled{true};
        std::atomic<bool> s_hostPacingDefault{false};
        std::mutex s_bindMutex;
        std::atomic<Worker *> s_worker{nullptr};
        std::function<uint32_t()> s_fbrstProvider;
        thread_local bool t_onWorker = false;
        std::function<uint64_t()> s_vu1CycleReader;
        std::atomic<bool> s_vu1ReaderReady{false};
        std::atomic<uint64_t> s_vu1Completed{0u};
        std::atomic<uint64_t> s_kicks{0u}; // enqueue() calls (EE thread), for vblankShouldWait
        std::atomic<uint64_t> s_flips{0u};      // display flips (DISPFB changes, EE thread), for vblankShouldWait
        // PS2X_FLIP_STATS' clock: seconds from (about) the process start, as PS2X_FRAME_TIMES' first column
        const std::chrono::steady_clock::time_point s_processStart = std::chrono::steady_clock::now();
        std::atomic<uint64_t> s_jobsDone{0u};   // jobs the VU worker has run (job n of s_kicks is done when >= n)
        thread_local uint32_t t_fbrst = 0u;

        // PS2X_MTVU_WAIT_STATS (see the header).
        struct WaitStats
        {
            using Duration = std::chrono::steady_clock::duration;
            struct Entry
            {
                uint64_t count = 0u;
                uint64_t blocked = 0u;
                Duration waited{};
                Duration worst{};
            };
            struct Stack
            {
                std::array<void *, 10> frames{};
                int depth = 0;
                WaitSite site = WaitSite::Other;
                uint32_t detail = 0u;
                uint64_t count = 0u;
                Duration waited{};
            };
            std::mutex mutex;
            std::array<Entry, static_cast<size_t>(WaitSite::Count)> sites{};
            std::map<std::pair<uint8_t, uint32_t>, Entry> details;
            std::unordered_map<uint64_t, Stack> stacks;
            std::chrono::steady_clock::time_point windowStart{};
            uint64_t windowField = 0u;
            // CPU clocks of the EE (first thread to note a vblank), VU and GIF threads; 0 = not known yet.
            std::array<std::atomic<int64_t>, 3> clocks{};
            std::array<int64_t, 3> cpuAtStart{};
        };

        WaitStats &waitStats()
        {
            static WaitStats *stats = new WaitStats();
            return *stats;
        }

        enum : size_t { kClockEe = 0, kClockVu = 1, kClockGif = 2 };

        // PS2X_MTVU_STATS_MS / PS2X_MTVU_WAIT_STATS_MS: the [mtvu] / [mtvu-wait] window length (default 2000 / 5000 ms,
        // clamped to 100..60000), for finer windows next to frame-time logs.
        std::chrono::milliseconds statsWindow(const char *name, long fallback)
        {
            const char *v = std::getenv(name);
            long ms = v && *v ? std::strtol(v, nullptr, 10) : fallback;
            if (ms <= 0)
                ms = fallback;
            return std::chrono::milliseconds(ms < 100 ? 100 : (ms > 60000 ? 60000 : ms));
        }

        void captureThreadClock(size_t which)
        {
#if defined(__linux__)
            clockid_t id;
            if (pthread_getcpuclockid(pthread_self(), &id) == 0)
            {
                int64_t expected = 0;
                waitStats().clocks[which].compare_exchange_strong(expected, static_cast<int64_t>(id) + 1);
            }
#elif defined(_WIN32)
            // A real handle (GetCurrentThread is a pseudo handle that means the caller), kept for the process' life. The
            // EE notes itself at every due vblank (noteEeThread), so skip the two kernel calls once the slot is taken.
            if (waitStats().clocks[which].load(std::memory_order_acquire) != 0)
                return;
            HANDLE handle = nullptr;
            if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &handle, 0x0800u /* THREAD_QUERY_LIMITED_INFORMATION */,
                                0, 0))
            {
                int64_t expected = 0;
                if (!waitStats().clocks[which].compare_exchange_strong(expected, static_cast<int64_t>(reinterpret_cast<intptr_t>(handle)) + 1))
                    CloseHandle(handle);
            }
#else
            (void)which;
#endif
        }

        int64_t threadCpuNs(size_t which)
        {
#if defined(__linux__)
            const int64_t id = waitStats().clocks[which].load(std::memory_order_acquire);
            timespec ts{};
            if (id != 0 && clock_gettime(static_cast<clockid_t>(id - 1), &ts) == 0)
                return static_cast<int64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;
#elif defined(_WIN32)
            // Kernel + user time in 100 ns units; Windows accounts it per clock tick (about 15.6 ms), so a 1 s window is
            // good to about 2 % of a core.
            const int64_t id = waitStats().clocks[which].load(std::memory_order_acquire);
            Ps2xFileTime created, exited, kernel, user;
            if (id != 0 && GetThreadTimes(reinterpret_cast<HANDLE>(static_cast<intptr_t>(id - 1)), &created, &exited, &kernel, &user))
            {
                auto ticks = [](const Ps2xFileTime &t) { return static_cast<int64_t>((static_cast<uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime); };
                return (ticks(kernel) + ticks(user)) * 100;
            }
#else
            (void)which;
#endif
            return -1;
        }

        const char *waitSiteName(WaitSite site)
        {
            static const char *const names[] = {"Other", "VuMem", "VifRead", "VifWrite", "GsPrivRead", "GsPrivWrite",
                                                "Vif1Fdr", "Vif1Download", "SaveState", "D1ChcrSync", "D1ChcrBusy",
                                                "D2ChcrBusy", "EnqueueFull", "GifQueueFull", "HostCatchUp", "Vblank",
                                                "PacingSleep", "EventWait", "DmaEnd", "QueueAnswer", "GsFlipVsync"};
            static_assert(sizeof(names) / sizeof(names[0]) == static_cast<size_t>(WaitSite::Count));
            return names[static_cast<size_t>(site)];
        }

        bool enabled()
        {
            static const int fromEnvironment = []
            {
                const char *value = std::getenv("PS2X_MTVU");
                if (!value || !*value)
                    return -1;
                return *value != '0' ? 1 : 0;
            }();
            return fromEnvironment >= 0 ? fromEnvironment != 0 : s_defaultEnabled.load(std::memory_order_relaxed);
        }

        void runGif(GifStage &stage)
        {
            ThreadNaming::SetCurrentThreadName("GIFThread");
            ThreadPriority::RaiseCurrentThread(ThreadPriority::Level::AboveNormal);
            t_onGifStage = true;
            captureThreadClock(kClockGif);
            for (;;)
            {
                GifChunk chunk;
                {
                    std::unique_lock<std::mutex> lock(stage.mutex);
                    // Wake every 2 ms even without work: a SIGNAL stall whose release got lost between threads (the EE
                    // cleared CSR.SIGNAL while this thread was deferring the data) is replayed by the safety net below.
                    const bool woke = stage.workCv.wait_for(lock, std::chrono::milliseconds(2), [&]
                                                            { return stage.stop || !stage.chunks.empty() || s_stallReleaseRequested.load(std::memory_order_acquire); });
                    if (!woke)
                    {
                        lock.unlock();
                        const bool lost = ps2xGsStallNeedsRelease();
                        lock.lock();
                        if (lost)
                        {
                            static std::atomic<uint32_t> s_lostReleases{0u};
                            if (s_lostReleases.fetch_add(1u) < 20u)
                                std::fprintf(stderr, "[mtvu] lost SIGNAL stall release recovered\n");
                            stage.busy = true;
                            lock.unlock();
                            ps2xGsReleaseStall();
                            lock.lock();
                            stage.busy = false;
                            stage.idleCv.notify_all();
                            gifJobsDoneAfter(stage, lock, 0u);
                        }
                        continue;
                    }
                    if (s_stallReleaseRequested.exchange(false, std::memory_order_acq_rel))
                    {
                        // Replay outside the lock, on this thread, before any chunk queued after the clear.
                        stage.busy = true;
                        lock.unlock();
                        ps2xGsReleaseStall();
                        lock.lock();
                        stage.busy = false;
                        stage.idleCv.notify_all();
                        gifJobsDoneAfter(stage, lock, 0u);
                        continue;
                    }
                    if (stage.stop && stage.chunks.empty())
                        return;
                    chunk = std::move(stage.chunks.front());
                    stage.chunks.pop_front();
                    stage.queuedBytes -= chunk.data.size();
                    stage.busy = true;
                }
                stage.idleCv.notify_all();
                traceEvent('g', static_cast<uint32_t>(chunk.packets.size()));
                for (const GifPacketRef &packet : chunk.packets)
                {
                    if (packet.path == kPrivPath)
                    {
                        uint64_t fields[4]; // index, value, EE time, job
                        std::memcpy(fields, chunk.data.data() + packet.offset, sizeof(fields));
                        std::swap(fields[2], fields[3]); // below: [2] = job, [3] = EE time
                        // verify: the GIF output of every job before this write's job has been passed on.
                        if ((flipInbandMode() & 4u) != 0u && s_gifJobsDone.load(std::memory_order_acquire) + 1u < fields[2] &&
                            s_inbandOrderErrors.fetch_add(1u, std::memory_order_relaxed) < 16u)
                            std::fprintf(stderr, "[gs-inband] verify mismatch: register %u applied for job %llu with the GIF output done only up to job %llu\n",
                                         static_cast<unsigned>(fields[0]), static_cast<unsigned long long>(fields[2]),
                                         static_cast<unsigned long long>(s_gifJobsDone.load(std::memory_order_acquire)));
                        ps2x::gsdisp::applyInband(static_cast<unsigned>(fields[0]), fields[1]);
                        const uint64_t applied = s_inbandApplied.fetch_add(1u, std::memory_order_acq_rel) + 1u;
                        traceEvent('p', static_cast<uint32_t>(fields[0]));
                        {
                            // How far the EE was ahead: the time from its write to this store. Without the knob the EE
                            // spends that time blocked in the write (the GsPrivWrite site of PS2X_MTVU_WAIT_STATS).
                            static uint64_t n = 0u, over17 = 0u, over33 = 0u;
                            static double sum = 0.0, worst = 0.0;
                            static std::chrono::steady_clock::time_point windowStart = std::chrono::steady_clock::now();
                            const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
                            const double lag = 1e-6 * static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count() -
                                                                         static_cast<int64_t>(fields[3]));
                            ++n;
                            sum += lag;
                            worst = std::max(worst, lag);
                            over17 += lag > 16.7 ? 1u : 0u;
                            over33 += lag > 33.3 ? 1u : 0u;
                            if (now - windowStart >= std::chrono::seconds(5))
                            {
                                std::fprintf(stderr, "[gs-inband] %.1f s: %llu writes, EE lead mean %.2f ms, max %.2f ms, over 16.7 ms %llu, over 33.3 ms %llu\n",
                                             std::chrono::duration<double>(now - windowStart).count(), static_cast<unsigned long long>(n), sum / static_cast<double>(n),
                                             worst, static_cast<unsigned long long>(over17), static_cast<unsigned long long>(over33));
                                n = over17 = over33 = 0u;
                                sum = worst = 0.0;
                                windowStart = now;
                            }
                        }
                        if ((flipInbandMode() & 4u) != 0u && applied % 200u == 0u)
                            std::fprintf(stderr, "[gs-inband] verify: %llu writes applied in order, %llu out of order\n",
                                         static_cast<unsigned long long>(applied),
                                         static_cast<unsigned long long>(s_inbandOrderErrors.load(std::memory_order_relaxed)));
                        continue;
                    }
                    _mm_setcsr(packet.mxcsr);
                    g_gsTracePath = packet.path;
                    if (s_gifProcessor)
                        s_gifProcessor(chunk.data.data() + packet.offset, packet.size);
                    s_gifPacketsPassed.store(s_gifPacketsPassed.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
                }
                g_gsTracePath = -1;
                traceEvent('G');
                {
                    std::unique_lock<std::mutex> lock(stage.mutex);
                    const uint64_t completes = chunk.completesJob;
                    if (stage.spare.size() < (poolEnabled() ? kPoolGifChunks : 8u))
                        stage.spare.push_back(std::move(chunk));
                    stage.busy = false;
                    gifJobsDoneAfter(stage, lock, completes);
                }
                stage.idleCv.notify_all();
            }
        }

        // tat302-1222: the VU thread after each job (runtime/vu_load.h)
        void noteVuLoad(std::chrono::steady_clock::duration job)
        {
            ps2x::vuload::busyNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(job).count()), std::memory_order_relaxed);
            ps2x::vuload::cycles.store(s_vu1Completed.load(std::memory_order_relaxed), std::memory_order_relaxed);
#if defined(_WIN32)
            unsigned long long used = 0u;
            if (QueryThreadCycleTime(reinterpret_cast<HANDLE>(static_cast<intptr_t>(-2)), &used)) // -2: the calling thread
                ps2x::vuload::cpu.store(static_cast<int64_t>(used), std::memory_order_relaxed);
#else
            timespec ts{};
            if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0)
                ps2x::vuload::cpu.store(static_cast<int64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec, std::memory_order_relaxed);
#endif
        }

        void run(Worker &worker)
        {
            ThreadNaming::SetCurrentThreadName("VUThread");
            ThreadPriority::RaiseCurrentThread(ThreadPriority::Level::Highest, ThreadPriority::Slot::Mtvu);
            t_onWorker = true;
            captureThreadClock(kClockVu);
            const char *statsValue = std::getenv("PS2X_MTVU_STATS");
            const bool stats = statsValue && *statsValue && *statsValue != '0';
            using Clock = std::chrono::steady_clock;
            Clock::duration busyTime{};
            const Clock::duration statsPeriod = statsWindow("PS2X_MTVU_STATS_MS", 2000);
            Clock::time_point windowStart = Clock::now();
            uint64_t windowField = worker.memory->gs().vsyncTick.load();
            uint64_t windowCycles = 0u;
            for (;;)
            {
                Job job;
                {
                    std::unique_lock<std::mutex> lock(worker.mutex);
                    worker.workCv.wait(lock, [&]
                                       { return worker.stop || !worker.jobs.empty(); });
                    if (worker.stop && worker.jobs.empty())
                        return;
                    job = std::move(worker.jobs.front());
                    worker.jobs.pop_front();
                    worker.busy = true;
                    worker.running = &job;
                    worker.runningFrom = Vif1Shadow{worker.memory->vif1_regs.cycle & 0xFFFFu, worker.memory->isPath3Masked()};
                }
                worker.idleCv.notify_all();
                const Clock::time_point jobStart = Clock::now();
                traceEvent('S');
                _mm_setcsr(job.mxcsr);
                t_fbrst = job.fbrst;
                PS2Memory &memory = *worker.memory;
                for (Item &item : job.items)
                {
                    if (item.kind == ItemKind::GsPriv)
                    {
                        // Behind every GIF byte of the jobs before it: the arbiter is drained as at a job's end, then the
                        // write goes into the stream as a marker the GIF stage applies when it reaches it.
                        if (memory.m_gifArbiter)
                            memory.m_gifArbiter->drain();
                        if (item.data.size() == 24u)
                        {
                            GifChunk &chunk = worker.gif.current;
                            GifPacketRef packet;
                            packet.offset = static_cast<uint32_t>(chunk.data.size());
                            packet.size = 32u;
                            packet.mxcsr = _mm_getcsr();
                            packet.path = kPrivPath;
                            const uint64_t jobSeq = s_jobsDone.load(std::memory_order_acquire) + 1u;
                            chunk.data.insert(chunk.data.end(), item.data.begin(), item.data.end());
                            chunk.data.insert(chunk.data.end(), reinterpret_cast<const uint8_t *>(&jobSeq),
                                              reinterpret_cast<const uint8_t *>(&jobSeq) + sizeof(jobSeq));
                            chunk.packets.push_back(packet);
                        }
                        std::vector<uint8_t>().swap(item.data); // 24 bytes: not worth a pool slot
                        continue;
                    }
                    if (item.data.empty())
                        continue;
                    if (item.kind == ItemKind::GifPath3)
                        memory.submitGifPacket(GifPathId::Path3, item.data.data(), static_cast<uint32_t>(item.data.size()), false);
                    else
                        memory.processVIF1Data(item.data.data(), static_cast<uint32_t>(item.data.size()));
                }
                if (memory.m_gifArbiter)
                    memory.m_gifArbiter->drain();
                if (!job.shadowCheck)
                {
                    std::lock_guard<std::mutex> lock(worker.mutex);
                    if (worker.askedJob == job.seq)
                        job.shadowCheck = true, job.shadowPath3Masked = worker.asked.path3Masked, job.shadowCycle = worker.asked.cycle;
                }
                if (job.shadowCheck && !s_shadowBroken.load(std::memory_order_relaxed))
                {
                    const bool path3Masked = memory.isPath3Masked();
                    const uint32_t cycle = memory.vif1_regs.cycle & 0xFFFFu;
                    if (path3Masked != job.shadowPath3Masked || cycle != job.shadowCycle)
                    {
                        s_shadowBroken.store(true, std::memory_order_release);
                        std::fprintf(stderr, "[mtvu] VIF1 scan out of step (MSKPATH3 %d, expected %d; STCYCL %04x, expected %04x): "
                                             "GIF_STAT reads wait for the VU thread again\n",
                                     path3Masked ? 1 : 0, job.shadowPath3Masked ? 1 : 0, cycle, job.shadowCycle);
                        std::fflush(stderr);
                    }
                }
                if (s_vu1ReaderReady.load(std::memory_order_acquire))
                    s_vu1Completed.store(s_vu1CycleReader(), std::memory_order_release);
                // PS2X_MTVU_TEST_VU_SLOW=<factor> (test only): each job takes `factor` times as long (the worker sleeps
                // the rest), to see on a fast host how a host whose VU1 work fills a field (the user's PC) behaves.
                static const double slow = []
                { const char *v = std::getenv("PS2X_MTVU_TEST_VU_SLOW"); return v ? std::atof(v) : 0.0; }();
                if (slow > 1.0)
                    std::this_thread::sleep_for(std::chrono::duration_cast<Clock::duration>((Clock::now() - jobStart) * (slow - 1.0)));
                noteVuLoad(Clock::now() - jobStart);
                publishGif(worker.gif);
                traceEvent('E');
                {
                    const uint64_t done = s_jobsDone.fetch_add(1u, std::memory_order_acq_rel) + 1u;
                    markGifJobDone(worker.gif, done);
                }
                if (stats)
                {
                    const Clock::time_point now = Clock::now();
                    busyTime += now - jobStart;
                    if (now - windowStart >= statsPeriod)
                    {
                        const uint64_t field = worker.memory->gs().vsyncTick.load();
                        const double window = std::chrono::duration<double>(now - windowStart).count();
                        const double busy = std::chrono::duration<double>(busyTime).count();
                        const uint64_t fields = field > windowField ? field - windowField : 1u;
                        const uint64_t cycles = s_vu1Completed.load(std::memory_order_acquire);
                        std::fprintf(stderr, "[mtvu] field %llu: %.1f fields/s, VU busy %.0f%%, %.2f ms VU work per field, %.2f M VU cycles per field\n",
                                     static_cast<unsigned long long>(field), fields / window, 100.0 * busy / window, 1000.0 * busy / fields,
                                     static_cast<double>(cycles >= windowCycles ? cycles - windowCycles : cycles) / fields / 1000000.0);
                        std::fflush(stderr);
                        busyTime = {};
                        windowStart = now;
                        windowField = field;
                        windowCycles = cycles;
                    }
                }
                {
                    std::lock_guard<std::mutex> lock(worker.mutex);
                    for (Item &item : job.items)
                    {
                        if (poolEnabled())
                        {
                            // Keeps the largest buffers: a full pool gives up its smallest one for a larger one (the
                            // loser stays in the job and is freed with it, outside the lock).
                            if (item.data.capacity() < kPoolMinBytes)
                                continue;
                            item.data.clear();
                            if (worker.spare.size() < kPoolBuffers)
                            {
                                worker.spare.push_back(std::move(item.data));
                                continue;
                            }
                            auto smallest = std::min_element(worker.spare.begin(), worker.spare.end(),
                                                             [](const std::vector<uint8_t> &a, const std::vector<uint8_t> &b)
                                                             { return a.capacity() < b.capacity(); });
                            if (smallest->capacity() < item.data.capacity())
                                smallest->swap(item.data);
                            continue;
                        }
                        if (worker.spare.size() < 32u && item.data.capacity() != 0u)
                        {
                            item.data.clear();
                            worker.spare.push_back(std::move(item.data));
                        }
                    }
                    worker.busy = false;
                    worker.running = nullptr;
                }
                worker.idleCv.notify_all();
            }
        }
    }

    bool waitStatsEnabled()
    {
        static const bool enabled = [] { const char *v = std::getenv("PS2X_MTVU_WAIT_STATS"); return v && *v && *v != '0'; }();
        return enabled;
    }

    namespace
    {
        // Caller holds stats.mutex.
        void printWaitStats(WaitStats &stats, std::chrono::steady_clock::time_point now, uint64_t field)
        {
            using namespace std::chrono;
            const double window = duration<double>(now - stats.windowStart).count();
            const uint64_t fields = field > stats.windowField ? field - stats.windowField : 1u;
            auto usPerField = [&](WaitStats::Duration d) { return duration<double, std::micro>(d).count() / static_cast<double>(fields); };
            char cpu[96] = "";
            {
                int length = 0;
                static const char *const names[] = {"EE", "VU", "GIF"};
                for (size_t i = 0; i < 3u; ++i)
                {
                    const int64_t ns = threadCpuNs(i);
                    if (ns >= 0 && stats.cpuAtStart[i] >= 0)
                        length += std::snprintf(cpu + length, sizeof(cpu) - static_cast<size_t>(length), " %s %.0f%%", names[i],
                                                100.0 * static_cast<double>(ns - stats.cpuAtStart[i]) / (window * 1e9));
                    stats.cpuAtStart[i] = ns;
                }
            }
            std::fprintf(stderr, "[mtvu-wait] field %llu: %.1f s, %.1f fields/s; thread CPU (%% of a core):%s\n",
                         static_cast<unsigned long long>(field), window, static_cast<double>(fields) / window, cpu);
            for (size_t i = 0; i < stats.sites.size(); ++i)
            {
                const WaitStats::Entry &entry = stats.sites[i];
                if (entry.count == 0u)
                    continue;
                const WaitSite site = static_cast<WaitSite>(i);
                const bool emulated = site == WaitSite::D1ChcrBusy;
                std::fprintf(stderr, "[mtvu-wait]   %-12s %8.1f/s blocked %8.1f/s %9.1f us/field%s worst %.2f ms\n", waitSiteName(site),
                             static_cast<double>(entry.count) / window, static_cast<double>(entry.blocked) / window, usPerField(entry.waited),
                             emulated ? " (EE time)" : "", duration<double, std::milli>(entry.worst).count());
                std::vector<std::pair<uint32_t, const WaitStats::Entry *>> top;
                for (const auto &[key, value] : stats.details)
                    if (key.first == i)
                        top.emplace_back(key.second, &value);
                if (top.size() <= 1u && (top.empty() || top[0].first == 0u))
                    continue;
                std::sort(top.begin(), top.end(), [](const auto &a, const auto &b)
                          { return a.second->waited != b.second->waited ? a.second->waited > b.second->waited : a.second->count > b.second->count; });
                for (size_t k = 0; k < top.size() && k < 5u; ++k)
                    std::fprintf(stderr, "[mtvu-wait]       %08x %8.1f/s blocked %8.1f/s %9.1f us/field\n", top[k].first,
                                 static_cast<double>(top[k].second->count) / window, static_cast<double>(top[k].second->blocked) / window,
                                 usPerField(top[k].second->waited));
            }
#if defined(__linux__)
            std::vector<const WaitStats::Stack *> stacks;
            for (const auto &[hash, stack] : stats.stacks)
                stacks.push_back(&stack);
            std::sort(stacks.begin(), stacks.end(), [](const auto *a, const auto *b) { return a->waited > b->waited; });
            Dl_info self{};
            dladdr(reinterpret_cast<void *>(&printWaitStats), &self);
            for (size_t k = 0; k < stacks.size() && k < 8u; ++k)
            {
                const WaitStats::Stack &stack = *stacks[k];
                std::fprintf(stderr, "[mtvu-wait]   stack %s %08x %.1f/s %.1f us/field:", waitSiteName(stack.site), stack.detail,
                             static_cast<double>(stack.count) / window, usPerField(stack.waited));
                for (int f = 0; f < stack.depth; ++f)
                {
                    Dl_info info{};
                    if (dladdr(stack.frames[f], &info) && info.dli_fbase == self.dli_fbase)
                        std::fprintf(stderr, " 0x%llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(stack.frames[f]) -
                                                                                        reinterpret_cast<uintptr_t>(self.dli_fbase)));
                    else
                        std::fprintf(stderr, " ?");
                }
                std::fputc('\n', stderr);
            }
            stats.stacks.clear();
#endif
            std::fflush(stderr);
            stats.sites = {};
            stats.details.clear();
            stats.windowStart = now;
            stats.windowField = field;
        }
    }

    void noteEeThread()
    {
        if (waitStatsEnabled())
            captureThreadClock(kClockEe);
    }

    void noteWait(WaitSite site, uint32_t detail, std::chrono::steady_clock::duration waited, bool blocked)
    {
        if (!waitStatsEnabled())
            return;
        WaitStats &stats = waitStats();
        if (site == WaitSite::Vblank)
            captureThreadClock(kClockEe);
#if defined(__linux__)
        std::array<void *, 12> frames{};
        int depth = 0;
        const bool wantStack = blocked && site != WaitSite::Vblank && site != WaitSite::PacingSleep && site != WaitSite::EventWait &&
                               site != WaitSite::HostCatchUp && site != WaitSite::QueueAnswer && site != WaitSite::GsFlipVsync;
        if (wantStack)
            depth = backtrace(frames.data(), static_cast<int>(frames.size()));
#endif
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lock(stats.mutex);
        WaitStats::Entry &entry = stats.sites[static_cast<size_t>(site)];
        WaitStats::Entry &byDetail = stats.details[{static_cast<uint8_t>(site), detail}];
        for (WaitStats::Entry *e : {&entry, &byDetail})
        {
            ++e->count;
            e->blocked += blocked ? 1u : 0u;
            e->waited += waited;
            e->worst = std::max(e->worst, waited);
        }
#if defined(__linux__)
        if (depth > 2)
        {
            // Skip noteWait and its direct caller (sync() etc.).
            uint64_t hash = static_cast<uint64_t>(site) * 1000003u + detail;
            for (int f = 2; f < depth; ++f)
                hash = hash * 0x100000001B3ull ^ reinterpret_cast<uintptr_t>(frames[f]);
            WaitStats::Stack &stack = stats.stacks[hash];
            if (stack.count == 0u)
            {
                stack.site = site;
                stack.detail = detail;
                stack.depth = std::min<int>(depth - 2, static_cast<int>(stack.frames.size()));
                for (int f = 0; f < stack.depth; ++f)
                    stack.frames[f] = frames[f + 2];
            }
            ++stack.count;
            stack.waited += waited;
        }
#endif
        if (stats.windowStart == std::chrono::steady_clock::time_point{})
        {
            stats.windowStart = now;
            Worker *worker = s_worker;
            stats.windowField = worker ? worker->memory->gs().vsyncTick.load() : 0u;
            for (size_t i = 0; i < 3u; ++i)
                stats.cpuAtStart[i] = threadCpuNs(i);
            return;
        }
        static const std::chrono::steady_clock::duration waitPeriod = statsWindow("PS2X_MTVU_WAIT_STATS_MS", 5000);
        if (now - stats.windowStart >= waitPeriod)
        {
            Worker *worker = s_worker;
            printWaitStats(stats, now, worker ? worker->memory->gs().vsyncTick.load() : 0u);
        }
    }

    void setDefaultEnabled(bool value)
    {
        s_defaultEnabled.store(value, std::memory_order_relaxed);
    }

    void setHostPacingDefault(bool value)
    {
        s_hostPacingDefault.store(value, std::memory_order_relaxed);
    }

    void setFbrstProvider(std::function<uint32_t()> provider)
    {
        std::lock_guard<std::mutex> lock(s_bindMutex);
        s_fbrstProvider = std::move(provider);
    }

    bool onWorker()
    {
        return t_onWorker;
    }

    bool onAsyncThread()
    {
        return t_onWorker || t_onGifStage;
    }

    void traceEvent(char code, uint32_t arg) noexcept
    {
        struct Record
        {
            int64_t us;
            uint32_t arg;
            char code;
            char thread;
        };
        constexpr size_t kCapacity = 200000u;
        static const double delay = [] { const char *v = std::getenv("PS2X_MTVU_TRACE"); return v && *v ? std::atof(v) : -1.0; }();
        if (delay < 0.0)
            return;
        static const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        static Record *records = new Record[kCapacity];
        static std::atomic<size_t> next{0u};
        static std::atomic<size_t> written{0u};
        const auto now = std::chrono::steady_clock::now();
        const int64_t us = std::chrono::duration_cast<std::chrono::microseconds>(now - start).count();
        if (us < static_cast<int64_t>(delay * 1e6))
            return;
        const size_t index = next.fetch_add(1u, std::memory_order_relaxed);
        if (index >= kCapacity)
            return;
        // Thread letters: v = VUThread, g = GIFThread, e = any other (in practice the game thread).
        const char thread = t_onWorker ? 'v' : t_onGifStage ? 'g' : 'e';
        records[index] = Record{us, arg, code, thread};
        if (written.fetch_add(1u, std::memory_order_acq_rel) + 1u != kCapacity)
            return;
        if (FILE *out = std::fopen("mtvu_trace.txt", "w"))
        {
            for (size_t i = 0; i < kCapacity; ++i)
                std::fprintf(out, "%lld %c %x %c\n", static_cast<long long>(records[i].us), records[i].code, records[i].arg,
                             records[i].thread);
            std::fclose(out);
            std::fprintf(stderr, "[mtvu] trace written to mtvu_trace.txt\n");
        }
    }

    void setGifProcessor(std::function<void(const uint8_t *, uint32_t)> processor)
    {
        std::lock_guard<std::mutex> lock(s_bindMutex);
        s_gifProcessor = std::move(processor);
    }

    bool postGifStallRelease()
    {
        Worker *worker = s_worker;
        if (!worker)
            return false;
        {
            std::lock_guard<std::mutex> lock(worker->gif.mutex);
            s_stallReleaseRequested.store(true, std::memory_order_release);
        }
        worker->gif.workCv.notify_one();
        return true;
    }

    bool submitGif(const uint8_t *data, uint32_t sizeBytes)
    {
        if (!t_onWorker)
            return false;
        Worker *worker = s_worker;
        if (!worker)
            return false;
        GifStage &stage = worker->gif;
        GifChunk &chunk = stage.current;
        GifPacketRef packet;
        packet.offset = static_cast<uint32_t>(chunk.data.size());
        packet.size = sizeBytes;
        packet.mxcsr = _mm_getcsr();
        packet.path = g_gsTracePath;
        if (chunk.data.capacity() < kGifChunkBytes)
            chunk.data.reserve(kGifChunkBytes);
        chunk.data.insert(chunk.data.end(), data, data + sizeBytes);
        chunk.packets.push_back(packet);
        // PATH1 (XGKICK) output goes to the GIF thread while the VU1 job still runs, instead of after it: the GS front
        // end overlaps the microprogram. Order is unchanged (chunks are processed in sequence). PS2X_MTVU_STREAM=0 off.
        static const bool stream = [] { const char *v = std::getenv("PS2X_MTVU_STREAM"); return !(v && *v == '0'); }();
        if (chunk.data.size() >= kGifChunkBytes || (stream && packet.path == 1 && chunk.data.size() >= 32u * 1024u))
            publishGif(stage);
        return true;
    }

    uint32_t currentFbrst()
    {
        return t_fbrst;
    }

    namespace
    {
        const char *vblankWaitName(); // defined with vblankWaitMode below
    }

    bool active(PS2Memory &memory)
    {
        if (t_onWorker)
            return false;
        Worker *worker = s_worker;
        if (worker)
            return worker->memory == &memory;
        if (!enabled())
            return false;
        std::lock_guard<std::mutex> lock(s_bindMutex);
        if (!s_worker)
        {
            auto *created = new Worker();
            created->memory = &memory;
            created->gif.thread = std::thread([created]
                                              { runGif(created->gif); });
            created->thread = std::thread([created]
                                          { run(*created); });
            s_worker.store(created);
            // Once per run, so a log shows which arm ran.
            std::fprintf(stderr, "[mtvu] on (vblank_wait=%s, dma_end=%s, queue_answer=%s)\n", vblankWaitName(),
                         dmaEndDeferEnabled() ? "on" : "off", queueAnswerEnabled() ? "on" : "off");
            if (poolEnabled())
                std::fprintf(stderr, "[mtvu] pool on (PS2X_MTVU_POOL=1): job buffers and GIF chunks are kept\n");
        }
        return s_worker.load()->memory == &memory;
    }

    std::vector<uint8_t> takeBuffer(size_t wanted)
    {
        Worker *worker = s_worker;
        if (!worker)
            return {};
        std::lock_guard<std::mutex> lock(worker->mutex);
        if (worker->spare.empty())
            return {};
        if (poolEnabled())
        {
            // Best fit: the smallest buffer that holds `wanted` bytes, else the largest (it grows least).
            auto pick = worker->spare.end();
            for (auto it = worker->spare.begin(); it != worker->spare.end(); ++it)
            {
                if (pick == worker->spare.end())
                    pick = it;
                else if (it->capacity() >= wanted ? (pick->capacity() < wanted || it->capacity() < pick->capacity())
                                                  : (pick->capacity() < wanted && it->capacity() > pick->capacity()))
                    pick = it;
            }
            std::vector<uint8_t> buffer = std::move(*pick);
            if (pick != worker->spare.end() - 1)
                *pick = std::move(worker->spare.back());
            worker->spare.pop_back();
            return buffer;
        }
        std::vector<uint8_t> buffer = std::move(worker->spare.back());
        worker->spare.pop_back();
        return buffer;
    }

    bool scanAheadBegin(PS2Memory &memory)
    {
        static const bool enabled = [] {
            const char *v = std::getenv("PS2X_VIF_SCAN_AHEAD");
            const bool on = !(v && *v == '0');
            std::fprintf(stderr, "[mtvu] VIF1 chains are read %s (PS2X_VIF_SCAN_AHEAD)\n", on ? "while they are put together" : "at the hand-over");
            return on;
        }();
        s_ahead = {};
        Worker *worker = s_worker;
        if (!enabled || !worker || worker->memory != &memory || !queueAnswerEnabled() || scanLazy() == ScanLazy::On)
            return false;
        {
            // As enqueue(): the real state if no job is left, else what the last scan expects.
            std::lock_guard<std::mutex> lock(worker->mutex);
            if (worker->jobs.empty() && !worker->busy)
                s_shadow = Vif1Shadow{memory.vif1_regs.cycle & 0xFFFFu, memory.isPath3Masked()};
        }
        s_ahead.from = s_ahead.at = s_shadow;
        return true;
    }

    void scanAhead(const uint8_t *data, uint32_t size)
    {
        s_ahead.data = data; // it moves when the chain outgrows its buffer
        if (size - s_ahead.size < kScanAheadBytes)
            return;
        s_ahead.size = size;
        s_ahead.pos = scanVif1(data, size, s_ahead.at, s_ahead.pos);
    }

    void enqueue(PS2Memory &memory, std::vector<Item> &&items)
    {
        Worker *worker = s_worker;
        if (!worker || worker->memory != &memory || items.empty())
            return;
        Job job;
        job.items = std::move(items);
        job.mxcsr = _mm_getcsr();
        {
            std::lock_guard<std::mutex> lock(s_bindMutex);
            job.fbrst = s_fbrstProvider ? s_fbrstProvider() : 0u;
        }
        if (queueAnswerEnabled() && scanLazy() != ScanLazy::On)
        {
            // The state after the jobs before this one: the real one if there are none (the EE may have written VIF1
            // registers or loaded a state since), else what the last scan left.
            {
                std::lock_guard<std::mutex> lock(worker->mutex);
                if (worker->jobs.empty() && !worker->busy)
                    s_shadow = Vif1Shadow{memory.vif1_regs.cycle & 0xFFFFu, memory.isPath3Masked()};
            }
            for (const Item &item : job.items)
            {
                if (item.kind != ItemKind::Vif1)
                    continue;
                uint32_t from = 0u;
                if (s_ahead.data == item.data.data() && s_ahead.size != 0u && s_ahead.size <= item.data.size() &&
                    s_ahead.from.cycle == s_shadow.cycle && s_ahead.from.path3Masked == s_shadow.path3Masked)
                {
                    s_shadow = s_ahead.at;
                    from = s_ahead.pos;
                }
                s_ahead = {};
                scanVif1(item.data.data(), static_cast<uint32_t>(item.data.size()), s_shadow, from);
            }
            job.shadowCheck = true;
            job.shadowPath3Masked = s_shadow.path3Masked;
            job.shadowCycle = s_shadow.cycle & 0xFFFFu;
        }
        traceEvent('K', static_cast<uint32_t>(job.items.size()));
        job.seq = s_kicks.fetch_add(1u, std::memory_order_relaxed) + 1u;
        {
            std::unique_lock<std::mutex> lock(worker->mutex);
            if (worker->jobs.size() >= kMaxQueuedJobs && waitStatsEnabled())
            {
                const auto start = std::chrono::steady_clock::now();
                worker->idleCv.wait(lock, [&]
                                    { return worker->jobs.size() < kMaxQueuedJobs; });
                lock.unlock();
                noteWait(WaitSite::EnqueueFull, 0u, std::chrono::steady_clock::now() - start, true);
                lock.lock();
            }
            worker->idleCv.wait(lock, [&]
                                { return worker->jobs.size() < kMaxQueuedJobs; });
            worker->jobs.push_back(std::move(job));
            if (queueAnswerEnabled() && scanLazy() == ScanLazy::Verify)
            {
                static uint64_t compared = 0u, wrong = 0u;
                const Vif1Shadow lazy = scanQueue(*worker);
                if (lazy.path3Masked != s_shadow.path3Masked || lazy.cycle != (s_shadow.cycle & 0xFFFFu))
                    std::fprintf(stderr, "[mtvu] VIF1 lazy scan MISMATCH %llu: MSKPATH3 %d / %d, STCYCL %04x / %04x\n", static_cast<unsigned long long>(++wrong),
                                 lazy.path3Masked ? 1 : 0, s_shadow.path3Masked ? 1 : 0, lazy.cycle, s_shadow.cycle & 0xFFFFu);
                if ((++compared & 0x3FFu) == 0u)
                    std::fprintf(stderr, "[mtvu] VIF1 lazy scan: %llu jobs compared, %llu wrong\n", static_cast<unsigned long long>(compared), static_cast<unsigned long long>(wrong));
            }
        }
        worker->workCv.notify_one();
    }

    uint32_t flipInbandMode()
    {
        static const uint32_t mode = []
        {
            const char *v = std::getenv("PS2X_GS_FLIP_INBAND");
            if (!v || !*v || *v == '0')
                return 0u;
            uint32_t m = std::strcmp(v, "verify") == 0 ? 7u : static_cast<uint32_t>(std::strtoul(v, nullptr, 0)) & 3u;
            if ((m & 2u) != 0u)
                m |= 1u;
            if (m != 0u)
                std::fprintf(stderr, "[gs-inband] on (PS2X_GS_FLIP_INBAND=%s): equal-value writes do not wait%s%s\n", v,
                             (m & 2u) != 0u ? ", DISPFB1/2 travel in band" : "", (m & 4u) != 0u ? ", verify" : "");
            return m;
        }();
        return mode;
    }

    bool queueDisplayWrite(PS2Memory &memory, unsigned index, uint64_t value)
    {
        if ((flipInbandMode() & 2u) == 0u || t_onWorker || !ps2x::gsdisp::inbandCapable())
            return false;
        Worker *worker = s_worker;
        if (!worker || worker->memory != &memory)
            return false;
        // The bound: at most one flip (its two writes) queued and not applied. A third write waits for the GIF stage to
        // reach the oldest one, so the EE never runs more than one frame ahead of the workers.
        if (s_inbandQueued.load(std::memory_order_relaxed) - s_inbandApplied.load(std::memory_order_acquire) >= 2u)
        {
            const bool stats = waitStatsEnabled();
            const auto start = stats ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            traceEvent('W', 0xFFFFFFFFu);
            {
                GifStage &stage = worker->gif;
                std::unique_lock<std::mutex> lock(stage.mutex);
                stage.idleCv.wait(lock, [&]
                                  { return s_inbandQueued.load(std::memory_order_relaxed) - s_inbandApplied.load(std::memory_order_acquire) < 2u; });
            }
            traceEvent('w');
            if (stats)
                noteWait(WaitSite::GsPrivWrite, 0x8000u | index, std::chrono::steady_clock::now() - start, true);
        }
        ps2x::gsdisp::notePending(index);
        s_inbandQueued.fetch_add(1u, std::memory_order_relaxed);
        std::vector<Item> items(1);
        items[0].kind = ItemKind::GsPriv;
        const uint64_t fields[3] = {index, value,
                                    static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count())};
        items[0].data.assign(reinterpret_cast<const uint8_t *>(fields), reinterpret_cast<const uint8_t *>(fields) + sizeof(fields));
        enqueue(memory, std::move(items));
        return true;
    }

    bool settleInband(uint64_t dispfb1, uint64_t dispfb2)
    {
        if ((flipInbandMode() & 2u) == 0u || t_onWorker)
            return true;
        // A cutscene skip shows nothing new: the VSync goes out with the registers as they are, the EE does not wait. Its
        // lead stays bounded by queueDisplayWrite (one flip). TOA_CUTSCENE_SKIP_SETTLE=0 (tests): it waits.
        static const bool noSettle = []
        {
            const char *v = std::getenv("TOA_CUTSCENE_SKIP_SETTLE");
            return !(v && *v == '0');
        }();
        if (noSettle && ps2x::ff::skipping())
            return true;
        // Called once per field on the EE thread (GS::vblank), so the window below has a single user.
        struct Window
        {
            std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
            uint64_t fields = 0u, waits = 0u, early = 0u, stateEnds = 0u, stallEnds = 0u, checks = 0u, mismatches = 0u;
            double sumMs = 0.0, worstMs = 0.0;
        };
        static Window window;
        static uint64_t s_mismatchesShown = 0u;
        static uint32_t s_stallsShown = 0u;
        ++window.fields;
        bool settled = true;
        Worker *worker = s_worker;
        if (worker && s_inbandQueued.load(std::memory_order_relaxed) != s_inbandApplied.load(std::memory_order_acquire))
        {
            // The ends besides "applied": the worker stops (stop() clears s_worker and sets the stage's stop first), a
            // state save / load waits for the EE (it drains the workers itself, ps2_save_state.cpp), or the VU / GIF chain
            // made no progress for 1 s (a chain that waits for the EE, or a GS thread that runs no chunk, e.g. while the
            // renderer is replaced). While the chain moves (the GS thread included: a full queue holds the GIF stage until
            // the GS thread has run a batch of chunks) the wait goes on, as the drain at the write would: the EE is
            // blocked here, so the work ahead of the write is finite and every counter below only grows until it is done.
            // A give-up lets this VSync go out with the EE's registers before the write is applied (logged, counted).
            enum End : uint32_t { kApplied, kStopped, kState, kStalled } end = kApplied;
            struct Progress
            {
                uint64_t applied, vuJobs, gifJobs, gifPackets, gsChunks;
                size_t gifBytes;
                bool operator==(const Progress &o) const
                {
                    return applied == o.applied && vuJobs == o.vuJobs && gifJobs == o.gifJobs && gifPackets == o.gifPackets &&
                           gsChunks == o.gsChunks && gifBytes == o.gifBytes;
                }
            };
            constexpr auto kNoProgressLimit = std::chrono::seconds(1);
            const auto start = std::chrono::steady_clock::now();
            auto lastMove = start;
            Progress last{};
            size_t gifChunks = 0u;
            bool gifBusy = false;
            traceEvent('W', 0xFFFFFFFEu);
            {
                GifStage &stage = worker->gif;
                std::unique_lock<std::mutex> lock(stage.mutex);
                const auto progress = [&]
                {
                    return Progress{s_inbandApplied.load(std::memory_order_acquire), s_jobsDone.load(std::memory_order_acquire),
                                    s_gifJobsDone.load(std::memory_order_acquire), s_gifPacketsPassed.load(std::memory_order_relaxed),
                                    ps2xGsChunksExecuted(), stage.queuedBytes};
                };
                last = progress();
                for (;;)
                {
                    if (s_inbandQueued.load(std::memory_order_relaxed) == s_inbandApplied.load(std::memory_order_acquire))
                        break;
                    if (stage.stop || s_worker.load() != worker)
                    {
                        end = kStopped;
                        break;
                    }
                    if (ps2xStateRequestPending())
                    {
                        end = kState;
                        break;
                    }
                    const auto now = std::chrono::steady_clock::now();
                    const Progress current = progress();
                    if (!(current == last))
                    {
                        last = current;
                        lastMove = now;
                    }
                    else if (now - lastMove >= kNoProgressLimit)
                    {
                        end = kStalled;
                        gifChunks = stage.chunks.size();
                        gifBusy = stage.busy;
                        break;
                    }
                    // The GIF stage notifies after each chunk (an apply comes before that notify); the 2 ms bound re-checks
                    // the other ends and the progress, which nobody signals on this condition variable.
                    stage.idleCv.wait_until(lock, std::min(lastMove + kNoProgressLimit, now + std::chrono::milliseconds(2)));
                }
            }
            traceEvent('w');
            const auto waited = std::chrono::steady_clock::now() - start;
            const double ms = 1e-3 * static_cast<double>(std::chrono::duration_cast<std::chrono::microseconds>(waited).count());
            ++window.waits;
            ps2x::vuload::settleNs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(waited).count()), std::memory_order_relaxed);
            window.sumMs += ms;
            window.worstMs = std::max(window.worstMs, ms);
            if (waitStatsEnabled())
                noteWait(WaitSite::GsFlipVsync, end, waited, true);
            if (end != kApplied)
            {
                settled = false;
                ++window.early;
                window.stateEnds += end == kState ? 1u : 0u;
                window.stallEnds += end == kStalled ? 1u : 0u;
                if (end == kStalled && s_stallsShown < 100u)
                {
                    ++s_stallsShown;
                    const uint64_t queued = s_inbandQueued.load(std::memory_order_relaxed);
                    std::fprintf(stderr, "[gs-inband] vblank settle gave up after %.1f ms: no VU / GIF / GS progress for 1 s, %llu writes not applied "
                                         "(queued %llu, applied %llu); VU jobs done %llu of %llu kicks, GIF jobs done %llu, GIF packets %llu, "
                                         "GIF stage %zu chunks / %zu bytes queued, busy %d, GS chunks done %llu: this VSync carries the EE's registers\n",
                                 ms, static_cast<unsigned long long>(queued - last.applied), static_cast<unsigned long long>(queued),
                                 static_cast<unsigned long long>(last.applied), static_cast<unsigned long long>(last.vuJobs),
                                 static_cast<unsigned long long>(s_kicks.load(std::memory_order_relaxed)), static_cast<unsigned long long>(last.gifJobs),
                                 static_cast<unsigned long long>(last.gifPackets), gifChunks, last.gifBytes, gifBusy ? 1 : 0,
                                 static_cast<unsigned long long>(last.gsChunks));
                }
            }
        }
        if ((flipInbandMode() & 4u) != 0u && settled)
        {
            // verify: the DISPFB1/2 the VSync carries (the EE's) are the ones the GS side applied last, none pending.
            ++window.checks;
            const uint32_t pending1 = ps2x::gsdisp::g_inbandPending[ps2x::gsdisp::kDispfb1].load(std::memory_order_acquire);
            const uint32_t pending2 = ps2x::gsdisp::g_inbandPending[ps2x::gsdisp::kDispfb2].load(std::memory_order_acquire);
            const uint64_t gs1 = ps2x::gsdisp::load(ps2x::gsdisp::kDispfb1), gs2 = ps2x::gsdisp::load(ps2x::gsdisp::kDispfb2);
            if (gs1 != dispfb1 || gs2 != dispfb2 || pending1 != 0u || pending2 != 0u)
            {
                ++window.mismatches;
                if (s_mismatchesShown++ < 16u)
                    std::fprintf(stderr, "[gs-inband] verify mismatch at vblank: DISPFB1 EE 0x%llx GS 0x%llx, DISPFB2 EE 0x%llx GS 0x%llx, pending %u / %u\n",
                                 static_cast<unsigned long long>(dispfb1), static_cast<unsigned long long>(gs1), static_cast<unsigned long long>(dispfb2),
                                 static_cast<unsigned long long>(gs2), pending1, pending2);
            }
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - window.start >= std::chrono::seconds(5))
        {
            char verify[96] = "";
            if ((flipInbandMode() & 4u) != 0u)
                std::snprintf(verify, sizeof(verify), ", verify: %llu checks, %llu mismatches", static_cast<unsigned long long>(window.checks),
                              static_cast<unsigned long long>(window.mismatches));
            std::fprintf(stderr, "[gs-inband] vblank settle %.1f s: %llu fields, %llu waited (mean %.2f ms, max %.2f ms), %llu ended early (state request %llu, no progress for 1 s %llu)%s\n",
                         std::chrono::duration<double>(now - window.start).count(), static_cast<unsigned long long>(window.fields),
                         static_cast<unsigned long long>(window.waits), window.waits ? window.sumMs / static_cast<double>(window.waits) : 0.0, window.worstMs,
                         static_cast<unsigned long long>(window.early), static_cast<unsigned long long>(window.stateEnds),
                         static_cast<unsigned long long>(window.stallEnds), verify);
            window = Window{};
        }
        return settled;
    }

    namespace
    {
        struct Vu1Timing
        {
            Vu1TimingHooks hooks;
            bool enabled = false;
            double scale = 1.0;
            double share = 1.0; // setVu1Share
            bool primed = false;
            uint64_t accounted = 0;
            uint64_t busyUntil = 0;
            bool kickPending = false;
            uint64_t kickCycle = 0;
            bool blocking = false;
            bool hostPacing = false;
            uint64_t hostKickCycle = 0u;
            std::chrono::steady_clock::time_point hostKickTime{};
        };

        Vu1Timing &vu1Timing()
        {
            static Vu1Timing timing;
            return timing;
        }

        void syncVu(PS2Memory &memory)
        {
            if (t_onWorker)
                return;
            Worker *worker = s_worker;
            if (!worker || worker->memory != &memory)
                return;
            std::unique_lock<std::mutex> lock(worker->mutex);
            if (!waitStatsEnabled())
            {
                worker->idleCv.wait(lock, [&]
                                    { return worker->jobs.empty() && !worker->busy; });
                return;
            }
            const bool blocked = !worker->jobs.empty() || worker->busy;
            const auto start = std::chrono::steady_clock::now();
            worker->idleCv.wait(lock, [&]
                                { return worker->jobs.empty() && !worker->busy; });
            lock.unlock();
            noteWait(WaitSite::D1ChcrSync, 0u, std::chrono::steady_clock::now() - start, blocked);
        }
    }

    void setVu1Timing(Vu1TimingHooks hooks)
    {
        Vu1Timing &timing = vu1Timing();
        timing = Vu1Timing{};
        timing.hooks = std::move(hooks);
        double scale = 1.0;
        if (const char *value = std::getenv("PS2X_VU1_TIMING"))
            scale = std::atof(value);
        timing.scale = scale;
        timing.enabled = scale > 0.0 && timing.hooks.eeCycle && timing.hooks.vu1Cycles && timing.hooks.consumeEeCycles;
        const char *blocking = std::getenv("PS2X_VU1_TIMING_SYNC");
        timing.blocking = blocking && *blocking && *blocking != '0';
        const char *hostPacing = std::getenv("PS2X_VU1_HOST_PACING");
        timing.hostPacing = hostPacing && *hostPacing ? *hostPacing != '0' : s_hostPacingDefault.load(std::memory_order_relaxed);
        if (timing.enabled && !s_vu1ReaderReady.load(std::memory_order_acquire))
        {
            s_vu1CycleReader = timing.hooks.vu1Cycles;
            s_vu1ReaderReady.store(true, std::memory_order_release);
        }
    }

    void setVu1Share(double share)
    {
        vu1Timing().share = share;
    }

    void vu1Kick()
    {
        Vu1Timing &timing = vu1Timing();
        if (!timing.enabled || t_onWorker)
            return;
        if (timing.hostPacing)
        {
            timing.hostKickCycle = timing.hooks.eeCycle();
            timing.hostKickTime = std::chrono::steady_clock::now();
        }
        if (timing.kickPending)
            return;
        timing.kickPending = true;
        timing.kickCycle = timing.hooks.eeCycle();
    }

    namespace
    {
        enum class VblankWaitMode
        {
            Off,
            Always,
            Cadence,
        };

        VblankWaitMode vblankWaitMode()
        {
            static const VblankWaitMode mode = []
            {
                // Default off since B3.1 (2026-11-09, PC run v0-1109). With the wait on, a late vblank catches up at
                // most 2 ms (EeScheduler::processDueDeadlines), so a field that ran late lost its time for good: the
                // turning scenes ran at ~54 fields/s while the EE slept ~7.4 ms of each field. Off, all 23 fps_matrix
                // scenes were at or above cadence (albiore-turn gate 85.1 -> 94.9, 60 fps fights 59.9 flips p5).
                // "cadence": wait only at the vblank of the next flip (the default 2026-11-07..09); "1" / "always":
                // every vblank waits (the PCSX2 model); unset or "0": none.
                const char *v = std::getenv("PS2X_MTVU_VBLANK_WAIT");
                if (v && std::strcmp(v, "cadence") == 0)
                    return VblankWaitMode::Cadence;
                if (v && (*v == '1' || std::strcmp(v, "always") == 0))
                    return VblankWaitMode::Always;
                return VblankWaitMode::Off;
            }();
            return mode;
        }

        const char *vblankWaitName()
        {
            const VblankWaitMode mode = vblankWaitMode();
            return mode == VblankWaitMode::Off ? "off" : mode == VblankWaitMode::Always ? "always" : "cadence";
        }
    }

    bool vblankWaitEnabled()
    {
        return vblankWaitMode() != VblankWaitMode::Off;
    }

    uint64_t displayFlipCount() { return s_flips.load(std::memory_order_relaxed); }

    void noteDisplayFlip(uint32_t regOff, uint32_t value)
    {
        static uint32_t last[2] = {~0u, ~0u}; // DISPFB1, DISPFB2 (low word: FBP, FBW, PSM)
        uint32_t &previous = last[regOff == 0x90u ? 1 : 0];
        if (value == previous)
            return;
        previous = value;
        s_flips.fetch_add(1u, std::memory_order_relaxed);

        // PS2X_FLIP_STATS=1: at most once a second, the time since the process start and the totals of DISPFB1 and
        // DISPFB2 changes so far: the game's own frame rate, as PS2X_FRAME_TIMES' image_changed (PCSX2's GS) counts it.
        static const bool flipStats = []
        {
            const char *setting = std::getenv("PS2X_FLIP_STATS");
            return setting && *setting == '1';
        }();
        if (flipStats)
        {
            static uint64_t totals[2] = {0u, 0u};
            static auto lastPrint = s_processStart;
            ++totals[regOff == 0x90u ? 1 : 0];
            const auto now = std::chrono::steady_clock::now();
            if (now - lastPrint >= std::chrono::seconds(1))
            {
                lastPrint = now;
                // With the in-band flip the counts above lead the GS side: "applied" is the number of in-band writes the
                // GIF stage has stored so far (two a flip), the flips that have reached the GS.
                if ((flipInbandMode() & 2u) != 0u)
                    std::fprintf(stderr, "[flips] %.3f s: DISPFB1 %llu, DISPFB2 %llu, applied %llu\n",
                                 std::chrono::duration<double>(now - s_processStart).count(), static_cast<unsigned long long>(totals[0]),
                                 static_cast<unsigned long long>(totals[1]),
                                 static_cast<unsigned long long>(s_inbandApplied.load(std::memory_order_acquire)));
                else
                std::fprintf(stderr, "[flips] %.3f s: DISPFB1 %llu, DISPFB2 %llu\n",
                             std::chrono::duration<double>(now - s_processStart).count(),
                             static_cast<unsigned long long>(totals[0]), static_cast<unsigned long long>(totals[1]));
            }
        }
    }

    namespace
    {
        struct Cadence
        {
            bool started = false;
            uint64_t tick = 0u;     // the field last decided (the decision is repeated for a deferred vblank)
            bool wait = true;
            uint64_t flips = 0u;    // s_flips at the previous vblank
            uint64_t field = 0u;    // vblanks counted here
            uint64_t flipField = 0u; // the vblank the last flip followed (it is written in the vblank handler)
            bool flipped = false;   // a flip was seen at all
            std::array<uint8_t, 8> intervals{}; // fields between the last flips
            size_t next = 0u;
            uint64_t cadence = 1u;  // the shortest of them: the game's frame rate, not the rate a slow host reached
        };
        Cadence s_cadence; // EE thread

        bool decideCadence(Cadence &c, uint64_t vsyncTick)
        {
            if (c.started && vsyncTick == c.tick)
                return c.wait;
            c.started = true;
            c.tick = vsyncTick;
            ++c.field;
            const uint64_t flips = s_flips.load(std::memory_order_relaxed);
            if (flips != c.flips)
            {
                if (c.flipped)
                {
                    c.intervals[c.next] = static_cast<uint8_t>(std::clamp<uint64_t>(c.field - 1u - c.flipField, 1u, 4u));
                    c.next = (c.next + 1u) % c.intervals.size();
                    uint8_t shortest = 4u;
                    for (uint8_t interval : c.intervals)
                        if (interval != 0u)
                            shortest = std::min(shortest, interval);
                    c.cadence = shortest;
                }
                c.flipped = true;
                c.flipField = c.field - 1u;
                c.flips = flips;
            }
            // The next flip is due `cadence` vblanks after the last one: that vblank waits for the frame's render, the
            // ones in between let it run on. A host too slow for the game's rate therefore slows the game down there
            // (the flip stays on time in emulated time) instead of dropping frames.
            c.wait = !c.flipped || c.field - c.flipField >= c.cadence;
            return c.wait;
        }
    }

    bool vblankShouldWait(uint64_t vsyncTick)
    {
        if (vblankWaitMode() != VblankWaitMode::Cadence)
            return true;
        const bool fresh = !s_cadence.started || vsyncTick != s_cadence.tick;
        const bool wait = decideCadence(s_cadence, vsyncTick);
        if (fresh && !wait)
            traceEvent('s', static_cast<uint32_t>(s_cadence.cadence));
        return wait;
    }

    bool pipelineBusy(PS2Memory &memory)
    {
        Worker *worker = s_worker;
        if (!worker || worker->memory != &memory)
            return false;
        {
            std::lock_guard<std::mutex> lock(worker->mutex);
            if (worker->busy || !worker->jobs.empty())
                return true;
        }
        std::lock_guard<std::mutex> lock(worker->gif.mutex);
        return worker->gif.busy || !worker->gif.chunks.empty();
    }

    bool waitPipelineIdle(PS2Memory &memory, std::chrono::microseconds timeout)
    {
        Worker *worker = s_worker;
        if (!worker || worker->memory != &memory)
            return false;
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        {
            std::unique_lock<std::mutex> lock(worker->mutex);
            if (!worker->idleCv.wait_until(lock, deadline, [&] { return worker->jobs.empty() && !worker->busy; }))
                return true;
        }
        {
            GifStage &stage = worker->gif;
            std::unique_lock<std::mutex> lock(stage.mutex);
            if (!stage.idleCv.wait_until(lock, deadline, [&] { return stage.chunks.empty() && !stage.busy; }))
                return true;
        }
        return pipelineBusy(memory);
    }

    bool queueAnswerEnabled()
    {
        // Default on with PS2X_MTVU since B3 (2026-11-09, PC qa-1109); PS2X_MTVU_QUEUE_ANSWER=0 turns it off.
        static const bool enabled = [] { const char *v = std::getenv("PS2X_MTVU_QUEUE_ANSWER"); return !(v && *v == '0'); }();
        return enabled;
    }

    int queuedPath3Masked(PS2Memory &memory)
    {
        Worker *worker = s_worker;
        if (t_onWorker || !worker || worker->memory != &memory)
            return -1;
        {
            std::lock_guard<std::mutex> lock(worker->mutex);
            if (worker->jobs.empty() && !worker->busy)
            {
                s_shadow = Vif1Shadow{memory.vif1_regs.cycle & 0xFFFFu, memory.isPath3Masked()};
                return s_shadow.path3Masked ? 1 : 0;
            }
            if (queueAnswerEnabled() && scanLazy() == ScanLazy::On && !s_shadowBroken.load(std::memory_order_acquire))
                return scanQueue(*worker).path3Masked ? 1 : 0;
        }
        if (!queueAnswerEnabled() || s_shadowBroken.load(std::memory_order_acquire))
            return -1;
        return s_shadow.path3Masked ? 1 : 0;
    }

    bool vu1Busy(PS2Memory &memory)
    {
        Vu1Timing &timing = vu1Timing();
        if (!timing.enabled || t_onWorker)
            return false;
        Worker *worker = s_worker;
        if (timing.hostPacing && !vblankWaitEnabled() && timing.primed && timing.hostKickTime != std::chrono::steady_clock::time_point{} &&
            worker && worker->memory == &memory)
        {
            bool pending;
            {
                std::lock_guard<std::mutex> lock(worker->mutex);
                pending = worker->busy || !worker->jobs.empty();
            }
            if (pending)
            {
                const auto elapsed = std::chrono::steady_clock::now() - timing.hostKickTime;
                const uint64_t elapsedCycles = static_cast<uint64_t>(std::chrono::duration<double>(elapsed).count() * EeScheduler::kEeClockHz);
                const uint64_t target = timing.hostKickCycle + elapsedCycles;
                const uint64_t now = timing.hooks.eeCycle();
                if (target > now)
                    timing.hooks.consumeEeCycles(std::min<uint64_t>(target - now, 65536u));
                else
                    std::this_thread::yield();
                return true;
            }
        }
        const bool async = !timing.blocking && timing.primed && worker && worker->memory == &memory;
        if (!async)
            syncVu(memory);
        const uint64_t total = async ? std::max(timing.accounted, s_vu1Completed.load(std::memory_order_acquire)) : timing.hooks.vu1Cycles();
        uint64_t now = timing.hooks.eeCycle();
        if (!timing.primed)
        {
            timing.primed = true;
            timing.accounted = total;
            timing.busyUntil = now;
            timing.kickPending = false;
            return false;
        }
        if (total > timing.accounted)
        {
            const uint64_t work = static_cast<uint64_t>(static_cast<double>(total - timing.accounted) * timing.scale * timing.share);
            const uint64_t start = timing.kickPending ? std::max(timing.busyUntil, timing.kickCycle) : timing.busyUntil;
            timing.busyUntil = start + work;
            timing.accounted = total;
            timing.kickPending = false;
        }
        if (now >= timing.busyUntil)
            return false;
        if (waitStatsEnabled())
            noteWait(WaitSite::D1ChcrBusy, 0u,
                     std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                         std::chrono::duration<double>(static_cast<double>(timing.busyUntil - now) / EeScheduler::kEeClockHz)),
                     true);
        timing.hooks.consumeEeCycles(timing.busyUntil - now);
        now = timing.hooks.eeCycle();
        return now < timing.busyUntil;
    }

    void sync(PS2Memory &memory, WaitSite site, uint32_t detail)
    {
        if (t_onWorker)
            return;
        Worker *worker = s_worker;
        if (!worker || worker->memory != &memory)
            return;
        traceEvent('W', vu1Timing().hooks.eeCycle ? static_cast<uint32_t>(vu1Timing().hooks.eeCycle() >> 10) : 0u); // EE cycle / 1024
        const bool stats = waitStatsEnabled();
        const auto start = stats ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        bool blocked = false;
        {
            std::unique_lock<std::mutex> lock(worker->mutex);
            blocked = !worker->jobs.empty() || worker->busy;
            worker->idleCv.wait(lock, [&]
                                { return worker->jobs.empty() && !worker->busy; });
        }
        GifStage &stage = worker->gif;
        {
            std::unique_lock<std::mutex> lock(stage.mutex);
            blocked = blocked || !stage.chunks.empty() || stage.busy;
            stage.idleCv.wait(lock, [&]
                              { return stage.chunks.empty() && !stage.busy; });
        }
        // Every queued job has run now (keeps the job count right if a job was dropped, e.g. at a rebind).
        {
            const uint64_t kicks = s_kicks.load(std::memory_order_relaxed);
            uint64_t done = s_jobsDone.load(std::memory_order_acquire);
            while (done < kicks && !s_jobsDone.compare_exchange_weak(done, kicks, std::memory_order_acq_rel))
            {
            }
            uint64_t gifDone = s_gifJobsDone.load(std::memory_order_acquire);
            while (gifDone < kicks && !s_gifJobsDone.compare_exchange_weak(gifDone, kicks, std::memory_order_acq_rel))
            {
            }
        }
        traceEvent('w');
        if (stats)
            noteWait(site, detail, std::chrono::steady_clock::now() - start, blocked);
    }

    bool dmaEndDeferEnabled()
    {
        static const bool enabled = []
        {
            const char *v = std::getenv("PS2X_MTVU_DMA_END");
            if (v && *v)
                return *v != '0';
            // Default on (2026-11-07) so that 0x1A37D8's polls ran after the VU job; with the polls answered from the
            // queue (PS2X_MTVU_QUEUE_ANSWER) they do not wait, and the end comes at the kick as without PS2X_MTVU.
            return !queueAnswerEnabled();
        }();
        return enabled;
    }

    uint64_t lastJobSeq() { return s_kicks.load(std::memory_order_relaxed); }

    namespace
    {
        std::function<void()> s_dmaEndFinish; // EE thread
        bool s_dmaEndRaised = false;          // EE thread

        void waitJobDone(PS2Memory &memory, uint64_t jobSeq)
        {
            if (t_onWorker || s_jobsDone.load(std::memory_order_acquire) >= jobSeq)
                return;
            Worker *worker = s_worker;
            if (!worker || worker->memory != &memory)
                return;
            std::unique_lock<std::mutex> lock(worker->mutex);
            // A job counts as done before the worker takes the lock to go idle, so the idle notification wakes this;
            // idle with no jobs means every job has run.
            worker->idleCv.wait(lock, [&]
                                { return s_jobsDone.load(std::memory_order_acquire) >= jobSeq || (worker->jobs.empty() && !worker->busy); });
        }
    }

    void deferDmaEnd(uint64_t jobSeq, std::function<void()> finish)
    {
        if (s_dmaEndJob.load(std::memory_order_acquire) != 0u && s_dmaEndFinish)
        {
            // An end still pending (the channel ran again without a register write in between): it ends now, as before.
            std::function<void()> previous = std::move(s_dmaEndFinish);
            s_dmaEndFinish = nullptr;
            s_dmaEndJob.store(0u, std::memory_order_release);
            previous();
            s_dmaEndRaised = true;
        }
        if (jobSeq == 0u) // no job was ever queued: nothing to wait for
        {
            if (finish)
                finish();
            s_dmaEndRaised = true;
            return;
        }
        s_dmaEndFinish = std::move(finish);
        s_dmaEndJob.store(jobSeq, std::memory_order_release);
        traceEvent('a', static_cast<uint32_t>(jobSeq));
    }

    bool dmaEndPending() { return s_dmaEndJob.load(std::memory_order_relaxed) != 0u; }

    bool dmaEndReady()
    {
        const uint64_t job = s_dmaEndJob.load(std::memory_order_acquire);
        return job != 0u && s_gifJobsDone.load(std::memory_order_acquire) >= job;
    }

    bool finishDeferredDmaEnd(PS2Memory &memory, bool wait, uint32_t why)
    {
        const uint64_t job = s_dmaEndJob.load(std::memory_order_acquire);
        if (job == 0u)
            return false;
        // Delivered on its own once the job's GIF output is done; forced (wait: a VIF1 register write, a save) only once
        // the VU job has run: waiting for the GIF too could wait for a SIGNAL the EE has yet to clear.
        if (s_gifJobsDone.load(std::memory_order_acquire) < job)
        {
            if (!wait)
                return false;
            if (s_jobsDone.load(std::memory_order_acquire) < job)
            {
                const auto start = std::chrono::steady_clock::now();
                waitJobDone(memory, job);
                if (waitStatsEnabled())
                    noteWait(WaitSite::DmaEnd, why, std::chrono::steady_clock::now() - start, true);
            }
        }
        return endDeferredDmaNow(why);
    }

    bool endDeferredDmaNow(uint32_t why)
    {
        if (s_dmaEndJob.load(std::memory_order_acquire) == 0u)
            return false;
        s_dmaEndJob.store(0u, std::memory_order_release);
        std::function<void()> finish = std::move(s_dmaEndFinish);
        s_dmaEndFinish = nullptr;
        if (finish)
            finish();
        s_dmaEndRaised = true;
        traceEvent('A', why);
        return true;
    }

    bool dmaEndRaised() { return s_dmaEndRaised; } // EE thread

    bool takeDmaEndRaised()
    {
        const bool raised = s_dmaEndRaised;
        s_dmaEndRaised = false;
        return raised;
    }

    void stop(PS2Memory &memory)
    {
        Worker *worker = nullptr;
        {
            std::lock_guard<std::mutex> lock(s_bindMutex);
            if (!s_worker.load() || s_worker.load()->memory != &memory)
                return;
            worker = s_worker;
            s_worker.store(nullptr);
        }
        {
            std::lock_guard<std::mutex> lock(worker->mutex);
            worker->stop = true;
        }
        worker->workCv.notify_all();
        if (worker->thread.joinable())
            worker->thread.join();
        {
            std::lock_guard<std::mutex> lock(worker->gif.mutex);
            worker->gif.stop = true;
        }
        worker->gif.workCv.notify_all();
        if (worker->gif.thread.joinable())
            worker->gif.thread.join();
        delete worker;
    }

    void saveTimingState(ps2x::state::Writer &out)
    {
        Vu1Timing &timing = vu1Timing();
        ps2x::state::fields(out, timing.primed, timing.accounted, timing.busyUntil, timing.kickPending, timing.kickCycle);
    }

    void loadTimingState(ps2x::state::Reader &in)
    {
        Vu1Timing &timing = vu1Timing();
        ps2x::state::fields(in, timing.primed, timing.accounted, timing.busyUntil, timing.kickPending, timing.kickCycle);
        timing.hostKickCycle = timing.hooks.eeCycle ? timing.hooks.eeCycle() : 0u;
        timing.hostKickTime = std::chrono::steady_clock::now();
        if (s_vu1ReaderReady.load(std::memory_order_acquire))
            s_vu1Completed.store(s_vu1CycleReader(), std::memory_order_release);
    }
}
