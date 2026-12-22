#ifndef PS2_GS_FRONTEND_H
#define PS2_GS_FRONTEND_H

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

#include "runtime/gs/gs_backend.h"

struct GSRegisters;

// The display registers (PMODE, SMODE2, DISPFB1/2, DISPLAY1/2, BGCOLOR) as the present path reads them. GSRegisters keeps
// them as plain words the EE thread stores to while the present thread builds its request; this copy is what the present
// thread loads instead. Writers: PS2Memory after a privileged register store and at reset, the GS's own 0x59..0x5f
// registers, and GS::vblank() once per field for every other writer of GSRegisters (GsSetCrt, a state load).
namespace ps2x::gsdisp
{
    enum : unsigned { kPmode, kSmode2, kDispfb1, kDisplay1, kDispfb2, kDisplay2, kBgcolor, kCount };
    extern std::atomic<uint64_t> g_snap[kCount];
    void refresh(const GSRegisters &regs) noexcept;
    // PS2X_GS_FLIP_INBAND (gc-chain-1123): a display register write that travels behind the VU/GIF work kicked before it.
    // g_inbandPending[i] counts the writes of register i that are queued and not applied yet (the EE adds, the GIF stage
    // subtracts after its store); refresh() leaves such a register to them. g_inbandOk: the back end takes its display
    // registers from this copy under the GS state lock, or a raw GIF back end that holds a RawVsyncDisplay (its VSync
    // carries the EE's values, so GS::vblank first waits until every queued write is applied: asyncvif::settleInband).
    extern std::atomic<uint32_t> g_inbandPending[kCount];
    extern std::atomic<bool> g_inbandOk;
    // gc-play-1126: a raw GIF back end that takes its display registers from the VSync and lets them travel in band holds
    // one of these (the frame-rate wrapper). Not virtual, so GSRasterBackend's layout stays as it is. One such back end per
    // process (the game's own GS); rawVsyncDisplay() = one is alive.
    struct RawVsyncDisplay
    {
        RawVsyncDisplay() noexcept;
        ~RawVsyncDisplay();
        RawVsyncDisplay(const RawVsyncDisplay &) = delete;
        RawVsyncDisplay &operator=(const RawVsyncDisplay &) = delete;
    };
    bool rawVsyncDisplay() noexcept;
    inline void notePending(unsigned index) noexcept { g_inbandPending[index].fetch_add(1u, std::memory_order_acq_rel); }
    inline bool inbandCapable() noexcept { return g_inbandOk.load(std::memory_order_acquire); }
    void applyInband(unsigned index, uint64_t value) noexcept; // GIF stage thread
    inline void store(unsigned index, uint64_t value) noexcept { g_snap[index].store(value, std::memory_order_relaxed); }
    inline uint64_t load(unsigned index) noexcept { return g_snap[index].load(std::memory_order_relaxed); }
}

struct GSDebugSnapshot
{
    GSContext ctx[2]{};
    GSPrimReg prim{};
    GSTexaReg texa{};
    GSTexClutReg texclut{};
    uint64_t scanmsk = 0;
    uint64_t dimx = 0;
    uint64_t dthe = 0;
    uint64_t colclamp = 0;
    GSBitBltBuf bitbltbuf{};
    GSTrxPos trxpos{};
    GSTrxReg trxreg{};
    uint32_t trxdir = 0;
    uint32_t transferX = 0;
    uint32_t transferY = 0;
    uint32_t transferTotalPixels = 0;
    uint32_t transferCopiedPixels = 0;
    uint32_t lastDisplayBaseBytes = 0;
    GSFrameReg preferredDisplaySourceFrame{};
    uint32_t preferredDisplayDestFbp = 0;
    bool hasPreferredDisplaySource = false;
    uint32_t hostPresentationWidth = 0;
    uint32_t hostPresentationHeight = 0;
    uint32_t hostPresentationDisplayFbp = 0;
    uint32_t hostPresentationSourceFbp = 0;
    bool hostPresentationUsedPreferred = false;
    bool hasHostPresentationFrame = false;
    size_t localToHostPendingBytes = 0;
};

enum class GSDebugEventKind : uint8_t
{
    GifTag = 0,
    Register = 1,
    Draw = 2,
    Transfer = 3,
    Present = 4,
};

