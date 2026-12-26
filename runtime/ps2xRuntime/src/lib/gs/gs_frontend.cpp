#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_flip_hold.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_recording.h"
#include "runtime/gs/gs_state_padding.h"
#include "runtime/gs/gs_threaded_backend.h"
#include "ps2_log.h"
#include "runtime/ps2_memory.h"
#include "runtime/ps2_async_vif.h"
#include "runtime/ps2_button_icons.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt8.h"
#include <atomic>
#include <chrono>
#include <vector>
#include <mutex>
#include <deque>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <sstream>
#include <string>

// Level B (default off): runtime/gs/gs_levelb.h's shared state, and the 0x7F marker write below.
#include "runtime/gs/gs_levelb.h"

// GS SIGNAL stall. On hardware, a SIGNAL that arrives while CSR.SIGNAL is still set stops the GS: nothing after it in
// the GIF stream is processed until the EE clears the bit. Urban Reign relies on it: its draw list continues past
// SIGNALs whose interrupt handler kicks the next chunks, and the final FB0 -> display copy must run after them.
// When a PACKED A+D SIGNAL meets a pending CSR.SIGNAL, the rest of the packet (starting at that SIGNAL) and every packet
// submitted afterwards are deferred; ps2xGsReleaseStall() replays them in order once the EE clears the bit.
// PS2X_GS_SIGNAL_STALL=0 disables it. The state is file-local so gs_frontend.h (in the generated-code PCH) is unchanged.
uint32_t g_gsTraceSrc = 0xFFFFFFFFu; // guest address of the submitted GIF packet (copy for path 3)
thread_local int g_gsTracePath = -1; // GIF path being processed (set by GifArbiter), shown in PS2X_GS_TRACE draws
// Incremented on every local->host (TRXDIR=1) transfer; ps2_memory.cpp only touches the GS for VIF1 FIFO reads
// while a download is pending, so VIF1_STAT polls stay cheap.
std::atomic<uint32_t> g_gsDownloadSerial{0u};

namespace
{
    struct GsSignalStall
    {
        bool active = false;
        std::deque<std::vector<uint8_t>> queue;
        GS *owner = nullptr;
        GSRegisters *regs = nullptr; // owner's privileged registers (CSR), for ps2xGsStallNeedsRelease
    };
    GsSignalStall g_stall;
    std::mutex g_stallMutex;
    thread_local bool t_stallReplaying = false;
    thread_local bool t_stalledAgain = false;

    bool gsSignalStallEnabled()
    {
        static const bool enabled = [] { const char *v = std::getenv("PS2X_GS_SIGNAL_STALL"); return !v || *v != '0'; }();
        return enabled;
    }

    void appendGifTag(std::vector<uint8_t> &out, uint32_t nloop, bool eop, uint8_t flg, uint32_t nreg, uint64_t regs)
    {
        const uint64_t lo = static_cast<uint64_t>(nloop & 0x7FFFu) | (static_cast<uint64_t>(eop ? 1u : 0u) << 15) |
                            (static_cast<uint64_t>(flg & 3u) << 58) | (static_cast<uint64_t>(nreg & 0xFu) << 60);
        uint8_t bytes[16];
        std::memcpy(bytes, &lo, 8);
        std::memcpy(bytes + 8, &regs, 8);
        out.insert(out.end(), bytes, bytes + 16);
    }
}

void ps2xGsReleaseStall();

// PS2X_GS_GIF_FAST (default 0, read once): bit 0 = no debug-history calls while the history is paused (they return at
// once then), bit 1 = a vertex-only PACKED tag loop on the raw GIF path (no PRIM / A+D / other registers in the tag,
// the whole tag in the packet), bit 2 = verify bit 1: each fast tag also runs through the generic register writes from
// the same start state, the two results are compared field by field ("[gs-gif-fast] differs", counts in
// "[gs-gif-fast] verify:"), and the fast result is kept. Bits 0 and 1 give the same GS state as the generic path.
// PS2X_GS_GIF_FAST_FUZZ=<streams> (GS::init, before the game runs): random GIF streams through a GS with mask 0 and one
// with mask 7 on a stub raw back end, state and back-end calls compared after every packet, then exit (code 0 = no
// difference); PS2X_GS_GIF_FAST_FUZZ_SEED sets the seed.
// PS2X_GS_GIF_CAPTURE=<file>: every processGIFPacket input (not the stall replays) as u32 size + bytes, up to
// PS2X_GS_GIF_CAPTURE_MB (default 512) MB, for the gs-gif-fast differential test tool.
namespace
{
    std::atomic<int> g_gifFastMask{-1};
    thread_local int t_gifFastOverride = -1; // the in-process fuzz runs one GS with mask 0 and one with the fast path
    std::atomic<uint64_t> g_gifVerifyTags{0};
    std::atomic<uint64_t> g_gifVerifyDiffs{0};

    int gifFastMask()
    {
        if (t_gifFastOverride >= 0)
            return t_gifFastOverride;
        int m = g_gifFastMask.load(std::memory_order_relaxed);
        if (m < 0)
        {
            const char *v = std::getenv("PS2X_GS_GIF_FAST");
            m = v ? static_cast<int>(std::strtol(v, nullptr, 0) & 7) : 0;
            g_gifFastMask.store(m, std::memory_order_relaxed);
        }
        return m;
    }

    struct GifCapture
    {
        std::mutex mutex;
        std::FILE *file = nullptr;
        uint64_t left = 0u;
        bool opened = false;
    };
    GifCapture g_gifCapture;

    void gifCaptureWrite(const uint8_t *data, uint32_t sizeBytes)
    {
        static const char *path = std::getenv("PS2X_GS_GIF_CAPTURE");
        if (!path || !*path)
            return;
        std::lock_guard<std::mutex> lock(g_gifCapture.mutex);
        if (!g_gifCapture.opened)
        {
            g_gifCapture.opened = true;
            g_gifCapture.file = std::fopen(path, "wb");
            const char *mb = std::getenv("PS2X_GS_GIF_CAPTURE_MB");
            g_gifCapture.left = static_cast<uint64_t>(mb ? std::strtoull(mb, nullptr, 0) : 512u) << 20;
            if (!g_gifCapture.file)
                std::fprintf(stderr, "[gs-gif-capture] cannot open %s\n", path);
        }
        if (!g_gifCapture.file)
            return;
        const uint64_t need = 4u + static_cast<uint64_t>(sizeBytes);
        if (need > g_gifCapture.left)
        {
            std::fclose(g_gifCapture.file);
            g_gifCapture.file = nullptr;
            std::fprintf(stderr, "[gs-gif-capture] size cap reached, capture closed\n");
            return;
        }
        g_gifCapture.left -= need;
        std::fwrite(&sizeBytes, 4, 1, g_gifCapture.file);
        std::fwrite(data, 1, sizeBytes, g_gifCapture.file);
    }

    // PS2X_GS_GIF_FAST_FUZZ's back end: takes the raw GIF stream and folds every call and its data into a hash.
    class GifFuzzBackend final : public GSRasterBackend
    {
    public:
        uint64_t hash = 1469598103934665603ull;
        uint64_t calls = 0u;
        void mix(uint64_t v)
        {
            ++calls;
            for (int i = 0; i < 8; ++i)
                hash = (hash ^ ((v >> (8 * i)) & 0xFFu)) * 1099511628211ull;
        }
        void mixBytes(const uint8_t *d, uint32_t n)
        {
            mix(n);
            for (uint32_t i = 0; i < n; ++i)
                hash = (hash ^ d[i]) * 1099511628211ull;
        }
        void Initialize(uint8_t *, uint32_t) override { mix(1); }
        void Reset() override { mix(2); }
        void Submit(const GSPrimitiveBatch &b) override { mix(3); mix(b.vertexCount); }
        void LoadClut(const GSTex0Reg &, const GSTexClutReg &) override { mix(4); }
        void BeginTransfer(const GSTransferCommand &c) override { mix(5); mix(c.direction); }
        void UploadImage(const uint8_t *d, uint32_t n) override { mix(6); mixBytes(d, n); }
        void Flush() override { mix(7); }
        void TextureFlush() override { mix(8); }
        void Sync(GSSyncReason r) override { mix(9); mix(static_cast<uint64_t>(r)); }
        PresentationFrame Present(const GSPresentationRequest &) override { mix(10); return {}; }
        bool ClearFramebuffer(const GSContext &, uint32_t c) override { mix(11); mix(c); return false; }
        uint32_t ConsumeLocalToHostBytes(uint8_t *, uint32_t) override { mix(12); return 0u; }
        uint32_t ReadVram(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) const override { return 0u; }
        void WriteVram(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t v) override { mix(13); mix(v); }
        void SnapshotVram(std::vector<uint8_t> &out) const override { out.clear(); }
        GSTransferSnapshot GetTransferSnapshot() const override { return {}; }
        bool WantsRawGif() const override { return true; }
        void RawGif(const uint8_t *d, uint32_t n) override { mix(14); mixBytes(d, n); }
        void VSync(const GSVSyncRegs &) override { mix(15); }
        void GsReset() override { mix(16); }
    };
}

extern "C" void ps2xGsGifFastSet(int mask) { g_gifFastMask.store(mask & 7, std::memory_order_relaxed); }
extern "C" void ps2xGsGifCaptureClose()
{
    std::lock_guard<std::mutex> lock(g_gifCapture.mutex);
    if (g_gifCapture.file)
        std::fclose(g_gifCapture.file);
    g_gifCapture.file = nullptr;
}

// GIF tag continuation. The GIF keeps a tag's remaining NLOOP across DMA transfers: games build long REGLIST/PACKED
// packets in a scratchpad double buffer and send them in chunks where only the first chunk carries the GIFtag
// (Urban Reign's FB -> display copy). When a packet ends mid-tag, the rest of the tag is resumed with the next packet.
// PS2X_GIF_CONTINUATION=0 restores the old behaviour (the tail of the tag is dropped).
namespace
{
    struct GifTagContinuation
    {
        bool active = false;
        uint64_t tagLo = 0u;
        uint64_t tagHi = 0u;
        uint32_t loopsLeft = 0u; // loops not finished yet, including the partial one
        uint32_t regIndex = 0u;  // first register of the partial loop
        bool padOdd = false;     // REGLIST: the original tag had an odd register count (8-byte pad at its end)
        float packedQ = 1.0f;    // PACKED: the Q of the last ST that no RGBAQ has taken yet
    };
    GifTagContinuation g_gifCont;

    bool gifContinuationEnabled()
    {
        static const bool enabled = [] { const char *v = std::getenv("PS2X_GIF_CONTINUATION"); return !v || *v != '0'; }();
        return enabled;
    }

    void saveGifContinuation(GifTagContinuation &cont, uint64_t tagLo, uint64_t tagHi, uint32_t loopsLeft, uint32_t regIndex,
                             bool padOdd, float packedQ)
    {
        if (!gifContinuationEnabled() || loopsLeft == 0u)
            return;
        cont = {true, tagLo, tagHi, loopsLeft, regIndex, padOdd, packedQ};
    }

    // GS::setIsolated: the inner GS objects with their own continuation (every other GS shares g_gifCont).
    struct IsolatedGs
    {
        std::atomic<const GS *> owner{nullptr};
        GifTagContinuation cont;
    };
    IsolatedGs g_isolatedGs[4];
    std::atomic<int> g_isolatedCount{0};

    IsolatedGs *isolatedOf(const GS *gs)
    {
        if (g_isolatedCount.load(std::memory_order_acquire) == 0)
            return nullptr;
        for (IsolatedGs &slot : g_isolatedGs)
            if (slot.owner.load(std::memory_order_acquire) == gs)
                return &slot;
        return nullptr;
    }
}

namespace
{
// sf2c: the context frames and the preferred display source of the (one) game GS as of the last FRAME write, preferred-source
// change or present, packed in relaxed atomics: the save picture's capture on the EE thread reads them with no state lock, which a
// GIF packet holds while it waits for room in the GS queue (10-30 ms under load). No GS class member (no header change).
struct CaptureView
{
    std::atomic<uint64_t> frame[2]{};
    std::atomic<uint64_t> preferredFrame{0};
    std::atomic<uint64_t> preferredMeta{0}; // destFbp | has << 32
};
CaptureView g_captureView;

// A GSFrameReg in one word (fbp up to 16 bits: a preferred source holds a TBP0 there)
inline uint64_t packFrame(const GSFrameReg &f)
{
    return (static_cast<uint64_t>(f.fbp) & 0xFFFFull) | ((static_cast<uint64_t>(f.fbw) & 0xFFull) << 16) |
           ((static_cast<uint64_t>(f.psm) & 0xFFull) << 24) | (static_cast<uint64_t>(f.fbmsk) << 32);
}

inline GSFrameReg unpackFrame(uint64_t v)
{
    GSFrameReg f{};
    f.fbp = static_cast<uint32_t>(v & 0xFFFFu);
    f.fbw = static_cast<uint32_t>((v >> 16) & 0xFFu);
    f.psm = static_cast<uint8_t>((v >> 24) & 0xFFu);
    f.fbmsk = static_cast<uint32_t>(v >> 32);
    return f;
}

inline void publishViewPreferred(const GSFrameReg &source, uint32_t destFbp, bool has)
{
    g_captureView.preferredFrame.store(packFrame(source), std::memory_order_relaxed);
    g_captureView.preferredMeta.store(static_cast<uint64_t>(destFbp) | (has ? (1ull << 32) : 0ull), std::memory_order_relaxed);
}
} // namespace

// Defined in ps2_memory.cpp: SIGNAL delivery with stall (queue) semantics.
void ps2xGsSignal(GSRegisters &gs, uint32_t id, uint32_t mask);
bool ps2xGsSignalBlocked(const GSRegisters &gs);
void ps2xGsFinish(GSRegisters &gs);

namespace
{
    // PS2X_GS_SIGNAL_LOG=1: log SIGNAL/FINISH/LABEL register writes with the CSR state they found (first 400).
    bool gsSignalTraceAll()
    {
        static const bool enabled = [] { const char *v = std::getenv("PS2X_GS_SIGNAL_LOG"); return v && *v == '2'; }();
        return enabled;
    }

    bool gsSignalLogEnabled()
    {
        static const bool enabled = [] { const char *v = std::getenv("PS2X_GS_SIGNAL_LOG"); return v && *v == '1'; }();
        return enabled;
    }

    void gsSignalLog(const char *reg, uint64_t value, uint64_t csrBefore)
    {
        static std::atomic<int> count{0};
        if (count.fetch_add(1) < 400)
            std::fprintf(stderr, "[gs-signal] %s value=0x%016llx csr_before=0x%llx\n", reg, static_cast<unsigned long long>(value),
                         static_cast<unsigned long long>(csrBefore));
    }
}


namespace
{
    struct GsTraceConfig
    {
        uint64_t firstTick = 0;
        uint64_t endTick = 0;
        uint64_t lastTick = UINT64_MAX;
        std::FILE *file = nullptr;
        std::string vramPath;
    };

    GsTraceConfig &gsTrace()
    {
        static GsTraceConfig config = []
        {
            GsTraceConfig result;
            const char *value = std::getenv("PS2X_GS_TRACE");
            unsigned long long first = 0;
            unsigned long long count = 0;
            char path[512]{};
            if (value && std::sscanf(value, "%llu:%llu:%511[^\n]", &first, &count, path) == 3)
            {
                result.firstTick = first;
                result.endTick = first + count;
                result.file = std::fopen(path, "w");
                result.vramPath = std::string(path) + ".vram";
            }
            return result;
        }();
        return config;
    }

    std::FILE *gsTraceFile(const GSRegisters *regs, const uint8_t *vram = nullptr, uint32_t vramSize = 0u)
    {
        GsTraceConfig &config = gsTrace();
        if (!config.file || !regs)
            return nullptr;
        const uint64_t tick = regs->vsyncTick.load(std::memory_order_acquire);
        if (tick < config.firstTick)
            return nullptr;
        if (tick >= config.endTick)
        {
            std::fclose(config.file);
            config.file = nullptr;
            return nullptr;
        }
        if (tick != config.lastTick)
        {
            if (config.lastTick == UINT64_MAX && vram && vramSize)
            {
                if (std::FILE *dump = std::fopen(config.vramPath.c_str(), "wb"))
                {
                    std::fwrite(vram, 1, vramSize, dump);
                    std::fclose(dump);
                }
            }
            config.lastTick = tick;
            std::fprintf(config.file,
                         "V tick=%llu pmode=%llx smode2=%llx dispfb1=%llx display1=%llx dispfb2=%llx display2=%llx bgcolor=%llx\n",
                         static_cast<unsigned long long>(tick),
                         static_cast<unsigned long long>(regs->pmode),
                         static_cast<unsigned long long>(regs->smode2),
                         static_cast<unsigned long long>(regs->dispfb1),
                         static_cast<unsigned long long>(regs->display1),
                         static_cast<unsigned long long>(regs->dispfb2),
                         static_cast<unsigned long long>(regs->display2),
                         static_cast<unsigned long long>(regs->bgcolor));
        }
        return config.file;
    }

    void traceDraw(std::FILE *file, const GSPrimitiveBatch &batch)
    {
        std::fprintf(file, "P%d src=%08x ", g_gsTracePath, g_gsTraceSrc);
        const GSDrawState &st = batch.state;
        const GSContext &c = st.context;
        const GSPrimReg &p = st.prim;
        std::fprintf(file,
                     "D prim=%u iip=%d tme=%d fge=%d abe=%d aa1=%d fst=%d ctxt=%d fix=%d"
                     " frame=%x/%u/%02x/%08x zbuf=%x/%02x/%d"
                     " tex0=%x/%u/%02x/%ux%u/tcc%u/tfx%u/cbp%x/cpsm%02x/csm%u/csa%u/cld%u"
                     " tex1=%llx clamp=%llx alpha=%llx test=%llx fba=%llx scissor=%u-%u,%u-%u ofs=%u,%u"
                     " texa=%u/%d/%u pabe=%d dthe=%llx colclamp=%llx",
                     static_cast<unsigned>(p.type), p.iip, p.tme, p.fge, p.abe, p.aa1, p.fst, p.ctxt, p.fix,
                     c.frame.fbp, c.frame.fbw, c.frame.psm, c.frame.fbmsk, c.zbuf.zbp, c.zbuf.psm, c.zbuf.zmask,
                     c.tex0.tbp0, c.tex0.tbw, c.tex0.psm, 1u << c.tex0.tw, 1u << c.tex0.th, c.tex0.tcc, c.tex0.tfx,
                     c.tex0.cbp, c.tex0.cpsm, c.tex0.csm, c.tex0.csa, c.tex0.cld,
                     static_cast<unsigned long long>(c.tex1), static_cast<unsigned long long>(c.clamp),
                     static_cast<unsigned long long>(c.alpha), static_cast<unsigned long long>(c.test),
                     static_cast<unsigned long long>(c.fba), c.scissor.x0, c.scissor.x1, c.scissor.y0, c.scissor.y1,
                     c.xyoffset.ofx, c.xyoffset.ofy, st.texa.ta0, st.texa.aem, st.texa.ta1, st.pabe,
                     static_cast<unsigned long long>(st.dthe), static_cast<unsigned long long>(st.colclamp));
        for (uint32_t i = 0; i < batch.vertexCount; ++i)
        {
            const GSVertex &v = batch.vertices[i];
            std::fprintf(file, " | %.2f,%.2f z=%.0f rgba=%02x%02x%02x%02x uv=%.2f,%.2f st=%g,%g q=%g",
                         v.x, v.y, v.z, v.r, v.g, v.b, v.a, v.u / 16.0, v.v / 16.0, v.s, v.t, v.q);
        }
        std::fputc('\n', file);
    }

    void traceTransfer(std::FILE *file, const GSBitBltBuf &b, const GSTrxPos &pos, const GSTrxReg &reg, uint32_t dir)
    {
        std::fprintf(file, "T dir=%u src=%x/%u/%02x dst=%x/%u/%02x ss=%u,%u ds=%u,%u size=%ux%u\n",
                     dir, b.sbp, b.sbw, b.spsm, b.dbp, b.dbw, b.dpsm, pos.ssax, pos.ssay, pos.dsax, pos.dsay, reg.rrw, reg.rrh);
    }
}

namespace
{
    GSPrimReg decodePrimRegister(uint64_t value)
    {
        GSPrimReg prim{};
        prim.type = static_cast<GSPrimType>(value & 0x7u);
        prim.iip = ((value >> 3) & 1u) != 0u;
        prim.tme = ((value >> 4) & 1u) != 0u;
        prim.fge = ((value >> 5) & 1u) != 0u;
        prim.abe = ((value >> 6) & 1u) != 0u;
        prim.aa1 = ((value >> 7) & 1u) != 0u;
        prim.fst = ((value >> 8) & 1u) != 0u;
        prim.ctxt = ((value >> 9) & 1u) != 0u;
        prim.fix = ((value >> 10) & 1u) != 0u;
        return prim;
    }

    static inline uint64_t loadLE64(const uint8_t *p)
    {
        uint64_t v;
        std::memcpy(&v, p, 8);
        return v;
    }

    struct PackedGifPacketTag
    {
        uint64_t lo = 0u;
        uint64_t hi = 0u;
        uint32_t payloadOffset = 0u;
        uint32_t nloop = 0u;
        uint32_t nreg = 0u;
        uint8_t regs[16]{};
    };

    template <typename Visitor>
    bool visitPackedGifPacket(const uint8_t *data, uint32_t sizeBytes, Visitor &&visitor)
    {
        uint32_t offset = 0u;
        while (offset + 16u <= sizeBytes)
        {
            PackedGifPacketTag tag{};
            tag.lo = loadLE64(data + offset);
            tag.hi = loadLE64(data + offset + 8u);

            const uint8_t flg = static_cast<uint8_t>((tag.lo >> 58u) & 0x3u);
            if (flg != GIF_FMT_PACKED)
                return false;

            tag.nloop = static_cast<uint32_t>(tag.lo & 0x7FFFu);
            tag.nreg = static_cast<uint32_t>((tag.lo >> 60u) & 0xFu);
            if (tag.nreg == 0u)
                tag.nreg = 16u;

            const uint64_t payloadBytes64 =
                static_cast<uint64_t>(tag.nloop) * static_cast<uint64_t>(tag.nreg) * 16ull;
            if (payloadBytes64 > 0xFFFFFFFFull)
                return false;

            offset += 16u;
            const uint32_t payloadBytes = static_cast<uint32_t>(payloadBytes64);
            if (payloadBytes > sizeBytes - offset)
                return false;

            tag.payloadOffset = offset;
            for (uint32_t i = 0u; i < tag.nreg; ++i)
                tag.regs[i] = static_cast<uint8_t>((tag.hi >> (i * 4u)) & 0xFu);

            if (!visitor(tag))
                return false;

            offset += payloadBytes;
        }

        return offset == sizeBytes;
    }

