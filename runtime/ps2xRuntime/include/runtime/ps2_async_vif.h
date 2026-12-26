#pragma once

#include "ps2x/state_io.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <cstddef>
#include <vector>

class PS2Memory;

namespace ps2x::asyncvif
{
    enum class ItemKind : uint8_t
    {
        GifPath3,
        Vif1,
        GsPriv, // PS2X_GS_FLIP_INBAND: one display register write (24 bytes: gsdisp index, value, EE time), applied in stream order
    };

    struct Item
    {
        ItemKind kind = ItemKind::Vif1;
        std::vector<uint8_t> data;
    };

    // PS2X_VIF_SCAN_AHEAD (default on, =0 off): a VIF1 chain is read for the queue's answer (PS2X_MTVU_QUEUE_ANSWER) while
    // it is put together, when its bytes are still in the cache, instead of in one go at the end. Begin before the first
    // byte (false: off or not needed), then scanAhead with all bytes so far; enqueue() takes over what it found for the
    // item with those bytes and reads the rest. EE thread only.
    bool scanAheadBegin(PS2Memory &memory);
    void scanAhead(const uint8_t *data, uint32_t size);

    void setDefaultEnabled(bool enabled); // PS2X_MTVU unset: this default (on since B3, 2026-11-09); PS2X_MTVU=0 turns it off
    void setHostPacingDefault(bool enabled);
    void setFbrstProvider(std::function<uint32_t()> provider);
    void setGifProcessor(std::function<void(const uint8_t *, uint32_t)> processor);
    // PS2X_GS_FLIP_INBAND (gc-chain-1123, default 0): bit 1 = an EE write to a synced GS privileged register that stores
    // the value the register already has does not wait for the VU/GIF workers (A1b); bit 2 = a 64-bit DISPFB1 / DISPFB2
    // write with a new value travels behind the work kicked before it and the EE does not wait (A2; sets bit 1 too);
    // "verify" = both plus an order check at each apply. The EE runs at most one flip (two writes) ahead.
    uint32_t flipInbandMode();
    // EE thread. True: the write is queued (the caller stores its own view and must not sync). False: no worker, a raw
    // GIF back end without a gsdisp::RawVsyncDisplay, the worker thread itself or the knob off: the caller syncs and
    // stores as before.
    bool queueDisplayWrite(PS2Memory &memory, unsigned index, uint64_t value);
    // EE thread, GS::vblank with a raw GIF back end that takes in-band writes (gsdisp::RawVsyncDisplay): waits until every
    // queued display write is applied. Ends early (the VSync then carries the EE's values as before) when the worker
    // stops, a state save / load is requested or the VU / GIF / GS chain made no progress for 1 s. `dispfb1` /
    // `dispfb2`: the EE's values, for the verify check. True when nothing was left unapplied.
    bool settleInband(uint64_t dispfb1, uint64_t dispfb2);
    bool submitGif(const uint8_t *data, uint32_t sizeBytes);
    // MTVU: the EE cleared CSR.SIGNAL; the GIF stage thread replays the GIF data the GS deferred at the stalled
    // SIGNAL (ps2xGsReleaseStall), so the GS front end only ever runs on that thread. False when there is no
    // GIF stage (the caller then replays itself).
    bool postGifStallRelease();
    bool active(PS2Memory &memory);
    bool onWorker();
    bool onAsyncThread(); // VU worker or GIF stage thread
    // PS2X_MTVU_TRACE=<seconds>: from that many seconds after start, record timestamped events from every thread
    // (job kicks, VU jobs, GIF chunks, SIGNAL/FINISH, the GS handler, game frames, pacing sleeps, vblanks) and write
    // them to mtvu_trace.txt once the buffer is full. For finding which thread waits for which in a frame.
    void traceEvent(char code, uint32_t arg = 0u) noexcept;
    uint32_t currentFbrst();
    // A recycled job buffer (empty when there is none). PS2X_MTVU_POOL=1: the best fit for `wanted` bytes.
    std::vector<uint8_t> takeBuffer(size_t wanted = 0u);
    void enqueue(PS2Memory &memory, std::vector<Item> &&items);

