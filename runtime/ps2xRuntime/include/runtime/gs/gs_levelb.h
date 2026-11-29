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
#include <mutex>
#include <vector>

struct GSPrimitiveBatch;

namespace toa_lbgpu
{
    constexpr uint64_t kBegin = 1ull << 63;
    constexpr uint64_t kMagic = 0x4C42ull << 32;      // in every debug-mode marker (the game writes 0x7F itself)
    constexpr uint64_t kTagMask = 0x7FFFFFFFull << 32; // bits 32-62
    constexpr uint8_t kMarkerReg = 0x7Fu;
    constexpr uint32_t kRuns = 8192u; // ring of copied runs (VU thread writes, GS thread reads); 128 MB
    constexpr uint32_t kMaxRanges = 6u;

    struct Run
    {
        std::atomic<uint32_t> seq{0u}; // 0 while written; the run's sequence number once complete
        uint8_t kind = 0;              // vs_vu1 kind: 0 field, 1 skinned, 2 two-pass, 3 field with scrolling S, T
        uint8_t ranges = 0;
        uint16_t lo[kMaxRanges] = {}, hi[kMaxRanges] = {}; // qword ranges copied, [lo, hi)
        uint32_t top = 0, itop = 0;
        uint32_t qwords = 0;           // sum of the ranges
        alignas(64) uint8_t mem[0x4000];
    };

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
        std::atomic<uint64_t> hello{0u};      // hello markers sent while the back end was not ready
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
