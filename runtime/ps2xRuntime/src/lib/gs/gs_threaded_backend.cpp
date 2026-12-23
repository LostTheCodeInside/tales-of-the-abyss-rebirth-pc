#include "runtime/gs/gs_threaded_backend.h"
#include "runtime/gs/gs_flip_hold.h"
#include "runtime/gs/gs_levelb.h" // level B at 60: marker batches
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_gpu_backend.h"
#include "runtime/gs/gs_pcsx2_backend.h"
#include "runtime/gs/gs_shared_present.h"
#include "runtime/ps2_fast_forward.h"
#include "runtime/vu_load.h"
#include "ThreadPriority.h"
#include "ThreadNaming.h"

#if defined(PS2X_HAS_SDL3)
#include <SDL3/SDL_timer.h>
#endif

#include <atomic>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <tuple>
#include <vector>
#include <xmmintrin.h>
#if defined(_WIN32)
// ThreadNaming.h declares its own HANDLE, which clashes with <windows.h> (as in ps2_async_vif.cpp)
extern "C" __declspec(dllimport) int WINAPI QueryThreadCycleTime(HANDLE, unsigned long long *);
#else
#include <time.h>
#endif

namespace
{
    // Asynchronous readback of tiny local->host transfers (docs/PROGRESS.md §50). Urban Reign reads an 8x8 block of the
    // depth buffer about once a frame (its light-flare visibility test, sub_003155F8). Synchronously, each one waits for
    // the GS thread to finish everything queued and for the GPU (~9.5% of the game thread in the heaviest map). For such
    // transfers the game gets the data of the previous transfer with the same buffer, format and size (one frame
    // late; the position is not part of the key since the flare moves with the camera), and the GS thread reads the
    // new block in the background. The first time, it is read synchronously as before. Other downloads stay exact.
    // PS2X_GS_ASYNC_READBACK=0 turns it off; =all also covers 8x8 color blocks.
    int asyncReadbackMode()
    {
        static const int mode = []
        {
            const char *v = std::getenv("PS2X_GS_ASYNC_READBACK");
            if (v && *v == '0')
                return 0;
            if (v && std::strcmp(v, "all") == 0)
                return 2;
            return 1;
        }();
        return mode;
    }

    bool isDepthFormat(uint8_t psm)
    {
        return psm == 0x30u || psm == 0x31u || psm == 0x32u || psm == 0x3Au;
    }

    uint32_t bitsPerPixel(uint8_t psm)
    {
        switch (psm)
        {
        case 0x00u: case 0x30u: return 32u;
        case 0x01u: case 0x31u: return 24u;
        case 0x02u: case 0x0Au: case 0x32u: case 0x3Au: return 16u;
        case 0x13u: return 8u;
        case 0x14u: return 4u;
        default: return 0u;
        }
    }

    using ReadbackKey = std::tuple<uint32_t, uint8_t, uint8_t, uint16_t, uint16_t>; // sbp, sbw, spsm, w, h

    struct AsyncReadback
    {
        std::mutex mutex;
        std::map<ReadbackKey, std::vector<uint8_t>> cache;
        // EE side: bytes of a cache hit being consumed instead of the GS thread's transfer.
        std::vector<uint8_t> serve;
        size_t servePos = 0u;
        bool serving = false;
        // EE side: a first (synchronous) transfer whose bytes go into the cache as they are consumed.
        bool capturing = false;
        ReadbackKey captureKey{};
        size_t captureExpected = 0u;
        std::vector<uint8_t> capture;
        // GS thread side: refreshes queued by cache hits.
        std::deque<std::pair<ReadbackKey, GSTransferCommand>> refresh;
        GSRasterBackend *inner = nullptr; // the backend whose GS thread runs the refreshes
        uint64_t hits = 0u, misses = 0u;
    };
    AsyncReadback g_readback;

    constexpr size_t kPublishBytes = 64u * 1024u;
    constexpr size_t kMaxPendingChunks = 256u;
    std::atomic<bool> s_enabledByDefault{false};
    std::atomic<bool> s_gpuByDefault{false};
    std::atomic<GSThreadedBackend::Factory> s_factory{nullptr};

    // PS2X_GS_DISCARD_DRAWS=1 (tests) or a running cutscene skip (ps2x::ff::setDiscardDraws): draw commands dropped.
    bool discardDraws()
    {
        static const bool discard = []
        {
            const char *value = std::getenv("PS2X_GS_DISCARD_DRAWS");
            return value && *value && *value != '0';
        }();
        return discard || ps2x::ff::discardDraws();
    }

    struct LoadClutArgs
    {
        GSTex0Reg tex0;
        GSTexClutReg texclut;
    };

    struct WriteVramArgs
    {
        uint32_t psm;
        uint32_t base;
        uint32_t bw;
        uint32_t x;
        uint32_t y;
        uint32_t value;
    };

    template <typename T>
    T readAt(const uint8_t *data)
    {
        T value;
        std::memcpy(&value, data, sizeof(T));
        return value;
    }

    bool presentPaceRequested()
    {
        static const bool requested = []
        {
            const char *value = std::getenv("PS2X_PRESENT_PACE");
            return value && *value && *value != '0';
        }();
        return requested;
    }

    // A vsync op's payload: the privileged registers and when the game thread ended the field.
    struct VSyncOp
    {
        GSVSyncRegs regs;
        std::chrono::steady_clock::time_point issued;
    };

    std::atomic<std::chrono::steady_clock::rep> s_lastVSyncIssued{0};

    // FieldEnd's record: the field end per tick, slot tick % 16. The tick is cleared while its time is written and
    // set after it, so a reader that sees the same tick before and after reading the time has that tick's time.
    constexpr size_t kFieldEnds = 16;
    constexpr uint64_t kNoTick = ~0ull;
    std::atomic<uint64_t> s_fieldEndTick[kFieldEnds] = {kNoTick, kNoTick, kNoTick, kNoTick, kNoTick, kNoTick, kNoTick, kNoTick,
                                                         kNoTick, kNoTick, kNoTick, kNoTick, kNoTick, kNoTick, kNoTick, kNoTick};
    std::atomic<std::chrono::steady_clock::rep> s_fieldEndAt[kFieldEnds] = {};

    // NoteVsyncPresentDeclined's tick + 1 (0: none, or taken).
    std::atomic<uint64_t> s_declinedTick{0u};

    // Chunks executed by every GS thread: the progress asyncvif::settleInband (PS2X_GS_FLIP_INBAND bit 2) watches while
    // the GIF stage waits for room in the queue (gc-play-1126).
    std::atomic<uint64_t> s_chunksExecuted{0u};
}

