// Level B (finding 011, Vulkan native renderer only, default off): the VU1 runs of the field and skinned programs are
// drawn by the vs_vu1 shader from a copy of the VU memory. PS2X_LEVELB=1 is level B itself (mode 4, below); the debug
// modes PS2X_LEVELB_GPU=1|2|3 keep the CPU's VU runs and only mark / redraw them (measurements).
// What the VU thread (vu1_verify.cpp's run observer), the VU1 core (ps2_vu1_core.cpp), the GS front end
// (gs_frontend.cpp) and the native back end (gs_native_backend.cpp) share. Header-only (inline variables): every target
// that includes it links without the other library (render_proto has the render library only).
//   1 mark:   level B runs (the level B rule: a model, ambient light, all vertices in front of the near plane, not a setup
//             run) get their VU memory copied (the qwords vs_vu1 reads) and a begin / end marker in the PATH1 stream
//             (a GIF packet of one A+D write to GS register 0x7F, which every GS ignores); the native back end counts
//             the spans and draws everything as before (the control arm: same VU and GIF cost, no level B draws).
//   2 run:    as 1, and the native back end draws each span with vs_vu1 from the copied VU memory (one draw per run, as
//             level B would) instead of the span's primitives (level A); the CPU still runs the VU program.
//   3 merge:  as 2, and consecutive runs with the same GS state and kind (not two-pass) go into one instanced draw.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

struct GSPrimitiveBatch;

namespace toa_lbgpu
{
    // lbchk-1222: a test output that needs every VU run's packets, or a CPU GS beside the renderer. Level B's runs never reach either, so
    // the recording or the comparison would lack them. The name of the first such knob that is set, or nullptr. Level B does not start then.
    inline const char *needsEveryRun()
    {
        for (const char *name : {"PS2X_GS_RECORD", "PS2X_GS_GIF_CAPTURE", "PS2X_NATIVE_COMPARE"})
            if (const char *v = std::getenv(name); v && *v)
                return name;
        const char *reference = std::getenv("PS2X_NATIVE_REFERENCE");
        return reference && (std::strcmp(reference, "1") == 0 || std::strcmp(reference, "shadow") == 0) ? "PS2X_NATIVE_REFERENCE" : nullptr;
    }
    constexpr uint64_t kBegin = 1ull << 63;
    constexpr uint64_t kMagic = 0x4C42ull << 32;      // in every debug-mode marker (the game writes 0x7F itself)
    constexpr uint64_t kTagMask = 0x7FFFFFFFull << 32; // bits 32-62
    constexpr uint8_t kMarkerReg = 0x7Fu;
    constexpr uint32_t kRuns = 8192u; // ring of copied runs (VU thread writes, GS thread reads); 128 MB
    constexpr uint32_t kMaxRanges = 6u;

    struct Run
    {
        std::atomic<uint32_t> seq{0u}; // 0 while written; the run's sequence number once complete
        uint8_t kind = 0;              // vs_vu1 kind: 0 field, 1 skinned, 2 two-pass, 3 field with scrolling S, T, 4 field drawn twice
        uint8_t ranges = 0;
        bool cut = false;              // a vertex behind the camera: drawn by vs_vu1_cut
        uint16_t lo[kMaxRanges] = {}, hi[kMaxRanges] = {}; // qword ranges copied, [lo, hi)
        uint32_t top = 0, itop = 0;
        uint32_t qwords = 0;           // sum of the ranges
        alignas(64) uint8_t mem[0x4000];
    };

    // The kinds that draw their batch twice, the second pass with the vertices' other S, T and the state of a second A+D packet: 2 (0x2768) and
    // 4 (lb581-1225, entry 0x36F0: the field program's light list; a third of the VU thread's time in one part of Grand Chokmah, map 581).
    constexpr bool twoPass(uint32_t kind) { return kind == 2u || kind == 4u; }
    // The strip's visible side, PipelineKey::cull. Kind 4's program (0x3FF.x = 11) tests which way each triangle turns and leaves out one
    // side; 0x3FF.z says which: 0x20 keeps the clockwise ones, 0 the others. sidesKnown: the words are the ones read in the program.
    inline uint32_t word(const uint8_t *mem, uint32_t qword, uint32_t part)
    {
        uint32_t v;
        std::memcpy(&v, mem + qword * 16u + part * 4u, 4);
        return v;
    }
    inline uint8_t cullOf(uint32_t kind, const uint8_t *mem) { return kind != 4u ? 0u : word(mem, 0x3FFu, 2u) != 0u ? 1u : 2u; }
    inline bool sidesKnown(const uint8_t *mem)
    {
        const uint32_t side = word(mem, 0x3FFu, 2u);
        return word(mem, 0x3FFu, 0u) == 11u && (side == 0u || side == 0x20u);
    }
    // PS2X_LEVELB_FIELD2=0 (test): kind 4's runs stay on the CPU, as before.
    inline bool fieldTwice()
    {
        static const bool on = []
        {
            const char *v = std::getenv("PS2X_LEVELB_FIELD2");
            return !v || std::strcmp(v, "0") != 0;
        }();
        return on;
    }

