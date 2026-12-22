#pragma once

#include "runtime/gs/gs_backend.h"
#include "runtime/gs/gs_backend_state.h"
#include "runtime/gs/gs_present_pace.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

class GSThreadedBackend final : public GSRasterBackend, public GSBackendStateAccess
{
public:
    explicit GSThreadedBackend(std::unique_ptr<GSRasterBackend> inner);
    ~GSThreadedBackend() override;

    static std::unique_ptr<GSRasterBackend> MakeDefault();
    static void SetEnabledByDefault(bool enabled);
    static void SetGpuByDefault(bool enabled);
    // A back end the game supplies (Tales of the Abyss: finding 011's native renderer). MakeDefault asks it first and
    // runs what it returns on the worker thread; nullptr (PS2X_GS_RENDERER does not name it) leaves the choice as it was.
    using Factory = std::unique_ptr<GSRasterBackend> (*)();
    static void SetFactory(Factory factory);
    // When the game thread last ended a field (GS::vblank, steady_clock), whatever the back end and whether or not a
    // vsync op is queued (the native back end has none); the epoch (time_since_epoch 0) before the first. The native
    // back end's frame times: field end -> present start, as PCSX2's vsync_age_ms (its VSyncOp.issued is the same
    // moment of the same call).
    static std::chrono::steady_clock::time_point LastVSyncIssued();
    // vsyncTick: the field's tick (GSPrivRegs::vsyncTick at that vblank), kept for FieldEnd.
    static void NoteFieldEnd(std::chrono::steady_clock::time_point when, uint64_t vsyncTick);
    // When the game thread ended the field of that tick (the native frame rows' field_age_ms: a present a field behind
    // the EE still gets its own field's end); the epoch when the tick is not among the last 16 fields.
    static std::chrono::steady_clock::time_point FieldEnd(uint64_t vsyncTick);
    // PS2X_NATIVE_PRESENT_AT_VSYNC (n4c-2): the inner back end declined the present the game thread queued at that
    // tick's vblank (the native renderer had no GPU frame for it: no CPU merge, nothing shown); TakeVsyncPresentDeclined
    // (the main loop's latch) is true once for that tick, and the field is then the main loop's, as when the present
    // slot was busy.
    static void NoteVsyncPresentDeclined(uint64_t vsyncTick);
    static bool TakeVsyncPresentDeclined(uint64_t vsyncTick);
    // That note is there and not taken (GS::latchDeclinedPresent: a decline that came after this tick's latch).
    static bool VsyncPresentDeclinedPending(uint64_t vsyncTick);

    void Initialize(uint8_t *vram, uint32_t vramSize) override;
    void Reset() override;

    void Submit(const GSPrimitiveBatch &batch) override;
    void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override;

    void BeginTransfer(const GSTransferCommand &command) override;
    void UploadImage(const uint8_t *data, uint32_t sizeBytes) override;

    void Flush() override;
    void TextureFlush() override;
    void Sync(GSSyncReason reason) override;
    PresentationFrame Present(const GSPresentationRequest &request) override;

    bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override;
    uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override;

    uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override;
    void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override;
    void SnapshotVram(std::vector<uint8_t> &out) const override;
    GSTransferSnapshot GetTransferSnapshot() const override;

    bool WantsRawGif() const override { return m_rawGif; }
    void RawGif(const uint8_t *data, uint32_t sizeBytes) override;
    void VSync(const GSVSyncRegs &regs) override;
    void GsReset() override;

    bool CanPresent() const override;
    bool AttachPresentWindow(const HostNativeWindow &window) override;
    void DetachPresentWindow() override;
    bool PresentsItself() const override { return m_selfPresent.load(std::memory_order_acquire); }
    void WaitPresentSlot() override;
    bool PresentSlotFree() override;

    bool ExportState(GSBackendState &out) override;
    bool ImportState(const GSBackendState &state) override;

    GSRasterBackend &Inner() { return *m_inner; }

    // sf2 (save picture): `job` runs on the GS thread, in stream order after everything queued so far, with the inner back end;
    // the caller does not wait, does not Flush or Sync, takes no GS lock, no producer mutex and does not touch the queue (sf2c): the
    // job is parked and goes into the stream in front of the next op any producer enqueues (a field's vsync op at the latest).
    // False when no threaded back end is alive.
    static bool EnqueueInOrderOnActive(std::function<void(GSRasterBackend &)> job);
    // Runs job on the active back end's GS thread and waits for it (through the queue, after everything enqueued before
    // it). For the main thread while the EE is held (overlay-1212 re-presents); false when no threaded back end is alive.
    static bool RunOnActiveWorker(const std::function<void(GSRasterBackend &)> &job);
    // play-hang-1221: the same without the wait: the main thread owns the window and must keep pumping its messages while the EE is
    // held (a GS or show thread that needs the window's thread would never end otherwise). At most one job is out: false while the
    // last one has not run yet (or when no threaded back end is alive); the caller tries again later. Main thread only.
    static bool PostToActiveWorker(std::function<void(GSRasterBackend &)> job);

    // PS2X_GS_PACKET_LOCK=1 (gif-lock-1123, default off): while one of these lives, the thread that made it holds the
    // producer mutex of `backend` (when that is the threaded back end the knob was read for), so the ops it enqueues
    // take no lock of their own: one lock a GIF packet instead of one a primitive. Without the knob, for another back
    // end, or inside another scope of the same thread it does nothing. A wait for the GS thread (Drain) gives the mutex
    // back for the wait, as without the knob.
    class ProducerScope
    {
    public:
        explicit ProducerScope(GSRasterBackend *backend);
        ~ProducerScope();
        ProducerScope(const ProducerScope &) = delete;
        ProducerScope &operator=(const ProducerScope &) = delete;