void GSThreadedBackend::NoteVsyncPresentDeclined(uint64_t vsyncTick)
{
    s_declinedTick.store(vsyncTick + 1u, std::memory_order_release);
}

bool GSThreadedBackend::TakeVsyncPresentDeclined(uint64_t vsyncTick)
{
    uint64_t expected = vsyncTick + 1u;
    return s_declinedTick.compare_exchange_strong(expected, 0u, std::memory_order_acq_rel, std::memory_order_acquire);
}

bool GSThreadedBackend::VsyncPresentDeclinedPending(uint64_t vsyncTick)
{
    return s_declinedTick.load(std::memory_order_acquire) == vsyncTick + 1u;
}

std::chrono::steady_clock::time_point GSThreadedBackend::LastVSyncIssued()
{
    return std::chrono::steady_clock::time_point(std::chrono::steady_clock::duration(s_lastVSyncIssued.load(std::memory_order_relaxed)));
}

// ps2_async_vif.cpp (settleInband): chunks the GS threads have executed so far.
uint64_t ps2xGsChunksExecuted() { return s_chunksExecuted.load(std::memory_order_relaxed); }

void GSThreadedBackend::NoteFieldEnd(std::chrono::steady_clock::time_point when, uint64_t vsyncTick)
{
    s_lastVSyncIssued.store(when.time_since_epoch().count(), std::memory_order_relaxed);
    const size_t slot = static_cast<size_t>(vsyncTick % kFieldEnds);
    s_fieldEndTick[slot].store(kNoTick); // seq_cst throughout: once per field
    s_fieldEndAt[slot].store(when.time_since_epoch().count());
    s_fieldEndTick[slot].store(vsyncTick);
}

std::chrono::steady_clock::time_point GSThreadedBackend::FieldEnd(uint64_t vsyncTick)
{
    const size_t slot = static_cast<size_t>(vsyncTick % kFieldEnds);
    if (vsyncTick == kNoTick || s_fieldEndTick[slot].load() != vsyncTick)
        return {};
    const std::chrono::steady_clock::rep at = s_fieldEndAt[slot].load();
    if (s_fieldEndTick[slot].load() != vsyncTick)
        return {}; // rewritten meanwhile (16 fields later)
    return std::chrono::steady_clock::time_point(std::chrono::steady_clock::duration(at));
}

namespace
{
// EnqueueInOrderOnActive: the active threaded back end and the jobs in queue order; Op::Call carries a pointer to the relay, which
// takes the oldest one. The active one is the FIRST live back end (the main GS's): one made while it lives does not take its place
// (nft-save-pic: the native frame rate wrapper's inner GS gets a placeholder back end from MakeDefault for a moment, an isolated GS
// has its own), and such a one's destructor leaves the active one and its parked jobs alone. When the active one ends, the newest
// live one takes over (a back end swap makes the new one before the old one ends).
std::mutex g_activeMutex; // the active back end and the live list; held briefly by an enqueue request, a constructor and a destructor
std::mutex g_orderedMutex; // the job list only, never held across an enqueue (the GS thread takes it in the relay)
GSThreadedBackend *g_activeBackend = nullptr;
std::vector<GSThreadedBackend *> g_liveBackends; // in construction order
std::atomic<GSThreadedBackend *> g_markerOwner{nullptr}; // g_activeBackend, readable without the mutex: only its stream takes the parked jobs
std::deque<std::function<void()>> g_orderedJobs;
// sf2c: a job asked for by a thread that must not wait (the EE at a menu open) is parked here and goes into the stream, in front of
// the next op any producer enqueues (a field's vsync op at the latest): the caller never touches the producer mutex or the queue.
std::deque<std::function<void()>> g_pendingMarkers; // under g_orderedMutex
std::atomic<bool> g_markerPending{false};

// PS2X_GS_PACKET_LOCK=1 (gif-lock-1123, default off; GSThreadedBackend::ProducerScope). g_packetLockBackend is the back
// end the knob was read for (the first one made; an isolated GS's back end keeps the lock per op). t_producerScope names
// the back end whose m_producerMutex this thread holds through a scope. The two counters are written under that mutex.
std::atomic<bool> g_packetLock{false};
std::atomic<GSThreadedBackend *> g_packetLockBackend{nullptr};
thread_local const GSThreadedBackend *t_producerScope = nullptr;
uint64_t g_scopeCount = 0u;
uint64_t g_scopeOps = 0u;
constexpr uint64_t kScopeReportAt = 65536u;
const std::function<void()> g_orderedRelay = []
{
    std::function<void()> job;
    {
        std::lock_guard<std::mutex> lock(g_orderedMutex);
        if (g_orderedJobs.empty())
            return;
        job = std::move(g_orderedJobs.front());
        g_orderedJobs.pop_front();
    }
    job();
};
} // namespace

class GSThreadedBackend::ProducerGuard
{
public:
    explicit ProducerGuard(const GSThreadedBackend &self)
        : m_mutex(t_producerScope == &self ? nullptr : &self.m_producerMutex)
    {
        if (m_mutex)
            m_mutex->lock();
    }
    ~ProducerGuard()
    {
        if (m_mutex)
            m_mutex->unlock();
    }
    ProducerGuard(const ProducerGuard &) = delete;
    ProducerGuard &operator=(const ProducerGuard &) = delete;

private:
    std::mutex *m_mutex;
};

// Drain's wait inside a ProducerScope: the producer mutex is free for the wait and held again after it.
class GSThreadedBackend::ProducerPause
{
public:
    explicit ProducerPause(const GSThreadedBackend &self)
        : m_mutex(t_producerScope == &self ? &self.m_producerMutex : nullptr)
    {
        if (m_mutex)
            m_mutex->unlock();
    }
    ~ProducerPause()
    {
        if (m_mutex)
            m_mutex->lock();
    }
    ProducerPause(const ProducerPause &) = delete;
    ProducerPause &operator=(const ProducerPause &) = delete;

private:
    std::mutex *m_mutex;
};

GSThreadedBackend::ProducerScope::ProducerScope(GSRasterBackend *backend)
{
    if (!backend || !g_packetLock.load(std::memory_order_relaxed))
        return;
    GSThreadedBackend *self = g_packetLockBackend.load(std::memory_order_acquire);
    // Not the knob's back end, or this thread has a scope open already (a packet processed inside a packet).
    if (!self || static_cast<GSRasterBackend *>(self) != backend || t_producerScope != nullptr)
        return;
    self->m_producerMutex.lock();
    t_producerScope = self;
    m_owner = self;
    if (++g_scopeCount == kScopeReportAt)
        std::fprintf(stderr, "[gs] PS2X_GS_PACKET_LOCK: %llu GIF packets held the producer lock, %llu ops inside (%.1f a packet)\n",
                     static_cast<unsigned long long>(g_scopeCount), static_cast<unsigned long long>(g_scopeOps),
                     static_cast<double>(g_scopeOps) / static_cast<double>(g_scopeCount));
}