struct GSDebugHistoryEntry
{
    uint64_t seq = 0;
    uint64_t vsyncTick = 0;
    uint32_t frameIndex = 0;
    GSDebugEventKind kind = GSDebugEventKind::Register;

    uint8_t reg = 0;
    uint64_t regValue = 0;

    uint32_t gifSizeBytes = 0;
    uint32_t gifNloop = 0;
    uint8_t gifFlg = 0;
    uint8_t gifNreg = 0;

    GSPrimReg prim{};
    GSFrameReg frame{};
    GSZbufReg zbuf{};
    GSTex0Reg tex0{};
    GSScissorReg scissor{};
    uint64_t test = 0;
    uint64_t alpha = 0;

    uint32_t vertexCount = 0;
    float xMin = 0.0f;
    float xMax = 0.0f;
    float yMin = 0.0f;
    float yMax = 0.0f;
    double zMin = 0.0;
    double zMax = 0.0;
    uint8_t aMin = 0;
    uint8_t aMax = 0;

    GSBitBltBuf bitbltbuf{};
    GSTrxPos trxpos{};
    GSTrxReg trxreg{};
    uint32_t trxdir = 0;
    uint32_t transferPixels = 0;

    uint32_t displayFbp = 0;
    uint32_t sourceFbp = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    bool usedPreferred = false;
};

class GS
{
public:
    GS();
    ~GS() = default;

    void init(uint8_t *vram, uint32_t vramSize, struct GSRegisters *privRegs = nullptr);
    void reset();
    void setRasterBackend(std::unique_ptr<GSRasterBackend> backend);
    // An inner GS that a raster back end drives on its own thread (the native renderer's in-between frames, finding
    // 021): its GIF tag continuation is its own instead of the runtime GS's, its packets never join the runtime GS's
    // SIGNAL stall, and it neither counts downloads (ps2xGsDownloadSerial) nor writes PS2X_GIF_CAPTURE. Needs no
    // privileged registers. At most 4 at a time; setIsolated(false) before the object goes away.
    bool setIsolated(bool on);

    void processGIFPacket(const uint8_t *data, uint32_t sizeBytes);
    bool processNativePackedGIFPacket(const uint8_t *data, uint32_t sizeBytes);
    void uploadImageNative(uint64_t bitbltbuf,
                           uint64_t trxpos,
                           uint64_t trxreg,
                           uint64_t trxdir,
                           const uint8_t *data,
                           uint32_t sizeBytes);
    void writeRegister(uint8_t regAddr, uint64_t value);
    // EE vblank start (EeScheduler): back ends that take the raw GIF stream get the vsync, with the privileged
    // registers as they are now, in order with the GIF data.
    void vblank();