    // PS2X_MTVU_WAIT_STATS=1: every 5 s, where the EE thread waited for the VU/GIF workers (and where it slept),
    // per site and guest register, with the host call stacks of the waits that blocked (Linux). For finding which
    // synchronisations a run-ahead VU1 thread could skip.
    enum class WaitSite : uint8_t
    {
        Other,
        VuMem,        // EE access to VU1 code/data memory (detail: address, 1 KB granule)
        VifRead,      // VIF0/VIF1/FIFO register read (detail: address)
        VifWrite,     // VIF0/VIF1/FIFO register write (detail: address)
        GsPrivRead,   // GS privileged register read, PS2X_GS_READ_SYNC=1 (detail: register offset)
        GsPrivWrite,  // GS privileged register write other than CSR/IMR/SIGLBLID (detail: register offset)
        Vif1Fdr,      // VIF1_STAT.FDR set (a VRAM download starts)
        Vif1Download, // VIF1 DMA from the GS
        SaveState,
        D1ChcrSync,   // D1_CHCR read drained the VU worker (PS2X_VU1_TIMING_SYNC=1, or the first read)
        D1ChcrBusy,   // D1_CHCR read answered STR = 1 from the VU1 timing model (no host wait; detail: EE cycles charged)
        D2ChcrBusy,   // D2_CHCR read answered STR = 1 while the workers have GIF work (no host wait)
        EnqueueFull,  // the VU job queue was full
        GifQueueFull, // VU worker: the GIF stage queue was full (VU thread, not EE)
        HostCatchUp,  // EE ahead of real time while the workers are busy
        Vblank,       // the emulated vblank waited for the workers
        PacingSleep,  // EE slept until a deadline's host time (detail: 1 = woken by a GS interrupt)
        EventWait,    // EE waited for an event with no runnable guest thread
        DmaEnd,       // PS2X_MTVU_DMA_END: the EE needed a deferred VIF1 DMA end (detail: 1 = a new VIF1 kick, 2 = save,
                      // 3 = the EE went idle, 4 = a vblank that waits for the frame came: both ended without a
                      // wait)
        QueueAnswer,  // PS2X_MTVU_QUEUE_ANSWER: a VIF1/GIF register access answered without waiting (detail: address;
                      // blocked = the workers had work, i.e. the access skipped a wait)
        GsFlipVsync,  // PS2X_GS_FLIP_INBAND bit 2, raw GIF back end: the vblank waited for the queued DISPFB writes
        Count
    };
    bool waitStatsEnabled();
    // PS2X_MTVU_WAIT_STATS: the calling thread is the EE thread; its CPU clock is read for the "thread CPU" line. Called at
    // every due vblank, so the line has an EE entry also with the vblank wait off (the default), where no Vblank wait is noted.
    void noteEeThread();
    // `detail` keys the per-site breakdown; `blocked` = the workers had work when the wait began.
    void noteWait(WaitSite site, uint32_t detail, std::chrono::steady_clock::duration waited, bool blocked);
    void sync(PS2Memory &memory, WaitSite site = WaitSite::Other, uint32_t detail = 0u);
    void stop(PS2Memory &memory);

    struct Vu1TimingHooks
    {
        std::function<uint64_t()> eeCycle;
        std::function<uint64_t()> vu1Cycles;
        std::function<uint64_t(uint64_t)> consumeEeCycles;
    };

    void setVu1Timing(Vu1TimingHooks hooks);
    void vu1Kick();
    bool vu1Busy(PS2Memory &memory);
    // EE thread: the share of VU1's time the game waits for (1 = all of it, as on the console), on top of PS2X_VU1_TIMING.
    void setVu1Share(double share);