GSThreadedBackend::ProducerScope::~ProducerScope()
{
    if (!m_owner)
        return;
    t_producerScope = nullptr;
    m_owner->m_producerMutex.unlock();
}

GSThreadedBackend::GSThreadedBackend(std::unique_ptr<GSRasterBackend> inner)
    : m_inner(std::move(inner))
{
    {
        std::lock_guard<std::mutex> lock(g_activeMutex);
        g_liveBackends.push_back(this);
        if (!g_activeBackend)
        {
            g_activeBackend = this;
            g_markerOwner.store(this, std::memory_order_release);
        }
    }
    m_rawGif = m_inner && m_inner->WantsRawGif();
    const char *compact = std::getenv("PS2X_GS_COMPACT_QUEUE");
    m_compactQueue = !compact || *compact != '0';
    if (const char *packetLock = std::getenv("PS2X_GS_PACKET_LOCK"); packetLock && *packetLock == '1')
    {
        GSThreadedBackend *none = nullptr;
        if (g_packetLockBackend.compare_exchange_strong(none, this, std::memory_order_acq_rel))
        {
            g_packetLock.store(true, std::memory_order_release);
            // Read for this back end; the "GIF packets held the producer lock" line (ProducerScope) shows that packets really used it
            // (they do not with a raw-GIF stream, or when the front end's back end is a wrapper around this one, as PS2X_GS_RECORD's).
            std::fprintf(stderr, "[gs] PS2X_GS_PACKET_LOCK: the GIF front end takes the producer lock once a GIF packet\n");
        }
    }
    // 64 chunks (4 MB) in flight by default instead of 8: the game thread produces draws in bursts (each VU1 job's
    // XGKICK output) and waited for room ~8.6% of the time in Urban Reign's heaviest 4-fighter map while this thread
    // sat idle the rest of the frame (37.6/40.2 -> 44.6 FPS; 256 gives the same as 64).
    m_queueChunkLimit = 64u;
    if (const char *limit = std::getenv("PS2X_GS_QUEUE_CHUNKS"))
        m_queueChunkLimit = static_cast<size_t>(std::clamp(std::atoi(limit), 1, static_cast<int>(kMaxPendingChunks)));
    m_open.reserve(kPublishBytes + 4096u);
    if (const char *wake = std::getenv("PS2X_GS_WAKE_BATCH"))
        m_wakeBatch = *wake == '1';
    m_pcsx2 = dynamic_cast<GSPcsx2Backend *>(m_inner.get());
    // PS2X_FRAME_RATE (finding 021): its present holds end, and its in-between images are skipped, while the game
    // thread waits for this thread or this thread is 2 fields behind (both on this thread). PCSX2's GS and the native
    // renderer (src/render) take the probe.
    const bool interp = m_inner && m_rawGif &&
                        m_inner->SetFrameRateWaitProbe([this]
                                                       { return m_syncWaiters.load(std::memory_order_acquire) != 0u ||
                                                                m_producerWaiting.load(std::memory_order_acquire) ||
                                                                m_vsyncsQueued.load(std::memory_order_acquire) >= m_vsyncsDone + 2u; });
    if (interp)
    {
        m_inner->SetFrameRateBehindProbe([this]
                                         {
                                             const uint64_t queued = m_vsyncsQueued.load(std::memory_order_acquire);
                                             return queued > m_vsyncsDone ? queued - m_vsyncsDone : uint64_t{0};
                                         });
        // A frame is held up to its vsync and the presents hold up to a field (as PS2X_PRESENT_PACE).
        if (!std::getenv("PS2X_GS_QUEUE_CHUNKS"))
            m_queueChunkLimit = 128u;
        if (presentPaceRequested())
            std::fprintf(stderr, "[gs] PS2X_PRESENT_PACE ignored: PS2X_FRAME_RATE paces the presents\n");
    }
    else if (presentPaceRequested())
    {
        m_pace.enabled = m_pcsx2 != nullptr;
        // A 2-field hold with ~1.7 MB of GIF data per field (the turning world map, p95) comes close to 64 chunks.
        if (m_pace.enabled && !std::getenv("PS2X_GS_QUEUE_CHUNKS"))
            m_queueChunkLimit = 128u;
        if (m_pace.enabled)
            std::fprintf(stderr, "[gs] PS2X_PRESENT_PACE: new images presented on a field schedule (GS thread), "
                                 "%zu queue chunks\n", m_queueChunkLimit);
        else
            std::fprintf(stderr, "[gs] PS2X_PRESENT_PACE ignored: only PCSX2's GS presents at the vsync\n");
    }
    m_roomWake = m_queueChunkLimit - std::max<size_t>(1u, m_queueChunkLimit / 4u);
    if (m_wakeBatch)
        std::fprintf(stderr, "[gs] PS2X_GS_WAKE_BATCH: the game thread waiting for room is woken at %zu of %zu queue chunks\n",
                     m_roomWake, m_queueChunkLimit);
    m_worker = std::thread([this]
                           { WorkerLoop(); });
}

GSThreadedBackend::~GSThreadedBackend()
{
    if (GSThreadedBackend *self = this; g_packetLockBackend.compare_exchange_strong(self, nullptr, std::memory_order_acq_rel))
        g_packetLock.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(g_activeMutex);
        g_liveBackends.erase(std::remove(g_liveBackends.begin(), g_liveBackends.end(), this), g_liveBackends.end());
        if (g_activeBackend == this)
        {
            // The parked and relayed jobs name this back end: they go with it.
            g_activeBackend = g_liveBackends.empty() ? nullptr : g_liveBackends.back();
            g_markerOwner.store(g_activeBackend, std::memory_order_release);
            std::lock_guard<std::mutex> jobs(g_orderedMutex);
            g_orderedJobs.clear();
            g_pendingMarkers.clear();
            g_markerPending.store(false, std::memory_order_relaxed);
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        m_stop = true;
        m_pending.clear();
    }
    m_workCv.notify_all();
    if (m_worker.joinable())
        m_worker.join();
}