    bool validatePackedGifPacket(const uint8_t *data, uint32_t sizeBytes)
    {
        return visitPackedGifPacket(data, sizeBytes, [](const PackedGifPacketTag &)
                                    { return true; });
    }

    std::atomic<uint32_t> s_debugGifPacketCount{0};
    std::atomic<uint32_t> s_debugGsRegisterCount{0};
    std::atomic<uint32_t> s_debugGsPackedVertexCount{0};
    std::atomic<uint32_t> s_debugGsVertexKickCount{0};
    std::atomic<uint32_t> s_debugCopyRegCount{0};
    std::atomic<uint32_t> s_debugTexaWriteCount{0};
    std::atomic<uint32_t> s_debugCvFontUploadCount{0};
    std::atomic<uint32_t> s_debugLocalCopyCount{0};
}


namespace ps2x::fliphold
{
    namespace
    {
        int64_t nowNs() noexcept
        {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }
        // EE thread only: frames finished, the time of the last one, the count at the last flip and the buffer the first
        // flip after a finished frame showed (the newest whole picture).
        uint64_t s_frames = 0u, s_framesAtFlip = 0u;
        int64_t s_frameNs = 0;
        uint32_t s_whole = 0u, s_drawn = 0u; // s_drawn: the whole picture before, now the buffer the game draws into
        bool s_haveWhole = false, s_haveDrawn = false;
        bool s_releaseDue = false; // a flip back seen by noteDispfb1, published by noteRefreshed (after the copy has it)
        // bit 32: a hold; bit 33: released (the EE flipped back to a whole picture; the GS side's copy may still show the
        // held buffer while that flip travels in band); low word: the held DISPFB1
        std::atomic<uint64_t> g_hold{0u};
        std::atomic<int64_t> g_holdEnd{0}; // steady_clock ns: the hold's last moment
        // The arte camera cuts stall the EE 0.2-1.5 s on a slow PC: a hold lasts up to 2 s, then the flips are the game's own.
        constexpr int64_t kHoldNs = 2'000'000'000;
        constexpr int64_t kStallNs = 2'000'000'000;
        std::atomic<uint64_t> g_early{0u};
    }

    bool enabled() noexcept
    {
        static const bool on = []
        {
            const char *v = std::getenv("PS2X_FLIP_HOLD");
            const bool inBand = (ps2x::asyncvif::flipInbandMode() & 2u) != 0u, want = wanted(v, inBand);
            std::fprintf(stderr, "[gs] flip hold: %s\n", v && *v ? (want ? "on (PS2X_FLIP_HOLD)" : "off (PS2X_FLIP_HOLD=0)") : want ? "on" : "off (the flips travel in band, behind their draws)");
            return want;
        }();
        return on;
    }

    void noteFrameShown() noexcept
    {
        ++s_frames;
        s_frameNs = nowNs();
    }

    void noteDispfb1(uint32_t value) noexcept
    {
        static uint32_t last = ~0u; // a write of the same value is no flip
        if (value == last)
            return;
        last = value;
        if (s_frames == 0u || !enabled())
            return;
        if (s_frames != s_framesAtFlip)
        {
            // The first flip after a finished frame: that frame's buffer, whole.
            s_framesAtFlip = s_frames;
            if (s_haveWhole && value != s_whole)
            {
                s_drawn = s_whole;
                s_haveDrawn = true;
            }
            s_whole = value;
            s_haveWhole = true;
            s_releaseDue = true;
            return;
        }
        const int64_t now = nowNs();
        if (!s_haveDrawn || value != s_drawn || now - s_frameNs > kStallNs)
        {
            s_releaseDue = true; // back on the whole picture (or no stall any more)
            return;
        }
        s_releaseDue = false;
        // No frame finished since the flip to the whole picture: this buffer is the one being drawn.
        if (g_early.fetch_add(1u, std::memory_order_relaxed) == 0u)
            std::fprintf(stderr, "[gs] flip hold: the first early flip (DISPFB1 %x while %x is the whole picture)\n", value, s_whole);
        g_holdEnd.store(s_frameNs + kHoldNs, std::memory_order_relaxed); // at most 2 s after the last finished frame
        g_hold.store((1ull << 32) | value, std::memory_order_release);
    }

    void noteRefreshed() noexcept
    {
        if (!s_releaseDue)
            return;
        s_releaseDue = false;
        g_hold.fetch_or(1ull << 33, std::memory_order_acq_rel);
    }

    uint64_t mark(uint64_t dispfb1) noexcept
    {
        dispfb1 &= ~kHeldBit; // padding on the GS: only this function sets it
        uint64_t hold = g_hold.load(std::memory_order_acquire);
        // Released and no DISPFB1 write in band: the copy is the EE's, the hold is over.
        while ((hold >> 33) != 0u && ps2x::gsdisp::g_inbandPending[ps2x::gsdisp::kDispfb1].load(std::memory_order_acquire) == 0u)
            if (g_hold.compare_exchange_weak(hold, 0u, std::memory_order_acq_rel))
                return dispfb1;
        if ((hold >> 32) == 0u)
            return dispfb1;
        if (static_cast<uint32_t>(hold) != static_cast<uint32_t>(dispfb1) || nowNs() > g_holdEnd.load(std::memory_order_relaxed))
            return dispfb1;
        return dispfb1 | kHeldBit;
    }
}

namespace ps2x::gsdisp
{
    std::atomic<uint64_t> g_snap[kCount];

    std::atomic<uint32_t> g_inbandPending[kCount];
    std::atomic<bool> g_inbandOk{false};
    void refresh(const GSRegisters &regs) noexcept
    {
        // A register with an in-band write on its way keeps the copy's value: the EE's is ahead of the GS by that write.
        // (Callers are on the EE thread, the only one that adds to g_inbandPending; a count of 0 here means every queued
        // write is stored, and the copy then already holds the EE's value.)
        const uint64_t values[kCount] = {regs.pmode, regs.smode2, regs.dispfb1, regs.display1, regs.dispfb2, regs.display2, regs.bgcolor};
        for (unsigned index = 0; index < kCount; ++index)
            if (g_inbandPending[index].load(std::memory_order_acquire) == 0u)
                store(index, values[index]);
    }
    void applyInband(unsigned index, uint64_t value) noexcept
    {
        if (index >= kCount)
            return;
        GS::applyDisplayWriteInband(index, value);
        g_inbandPending[index].fetch_sub(1u, std::memory_order_acq_rel);
    }
    namespace
    {
        std::atomic<int> s_rawVsyncDisplays{0};
    }
    RawVsyncDisplay::RawVsyncDisplay() noexcept { s_rawVsyncDisplays.fetch_add(1, std::memory_order_acq_rel); }
    RawVsyncDisplay::~RawVsyncDisplay() { s_rawVsyncDisplays.fetch_sub(1, std::memory_order_acq_rel); }
    bool rawVsyncDisplay() noexcept { return s_rawVsyncDisplays.load(std::memory_order_acquire) > 0; }
}

namespace
{
    std::atomic<GS *> s_inbandOwner{nullptr}; // the GS bound to the game's privileged registers (GS::init)
}

void GS::applyDisplayWriteInband(unsigned index, uint64_t value) noexcept
{
    if (GS *gs = s_inbandOwner.load(std::memory_order_acquire))
    {
        std::lock_guard<std::recursive_mutex> lock(gs->m_stateMutex);
        ps2x::gsdisp::store(index, value);
        return;
    }
    ps2x::gsdisp::store(index, value);
}

GS::GS()
    : m_backend(GSThreadedBackend::MakeDefault())
{
    m_rawGif = m_backend && m_backend->WantsRawGif();
    reset();
}

void GS::init(uint8_t *vram, uint32_t vramSize, GSRegisters *privRegs)
{
    if (const char *fuzzEnv = std::getenv("PS2X_GS_GIF_FAST_FUZZ"))
    {
        // Two scratch GS objects on GifFuzzBackend, one with mask 0 (generic path) and one with mask 7 (fast path +
        // verify), fed the same random GIF streams cut into random 16-byte aligned packets. g_gifCont is shared by
        // every GS that is not isolated (setIsolated), so it is swapped per object. No privileged registers: SIGNAL
        // never stalls.
        const uint32_t streams = static_cast<uint32_t>(std::strtoul(fuzzEnv, nullptr, 0));
        const char *seedEnv = std::getenv("PS2X_GS_GIF_FAST_FUZZ_SEED");
        uint64_t rng = seedEnv ? std::strtoull(seedEnv, nullptr, 0) : 0x5EEDull;
        auto next = [&rng]()
        {
            uint64_t z = (rng += 0x9E3779B97F4A7C15ull);
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
            return z ^ (z >> 31);
        };
        auto pick = [&next](uint32_t n) { return static_cast<uint32_t>(next() % n); };
        std::vector<uint8_t> vramA(4u << 20), vramB(4u << 20);
        GS a, b;
        GifFuzzBackend *backA = new GifFuzzBackend, *backB = new GifFuzzBackend;
        a.setRasterBackend(std::unique_ptr<GSRasterBackend>(backA));
        b.setRasterBackend(std::unique_ptr<GSRasterBackend>(backB));
        a.m_localMemoryStorage = vramA.data();
        b.m_localMemoryStorage = vramB.data();
        a.m_localMemorySize = b.m_localMemorySize = static_cast<uint32_t>(vramA.size());
        a.m_privRegs = b.m_privRegs = nullptr;
        auto bits = [](float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; };
        auto bits64 = [](double d) { uint64_t u; std::memcpy(&u, &d, 8); return u; };
        auto same = [&](const GS &x, const GS &y)
        {
            bool ok = x.m_curR == y.m_curR && x.m_curG == y.m_curG && x.m_curB == y.m_curB && x.m_curA == y.m_curA &&
                      x.m_curFog == y.m_curFog && bits(x.m_curQ) == bits(y.m_curQ) && bits(x.m_curS) == bits(y.m_curS) &&
                      bits(x.m_curT) == bits(y.m_curT) && x.m_curU == y.m_curU && x.m_curV == y.m_curV &&
                      x.m_vtxCount == y.m_vtxCount && x.m_vtxIndex == y.m_vtxIndex && x.m_prim.type == y.m_prim.type &&
                      x.m_primRegister.type == y.m_primRegister.type;
            for (int i = 0; i < kMaxVerts && ok; ++i)
            {
                const GSVertex &p = x.m_vtxQueue[i], &o = y.m_vtxQueue[i];
                ok = bits(p.x) == bits(o.x) && bits(p.y) == bits(o.y) && bits64(p.z) == bits64(o.z) && p.r == o.r &&
                     p.g == o.g && p.b == o.b && p.a == o.a && bits(p.q) == bits(o.q) && bits(p.s) == bits(o.s) &&
                     bits(p.t) == bits(o.t) && p.u == o.u && p.v == o.v && p.fog == o.fog;
            }
            return ok;
        };
        static const uint8_t kAdAddr[] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0C, 0x0D,
                                          0x14, 0x18, 0x1A, 0x1B, 0x1C, 0x40, 0x42, 0x47, 0x4C, 0x4E, 0x50, 0x51, 0x52,
                                          0x61, 0x62};
        static const uint8_t kVertexRegs[] = {0x1, 0x2, 0x3, 0x4, 0x5, 0xA, 0xC, 0xD, 0xF};
        uint64_t packets = 0u, tagsPacked = 0u, differ = 0u;
        GifTagContinuation contA{}, contB{};
        for (uint32_t stream = 0; stream < streams; ++stream)
        {
            std::vector<uint8_t> st;
            const uint32_t tags = 1u + pick(12u);
            for (uint32_t t = 0; t < tags; ++t)
            {
                const uint32_t kind = pick(100u);
                const uint32_t flg = kind < 70u ? GIF_FMT_PACKED : kind < 82u ? GIF_FMT_REGLIST : kind < 94u ? GIF_FMT_IMAGE : 3u;
                const uint32_t lsel = pick(10u);
                const uint32_t nloop = lsel == 0u ? 0u : lsel < 8u ? 1u + pick(8u) : 9u + pick(56u);
                const uint32_t nregField = pick(2u) ? 1u + pick(4u) : pick(16u);
                const uint32_t nreg = nregField == 0u ? 16u : nregField;
                const bool eop = pick(4u) == 0u || t + 1u == tags;
                const bool pre = pick(3u) == 0u;
                const uint64_t prim = (next() & 0x7F8ull) | pick(8u);
                uint64_t regsWord = 0u;
                const bool vertexOnly = pick(10u) < 6u;
                for (uint32_t i = 0; i < nreg; ++i)
                {
                    const uint64_t rd = vertexOnly ? kVertexRegs[pick(sizeof(kVertexRegs))] : pick(16u);
                    regsWord |= rd << (4u * i);
                }
                const uint64_t lo = static_cast<uint64_t>(nloop) | (static_cast<uint64_t>(eop) << 15) |
                                    (static_cast<uint64_t>(pre) << 46) | (prim << 47) | (static_cast<uint64_t>(flg) << 58) |
                                    (static_cast<uint64_t>(nregField) << 60);
                auto put64 = [&st](uint64_t v)
                {
                    for (int i = 0; i < 8; ++i)
                        st.push_back(static_cast<uint8_t>(v >> (8 * i)));
                };
                put64(lo);
                put64(regsWord);
                if (flg == GIF_FMT_PACKED)
                {
                    tagsPacked += vertexOnly ? 1u : 0u;
                    for (uint32_t l = 0; l < nloop; ++l)
                        for (uint32_t r = 0; r < nreg; ++r)
                        {
                            const uint32_t rd = static_cast<uint32_t>((regsWord >> (4u * r)) & 0xFu);
                            uint64_t qlo = next(), qhi = next();
                            if (rd == 0xEu)
                                qhi = kAdAddr[pick(sizeof(kAdAddr))];
                            else if (rd == 0x2u && pick(10u) == 0u)
                                qhi &= ~0xFFFFFFFFull;
                            else if (rd == 0x0u)
                                qlo = (qlo & ~7ull) | pick(8u);
                            put64(qlo);
                            put64(qhi);
                        }
                }
                else if (flg == GIF_FMT_REGLIST)
                {
                    const uint32_t words = nloop * nreg;
                    for (uint32_t w = 0; w < words; ++w)
                        put64(next());
                    if (words & 1u)
                        put64(0u);
                }
                else
                {
                    for (uint32_t w = 0; w < nloop * 2u; ++w)
                        put64(next());
                }
            }
            a.reset();
            b.reset();
            contA = contB = GifTagContinuation{};
            std::vector<uint32_t> cuts{0u, static_cast<uint32_t>(st.size())};
            const uint32_t qwords = static_cast<uint32_t>(st.size() / 16u);
            for (uint32_t c = pick(6u); c > 0u; --c)
                cuts.push_back(16u * pick(qwords));
            std::sort(cuts.begin(), cuts.end());
            cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
            for (size_t c = 0; c + 1 < cuts.size(); ++c)
            {
                const uint8_t *pkt = st.data() + cuts[c];
                const uint32_t size = cuts[c + 1] - cuts[c];
                g_gifCont = contA;
                t_gifFastOverride = 0;
                a.processGIFPacket(pkt, size);
                contA = g_gifCont;
                g_gifCont = contB;
                t_gifFastOverride = 7;
                b.processGIFPacket(pkt, size);
                contB = g_gifCont;
                t_gifFastOverride = -1;
                ++packets;
                const bool contSame = contA.active == contB.active && contA.tagLo == contB.tagLo && contA.tagHi == contB.tagHi &&
                                      contA.loopsLeft == contB.loopsLeft && contA.regIndex == contB.regIndex &&
                                      contA.padOdd == contB.padOdd && std::memcmp(&contA.packedQ, &contB.packedQ, 4) == 0;
                if (!same(a, b) || !contSame || backA->hash != backB->hash || backA->calls != backB->calls)
                {
                    if (++differ <= 16u)
                        std::fprintf(stderr, "[gs-gif-fast] fuzz differs: stream %u packet %zu (bytes %u..%u of %zu) state %d cont %d backend %d\n",
                                     stream, c, cuts[c], cuts[c + 1], st.size(), same(a, b) ? 0 : 1, contSame ? 0 : 1,
                                     backA->hash == backB->hash && backA->calls == backB->calls ? 0 : 1);
                    // continue from equal states so one difference does not cascade
                    b.reset();
                    a.reset();
                    contA = contB = GifTagContinuation{};
                    break;
                }
            }
        }
        g_gifCont = GifTagContinuation{};
        const uint64_t verifyTags = g_gifVerifyTags.load(), verifyDiffs = g_gifVerifyDiffs.load();
        std::fprintf(stderr, "[gs-gif-fast] fuzz: %u streams, %llu packets, %llu vertex-only PACKED tags built, %llu fast tags "
                             "verified (%llu differ), %llu packets differ; backend calls %llu\n",
                     streams, static_cast<unsigned long long>(packets), static_cast<unsigned long long>(tagsPacked),
                     static_cast<unsigned long long>(verifyTags), static_cast<unsigned long long>(verifyDiffs),
                     static_cast<unsigned long long>(differ), static_cast<unsigned long long>(backA->calls));
        std::fflush(stderr);
        std::_Exit(differ == 0u && verifyDiffs == 0u && verifyTags != 0u ? 0 : 1);
    }
    m_localMemoryStorage = vram;
    m_localMemorySize = vramSize;
    m_privRegs = privRegs;
    if (privRegs)
        ps2x::gsdisp::refresh(*privRegs);
    if (!m_backend)
        m_backend = GSThreadedBackend::MakeDefault();
    const bool inbandOwner = privRegs && !isolatedOf(this);
    if (inbandOwner)
        s_inbandOwner.store(this, std::memory_order_release);
    if (!dynamic_cast<GSRecordingBackend *>(m_backend.get()))
        m_backend = GSRecordingBackend::WrapFromEnvironment(std::move(m_backend), privRegs);
    m_rawGif = m_backend->WantsRawGif();
    m_backend->Initialize(vram, vramSize);
    if (inbandOwner) // not with a recording wrapper: its stream would lack the in-band writes
        ps2x::gsdisp::g_inbandOk.store((!m_backend->WantsRawGif() || ps2x::gsdisp::rawVsyncDisplay()) &&
                                           !dynamic_cast<GSRecordingBackend *>(m_backend.get()),
                                       std::memory_order_release);
    reset();
}

void GS::reset()
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (!isolatedOf(this))
        ps2x::btnicons::g_vramEpoch.fetch_add(1u, std::memory_order_acq_rel);
    if (IsolatedGs *slot = isolatedOf(this))
        slot->cont = GifTagContinuation{}; // an isolated GS's tag cut belongs to the stream before the reset
    std::memset(m_ctx, 0, sizeof(m_ctx));
    m_prim = {};
    m_primRegister = {};
    m_prmodeRegister = {};
    m_curR = 0x80;
    m_curG = 0x80;
    m_curB = 0x80;
    m_curA = 0x80;
    m_curQ = 1.0f;
    m_curS = 0.0f;
    m_curT = 0.0f;
    m_curU = 0;
    m_curV = 0;
    m_curFog = 0;
    m_fogR = 0;
    m_fogG = 0;
    m_fogB = 0;
    m_prmodecont = true;
    m_pabe = false;
    m_scanmsk = 0u;
    m_dimx = 0u;
    m_dthe = 0u;
    m_colclamp = 0u;
    m_texa = {0u, false, 0u};
    m_texclut = {0u, 0u, 0u};
    m_bitbltbuf = {};
    m_trxpos = {};
    m_trxreg = {};
    m_trxdir = 3;
    m_vtxCount = 0;
    m_vtxIndex = 0;
    m_preferredDisplaySourceFrame = {};
    m_preferredDisplayDestFbp = 0;
    m_hasPreferredDisplaySource = false;
    if (!isolatedOf(this))
        publishViewPreferred(m_preferredDisplaySourceFrame, m_preferredDisplayDestFbp, false);
    if (m_backend)
    {
        m_backend->Flush();
        m_backend->Sync(GSSyncReason::Reset);
        m_backend->Reset();
    }
    {
        std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
        m_hostPresentationFrame.clear();
        m_hostPresentationWidth = 0u;
        m_hostPresentationHeight = 0u;
        m_hostPresentationDisplayFbp = 0u;
        m_hostPresentationSourceFbp = 0u;
        m_hostPresentationUsedPreferred = false;
        m_hasHostPresentationFrame = false;
    }

    m_debugHistoryWrite = 0;
    m_debugHistoryCount = 0;
    m_debugNextSeq = 1;
    m_debugFrameIndex = 0;
    m_debugLastVsyncTick = UINT64_MAX;

    for (int i = 0; i < 2; ++i)
    {
        m_ctx[i].frame.fbw = 10;
        m_ctx[i].scissor = {0, 639, 0, 447};
        m_ctx[i].xyoffset = {0, 0};
    }
    if (!isolatedOf(this))
        for (int i = 0; i < 2; ++i)
            g_captureView.frame[i].store(packFrame(m_ctx[i].frame), std::memory_order_relaxed);
}

GSContext &GS::activeContext()
{
    return m_ctx[m_prim.ctxt ? 1 : 0];
}

void GS::snapshotVRAM()
{
    // Presentation/debug snapshots run outside m_stateMutex so the EE can keep
    // feeding the GS while a backend performs host-side conversion. Keep the
    // selected backend alive and unswappable for the duration of the call.
    std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
    if (!m_backend)
        return;
    std::vector<uint8_t> snapshot;
    m_backend->Sync(GSSyncReason::DebugReadback);
    m_backend->SnapshotVram(snapshot);
    std::lock_guard<std::mutex> lock(m_snapshotMutex);
    m_displaySnapshot.swap(snapshot);
}

const uint8_t *GS::lockDisplaySnapshot(uint32_t &outSize)
{
    m_snapshotMutex.lock();
    if (m_displaySnapshot.empty())
    {
        outSize = 0;
        return nullptr;
    }

    outSize = static_cast<uint32_t>(m_displaySnapshot.size());
    return m_displaySnapshot.data();
}