    const uint8_t *lockDisplaySnapshot(uint32_t &outSize);
    void unlockDisplaySnapshot();
    uint32_t getLastDisplayBaseBytes() const;
    const GSFrameReg &getContextFrame(int index) const
    {
        return m_ctx[(index != 0) ? 1 : 0].frame;
    }
    GSDebugSnapshot getDebugSnapshot() const;
    std::vector<GSDebugHistoryEntry> getDebugHistory() const;
    void clearDebugHistory();
    bool isDebugHistoryPaused() const;
    void setDebugHistoryPaused(bool paused);
    bool getPreferredDisplaySource(GSFrameReg &outSource, uint32_t &outDestFbp) const;
    void latchHostPresentationFrame();
    // The main loop, while it waits for the next field: latches again when the present vblank() queued for this field
    // was declined after the latch (n4c-2); without it that field was shown with the next one.
    void latchDeclinedPresent();
    // The back end's own present on the host window (n3 S4, gs_backend.h): main thread, around the window's life.
    bool backendCanPresent();
    bool attachPresentWindow(const HostNativeWindow &window);
    void detachPresentWindow();
    bool backendPresentsItself();
    // The picture the screen shows now as RGBA8 (sf-thumb: the picture of a save): drains the back end up to here (Flush, Sync),
    // takes its VRAM (SnapshotVram: the PCSX2 GS writes its render targets back, the CPU GS is the authority on the native
    // path) and decodes the display circuits from it with the CPU back end's own presentation code. False when there is no
    // picture. Any thread; the EE calls it at the moment the game opens its menu, the IOP at a save without one.
    bool captureDisplayRgba(std::vector<uint8_t> &outPixels, uint32_t &outWidth, uint32_t &outHeight);
    // The same in two steps: snapshotDisplay is the part that must run where the draws are drained (Flush, Sync, the VRAM copy,
    // the display request); decodeDisplay turns that copy into RGBA on any thread (the EE hands it to a worker).
    struct DisplayCapture
    {
        std::vector<uint8_t> vram;
        GSPresentationRequest request{};
        double queueMs = 0.0; // requestDisplayCapture: from the enqueue to the GS thread starting the job
        double workMs = 0.0;  // ... and the job itself (Flush + Sync + VRAM copy)
    };
    // The EE-side way (sf2): nothing is drained on the calling thread. The display request is taken now and an in-order job is
    // queued on the GS thread, which then drains (Flush, Sync) and copies the VRAM: it is exactly the frame before whatever the
    // caller draws next. `done` runs on the GS thread. The caller takes no GS lock and never waits; false when no threaded back end
    // is alive (nothing is queued then).
    bool requestDisplayCapture(std::function<void(DisplayCapture &&)> done);
    bool snapshotDisplay(DisplayCapture &out);
    static bool decodeDisplay(const DisplayCapture &in, std::vector<uint8_t> &outPixels, uint32_t &outWidth, uint32_t &outHeight);
    bool copyLatchedHostPresentationFrame(std::vector<uint8_t> &outPixels,
                                          uint32_t &outWidth,
                                          uint32_t &outHeight,
                                          uint32_t *outDisplayFbp = nullptr,
                                          uint32_t *outSourceFbp = nullptr,
                                          bool *outUsedPreferred = nullptr) const;
    bool clearFramebufferContext(uint32_t contextIndex, uint32_t rgba);
    bool clearActiveFramebuffer(uint32_t rgba);
    uint64_t nativeImageUploadCount() const { return m_nativeImageUploadCount; }
    uint64_t nativePackedGIFPacketCount() const { return m_nativePackedGIFPacketCount; }

    uint32_t consumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes);

    void refreshDisplaySnapshot();

    void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value);
    uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const;

private:
    friend struct GSStateAccess;
    void snapshotVRAM();
    void writeRegisterUnlocked(uint8_t regAddr, uint64_t value);
    void writeRegisterPacked(uint8_t regDesc, uint64_t lo, uint64_t hi);
    void uploadImageNativeUnlocked(uint64_t bitbltbuf,
                                   uint64_t trxpos,
                                   uint64_t trxreg,
                                   uint64_t trxdir,
                                   const uint8_t *data,
                                   uint32_t sizeBytes);
    void vertexKick(bool drawing);

    void recordDebugEventUnlocked(GSDebugHistoryEntry entry);
    GSDebugHistoryEntry makeDebugEventUnlocked(GSDebugEventKind kind) const;
    void recordGifTagDebugEventUnlocked(uint32_t sizeBytes, uint32_t nloop, uint8_t flg, uint32_t nreg);
    void recordRegisterDebugEventUnlocked(uint8_t regAddr, uint64_t value);
    void recordDrawDebugEventUnlocked(int vertexCount);
    void recordTransferDebugEventUnlocked();
    void recordPresentDebugEventUnlocked(uint32_t displayFbp, uint32_t sourceFbp, uint32_t width, uint32_t height, bool usedPreferred);

    void processImageData(const uint8_t *data, uint32_t sizeBytes);
    bool tryProcessNativeImageUploadPacket(const uint8_t *data, uint32_t sizeBytes);
    GSPrimitiveBatch buildDrawBatch(int vertexCount) const;
    void updatePreferredDisplaySourceForDraw(const GSPrimitiveBatch &batch);
    GSPresentationRequest buildPresentationRequestUnlocked() const;
    // PS2X_NATIVE_PRESENT_AT_VSYNC=1 (default off): a back end that presents itself gets each field's present queued
    // by the EE thread in vblank(), as PCSX2's GS presents at its vsync op, instead of by the main loop when it next
    // sees the new field (up to a host refresh later: the uneven present cadence of s4f's camp-menu). vblank() never
    // waits: with the previous present still queued (or the lifetime lock held) it leaves the field to the main loop,
    // whose latch waits as before. Each field is presented once: whoever claims its tick first.
    // =wait (tests only): vblank() presents every field, waiting for the slot; the main loop presents none.
    static bool presentAtVsync();
    static bool presentAtVsyncWait();
    bool claimSelfPresent();
    void selfPresentAtVblank(); // (its counters are file statics of gs_frontend.cpp: GS's layout stays as it was)
    // PS2X_GS_FLIP_INBAND: the store of an in-band display register write, under the state lock of the GS that owns the
    // game's privileged registers, so a present built under that lock sees it in order with the draws around it.