std::unique_ptr<GSRasterBackend> GSThreadedBackend::MakeDefault()
{
    const char *value = std::getenv("PS2X_GS_THREAD");
    const bool enabled = (value && *value) ? *value != '0' : s_enabledByDefault.load();
    const char *gpu = std::getenv("PS2X_GS_GPU");
    const bool useGpu = (gpu && *gpu) ? *gpu != '0' : s_gpuByDefault.load();
    if (const Factory factory = s_factory.load())
        if (std::unique_ptr<GSRasterBackend> backend = factory())
            return std::make_unique<GSThreadedBackend>(std::move(backend));
    if (GSPcsx2Backend::Requested())
        return std::make_unique<GSThreadedBackend>(std::make_unique<GSPcsx2Backend>());
    if (useGpu)
        return std::make_unique<GSThreadedBackend>(std::make_unique<GSGpuBackend>());
    if (!enabled)
        return std::make_unique<GSCpuBackend>();
    return std::make_unique<GSThreadedBackend>(std::make_unique<GSCpuBackend>());
}

void GSThreadedBackend::SetEnabledByDefault(bool enabled)
{
    s_enabledByDefault.store(enabled);
}

void GSThreadedBackend::SetGpuByDefault(bool enabled)
{
    s_gpuByDefault.store(enabled);
}

void GSThreadedBackend::SetFactory(Factory factory)
{
    s_factory.store(factory);
}

void GSThreadedBackend::Enqueue(Op op, const void *payload, uint32_t size)
{
    if (t_producerScope == this)
    {
        ++g_scopeOps; // this thread holds m_producerMutex through its ProducerScope
        EnqueueLocked(op, payload, size);
        return;
    }
    std::lock_guard<std::mutex> lock(m_producerMutex);
    EnqueueLocked(op, payload, size);
}

void GSThreadedBackend::EnqueueLocked(Op op, const void *payload, uint32_t size)
{
    // Only the active back end's stream takes the parked jobs (they run with its inner back end, on its GS thread).
    if (g_markerPending.load(std::memory_order_relaxed) && g_markerOwner.load(std::memory_order_acquire) == this &&
        g_markerPending.exchange(false, std::memory_order_acq_rel)) [[unlikely]]
    {
        size_t count = 0u;
        {
            std::lock_guard<std::mutex> jobs(g_orderedMutex);
            count = g_pendingMarkers.size();
            for (auto &job : g_pendingMarkers)
                g_orderedJobs.push_back(std::move(job));
            g_pendingMarkers.clear();
        }
        const std::function<void()> *relay = &g_orderedRelay;
        for (size_t i = 0u; i < count; ++i)
            EnqueueLocked(Op::Call, &relay, sizeof(relay)); // in front of the op being enqueued
    }
    const uint32_t csr = _mm_getcsr();
    if (csr != m_lastMxcsr)
    {
        m_lastMxcsr = csr;
        const uint8_t header = static_cast<uint8_t>(Op::Mxcsr);
        const uint32_t csrSize = sizeof(csr);
        m_open.push_back(header);
        m_open.insert(m_open.end(), reinterpret_cast<const uint8_t *>(&csrSize), reinterpret_cast<const uint8_t *>(&csrSize) + 4);
        m_open.insert(m_open.end(), reinterpret_cast<const uint8_t *>(&csr), reinterpret_cast<const uint8_t *>(&csr) + 4);
    }
    const auto append = [&](Op kind, const void *bytes, uint32_t length)
    {
        uint8_t header[5];
        header[0] = static_cast<uint8_t>(kind);
        std::memcpy(header + 1u, &length, sizeof(length));
        m_open.insert(m_open.end(), header, header + sizeof(header));
        if (length)
            m_open.insert(m_open.end(), static_cast<const uint8_t *>(bytes), static_cast<const uint8_t *>(bytes) + length);
    };
    if (op == Op::Submit && m_compactQueue)
    {
        // One primitive per vertex kick, so this runs ~a million times a second on the GIF thread. The records are
        // built in a fixed-size local buffer (copies of known size, inlined) and appended with one insert, instead of
        // 2-3 vector inserts of variable size, each an out-of-line memmove of a few dozen bytes (PROGRESS §70).
        const auto &draw = *static_cast<const GSPrimitiveBatch *>(payload);
        constexpr uint32_t kStateBytes = sizeof(draw.state);
        constexpr uint32_t kVertexBytes = static_cast<uint32_t>(offsetof(GSPrimitiveBatch, state));
        alignas(16) uint8_t record[2u * 5u + kStateBytes + kVertexBytes];
        size_t used = 0u;
        if (!m_drawStateValid || std::memcmp(&m_lastDrawState, &draw.state, kStateBytes) != 0)
        {
            std::memcpy(&m_lastDrawState, &draw.state, kStateBytes);
            m_drawStateValid = true;
            record[used] = static_cast<uint8_t>(Op::DrawState);
            std::memcpy(record + used + 1u, &kStateBytes, sizeof(kStateBytes));
            std::memcpy(record + used + 5u, &draw.state, kStateBytes);
            used += 5u + kStateBytes;
        }
        record[used] = static_cast<uint8_t>(Op::Vertices);
        std::memcpy(record + used + 1u, &kVertexBytes, sizeof(kVertexBytes));
        std::memcpy(record + used + 5u, &draw, kVertexBytes);
        used += 5u + kVertexBytes;
        m_open.insert(m_open.end(), record, record + used);
    }
    else
        append(op, payload, size);
    if (m_open.size() >= kPublishBytes)
        PublishLocked();
}

void GSThreadedBackend::PublishLocked()
{
    if (m_open.empty())
        return;
    std::vector<uint8_t> next;
    {
        std::unique_lock<std::mutex> lock(m_queueMutex);
        ++m_roomWaiters;
        m_doneCv.wait(lock, [&]
                      {
                          const bool room = m_stop || m_pending.size() < m_queueChunkLimit;
                          m_producerWaiting.store(!room, std::memory_order_release); // ends a present hold
                          return room; });
        --m_roomWaiters;
        m_pending.push_back(std::move(m_open));
        ++m_published;
        if (!m_spare.empty())
        {
            next = std::move(m_spare.back());
            m_spare.pop_back();
        }
    }
    m_workCv.notify_one();
    next.clear();
    m_open = std::move(next);
    if (m_open.capacity() < kPublishBytes)
        m_open.reserve(kPublishBytes + 4096u);
}