GSDebugSnapshot GS::getDebugSnapshot() const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);

    GSDebugSnapshot snapshot{};
    snapshot.ctx[0] = m_ctx[0];
    snapshot.ctx[1] = m_ctx[1];
    snapshot.prim = m_prim;
    snapshot.texa = m_texa;
    snapshot.texclut = m_texclut;
    snapshot.scanmsk = m_scanmsk;
    snapshot.dimx = m_dimx;
    snapshot.dthe = m_dthe;
    snapshot.colclamp = m_colclamp;
    snapshot.bitbltbuf = m_bitbltbuf;
    snapshot.trxpos = m_trxpos;
    snapshot.trxreg = m_trxreg;
    const GSTransferSnapshot transfer = m_backend ? m_backend->GetTransferSnapshot() : GSTransferSnapshot{};
    snapshot.trxdir = transfer.direction;
    snapshot.transferX = transfer.x;
    snapshot.transferY = transfer.y;
    snapshot.transferTotalPixels = transfer.totalPixels;
    snapshot.transferCopiedPixels = transfer.copiedPixels;
    snapshot.lastDisplayBaseBytes = m_lastDisplayBaseBytes;
    snapshot.preferredDisplaySourceFrame = m_preferredDisplaySourceFrame;
    snapshot.preferredDisplayDestFbp = m_preferredDisplayDestFbp;
    snapshot.hasPreferredDisplaySource = m_hasPreferredDisplaySource;
    {
        std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
        snapshot.hostPresentationWidth = m_hostPresentationWidth;
        snapshot.hostPresentationHeight = m_hostPresentationHeight;
        snapshot.hostPresentationDisplayFbp = m_hostPresentationDisplayFbp;
        snapshot.hostPresentationSourceFbp = m_hostPresentationSourceFbp;
        snapshot.hostPresentationUsedPreferred = m_hostPresentationUsedPreferred;
        snapshot.hasHostPresentationFrame = m_hasHostPresentationFrame;
    }
    snapshot.localToHostPendingBytes = transfer.localToHostPendingBytes;
    return snapshot;
}

std::vector<GSDebugHistoryEntry> GS::getDebugHistory() const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);

    std::vector<GSDebugHistoryEntry> out;
    out.reserve(m_debugHistoryCount);
    const size_t first = (m_debugHistoryWrite + kDebugHistoryCapacity - m_debugHistoryCount) % kDebugHistoryCapacity;
    for (size_t i = 0; i < m_debugHistoryCount; ++i)
    {
        out.push_back(m_debugHistory[(first + i) % kDebugHistoryCapacity]);
    }
    return out;
}

void GS::clearDebugHistory()
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    m_debugHistoryWrite = 0;
    m_debugHistoryCount = 0;
    m_debugNextSeq = 1;
    m_debugFrameIndex = 0;
    m_debugLastVsyncTick = UINT64_MAX;
}

bool GS::isDebugHistoryPaused() const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    return m_debugHistoryPaused;
}

void GS::setDebugHistoryPaused(bool paused)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    m_debugHistoryPaused = paused;
}

GSDebugHistoryEntry GS::makeDebugEventUnlocked(GSDebugEventKind kind) const
{
    GSDebugHistoryEntry entry{};
    entry.kind = kind;
    entry.prim = m_prim;
    const uint32_t ci = m_prim.ctxt ? 1u : 0u;
    entry.frame = m_ctx[ci].frame;
    entry.zbuf = m_ctx[ci].zbuf;
    entry.tex0 = m_ctx[ci].tex0;
    entry.scissor = m_ctx[ci].scissor;
    entry.test = m_ctx[ci].test;
    entry.alpha = m_ctx[ci].alpha;
    entry.bitbltbuf = m_bitbltbuf;
    entry.trxpos = m_trxpos;
    entry.trxreg = m_trxreg;
    const GSTransferSnapshot transfer = m_backend ? m_backend->GetTransferSnapshot() : GSTransferSnapshot{};
    entry.trxdir = transfer.direction;
    entry.transferPixels = transfer.totalPixels;
    return entry;
}

void GS::recordDebugEventUnlocked(GSDebugHistoryEntry entry)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    const uint64_t tick = m_privRegs ? m_privRegs->vsyncTick.load(std::memory_order_acquire) : 0u;
    if (m_debugLastVsyncTick == UINT64_MAX)
    {
        m_debugLastVsyncTick = tick;
    }
    else if (tick != m_debugLastVsyncTick)
    {
        ++m_debugFrameIndex;
        m_debugLastVsyncTick = tick;
    }

    entry.seq = m_debugNextSeq++;
    entry.vsyncTick = tick;
    entry.frameIndex = m_debugFrameIndex;

    m_debugHistory[m_debugHistoryWrite] = entry;
    m_debugHistoryWrite = (m_debugHistoryWrite + 1u) % kDebugHistoryCapacity;
    if (m_debugHistoryCount < kDebugHistoryCapacity)
    {
        ++m_debugHistoryCount;
    }
}

void GS::recordGifTagDebugEventUnlocked(uint32_t sizeBytes, uint32_t nloop, uint8_t flg, uint32_t nreg)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::GifTag);
    entry.gifSizeBytes = sizeBytes;
    entry.gifNloop = nloop;
    entry.gifFlg = flg;
    entry.gifNreg = static_cast<uint8_t>(std::min<uint32_t>(nreg, 16u));
    recordDebugEventUnlocked(entry);
}

void GS::recordRegisterDebugEventUnlocked(uint8_t regAddr, uint64_t value)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    switch (regAddr)
    {
    case GS_REG_PRIM:
    case GS_REG_TEX0_1:
    case GS_REG_TEX0_2:
    case GS_REG_TEX2_1:
    case GS_REG_TEX2_2:
    case GS_REG_TEXA:
    case GS_REG_TEXCLUT:
    case GS_REG_FRAME_1:
    case GS_REG_FRAME_2:
    case GS_REG_ZBUF_1:
    case GS_REG_ZBUF_2:
    case GS_REG_ALPHA_1:
    case GS_REG_ALPHA_2:
    case GS_REG_TEST_1:
    case GS_REG_TEST_2:
    case GS_REG_SCISSOR_1:
    case GS_REG_SCISSOR_2:
    case GS_REG_XYOFFSET_1:
    case GS_REG_XYOFFSET_2:
    case GS_REG_BITBLTBUF:
    case GS_REG_TRXPOS:
    case GS_REG_TRXREG:
    case GS_REG_TRXDIR:
        break;
    default:
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::Register);
    entry.reg = regAddr;
    entry.regValue = value;
    recordDebugEventUnlocked(entry);
}

void GS::recordDrawDebugEventUnlocked(int vertexCount)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    if (vertexCount <= 0)
    {
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::Draw);
    entry.vertexCount = static_cast<uint32_t>(vertexCount);

    const int count = std::min(vertexCount, kMaxVerts);
    entry.xMin = entry.xMax = m_vtxQueue[0].x;
    entry.yMin = entry.yMax = m_vtxQueue[0].y;
    entry.zMin = entry.zMax = m_vtxQueue[0].z;
    entry.aMin = entry.aMax = m_vtxQueue[0].a;

    for (int i = 1; i < count; ++i)
    {
        const GSVertex &v = m_vtxQueue[i];
        entry.xMin = std::min(entry.xMin, v.x);
        entry.xMax = std::max(entry.xMax, v.x);
        entry.yMin = std::min(entry.yMin, v.y);
        entry.yMax = std::max(entry.yMax, v.y);
        entry.zMin = std::min(entry.zMin, v.z);
        entry.zMax = std::max(entry.zMax, v.z);
        entry.aMin = std::min(entry.aMin, v.a);
        entry.aMax = std::max(entry.aMax, v.a);
    }

    recordDebugEventUnlocked(entry);
}

void GS::recordTransferDebugEventUnlocked()
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::Transfer);
    entry.transferPixels = m_backend ? m_backend->GetTransferSnapshot().totalPixels : 0u;
    recordDebugEventUnlocked(entry);
}

void GS::recordPresentDebugEventUnlocked(uint32_t displayFbp, uint32_t sourceFbp, uint32_t width, uint32_t height, bool usedPreferred)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::Present);
    entry.displayFbp = displayFbp;
    entry.sourceFbp = sourceFbp;
    entry.width = width;
    entry.height = height;
    entry.usedPreferred = usedPreferred;
    recordDebugEventUnlocked(entry);
}

bool GS::getPreferredDisplaySource(GSFrameReg &outSource, uint32_t &outDestFbp) const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (!m_hasPreferredDisplaySource)
    {
        outSource = {};
        outDestFbp = 0u;
        return false;
    }

    outSource = m_preferredDisplaySourceFrame;
    outDestFbp = m_preferredDisplayDestFbp;
    return true;
}

void GS::unlockDisplaySnapshot()
{
    m_snapshotMutex.unlock();
}

uint32_t GS::getLastDisplayBaseBytes() const
{
    return m_lastDisplayBaseBytes;
}

void GS::refreshDisplaySnapshot()
{
    snapshotVRAM();
}


namespace
{
    // skyband-1220: the display registers as they were at the last vblank (GS::vblank, after the refresh). PS2 and PCSX2's
    // GS take them at the vsync; on the world map the game writes DISPFB first and then draws that buffer (sky, glow, 2D),
    // so a present between vblanks (the main loop's latch) that read them now showed a buffer still being drawn: a pale
    // band or a dark picture without the glow and the 2D. One set under a lock, so a present never mixes two fields.
    // Before the first vblank: the registers now (after a state load the copy itself is the old one until GS::vblank).
    // Off by default since 2026-12-21 (=1 turns it on): elsewhere the game flips in its vblank handler, right after this set
    // is taken, and draws the next frame into the buffer the set names. The main loop's presents (native renderer at 60, the
    // GS thread a present behind) then showed that half-drawn buffer: the whole screen flickered, worst in battles.
    bool presentVblankDisplay()
    {
        static const bool on = []
        {
            const char *setting = std::getenv("PS2X_PRESENT_VBLANK_DISPFB");
            return setting && *setting == '1';
        }();
        return on;
    }
    std::mutex s_vblankDisplayMutex;
    uint64_t s_vblankDisplay[ps2x::gsdisp::kCount] = {};
    bool s_haveVblankDisplay = false;

    void latchVblankDisplay()
    {
        if (!presentVblankDisplay())
            return;
        std::lock_guard<std::mutex> lock(s_vblankDisplayMutex);
        for (unsigned index = 0; index < ps2x::gsdisp::kCount; ++index)
            s_vblankDisplay[index] = ps2x::gsdisp::load(index);
        s_haveVblankDisplay = true;
    }

    // The set a present shows: the last vblank's, or the copy now.
    void presentDisplay(uint64_t (&out)[ps2x::gsdisp::kCount])
    {
        if (presentVblankDisplay())
        {
            std::lock_guard<std::mutex> lock(s_vblankDisplayMutex);
            if (s_haveVblankDisplay)
            {
                std::memcpy(out, s_vblankDisplay, sizeof(out));
                return;
            }
        }
        for (unsigned index = 0; index < ps2x::gsdisp::kCount; ++index)
            out[index] = ps2x::gsdisp::load(index);
    }
}

GSPresentationRequest GS::buildPresentationRequestUnlocked() const
{
    GSPresentationRequest request{};
    if (!m_privRegs)
        return request;
    uint64_t display[ps2x::gsdisp::kCount];
    presentDisplay(display); // the registers now (skyband-1220: the last vblank's set)
    request.pmode = display[ps2x::gsdisp::kPmode];
    request.smode2 = display[ps2x::gsdisp::kSmode2];
    request.dispfb1 = ps2x::fliphold::mark(display[ps2x::gsdisp::kDispfb1]); // cutgone-1220
    request.display1 = display[ps2x::gsdisp::kDisplay1];
    request.dispfb2 = display[ps2x::gsdisp::kDispfb2];
    request.display2 = display[ps2x::gsdisp::kDisplay2];
    request.bgcolor = display[ps2x::gsdisp::kBgcolor];
    request.vsyncTick = m_privRegs->vsyncTick.load(std::memory_order_acquire);
    request.contextFrames[0] = m_ctx[0].frame;
    request.contextFrames[1] = m_ctx[1].frame;
    request.preferredSource = m_preferredDisplaySourceFrame;
    request.preferredDestFbp = m_preferredDisplayDestFbp;
    request.hasPreferredSource = m_hasPreferredDisplaySource;
    if (!isolatedOf(this)) // every present (and capture) refreshes the shadow: also after a state load
    {
        g_captureView.frame[0].store(packFrame(m_ctx[0].frame), std::memory_order_relaxed);
        g_captureView.frame[1].store(packFrame(m_ctx[1].frame), std::memory_order_relaxed);
        publishViewPreferred(m_preferredDisplaySourceFrame, m_preferredDisplayDestFbp, m_hasPreferredDisplaySource);
    }
    return request;
}

bool GS::backendCanPresent()
{
    std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
    return m_backend && m_backend->CanPresent();
}

bool GS::attachPresentWindow(const HostNativeWindow &window)
{
    std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
    return m_backend && m_backend->AttachPresentWindow(window);
}

void GS::detachPresentWindow()
{
    std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
    if (m_backend && m_backend->PresentsItself())
        m_backend->DetachPresentWindow();
}

bool GS::backendPresentsItself()
{
    std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
    return m_backend && m_backend->PresentsItself();
}

// PS2X_NATIVE_PRESENT_AT_VSYNC (n4c-2), with the claims further down: the main loop takes the field of that tick when
// the back end declined the present vblank() queued for it; the main loop's claim is stale once the EE has claimed a
// newer field (then the EE presented it, and the main loop's present would show that field a second time).
static bool takeDeclinedVsyncPresent(uint64_t vsyncTick);
static bool selfPresentClaimStale();
// The request is of a newer field than the claim (the EE ended one while the latch waited, its vblank() has not claimed it
// yet): the claim moves to that field, so vblank() does not present it a second time; false: vblank() was first.
static bool selfPresentClaimMoves(uint64_t vsyncTick);

void GS::latchHostPresentationFrame()
{
    // A back end that presents itself (n3 S4) queues the present behind the draws and returns. The wait for its
    // previous present comes first; then the display registers are read and the present is queued under the state
    // lock, so no draw gets between the two: the present shows the buffer DISPFB named at its place in the queue.
    // (Read before the wait, the request was up to a present old: the game had flipped and was drawing into the
    // buffer it named, and every such present showed a half-drawn frame. s4c-flicker.)
    bool self = false;
    {
        std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
        if (m_backend && m_backend->PresentsItself())
        {
            // A raw GIF back end that presents itself (the native renderer's frame-rate wrapper, h1) presents at
            // its VSync (vblank() below), every field: nothing to do here. (The back end's property, not the stream
            // mode m_rawGif: a wrapper that asked for cooked batches (ps2xGsRequestCooked) still presents itself.)
            if (m_backend->WantsRawGif())
                return;
            // PS2X_NATIVE_PRESENT_AT_VSYNC: this field's present is queued already (vblank() claimed it), or this
            // claim makes it the main loop's (vblank() found the slot busy). =wait: vblank() presents every field.
            // n4c-2: the field vblank() claimed is the main loop's too when the back end declined that present (no GPU
            // frame at the field's end) before this latch.
            if (presentAtVsync() && (presentAtVsyncWait() ||
                                     (!claimSelfPresent() &&
                                      !(m_privRegs && takeDeclinedVsyncPresent(m_privRegs->vsyncTick.load(std::memory_order_acquire))))))
                return;
            m_backend->WaitPresentSlot();
            self = true;
        }
    }
    if (self)
    {
        std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
        std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
        if (m_backend && m_privRegs && m_backend->PresentsItself())
        {
            // n4c-2: vblank() claimed and presented a newer field while this latch waited for the present slot.
            if (presentAtVsync() && selfPresentClaimStale())
                return;
            m_backend->Flush();
            const GSPresentationRequest request = buildPresentationRequestUnlocked();
            if (presentAtVsync() && !selfPresentClaimMoves(request.vsyncTick))
                return;
            m_backend->Present(request);
            std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
            m_hostPresentationFrame.clear();
            m_hasHostPresentationFrame = false;
            m_hostPresentationWidth = m_hostPresentationHeight = 0u;
            return;
        }
    }
    GSPresentationRequest request{};
    {
        std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
        if (!m_backend || !m_privRegs)
        {
            std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
            m_hostPresentationFrame.clear();
            m_hasHostPresentationFrame = false;
            m_hostPresentationWidth = m_hostPresentationHeight = 0u;
            return;
        }
        request = buildPresentationRequestUnlocked();
    }

    PresentationFrame frame{};
    {
        std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
        if (m_backend)
        {
            m_backend->Flush();
            m_backend->Sync(GSSyncReason::Presentation);
            frame = m_backend->Present(request);
        }
    }

    const bool hasFrame = static_cast<bool>(frame);
    const uint32_t displayFbp = frame.displayFbp;
    const uint32_t sourceFbp = frame.sourceFbp;
    const uint32_t width = frame.width;
    const uint32_t height = frame.height;
    const bool usedPreferred = frame.usedPreferred;
    {
        std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
        m_hostPresentationFrame = std::move(frame.pixels);
        m_hostPresentationWidth = width;
        m_hostPresentationHeight = height;
        m_hostPresentationDisplayFbp = displayFbp;
        m_hostPresentationSourceFbp = sourceFbp;
        m_hostPresentationUsedPreferred = usedPreferred;
        m_hasHostPresentationFrame = hasFrame;
    }

    if (hasFrame)
    {
        std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
        recordPresentDebugEventUnlocked(displayFbp, sourceFbp, width, height, usedPreferred);
    }
}

bool GS::requestDisplayCapture(std::function<void(DisplayCapture &&)> done)
{
    GSPresentationRequest request{};
    {
        // Never waits (sf2b/sf2c): when a GIF packet holds the state lock (waiting for room in the GS queue), the request is built
        // from the privileged registers (the EE thread, this one, writes them) and the shadow of the context frames.
        std::unique_lock<std::recursive_mutex> lock(m_stateMutex, std::try_to_lock);
        if (lock.owns_lock())
        {
            if (!m_backend || !m_privRegs)
                return false;
            request = buildPresentationRequestUnlocked();
        }
        else
        {
            if (!m_privRegs)
                return false;
            uint64_t display[ps2x::gsdisp::kCount];
            presentDisplay(display); // the registers now (skyband-1220: the last vblank's set)
            request.pmode = display[ps2x::gsdisp::kPmode];
            request.smode2 = display[ps2x::gsdisp::kSmode2];
            request.dispfb1 = ps2x::fliphold::mark(display[ps2x::gsdisp::kDispfb1]); // cutgone-1220
            request.display1 = display[ps2x::gsdisp::kDisplay1];
            request.dispfb2 = display[ps2x::gsdisp::kDispfb2];
            request.display2 = display[ps2x::gsdisp::kDisplay2];
            request.bgcolor = display[ps2x::gsdisp::kBgcolor];
            request.vsyncTick = m_privRegs->vsyncTick.load(std::memory_order_acquire);
            request.contextFrames[0] = unpackFrame(g_captureView.frame[0].load(std::memory_order_relaxed));
            request.contextFrames[1] = unpackFrame(g_captureView.frame[1].load(std::memory_order_relaxed));
            const uint64_t meta = g_captureView.preferredMeta.load(std::memory_order_relaxed);
            request.preferredSource = unpackFrame(g_captureView.preferredFrame.load(std::memory_order_relaxed));
            request.preferredDestFbp = static_cast<uint32_t>(meta & 0xFFFFFFFFu);
            request.hasPreferredSource = (meta >> 32) != 0u;
        }
    }
    const auto queued = std::chrono::steady_clock::now();
    return GSThreadedBackend::EnqueueInOrderOnActive([request, queued, done = std::move(done)](GSRasterBackend &inner)
                             {
        const auto begin = std::chrono::steady_clock::now();
        DisplayCapture capture;
        capture.request = request;
        inner.Flush();
        inner.Sync(GSSyncReason::Presentation);
        inner.SnapshotVram(capture.vram);
        const auto end = std::chrono::steady_clock::now();
        capture.queueMs = std::chrono::duration<double, std::milli>(begin - queued).count();
        capture.workMs = std::chrono::duration<double, std::milli>(end - begin).count();
        if (!capture.vram.empty())
            done(std::move(capture)); });
}

bool GS::snapshotDisplay(DisplayCapture &out)
{
    out.vram.clear();
    {
        std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
        if (!m_backend || !m_privRegs)
            return false;
        out.request = buildPresentationRequestUnlocked();
    }
    {
        std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
        if (!m_backend)
            return false;
        m_backend->Flush();
        m_backend->Sync(GSSyncReason::Presentation);
        m_backend->SnapshotVram(out.vram);
    }
    return !out.vram.empty();
}

bool GS::decodeDisplay(const DisplayCapture &in, std::vector<uint8_t> &outPixels, uint32_t &outWidth, uint32_t &outHeight)
{
    outPixels.clear();
    outWidth = outHeight = 0u;
    if (in.vram.empty())
        return false;
    thread_local GSCpuBackend decoder; // its Present decodes PMODE / DISPFB / DISPLAY from a VRAM copy (gs_cpu_backend.cpp)
    decoder.Initialize(const_cast<uint8_t *>(in.vram.data()), static_cast<uint32_t>(in.vram.size()));
    PresentationFrame frame = decoder.Present(in.request);
    if (!frame)
        return false;
    outPixels = std::move(frame.pixels);
    outWidth = frame.width;
    outHeight = frame.height;
    return true;
}

bool GS::captureDisplayRgba(std::vector<uint8_t> &outPixels, uint32_t &outWidth, uint32_t &outHeight)
{
    thread_local DisplayCapture capture;
    outPixels.clear();
    outWidth = outHeight = 0u;
    return snapshotDisplay(capture) && decodeDisplay(capture, outPixels, outWidth, outHeight);
}