public:
    static void applyDisplayWriteInband(unsigned index, uint64_t value) noexcept;

private:


    GSContext &activeContext();

    uint8_t *m_localMemoryStorage = nullptr;
    uint32_t m_localMemorySize = 0u;
    struct GSRegisters *m_privRegs = nullptr;
    bool m_rawGif = false; // m_backend->WantsRawGif(): the GIF bytes go to the back end, no draws or uploads
    mutable std::recursive_mutex m_stateMutex;
    mutable std::mutex m_backendLifetimeMutex;
    mutable std::mutex m_presentationMutex;

    GSContext m_ctx[2];
    GSPrimReg m_prim{};
    GSPrimReg m_primRegister{};
    GSPrimReg m_prmodeRegister{};

    uint8_t m_curR = 0x80, m_curG = 0x80, m_curB = 0x80, m_curA = 0x80;
    float m_curQ = 1.0f;
    float m_curS = 0.0f, m_curT = 0.0f;
    uint16_t m_curU = 0, m_curV = 0;
    uint8_t m_curFog = 0;
    uint8_t m_fogR = 0, m_fogG = 0, m_fogB = 0;

    bool m_prmodecont = true;
    bool m_pabe = false;
    uint64_t m_scanmsk = 0;
    uint64_t m_dimx = 0;
    uint64_t m_dthe = 0;
    uint64_t m_colclamp = 0;
    GSTexaReg m_texa{0u, false, 0u};
    GSTexClutReg m_texclut{0u, 0u, 0u};

    GSBitBltBuf m_bitbltbuf{};
    GSTrxPos m_trxpos{};
    GSTrxReg m_trxreg{};
    uint32_t m_trxdir = 3;


    static constexpr int kMaxVerts = 6;
    GSVertex m_vtxQueue[kMaxVerts];
    // gscost-1219 lever 1: a vertex-only PACKED tag's primitives, gathered by vertexKick and sent in one SubmitSpan.
    bool m_spanOn = false;
    std::vector<GSVertex> m_spanVerts;
    uint32_t m_spanPrims = 0;
    GSPrimitiveBatch m_spanBatch{}; // the tag's state; vertices of the current primitive (display-source rule)
    int m_vtxCount = 0;
    int m_vtxIndex = 0;

    std::vector<uint8_t> m_displaySnapshot;
    std::mutex m_snapshotMutex;
    uint32_t m_lastDisplayBaseBytes = 0;
    GSFrameReg m_preferredDisplaySourceFrame{};
    uint32_t m_preferredDisplayDestFbp = 0;
    bool m_hasPreferredDisplaySource = false;
    std::vector<uint8_t> m_hostPresentationFrame;
    uint32_t m_hostPresentationWidth = 0;
    uint32_t m_hostPresentationHeight = 0;
    uint32_t m_hostPresentationDisplayFbp = 0;
    uint32_t m_hostPresentationSourceFbp = 0;
    bool m_hostPresentationUsedPreferred = false;
    bool m_hasHostPresentationFrame = false;
    uint64_t m_nativeImageUploadCount = 0;
    uint64_t m_nativePackedGIFPacketCount = 0;

    static constexpr size_t kDebugHistoryCapacity = 512;
    std::array<GSDebugHistoryEntry, kDebugHistoryCapacity> m_debugHistory{};
    size_t m_debugHistoryWrite = 0;
    size_t m_debugHistoryCount = 0;
    uint64_t m_debugNextSeq = 1;
    uint32_t m_debugFrameIndex = 0;
    uint64_t m_debugLastVsyncTick = UINT64_MAX;
    bool m_debugHistoryPaused = true;

    std::unique_ptr<GSRasterBackend> m_backend;
};

#endif