void GSThreadedBackend::Drain() const
{
    auto *self = const_cast<GSThreadedBackend *>(this);
    uint64_t target = 0u;
    {
        ProducerGuard lock(*this);
        self->PublishLocked();
        std::lock_guard<std::mutex> queueLock(m_queueMutex);
        target = m_published;
    }
    // In a ProducerScope the producer mutex is given back for the wait, as it is free there without one: the other
    // producers (the EE's vsync and present) go on while this thread waits for the GS thread.
    const ProducerPause pause(*this);
    std::unique_lock<std::mutex> lock(m_queueMutex);
    self->WaitCompletedLocked(lock, target);
}

void GSThreadedBackend::WaitCompletedLocked(std::unique_lock<std::mutex> &lock, uint64_t target)
{
    size_t slot = kDoneTargetSlots;
    for (size_t i = 0u; i < kDoneTargetSlots; ++i)
        if (m_doneTargets[i] == 0u)
        {
            slot = i;
            break;
        }
    if (slot < kDoneTargetSlots)
        m_doneTargets[slot] = std::max<uint64_t>(target, 1u);
    else
        ++m_doneUntracked;
    m_doneCv.wait(lock, [&]
                  { return m_completed >= target || m_stop; });
    if (slot < kDoneTargetSlots)
        m_doneTargets[slot] = 0u;
    else
        --m_doneUntracked;
}

namespace
{
    // slowreal-1223: this thread's CPU for the field60 guard (runtime/vu_load.h).
    void noteGsLoad()
    {
#if defined(_WIN32)
        unsigned long long used = 0u;
        if (QueryThreadCycleTime(reinterpret_cast<HANDLE>(static_cast<intptr_t>(-2)), &used)) // -2: the calling thread
            ps2x::gsload::cpu.store(static_cast<int64_t>(used), std::memory_order_relaxed);
#else
        timespec ts{};
        if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0)
            ps2x::gsload::cpu.store(static_cast<int64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec, std::memory_order_relaxed);
#endif
    }
}

void GSThreadedBackend::WorkerLoop()
{
    unsigned taken = 0u;
    ThreadNaming::SetCurrentThreadName("GSThread");
    ThreadPriority::RaiseCurrentThread(ThreadPriority::Level::AboveNormal, ThreadPriority::Slot::Gs);
    GSPrimitiveBatch draw;
    for (;;)
    {
        std::vector<uint8_t> chunk;
        {
            std::unique_lock<std::mutex> lock(m_queueMutex);
            m_workCv.wait(lock, [&]
                          { return m_stop || !m_pending.empty(); });
            if (m_stop)
            {
                m_inner.reset();
                return;
            }
            chunk = std::move(m_pending.front());
            m_pending.pop_front();
        }
        {
            std::lock_guard<std::mutex> exec(m_execMutex);
            Execute(chunk, draw);
        }
        if ((++taken & 7u) == 0u)
            noteGsLoad();
        s_chunksExecuted.fetch_add(1u, std::memory_order_relaxed);
        bool wake = true;
        bool report = false;
        uint64_t stats[4] = {};
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            ++m_completed;
            if (m_spare.size() < 64u)
                m_spare.push_back(std::move(chunk));
            // A waiter registers under this mutex before its predicate check, so one that missed this completion
            // is seen here (n5-3).
            if (m_wakeBatch)
            {
                bool done = m_doneUntracked != 0u;
                for (const uint64_t target : m_doneTargets)
                    done = done || (target != 0u && m_completed >= target);
                const bool room = m_roomWaiters != 0u && m_pending.size() <= m_roomWake;
                wake = done || room;
                ++m_wakeStats[0];
                ++m_wakeStats[done ? 1 : room ? 2 : 3];
                if ((m_wakeStats[0] & 0xFFFu) == 0u)
                {
                    report = true;
                    std::memcpy(stats, m_wakeStats, sizeof(stats));
                }
            }
        }
        if (wake)
            m_doneCv.notify_all();
        if (report)
            std::fprintf(stderr, "[gs] PS2X_GS_WAKE_BATCH: %llu chunks, wakes %llu for a done waiter, %llu for room, "
                                 "%llu skipped\n",
                         static_cast<unsigned long long>(stats[0]), static_cast<unsigned long long>(stats[1]),
                         static_cast<unsigned long long>(stats[2]), static_cast<unsigned long long>(stats[3]));
    }
}

void GSThreadedBackend::Execute(const std::vector<uint8_t> &chunk, GSPrimitiveBatch &draw)
{
    const uint8_t *data = chunk.data();
    const size_t size = chunk.size();
    size_t offset = 0u;
    while (offset + 5u <= size)
    {
        const Op op = static_cast<Op>(data[offset]);
        const uint32_t length = readAt<uint32_t>(data + offset + 1u);
        const uint8_t *payload = data + offset + 5u;
        offset += 5u + length;
        switch (op)
        {
        case Op::Mxcsr:
            _mm_setcsr(readAt<uint32_t>(payload));
            break;
        case Op::Submit:
        {
            // gscost-1219 lever 3: a level B marker batch (vertexCount 0xFF, gs_levelb.h kMarkBatch) goes on during a
            // cutscene skip too, so the GS thread keeps the run sequence (the back end takes it without drawing).
            if (!discardDraws())
                m_inner->Submit(readAt<GSPrimitiveBatch>(payload));
            else if (toa_lbgpu::g_markBatches.load(std::memory_order_relaxed))
            {
                const GSPrimitiveBatch batch = readAt<GSPrimitiveBatch>(payload);
                if (batch.vertexCount == toa_lbgpu::kMarkBatch)
                    m_inner->Submit(batch);
            }
        }
            break;
        case Op::LoadClut:
        {
            const LoadClutArgs args = readAt<LoadClutArgs>(payload);
            m_inner->LoadClut(args.tex0, args.texclut);
            break;
        }
        case Op::BeginTransfer:
            m_inner->BeginTransfer(readAt<GSTransferCommand>(payload));
            break;
        case Op::Upload:
            m_inner->UploadImage(payload, length);
            break;
        case Op::TextureFlush:
            m_inner->TextureFlush();
            break;
        case Op::WriteVram:
        {
            const WriteVramArgs a = readAt<WriteVramArgs>(payload);
            m_inner->WriteVram(a.psm, a.base, a.bw, a.x, a.y, a.value);
            break;
        }
        case Op::Sync:
            m_inner->Sync(readAt<GSSyncReason>(payload));
            break;
        case Op::DrawState:
            std::memcpy(&draw.state, payload, sizeof(draw.state));
            break;
        case Op::Vertices:
            std::memcpy(&draw, payload, offsetof(GSPrimitiveBatch, state));
            // (a level B marker batch goes on, as in Op::Submit)
            if (!discardDraws() || (draw.vertexCount == toa_lbgpu::kMarkBatch && toa_lbgpu::g_markBatches.load(std::memory_order_relaxed)))
                m_inner->Submit(draw);
            break;
        case Op::Present:
            m_inner->Present(readAt<GSPresentationRequest>(payload));
            break;
        case Op::Call:
            (*readAt<const std::function<void()> *>(payload))();
            break;
        case Op::RawGif:
            // PCSX2's GIF parser loads whole qwords with aligned vector loads; the queue packs records at any byte.
            if ((reinterpret_cast<uintptr_t>(payload) & 15u) != 0u)
            {
                static thread_local std::vector<__m128> aligned;
                aligned.resize((length + 15u) / 16u);
                std::memcpy(aligned.data(), payload, length);
                m_inner->RawGif(reinterpret_cast<const uint8_t *>(aligned.data()), length);
            }
            else
                m_inner->RawGif(payload, length);
            break;
        case Op::VSync:
        {
            const VSyncOp vsync = readAt<VSyncOp>(payload);
            ++m_vsyncsDone;
            if (m_pace.enabled)
                PaceVSync(vsync.regs);
            if (m_pcsx2)
                m_pcsx2->NoteVSyncIssued(vsync.issued);
            m_inner->VSync(vsync.regs);
            break;
        }
        case Op::GsReset:
            m_pace.schedule.Reset();
            m_inner->GsReset();
            break;
        }
    }
}