    private:
        GSThreadedBackend *m_owner = nullptr;
    };

private:
    class ProducerGuard; // m_producerMutex, unless this thread holds it through a ProducerScope
    class ProducerPause; // gives a ProducerScope's hold on m_producerMutex back for a wait
    enum class Op : uint8_t
    {
        Mxcsr,
        Submit,
        LoadClut,
        BeginTransfer,
        Upload,
        TextureFlush,
        WriteVram,
        Sync,
        Present,
        DrawState,
        Vertices,
        Call,
        RawGif,
        VSync,
        GsReset,
    };

    void Enqueue(Op op, const void *payload, uint32_t size);
    void EnqueueLocked(Op op, const void *payload, uint32_t size); // the body of Enqueue, m_producerMutex held by the caller
    void PublishLocked();
    void Drain() const;
    // Waits on m_doneCv (lock holds m_queueMutex) until m_completed >= target or m_stop; the target is registered
    // first, so the GS thread knows when this waiter can go on (n5-3).
    void WaitCompletedLocked(std::unique_lock<std::mutex> &lock, uint64_t target);
    void RunOnWorker(const std::function<void()> &function) const;
    void WorkerLoop();
    void Execute(const std::vector<uint8_t> &chunk, GSPrimitiveBatch &draw);
    void PaceVSync(const GSVSyncRegs &regs);

    std::unique_ptr<GSRasterBackend> m_inner;
    bool m_rawGif = false; // m_inner->WantsRawGif(), read without going to the worker

    mutable std::mutex m_producerMutex;
    std::vector<uint8_t> m_open;
    uint32_t m_lastMxcsr = UINT32_MAX;
    GSDrawState m_lastDrawState{};
    bool m_drawStateValid = false;
    bool m_compactQueue = true;
    size_t m_queueChunkLimit = 8u;

    mutable std::mutex m_queueMutex;
    mutable std::condition_variable m_workCv;
    mutable std::condition_variable m_doneCv;
    std::deque<std::vector<uint8_t>> m_pending;
    std::vector<std::vector<uint8_t>> m_spare;
    uint64_t m_published = 0u;
    uint64_t m_completed = 0u;
    bool m_stop = false;
    // PS2X_GS_WAKE_BATCH=1 (n5-3, default off): the GS thread wakes m_doneCv's waiters only when one can go on - a
    // Drain / WaitPresentSlot caller once m_completed reaches its target, the game thread waiting for room once the
    // queue is down to m_roomWake chunks (it then publishes a batch of chunks per wake instead of one). All under
    // m_queueMutex.
    static constexpr size_t kDoneTargetSlots = 8u;
    bool m_wakeBatch = false;
    size_t m_roomWake = 0u;
    uint64_t m_doneTargets[kDoneTargetSlots] = {}; // Drain / WaitPresentSlot targets, 0 = free slot
    uint32_t m_doneUntracked = 0u;                 // waiters without a slot: woken after every chunk
    uint32_t m_roomWaiters = 0u;                   // PublishLocked
    uint64_t m_wakeStats[4] = {};                  // chunks, wakes for a done waiter, wakes for room, skipped

    mutable std::mutex m_execMutex;

    // PS2X_PRESENT_PACE (PCSX2's GS, which presents at every vsync op): see PaceVSync. The pace fields are the GS
    // thread's; the atomics are what the game thread tells it.
    struct PresentPace
    {
        bool enabled = false;
        GSPresentSchedule schedule;
        uint64_t dispfb1 = ~0ull;
        uint64_t dispfb2 = ~0ull;
        uint32_t fields = 0u; // vsync ops since the previous new image
        uint64_t done = 0u;   // vsync ops executed
        // The last 600 fields, printed then (the test tools end the game by a signal, so not at exit).
        uint32_t images = 0u, held = 0u, capped = 0u, cut = 0u, over = 0u; // over: ended > 2 ms after the target
        double holdMs = 0.0, holdMaxMs = 0.0, overMaxMs = 0.0;
    };
    PresentPace m_pace;
    class GSPcsx2Backend *m_pcsx2 = nullptr; // m_inner when it is PCSX2's GS (PS2X_FRAME_TIMES vsync_age_ms)
    std::atomic<uint64_t> m_vsyncsQueued{0u};      // vsync ops enqueued (game thread)
    uint64_t m_vsyncsDone = 0u;                      // vsync ops executed (GS thread; PS2X_FRAME_RATE's wait probe)
    std::function<void(GSRasterBackend &)> m_postedJob; // PostToActiveWorker: written by the main thread while m_postedOut is false
    std::function<void()> m_postedRelay;                // what Op::Call runs (set once)
    std::atomic<bool> m_postedOut{false};
    mutable std::atomic<uint32_t> m_syncWaiters{0u}; // game thread calls waiting for the GS thread (RunOnWorker)
    std::atomic<bool> m_producerWaiting{false};      // the game thread waits for room in the queue
    // The inner back end presents on the host window (AttachPresentWindow): Present enqueues and returns; at most one
    // present is queued (m_presentTarget: the chunk count that holds the last one), so the caller waits only when
    // the GS thread is a whole present behind.
    std::atomic<bool> m_selfPresent{false};
    std::atomic<uint64_t> m_presentTarget{0u};

    std::thread m_worker;
};