    // nearcut-1225: a run with a vertex behind the camera is cut by the vertex shader, the way the program's clipper does it. PS2X_LEVELB_NEAR=0 (test):
    // on the CPU, as before. Only for kinds 0 and 4 (the ones checked against the CPU), for runs that go through the program's strip clipper (0x3FF.x bits 1 and 3 without 2), and only on a device that has
    // the shader (g_cutReady: Vulkan).
    constexpr uint32_t kCutVertices = 21u; // for one triangle of the strip (vu1_clip.hlsli VP_CUT_VERTICES)
    inline std::atomic<bool> g_cutReady{false};
    inline std::atomic<bool> g_boxCut{false}; // guardbox-1226: runs that leave the clip box are cut too (a fight at 60: field60.cpp levelBFightTick)
    inline bool nearCut()
    {
        static const bool on = []
        {
            const char *v = std::getenv("PS2X_LEVELB_NEAR");
            return !v || std::strcmp(v, "0") != 0;
        }();
        return on;
    }
    inline bool cutTakes(const uint8_t *mem, uint8_t kind, uint32_t itop)
    {
        return nearCut() && (kind == 0u || kind == 4u) && itop >= 3u && itop <= 256u && (word(mem, 0x3FFu, 0u) & 14u) == 10u && g_cutReady.load(std::memory_order_relaxed);
    }

    inline int g_mode = 0;                          // 0 off, 1 mark, 2 run, 3 merge, 4 level B (set once, before the observer starts)
    // Reads PS2X_LEVELB / PS2X_LEVELB_GPU and starts the chosen mode (the VU side, src/render/vu1/vu1_levelb.inc). main()
    // calls it once, after its toa.ini knob list and before the game threads start; without the call level B stays off.
    void start();
    inline Run *g_runs = nullptr;                   // kRuns entries, made by the VU side when a mode is on
    // The native back end's, called by every GS front end for a 0x7F write. tpl: for a level B begin / pass marker
    // (mode 4), the draw batch the front end would build now (its GS state: PRIM, TEX0, ALPHA, ...), else null. True
    // when the back end took the marker on its own thread (the front end then sets its display source from tpl).
    using MarkHook = bool (*)(uint64_t value, const ::GSPrimitiveBatch *tpl);
    inline std::atomic<MarkHook> g_markHook{nullptr};