bool GS::copyLatchedHostPresentationFrame(std::vector<uint8_t> &outPixels,
                                          uint32_t &outWidth,
                                          uint32_t &outHeight,
                                          uint32_t *outDisplayFbp,
                                          uint32_t *outSourceFbp,
                                          bool *outUsedPreferred) const
{
    std::lock_guard<std::mutex> lock(m_presentationMutex);
    if (!m_hasHostPresentationFrame || m_hostPresentationFrame.empty())
    {
        outPixels.clear();
        outWidth = 0u;
        outHeight = 0u;
        if (outDisplayFbp)
            *outDisplayFbp = 0u;
        if (outSourceFbp)
            *outSourceFbp = 0u;
        if (outUsedPreferred)
            *outUsedPreferred = false;
        return false;
    }

    outWidth = m_hostPresentationWidth;
    outHeight = m_hostPresentationHeight;
    if (outDisplayFbp)
        *outDisplayFbp = m_hostPresentationDisplayFbp;
    if (outSourceFbp)
        *outSourceFbp = m_hostPresentationSourceFbp;
    if (outUsedPreferred)
        *outUsedPreferred = m_hostPresentationUsedPreferred;

    const size_t packedBytes = static_cast<size_t>(outWidth) * static_cast<size_t>(outHeight) * 4u;
    if (packedBytes > m_hostPresentationFrame.size())
    {
        outPixels.clear();
        outWidth = 0u;
        outHeight = 0u;
        if (outDisplayFbp)
            *outDisplayFbp = 0u;
        if (outSourceFbp)
            *outSourceFbp = 0u;
        if (outUsedPreferred)
            *outUsedPreferred = false;
        return false;
    }
    outPixels.assign(m_hostPresentationFrame.begin(), m_hostPresentationFrame.begin() + static_cast<std::ptrdiff_t>(packedBytes));
    return true;
}

// PS2X_FRAME_RATE_COOKED60 (native frame-rate wrapper, plan A): while the wrapper holds D2's 60 path it asks the outer front
// end for cooked batches (the normal native path: parse on the GIF thread, batches to the GS thread) instead of the raw GIF
// stream it would parse a second time on the GS thread. 0 = no preference (the stream mode stays as the back end set it),
// 1 = cooked, 2 = raw. The front end switches at a packet start (not inside a GIF tag, a transfer continuation or a SIGNAL
// stall replay) and tells the wrapper in order through 16-byte marker packets (a GIF tag with NLOOP 0, a magic in its
// reserved bits and the kind in the top byte of the REGS word; no GIF parser takes one for data): kGsCookOn (batches from
// here on), kGsCookOff (the raw stream from here on; the register replay follows as raw bytes) and kGsCookBytes (the GIF
// bytes of the field that ended, so the wrapper's per-field cost estimates keep their unit). kGsCookTick (the field's
// vsync tick, before its VSync) goes only to a wrapper that asked for it (ps2xGsRequestVsyncTicks, screenshots above 60).
namespace
{
    std::atomic<uint8_t> g_gsCookedRequest{0u};
    std::atomic<bool> g_gsTickRequest{false};
    // The byte count is a relaxed atomic read from the EE thread without a lock (linux-port nft-tsan note c): the wrapper
    // must take a kGsCookBytes marker between two stream items, never inside one, and treat it as an estimate.
    std::atomic<uint64_t> g_gsCookedBytes{0u};
    constexpr uint32_t kGsCookMagic = 0x1C0FFEE5u & 0x3FFFFFFFu;
    constexpr uint8_t kGsCookOn = 1u, kGsCookOff = 2u, kGsCookBytes = 3u, kGsCookTick = 4u;

    void gsCookMarker(GSRasterBackend &backend, uint8_t kind, uint64_t payload)
    {
        alignas(16) uint64_t q[2] = {(uint64_t{1} << 15) | (uint64_t{kGsCookMagic} << 16),
                                      (uint64_t{kind} << 56) | (payload & 0x00FFFFFFFFFFFFFFull)};
        backend.RawGif(reinterpret_cast<const uint8_t *>(q), 16u);
    }
}

// btn-icons-1123 (runtime/ps2_button_icons.h): the main GS swaps the game's PS button icon uploads for the wanted set's
// art. Runs under the main GS's m_stateMutex on the thread that feeds it GIF packets; the input side only writes atomics.
namespace
{
    namespace bi = ps2x::btnicons;

    struct IconSlot
    {
        bool placed = false; // its last upload is, as far as the transfers show, still in GS memory
        uint32_t epoch = 0u;
        uint64_t bitbltbuf = 0u, trxpos = 0u, trxreg = 0u;
        uint32_t lo = 0u, hi = 0u; // GS memory bytes that upload may cover
        uint8_t shownSet = bi::PlayStation;
        std::vector<uint8_t> original; // the game's bytes, to switch back to PS
        std::array<std::vector<uint8_t>, bi::SetCount> art;
        uint32_t artLabel = 0u; // the key label art[Keyboard] was drawn with
        uint32_t shownLabel = 0u; // artLabel at the last upload
    };

    struct IconClut // the CLUT of Table::clut, as IconSlot
    {
        bool placed = false;
        uint32_t epoch = 0u;
        uint64_t bitbltbuf = 0u, trxpos = 0u, trxreg = 0u;
        uint32_t lo = 0u, hi = 0u;
        bool shownXbox = false;
        std::vector<uint8_t> original, xbox;
    };

    struct IconHook
    {
        bool armed = false; // an icon-sized PSMCT16 upload (or, with armedClut, the CLUT's) has just started
        bool armedClut = false;
        uint32_t expected = 0u;
        uint64_t bitbltbuf = 0u, trxpos = 0u, trxreg = 0u;
        uint32_t lo = 0u, hi = 0u;
        bool reuploading = false;
        uint8_t shown = bi::PlayStation; // the set the last switch went to
        uint32_t labelEpoch = 0u;        // bi::g_labelEpoch at that switch
        std::array<IconSlot, bi::ButtonCount> slots;
        IconClut clut;
        struct Patch
        {
            const uint8_t *at;
            const uint8_t *with;
            uint32_t size;
        };
        std::vector<Patch> patches; // raw GIF stream: bytes to swap in the packet copy the back end gets
        uint64_t transfers = 0u, hashed = 0u, swapped = 0u, reuploads = 0u, hashNs = 0u, clutSeen = 0u, clutSwapped = 0u, clutReuploads = 0u;
        std::chrono::steady_clock::time_point statsAt{};
    };
    IconHook g_iconHook;

    bool iconsOn()
    {
        return bi::mode() != bi::Off && bi::g_table.load(std::memory_order_acquire) != nullptr;
    }

    bool iconStats()
    {
        static const bool on = [] { const char *v = std::getenv("PS2X_BUTTON_ICONS_STATS"); return v && *v == '1'; }();
        return on;
    }

    // Conservative GS memory range of a transfer: whole 8 KiB page rows from the first row's page to the last row's.
    void iconTransferRange(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t dsay, uint32_t rrh, uint32_t &lo, uint32_t &hi)
    {
        uint32_t pageH = 32u; // PSMCT32/24, PSMZ32/24, PSMT8H/T4HL/T4HH
        if (dpsm == 0x02u || dpsm == 0x0Au || dpsm == 0x32u || dpsm == 0x3Au || dpsm == 0x13u)
            pageH = 64u; // CT16, CT16S, Z16, Z16S, T8
        else if (dpsm == 0x14u)
            pageH = 128u; // T4
        const uint32_t perRow = std::max(dbw, 1u) * 8192u;
        lo = (dbp & ~31u) * 256u + (dsay / pageH) * perRow;
        hi = (dbp & ~31u) * 256u + ((dsay + rrh + pageH - 1u) / pageH) * perRow + 8192u;
    }

    // The blocks (256 bytes each) a transfer writes, from the first to the last. The page rows above are far too wide for
    // the icons: the game puts each icon's own CLUT into the same page right behind it. False: use the page rows.
    bool iconExactRange(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t dsax, uint32_t dsay, uint32_t rrw, uint32_t rrh, uint32_t &lo, uint32_t &hi)
    {
        uint32_t bw = 8u, bh = 8u;
        if (dpsm == 0x02u)
            bw = 16u;
        else if (dpsm == 0x13u)
            bw = bh = 16u;
        else if (dpsm == 0x14u)
            bw = 32u, bh = 16u;
        else if (dpsm > 0x01u)
            return false;
        if (rrw == 0u || rrh == 0u || dsax + rrw > 2048u || dsay + rrh > 2048u)
            return false;
        const uint32_t x1 = (dsax + rrw - 1u) / bw, y1 = (dsay + rrh - 1u) / bh;
        uint32_t first = ~0u, last = 0u;
        for (uint32_t y = dsay / bh; y <= y1; ++y)
            for (uint32_t x = dsax / bw; x <= x1; ++x)
            {
                const uint32_t px = x * bw, py = y * bh;
                const uint32_t at = dpsm == 0x02u   ? GSPSMCT16::addrPSMCT16(dbp, dbw, px, py)
                                    : dpsm == 0x13u ? GSPSMT8::addrPSMT8(dbp, dbw, px, py)
                                    : dpsm == 0x14u ? GSPSMT4::addrPSMT4(dbp, dbw, px, py) / 2u
                                                    : GSPSMCT32::addrPSMCT32(dbp, dbw, px, py);
                first = std::min(first, at / 256u);
                last = std::max(last, at / 256u);
            }
        if (last >= 0x4000u) // wraps around the end of GS memory
            return false;
        lo = first * 256u;
        hi = (last + 1u) * 256u;
        return true;
    }

    // TRXDIR 0 / 2 (host or local -> local): icons it may overwrite are forgotten; an icon-sized upload arms the hash.
    void iconTransferStart(uint32_t dir, uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg)
    {
        IconHook &h = g_iconHook;
        h.armed = h.armedClut = false;
        if (dir != 0u && dir != 2u)
            return;
        const uint32_t dbp = static_cast<uint32_t>((bitbltbuf >> 32) & 0x3FFFu), dbw = static_cast<uint32_t>((bitbltbuf >> 48) & 0x3Fu);
        const uint32_t dpsm = static_cast<uint32_t>((bitbltbuf >> 56) & 0x3Fu), dsay = static_cast<uint32_t>((trxpos >> 48) & 0x7FFu);
        const uint32_t rrw = static_cast<uint32_t>(trxreg & 0xFFFu), rrh = static_cast<uint32_t>((trxreg >> 32) & 0xFFFu);
        const uint32_t dsax = static_cast<uint32_t>((trxpos >> 32) & 0x7FFu);
        const bool iconSized = dpsm == 0x02u && dbw == 1u && rrw == 32u && (rrh == 16u || rrh == 32u);
        const bool clutSized = dpsm == 0x00u && dbw == 1u && rrw == 16u && rrh == 2u && dsax == 0u && dsay == 0u;
        uint32_t lo = 0u, hi = 0u;
        iconTransferRange(dbp, dbw, dpsm, dsay, rrh, lo, hi);
        bool mayOverlap = iconSized || clutSized || (h.clut.placed && lo < h.clut.hi && h.clut.lo < hi);
        for (const IconSlot &slot : h.slots)
            mayOverlap = mayOverlap || (slot.placed && lo < slot.hi && slot.lo < hi);
        if (mayOverlap)
        {
            iconExactRange(dbp, dbw, dpsm, dsax, dsay, rrw, rrh, lo, hi);
            for (IconSlot &slot : h.slots)
                if (slot.placed && lo < slot.hi && slot.lo < hi)
                    slot.placed = false;
            if (h.clut.placed && lo < h.clut.hi && h.clut.lo < hi)
                h.clut.placed = false;
        }
        if (dir != 0u)
            return;
        ++h.transfers;
        if (clutSized)
        {
            const bi::Table *table = bi::g_table.load(std::memory_order_acquire);
            const IconSlot *slot = table && table->clut ? &h.slots[table->clut->button] : nullptr;
            h.armedClut = slot && slot->placed && slot->epoch == bi::g_vramEpoch.load(std::memory_order_acquire) &&
                          dbp == ((slot->bitbltbuf >> 32) & 0x3FFFu) + bi::kClutBlocks;
        }
        if (iconSized || h.armedClut)
        {
            h.armed = true;
            h.expected = h.armedClut ? bi::kClutBytes : rrw * rrh * 2u;
            h.bitbltbuf = bitbltbuf;
            h.trxpos = trxpos;
            h.trxreg = trxreg;
            h.lo = lo;
            h.hi = hi;
        }
    }

    // Our bytes of an icon in a set, built on first use; nullptr: the game's own (PS, or no key bound).
    const std::vector<uint8_t> *iconArt(IconSlot &slot, const bi::Icon &icon, bi::Set set)
    {
        const bi::Table *table = bi::g_table.load(std::memory_order_acquire);
        if (set == bi::PlayStation || !table)
            return nullptr;
        char buf[4];
        std::string_view label;
        if (set == bi::Keyboard)
        {
            if (!bi::g_labelsReady.load(std::memory_order_acquire))
                return nullptr;
            const uint32_t packed = bi::g_keyLabels[icon.button].load(std::memory_order_relaxed);
            if (packed == 0u)
                return nullptr;
            if (packed != slot.artLabel)
                slot.art[bi::Keyboard].clear();
            slot.artLabel = packed;
            label = bi::label(packed, buf);
        }
        std::vector<uint8_t> &art = slot.art[set];
        if (art.empty())
            art = bi::uploadBytes(bi::indexMap(*table, icon, set, label), icon.width, icon.height);
        return &art;
    }

    // The CLUT's bytes: one entry changed in the Xbox set, else the game's.
    const uint8_t *iconSwapClut(const uint8_t *data, uint32_t size, bool rawGif)
    {
        IconHook &h = g_iconHook;
        const bi::Table *table = bi::g_table.load(std::memory_order_acquire);
        if (!table || !table->clut || !bi::clutMatches(*table->clut, data, size))
            return data;
        ++h.clutSeen;
        IconClut &c = h.clut;
        c.placed = true;
        c.epoch = bi::g_vramEpoch.load(std::memory_order_acquire);
        c.bitbltbuf = h.bitbltbuf;
        c.trxpos = h.trxpos;
        c.trxreg = h.trxreg;
        c.lo = h.lo;
        c.hi = h.hi;
        if (c.original.empty() || std::memcmp(c.original.data(), data, size) != 0)
        {
            c.original.assign(data, data + size);
            const std::vector<uint8_t> xbox = bi::clutBytes(*table->clut, data);
            c.xbox.assign(xbox.begin(), xbox.end()); // same buffer: a pending patch may point at it
        }
        c.shownXbox = bi::wantedSet() == bi::Xbox;
        if (!c.shownXbox)
            return data;
        ++h.clutSwapped;
        if (rawGif)
        {
            h.patches.push_back({data, c.xbox.data(), size});
            return data;
        }
        return c.xbox.data();
    }

    // The upload's bytes: ours when the hash names an icon and the wanted set is not PS (raw GIF: noted as a patch).
    const uint8_t *iconSwap(const uint8_t *data, uint32_t size, bool rawGif)
    {
        IconHook &h = g_iconHook;
        h.armed = false;
        if (size != h.expected)
            return data;
        if (h.armedClut)
            return iconSwapClut(data, size, rawGif);
        const auto t0 = std::chrono::steady_clock::now();
        const uint64_t hash = bi::hash(data, size);
        ++h.hashed;
        const bi::Table *table = bi::g_table.load(std::memory_order_acquire);
        const bi::Icon *icon = nullptr;
        for (uint32_t i = 0; table && i < table->count; ++i)
            if (table->icons[i].hash == hash && static_cast<uint32_t>(table->icons[i].width) * table->icons[i].height == size * 2u)
                icon = &table->icons[i];
        h.hashNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        if (iconStats() && std::chrono::steady_clock::now() - h.statsAt > std::chrono::seconds(10))
        {
            h.statsAt = std::chrono::steady_clock::now();
            std::fprintf(stderr, "[btn-icons] uploads %llu, hashed %llu (%.0f ns each), swapped %llu, re-uploads %llu, clut seen %llu swapped %llu re-uploads %llu\n",
                         static_cast<unsigned long long>(h.transfers), static_cast<unsigned long long>(h.hashed),
                         h.hashed ? static_cast<double>(h.hashNs) / static_cast<double>(h.hashed) : 0.0,
                         static_cast<unsigned long long>(h.swapped), static_cast<unsigned long long>(h.reuploads),
                         static_cast<unsigned long long>(h.clutSeen), static_cast<unsigned long long>(h.clutSwapped),
                         static_cast<unsigned long long>(h.clutReuploads));
        }
        if (!icon)
            return data;
        IconSlot &slot = h.slots[icon->button];
        slot.placed = true;
        slot.epoch = bi::g_vramEpoch.load(std::memory_order_acquire);
        slot.bitbltbuf = h.bitbltbuf;
        slot.trxpos = h.trxpos;
        slot.trxreg = h.trxreg;
        slot.lo = h.lo;
        slot.hi = h.hi;
        if (slot.original.empty())
            slot.original.assign(data, data + size);
        const bi::Set set = bi::wantedSet();
        const std::vector<uint8_t> *art = iconArt(slot, *icon, set);
        slot.shownSet = art ? set : bi::PlayStation;
        slot.shownLabel = slot.artLabel;
        if (!art)
            return data;
        ++h.swapped;
        if (rawGif)
        {
            h.patches.push_back({data, art->data(), size});
            return data;
        }
        return art->data();
    }

    // A raw GIF packet to the back end, with the icon patches that fall in it applied to a copy.
    void iconRawGif(GSRasterBackend &backend, const uint8_t *data, uint32_t size)
    {
        IconHook &h = g_iconHook;
        if (h.patches.empty())
        {
            backend.RawGif(data, size);
            return;
        }
        thread_local std::vector<uint8_t> copy;
        copy.assign(data, data + size);
        for (const IconHook::Patch &p : h.patches)
            if (p.at >= data && p.at + p.size <= data + size)
                std::memcpy(copy.data() + (p.at - data), p.with, p.size);
        h.patches.clear();
        backend.RawGif(copy.data(), size);
    }

    // Device switch: the packet that puts the wanted set's bytes where each icon still is, then the transfer registers
    // back as they were (TRXDIR not: writing it starts a transfer). Empty when nothing needs it.
    std::vector<uint8_t> iconSwitchPacket(uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg)
    {
        IconHook &h = g_iconHook;
        const bi::Set set = bi::wantedSet();
        h.shown = set;
        h.labelEpoch = bi::g_labelEpoch.load(std::memory_order_acquire);
        std::vector<uint8_t> packet;
        const bi::Table *table = bi::g_table.load(std::memory_order_acquire);
        if (!table)
            return packet;
        const uint32_t epoch = bi::g_vramEpoch.load(std::memory_order_acquire);
        auto ad = [&packet](uint64_t value, uint64_t reg)
        {
            const uint64_t q[2] = {value, reg};
            packet.insert(packet.end(), reinterpret_cast<const uint8_t *>(q), reinterpret_cast<const uint8_t *>(q) + 16);
        };
        auto upload = [&](const auto &slot, const std::vector<uint8_t> &bytes)
        {
            appendGifTag(packet, 4u, false, GIF_FMT_PACKED, 1u, 0xEull);
            ad(slot.bitbltbuf, GS_REG_BITBLTBUF);
            ad(slot.trxpos, GS_REG_TRXPOS);
            ad(slot.trxreg, GS_REG_TRXREG);
            ad(0u, GS_REG_TRXDIR);
            appendGifTag(packet, static_cast<uint32_t>(bytes.size() / 16u), false, GIF_FMT_IMAGE, 0u, 0u);
            packet.insert(packet.end(), bytes.begin(), bytes.end());
        };
        for (uint32_t i = 0; i < table->count; ++i)
        {
            const bi::Icon &icon = table->icons[i];
            IconSlot &slot = h.slots[icon.button];
            if (!slot.placed || slot.epoch != epoch || slot.original.empty())
                continue;
            const std::vector<uint8_t> *art = iconArt(slot, icon, set);
            const uint8_t shownNow = art ? set : bi::PlayStation;
            if (shownNow == slot.shownSet && (shownNow != bi::Keyboard || slot.shownLabel == slot.artLabel))
                continue;
            upload(slot, art ? *art : slot.original);
            slot.shownSet = shownNow;
            slot.shownLabel = slot.artLabel;
            ++h.reuploads;
        }
        if (h.clut.placed && h.clut.epoch == epoch && h.clut.shownXbox != (set == bi::Xbox))
        {
            h.clut.shownXbox = set == bi::Xbox;
            upload(h.clut, h.clut.shownXbox ? h.clut.xbox : h.clut.original);
            ++h.clutReuploads;
        }
        if (packet.empty())
            return packet;
        appendGifTag(packet, 3u, true, GIF_FMT_PACKED, 1u, 0xEull);
        ad(bitbltbuf, GS_REG_BITBLTBUF);
        ad(trxpos, GS_REG_TRXPOS);
        ad(trxreg, GS_REG_TRXREG);
        return packet;
    }
}

void ps2xGsRequestCooked(bool cooked)
{
    g_gsCookedRequest.store(cooked ? 1u : 2u, std::memory_order_relaxed);
}

void ps2xGsRequestVsyncTicks(bool on)
{
    g_gsTickRequest.store(on, std::memory_order_relaxed);
}