    // MTVU timing model (docs/PROGRESS.md §50). Off by default since B3.1 (2026-11-09; PS2X_MTVU_VBLANK_WAIT unset or
    // =0); =1 waits at every vblank, =cadence as below.
    // The emulated vblank waits until the VU/GIF workers have no runnable work (data the GS deferred at a SIGNAL waits for
    // the EE and does not count), as in PCSX2: a slow VU1 slows the game down instead of making a frame miss the field.
    // With it on, the host pacing of vu1Busy and the EE scheduler's catch-up are off.
    bool vblankWaitEnabled();
    // PS2X_MTVU_VBLANK_WAIT=cadence (the default with PS2X_MTVU=1 from 2026-11-07 to B3): the vblank waits only where
    // the game's next display flip is due. A game that flips once every N fields (ToA's field maps: N = 2, 30 fps; N =
    // the shortest of the last 8 flip intervals) lets the render of a frame run across the N - 1 vblanks in between, as
    // VU1 does on the console when a frame takes more than a field; the vblank of the flip still waits. The flip itself
    // (a DISPFB write) drains the workers anyway. Call once per emulated field (EE thread), with the scheduler's vsync
    // tick; true = wait as before.
    bool vblankShouldWait(uint64_t vsyncTick);
    void noteDisplayFlip(uint32_t regOff, uint32_t value); // EE thread: a DISPFB1/2 write (low word), for the cadence
    uint64_t displayFlipCount(); // any thread: DISPFB1/2 value changes so far (with or without PS2X_MTVU)
    // PS2X_MTVU_DMA_END (on by default with PS2X_MTVU=1, =0 turns it off): a VIF1 DMA the EE starts ends
    // (D1_CHCR.STR = 0, D_STAT.CIS1, the DMAC interrupt) once the VU worker has run its job, as on hardware where the
    // channel ends when VIF1 has taken the data, instead of at the kick. ToA's VIF1 DMA-end handler (0x1A37D8) polls
    // VIF1/VU1/GIF until idle before it kicks the next chain: with the end at the kick it ran at once and held the EE
    // for the whole chain's VU time.
    // Default: on, unless PS2X_MTVU_QUEUE_ANSWER is on (then the end comes at the kick, as without PS2X_MTVU: the
    // handler's polls no longer wait, so deferring it only moves the interrupt away from where the game has it).
    bool dmaEndDeferEnabled();
    uint64_t lastJobSeq(); // EE thread: the number of jobs enqueue() has queued so far
    // EE thread: the DMA end waits for job `jobSeq`; `finish` ends it (D_STAT, the DMAC cause, D1_CHCR.STR).
    void deferDmaEnd(uint64_t jobSeq, std::function<void()> finish);
    bool dmaEndPending(); // EE thread
    bool dmaEndReady();   // a deferred end's job is done (any thread; for the EE's wait predicates)
    // EE thread: ends a deferred DMA whose job is done, or (wait) waits for the job first; true if it ended now.
    // `why` keys WaitSite::DmaEnd. takeDmaEndRaised: an end happened since the last call (dispatch its interrupt).
    bool finishDeferredDmaEnd(PS2Memory &memory, bool wait, uint32_t why = 0u);
    // EE thread: ends a deferred DMA now, its job done or not (as without PS2X_MTVU_DMA_END, where it ends at the
    // kick); true if one was pending.
    bool endDeferredDmaNow(uint32_t why);
    bool takeDmaEndRaised();
    // True while the VU worker or the GIF stage has queued or running work.
    bool pipelineBusy(PS2Memory &memory);
    // Waits up to `timeout` for the workers to go idle; returns pipelineBusy() afterwards.
    bool waitPipelineIdle(PS2Memory &memory, std::chrono::microseconds timeout);

    // PS2X_MTVU_QUEUE_ANSWER (with PS2X_MTVU; on by default since B3, 2026-11-09, =0 turns it off): the EE's status reads of VIF1,
    // GIF and their DMA channels are answered with what it would read without PS2X_MTVU, where VIF1/VU1 run the data
    // at the kick: everything queued counts as done. Only reads of what VU1/GS produce (VU1 memory, FIFO downloads) and writes
    // that change the workers' state still wait. Design and the reasoning per register:
    // host-profile/state/mtvu-sync/DESIGN.md.
    bool queueAnswerEnabled();
    // EE thread: GIF_STAT.M3P (the PATH3 mask) as it is once every queued job has run, i.e. the last MSKPATH3 queued,
    // without waiting; -1 if not known (the caller syncs and reads PS2Memory::isPath3Masked()).
    int queuedPath3Masked(PS2Memory &memory);
    void saveTimingState(ps2x::state::Writer &out);
    void loadTimingState(ps2x::state::Reader &in);
}
