// In-between frames for high frame rates on the PCSX2 GS path (docs/findings/021-high-fps.md, approach A).
//
// The game keeps running at its own rate (60 or 30 frames a second); this module sits between the port and PCSX2's
// GS (the raw GIF stream and the vsyncs) and, for each new game frame, sends the GS that frame several times: first
// with its vertices moved part of the way from where the previous frame had them ("in-between passes", each one
// presented), then unchanged (the real pass) before the real vsync. The game clears and redraws everything it reads
// each frame, so the real pass leaves the GS exactly as the plain stream would (finding 021, "two passes").
//
// How the stream is cut into frames: a frame is everything from the first draw into one of the displayed buffers
// (DISPFB) to the first draw into the other one, at GIF tag boundaries. The frame is held (one frame at most) until
// the vsync that shows its buffer. Its primitives are matched with the previous shown frame's by draw state and
// texture coordinates (draw order within a key, then within a draw state; a distance gate), and an in-between pass
// is a copy of the frame's bytes with the matched vertices' XYZ, ST/Q, RGBA, UV and FOG writes set to a mix of the
// two frames. Before each pass after the first, an A+D packet sets the GS registers the frame writes back to their
// values at its start (CLUT loads off).
//
// Anything the module does not understand is sent as it came (passthrough): a frame with a local -> host transfer,
// draws into the shown buffer, registers not known at the frame's start, more held data than the limit, Flush()
// (GS read-back, reset, save state). Everything runs on the caller's thread (the GS thread); the module never waits.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace toa::interp
{
// PCSX2's privileged registers at a vsync (Pcsx2GsPrivRegs): regset1[15] = PMODE ... BGCOLOR, then CSR, IMR, BUSDIR,
// SIGLBLID.
struct VSyncRegs
{
    uint64_t regset1[15];
    uint64_t csr, imr, busdir, siglblid;
};

// Where the module's output goes: the GIF data and the vsyncs, in order.
class Sink
{
public:
    virtual ~Sink() = default;
    virtual void Gif(const uint8_t *data, uint32_t qwc) = 0;
    // between: an in-between image (t in (0, 1): how far from the previous frame); else the real vsync (t = 1).
    virtual void VSync(const VSyncRegs &regs, bool between, float t) = 0;
    // The GIF data up to the next VSync is an in-between pass (true) or a shown frame's real pass (false).
    virtual void Pass(bool between) { (void)between; }
    // A local -> host transfer was just sent (the caller reads its FIFO now).
    virtual void Readback(uint32_t qwc) { (void)qwc; }
    // VSync with kAskSink (M3, clock-driven t): before each in-between pass of a shown frame, the t of that pass
    // (in (0, 1), ascending), or false: no more in-between passes, the real pass comes now.
    virtual bool Between(float &t) { (void)t; return false; }
    // kAskSink with Config::skipSame: the in-between pass just sent is the frame unchanged (a cut, or nothing in it
    // moves), so every further pass would be the same image. true: the sink takes that pass as the frame's shown image
    // (no more passes are asked, the real pass comes now and the sink does not present it again); false (the default):
    // keep asking as before.
    virtual bool SameAsReal() { return false; }
};

struct Config
{
    bool hold = true;              // false: pass everything through at tag granularity (reference runs)
    bool move = true;              // false: in-between passes are the frame unchanged (the two-pass test)
    float gate = 48.0f;            // max distance a matched primitive may move, pixels (or half its extent)
    uint32_t window = 16;          // same-key candidates tried for the nearest (1: draw order only)
    float cutArea = 0.2f;          // fraction of the known area (draw state seen before) matched below which: cut
                                   // (a respawned particle effect: 0.45 in fight-728; a camera cut: about 0)
    float cutKnown = 0.25f;        // fraction of the area with a known draw state below which: cut (new scene)
    size_t maxHeldBytes = 24u << 20; // more held than this: passthrough
    double matchBudgetMs = 0.0;    // > 0: a frame whose matching takes longer gets no in-between passes (the game: 4);
                                   // the matching stops at the budget (checked every 256 primitives)
    bool keepFrames = true;        // false (the game): only the last frame's stats are kept, and a frame with no
                                   // in-between wanted is not matched
    bool skipSame = true;          // kAskSink: after a first in-between pass equal to the frame (a cut, or no write
                                   // moves), ask the sink to stop (Sink::SameAsReal); needs move
};

// Per shown frame.
// Why a frame was not interpolated. Callers test this code, never the text: WhyText gives the log text of each.
enum class Why : uint8_t
{
    None = 0,          // interpolated (or not decided yet)
    NoPrevious,        // "no previous frame"
    Continuation,      // "partly sent before (flush)"
    Readback,          // "read-back"
    Mixed,             // "tag drew into both buffers"
    UnknownState,      // "register not known at the start"
    NoInbetween,       // "no in-between wanted"
    MatchOverBudget,   // "match over budget"
    NoPresentSlot,     // "no present slot before the frame"
    Count
};

// The log text of a Why ("" for None); a static string, the same pointer for the same code.
const char *WhyText(Why why);

struct FrameStats
{
    uint64_t index = 0;          // shown frame number
    uint32_t bytes = 0;
    uint32_t tags = 0;
    uint32_t vertices = 0;
    uint32_t prims = 0;          // drawn primitives
    uint32_t matched = 0;
    double area = 0.0;           // total screen area of the primitives, pixels
    double areaMatched = 0.0;
    double areaKnown = 0.0;      // area of the primitives whose draw state the previous frame had (new content is not)
    uint32_t patchedWrites = 0;
    double matchMs = 0.0;        // matching (key building is in the parse time)
    double matchDone = 1.0;      // the part of the matching done (< 1: stopped at the budget)
    double patchMs = 0.0;        // writing the in-between passes' bytes
    bool interpolated = false;   // in-between passes sent
    bool cut = false;
    Why whyCode = Why::None;     // why not interpolated (test this)
    const char *why = "";        // its text, WhyText(whyCode), for the log
    int32_t unknownReg = -1;     // "register not known at the start": the first such register
};

struct Totals
{
    uint64_t tags = 0, bytes = 0, frames = 0, interpolated = 0, passthrough = 0, flushes = 0, readbacks = 0;
    double parseMs = 0.0;
    // GIF_INTERP_CHECK=1 (offline): every frame's pairs and every pass's bytes also from the reference code (the
    // matcher and patch before D3), compared. Frames whose matching stopped at the budget are not compared.
    uint64_t checkFrames = 0, checkPairDiffFrames = 0, checkPairDiff = 0, checkBudgetSkipped = 0;
    uint64_t checkPasses = 0, checkPassDiff = 0;
};

class Interpolator
{
public:
    Interpolator(Sink &sink, const Config &config);

    // GIF data in stream order (all paths merged), whole qwords; a tag may continue in the next call.
    void Gif(const uint8_t *data, uint32_t qwc);
    // A vsync. ts: the in-between images wanted before the real one if this vsync shows a new frame (ascending, in
    // (0, 1)); none = just the real one.
    void VSync(const VSyncRegs &regs, const float *ts, uint32_t count);
    // count = kAskSink: the sink gives each in-between pass's t (Sink::Between), at most kMaxAsked of them.
    static constexpr uint32_t kAskSink = ~0u;
    static constexpr uint32_t kMaxAsked = 8u;
    // Sends everything held now (GS read-back, reset, save state, fast forward).
    void Flush();

    const std::vector<FrameStats> &Frames() const { return m_frameStats; }
    const FrameStats *Last() const { return m_frameStats.empty() ? nullptr : &m_frameStats.back(); }
    const Totals &Total() const { return m_totals; }

    // Benchmark: match the last two shown frames' primitives, repeated until there are at least prims of them.
    double BenchMatch(uint32_t prims, uint32_t *matched);

private:
    struct WriteRef
    {
        uint32_t off = 0;   // byte offset in the segment
        uint8_t kind = 0;   // WriteKind
    };
    struct Vertex
    {
        float x = 0, y = 0;        // pixels, after XYOFFSET
        double z = 0;
        float s = 0, t = 0, q = 1;
        uint8_t rgba[4]{};
        uint16_t u = 0, v = 0;
        uint8_t fog = 0;
        int32_t ox = 0, oy = 0;    // XYOFFSET at the vertex (raw)
        // The writes this vertex's values came from, -1: before the segment.
        int32_t wXyz = -1, wSt = -1, wRgba = -1, wQ = -1, wUv = -1, wFog = -1;
    };
    struct Prim
    {
        std::array<uint32_t, 3> v{};
        uint8_t n = 0;
        uint32_t fbp = 0;
        uint64_t stateRaw = 0;      // draw state without the frame buffer's address
        uint64_t looseRaw = 0;      // the same without the texture's and CLUT's addresses
        uint64_t sig = 0;           // texture coordinates (or colours) of the vertices
        uint64_t state = 0;         // stateRaw + the buffer: "displayed" (they alternate) or its address (Finalize)
        uint64_t key = 0;           // state + sig
        uint64_t looseKey = 0;      // looseRaw + the buffer + sig
        float cx = 0, cy = 0, extent = 0, area = 0;
    };
    struct Segment
    {
        std::vector<uint8_t> bytes;
        std::vector<WriteRef> writes;
        std::vector<Vertex> verts;
        std::vector<Prim> prims;
        int32_t buffer = -1;        // FBP of the displayed buffer it draws into, -1 none yet
        std::array<uint64_t, 0x63> start{};
        std::array<uint8_t, 0x63> startKnown{};
        std::array<uint8_t, 0x63> written{};
        std::array<uint8_t, 0x63> readFirst{}; // read before the segment wrote it (transfer registers)
        bool readback = false;
        bool mixed = false;         // a tag drew into two displayed buffers
        bool unknownState = false;  // a register it writes was never seen before it
        int32_t unknownReg = -1;
        bool continuation = false;  // part of it was already sent
        uint32_t tags = 0;
    };

    // Parser of one tag into the open segment, with the register shadow.
    size_t Consume(const uint8_t *data, size_t bytes);
    bool ParseTag(const uint8_t *tag, size_t avail, size_t &size);
    void WriteReg(uint8_t addr, uint64_t value, int32_t write, Segment &seg);
    void PushVertex(Segment &seg, bool kick);
    void DrawPrim(Segment &seg, const uint32_t *vi, uint8_t n);
    uint64_t StateKey(Segment &seg, uint64_t &loose) const;

    void StartSegment(bool fromTagStart);
    void SplitTail();
    void Finalize(Segment &seg) const;
    void Emit(Segment &seg, bool real);
    void EmitHeldBefore(size_t index);
    void ShowFrame(Segment &seg, const VSyncRegs &regs, const float *ts, uint32_t count);
    void Match(const Segment &prev, const Segment &cur, std::vector<int32_t> &pair, FrameStats &stats) const;
    // The reference matcher (before D3: every primitive through the key table), for GIF_INTERP_CHECK only.
    void MatchReference(const Segment &prev, const Segment &cur, std::vector<int32_t> &pair) const;
    // The pass with moved vertices into out (its capacity reused from frame to frame): the frame's first pass. It
    // also records the writes whose value depends on t (MovedAgain).
    void Moved(const Segment &prev, const Segment &cur, const std::vector<int32_t> &pair, float t, uint32_t &patched,
               std::vector<uint8_t> &out) const;
    // A later pass of the same frame: out holds a pass of this frame (Moved's); only the writes recorded as moving are
    // written again. A write whose two vertices are equal gives the same bytes for every t.
    void MovedAgain(const Segment &prev, const Segment &cur, float t, std::vector<uint8_t> &out) const;
    // One write of a vertex at t (out at the write's offset).
    static void PatchWrite(const WriteRef &ref, uint8_t *q, const Vertex &c, const Vertex &p, float t);
    // The reference patch (before D3: every write of every matched vertex), for GIF_INTERP_CHECK only.
    void MovedReference(const Segment &prev, const Segment &cur, const std::vector<int32_t> &pair, float t,
                        uint32_t &patched, std::vector<uint8_t> &out) const;
    // Segments are recycled: their buffers keep their capacity (a frame of a heavy scene is several MB).
    Segment TakeSegment();
    void GiveSegment(Segment &&seg);
    std::vector<uint8_t> RestorePacket(const Segment &seg) const;

    Sink &m_sink;
    Config m_config;
    std::vector<uint8_t> m_pending;     // bytes of an unfinished tag
    std::vector<Segment> m_held;        // complete segments, then the open one (back)
    Segment m_prev;                     // the last shown frame
    bool m_prevValid = false;
    std::array<uint64_t, 0x63> m_regs{};
    std::array<uint8_t, 0x63> m_known{};
    std::vector<uint32_t> m_display;    // FBPs seen in DISPFB
    std::vector<uint32_t> m_targets;    // FBP * 32 of every draw target seen (a texture that is one)
    int32_t m_lastShown = -1;
    uint64_t m_shownCount = 0;
    // Vertex queue (GS drawing environment), as indices into the open segment's vertices; -1: from before it.
    std::array<int64_t, 3> m_queue{};
    uint32_t m_queued = 0;
    uint32_t m_fanFirst = 0;
    Vertex m_cur;                       // current vertex attributes
    // The tag being parsed: where it starts in the open segment, the registers it changed (undo log), the displayed
    // buffers it drew into.
    struct Undo
    {
        uint8_t addr;
        uint8_t known;
        uint64_t value;
    };
    size_t m_tagByte = 0, m_tagWrite = 0, m_tagVert = 0, m_tagPrim = 0;
    std::vector<Undo> m_undo;
    std::array<uint8_t, 0x63> m_tagWritten{};
    std::array<uint8_t, 0x63> m_tagRead{};      // read before the tag wrote it
    int32_t m_tagFirstDisplay = -1;
    bool m_tagMixed = false;
    bool m_tagReadback = false;
    uint32_t m_readbackQwc = 0;
    Segment m_benchPrev;                // the frame shown before m_prev (BenchMatch)
    uint64_t m_stateGen = 1, m_keyGen = 0, m_key = 0, m_keyLoose = 0; // StateKey cache: draw state unchanged
    // Key -> primitives in draw order, open addressing (no allocation per key; reused from frame to frame).
    struct Fifo
    {
        std::vector<uint64_t> key;
        std::vector<int32_t> head, tail, next;
        std::vector<uint8_t> occupied;
        size_t mask = 0;
        void Reset(size_t items);
        size_t Slot(uint64_t k) const;
        void Push(uint64_t k, uint32_t index);
        int32_t Peek(uint64_t k) const;
        int32_t Pop(uint64_t k);
        bool Has(uint64_t k) const { return occupied[Slot(k)] != 0; } // pushed this round (maybe all popped)
        // The entry among the first `window` of the key with the lowest score(index) at most limit, removed; -1 none.
        // skip (optional): entries marked there were taken outside the table; they are unlinked on the way and not
        // counted in the window, so the result is the one of a table they were removed from.
        template <typename Score>
        int32_t Take(uint64_t k, uint32_t window, float limit, Score score, const uint8_t *skip = nullptr);
    };
    mutable Fifo m_byKey, m_byState;
    // Match: keys of the previous frame's primitives behind the in-order cursor that are not taken, with their count.
    struct KeyCount
    {
        std::vector<uint64_t> key;
        std::vector<uint32_t> count;
        std::vector<uint8_t> occupied;
        size_t mask = 0;
        void Reset(size_t items);
        uint32_t &At(uint64_t k); // inserted with 0 if new
        uint32_t Get(uint64_t k) const;
    };
    mutable KeyCount m_behind;
    // The last frame's in-order hits were under a quarter (a moving camera): the table alone, every 8th frame tried again.
    mutable bool m_orderPoor = false;
    mutable uint32_t m_orderRetry = 0;
    // MovedAgain: the writes of the frame's first pass whose value depends on t (write, current and previous vertex).
    struct MovingWrite
    {
        uint32_t write, cur, prev;
    };
    mutable std::vector<MovingWrite> m_moving;
    mutable std::vector<uint8_t> m_used;
    mutable std::vector<uint8_t> m_done;          // Moved: writes patched
    std::vector<int32_t> m_pair;                  // ShowFrame: the previous frame's primitive of each one
    std::vector<std::vector<uint8_t>> m_passes;   // ShowFrame: the in-between passes
    std::vector<Segment> m_spare;                 // emptied buffers of shown and flushed segments, for the next ones
                                                  // (at most kSpareSegments: bounded)
    static constexpr size_t kSpareSegments = 4u;
    size_t m_lastBytes = 0, m_lastWrites = 0, m_lastVerts = 0, m_lastPrims = 0;
    std::vector<FrameStats> m_frameStats;
    Totals m_totals;
};
} // namespace toa::interp