void GS::processGIFPacket(const uint8_t *data, uint32_t sizeBytes)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (!data || sizeBytes < 16 || !m_backend)
        return;
    if (iconsOn() && !g_iconHook.reuploading &&
        (g_iconHook.shown != bi::wantedSet() || g_iconHook.labelEpoch != bi::g_labelEpoch.load(std::memory_order_relaxed)) && !isolatedOf(this) && !t_stallReplaying &&
        !g_gifCont.active)
    {
        bool stalled = false;
        if (gsSignalStallEnabled())
        {
            std::lock_guard<std::mutex> stallLock(g_stallMutex);
            stalled = g_stall.active;
        }
        if (!stalled)
        {
            const uint64_t bitbltbuf = uint64_t{m_bitbltbuf.sbp} | (uint64_t{m_bitbltbuf.sbw} << 16) | (uint64_t{m_bitbltbuf.spsm} << 24) |
                                       (uint64_t{m_bitbltbuf.dbp} << 32) | (uint64_t{m_bitbltbuf.dbw} << 48) | (uint64_t{m_bitbltbuf.dpsm} << 56);
            const uint64_t trxpos = uint64_t{m_trxpos.ssax} | (uint64_t{m_trxpos.ssay} << 16) | (uint64_t{m_trxpos.dsax} << 32) |
                                    (uint64_t{m_trxpos.dsay} << 48) | (uint64_t{m_trxpos.dir} << 59);
            const uint64_t trxreg = uint64_t{m_trxreg.rrw} | (uint64_t{m_trxreg.rrh} << 32);
            const std::vector<uint8_t> packet = iconSwitchPacket(bitbltbuf, trxpos, trxreg);
            if (!packet.empty())
            {
                g_iconHook.reuploading = true;
                processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));
                g_iconHook.reuploading = false;
            }
        }
    }
    // PS2X_GS_PACKET_LOCK: one producer lock a packet. Not for a raw-GIF stream (PCSX2's GS): a packet is one op there, and the
    // EE's vsync op (GS::vblank, outside m_stateMutex) would wait for the packet.
    const GSThreadedBackend::ProducerScope producerScope(m_rawGif ? nullptr : m_backend.get());
    IsolatedGs *const isolated = isolatedOf(this);
    GifTagContinuation &gifCont = isolated ? isolated->cont : g_gifCont;
    if (const uint8_t cookReq = g_gsCookedRequest.load(std::memory_order_relaxed);
        cookReq != 0u && !isolated && !t_stallReplaying && !gifCont.active && m_backend->WantsRawGif())
    {
        bool stalled = false;
        if (gsSignalStallEnabled())
        {
            std::lock_guard<std::mutex> stallLock(g_stallMutex);
            stalled = g_stall.active;
        }
        if (!stalled && cookReq == 1u && m_rawGif)
        {
            gsCookMarker(*m_backend, kGsCookOn, 0u); // the last raw item; batches follow
            m_rawGif = false;
        }
        else if (!stalled && cookReq == 2u && !m_rawGif)
        {
            m_rawGif = true;
            gsCookMarker(*m_backend, kGsCookOff, 0u);
            // The wrapper's inner GS object saw no packet while the batches went straight to the back end: the registers
            // the front end kept go over as one A+D packet (the state load's register replay), PRIM included so its
            // vertex queue starts empty.
            const auto prim = [](const GSPrimReg &p)
            {
                return (static_cast<uint64_t>(p.type) & 7u) | (uint64_t{p.iip} << 3) | (uint64_t{p.tme} << 4) | (uint64_t{p.fge} << 5) |
                       (uint64_t{p.abe} << 6) | (uint64_t{p.aa1} << 7) | (uint64_t{p.fst} << 8) | (uint64_t{p.ctxt} << 9) |
                       (uint64_t{p.fix} << 10);
            };
            std::vector<std::pair<uint8_t, uint64_t>> regs;
            regs.emplace_back(0x1Au, uint64_t{m_prmodecont});
            regs.emplace_back(0x1Bu, prim(m_prmodeRegister) & ~uint64_t{7});
            regs.emplace_back(0x00u, prim(m_primRegister));
            regs.emplace_back(0x1Cu, uint64_t{m_texclut.cbw} | (uint64_t{m_texclut.cou} << 6) | (uint64_t{m_texclut.cov} << 12));
            regs.emplace_back(0x22u, m_scanmsk);
            regs.emplace_back(0x3Bu, uint64_t{m_texa.ta0} | (uint64_t{m_texa.aem} << 15) | (uint64_t{m_texa.ta1} << 32));
            regs.emplace_back(0x3Du, uint64_t{m_fogR} | (uint64_t{m_fogG} << 8) | (uint64_t{m_fogB} << 16));
            regs.emplace_back(0x44u, m_dimx);
            regs.emplace_back(0x45u, m_dthe);
            regs.emplace_back(0x46u, m_colclamp);
            regs.emplace_back(0x49u, uint64_t{m_pabe});
            uint32_t q; // RGBAQ: a tag with ST and XYZ alone takes its colour and Q from the last one
            std::memcpy(&q, &m_curQ, 4);
            regs.emplace_back(0x01u, uint64_t{m_curR} | (uint64_t{m_curG} << 8) | (uint64_t{m_curB} << 16) | (uint64_t{m_curA} << 24) | (uint64_t{q} << 32));
            for (const int i : {1, 0}) // context 2 first: context 1's TEX0 loads the CLUT last
            {
                const GSContext &c = m_ctx[i];
                const uint8_t n = static_cast<uint8_t>(i);
                regs.emplace_back(0x4Cu + n, uint64_t{c.frame.fbp & 0x1FFu} | (uint64_t{c.frame.fbw & 0x3Fu} << 16) |
                                                 (uint64_t{c.frame.psm & 0x3Fu} << 24) | (uint64_t{c.frame.fbmsk} << 32));
                regs.emplace_back(0x4Eu + n, uint64_t{c.zbuf.zbp & 0x1FFu} | (uint64_t{c.zbuf.psm & 0xFu} << 24) | (uint64_t{c.zbuf.zmask} << 32));
                regs.emplace_back(0x40u + n, uint64_t{c.scissor.x0} | (uint64_t{c.scissor.x1} << 16) | (uint64_t{c.scissor.y0} << 32) |
                                                 (uint64_t{c.scissor.y1} << 48));
                regs.emplace_back(0x18u + n, uint64_t{c.xyoffset.ofx} | (uint64_t{c.xyoffset.ofy} << 32));
                regs.emplace_back(0x14u + n, c.tex1);
                regs.emplace_back(0x08u + n, c.clamp);
                regs.emplace_back(0x42u + n, c.alpha);
                regs.emplace_back(0x47u + n, c.test);
                regs.emplace_back(0x4Au + n, c.fba);
                regs.emplace_back(0x34u + n, c.miptbp1);
                regs.emplace_back(0x36u + n, c.miptbp2);
                const GSTex0Reg &t0 = c.tex0;
                const bool palette = t0.psm == 0x13u || t0.psm == 0x14u || t0.psm == 0x1Bu || t0.psm == 0x24u || t0.psm == 0x2Cu;
                regs.emplace_back(0x06u + n, uint64_t{t0.tbp0 & 0x3FFFu} | (uint64_t{t0.tbw & 0x3Fu} << 14) | (uint64_t{t0.psm & 0x3Fu} << 20) |
                                                 (uint64_t{t0.tw & 0xFu} << 26) | (uint64_t{t0.th & 0xFu} << 30) | (uint64_t{t0.tcc & 1u} << 34) |
                                                 (uint64_t{t0.tfx & 3u} << 35) | (uint64_t{t0.cbp & 0x3FFFu} << 37) | (uint64_t{t0.cpsm & 0xFu} << 51) |
                                                 (uint64_t{t0.csm & 1u} << 55) | (uint64_t{t0.csa & 0x1Fu} << 56) | (uint64_t{palette ? 1u : 0u} << 61));
            }
            std::vector<uint8_t> packet((regs.size() + 1u) * 16u);
            const uint64_t tag[2] = {regs.size() | (uint64_t{1} << 15) | (uint64_t{1} << 60), 0xEu}; // NLOOP, EOP, NREG 1: A+D
            std::memcpy(packet.data(), tag, sizeof(tag));
            for (size_t i = 0; i < regs.size(); ++i)
            {
                const uint64_t qword[2] = {regs[i].second, regs[i].first};
                std::memcpy(packet.data() + (i + 1u) * 16u, qword, sizeof(qword));
            }
            m_backend->RawGif(packet.data(), static_cast<uint32_t>(packet.size()));
        }
    }
    if (!m_rawGif && !isolated && g_gsCookedRequest.load(std::memory_order_relaxed) != 0u && m_backend->WantsRawGif())
        g_gsCookedBytes.fetch_add(sizeBytes, std::memory_order_relaxed);
    if (!t_stallReplaying && !isolated)
        gifCaptureWrite(data, sizeBytes);
    const int gifFast = gifFastMask();

    if (gsSignalStallEnabled() && !isolated)
    {
        std::lock_guard<std::mutex> stallLock(g_stallMutex);
        g_stall.owner = this;
        g_stall.regs = m_privRegs;
        if (g_stall.active && !t_stallReplaying)
        {
            g_stall.queue.emplace_back(data, data + sizeBytes);
            return;
        }
    }

    if (!gifCont.active && tryProcessNativeImageUploadPacket(data, sizeBytes))
    {
        if (m_rawGif)
            iconRawGif(*m_backend, data, sizeBytes);
        m_backend->Flush();
        return;
    }

    PS2_IF_AGRESSIVE_LOGS({
        const uint32_t packetIndex = s_debugGifPacketCount.fetch_add(1, std::memory_order_relaxed);
        if (packetIndex < 48u)
        {
            const uint64_t tagLo = loadLE64(data);
            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;
            RUNTIME_LOG("[gs:gif] idx=" << packetIndex
                                        << " size=" << sizeBytes
                                        << " nloop=" << nloop
                                        << " flg=" << static_cast<uint32_t>(flg)
                                        << " nreg=" << nreg
                                        << " ctx0fbp=" << m_ctx[0].frame.fbp
                                        << " ctx1fbp=" << m_ctx[1].frame.fbp
                                        << std::endl);
        }
    });

    // white-1222: a PACKED ST sets S and T at once, its Q only with the next RGBAQ of the tag (1 at a tag's start), as on the GS. Tales of the Abyss sends the drops of its
    // sprays as sprites ST RGBAQ XYZ ST XYZ: both corners have the first ST's Q, and the second ST's holds whatever was in VU memory.
    float packedQ = 1.0f;
    const auto writePacked = [&](uint8_t reg, uint64_t lo, uint64_t hi)
    {
        if (reg == 0x02u)
        {
            const float q = m_curQ;
            writeRegisterPacked(reg, lo, hi);
            packedQ = m_curQ;
            m_curQ = q;
            return;
        }
        writeRegisterPacked(reg, lo, hi);
        if (reg == 0x01u)
            m_curQ = packedQ;
    };
    uint32_t offset = 0;
    while (offset + 16 <= sizeBytes)
    {
        const bool resumed = gifCont.active;
        uint64_t tagLo = 0u;
        uint64_t tagHi = 0u;
        uint32_t nloop = 0u;
        uint32_t startReg = 0u;
        bool regPadOdd = false;
        if (resumed)
        {
            tagLo = gifCont.tagLo;
            tagHi = gifCont.tagHi;
            nloop = gifCont.loopsLeft;
            startReg = gifCont.regIndex;
            regPadOdd = gifCont.padOdd;
            packedQ = gifCont.packedQ;
            gifCont.active = false;
        }
        else
        {
            tagLo = loadLE64(data + offset);
            tagHi = loadLE64(data + offset + 8);
            offset += 16;
            packedQ = 1.0f;
            nloop = static_cast<uint32_t>(tagLo & 0x7FFF);
        }

        uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3);
        uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xF);
        if (nreg == 0)
            nreg = 16;
        if (!resumed)
            regPadOdd = ((nloop * nreg) & 1u) != 0u;

        if (!(gifFast & 1) || !m_debugHistoryPaused)
            recordGifTagDebugEventUnlocked(sizeBytes, nloop, flg, nreg);

        bool pre = ((tagLo >> 46) & 1) != 0;
        if (pre && !resumed)
        {
            writeRegisterUnlocked(GS_REG_PRIM, (tagLo >> 47) & 0x7FF);
        }

        uint8_t regs[16];
        for (uint32_t i = 0; i < nreg; ++i)
            regs[i] = static_cast<uint8_t>((tagHi >> (i * 4)) & 0xF);

        if (flg == GIF_FMT_PACKED)
        {
#if !AGRESSIVE_LOGS
            // Vertex-only tag on the raw GIF path: the register writes and vertexKick's queue handling of
            // writeRegisterPacked, without the per-qword bounds, SIGNAL and register-switch dispatch. vertexKick
            // submits nothing on the raw path, and the PRIM type cannot change inside the tag (no PRIM / A+D).
            if ((gifFast & 2) && m_rawGif && startReg == 0u && nloop != 0u &&
                static_cast<uint64_t>(offset) + static_cast<uint64_t>(nloop) * nreg * 16u <= sizeBytes &&
                static_cast<uint32_t>(m_prim.type) <= static_cast<uint32_t>(GS_PRIM_SPRITE))
            {
                bool vertexOnly = true;
                for (uint32_t i = 0; i < nreg; ++i)
                {
                    const uint8_t rd = regs[i];
                    vertexOnly = vertexOnly && ((rd >= 0x1u && rd <= 0x5u) || rd == 0xAu || rd == 0xCu || rd == 0xDu || rd == 0xFu);
                }
                if (vertexOnly)
                {
                    const GSPrimType type = m_prim.type;
                    const int needed = (type == GS_PRIM_POINT) ? 1 : (type == GS_PRIM_LINE || type == GS_PRIM_LINESTRIP || type == GS_PRIM_SPRITE) ? 2 : 3;
                    auto pushVertex = [&](float x, float y, float z, uint8_t fog)
                    {
                        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
                        vtx.x = x;
                        vtx.y = y;
                        vtx.z = z;
                        vtx.r = m_curR;
                        vtx.g = m_curG;
                        vtx.b = m_curB;
                        vtx.a = m_curA;
                        vtx.q = m_curQ;
                        vtx.s = m_curS;
                        vtx.t = m_curT;
                        vtx.u = m_curU;
                        vtx.v = m_curV;
                        vtx.fog = fog;
                        ++m_vtxCount;
                        ++m_vtxIndex;
                        if (m_vtxCount < needed)
                            return;
                        switch (type)
                        {
                        case GS_PRIM_LINESTRIP:
                            m_vtxQueue[0] = m_vtxQueue[1];
                            m_vtxCount = 1;
                            break;
                        case GS_PRIM_TRISTRIP:
                            m_vtxQueue[0] = m_vtxQueue[1];
                            m_vtxQueue[1] = m_vtxQueue[2];
                            m_vtxCount = 2;
                            break;
                        case GS_PRIM_TRIFAN:
                            m_vtxQueue[1] = m_vtxQueue[2];
                            m_vtxCount = 2;
                            break;
                        default:
                            m_vtxCount = 0;
                            break;
                        }
                    };
                    auto runFast = [&]()
                    {
                    const uint8_t *q = data + offset;
                    for (uint32_t loop = 0; loop < nloop; ++loop)
                    {
                        for (uint32_t r = 0; r < nreg; ++r, q += 16)
                        {
                            const uint64_t lo = loadLE64(q);
                            const uint64_t hi = loadLE64(q + 8);
                            switch (regs[r])
                            {
                            case 0x01:
                                m_curR = static_cast<uint8_t>(lo & 0xFF);
                                m_curG = static_cast<uint8_t>((lo >> 32) & 0xFF);
                                m_curB = static_cast<uint8_t>(hi & 0xFF);
                                m_curA = static_cast<uint8_t>((hi >> 32) & 0xFF);
                                m_curQ = packedQ;
                                break;
                            case 0x02:
                            {
                                const uint32_t sBits = static_cast<uint32_t>(lo & 0xFFFFFFFF);
                                const uint32_t tBits = static_cast<uint32_t>((lo >> 32) & 0xFFFFFFFF);
                                const uint32_t qBits = static_cast<uint32_t>(hi & 0xFFFFFFFF);
                                std::memcpy(&m_curS, &sBits, 4);
                                std::memcpy(&m_curT, &tBits, 4);
                                std::memcpy(&packedQ, &qBits, 4);
                                if (packedQ == 0.0f)
                                    packedQ = 1.0f;
                                break;
                            }
                            case 0x03:
                                m_curU = static_cast<uint16_t>(lo & 0x3FFFu);
                                m_curV = static_cast<uint16_t>((lo >> 32) & 0x3FFFu);
                                break;
                            case 0x04:
                                pushVertex(static_cast<float>(static_cast<uint16_t>(lo & 0xFFFF)) / 16.0f,
                                           static_cast<float>(static_cast<uint16_t>((lo >> 32) & 0xFFFF)) / 16.0f,
                                           static_cast<float>(static_cast<uint32_t>((hi >> 4) & 0xFFFFFF)),
                                           static_cast<uint8_t>((hi >> 36) & 0xFF));
                                break;
                            case 0x05:
                                pushVertex(static_cast<float>(static_cast<uint16_t>(lo & 0xFFFF)) / 16.0f,
                                           static_cast<float>(static_cast<uint16_t>((lo >> 32) & 0xFFFF)) / 16.0f,
                                           static_cast<float>(static_cast<uint32_t>(hi & 0xFFFFFFFF)), m_curFog);
                                break;
                            case 0x0A:
                                m_curFog = static_cast<uint8_t>((hi >> 36) & 0xFF);
                                break;
                            case 0x0C:
                                pushVertex(static_cast<float>(lo & 0xFFFF) / 16.0f, static_cast<float>((lo >> 32) & 0xFFFF) / 16.0f,
                                           static_cast<float>((hi >> 4) & 0xFFFFFF), static_cast<uint8_t>((hi >> 36) & 0xFF));
                                break;
                            case 0x0D:
                                pushVertex(static_cast<float>(lo & 0xFFFF) / 16.0f, static_cast<float>((lo >> 32) & 0xFFFF) / 16.0f,
                                           static_cast<float>(hi & 0xFFFFFFFF), m_curFog);
                                break;
                            default: // 0x0F NOP
                                break;
                            }
                        }
                    }
                    };
                    if (gifFast & 4)
                    {
                        struct Snap
                        {
                            uint8_t r, g, b, a, fog;
                            float q, packedQ, s, t;
                            uint16_t u, v;
                            GSVertex queue[kMaxVerts];
                            int count, index;
                        };
                        auto take = [&](Snap &sn)
                        {
                            sn = {m_curR, m_curG, m_curB, m_curA, m_curFog, m_curQ, packedQ, m_curS, m_curT, m_curU, m_curV, {}, m_vtxCount, m_vtxIndex};
                            std::copy(std::begin(m_vtxQueue), std::end(m_vtxQueue), std::begin(sn.queue));
                        };
                        auto put = [&](const Snap &sn)
                        {
                            m_curR = sn.r; m_curG = sn.g; m_curB = sn.b; m_curA = sn.a; m_curFog = sn.fog;
                            m_curQ = sn.q; packedQ = sn.packedQ; m_curS = sn.s; m_curT = sn.t; m_curU = sn.u; m_curV = sn.v;
                            std::copy(std::begin(sn.queue), std::end(sn.queue), std::begin(m_vtxQueue));
                            m_vtxCount = sn.count;
                            m_vtxIndex = sn.index;
                        };
                        auto bits = [](float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; };
                        auto bits64 = [](double d) { uint64_t u; std::memcpy(&u, &d, 8); return u; };
                        auto same = [&](const Snap &x, const Snap &y)
                        {
                            bool ok = x.r == y.r && x.g == y.g && x.b == y.b && x.a == y.a && x.fog == y.fog &&
                                      bits(x.q) == bits(y.q) && bits(x.packedQ) == bits(y.packedQ) && bits(x.s) == bits(y.s) && bits(x.t) == bits(y.t) &&
                                      x.u == y.u && x.v == y.v && x.count == y.count && x.index == y.index;
                            for (int i = 0; i < kMaxVerts && ok; ++i)
                            {
                                const GSVertex &p = x.queue[i], &o = y.queue[i];
                                ok = bits(p.x) == bits(o.x) && bits(p.y) == bits(o.y) && bits64(p.z) == bits64(o.z) &&
                                     p.r == o.r && p.g == o.g && p.b == o.b && p.a == o.a && bits(p.q) == bits(o.q) &&
                                     bits(p.s) == bits(o.s) && bits(p.t) == bits(o.t) && p.u == o.u && p.v == o.v && p.fog == o.fog;
                            }
                            return ok;
                        };
                        Snap start, generic, fast;
                        take(start);
                        for (uint32_t loop = 0, o = offset; loop < nloop; ++loop)
                            for (uint32_t r = 0; r < nreg; ++r, o += 16u)
                                writePacked(regs[r], loadLE64(data + o), loadLE64(data + o + 8));
                        take(generic);
                        put(start);
                        runFast();
                        take(fast);
                        const uint64_t n = g_gifVerifyTags.fetch_add(1, std::memory_order_relaxed) + 1u;
                        if (!same(generic, fast))
                        {
                            const uint64_t d = g_gifVerifyDiffs.fetch_add(1, std::memory_order_relaxed) + 1u;
                            if (d <= 16u)
                                std::fprintf(stderr, "[gs-gif-fast] differs: tag %llu nloop %u nreg %u prim %u regs %016llx count %d/%d index %d/%d\n",
                                             static_cast<unsigned long long>(n), nloop, nreg, static_cast<uint32_t>(m_prim.type),
                                             static_cast<unsigned long long>(tagHi), generic.count, fast.count, generic.index, fast.index);
                        }
                        if ((n >= 1024u && (n & (n - 1u)) == 0u) || (n % 1048576u) == 0u)
                            std::fprintf(stderr, "[gs-gif-fast] verify: %llu tags, %llu differ\n", static_cast<unsigned long long>(n),
                                         static_cast<unsigned long long>(g_gifVerifyDiffs.load(std::memory_order_relaxed)));
                    }
                    else
                    {
                        runFast();
                    }
                    offset += nloop * nreg * 16u;
                    continue;
                }
            }
            // gscost-1219 lever 1 (PS2X_GS_TAG_BATCH, default on, =0 off; the back end asks for spans): a whole vertex-only PACKED tag on a
            // front end that builds batches. writeRegisterPacked as below for every qword (same register effects); the
            // primitives go to the back end in one SubmitSpan at the tag's end instead of one Submit each. Nothing else
            // reaches the back end inside such a tag (no PRIM, A+D, SIGNAL or image data), so the order is the same.
            if (!m_rawGif && startReg == 0u && nloop != 0u && m_backend && m_backend->WantsSpans() && !gsTrace().file &&
                static_cast<uint64_t>(offset) + static_cast<uint64_t>(nloop) * nreg * 16u <= sizeBytes &&
                static_cast<uint32_t>(m_prim.type) <= static_cast<uint32_t>(GS_PRIM_SPRITE))
            {
                bool vertexOnly = true;
                for (uint32_t i = 0; i < nreg; ++i)
                {
                    const uint8_t rd = regs[i];
                    vertexOnly = vertexOnly && ((rd >= 0x1u && rd <= 0x5u) || rd == 0xAu || rd == 0xCu || rd == 0xDu || rd == 0xFu);
                }
                if (vertexOnly)
                {
                    m_spanBatch = buildDrawBatch(0);
                    m_spanVerts.clear();
                    m_spanPrims = 0u;
                    m_spanOn = true;
                    const uint8_t *q = data + offset;
                    for (uint32_t loop = 0; loop < nloop; ++loop)
                        for (uint32_t r = 0; r < nreg; ++r, q += 16)
                            writePacked(regs[r], loadLE64(q), loadLE64(q + 8));
                    m_spanOn = false;
                    if (m_spanPrims)
                        m_backend->SubmitSpan(m_spanBatch.state, m_spanVerts.data(), m_spanPrims, m_spanBatch.vertexCount);
                    offset += nloop * nreg * 16u;
                    continue;
                }
            }
#endif
            for (uint32_t loop = 0; loop < nloop; ++loop)
            {
                for (uint32_t r = (loop == 0u ? startReg : 0u); r < nreg; ++r)
                {
                    if (offset + 16 > sizeBytes)
                    {
                        saveGifContinuation(gifCont, tagLo, tagHi, nloop - loop, r, false, packedQ);
                        if (m_rawGif)
                            iconRawGif(*m_backend, data, sizeBytes);
                        m_backend->Flush();
                        return;
                    }
                    uint64_t lo = loadLE64(data + offset);
                    uint64_t hi = loadLE64(data + offset + 8);
                    if (regs[r] == 0xEu && (hi & 0xFFu) == GS_REG_SIGNAL && gsSignalStallEnabled() && m_privRegs &&
                        ps2xGsSignalBlocked(*m_privRegs))
                    {
                        // Stall: keep everything from this SIGNAL on, re-tagged, plus the rest of the packet.
                        if (!t_stallReplaying)
                            ps2x::asyncvif::traceEvent('J', static_cast<uint32_t>(g_gsTracePath) | 0x100u);
                        if (m_rawGif)
                        {
                            // Raw GIF back end: the rest waits as it is and the tag resumes from a continuation, so
                            // the back end receives the original byte stream (a re-tagged rest would not continue
                            // the tag it is in the middle of).
                            gifCont = {true, tagLo, tagHi, nloop - loop, r, false, packedQ};
                            bool releaseNow = false;
                            {
                                std::lock_guard<std::mutex> stallLock(g_stallMutex);
                                g_stall.queue.emplace_front(data + offset, data + sizeBytes);
                                g_stall.active = true;
                                t_stalledAgain = true;
                                releaseNow = !ps2xGsSignalBlocked(*m_privRegs) && !t_stallReplaying;
                            }
                            if (gsSignalLogEnabled())
                                gsSignalLog("SIGNAL stalled", hi, m_privRegs->csr.load());
                            if (offset != 0u)
                                iconRawGif(*m_backend, data, offset);
                            m_backend->Flush();
                            if (releaseNow)
                                ps2xGsReleaseStall();
                            return;
                        }
                        const bool eop = ((tagLo >> 15) & 1u) != 0u;
                        std::vector<uint8_t> rest;
                        uint32_t restLoops = nloop - loop;
                        if (r != 0u)
                        {
                            appendGifTag(rest, 1u, false, GIF_FMT_PACKED, nreg - r, tagHi >> (4u * r));
                            rest.insert(rest.end(), data + offset, data + offset + (nreg - r) * 16u);
                            --restLoops;
                        }
                        const uint32_t from = r != 0u ? offset + (nreg - r) * 16u : offset;
                        if (restLoops != 0u)
                        {
                            const uint32_t to = std::min<uint32_t>(sizeBytes, from + restLoops * nreg * 16u);
                            appendGifTag(rest, restLoops, eop, GIF_FMT_PACKED, nreg, tagHi);
                            rest.insert(rest.end(), data + std::min(from, sizeBytes), data + to);
                        }
                        const uint32_t tagEnd = std::min<uint32_t>(sizeBytes, from + restLoops * nreg * 16u);
                        rest.insert(rest.end(), data + tagEnd, data + sizeBytes);
                        bool releaseNow = false;
                        {
                            std::lock_guard<std::mutex> stallLock(g_stallMutex);
                            g_stall.queue.push_front(std::move(rest));
                            g_stall.active = true;
                            t_stalledAgain = true;
                            // The EE may have cleared CSR.SIGNAL while we were building the remainder.
                            releaseNow = !ps2xGsSignalBlocked(*m_privRegs) && !t_stallReplaying;
                        }
                        if (gsSignalLogEnabled())
                            gsSignalLog("SIGNAL stalled", hi, m_privRegs->csr.load());
                        if (gsSignalTraceAll())
                            std::fprintf(stderr, "[gs-sig2] stall at SIGNAL id=%x mask=%x (deferred %zu bytes, replay=%d)\n",
                                         static_cast<uint32_t>(lo), static_cast<uint32_t>(lo >> 32), g_stall.queue.front().size(),
                                         t_stallReplaying ? 1 : 0);
                        m_backend->Flush();
                        if (releaseNow)
                            ps2xGsReleaseStall();
                        return;
                    }
                    offset += 16;
                    writePacked(regs[r], lo, hi);
                }
            }
        }
        else if (flg == GIF_FMT_REGLIST)
        {
            for (uint32_t loop = 0; loop < nloop; ++loop)
            {
                for (uint32_t r = (loop == 0u ? startReg : 0u); r < nreg; ++r)
                {
                    if (offset + 8 > sizeBytes)
                    {
                        saveGifContinuation(gifCont, tagLo, tagHi, nloop - loop, r, regPadOdd, packedQ);
                        if (m_rawGif)
                            iconRawGif(*m_backend, data, sizeBytes);
                        m_backend->Flush();
                        return;
                    }
                    writeRegisterUnlocked(regs[r], loadLE64(data + offset));
                    offset += 8;
                }
            }
            if (regPadOdd)
                offset += 8;
        }
        else if (flg == GIF_FMT_IMAGE || flg == 3u) // FLG 3 ("disable") works as IMAGE (GS manual; PCSX2 too)
        {
            uint32_t imageBytes = nloop * 16;
            if (offset + imageBytes > sizeBytes)
            {
                imageBytes = (sizeBytes - offset) & ~15u;
                saveGifContinuation(gifCont, tagLo, tagHi, nloop - imageBytes / 16u, 0u, false, packedQ);
            }
            processImageData(data + offset, imageBytes);
            offset += imageBytes;
        }
    }
    if (m_rawGif)
        iconRawGif(*m_backend, data, sizeBytes);
    m_backend->Flush();
}