// PS2X_PRESENT_PACE=1 (default off). PCSX2's GS presents at every vsync op on this thread, so an image the EE ended
// late was shown late and the next one right after it (50 ms then 16.7 ms while the world map turns, finding 019).
// Here a new image (DISPFB1/2 changed) waits for GSPresentSchedule: the previous image's present plus its fields x 0.98
// field, at most 2 fields, nothing for the first image, after more than 4 fields without one or a GS reset, or once the
// EE has ended 2 more fields. A game thread call that waits for this thread, or the game thread waiting for room in
// the queue, ends a wait.
void GSThreadedBackend::PaceVSync(const GSVSyncRegs &regs)
{
    using Clock = GSPresentSchedule::Clock;
    PresentPace &pace = m_pace;
    ++pace.done;
    if (pace.done % 600u == 0u && pace.images != 0u)
    {
        std::fprintf(stderr, "[gs] present pace, last 600 fields: %u images, %u held (mean %.1f ms, max %.1f ms, %u at the "
                             "2-field cap), %u cut short, %u over 2 ms late (max %.1f ms)\n", pace.images, pace.held,
                     pace.held ? pace.holdMs / pace.held : 0.0, pace.holdMaxMs, pace.capped, pace.cut, pace.over,
                     pace.overMaxMs);
        pace.images = pace.held = pace.capped = pace.cut = pace.over = 0u;
        pace.holdMs = pace.holdMaxMs = pace.overMaxMs = 0.0;
    }
    pace.fields += pace.fields < 1024u ? 1u : 0u;
    const uint64_t dispfb1 = regs.regset1[7] & ~ps2x::fliphold::kHeldBit; // cutgone-1220: the hold mark is no new image
    const bool image = dispfb1 != pace.dispfb1 || regs.regset1[9] != pace.dispfb2;
    pace.dispfb1 = dispfb1;
    pace.dispfb2 = regs.regset1[9];
    if (!image)
        return;
    ++pace.images;
    const uint32_t fields = pace.fields;
    pace.fields = 0u;
    const uint64_t queued = m_vsyncsQueued.load(std::memory_order_acquire);
    const uint64_t ahead = queued > pace.done ? queued - pace.done : 0u;
    Clock::time_point now = Clock::now();
    const Clock::time_point target = pace.schedule.Due(now, fields, ahead);
    if (target > now)
    {
        ++pace.held;
        pace.capped += target - now >= GSPresentSchedule::Fields(GSPresentSchedule::kMaxHoldFields) ? 1u : 0u;
        for (;;)
        {
            if (m_syncWaiters.load(std::memory_order_acquire) != 0u || m_producerWaiting.load(std::memory_order_acquire))
            {
                ++pace.cut;
                break;
            }
            const Clock::duration left = target - Clock::now();
            if (left <= Clock::duration::zero())
                break;
            if (left > std::chrono::microseconds(1500))
            {
                // 1 ms steps, so a waiting game thread call ends the wait soon (SDL: a high resolution timer on
                // Windows, where a plain 1 ms sleep can take a whole 15.6 ms timer tick).
#if defined(PS2X_HAS_SDL3)
                SDL_DelayNS(1000000u);
#else
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
#endif
            }
            else
                std::this_thread::yield();
        }
        const Clock::time_point end = Clock::now();
        const double ms = std::chrono::duration<double, std::milli>(end - now).count();
        pace.holdMs += ms;
        pace.holdMaxMs = std::max(pace.holdMaxMs, ms);
        // A sleep that ended well past the target (a busy host): the present is that late, and the schedule restarts
        // from it.
        const double lateMs = std::chrono::duration<double, std::milli>(end - target).count();
        if (lateMs > 2.0)
        {
            ++pace.over;
            pace.overMaxMs = std::max(pace.overMaxMs, lateMs);
        }
        now = end;
    }
    pace.schedule.Presented(now);
}

void GSThreadedBackend::RunOnWorker(const std::function<void()> &function) const
{
    auto *self = const_cast<GSThreadedBackend *>(this);
    const std::function<void()> *pointer = &function;
    m_syncWaiters.fetch_add(1u, std::memory_order_acq_rel); // ends a present hold (PaceVSync)
    self->Enqueue(Op::Call, &pointer, sizeof(pointer));
    Drain();
    m_syncWaiters.fetch_sub(1u, std::memory_order_acq_rel);
}

bool GSThreadedBackend::EnqueueInOrderOnActive(std::function<void(GSRasterBackend &)> job)
{
    std::lock_guard<std::mutex> lock(g_activeMutex); // short: the destructor clears the pointer and the parked jobs under it
    GSThreadedBackend *self = g_activeBackend;
    if (!self)
        return false;
    {
        std::lock_guard<std::mutex> jobs(g_orderedMutex);
        g_pendingMarkers.push_back([self, job = std::move(job)] { job(*self->m_inner); });
    }
    g_markerPending.store(true, std::memory_order_release);
    return true;
}

bool GSThreadedBackend::RunOnActiveWorker(const std::function<void(GSRasterBackend &)> &job)
{
    // Not held over the wait (a back end made on the GS thread takes it). The caller is the main thread, which also
    // ends back ends at shutdown, and the EE (which swaps them after a device failure) is parked: none ends meanwhile.
    GSThreadedBackend *self = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_activeMutex);
        self = g_activeBackend;
    }
    if (!self)
        return false;
    self->RunOnWorker([&] { job(*self->m_inner); });
    return true;
}