    // Mode 4 (PS2X_LEVELB=1): the VU program of a level B run is not executed; the VU side puts the
    // run's copied VU memory in the ring and a begin marker (+ a pass marker between the two passes of kind 2) and an
    // end marker in the PATH1 stream, and the native back end draws the run with vs_vu1 at the begin / pass marker.
    constexpr uint64_t kRealMagic = 0x4C52ull << 32;   // bits 32-47
    constexpr uint64_t kRealMask = 0xFFFFull << 32;
    constexpr uint32_t kRealEnd = 0u, kRealBegin = 1u, kRealPass = 2u, kRealHello = 3u; // bits 48-49
    constexpr uint64_t realMarker(uint32_t type, uint32_t seq) { return kRealMagic | (static_cast<uint64_t>(type) << 48) | seq; }
    constexpr bool isReal(uint64_t value) { return (value & (kRealMask | (0x3FFFull << 50))) == kRealMagic; }
    constexpr uint32_t realType(uint64_t value) { return static_cast<uint32_t>(value >> 48) & 3u; }
    // The VU1 core's hand-off for one run (ps2_vu1_core.cpp, its VU thread): set by the observer at phase 0.
    struct VuSkip
    {
        uint64_t cycleStart = 0; // the core's cycle counter before the run
        uint64_t cycles = 0;     // take: the run's cycle count
        uint32_t endPc = 0;      // take: the pc after the run
        bool take = false;       // phase 0 -> core: do not run the program (then phase 3)
        bool capture = false;    // phase 0 -> core: keep the run's XGKICK packets (forwarded as always)
        bool exact = false;      // take, debug: cycles and endPc from a throwaway CPU run of a copy (packets dropped)
        const std::vector<std::vector<uint8_t>> *packets = nullptr; // core -> phase 1 / 2: the kept packets
    };
    inline thread_local VuSkip t_skip;
    // heavy-1222 (PS2X_LEVELB_AT60=1, by hand; from gscost-1219 lever 3): level B at 60, where the front end that
    // sees the markers is the EE side's, not on the GS thread (no frame-rate wrapper, or the wrapper with its cooked stream,
    // PS2X_FRAME_RATE_COOKED60=1). It sends each real marker in order as a batch through its back end's queue:
    // vertexCount kMarkBatch, the marker value in vertices[0].z's bits, vertices[1].z 1 when the batch's state is the begin /
    // pass template. The native back end takes it on the GS thread as the inner front end's marker. g_markBatches: set by
    // the native back end (Vulkan, mode 4) when the knob is on.
    inline std::atomic<bool> g_markBatches{false};
    // tat302-1222, PS2X_LEVELB_AT60=auto: level B starts, but takes runs only while g_take is set. The field60 guard sets it (src/field60.cpp
    // levelBTick): only in the field and only where the GPU has room. The VU thread reads it before each run; a field may hold runs of both
    // kinds, as it always does (setup runs, a 2nd light, a full ring stay on the CPU).
    inline std::atomic<bool> g_take{true};
    inline bool autoAsked()
    {
        const char *at60 = std::getenv("PS2X_LEVELB_AT60");
        return at60 && std::strcmp(at60, "auto") == 0;
    }
    // The knobs and the rate say so: PS2X_FRAME_RATE at most 60 (unset = 60; "unlocked" is above) and PS2X_LEVELB_AT60=1 or auto, or
    // PS2X_LEVELB=1 with PS2X_LEVELB_AT60 unset (set by hand, 1 means on at every rate). Never next to a needsEveryRun() output.
    inline bool at60Asked()
    {
        const char *on = std::getenv("PS2X_LEVELB_AT60");
        if (!on || !*on)
            on = std::getenv("PS2X_LEVELB");
        const char *rate = std::getenv("PS2X_FRAME_RATE");
        const long hz = rate && *rate ? std::strtol(rate, nullptr, 10) : 60;
        return on && (std::strcmp(on, "1") == 0 || std::strcmp(on, "auto") == 0) && hz > 0 && hz <= 60 && !needsEveryRun();
    }
    // cook144-1224: above 60 as well, with the wrapper's cooked stream (PS2X_LEVELB=1 with PS2X_FRAME_RATE_COOKED60=1, src/main.cpp's default there): the GIF thread
    // builds the batches and the GS thread parses nothing a second time. Raw parts of the stream (the start, a wrapper that takes the raw stream) go as before: the
    // inner front end sees their markers. PS2X_LEVELB_COOKED=0: the raw stream above 60, as before.
    inline bool cookedAbove60()
    {
        const char *on = std::getenv("PS2X_LEVELB_COOKED");
        return !on || std::strcmp(on, "0") != 0;
    }
    inline bool markBatchesAsked()
    {
        if (at60Asked())
            return true;
        const char *on = std::getenv("PS2X_LEVELB"), *cooked = std::getenv("PS2X_FRAME_RATE_COOKED60"), *rate = std::getenv("PS2X_FRAME_RATE");
        const long hz = rate && *rate ? std::strtol(rate, nullptr, 10) : 60;
        return on && std::strcmp(on, "1") == 0 && cooked && std::strtol(cooked, nullptr, 10) != 0 && (hz <= 0 || hz > 60) && cookedAbove60() && !needsEveryRun();
    }
    // tat302-1222: the GPU's copies of the runs, 4 MB buffers, about 30 in use at once. Made in the middle of play one picture hung for 77 to 177 ms on a
    // GTX 1650 (the allocator takes blocks of up to 128 MB at once), wherever they were. At 60 they are made at the game's start (gs_native_backend.cpp),
    // allocations of their own so a later one is small, in normal RAM: the card's CPU-visible window is only 256 MB there. PS2X_LEVELB_BUFFERS_RAM=0 / 1:
    // test. Above 60 as before.
    inline bool buffersInRam()
    {
        static const bool ram = []
        {
            const char *v = std::getenv("PS2X_LEVELB_BUFFERS_RAM");
            return v && *v ? std::strcmp(v, "0") != 0 : at60Asked();
        }();
        return ram;
    }
    constexpr uint32_t kBufferBytes = 256u * 0x4000u;
    constexpr uint32_t kWarmBuffers = 32u;
    inline std::atomic<bool> g_buffersMade{false}; // all kWarmBuffers are there: the field60 guard may open level B (PS2X_LEVELB_AT60=auto)
    // Level B's pipelines, made at their first use (GS thread): how many, microseconds in all, the longest.
    inline std::atomic<uint32_t> g_pipes{0u}, g_pipesUs{0u}, g_pipeMaxUs{0u};
    constexpr uint8_t kMarkBatch = 0xFFu;
    template <class Batch>
    inline void packMark(Batch &b, uint64_t value, bool tpl)
    {
        static_assert(sizeof(b.vertices[0].z) == sizeof(value), "the marker value travels in a vertex's z");
        b.vertexCount = kMarkBatch;
        std::memcpy(&b.vertices[0].z, &value, sizeof(value));
        b.vertices[1].z = tpl ? 1.0 : 0.0;
    }
    template <class Batch>
    inline uint64_t markValue(const Batch &b)
    {
        uint64_t value = 0;
        std::memcpy(&value, &b.vertices[0].z, sizeof(value));
        return value;
    }
    inline std::atomic<bool> g_ready{false};        // the back end draws real markers (set at its first one)
    inline std::atomic<uint32_t> g_consumed{0u};    // the last ring seq the back end took (begin marker)
    inline std::atomic<uint64_t> g_lost{0u};        // runs skipped on the VU side that the back end never drew
    inline thread_local bool t_native = false;      // true on the native back end's batch thread (set by its Submit)
    // The VU side's mode 4 counts (any thread; the back end prints them per [lbgpu] window, per field).
    struct VuCounters
    {
        std::atomic<uint64_t> runs{0u};       // VU1 runs seen (16 KB images)
        std::atomic<uint64_t> candidates{0u}; // level B by the level B rule
        std::atomic<uint64_t> taken{0u};      // skipped on the VU, drawn by the back end
        std::atomic<uint64_t> lights{0u}, morphs{0u}; // kept on level A: a 2nd light entry, a morph
        std::atomic<uint64_t> otherEntry{0u}, bigItop{0u}; // kept on A: not the image's main entry, ITOP 0 or above 256
        std::atomic<uint64_t> notReady{0u}, pressure{0u}, tableFull{0u}, badKey{0u}; // kept on A: back end not drawing yet, ring full, key table full, key failed a check
        std::atomic<uint64_t> checked{0u};    // candidate runs checked on the CPU (a key's first, every kRecheck-th)
        std::atomic<uint64_t> noKick{0u}, inPlace{0u}; // of them: kicked nothing (off screen), wrote their input block
        std::atomic<uint64_t> fails[3] = {};  // checks failed: end pc / vi15, kick packets, cycle budget
        std::atomic<uint64_t> checkedCycles{0u}, estimateCycles{0u}, estimateError{0u}; // checked runs after a key's first: their cycles, the estimate, |difference|
        std::atomic<uint64_t> cuts{0u};       // of the taken ones: with a vertex behind the camera, drawn cut there
        std::atomic<uint64_t> away{0u}, awayWrong{0u}; // of the taken ones: nothing of it in the picture, not drawn; checked ones where that was wrong
        std::atomic<uint64_t> gated{0u};      // runs seen while g_take was off (all on the CPU)
        std::atomic<uint64_t> hello{0u};      // hello markers sent while the back end was not ready
        std::atomic<uint32_t> ahead{0u};      // the most runs in the ring that the back end had not taken yet
    };
    inline VuCounters g_vu;