bool GS::processNativePackedGIFPacket(const uint8_t *data, uint32_t sizeBytes)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (!data || sizeBytes < 16u || !m_backend)
        return false;

    const IsolatedGs *const isolated = isolatedOf(this);
    if ((isolated ? isolated->cont : g_gifCont).active)
    {
        processGIFPacket(data, sizeBytes);
        ++m_nativePackedGIFPacketCount;
        return true;
    }

    if (!validatePackedGifPacket(data, sizeBytes))
        return false;

    if (gsSignalStallEnabled() || m_rawGif)
    {
        // One implementation of the SIGNAL stall (and of the raw GIF forwarding): PACKED packets go through
        // processGIFPacket.
        processGIFPacket(data, sizeBytes);
        ++m_nativePackedGIFPacketCount;
        return true;
    }

    const bool processed = visitPackedGifPacket(data, sizeBytes, [&](const PackedGifPacketTag &tag)
                                                {
        float packedQ = 1.0f; // as in processGIFPacket

        recordGifTagDebugEventUnlocked(sizeBytes, tag.nloop, GIF_FMT_PACKED, tag.nreg);

        const bool pre = ((tag.lo >> 46u) & 1u) != 0u;
        if (pre)
            writeRegisterUnlocked(GS_REG_PRIM, (tag.lo >> 47u) & 0x7FFu);

        uint32_t offset = tag.payloadOffset;
        for (uint32_t loop = 0u; loop < tag.nloop; ++loop)
        {
            for (uint32_t r = 0u; r < tag.nreg; ++r)
            {
                const uint64_t lo = loadLE64(data + offset);
                const uint64_t hi = loadLE64(data + offset + 8u);
                offset += 16u;
                const float q = m_curQ;
                writeRegisterPacked(tag.regs[r], lo, hi);
                if (tag.regs[r] == 0x02u)
                {
                    packedQ = m_curQ;
                    m_curQ = q;
                }
                else if (tag.regs[r] == 0x01u)
                    m_curQ = packedQ;
            }
        }

        return true; });

    m_backend->Flush();
    if (!processed)
        return false;

    ++m_nativePackedGIFPacketCount;
    return true;
}

void GS::uploadImageNative(uint64_t bitbltbuf,
                           uint64_t trxpos,
                           uint64_t trxreg,
                           uint64_t trxdir,
                           const uint8_t *data,
                           uint32_t sizeBytes)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (m_rawGif && data && sizeBytes >= 16u)
    {
        // As the GIF packet it stands for, so the raw GIF back end gets it too (and in order with a SIGNAL stall).
        std::vector<uint8_t> packet;
        packet.reserve(96u + sizeBytes);
        const uint64_t setup[4][2] = {{bitbltbuf, GS_REG_BITBLTBUF}, {trxpos, GS_REG_TRXPOS}, {trxreg, GS_REG_TRXREG}, {trxdir, GS_REG_TRXDIR}};
        appendGifTag(packet, 4u, false, GIF_FMT_PACKED, 1u, 0xEull);
        packet.insert(packet.end(), reinterpret_cast<const uint8_t *>(setup), reinterpret_cast<const uint8_t *>(setup) + sizeof(setup));
        appendGifTag(packet, sizeBytes / 16u, true, GIF_FMT_IMAGE, 0u, 0u);
        packet.insert(packet.end(), data, data + (sizeBytes & ~15u));
        processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));
        return;
    }
    uploadImageNativeUnlocked(bitbltbuf, trxpos, trxreg, trxdir, data, sizeBytes);
    if (m_backend)
        m_backend->Flush();
}

void GS::uploadImageNativeUnlocked(uint64_t bitbltbuf,
                                   uint64_t trxpos,
                                   uint64_t trxreg,
                                   uint64_t trxdir,
                                   const uint8_t *data,
                                   uint32_t sizeBytes)
{
    if (!data || sizeBytes == 0 || !m_backend)
        return;

    writeRegisterUnlocked(GS_REG_BITBLTBUF, bitbltbuf);
    writeRegisterUnlocked(GS_REG_TRXPOS, trxpos);
    writeRegisterUnlocked(GS_REG_TRXREG, trxreg);
    writeRegisterUnlocked(GS_REG_TRXDIR, trxdir);
    processImageData(data, sizeBytes);
    ++m_nativeImageUploadCount;
}

bool GS::tryProcessNativeImageUploadPacket(const uint8_t *data, uint32_t sizeBytes)
{
    constexpr uint32_t kSetupRegisters = 4u;
    constexpr uint32_t kPackedAdPayloadBytes = kSetupRegisters * 16u;
    constexpr uint64_t kPackedAdDescriptor = 0x0Eull;

    if (!data || sizeBytes < 16u + kPackedAdPayloadBytes + 16u)
        return false;

    const uint64_t setupTagLo = loadLE64(data);
    const uint64_t setupTagHi = loadLE64(data + 8u);
    const uint32_t setupNloop = static_cast<uint32_t>(setupTagLo & 0x7FFFu);
    const uint8_t setupFlg = static_cast<uint8_t>((setupTagLo >> 58u) & 0x3u);
    uint32_t setupNreg = static_cast<uint32_t>((setupTagLo >> 60u) & 0xFu);
    if (setupNreg == 0u)
        setupNreg = 16u;

    if (setupNloop != kSetupRegisters ||
        setupFlg != GIF_FMT_PACKED ||
        setupNreg != 1u ||
        (setupTagHi & 0xFull) != kPackedAdDescriptor)
    {
        return false;
    }

    uint64_t regs[kSetupRegisters] = {};
    uint32_t offset = 16u;
    constexpr uint8_t expectedRegs[kSetupRegisters] = {
        GS_REG_BITBLTBUF,
        GS_REG_TRXPOS,
        GS_REG_TRXREG,
        GS_REG_TRXDIR,
    };

    for (uint32_t i = 0; i < kSetupRegisters; ++i)
    {
        regs[i] = loadLE64(data + offset);
        const uint64_t reg = loadLE64(data + offset + 8u);
        if ((reg & 0xFFu) != expectedRegs[i])
            return false;
        offset += 16u;
    }

    const uint32_t trxdirMode = static_cast<uint32_t>(regs[3] & 0x3ull);
    const uint32_t rrw = static_cast<uint32_t>(regs[2] & 0xFFFull);
    const uint32_t rrh = static_cast<uint32_t>((regs[2] >> 32u) & 0xFFFull);
    if (trxdirMode != 0u || rrw == 0u || rrh == 0u)
        return false;

    if (offset + 16u > sizeBytes)
        return false;

    const uint64_t imageTagLo = loadLE64(data + offset);
    const uint8_t imageFlg = static_cast<uint8_t>((imageTagLo >> 58u) & 0x3u);
    const uint32_t imageNloop = static_cast<uint32_t>(imageTagLo & 0x7FFFu);
    if (imageFlg != GIF_FMT_IMAGE || imageNloop == 0u)
        return false;

    offset += 16u;
    const uint64_t imageBytes64 = static_cast<uint64_t>(imageNloop) * 16ull;
    if (imageBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t imageBytes = static_cast<uint32_t>(imageBytes64);
    if (offset + imageBytes != sizeBytes)
        return false;

    uploadImageNativeUnlocked(regs[0], regs[1], regs[2], regs[3], data + offset, imageBytes);
    return true;
}

void GS::writeRegisterPacked(uint8_t regDesc, uint64_t lo, uint64_t hi)
{
    switch (regDesc)
    {
    case 0x00:
        writeRegisterUnlocked(GS_REG_PRIM, lo & 0x7FF);
        break;
    case 0x01:
        m_curR = static_cast<uint8_t>(lo & 0xFF);
        m_curG = static_cast<uint8_t>((lo >> 32) & 0xFF);
        m_curB = static_cast<uint8_t>(hi & 0xFF);
        m_curA = static_cast<uint8_t>((hi >> 32) & 0xFF);
        break;
    case 0x02:
    {
        uint32_t sBits = static_cast<uint32_t>(lo & 0xFFFFFFFF);
        uint32_t tBits = static_cast<uint32_t>((lo >> 32) & 0xFFFFFFFF);
        uint32_t qBits = static_cast<uint32_t>(hi & 0xFFFFFFFF);
        std::memcpy(&m_curS, &sBits, 4);
        std::memcpy(&m_curT, &tBits, 4);
        std::memcpy(&m_curQ, &qBits, 4);
        if (m_curQ == 0.0f)
            m_curQ = 1.0f;
        break;
    }
    case 0x03:
        m_curU = static_cast<uint16_t>(lo & 0x3FFFu);
        m_curV = static_cast<uint16_t>((lo >> 32) & 0x3FFFu);
        break;
    case 0x04:
    {
        uint16_t x = static_cast<uint16_t>(lo & 0xFFFF);
        uint16_t y = static_cast<uint16_t>((lo >> 32) & 0xFFFF);
        uint32_t z = static_cast<uint32_t>((hi >> 4) & 0xFFFFFF);
        uint8_t f = static_cast<uint8_t>((hi >> 36) & 0xFF);
        bool adk = ((hi >> 47) & 1) != 0;
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t debugIndex = s_debugGsPackedVertexCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 64u)
            {
                RUNTIME_LOG("[gs:packed-xyzf] idx=" << debugIndex
                                                    << " x=" << x
                                                    << " y=" << y
                                                    << " z=0x" << std::hex << z
                                                    << std::dec
                                                    << " fog=" << static_cast<uint32_t>(f)
                                                    << " kick=" << static_cast<uint32_t>(!adk ? 1u : 0u)
                                                    << " prim=" << static_cast<uint32_t>(m_prim.type)
                                                    << std::endl);
            }
        });
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(x) / 16.0f;
        vtx.y = static_cast<float>(y) / 16.0f;
        vtx.z = static_cast<float>(z);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = f;
        vertexKick(!adk);
        break;
    }
    case 0x05:
    {
        uint16_t x = static_cast<uint16_t>(lo & 0xFFFF);
        uint16_t y = static_cast<uint16_t>((lo >> 32) & 0xFFFF);
        uint32_t z = static_cast<uint32_t>(hi & 0xFFFFFFFF);
        bool adk = ((hi >> 47) & 1) != 0;
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t debugIndex = s_debugGsPackedVertexCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 64u)
            {
                RUNTIME_LOG("[gs:packed-xyz] idx=" << debugIndex
                                                   << " x=" << x
                                                   << " y=" << y
                                                   << " z=0x" << std::hex << z
                                                   << std::dec
                                                   << " kick=" << static_cast<uint32_t>(!adk ? 1u : 0u)
                                                   << " prim=" << static_cast<uint32_t>(m_prim.type)
                                                   << std::endl);
            }
        });
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(x) / 16.0f;
        vtx.y = static_cast<float>(y) / 16.0f;
        vtx.z = static_cast<float>(z);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = m_curFog;
        vertexKick(!adk);
        break;
    }
    case 0x0A:
        m_curFog = static_cast<uint8_t>((hi >> 36) & 0xFF);
        break;
    case 0x0C:
    {
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t debugIndex = s_debugGsPackedVertexCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 64u)
            {
                RUNTIME_LOG("[gs:packed-xyzf3] idx=" << debugIndex
                                                     << " x=" << static_cast<uint32_t>(lo & 0xFFFFu)
                                                     << " y=" << static_cast<uint32_t>((lo >> 32) & 0xFFFFu)
                                                     << " kick=0"
                                                     << " prim=" << static_cast<uint32_t>(m_prim.type)
                                                     << std::endl);
            }
        });
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(lo & 0xFFFF) / 16.0f;
        vtx.y = static_cast<float>((lo >> 32) & 0xFFFF) / 16.0f;
        vtx.z = static_cast<float>((hi >> 4) & 0xFFFFFF);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = static_cast<uint8_t>((hi >> 36) & 0xFF);
        vertexKick(false);
        break;
    }
    case 0x0D:
    {
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t debugIndex = s_debugGsPackedVertexCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 64u)
            {
                RUNTIME_LOG("[gs:packed-xyz3] idx=" << debugIndex
                                                    << " x=" << static_cast<uint32_t>(lo & 0xFFFFu)
                                                    << " y=" << static_cast<uint32_t>((lo >> 32) & 0xFFFFu)
                                                    << " kick=0"
                                                    << " prim=" << static_cast<uint32_t>(m_prim.type)
                                                    << std::endl);
            }
        });
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(lo & 0xFFFF) / 16.0f;
        vtx.y = static_cast<float>((lo >> 32) & 0xFFFF) / 16.0f;
        vtx.z = static_cast<float>(hi & 0xFFFFFFFF);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = m_curFog;
        vertexKick(false);
        break;
    }
    case 0x0E:
    {
        uint8_t addr = static_cast<uint8_t>(hi & 0xFF);
        writeRegisterUnlocked(addr, lo);
        break;
    }
    case 0x0F:
        break;
    default:
        writeRegisterUnlocked(regDesc, lo);
        break;
    }
}

void GS::writeRegister(uint8_t regAddr, uint64_t value)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (m_rawGif)
    {
        // An A+D packet, so the raw GIF back end sees the write too.
        std::vector<uint8_t> packet;
        appendGifTag(packet, 1u, true, GIF_FMT_PACKED, 1u, 0xEull);
        const uint64_t ad[2] = {value, regAddr};
        packet.insert(packet.end(), reinterpret_cast<const uint8_t *>(ad), reinterpret_cast<const uint8_t *>(ad) + sizeof(ad));
        processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));
        return;
    }
    writeRegisterUnlocked(regAddr, value);
}

namespace
{
    // PS2X_NATIVE_PRESENT_AT_VSYNC (one GS per process): the last claimed vsync tick + 1, and the report's counts.
    std::atomic<uint64_t> s_selfPresentClaim{0u};
    std::atomic<uint64_t> s_selfPresentsAtVsync{0u};
    std::atomic<uint64_t> s_selfPresentsLeft{0u};
    // n4c-2: fields whose at-vsync present the back end declined and the main loop then presented, and main loop
    // presents dropped because the EE presented a newer field between the main loop's claim and its present.
    std::atomic<uint64_t> s_selfPresentsTaken{0u};
    std::atomic<uint64_t> s_selfPresentsStale{0u};
    // The claim this thread's last successful claimSelfPresent made (the main loop's, for its stale check).
    thread_local uint64_t t_selfPresentClaim = 0u;