bool GSThreadedBackend::PostToActiveWorker(std::function<void(GSRasterBackend &)> job)
{
    GSThreadedBackend *self = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_activeMutex);
        self = g_activeBackend;
    }
    if (!self || self->m_postedOut.load(std::memory_order_acquire))
        return false;
    if (!self->m_postedRelay)
        self->m_postedRelay = [self]
        {
            const auto posted = std::move(self->m_postedJob);
            posted(*self->m_inner);
            self->m_syncWaiters.fetch_sub(1u, std::memory_order_acq_rel);
            self->m_postedOut.store(false, std::memory_order_release); // last: the main thread may post the next one
        };
    self->m_postedJob = std::move(job);
    self->m_postedOut.store(true, std::memory_order_release);
    self->m_syncWaiters.fetch_add(1u, std::memory_order_acq_rel); // ends a present hold, as RunOnWorker's
    const std::function<void()> *pointer = &self->m_postedRelay;
    self->Enqueue(Op::Call, &pointer, sizeof(pointer));
    ProducerGuard lock(*self);
    self->PublishLocked();
    return true;
}

void GSThreadedBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    RunOnWorker([&] { m_inner->Initialize(vram, vramSize); });
}

void GSThreadedBackend::Reset()
{
    RunOnWorker([&] { m_inner->Reset(); });
}

void GSThreadedBackend::Submit(const GSPrimitiveBatch &batch)
{
    Enqueue(Op::Submit, &batch, sizeof(batch));
}

void GSThreadedBackend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    const LoadClutArgs args{tex0, texclut};
    Enqueue(Op::LoadClut, &args, sizeof(args));
}

void GSThreadedBackend::BeginTransfer(const GSTransferCommand &command)
{
    const int mode = asyncReadbackMode();
    const GSBitBltBuf &b = command.bitbltbuf;
    const uint32_t bpp = bitsPerPixel(b.spsm);
    // "all" takes blocks up to 16x16: Urban Reign's flare color read becomes 1x16..7x16 when the sun nears the screen
    // edge, and those stayed synchronous (~3% of the game thread with 8 fighters; docs/PROGRESS.md §64).
    const uint32_t tinyLimit = mode == 2 ? 16u : 8u;
    const bool tiny = command.direction == 1u && command.trxreg.rrw != 0u && command.trxreg.rrh != 0u &&
                      command.trxreg.rrw <= tinyLimit && command.trxreg.rrh <= tinyLimit && bpp != 0u;
    if (mode != 0 && tiny && (mode == 2 || isDepthFormat(b.spsm)))
    {
        const ReadbackKey key{b.sbp, b.sbw, b.spsm, static_cast<uint16_t>(command.trxreg.rrw), static_cast<uint16_t>(command.trxreg.rrh)};
        bool hit = false;
        {
            std::lock_guard<std::mutex> lock(g_readback.mutex);
            const auto it = g_readback.cache.find(key);
            hit = it != g_readback.cache.end();
            if (hit)
            {
                g_readback.serve = it->second;
                g_readback.servePos = 0u;
                g_readback.serving = true;
                g_readback.capturing = false;
                g_readback.refresh.emplace_back(key, command);
                g_readback.inner = m_inner.get();
                ++g_readback.hits;
            }
            else
            {
                g_readback.serving = false;
                g_readback.capturing = true;
                g_readback.captureKey = key;
                g_readback.captureExpected = static_cast<size_t>(command.trxreg.rrw) * command.trxreg.rrh * bpp / 8u;
                g_readback.capture.clear();
                ++g_readback.misses;
            }
        }
        if (hit)
        {
            // The GS thread reads the new block when it gets there, in order with the draws before it.
            static const std::function<void()> refresher = []
            {
                for (;;)
                {
                    std::pair<ReadbackKey, GSTransferCommand> job;
                    GSRasterBackend *inner = nullptr;
                    {
                        std::lock_guard<std::mutex> lock(g_readback.mutex);
                        if (g_readback.refresh.empty() || !g_readback.inner)
                            return;
                        job = g_readback.refresh.front();
                        g_readback.refresh.pop_front();
                        inner = g_readback.inner;
                    }
                    // On the GPU back end the read itself does not wait either (a synchronous one waited for
                    // everything queued before it: ~half the GS thread at 2x internal resolution with 8 fighters).
                    if (auto *gpu = dynamic_cast<GSGpuBackend *>(inner))
                    {
                        const ReadbackKey key = job.first;
                        if (gpu->BeginDownloadAsync(job.second, [key](std::vector<uint8_t> &&bytes)
                                                    {
                                                        std::lock_guard<std::mutex> lock(g_readback.mutex);
                                                        g_readback.cache[key] = std::move(bytes);
                                                    }))
                            continue;
                    }
                    // PCSX2's GS: the stream's own transfer is the game's (TRXDIR=1 went through the GIF); the
                    // refresh reads the area beside it (PROGRESS §83).
                    if (auto *pcsx2 = dynamic_cast<GSPcsx2Backend *>(inner))
                    {
                        std::vector<uint8_t> bytes;
                        if (pcsx2->ReadTransfer(job.second, bytes) && !bytes.empty())
                        {
                            std::lock_guard<std::mutex> lock(g_readback.mutex);
                            g_readback.cache[job.first] = std::move(bytes);
                        }
                        continue;
                    }
                    inner->BeginTransfer(job.second);
                    std::vector<uint8_t> bytes(static_cast<size_t>(job.second.trxreg.rrw) * job.second.trxreg.rrh *
                                               bitsPerPixel(job.second.bitbltbuf.spsm) / 8u);
                    const uint32_t got = inner->ConsumeLocalToHostBytes(bytes.data(), static_cast<uint32_t>(bytes.size()));
                    if (got == bytes.size())
                    {
                        std::lock_guard<std::mutex> lock(g_readback.mutex);
                        g_readback.cache[job.first] = std::move(bytes);
                    }
                }
            };
            const std::function<void()> *pointer = &refresher;
            Enqueue(Op::Call, &pointer, sizeof(pointer));
            return;
        }
    }
    else if (command.direction == 1u || command.direction == 2u)
    {
        std::lock_guard<std::mutex> lock(g_readback.mutex);
        g_readback.serving = false;
        g_readback.capturing = false;
    }
    Enqueue(Op::BeginTransfer, &command, sizeof(command));
}