    // The native back end's counters (its GS thread only; the renderer adds overrun, uploadBytes and chunks).
    struct GsCounters
    {
        uint64_t spans = 0, spansEmpty = 0, unclosed = 0, mismatch = 0, overrun = 0, spanBatches = 0, dropped = 0, foreign = 0,
                 fallbackBatches = 0, runsDrawn = 0, draws = 0, merged = 0, uploadBytes = 0, chunks = 0, gameMarks = 0,
                 bufCreated = 0, bufReused = 0; // VU buffer chunks new / from the pool (vk_device.cpp)
    };
    inline GsCounters g_gs;
    inline std::atomic<uint64_t> g_foreignMarks{0u};// marker writes on other threads (other front ends: ignored)

    // Flight GPU times (the Vulkan device's timestamps: PS2X_WARP_STAMPS=1), from any thread, only with a mode on
    // (g_mode > 0); the native back end prints the raw values (us) as [lbflight] lines once a second. Knob off: no call.
    inline std::mutex g_flightLock;
    inline std::vector<uint32_t> g_flights;
    inline void noteFlight(uint64_t ns)
    {
        const std::lock_guard<std::mutex> lock(g_flightLock);
        if (g_flights.size() < 65536u) // bounded: nobody took them (no native back end)
            g_flights.push_back(static_cast<uint32_t>(std::min<uint64_t>(ns / 1000u, 0xFFFFFFFFu)));
    }
    inline size_t takeFlights(std::vector<uint32_t> &out)
    {
        out.clear();
        const std::lock_guard<std::mutex> lock(g_flightLock);
        out.swap(g_flights);
        return out.size();
    }
}