    // The report: at 64, 128, ... 2048 fields with the knob (a slow back end reaches a few), then every 3600 (a minute).
    void reportSelfPresents()
    {
        const uint64_t at = s_selfPresentsAtVsync.load(std::memory_order_relaxed);
        const uint64_t left = s_selfPresentsLeft.load(std::memory_order_relaxed);
        const uint64_t total = at + left;
        const bool early = total >= 64u && total <= 2048u && (total & (total - 1u)) == 0u;
        if (early || (total != 0u && total % 3600u == 0u))
            std::fprintf(stderr, "[gs] native present at vsync: %llu at the EE's vsync, %llu left to the main loop (slot busy); "
                                 "%llu declined by the back end and presented by the main loop, %llu stale main loop presents dropped\n",
                         static_cast<unsigned long long>(at), static_cast<unsigned long long>(left),
                         static_cast<unsigned long long>(s_selfPresentsTaken.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(s_selfPresentsStale.load(std::memory_order_relaxed)));
    }
}

// 0 off, 1 on, 2 wait (tests).
static int presentAtVsyncMode()
{
    static const int mode = []
    {
        const char *v = std::getenv("PS2X_NATIVE_PRESENT_AT_VSYNC");
        const int m = !v ? 0 : std::strcmp(v, "1") == 0 ? 1 : std::strcmp(v, "wait") == 0 ? 2 : 0;
        if (m == 1)
            std::fprintf(stderr, "[gs] native: presents queued at the EE's vsync (PS2X_NATIVE_PRESENT_AT_VSYNC=1)\n");
        else if (m == 2)
            std::fprintf(stderr, "[gs] native: every field presented at the EE's vsync, the EE waits for the present slot "
                                 "(PS2X_NATIVE_PRESENT_AT_VSYNC=wait, tests only)\n");
        return m;
    }();
    return mode;
}

bool GS::presentAtVsync() { return presentAtVsyncMode() != 0; }

bool GS::presentAtVsyncWait() { return presentAtVsyncMode() == 2; }

bool GS::claimSelfPresent()
{
    const uint64_t claim = (m_privRegs ? m_privRegs->vsyncTick.load(std::memory_order_acquire) : 0u) + 1u;
    uint64_t previous = s_selfPresentClaim.load(std::memory_order_acquire);
    while (previous < claim)
    {
        if (s_selfPresentClaim.compare_exchange_weak(previous, claim, std::memory_order_acq_rel, std::memory_order_acquire))
        {
            t_selfPresentClaim = claim;
            return true;
        }
    }
    return false;
}

static bool takeDeclinedVsyncPresent(uint64_t vsyncTick)
{
    if (!GSThreadedBackend::TakeVsyncPresentDeclined(vsyncTick))
        return false;
    t_selfPresentClaim = vsyncTick + 1u; // vblank()'s claim for that field, now the main loop's
    s_selfPresentsTaken.fetch_add(1u, std::memory_order_relaxed);
    return true;
}

static bool selfPresentClaimStale()
{
    if (s_selfPresentClaim.load(std::memory_order_acquire) == t_selfPresentClaim)
        return false;
    s_selfPresentsStale.fetch_add(1u, std::memory_order_relaxed);
    return true;
}

static bool selfPresentClaimMoves(uint64_t vsyncTick)
{
    uint64_t claim = t_selfPresentClaim;
    if (vsyncTick + 1u <= claim)
        return true;
    if (s_selfPresentClaim.compare_exchange_strong(claim, vsyncTick + 1u, std::memory_order_acq_rel, std::memory_order_acquire))
    {
        t_selfPresentClaim = vsyncTick + 1u;
        return true;
    }
    s_selfPresentsStale.fetch_add(1u, std::memory_order_relaxed);
    return false;
}

void GS::latchDeclinedPresent()
{
    if (m_privRegs && GSThreadedBackend::VsyncPresentDeclinedPending(m_privRegs->vsyncTick.load(std::memory_order_acquire)))
        latchHostPresentationFrame();
}

// EE thread, at the field's end (EeScheduler, before the game's vsync handlers): the place PCSX2's GS presents.
void GS::selfPresentAtVblank()
{
    // The field count only grows, so no claim is ever past the field that ends here, except after a state load, which takes
    // the count back: every present was then refused until it had grown past the last claim, and the window kept the old
    // picture for as many fields as had passed since the state was saved. Here, every field: a main loop that still claims
    // with the count from before the load is put right one field later.
    if (m_privRegs && s_selfPresentClaim.load(std::memory_order_acquire) > m_privRegs->vsyncTick.load(std::memory_order_acquire) + 1u)
        s_selfPresentClaim.store(0u, std::memory_order_release);

    // =wait (tests): the EE takes the lock and the present slot as the main loop would (Present waits for it), so
    // every field is presented in the GS queue's order, whatever the host's speed: the knob-off reference of h1_gate.
    const bool wait = presentAtVsyncWait();
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    std::unique_lock<std::mutex> backendLock(m_backendLifetimeMutex, std::defer_lock);
    if (wait)
        backendLock.lock();
    else
        backendLock.try_lock();
    if (!backendLock.owns_lock() || !m_backend || !m_privRegs || !m_backend->PresentsItself())
        return; // the main loop's latch (or a back-end swap) has the lock: the field is the main loop's
    if (!wait && !m_backend->PresentSlotFree())
    {
        s_selfPresentsLeft.fetch_add(1u, std::memory_order_relaxed);
        reportSelfPresents();
        return; // the GS thread is a present behind: the main loop waits for it, the EE does not
    }
    if (!claimSelfPresent())
        return;
    m_backend->Flush();
    GSPresentationRequest request = buildPresentationRequestUnlocked();
    request.atVsync = true;
    m_backend->Present(request);
    {
        std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
        m_hostPresentationFrame.clear();
        m_hasHostPresentationFrame = false;
        m_hostPresentationWidth = m_hostPresentationHeight = 0u;
    }
    s_selfPresentsAtVsync.fetch_add(1u, std::memory_order_relaxed);
    reportSelfPresents();
}

void GS::vblank()
{
    // Once per field on the EE thread: picks up the writers of GSRegisters that do not store to the copy themselves.
    if (m_privRegs)
        ps2x::gsdisp::refresh(*m_privRegs);
    latchVblankDisplay(); // skyband-1220: what a present before the next vblank shows
    GSThreadedBackend::NoteFieldEnd(std::chrono::steady_clock::now(), m_privRegs ? m_privRegs->vsyncTick.load(std::memory_order_acquire) : 0u);
    const bool rawBackend = m_backend && m_backend->WantsRawGif(); // not m_rawGif: that is the stream mode (cooked switch)
    if (!rawBackend && m_backend && m_privRegs && presentAtVsync())
    {
        selfPresentAtVblank();
        return;
    }
    if (!rawBackend || !m_privRegs)
        return;
    const GSRegisters &p = *m_privRegs;
    // PS2X_GS_FLIP_INBAND bit 2 with a raw back end (gc-play-1126): the DISPFB1/2 writes queued behind the VU/GIF work are
    // applied first, so the VSync below goes out behind every draw of the frame it shows (as with the drain at the write).
    if (ps2x::gsdisp::inbandCapable() && s_inbandOwner.load(std::memory_order_acquire) == this)
        ps2x::asyncvif::settleInband(p.dispfb1, p.dispfb2);
    GSVSyncRegs regs;
    const uint64_t regset1[15] = {p.pmode, p.smode1, p.smode2, p.srfsh, p.synch1, p.synch2, p.syncv, p.dispfb1,
                                  p.display1, p.dispfb2, p.display2, p.extbuf, p.extdata, p.extwrite, p.bgcolor};
    std::memcpy(regs.regset1, regset1, sizeof(regset1));
    regs.regset1[7] = ps2x::fliphold::mark(p.dispfb1); // cutgone-1220: the flip hold, as the EE sees it at this vblank
    regs.csr = p.csr.load(std::memory_order_acquire);
    regs.imr = p.imr;
    regs.busdir = p.busdir;
    regs.siglblid = p.siglblid;
    // Cooked stream (the wrapper asked for it): the field's GIF byte count goes in order with the VSync, as the raw bytes did.
    if (g_gsCookedRequest.load(std::memory_order_relaxed) != 0u && !isolatedOf(this))
    {
        const uint64_t bytes = g_gsCookedBytes.exchange(0u, std::memory_order_relaxed);
        if (bytes)
            gsCookMarker(*m_backend, kGsCookBytes, bytes);
    }
    // The frame-rate wrapper asked for the field's tick (PS2X_SCREENSHOT_FIELDS): a marker in order before the VSync.
    if (g_gsTickRequest.load(std::memory_order_relaxed) && !isolatedOf(this))
        gsCookMarker(*m_backend, kGsCookTick, p.vsyncTick.load(std::memory_order_acquire));
    m_backend->VSync(regs);
}

void GS::writeRegisterUnlocked(uint8_t regAddr, uint64_t value)
{
    const bool interestingReg =
        regAddr == GS_REG_PRIM ||
        regAddr == GS_REG_RGBAQ ||
        regAddr == GS_REG_ST ||
        regAddr == GS_REG_UV ||
        regAddr == GS_REG_XYZ2 ||
        regAddr == GS_REG_XYZ3 ||
        regAddr == GS_REG_XYZF2 ||
        regAddr == GS_REG_XYZF3 ||
        regAddr == GS_REG_TEX0_1 ||
        regAddr == GS_REG_TEX0_2 ||
        regAddr == GS_REG_TEX2_1 ||
        regAddr == GS_REG_TEX2_2 ||
        regAddr == GS_REG_TEXCLUT ||
        regAddr == GS_REG_TEXA ||
        regAddr == GS_REG_XYOFFSET_1 ||
        regAddr == GS_REG_XYOFFSET_2 ||
        regAddr == GS_REG_SCISSOR_1 ||
        regAddr == GS_REG_SCISSOR_2 ||
        regAddr == GS_REG_FRAME_1 ||
        regAddr == GS_REG_FRAME_2 ||
        regAddr == GS_REG_ALPHA_1 ||
        regAddr == GS_REG_ALPHA_2 ||
        regAddr == GS_REG_TEST_1 ||
        regAddr == GS_REG_TEST_2 ||
        regAddr == GS_REG_BITBLTBUF ||
        regAddr == GS_REG_TRXPOS ||
        regAddr == GS_REG_TRXREG ||
        regAddr == GS_REG_TRXDIR;

    PS2_IF_AGRESSIVE_LOGS({
        if (interestingReg)
        {
            const uint32_t debugIndex = s_debugGsRegisterCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 128u)
            {
                RUNTIME_LOG("[gs:reg] idx=" << debugIndex
                                            << " reg=0x" << std::hex << static_cast<uint32_t>(regAddr)
                                            << " value=0x" << value
                                            << std::dec
                                            << std::endl);
            }
        }
    });

    const bool isCopyRelevantReg =
        regAddr == GS_REG_PRIM ||
        regAddr == GS_REG_TEX0_2 ||
        regAddr == GS_REG_TEX1_2 ||
        regAddr == GS_REG_ALPHA_2 ||
        regAddr == GS_REG_TEST_2 ||
        regAddr == GS_REG_PABE ||
        regAddr == GS_REG_FRAME_2 ||
        regAddr == GS_REG_XYOFFSET_2 ||
        regAddr == GS_REG_SCISSOR_2;
    PS2_IF_AGRESSIVE_LOGS({
        if (isCopyRelevantReg &&
            s_debugCopyRegCount.fetch_add(1u, std::memory_order_relaxed) < 64u)
        {
            RUNTIME_LOG("[gs:copy-reg] reg=0x"
                        << std::hex << static_cast<uint32_t>(regAddr)
                        << " value=0x" << value
                        << std::dec
                        << " primCtxt=" << static_cast<uint32_t>(m_prim.ctxt)
                        << " ctx0fbp=" << m_ctx[0].frame.fbp
                        << " ctx1fbp=" << m_ctx[1].frame.fbp
                        << std::endl);
        }
    });

    switch (regAddr)
    {
    case GS_REG_PRIM:
    {
        m_primRegister = decodePrimRegister(value);
        if (m_prmodecont)
        {
            m_prim = m_primRegister;
        }
        else
        {
            // PRIM always selects the primitive topology. With AC=0, all
            // rendering attributes remain sourced from PRMODE.
            m_prim.type = m_primRegister.type;
        }
        m_vtxCount = 0;
        m_vtxIndex = 0;
        break;
    }
    case GS_REG_RGBAQ:
    {
        m_curR = static_cast<uint8_t>(value & 0xFF);
        m_curG = static_cast<uint8_t>((value >> 8) & 0xFF);
        m_curB = static_cast<uint8_t>((value >> 16) & 0xFF);
        m_curA = static_cast<uint8_t>((value >> 24) & 0xFF);
        uint32_t qBits = static_cast<uint32_t>((value >> 32) & 0xFFFFFFFF);
        std::memcpy(&m_curQ, &qBits, 4);
        if (m_curQ == 0.0f)
            m_curQ = 1.0f;
        break;
    }
    case GS_REG_ST:
    {
        uint32_t sBits = static_cast<uint32_t>(value & 0xFFFFFFFF);
        uint32_t tBits = static_cast<uint32_t>((value >> 32) & 0xFFFFFFFF);
        std::memcpy(&m_curS, &sBits, 4);
        std::memcpy(&m_curT, &tBits, 4);
        break;
    }
    case GS_REG_UV:
    {
        m_curU = static_cast<uint16_t>(value & 0x3FFFu);
        m_curV = static_cast<uint16_t>((value >> 16) & 0x3FFFu);
        break;
    }
    case GS_REG_XYZF2:
    case GS_REG_XYZF3:
    {
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(value & 0xFFFF) / 16.0f;
        vtx.y = static_cast<float>((value >> 16) & 0xFFFF) / 16.0f;
        vtx.z = static_cast<double>((value >> 32) & 0xFFFFFF);
        vtx.fog = static_cast<uint8_t>((value >> 56) & 0xFF);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vertexKick(regAddr == GS_REG_XYZF2);
        break;
    }
    case GS_REG_XYZ2:
    case GS_REG_XYZ3:
    {
        GSVertex &vtx = m_vtxQueue[m_vtxCount % kMaxVerts];
        vtx.x = static_cast<float>(value & 0xFFFF) / 16.0f;
        vtx.y = static_cast<float>((value >> 16) & 0xFFFF) / 16.0f;
        vtx.z = static_cast<double>((value >> 32) & 0xFFFFFFFF);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = m_curFog;
        vertexKick(regAddr == GS_REG_XYZ2);
        break;
    }
    case GS_REG_TEX0_1:
    case GS_REG_TEX0_2:
    {
        int ci = (regAddr == GS_REG_TEX0_2) ? 1 : 0;
        auto &t = m_ctx[ci].tex0;
        t.tbp0 = static_cast<uint32_t>(value & 0x3FFF);
        t.tbw = static_cast<uint8_t>((value >> 14) & 0x3F);
        t.psm = static_cast<uint8_t>((value >> 20) & 0x3F);
        t.tw = static_cast<uint8_t>((value >> 26) & 0xF);
        t.th = static_cast<uint8_t>((value >> 30) & 0xF);
        t.tcc = static_cast<uint8_t>((value >> 34) & 0x1);
        t.tfx = static_cast<uint8_t>((value >> 35) & 0x3);
        t.cbp = static_cast<uint32_t>((value >> 37) & 0x3FFF);
        t.cpsm = static_cast<uint8_t>((value >> 51) & 0xF);
        t.csm = static_cast<uint8_t>((value >> 55) & 0x1);
        t.csa = static_cast<uint8_t>((value >> 56) & 0x1F);
        t.cld = static_cast<uint8_t>((value >> 61) & 0x7);
        if (!m_rawGif)
            m_backend->LoadClut(t, m_texclut);
        break;
    }
    case GS_REG_CLAMP_1:
    case GS_REG_CLAMP_2:
    {
        int ci = (regAddr == GS_REG_CLAMP_2) ? 1 : 0;
        m_ctx[ci].clamp = value;
        break;
    }
    case GS_REG_FOG:
        m_curFog = static_cast<uint8_t>((value >> 56) & 0xFF);
        break;
    case GS_REG_TEX1_1:
    case GS_REG_TEX1_2:
    {
        int ci = (regAddr == GS_REG_TEX1_2) ? 1 : 0;
        m_ctx[ci].tex1 = value;
        break;
    }
    case GS_REG_TEX2_1:
    case GS_REG_TEX2_2:
    {
        int ci = (regAddr == GS_REG_TEX2_2) ? 1 : 0;
        auto &t = m_ctx[ci].tex0;
        t.psm = static_cast<uint8_t>((value >> 20) & 0x3F);
        t.cbp = static_cast<uint32_t>((value >> 37) & 0x3FFF);
        t.cpsm = static_cast<uint8_t>((value >> 51) & 0xF);
        t.csm = static_cast<uint8_t>((value >> 55) & 0x1);
        t.csa = static_cast<uint8_t>((value >> 56) & 0x1F);
        t.cld = static_cast<uint8_t>((value >> 61) & 0x7);
        if (!m_rawGif)
            m_backend->LoadClut(t, m_texclut);
        break;
    }
    case GS_REG_XYOFFSET_1:
    case GS_REG_XYOFFSET_2:
    {
        int ci = (regAddr == GS_REG_XYOFFSET_2) ? 1 : 0;
        m_ctx[ci].xyoffset.ofx = static_cast<uint16_t>(value & 0xFFFF);
        m_ctx[ci].xyoffset.ofy = static_cast<uint16_t>((value >> 32) & 0xFFFF);
        break;
    }
    case GS_REG_PRMODECONT:
    {
        m_prmodecont = (value & 1) != 0;
        const GSPrimType type = m_primRegister.type;
        m_prim = m_prmodecont ? m_primRegister : m_prmodeRegister;
        m_prim.type = type;
        break;
    }
    case GS_REG_PRMODE:
    {
        m_prmodeRegister = decodePrimRegister(value);
        if (!m_prmodecont)
        {
            const GSPrimType type = m_primRegister.type;
            m_prim = m_prmodeRegister;
            m_prim.type = type;
        }
        break;
    }
    case GS_REG_TEXCLUT:
        m_texclut.cbw = static_cast<uint8_t>(value & 0x3Fu);
        m_texclut.cou = static_cast<uint8_t>((value >> 6) & 0x3Fu);
        m_texclut.cov = static_cast<uint16_t>((value >> 12) & 0x3FFu);
        break;
    case GS_REG_SCISSOR_1:
    case GS_REG_SCISSOR_2:
    {
        int ci = (regAddr == GS_REG_SCISSOR_2) ? 1 : 0;
        m_ctx[ci].scissor.x0 = static_cast<uint16_t>(value & 0x7FF);
        m_ctx[ci].scissor.x1 = static_cast<uint16_t>((value >> 16) & 0x7FF);
        m_ctx[ci].scissor.y0 = static_cast<uint16_t>((value >> 32) & 0x7FF);
        m_ctx[ci].scissor.y1 = static_cast<uint16_t>((value >> 48) & 0x7FF);
        break;
    }
    case GS_REG_ALPHA_1:
    case GS_REG_ALPHA_2:
    {
        int ci = (regAddr == GS_REG_ALPHA_2) ? 1 : 0;
        m_ctx[ci].alpha = value;
        break;
    }
    case GS_REG_TEST_1:
    case GS_REG_TEST_2:
    {
        int ci = (regAddr == GS_REG_TEST_2) ? 1 : 0;
        m_ctx[ci].test = value;
        break;
    }
    case GS_REG_FRAME_1:
    case GS_REG_FRAME_2:
    {
        int ci = (regAddr == GS_REG_FRAME_2) ? 1 : 0;
        if (m_ctx[ci].frame.fbp != static_cast<uint32_t>(value & 0x1FF))
            ps2x::asyncvif::traceEvent('C', static_cast<uint32_t>(value & 0x1FF) | (static_cast<uint32_t>(ci) << 12u)); // render target
        m_ctx[ci].frame.fbp = static_cast<uint32_t>(value & 0x1FF);
        m_ctx[ci].frame.fbw = static_cast<uint32_t>((value >> 16) & 0x3F);
        m_ctx[ci].frame.psm = static_cast<uint8_t>((value >> 24) & 0x3F);
        m_ctx[ci].frame.fbmsk = static_cast<uint32_t>((value >> 32) & 0xFFFFFFFF);
        if (!isolatedOf(this))
            g_captureView.frame[ci].store(packFrame(m_ctx[ci].frame), std::memory_order_relaxed);
        break;
    }
    case GS_REG_ZBUF_1:
    case GS_REG_ZBUF_2:
    {
        int ci = (regAddr == GS_REG_ZBUF_2) ? 1 : 0;
        m_ctx[ci].zbuf.zbp = value & 0x1FF;
        m_ctx[ci].zbuf.psm = ((value >> 24) & 0xF) | 0x30;
        m_ctx[ci].zbuf.zmask = (value >> 32) & 1;
        break;
    }
    case GS_REG_FBA_1:
    case GS_REG_FBA_2:
    {
        int ci = (regAddr == GS_REG_FBA_2) ? 1 : 0;
        m_ctx[ci].fba = value;
        break;
    }
    case GS_REG_BITBLTBUF:
    {
        m_bitbltbuf.sbp = static_cast<uint32_t>(value & 0x3FFF);
        m_bitbltbuf.sbw = static_cast<uint8_t>((value >> 16) & 0x3F);
        m_bitbltbuf.spsm = static_cast<uint8_t>((value >> 24) & 0x3F);
        m_bitbltbuf.dbp = static_cast<uint32_t>((value >> 32) & 0x3FFF);
        m_bitbltbuf.dbw = static_cast<uint8_t>((value >> 48) & 0x3F);
        m_bitbltbuf.dpsm = static_cast<uint8_t>((value >> 56) & 0x3F);
        break;
    }
    case GS_REG_TRXPOS:
    {
        m_trxpos.ssax = static_cast<uint16_t>(value & 0x7FF);
        m_trxpos.ssay = static_cast<uint16_t>((value >> 16) & 0x7FF);
        m_trxpos.dsax = static_cast<uint16_t>((value >> 32) & 0x7FF);
        m_trxpos.dsay = static_cast<uint16_t>((value >> 48) & 0x7FF);
        m_trxpos.dir = static_cast<uint8_t>((value >> 59) & 0x3);
        break;
    }
    case GS_REG_TRXREG:
    {
        m_trxreg.rrw = static_cast<uint16_t>(value & 0xFFF);
        m_trxreg.rrh = static_cast<uint16_t>((value >> 32) & 0xFFF);
        break;
    }
    case GS_REG_TRXDIR:
    {
        m_trxdir = static_cast<uint32_t>(value & 0x3);
        if (iconsOn() && !g_iconHook.reuploading && !isolatedOf(this))
            iconTransferStart(m_trxdir,
                              uint64_t{m_bitbltbuf.sbp} | (uint64_t{m_bitbltbuf.sbw} << 16) | (uint64_t{m_bitbltbuf.spsm} << 24) |
                                  (uint64_t{m_bitbltbuf.dbp} << 32) | (uint64_t{m_bitbltbuf.dbw} << 48) | (uint64_t{m_bitbltbuf.dpsm} << 56),
                              uint64_t{m_trxpos.ssax} | (uint64_t{m_trxpos.ssay} << 16) | (uint64_t{m_trxpos.dsax} << 32) |
                                  (uint64_t{m_trxpos.dsay} << 48) | (uint64_t{m_trxpos.dir} << 59),
                              uint64_t{m_trxreg.rrw} | (uint64_t{m_trxreg.rrh} << 32));
        if (std::FILE *trace = gsTraceFile(m_privRegs))
            traceTransfer(trace, m_bitbltbuf, m_trxpos, m_trxreg, m_trxdir);
        // PS2X_GS_DOWNLOAD_LOG=1: log every local->host (TRXDIR=1) transfer with the field it happened in.
        static const bool downloadLog = [] { const char *v = std::getenv("PS2X_GS_DOWNLOAD_LOG"); return v && *v == '1'; }();
        if (m_trxdir == 1u && !isolatedOf(this))
            g_gsDownloadSerial.fetch_add(1u, std::memory_order_acq_rel);
        if (downloadLog && m_trxdir == 1u)
            std::fprintf(stderr, "[gs-download] tick=%llu sbp=0x%x sbw=%u spsm=0x%x pos=%u,%u size=%ux%u\n",
                         static_cast<unsigned long long>(m_privRegs ? m_privRegs->vsyncTick.load() : 0ull),
                         m_bitbltbuf.sbp, m_bitbltbuf.sbw, m_bitbltbuf.spsm, m_trxpos.ssax, m_trxpos.ssay,
                         m_trxreg.rrw, m_trxreg.rrh);

        if (m_backend)
        {
            GSTransferCommand command{};
            command.bitbltbuf = m_bitbltbuf;
            command.trxpos = m_trxpos;
            command.trxreg = m_trxreg;
            command.direction = m_trxdir;
            m_backend->BeginTransfer(command);
        }
        recordTransferDebugEventUnlocked();
        break;
    }
    case GS_REG_HWREG:
    {
        uint8_t buf[8];
        std::memcpy(buf, &value, 8);
        processImageData(buf, 8);
        break;
    }
    case GS_REG_PABE:
        m_pabe = (value & 1u) != 0u;
        break;
    case GS_REG_FOGCOL:
        m_fogR = static_cast<uint8_t>(value & 0xFFu);
        m_fogG = static_cast<uint8_t>((value >> 8) & 0xFFu);
        m_fogB = static_cast<uint8_t>((value >> 16) & 0xFFu);
        break;
    case GS_REG_TEXFLUSH:
        if (m_backend && !m_rawGif)
            m_backend->TextureFlush();
        break;
    case GS_REG_SCANMSK:
        m_scanmsk = value;
        break;
    case GS_REG_DIMX:
        m_dimx = value;
        break;
    case GS_REG_DTHE:
        m_dthe = value;
        break;
    case GS_REG_COLCLAMP:
        m_colclamp = value;
        break;
    case GS_REG_MIPTBP1_1:
    case GS_REG_MIPTBP1_2:
    {
        const int ci = (regAddr == GS_REG_MIPTBP1_2) ? 1 : 0;
        m_ctx[ci].miptbp1 = value;
        break;
    }
    case GS_REG_MIPTBP2_1:
    case GS_REG_MIPTBP2_2:
    {
        const int ci = (regAddr == GS_REG_MIPTBP2_2) ? 1 : 0;
        m_ctx[ci].miptbp2 = value;
        break;
    }
    case GS_REG_TEXA:
    {
        m_texa.ta0 = static_cast<uint8_t>(value & 0xFFu);
        m_texa.aem = ((value >> 15) & 0x1u) != 0u;
        m_texa.ta1 = static_cast<uint8_t>((value >> 32) & 0xFFu);
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t texaIndex = s_debugTexaWriteCount.fetch_add(1u, std::memory_order_relaxed);
            if (texaIndex < 24u)
            {
                RUNTIME_LOG("[gs:texa] idx=" << texaIndex
                                             << " value=0x" << std::hex << value
                                             << " ta0=0x" << ((value >> 0) & 0xFFu)
                                             << " aem=" << ((value >> 15) & 0x1u)
                                             << " ta1=0x" << ((value >> 32) & 0xFFu)
                                             << std::dec
                                             << std::endl);
            }
        });
        break;
    }
    case GS_REG_SIGNAL:
    {
        if (!t_stallReplaying)
            ps2x::asyncvif::traceEvent('J', static_cast<uint32_t>(g_gsTracePath));
        if (gsSignalLogEnabled() && m_privRegs)
            gsSignalLog("SIGNAL", value, m_privRegs->csr.load());
        if (m_backend)
        {
            m_backend->Flush();
            m_backend->Sync(GSSyncReason::Finish);
        }
        if (m_privRegs)
            ps2xGsSignal(*m_privRegs, static_cast<uint32_t>(value & 0xFFFFFFFF), static_cast<uint32_t>(value >> 32));
        break;
    }
    case GS_REG_FINISH:
    {
        ps2x::asyncvif::traceEvent('M', static_cast<uint32_t>(g_gsTracePath));
        if (gsSignalLogEnabled() && m_privRegs)
            gsSignalLog("FINISH", value, m_privRegs->csr.load());
        if (m_backend)
        {
            m_backend->Flush();
            m_backend->Sync(GSSyncReason::Finish);
        }
        if (m_privRegs)
            ps2xGsFinish(*m_privRegs);
        break;
    }
    case GS_REG_LABEL:
    {
        if (gsSignalLogEnabled() && m_privRegs)
            gsSignalLog("LABEL", value, m_privRegs->csr.load());
        if (m_backend)
        {
            m_backend->Flush();
            m_backend->Sync(GSSyncReason::Finish);
        }
        if (m_privRegs)
        {
            uint32_t id = static_cast<uint32_t>(value & 0xFFFFFFFF);
            uint32_t mask = static_cast<uint32_t>(value >> 32);
            uint32_t hi = static_cast<uint32_t>(m_privRegs->siglblid >> 32);
            hi = (hi & ~mask) | (id & mask);
            m_privRegs->siglblid = (static_cast<uint64_t>(hi) << 32) | (m_privRegs->siglblid & 0xFFFFFFFF);
        }
        break;
    }
    case 0x59:
        if (m_privRegs)
        {
            m_privRegs->dispfb1 = value;
            ps2x::gsdisp::store(ps2x::gsdisp::kDispfb1, value);
        }
        break;
    case 0x5a:
        if (m_privRegs)
        {
            m_privRegs->display1 = value;
            ps2x::gsdisp::store(ps2x::gsdisp::kDisplay1, value);
        }
        break;
    case 0x5b:
        if (m_privRegs)
        {
            m_privRegs->dispfb2 = value;
            ps2x::gsdisp::store(ps2x::gsdisp::kDispfb2, value);
        }
        break;
    case 0x5c:
        if (m_privRegs)
        {
            m_privRegs->display2 = value;
            ps2x::gsdisp::store(ps2x::gsdisp::kDisplay2, value);
        }
        break;
    case 0x5f:
        if (m_privRegs)
        {
            m_privRegs->bgcolor = value;
            ps2x::gsdisp::store(ps2x::gsdisp::kBgcolor, value);
        }
        break;
    default:
        if (regAddr == toa_lbgpu::kMarkerReg) // level B: a marker (only the native back end's thread acts on it)
            if (toa_lbgpu::MarkHook hook = toa_lbgpu::g_markHook.load(std::memory_order_acquire))
            {
                // Level B (mode 4): a begin / pass marker on the native back end's thread stands in for the
                // run's vertex packet: the back end draws it with this front end's GS state now, and the front end does
                // what a non-sprite draw does to its display source.
                const uint32_t type = toa_lbgpu::realType(value);
                const bool real = toa_lbgpu::isReal(value), drawKind = real && (type == toa_lbgpu::kRealBegin || type == toa_lbgpu::kRealPass);
                if (toa_lbgpu::t_native && drawKind)
                {
                    const GSPrimitiveBatch tpl = buildDrawBatch(0);
                    if (hook(value, &tpl))
                        updatePreferredDisplaySourceForDraw(tpl);
                }
                else if (real && !toa_lbgpu::t_native && !m_rawGif && m_backend && !isolatedOf(this) &&
                         toa_lbgpu::g_markBatches.load(std::memory_order_relaxed))
                {
                    // heavy-1222 (PS2X_LEVELB_AT60=1): the marker goes to the GS thread in order as a batch
                    // (gs_levelb.h kMarkBatch), with this front end's GS state now for a begin / pass marker. The back end
                    // takes a begin / pass as a draw (lbReal), so the display source follows it here.
                    const GSPrimitiveBatch tpl = drawKind ? buildDrawBatch(0) : GSPrimitiveBatch{};
                    GSPrimitiveBatch mark = tpl;
                    toa_lbgpu::packMark(mark, value, drawKind);
                    m_backend->Submit(mark);
                    if (drawKind)
                        updatePreferredDisplaySourceForDraw(tpl);
                }
                else
                    hook(value, nullptr);
            }
        break;
    }

    if (!(gifFastMask() & 1) || !m_debugHistoryPaused)
        recordRegisterDebugEventUnlocked(regAddr, value);
}