void GSThreadedBackend::RawGif(const uint8_t *data, uint32_t sizeBytes)
{
    if (data && sizeBytes >= 16u)
        Enqueue(Op::RawGif, data, sizeBytes & ~15u);
}

// The field ends: published at once, so the GS thread presents it without waiting for more GIF data.
void GSThreadedBackend::VSync(const GSVSyncRegs &regs)
{
    m_vsyncsQueued.fetch_add(1u, std::memory_order_release);
    const VSyncOp vsync{regs, std::chrono::steady_clock::now()};
    Enqueue(Op::VSync, &vsync, sizeof(vsync));
    ProducerGuard lock(*this);
    PublishLocked();
}

void GSThreadedBackend::GsReset()
{
    Enqueue(Op::GsReset, nullptr, 0u);
}

void GSThreadedBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    Enqueue(Op::Upload, data, data ? sizeBytes : 0u);
}

void GSThreadedBackend::Flush()
{
}

void GSThreadedBackend::TextureFlush()
{
    Enqueue(Op::TextureFlush, nullptr, 0u);
}

void GSThreadedBackend::Sync(GSSyncReason reason)
{
    if (reason == GSSyncReason::Presentation && (GSSharedPresent::Active() || PresentsItself()))
        return;
    if (reason == GSSyncReason::Finish)
    {
        Enqueue(Op::Sync, &reason, sizeof(reason));
        return;
    }
    RunOnWorker([&] { m_inner->Sync(reason); });
}

PresentationFrame GSThreadedBackend::Present(const GSPresentationRequest &request)
{
    if (GSSharedPresent::Active())
    {
        Enqueue(Op::Present, &request, sizeof(request));
        ProducerGuard lock(*this);
        PublishLocked();
        return {};
    }
    if (PresentsItself())
    {
        // One present in the queue at most: the caller waited in WaitPresentSlot before it read the request (a
        // request read before that wait names a buffer the game draws into by now), so this does not wait again.
        WaitPresentSlot();
        Enqueue(Op::Present, &request, sizeof(request));
        ProducerGuard lock(*this);
        PublishLocked();
        std::lock_guard<std::mutex> queueLock(m_queueMutex);
        m_presentTarget.store(m_published, std::memory_order_release);
        return {};
    }
    PresentationFrame frame;
    RunOnWorker([&] { frame = m_inner->Present(request); });
    return frame;
}

void GSThreadedBackend::WaitPresentSlot()
{
    const uint64_t previous = m_presentTarget.load(std::memory_order_acquire);
    if (!previous)
        return;
    std::unique_lock<std::mutex> lock(m_queueMutex);
    WaitCompletedLocked(lock, previous);
}

bool GSThreadedBackend::PresentSlotFree()
{
    const uint64_t previous = m_presentTarget.load(std::memory_order_acquire);
    if (!previous)
        return true;
    std::lock_guard<std::mutex> lock(m_queueMutex);
    return m_completed >= previous || m_stop;
}

bool GSThreadedBackend::CanPresent() const
{
    bool can = false;
    RunOnWorker([&] { can = m_inner->CanPresent(); });
    return can;
}

bool GSThreadedBackend::AttachPresentWindow(const HostNativeWindow &window)
{
    bool attached = false;
    RunOnWorker([&] { attached = m_inner->AttachPresentWindow(window); });
    m_selfPresent.store(attached, std::memory_order_release);
    return attached;
}

void GSThreadedBackend::DetachPresentWindow()
{
    // The flag first: no new present is queued, then the worker runs the queued one and drops the surface.
    m_selfPresent.store(false, std::memory_order_release);
    RunOnWorker([&] { m_inner->DetachPresentWindow(); });
    m_presentTarget.store(0u, std::memory_order_release);
}

bool GSThreadedBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    bool result = false;
    RunOnWorker([&] { result = m_inner->ClearFramebuffer(context, rgba); });
    return result;
}

// Save state loaded: a readback being served or captured belongs to the session before it (the cache stays).
void ps2xGsResetAsyncReadback()
{
    std::lock_guard<std::mutex> lock(g_readback.mutex);
    g_readback.serving = false;
    g_readback.capturing = false;
    g_readback.refresh.clear();
}

uint32_t GSThreadedBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    {
        std::lock_guard<std::mutex> lock(g_readback.mutex);
        if (g_readback.serving)
        {
            const size_t count = std::min<size_t>(maxBytes, g_readback.serve.size() - g_readback.servePos);
            if (dst && count)
                std::memcpy(dst, g_readback.serve.data() + g_readback.servePos, count);
            g_readback.servePos += count;
            if (g_readback.servePos >= g_readback.serve.size())
                g_readback.serving = false;
            return static_cast<uint32_t>(count);
        }
    }
    uint32_t result = 0u;
    RunOnWorker([&] { result = m_inner->ConsumeLocalToHostBytes(dst, maxBytes); });
    std::lock_guard<std::mutex> lock(g_readback.mutex);
    if (g_readback.capturing && dst && result)
    {
        g_readback.capture.insert(g_readback.capture.end(), dst, dst + result);
        if (g_readback.capture.size() >= g_readback.captureExpected)
        {
            g_readback.capture.resize(g_readback.captureExpected);
            g_readback.cache[g_readback.captureKey] = g_readback.capture;
            g_readback.capturing = false;
        }
    }
    return result;
}

uint32_t GSThreadedBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    uint32_t result = 0u;
    RunOnWorker([&] { result = m_inner->ReadVram(psm, base, bw, x, y); });
    return result;
}

void GSThreadedBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    const WriteVramArgs args{psm, base, bw, x, y, value};
    Enqueue(Op::WriteVram, &args, sizeof(args));
}

void GSThreadedBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    RunOnWorker([&] { m_inner->SnapshotVram(out); });
}

GSTransferSnapshot GSThreadedBackend::GetTransferSnapshot() const
{
    GSTransferSnapshot result;
    RunOnWorker([&] { result = m_inner->GetTransferSnapshot(); });
    return result;
}

bool GSThreadedBackend::ExportState(GSBackendState &out)
{
    bool result = false;
    RunOnWorker([&]
                {
        auto *access = dynamic_cast<GSBackendStateAccess *>(m_inner.get());
        result = access && access->ExportState(out); });
    return result;
}

bool GSThreadedBackend::ImportState(const GSBackendState &state)
{
    bool result = false;
    RunOnWorker([&]
                {
        auto *access = dynamic_cast<GSBackendStateAccess *>(m_inner.get());
        result = access && access->ImportState(state); });
    return result;
}