void GS::vertexKick(bool drawing)
{
    ++m_vtxCount;
    ++m_vtxIndex;

    PS2_IF_AGRESSIVE_LOGS({
        const uint32_t debugIndex = s_debugGsVertexKickCount.fetch_add(1, std::memory_order_relaxed);
        if (debugIndex < 96u)
        {
            RUNTIME_LOG("[gs:kick] idx=" << debugIndex
                                         << " drawing=" << static_cast<uint32_t>(drawing ? 1u : 0u)
                                         << " prim=" << static_cast<uint32_t>(m_prim.type)
                                         << " vtxCount=" << m_vtxCount
                                         << std::endl);
        }
    });

    int needed = 0;
    switch (m_prim.type)
    {
    case GS_PRIM_POINT:
        needed = 1;
        break;
    case GS_PRIM_LINE:
        needed = 2;
        break;
    case GS_PRIM_LINESTRIP:
        needed = 2;
        break;
    case GS_PRIM_TRIANGLE:
        needed = 3;
        break;
    case GS_PRIM_TRISTRIP:
        needed = 3;
        break;
    case GS_PRIM_TRIFAN:
        needed = 3;
        break;
    case GS_PRIM_SPRITE:
        needed = 2;
        break;
    default:
        return;
    }

    if (m_vtxCount < needed)
        return;

    if (drawing && m_backend && !m_rawGif && m_spanOn)
    {
        // gscost-1219 lever 1: the vertices buildDrawBatch(needed) takes, kept for the tag's SubmitSpan; the per-primitive
        // display-source rule and debug event as below (no trace: the span is off while a GS trace runs).
        const int vc = std::min(needed, 3);
        m_spanBatch.vertexCount = static_cast<uint8_t>(vc);
        for (int i = 0; i < vc; ++i)
        {
            m_spanBatch.vertices[static_cast<size_t>(i)] = m_vtxQueue[i];
            m_spanVerts.push_back(m_vtxQueue[i]);
        }
        ++m_spanPrims;
        updatePreferredDisplaySourceForDraw(m_spanBatch);
        recordDrawDebugEventUnlocked(needed);
    }
    else if (drawing && m_backend && !m_rawGif)
    {
        GSPrimitiveBatch batch = buildDrawBatch(needed);
        updatePreferredDisplaySourceForDraw(batch);
        m_backend->Submit(batch);
        if (gsTrace().file && gsTrace().lastTick == UINT64_MAX)
        {
            m_backend->Flush();
            m_backend->Sync(GSSyncReason::DebugReadback);
        }
        if (std::FILE *trace = gsTraceFile(m_privRegs, m_localMemoryStorage, m_localMemorySize))
        {
            traceDraw(trace, batch);
            static uint32_t tracedDraws = 0u;
            static const long dumpDraw = std::getenv("PS2X_GS_TRACE_DUMP_DRAW") ? std::atol(std::getenv("PS2X_GS_TRACE_DUMP_DRAW")) : -1;
            if (static_cast<long>(tracedDraws++) == dumpDraw)
            {
                m_backend->Flush();
                m_backend->Sync(GSSyncReason::DebugReadback);
                if (std::FILE *raw = std::fopen((gsTrace().vramPath + ".draw").c_str(), "wb"))
                {
                    std::fwrite(m_localMemoryStorage, 1, m_localMemorySize, raw);
                    std::fclose(raw);
                }
            }
        }
        recordDrawDebugEventUnlocked(needed);
    }

    switch (m_prim.type)
    {
    case GS_PRIM_LINE:
    case GS_PRIM_TRIANGLE:
    case GS_PRIM_SPRITE:
    case GS_PRIM_POINT:
        m_vtxCount = 0;
        break;
    case GS_PRIM_LINESTRIP:
        m_vtxQueue[0] = m_vtxQueue[1];
        m_vtxCount = 1;
        break;
    case GS_PRIM_TRISTRIP:
        m_vtxQueue[0] = m_vtxQueue[1];
        m_vtxQueue[1] = m_vtxQueue[2];
        m_vtxCount = 2;
        break;
    case GS_PRIM_TRIFAN:
        m_vtxQueue[1] = m_vtxQueue[2];
        m_vtxCount = 2;
        break;
    default:
        m_vtxCount = 0;
        break;
    }
}

void GS::processImageData(const uint8_t *data, uint32_t sizeBytes)
{
    if (g_iconHook.armed && !isolatedOf(this))
        data = iconSwap(data, sizeBytes, m_rawGif);
    if (std::FILE *trace = gsTraceFile(m_privRegs))
    {
        std::fprintf(trace, "I %u ", sizeBytes);
        for (uint32_t i = 0; i < sizeBytes; ++i)
            std::fprintf(trace, "%02x", data[i]);
        std::fputc(0x0A, trace);
    }
    if (m_backend && !m_rawGif)
        m_backend->UploadImage(data, sizeBytes);
}


bool GS::clearFramebufferContext(uint32_t contextIndex, uint32_t rgba)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    return m_backend && m_backend->ClearFramebuffer(m_ctx[(contextIndex != 0u) ? 1 : 0], rgba);
}

bool GS::clearActiveFramebuffer(uint32_t rgba)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    return m_backend && m_backend->ClearFramebuffer(activeContext(), rgba);
}

uint32_t GS::consumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    return m_backend ? m_backend->ConsumeLocalToHostBytes(dst, maxBytes) : 0u;
}

bool GS::setIsolated(bool on)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (IsolatedGs *slot = isolatedOf(this))
    {
        if (!on)
        {
            slot->cont = GifTagContinuation{};
            slot->owner.store(nullptr, std::memory_order_release);
            g_isolatedCount.fetch_sub(1, std::memory_order_acq_rel);
        }
        else
            slot->cont = GifTagContinuation{};
        return true;
    }
    if (!on)
        return true;
    for (IsolatedGs &slot : g_isolatedGs)
    {
        const GS *expected = nullptr;
        if (slot.owner.compare_exchange_strong(expected, this, std::memory_order_acq_rel))
        {
            slot.cont = GifTagContinuation{};
            g_isolatedCount.fetch_add(1, std::memory_order_acq_rel);
            return true;
        }
    }
    std::fprintf(stderr, "[gs] setIsolated: no free slot (4 inner GS objects already)\n");
    return false;
}

void GS::setRasterBackend(std::unique_ptr<GSRasterBackend> backend)
{
    if (!backend)
        backend = GSThreadedBackend::MakeDefault();

    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
    if (m_backend)
    {
        m_backend->Flush();
        m_backend->Sync(GSSyncReason::Reset);
        if (m_backend->PresentsItself()) // the new back end has no window: the main loop presents again
            m_backend->DetachPresentWindow();

        // The external 4 MiB GS allocation is the backend hand-off format.
        // This keeps hot backend replacement deterministic even when a future
        // GPU backend keeps a private/mirrored local-memory representation.
        if (m_localMemoryStorage && m_localMemorySize != 0u)
        {
            std::vector<uint8_t> localMemory;
            m_backend->SnapshotVram(localMemory);
            const size_t bytes = std::min<size_t>(localMemory.size(), m_localMemorySize);
            if (bytes != 0u)
                std::memcpy(m_localMemoryStorage, localMemory.data(), bytes);
        }
    }

    m_backend = std::move(backend);
    m_rawGif = m_backend->WantsRawGif();
    m_backend->Initialize(m_localMemoryStorage, m_localMemorySize);
    if (s_inbandOwner.load(std::memory_order_acquire) == this)
        ps2x::gsdisp::g_inbandOk.store((!m_backend->WantsRawGif() || ps2x::gsdisp::rawVsyncDisplay()) &&
                                           !dynamic_cast<GSRecordingBackend *>(m_backend.get()),
                                       std::memory_order_release);
}

uint32_t GS::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    return m_backend ? m_backend->ReadVram(psm, base, bw, x, y) : 0u;
}

void GS::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (m_backend)
        m_backend->WriteVram(psm, base, bw, x, y, value);
}

GSPrimitiveBatch GS::buildDrawBatch(int vertexCount) const
{
    GSPrimitiveBatch batch{};
    batch.vertexCount = static_cast<uint8_t>(std::min(vertexCount, 3));
    for (int i = 0; i < batch.vertexCount; ++i)
        batch.vertices[static_cast<size_t>(i)] = m_vtxQueue[i];
    batch.state.context = m_ctx[m_prim.ctxt ? 1 : 0];
    batch.state.prim = m_prim;
    batch.state.texa = m_texa;
    batch.state.texclut = m_texclut;
    batch.state.pabe = m_pabe;
    batch.state.scanmsk = m_scanmsk;
    batch.state.dimx = m_dimx;
    batch.state.dthe = m_dthe;
    batch.state.colclamp = m_colclamp;
    batch.state.fogR = m_fogR;
    batch.state.fogG = m_fogG;
    batch.state.fogB = m_fogB;
    batch.state.textureWidth = static_cast<uint16_t>(1u << std::min<uint32_t>(batch.state.context.tex0.tw, 10u));
    batch.state.textureHeight = static_cast<uint16_t>(1u << std::min<uint32_t>(batch.state.context.tex0.th, 10u));
    const uint64_t tex1 = batch.state.context.tex1;
    const uint8_t mmag = static_cast<uint8_t>((tex1 >> 5u) & 0x1u);
    const uint8_t mmin = static_cast<uint8_t>((tex1 >> 6u) & 0x7u);
    batch.state.linearFilter = mmag != 0u || mmin == 1u || (mmin & 0x4u) != 0u;
    // The members above leave the padding bytes as the stack held them; batches go on compared, queued and recorded
    // byte for byte (gs_state_padding.h).
    gsZeroStatePadding(batch.state);
    return batch;
}

void GS::updatePreferredDisplaySourceForDraw(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const GSContext &ctx = state.context;
    if (m_hasPreferredDisplaySource && ctx.frame.fbp == m_preferredDisplayDestFbp)
    {
        m_hasPreferredDisplaySource = false;
        if (!isolatedOf(this))
            publishViewPreferred(m_preferredDisplaySourceFrame, m_preferredDisplayDestFbp, false);
    }
    if (state.prim.type != GS_PRIM_SPRITE || batch.vertexCount < 2u)
        return;

    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    int x0 = static_cast<int>(v0.x) - (ctx.xyoffset.ofx >> 4);
    int y0 = static_cast<int>(v0.y) - (ctx.xyoffset.ofy >> 4);
    int x1 = static_cast<int>(v1.x) - (ctx.xyoffset.ofx >> 4);
    int y1 = static_cast<int>(v1.y) - (ctx.xyoffset.ofy >> 4);
    if (x0 > x1) std::swap(x0, x1);
    if (y0 > y1) std::swap(y0, y1);
    const int xEnd = x0 + std::max(1, x1 - x0) - 1;
    const int yEnd = y0 + std::max(1, y1 - y0) - 1;
    const uint8_t alphaMode = static_cast<uint8_t>(ctx.alpha & 0xFFu);
    const uint8_t alphaFix = static_cast<uint8_t>((ctx.alpha >> 32u) & 0xFFu);
    const bool displayCopy = state.prim.tme && state.prim.abe && state.prim.fst && state.prim.ctxt &&
                             ctx.frame.fbp != ctx.tex0.tbp0 && alphaMode == 0x64u &&
                             (alphaFix == 0x60u || alphaFix == 0x80u) &&
                             x0 <= 0 && y0 <= 0 && xEnd >= 639 && yEnd >= 447;
    if (displayCopy)
    {
        m_preferredDisplaySourceFrame = {ctx.tex0.tbp0, ctx.tex0.tbw, ctx.tex0.psm, 0u};
        m_preferredDisplayDestFbp = ctx.frame.fbp;
        m_hasPreferredDisplaySource = true;
        if (!isolatedOf(this))
            publishViewPreferred(m_preferredDisplaySourceFrame, m_preferredDisplayDestFbp, true);
    }
}

// Save states (ps2_save_state.cpp): GIF data deferred at a stalled SIGNAL is not part of the state, so a save waits
// until no stall is pending, and a load drops whatever the running session had deferred.
bool ps2xGsStallActive()
{
    if (!gsSignalStallEnabled())
        return false;
    std::lock_guard<std::mutex> stallLock(g_stallMutex);
    return g_stall.active || !g_stall.queue.empty();
}

void ps2xGsResetStall()
{
    std::lock_guard<std::mutex> stallLock(g_stallMutex);
    g_stall.active = false;
    g_stall.queue.clear();
    // A tag cut by the stall (raw GIF back end) or by a transfer boundary belongs to the session before the load: the
    // next packet starts with a GIFtag (PCSX2's GS clears its paths in load_vram too).
    g_gifCont.active = false;
}

// True when GIF data is deferred at a SIGNAL that the EE has already acknowledged (CSR.SIGNAL clear) and nobody is
// replaying it: a release that got lost between threads. The MTVU GIF stage polls it as a safety net.
bool ps2xGsStallNeedsRelease()
{
    if (!gsSignalStallEnabled())
        return false;
    std::lock_guard<std::mutex> stallLock(g_stallMutex);
    return g_stall.active && !g_stall.queue.empty() && g_stall.regs && !ps2xGsSignalBlocked(*g_stall.regs);
}

// Called (from ps2_memory.cpp) after the EE clears CSR.SIGNAL: replays deferred GIF data until a SIGNAL stalls again.
void ps2xGsReleaseStall()
{
    if (!gsSignalStallEnabled() || t_stallReplaying)
        return;
    // One replaying thread at a time: the EE (CSR write) and the GIF worker (SIGNAL already acknowledged when it
    // stalled) may both get here now that CSR writes no longer wait for the workers. Whoever holds the flag drains the
    // queue until it is empty or a SIGNAL stalls again.
    // A thread that finds the flag taken asks the holder to run once more (s_retry), so a CSR clear that races with
    // the end of a replay is never lost.
    static std::atomic<bool> s_replaying{false};
    static std::atomic<bool> s_retry{false};
    if (s_replaying.exchange(true, std::memory_order_acq_rel))
    {
        s_retry.store(true, std::memory_order_release);
        return;
    }
    auto drain = []()
    {
        for (;;)
        {
            std::vector<uint8_t> packet;
            GS *gs = nullptr;
            {
                std::lock_guard<std::mutex> stallLock(g_stallMutex);
                if (g_stall.queue.empty())
                {
                    g_stall.active = false;
                    return;
                }
                gs = g_stall.owner;
                if (!gs)
                    return;
                packet = std::move(g_stall.queue.front());
                g_stall.queue.pop_front();
                if (gsSignalTraceAll())
                    std::fprintf(stderr, "[gs-sig2] replay %zu bytes (%zu left)\n", packet.size(), g_stall.queue.size());
            }
            t_stallReplaying = true;
            t_stalledAgain = false;
            gs->processGIFPacket(packet.data(), static_cast<uint32_t>(packet.size()));
            t_stallReplaying = false;
            if (t_stalledAgain)
                return; // a SIGNAL met a pending CSR.SIGNAL again; its remainder is at the front of the queue
        }
    };
    for (;;)
    {
        s_retry.store(false, std::memory_order_release);
        drain();
        s_replaying.store(false, std::memory_order_release);
        if (!s_retry.load(std::memory_order_acquire) || s_replaying.exchange(true, std::memory_order_acq_rel))
            break;
    }
}
