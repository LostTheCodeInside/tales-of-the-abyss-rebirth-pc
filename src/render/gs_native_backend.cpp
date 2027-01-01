#include "runtime/gs/gs_live_backend.h"
#include "gs_native_backend.h"

#include "gs_memory.h"
#include "gs_native_frame_rate.h"
#include "live_knobs.h"
#include "gs_renderer.h"
#include "runtime/gs/gs_levelb.h"
#include "runtime/gs/gs_flip_hold.h"
#include "runtime/ps2_fast_forward.h"
#include "native_frame_timing.h"
#include "native_present.h"
#include "warp_ring_hold.h"
#include "warp_show_link.h" // boss-delay-1217: warpShowSkips
#include "png_write.h"
#include "render_device.h"
#include "movie_upscale.h" // PS2X_MOVIE_UPSCALE (anime4k-build-1219)
#include "render_thread.h"
#include "submit_adapt.h"
#include "thread_cpu.h"

#include "runtime/gs/gs_backend_state.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_threaded_backend.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdarg>
#include <filesystem>
#include <mutex>
#include <map>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

// The C++ build of level B's camera cut (vu1/vu1_clip.hlsli), for PS2X_LEVELB_GPU_CHECK (gs_native_levelb_check.inc): one VU memory, window 0.
#include <bit>
namespace toa_vuclip
{
    struct uint4;
    inline thread_local const uint8_t *t_mem = nullptr;
    uint4 load(uint32_t qword);
}
#define VP_LOAD(address) load(address)
namespace toa_vuclip
{
#include "vu1/vu1_clip.hlsli"
    inline uint4 load(uint32_t qword)
    {
        uint32_t v[4];
        std::memcpy(v, t_mem + (qword & 0x3FFu) * 16u, 16);
        return uint4(v[0], v[1], v[2], v[3]);
    }
}
#undef VP_LOAD

namespace
{
    // A cutscene skip drops the draws here too: above 60 fps the raw stream passes the threaded queue's own drop.
    // TOA_CUTSCENE_SKIP_RAWDROP=0 (tests): only the queue drops.
    bool dropForSkip()
    {
        static const bool on = []
        {
            const char *v = std::getenv("TOA_CUTSCENE_SKIP_RAWDROP");
            return !(v && *v == '0');
        }();
        return on && ps2x::ff::discardDraws();
    }

    // nft-warp (PS2X_WARP_STAMPS=1), in the periodic report of the native back end (so it needs no PS2X_NATIVE_FRAME_TIMING):
    //  - the GS thread's CPU ms per field since the last report (the frame-rate wrapper prints the same line itself above 60 fps);
    //  - without the wrapper (60 fps, PS2X_FRAME_RATE unset: the baseline arm) the same "[gs] native GPU stamps, ms per flight" line as
    //    the wrapper's, from the global counters, since the last line.
    void appendWarpStampsBaseline(std::string &out, uint64_t fields, int64_t cpuNow)
    {
        static const bool on = [] { const char *v = std::getenv("PS2X_WARP_STAMPS"); return v && *v == '1'; }();
        if (!on || toa::render::nativeFrameRate() > 60u || toa::render::fieldBetweenArmed60())
            return;
        char buf[160];
        static int64_t cpuMark = -1;
        static uint64_t fieldMark = 0;
        if (cpuMark >= 0 && cpuNow >= 0 && fields > fieldMark)
        {
            const double ms = toa::render::threadCpuMs(cpuMark, cpuNow);
            if (ms >= 0.0)
            {
                std::snprintf(buf, sizeof buf, "[gs] native GS thread CPU: %.3f ms per field over %llu fields (no frame-rate wrapper)\n", ms / static_cast<double>(fields - fieldMark),
                              static_cast<unsigned long long>(fields - fieldMark));
                out += buf;
            }
        }
        cpuMark = cpuNow;
        fieldMark = fields;
        toa::render::NativeGpuTiming &g = toa::render::nativeGpuTiming();
        if (g.state.load(std::memory_order_relaxed) != 1)
            return;
        static uint64_t fcPrev = 0, kindPrev[16] = {}, warpPrev[8] = {};
        static const char *const kName[14] = {"other", "scope", "store", "load", "decode", "batchcopies", "batchdecodes", "gswrite",
                                              "gsread", "copy", "writetarget", "readback", "merge", "settle"};
        static const char *const wName[5] = {"merge", "luma", "flow1", "flow2", "filter"};
        const uint64_t fc = g.flightCount.load(std::memory_order_relaxed);
        const uint64_t dfc = fc - fcPrev;
        fcPrev = fc;
        if (!dfc)
            return;
        std::string line = "[gs] native GPU stamps, ms per flight over " + std::to_string(dfc) + " flights:";
        for (int k = 0; k < 14; ++k)
        {
            const uint64_t ns = g.kindNs[k].load(std::memory_order_relaxed);
            if (ns > kindPrev[k] + 1000u)
            {
                std::snprintf(buf, sizeof buf, " %s %.2f", kName[k], static_cast<double>(ns - kindPrev[k]) * 1e-6 / static_cast<double>(dfc));
                line += buf;
            }
            kindPrev[k] = ns;
        }
        const uint64_t st = g.kindNs[toa::render::NativeGpuTiming::kGpuKindStart].load(std::memory_order_relaxed);
        std::snprintf(buf, sizeof buf, " start %.2f", static_cast<double>(st - kindPrev[15]) * 1e-6 / static_cast<double>(dfc));
        line += buf;
        kindPrev[15] = st;
        line += "; warp keep:";
        for (int k = 0; k < 5; ++k)
        {
            const uint64_t ns = g.warpNs[k].load(std::memory_order_relaxed);
            std::snprintf(buf, sizeof buf, " %s %.2f", wName[k], static_cast<double>(ns - warpPrev[k]) * 1e-6 / static_cast<double>(dfc));
            line += buf;
            warpPrev[k] = ns;
        }
        out += line + " (no warp: the 60 path)\n";
    }
}

namespace toa::render
{
    namespace
    {
        const char *environment(const char *name)
        {
            const char *value = std::getenv(name);
            return value && *value ? value : nullptr;
        }

        // A read circuit of the CRTC (PMODE, DISPFB, DISPLAY), decoded as GSCpuBackend::PresentFromLocalMemory does.
        struct Circuit
        {
            bool enabled = false;
            uint32_t fbp = 0, fbw = 1;
            uint8_t psm = 0;
            uint32_t dbx = 0, dby = 0;
            int32_t dx = 0, dy = 0, dw = 0, dh = 0, hdiv = 1, vdiv = 1;

            bool covers(int32_t rx, int32_t ry) const { return enabled && rx >= dx && rx < dx + dw && ry >= dy && ry < dy + dh; }
        };

        Circuit decodeCircuit(bool enabled, uint64_t dispfb, uint64_t display, bool halfHeightBuffer)
        {
            Circuit c;
            c.fbp = static_cast<uint32_t>(dispfb & 0x1FFu);
            c.fbw = std::max<uint32_t>(1u, static_cast<uint32_t>((dispfb >> 9) & 0x3Fu));
            c.psm = static_cast<uint8_t>((dispfb >> 15) & 0x1Fu);
            c.dbx = static_cast<uint32_t>((dispfb >> 32) & 0x7FFu);
            c.dby = static_cast<uint32_t>((dispfb >> 43) & 0x7FFu);
            c.dx = static_cast<int32_t>(display & 0xFFFu);
            c.dy = static_cast<int32_t>((display >> 12) & 0x7FFu);
            c.hdiv = static_cast<int32_t>((display >> 23) & 0xFu) + 1;
            c.vdiv = (static_cast<int32_t>((display >> 27) & 0x3u) + 1) * (halfHeightBuffer ? 2 : 1);
            c.dw = static_cast<int32_t>((display >> 32) & 0xFFFu) + 1;
            c.dh = static_cast<int32_t>((display >> 44) & 0x7FFu) + 1;
            c.enabled = enabled && display != 0u && c.dw >= c.hdiv && c.dh >= c.vdiv;
            return c;
        }

        // The game's flicker filter: both read circuits show the same frame buffer one line apart (DBY, or DISPLAY's DY by one
        // VDIV) and PMODE blends them 50/50, which softened interlace flicker on a TV and shows here as a vertical double image
        // (3 px at Scale 3). Like PCSX2 GS (PCRTCAntiBlur, on by default) circuit 2 reads circuit 1's lines, so the blend of two
        // equal pictures is the picture; turning circuit 2 off instead would blend with BGCOLOR and darken it. Circuits that
        // show different buffers or places are left alone. PS2X_NATIVE_ANTIBLUR=0 keeps the two lines (test A/B only).
        void removeFlickerFilter(Circuit (&c)[2])
        {
            static const bool on = []
            {
                const char *v = environment("PS2X_NATIVE_ANTIBLUR");
                const bool off = v && *v == '0';
                std::fprintf(stderr, "[gs] native anti-blur: %s\n", off ? "off (PS2X_NATIVE_ANTIBLUR=0)" : "on");
                return !off;
            }();
            if (!on || !c[0].enabled || !c[1].enabled || c[0].fbp != c[1].fbp || c[0].fbw != c[1].fbw || c[0].psm != c[1].psm ||
                c[0].dbx != c[1].dbx || c[0].dx != c[1].dx)
                return;
            const bool lineApart = (c[0].dy == c[1].dy && (c[0].dby + 1u == c[1].dby || c[1].dby + 1u == c[0].dby)) ||
                                   (c[0].dby == c[1].dby && (c[0].dy - c[1].dy == c[0].vdiv || c[1].dy - c[0].dy == c[0].vdiv));
            if (!lineApart)
                return;
            c[1].dby = c[0].dby;
            c[1].dy = c[0].dy;
        }

        // A displayed pixel as RGBA8 (the CRTC's view of the frame buffer formats).
        uint32_t displayPixel(uint8_t psm, uint32_t raw)
        {
            switch (psm & 0x0Fu)
            {
            case GS_PSM_CT24:
                return (raw & 0x00FFFFFFu) | 0x80000000u;
            case GS_PSM_CT16:
            case GS_PSM_CT16S:
            {
                const uint32_t r = raw & 31u, g = (raw >> 5) & 31u, b = (raw >> 10) & 31u;
                return ((r << 3) | (r >> 2)) | (((g << 3) | (g >> 2)) << 8) | (((b << 3) | (b >> 2)) << 16) |
                       ((raw & 0x8000u) ? 0x80000000u : 0u);
            }
            default:
                return raw;
            }
        }

        bool writePpm(const std::string &path, const PresentationFrame &frame)
        {
            std::FILE *f = std::fopen(path.c_str(), "wb");
            if (!f)
                return false;
            std::fprintf(f, "P6\n%u %u\n255\n", frame.width, frame.height);
            std::vector<uint8_t> rgb(static_cast<size_t>(frame.width) * frame.height * 3u);
            for (size_t i = 0; i < static_cast<size_t>(frame.width) * frame.height; ++i)
                std::memcpy(&rgb[i * 3u], &frame.pixels[i * 4u], 3);
            const bool ok = std::fwrite(rgb.data(), 1, rgb.size(), f) == rgb.size();
            return std::fclose(f) == 0 && ok;
        }

        // dst + (src - dst) * factor / 255 (C division, toward zero; factor <= 255), without the division so the merge
        // loop vectorizes: |x| / 255 = (|x| + 1 + (|x| >> 8)) >> 8 for |x| <= 65025, equal to the division for every
        // src, dst and factor (checked exhaustively); the result stays within 0..255.
        uint32_t blendChannel(uint32_t src, uint32_t dst, uint32_t factor)
        {
            const int32_t x = (static_cast<int32_t>(src) - static_cast<int32_t>(dst)) * static_cast<int32_t>(factor);
            const uint32_t a = static_cast<uint32_t>(x < 0 ? -x : x);
            const int32_t q = static_cast<int32_t>((a + 1u + (a >> 8)) >> 8);
            return static_cast<uint32_t>(static_cast<int32_t>(dst) + (x < 0 ? -q : q));
        }

        // Level A in the game. The port's GS on the CPU (GSCpuBackend) keeps doing all of its work and stays the
        // authority on GS memory: the game's readbacks, local-to-host transfers, VRAM snapshots and save states come
        // from it, so the game runs exactly as with PS2X_GS_RENDERER=nativo. Every batch, CLUT load, transfer and clear
        // also goes to the native renderer (its own copy of GS memory, GSMemory), and Present shows the renderer's
        // frame buffer at PS2X_GS_SCALE through the same read circuits. When the GPU path fails it says why once and
        // the CPU GS's frames are shown from then on.
        class NativeBackend final : public GSRasterBackend, public GSBackendStateAccess, public NativeFrameSink, public GSLiveBackend
        {
        public:
            NativeBackend(std::unique_ptr<Device> device, uint32_t scale, bool exact, bool swRounding, bool gpuTextures, const char *comparePath, bool uploadKnobsDefault)
                : m_device(std::move(device)), m_renderer(std::make_unique<GSRenderer>(*m_device, m_memory, scale))
            {
                m_renderer->setExact(exact);
                m_renderer->setSoftwareRounding(swRounding);
                m_renderer->setGpuTextures(gpuTextures);
                // PS2X_NATIVE_GPU_MEMORY=0: GS memory stays on the CPU only (targets read back into it, textures
                // decoded on the CPU), as before the GPU copy of GS memory (B5).
                if (const char *mirror = environment("PS2X_NATIVE_GPU_MEMORY"))
                    m_renderer->setGpuMemory(*mirror != '0');
                // PS2X_NATIVE_MASKED_WRITE (s4g; on by default since n4-1, =0 off): writes through GS memory into
                // pages the GPU drew are merged into the GPU's copy under a per-bit mask instead of reading those pages
                // back first. The renderer's own default stays off (render_proto).
                const char *masked = environment("PS2X_NATIVE_MASKED_WRITE");
                m_renderer->setMaskedWrite(!masked || *masked != '0');
                // n4-b b8: PS2X_NATIVE_MERGE_TOUCHED=0 merges every masked page before each pass, upload or decode (A/B).
                if (const char *touched = environment("PS2X_NATIVE_MERGE_TOUCHED"))
                    m_renderer->setMergeTouched(*touched != '0');
                // n4-b b6: PS2X_NATIVE_SAME_WRITES=0 counts every write through GS memory as a change, as before (A/B).
                if (const char *same = environment("PS2X_NATIVE_SAME_WRITES"))
                    m_renderer->setSameWrites(*same != '0');
                // n5-1 / n6-1 / n6-2 / n5-2 (on by default on native-vk since nftr0e-1120, off on native-dx12; =0 turns one off,
                // =1 on): FAST_UPLOAD stores host-to-local uploads of CT32/CT16/CT16S/T8/T8H/T4/T4HL/T4HH in runs per format
                // instead of a write per pixel; UPLOAD_SPAN (acts with FAST_UPLOAD) takes one address per group of a block
                // row's pixels in that loop; CLUT_PAGES keeps CLUT loads with the versions of their source pages (a repeat
                // load from unchanged pages takes the kept entries and palette hash instead of reading GS memory);
                // PALETTE_CACHE caches palette hashes per CLUT version, and a CLUT load that changes no entry does not end the
                // open draw. Same GS memory, same pictures (nr_proof bit-exact).
                const auto uploadKnob = [uploadKnobsDefault](const char *name) {
                    const char *v = environment(name);
                    return v ? *v != '0' : uploadKnobsDefault;
                };
                m_renderer->setFastUpload(uploadKnob("PS2X_NATIVE_FAST_UPLOAD"));
                if (const char *blocks = std::getenv("PS2X_NATIVE_UPLOAD_BLOCKS")) // upload-1224: on; =0 a pixel at a time, as before
                    m_renderer->setUploadBlocks(*blocks != '0');
                m_renderer->setUploadSpan(uploadKnob("PS2X_NATIVE_UPLOAD_SPAN"));
                m_renderer->setClutPages(uploadKnob("PS2X_NATIVE_CLUT_PAGES"));
                m_renderer->setPaletteCache(uploadKnob("PS2X_NATIVE_PALETTE_CACHE"));
                // n4-b b7: PS2X_NATIVE_TEXEL_SOURCES=0 makes a texture from one target at most, decoding all of it (A/B).
                if (const char *sources = environment("PS2X_NATIVE_TEXEL_SOURCES"))
                    m_renderer->setTexelSources(*sources != '0');
                // PS2X_NATIVE_FEEDBACK_SOURCE=0 decodes the texture of a draw that reads its own colour target from GS memory
                // (1x) when another target has drawn pages under it, as before (A/B).
                if (const char *feedback = environment("PS2X_NATIVE_FEEDBACK_SOURCE"))
                    m_renderer->setFeedbackSource(*feedback != '0');
                // n4-2: PS2X_NATIVE_CLUT_CPU=0 reads the pages of every CLUT load back as before (A/B; acts with
                // masked writes only); =verify also reads the GPU's copy of them into a buffer of its own and counts
                // the loads whose texels differ there (the report's "mismatches": must stay 0; as slow as =0).
                if (const char *clut = environment("PS2X_NATIVE_CLUT_CPU"))
                    m_renderer->setClutFromCpu(*clut != '0', *clut == 'v');
                // n4-b: PS2X_NATIVE_FEEDBACK_RUNS=0 makes every primitive of a draw that reads its own target its own draw
                // with a new copy of the texture, as before (A/B).
                const char *ownPixel = environment("PS2X_NATIVE_OWN_PIXEL"); // engeve-save-1222; 0 = such draws read a copy, as before
                m_renderer->setOwnPixel(!ownPixel || *ownPixel != '0');
                const char *fastClear = environment("PS2X_NATIVE_FAST_CLEAR"); // engeve-save-1222; 0 = the game's clearing strips are drawn, as before
                m_renderer->setFastClear(!fastClear || *fastClear != '0');
                const char *depthMask = environment("PS2X_NATIVE_DEPTH_MASK"); // depth-mask-1223; 0 = the depth of field's mask sprite by sprite, as before
                m_renderer->setDepthMask(!depthMask || *depthMask != '0');
                if (const char *shadows = environment("PS2X_NATIVE_SHADOWS"); !shadows || std::strcmp(shadows, "0") != 0)
                    std::fprintf(stderr, "[gs] native shadows: %s\n", m_device->shadowSupported() && m_renderer->warmShadow() ? "ready" : "not available, the game's own stay");
                if (const char *runs = environment("PS2X_NATIVE_FEEDBACK_RUNS"))
                    m_renderer->setFeedbackRuns(*runs != '0');
                // n4-b: PS2X_NATIVE_SCOPE_DEFER=0 records every draw at once and ends the render scope before every
                // device op, as before (A/B).
                const char *defer = environment("PS2X_NATIVE_SCOPE_DEFER");
                if (defer)
                    m_renderer->setScopeDefer(*defer != '0');
                const char *pieces = environment("PS2X_NATIVE_SUBMIT_CHUNK_MS"), *adapt = environment("PS2X_NATIVE_SUBMIT_ADAPT");
                const SubmitAdaptKnob adaptKnob = submitAdaptKnob(adapt);
                m_adaptOn = adaptKnob.on && defer && *defer == '0' && pieces && std::atof(pieces) > 0.0 && !environment("PS2X_NATIVE_DRAW_TRACE");
                m_adaptFlip = adaptKnob.flip;
                m_adapt.setFull(adaptKnob.full);
                m_device->setSubmitChunks(true);
                if (m_adaptOn)
                {
                    const char *size = environment("PS2X_NATIVE_SUBMIT_ADAPT_MB"); // tests: a buffer's size
                    const uint32_t mb = size ? static_cast<uint32_t>(std::clamp(std::atol(size), 1l, 4095l)) : kSubmitAdaptMb;
                    const auto from = std::chrono::steady_clock::now();
                    m_adaptOn = m_device->warmVertexBuffers(mb << 20u);
                    std::fprintf(stderr, "[gs] native submit adapt: vertex buffers: 3 of %u MB in RAM %s, %.1f ms\n", mb,
                                 m_adaptOn ? "ready" : "not to be had: fields go out in pieces only", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count());
                }
                if (adapt)
                    std::fprintf(stderr, "[gs] native submit adapt: %s (PS2X_NATIVE_SUBMIT_ADAPT=%s)\n",
                                 !m_adaptOn ? "off" : m_adaptFlip ? "changes every few fields (test)" : "on, whole fields while the GS thread is nearly full in a town at 60 ticks", adapt);
                // decode ahead (stable60-1215): on by default, PS2X_NATIVE_DECODE_AHEAD=0 turns it off. It does nothing with scope
                // defer on. PC, Scale 3, 144, field60: GPU 1.6 to 1.8 ms less per real frame in towns, the same picture.
                const char *ahead = environment("PS2X_NATIVE_DECODE_AHEAD");
                const bool aheadOn = !ahead || *ahead != '0';
                m_renderer->setDecodeAhead(aheadOn);
                std::fprintf(stderr, "[gs] native decode ahead: %s\n", aheadOn ? "on" : "off");
                // gsload-1223: sprites wholly outside the picture are not drawn; PS2X_NATIVE_SKIP_OUTSIDE=0: as before.
                const char *outside = environment("PS2X_NATIVE_SKIP_OUTSIDE");
                const bool outsideOn = !outside || *outside != '0';
                m_renderer->setSkipOutside(outsideOn);
                std::fprintf(stderr, "[gs] native skip outside: %s\n", outsideOn ? "on" : "off");
                // PS2X_NATIVE_DRAW_TRACE=<tick> (test, default off): one line per draw of the field that ends at the vsync with that tick (GSPrivRegs::vsyncTick, the EE's count: the same on every machine) with its effect on
                // its target, numbers only (GSRenderer::setDrawTrace). Scope defer is turned off for it: every draw is recorded and read back at once.
                if (const char *trace = environment("PS2X_NATIVE_DRAW_TRACE"))
                    if (*trace)
                    {
                        m_traceField = std::strtoull(trace, nullptr, 10);
                        // PS2X_NATIVE_DRAW_TRACE_FIELDS=<n> (default 1): the trace covers n vsync ticks from the first call at or after the tick. A game
                        // frame's draws reach the GS a field or more away from the EE's vsync that ends it when the EE's timing differs (MTVU, host speed): one
                        // field can hold all of a frame's draws or none, so a window of several fields is what two machines can be compared on (draw_trace_diff.py --align).
                        if (const char *fields = environment("PS2X_NATIVE_DRAW_TRACE_FIELDS"))
                            m_traceFields = std::max<uint32_t>(1u, static_cast<uint32_t>(std::strtoul(fields, nullptr, 10)));
                        m_renderer->setScopeDefer(false);
                        std::fprintf(stderr, "[gs] native: PS2X_NATIVE_DRAW_TRACE=%llu: the draws of that field are read back one by one (scope defer off)\n",
                                     static_cast<unsigned long long>(m_traceField));
                    }
                // n4-b b4: PS2X_NATIVE_Z_JOIN=0 ends the render scope at the first draw with Z on a target whose scope
                // had none, as before (A/B).
                if (const char *join = environment("PS2X_NATIVE_Z_JOIN"))
                    m_renderer->setZJoin(*join != '0');
                // n5-4: PS2X_NATIVE_VERTEX_DIRECT=1 builds each primitive batch's vertices in the render scope's vertex
                // list (no copy per draw; only with scope deferral). Off by default.
                if (const char *direct = environment("PS2X_NATIVE_VERTEX_DIRECT"))
                    m_renderer->setVertexDirect(*direct != '0');
                // n5-4 part 2: PS2X_NATIVE_VERTEX_SPAN=1 writes the render scope's vertices straight into device memory
                // (Device::beginVertices; the device draws them where they are, no copy per draw; only with scope
                // deferral). Off by default.
                if (const char *span = environment("PS2X_NATIVE_VERTEX_SPAN"))
                    m_renderer->setVertexSpan(*span != '0');
                // n4-6: PS2X_NATIVE_WAIT_STATS=1 adds a line to each report, the device's submissions and waits per call
                // site and the report's own cost; PS2X_NATIVE_REPORT_SYNC=1 writes the reports on the GS thread, as
                // before n4-6 (A/B).
                if (const char *waits = environment("PS2X_NATIVE_WAIT_STATS"))
                    m_waitStats = *waits == '1';
                if (const char *sync = environment("PS2X_NATIVE_REPORT_SYNC"))
                    m_reportSync = *sync == '1';
                // Debugging: PS2X_NATIVE_DEBUG=<n> logs the first n target events; PS2X_NATIVE_DUMP=<dir> (with
                // PS2X_NATIVE_COMPARE) keeps the first 8 fields under 20 dB as PPM pictures, native and CPU GS, and
                // the latest compared field every 10 (last_native.ppm, last_gs.ppm; a test tool kills the game).
                if (const char *hints = environment("PS2X_NATIVE_HEIGHT_HINTS")) // A/B: 0 = targets start as tall as their draw
                    m_renderer->setHeightHints(*hints != '0');
                const char *addEarly = environment("PS2X_NATIVE_ADD_EARLY"); // addearly-1225; 0 = as before
                m_renderer->setAddEarly(!addEarly || *addEarly != '0');
                std::fprintf(stderr, "[gs] native add early: %s (PS2X_NATIVE_ADD_EARLY)\n", addEarly && *addEarly == '0' ? "off" : "on");
                const char *softLight = environment("PS2X_NATIVE_SOFT_LIGHT"); // hdrest-1231; 0 = as before
                m_renderer->setSoftLight(!softLight || *softLight != '0');
                const char *addBox = environment("PS2X_NATIVE_ADD_BOX"); // addbox-1225; 0 = as before
                const bool boxed = !(addEarly && *addEarly == '0') && !(addBox && *addBox == '0');
                m_renderer->setAddBox(boxed);
                std::fprintf(stderr, "[gs] native add box: %s (PS2X_NATIVE_ADD_BOX)\n", boxed ? "on" : "off");
                const char *lineMode = environment("PS2X_NATIVE_LINES"); // lines-1222; 0 = left out, as before; log = drawn, and each new kind of them logged
                m_renderer->setLines(!lineMode || *lineMode != '0', lineMode && std::strcmp(lineMode, "log") == 0);
                std::fprintf(stderr, "[gs] native lines and points: %s (PS2X_NATIVE_LINES)\n", lineMode && *lineMode == '0' ? "left out" : "drawn");
                const char *onShown = environment("PS2X_NATIVE_DEPTH_ON_SHOWN"); // battle-hitch-1222; 0 = as before
                m_renderer->setDepthOnShown(!onShown || *onShown != '0');
                std::fprintf(stderr, "[gs] native depth on the shown picture: %s (PS2X_NATIVE_DEPTH_ON_SHOWN)\n",
                             onShown && *onShown == '0' ? "a Z buffer is made there, as before" : "a draw that only tests it is drawn without");
                if (const char *lines = environment("PS2X_NATIVE_DEBUG"))
                    m_renderer->setDebug(static_cast<uint32_t>(std::max(0, std::atoi(lines))));
                // PS2X_NATIVE_REFERENCE (finding 011 section 3.19): 0 (the default, B) the renderer is the authority on GS
                // memory: no CPU GS runs unless the GPU path fails; 1 the CPU GS stays the authority and gets every command
                // too (tee); shadow the same, with the renderer's own answers to CPU reads compared. PS2X_NATIVE_COMPARE
                // needs the CPU GS: without PS2X_NATIVE_REFERENCE it means 1, with 0 it is ignored.
                // PS2X_NATIVE_FAIL_AT=<field>: the GPU path fails at that field (tests the CPU GS taking over).
                const char *reference = environment("PS2X_NATIVE_REFERENCE");
                const std::string mode = reference ? reference : (comparePath ? "1" : "0");
                m_shadow = mode == "shadow";
                m_authoritative = mode != "1" && !m_shadow;
                if (reference && mode != "0" && mode != "1" && !m_shadow)
                    std::fprintf(stderr, "[gs] native: PS2X_NATIVE_REFERENCE=%s is not 0, 1 or shadow: 0\n", reference);
                if (const char *failAt = environment("PS2X_NATIVE_FAIL_AT"))
                    m_failAt = std::strtoull(failAt, nullptr, 10);
                if (m_shadow)
                    std::fprintf(stderr, "[gs] native: PS2X_NATIVE_REFERENCE=shadow, CPU reads of GS memory answered twice and compared\n");
                else if (m_authoritative)
                {
                    std::fprintf(stderr, "[gs] native: the renderer is the authority on GS memory (no CPU GS; PS2X_NATIVE_REFERENCE=1 for one)\n");
                    if (comparePath)
                        std::fprintf(stderr, "[gs] native: PS2X_NATIVE_COMPARE needs the CPU GS: ignored with PS2X_NATIVE_REFERENCE=0\n");
                    comparePath = nullptr;
                }
                else
                    std::fprintf(stderr, "[gs] native: the CPU GS stays the authority on GS memory (PS2X_NATIVE_REFERENCE=1%s)\n",
                                 reference ? "" : ", for PS2X_NATIVE_COMPARE");
                // PS2X_NATIVE_DUMP=<dir> (made if missing): the first field and every 10th as last_native.ppm (last.txt: which
                // field); with PS2X_NATIVE_COMPARE and the CPU GS (PS2X_NATIVE_REFERENCE=1) also last_gs.ppm and the first
                // 8 fields under 20 dB as field<n>_native.ppm / _gs.ppm.
                if (const char *wd = environment("PS2X_WARP_DUMP"); wd && *wd)
                {
                    std::error_code ec;
                    std::filesystem::create_directories(wd, ec);
                    if (!ec)
                        m_warpDump = wd;
                }
                if (const char *dump = environment("PS2X_NATIVE_DUMP"))
                {
                    std::error_code error;
                    std::filesystem::create_directories(std::filesystem::path(dump), error);
                    if (error)
                        std::fprintf(stderr, "[gs] native: PS2X_NATIVE_DUMP=%s: the folder cannot be made (%s), no dump\n", dump,
                                     error.message().c_str());
                    else
                    {
                        m_dump = dump;
                        if (const char *all = environment("PS2X_NATIVE_DUMP_ALL"))
                            m_dumpAll = static_cast<uint32_t>(std::min(std::strtoul(all, nullptr, 10), 2000ul));
                        std::fprintf(stderr, "[gs] native: PS2X_NATIVE_DUMP=%s: the first field and every 10th after it (last_native.ppm%s)\n", dump,
                                     comparePath ? ", last_gs.ppm, fields under 20 dB" : "; the CPU GS's too with PS2X_NATIVE_COMPARE and PS2X_NATIVE_REFERENCE=1");
                    }
                }
                // n3 S5a: PS2X_SCREENSHOT_DIR + PS2X_SCREENSHOT_FIELDS (vsync ticks, comma list) as with raylib's window,
                // while this back end presents on the host window itself (else the main loop saves them): the merged
                // picture of the first real field at or past each tick, at the output scale (no window fit, no OSD), as
                // field-<tick>.png with that field's tick. A debug knob: the PNG is written on the GS worker, synchronously,
                // so each shot stalls that field's present.
                if (const char *shots = environment("PS2X_SCREENSHOT_DIR"))
                {
                    if (const char *fields = environment("PS2X_SCREENSHOT_FIELDS"))
                    {
                        const std::string list = fields;
                        for (size_t at = 0; at <= list.size();)
                        {
                            const size_t comma = std::min(list.find(',', at), list.size());
                            if (comma > at) // as the main loop's getline: no empty value after a last comma
                                m_shotFields.push_back(std::strtoull(list.substr(at, comma - at).c_str(), nullptr, 10));
                            at = comma + 1;
                        }
                        std::sort(m_shotFields.rbegin(), m_shotFields.rend()); // the next one last
                    }
                    std::error_code error;
                    std::filesystem::create_directories(std::filesystem::path(shots), error);
                    if (error)
                    {
                        std::fprintf(stderr, "[gs] native: PS2X_SCREENSHOT_DIR=%s: the folder cannot be made (%s), no screenshots\n",
                                     shots, error.message().c_str());
                        m_shotFields.clear();
                    }
                    else
                        m_shotDir = shots; // said at the first attach (AttachPresentWindow): else the main loop saves them
                }
                if (comparePath && !(m_compare = std::fopen(comparePath, "w")))
                    std::fprintf(stderr, "[gs] PS2X_NATIVE_COMPARE: cannot write %s\n", comparePath);
                if (m_compare && environment("PS2X_NATIVE_COMPARE_GPU") && *environment("PS2X_NATIVE_COMPARE_GPU") == '1')
                {
                    m_compareGpu = true;
                    std::fprintf(stderr, "[gs] native: PS2X_NATIVE_COMPARE_GPU=1: the GPU merge (on the host window) read back and compared\n");
                }
                if (m_compare)
                {
                    std::fprintf(m_compare, "field,psnr,width,height,scale,targets,textures,draws,target_reads,targets_made,targets_dropped\n");
                    std::fflush(m_compare); // a test tool kills the game: every line is written at once
                }
            }

            void setAnisotropy(uint32_t limit) { m_renderer->setAnisotropy(limit); } // PS2X_NATIVE_ANISOTROPY
            void setSoftPlants(bool on) { m_renderer->setSoftPlants(on); } // PS2X_NATIVE_SOFT_PLANTS
            void setTextureFilters(bool hdText, bool cubic) { m_renderer->setTextureFilters(hdText, cubic); } // PS2X_NATIVE_HD_TEXT, _TEX_FILTER
            void setTexUpscale(TexUpscaleMode mode, bool sync) { m_renderer->setTexUpscale(mode, sync); } // PS2X_NATIVE_TEX_UPSCALE
            void setHdIcons(bool on) { m_renderer->setHdIcons(on); } // PS2X_NATIVE_HD_ICONS
            void setHdFont(bool on, bool wait) { m_renderer->setHdFont(on, wait); } // PS2X_NATIVE_HD_FONT

            ~NativeBackend() override
            {
                if (s_lbOwner.load() == this) // level B
                {
                    toa_lbgpu::g_ready.store(false, std::memory_order_release); // level B: the VU side stops skipping
                    toa_lbgpu::g_markBatches.store(false, std::memory_order_release); // gscost-1219 lever 3
                    m_lbLast = toa_lbgpu::GsCounters{};
                    m_lbLastField = 0u;
                    lbReport(true);
                    s_lbOwner.store(nullptr);
                }
                m_fields = 0; // the counters once more
                report(true);
                stopReporter(); // also when the renderer had gone (report() returns at once)
                if (!m_shotDir.empty() && m_presenter) // else the main loop saved them
                    std::fprintf(stderr, "[gs] native: %llu screenshot(s) saved in %s, %zu asked field(s) not reached\n",
                                 static_cast<unsigned long long>(m_shots), m_shotDir.c_str(), m_shotFields.size());
                m_presenter.reset(); // the swapchain and surface first
                m_renderer.reset(); // its textures before the device
                m_device.reset();
                if (m_compare)
                    std::fclose(m_compare);
            }

            void Initialize(uint8_t *vram, uint32_t vramSize) override
            {
                lbTouch(); // level B
                m_inner.Initialize(vram, vramSize);
                m_vram = vram;
                m_vramSize = vramSize;
                resync();
            }

            void Reset() override
            {
                lbTouch(); // level B
                m_inner.Reset();
                if (m_renderer)
                {
                    m_renderer->settleMask(GSRenderer::MaskReset);
                    m_renderer->textureFlush();
                    m_memory.setClut({}, {});
                    m_memory.beginTransfer(GSTransferCommand{});
                }
                m_download.clear();
                m_downloadPos = 0;
            }

            void Submit(const GSPrimitiveBatch &batch) override
            {
                const Timed timed(m_ft, Timed::BackEnd, FrameTiming::kSubmit); // PS2X_NATIVE_FRAME_TIMING=1 only
                if (batch.vertexCount == toa_lbgpu::kMarkBatch)
                {
                    // heavy-1222: a level B marker from the EE side's front end (gs_levelb.h kMarkBatch), taken
                    // here on the GS thread as the inner front end's marker is above 60. Never drawn, never teed.
                    t_lbNative = true;
                    toa_lbgpu::t_native = true;
                    if (m_lbMode == 4)
                    {
                        GSPrimitiveBatch tpl = batch;
                        tpl.vertexCount = 0u;
                        tpl.vertices = {};
                        lbReal(toa_lbgpu::markValue(batch), batch.vertices[1].z != 0.0 ? &tpl : nullptr);
                    }
                    return;
                }
                if (tee())
                    m_inner.Submit(batch);
                if (!m_renderer)
                    return;
                // A cutscene skip: taken, not drawn.
                if (dropForSkip())
                {
                    t_lbNative = true;
                    toa_lbgpu::t_native = true;
                    lbTouch();
                    return;
                }
                if (m_lbMode && lbSubmit(batch)) // level B
                    return;
                m_renderer->submit(batch);
            }

            // gscost-1219 lever 1 (PS2X_GS_TAG_BATCH, default on, =0 off; bit-exact): a vertex-only tag's primitives in one call. What
            // Submit does per batch is done once where it is the same for every primitive of the tag (level B mode 4 only
            // counts and touches; lbTouch is a no-op once its group is drawn); the renderer gets each primitive as a batch
            // whose state is copied once. Other level B modes, tee and a cutscene skip take the per-batch path.
            static bool tagBatchKnob()
            {
                static const bool on = [] { const char *v = std::getenv("PS2X_GS_TAG_BATCH"); return !(v && *v == '0'); }();
                return on;
            }
            bool WantsSpans() const override { return tagBatchKnob(); }
            void SubmitSpan(const GSDrawState &state, const GSVertex *vertices, uint32_t primitives, uint8_t vertexCount) override
            {
                if (tee() || !m_renderer || (m_lbMode != 0 && m_lbMode != 4) || vertexCount > 3u)
                    return GSRasterBackend::SubmitSpan(state, vertices, primitives, vertexCount);
                const Timed timed(m_ft, Timed::BackEnd, FrameTiming::kSubmit); // PS2X_NATIVE_FRAME_TIMING=1 only
                static std::atomic<bool> said{false};
                if (!said.exchange(true))
                    std::fprintf(stderr, "[gs] tag batch: on (default, PS2X_GS_TAG_BATCH=0 turns it off), first span %u primitives\n", primitives);
                m_spanBatch = GSPrimitiveBatch{}; // unused vertices zero, as a new batch's
                m_spanBatch.state = state;
                m_spanBatch.vertexCount = vertexCount;
                for (uint32_t p = 0; p < primitives; ++p)
                {
                    if (dropForSkip() || m_lbMode == 4) // as Submit, per primitive (the skip may start inside the tag)
                    {
                        t_lbNative = true;
                        toa_lbgpu::t_native = true;
                        const bool skip = dropForSkip();
                        if (!skip && m_lbOpen)
                            ++toa_lbgpu::g_gs.foreign; // a batch inside a level B run's markers: drawn as it is
                        lbTouch(); // a no-op once its group is drawn
                        if (skip)
                            continue;
                    }
                    for (uint8_t i = 0; i < vertexCount; ++i)
                        m_spanBatch.vertices[i] = vertices[p * vertexCount + i];
                    m_renderer->submit(m_spanBatch);
                }
            }
            GSPrimitiveBatch m_spanBatch{};

            // Level B (PS2X_LEVELB=1; debug modes PS2X_LEVELB_GPU=1|2|3; runtime/gs/gs_levelb.h; default off). The markers come through the GS front end that runs
            // on this back end's thread (the frame-rate wrapper's inner one: PS2X_FRAME_RATE above 60); other threads'
            // front ends are ignored. A span = the batches between a level B run's begin and end markers.
            static inline thread_local bool t_lbNative = false;
            static inline std::atomic<NativeBackend *> s_lbOwner{nullptr};

            static bool lbHook(uint64_t value, const GSPrimitiveBatch *tpl)
            {
                if (!t_lbNative)
                {
                    toa_lbgpu::g_foreignMarks.fetch_add(1u, std::memory_order_relaxed);
                    return false;
                }
                if (NativeBackend *self = s_lbOwner.load(std::memory_order_acquire))
                {
                    if (self->m_lbMode == 4)
                        return self->lbReal(value, tpl);
                    self->lbMark(value);
                }
                return false;
            }

        public:
            void lbStart(int mode)
            {
                m_lbMode = mode;
                s_lbOwner.store(this, std::memory_order_release);
                toa_lbgpu::g_markHook.store(&NativeBackend::lbHook, std::memory_order_release);
            }
            // tat302-1222: level B's buffers, all at once at the game's start (about 0.1 s). False: no memory, or a device that does not make them.
            bool lbMakeBuffers()
            {
                const auto from = std::chrono::steady_clock::now();
                uint32_t made = 0;
                while (made < toa_lbgpu::kWarmBuffers && m_device->warmVuBuffer(toa_lbgpu::kBufferBytes))
                    ++made;
                const bool all = made == toa_lbgpu::kWarmBuffers;
                toa_lbgpu::g_buffersMade.store(all, std::memory_order_release);
                std::fprintf(stderr, "[lbgpu] buffers at the start: %u of %u, %u MB each, in %s, %.0f ms%s\n", made, toa_lbgpu::kWarmBuffers, toa_lbgpu::kBufferBytes >> 20,
                             toa_lbgpu::buffersInRam() ? "normal RAM" : "the card's window",
                             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count(),
                             all ? "" : " (no memory, or a renderer that does not make them: PS2X_NATIVE_RENDER_THREAD=1); by itself level B stays off at 60");
                return all;
            }
            // lbrule-1222: and the pipeline of its draws, so that the first switch-on in play does not wait for the driver's compiler.
            void lbMakePipeline()
            {
                const auto from = std::chrono::steady_clock::now();
                const bool made = m_device->warmVuPipeline();
                std::fprintf(stderr, "[lbgpu] pipeline at the start: %s, %.0f ms\n", made ? "made" : "not made (the first draw makes it)",
                             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count());
            }

        private:
            // PS2X_LEVELB_GPU_TRACE=<field>: from that field on, the first 600 events (B/E markers, s = batch in a span with
            // the first differing byte of its state against the pass's first, o = batch outside) on stderr.
            void lbTrace(const char *format, ...)
            {
                static const uint64_t at = [] { const char *v = std::getenv("PS2X_LEVELB_GPU_TRACE"); return v && *v ? std::strtoull(v, nullptr, 10) : 0ull; }();
                if (!at || m_fields < at || m_lbTraced >= 600u)
                    return;
                char buf[96];
                va_list args;
                va_start(args, format);
                std::vsnprintf(buf, sizeof buf, format, args);
                va_end(args);
                m_lbTraceLine += buf;
                if (++m_lbTraced % 30u == 0u || m_lbTraced == 600u)
                {
                    std::fprintf(stderr, "[lbgpu] trace f%llu:%s\n", static_cast<unsigned long long>(m_fields), m_lbTraceLine.c_str());
                    m_lbTraceLine.clear();
                }
            }

            void lbMark(uint64_t value)
            {
                toa_lbgpu::GsCounters &g = toa_lbgpu::g_gs;
                if ((value & toa_lbgpu::kTagMask) != toa_lbgpu::kMagic)
                {
                    ++g.gameMarks; // the game's own 0x7F write
                    return;
                }
                const uint32_t seq = static_cast<uint32_t>(value);
                lbTrace(" %c%u", (value & toa_lbgpu::kBegin) ? 'B' : 'E', seq);
                if ((value & toa_lbgpu::kBegin) || seq == m_lbOpen)
                    lbCheckEnd();
                if (value & toa_lbgpu::kBegin)
                {
                    if (m_lbOpen)
                    {
                        ++g.unclosed;
                        if (!m_lbAny)
                            ++g.spansEmpty;
                    }
                    m_lbOpen = seq;
                    m_lbPasses = 0u;
                    m_lbKnown = m_lbFallback = m_lbAny = false;
                    ++g.spans;
                    return;
                }
                if (seq != m_lbOpen)
                {
                    ++g.mismatch;
                    return;
                }
                if (!m_lbAny)
                    ++g.spansEmpty;
                m_lbOpen = 0u;
            }

#include "gs_native_levelb_check.inc" // PS2X_LEVELB_GPU_CHECK (debug)

            // The first byte two draw states differ in (-1: none), padding left out (a copy does not keep it).
            static int lbDiff(const GSDrawState &a, const GSDrawState &b)
            {
                static constexpr size_t kRanges[][2] = {{0, offsetof(GSDrawState, pabe) + 1},
                                                        {offsetof(GSDrawState, scanmsk), offsetof(GSDrawState, fogB) + 1},
                                                        {offsetof(GSDrawState, textureWidth), offsetof(GSDrawState, linearFilter) + 1}};
                const auto *x = reinterpret_cast<const uint8_t *>(&a), *y = reinterpret_cast<const uint8_t *>(&b);
                for (const auto &r : kRanges)
                    if (std::memcmp(x + r[0], y + r[0], r[1] - r[0]) != 0)
                        for (size_t k = r[0]; k < r[1]; ++k)
                            if (x[k] != y[k])
                                return static_cast<int>(k);
                return -1;
            }

            // True: the batch is level B's (dropped, or the run drawn in its place). Mode 1 counts only.
            bool lbSubmit(const GSPrimitiveBatch &b)
            {
                toa_lbgpu::GsCounters &g = toa_lbgpu::g_gs;
                t_lbNative = true;
                toa_lbgpu::t_native = true;
                if (m_lbMode == 4)
                {
                    if (m_lbOpen)
                        ++g.foreign; // a batch inside a level B run's markers (another path's packet): drawn as it is
                    lbTouch();
                    return false;
                }
                if (!m_lbOpen)
                {
                    lbTrace(" o");
                    lbTouch();
                    return false;
                }
                ++g.spanBatches;
                m_lbAny = true;
                if (!m_lbKnown)
                {
                    m_lbKnown = true;
                    const toa_lbgpu::Run &r = toa_lbgpu::g_runs[m_lbOpen % toa_lbgpu::kRuns];
                    m_lbKind = r.kind;
                    m_lbCut = r.cut;
                    if (r.seq.load(std::memory_order_acquire) != m_lbOpen)
                    {
                        ++g.overrun;
                        m_lbFallback = true;
                    }
                    else if (lbCheckKnob())
                        lbCheckBegin(r, m_lbOpen);
                    // PS2X_LEVELB_GPU_KINDS=<mask> (debug, default 0x1F): only these vs_vu1 kinds drawn by level B, the
                    // others as level A (counted as fallback)
                    static const uint32_t kinds = [] { const char *v = std::getenv("PS2X_LEVELB_GPU_KINDS"); return v && *v ? static_cast<uint32_t>(std::strtoul(v, nullptr, 0)) : 0x1Fu; }();
                    if (!(kinds & (1u << m_lbKind)))
                        m_lbFallback = true;
                }
                if (lbCheckKnob())
                    lbCheckTri(b, toa_lbgpu::twoPass(m_lbKind) && b.state.prim.ctxt);
                if (m_lbFallback)
                {
                    ++g.fallbackBatches;
                    lbTouch();
                    return false;
                }
                const uint32_t pass = toa_lbgpu::twoPass(m_lbKind) && b.state.prim.ctxt ? 1u : 0u;
                {
                    const int diff = (m_lbPasses & (1u << pass)) ? lbDiff(b.state, m_lbState[pass]) : -1;
                    lbTrace(diff < 0 ? " s" : " s@%d", diff);
                }
                if (m_lbPasses & (1u << pass))
                {
                    if (lbDiff(b.state, m_lbState[pass]) >= 0)
                    {
                        ++g.foreign; // not the run's state (another path's primitive): drawn as it is
                        lbTouch();
                        return false;
                    }
                    ++g.dropped;
                    return m_lbMode >= 2;
                }
                m_lbPasses |= 1u << pass;
                m_lbState[pass] = b.state;
                if (m_lbMode < 2)
                {
                    ++g.dropped; // what level B would take
                    return false;
                }
                ++g.dropped;
                if (m_lbMode == 3 && !toa_lbgpu::twoPass(m_lbKind))
                {
                    if (!m_lbGroup.empty())
                    {
                        const int diff = lbDiff(b.state, m_lbGroupBatch.state);
                        if (m_lbGroupKind != m_lbKind || m_lbGroupCut != m_lbCut)
                            lbTouch(-1); // break reasons (the [lbgpu] line): -1 kind, -2 size, -1000 - byte: state
                        else if (m_lbGroup.size() >= 128u)
                            lbTouch(-2);
                        else if (diff >= 0)
                            lbTouch(-1000 - diff);
                    }
                    if (m_lbGroup.empty())
                    {
                        m_lbGroupBatch = b;
                        m_lbGroupKind = m_lbKind;
                        m_lbGroupCut = m_lbCut;
                    }
                    m_lbGroup.push_back(m_lbOpen);
                    return true;
                }
                lbTouch();
                const uint32_t seq = m_lbOpen;
                g.runsDrawn += m_renderer->lbgpuDraw(&seq, 1u, m_lbKind, b, pass == 1u);
                ++g.draws;
                return true;
            }

            // Mode 4 (PS2X_LEVELB=1): the VU side did not run these programs. A run is drawn from the
            // ring at its begin marker (kinds 0, 1, 3 through the merged group; the first pass of kinds 2 and 4 at once) and at its pass
            // marker (their second pass), with the GS state the front end has at the marker (tpl). What cannot be drawn
            // (a gap in the seq, a ring entry written again, a draw the renderer refused) is counted as lost.
            // True: the marker stood for a draw (the front end then treats it as one for its display source).
            bool lbReal(uint64_t value, const GSPrimitiveBatch *tpl)
            {
                toa_lbgpu::GsCounters &g = toa_lbgpu::g_gs;
                if (!toa_lbgpu::isReal(value))
                {
                    ++g.gameMarks; // the game's own 0x7F write
                    return false;
                }
                const uint32_t type = toa_lbgpu::realType(value), seq = static_cast<uint32_t>(value);
                if (!toa_lbgpu::g_ready.load(std::memory_order_relaxed))
                    toa_lbgpu::g_ready.store(m_renderer != nullptr, std::memory_order_release);
                if (type == toa_lbgpu::kRealHello)
                    return false;
                if (type == toa_lbgpu::kRealEnd)
                {
                    if (seq == m_lbOpen)
                        m_lbOpen = 0u;
                    else
                        ++g.mismatch;
                    return false;
                }
                if (type == toa_lbgpu::kRealPass)
                {
                    if (seq != m_lbOpen || !toa_lbgpu::twoPass(m_lbKind))
                    {
                        ++g.mismatch;
                        return false;
                    }
                    lbTouch();
                    if (!dropForSkip())
                        lbRealDraw(seq, tpl, true);
                    return tpl != nullptr;
                }
                if (m_lbOpen)
                    ++g.unclosed;
                if (m_lbLastSeq != 0u && seq != m_lbLastSeq + 1u)
                    lbLose(seq > m_lbLastSeq ? seq - m_lbLastSeq - 1u : 1u); // markers that never came here
                m_lbLastSeq = seq;
                ++g.spans;
                m_lbOpen = seq;
                const toa_lbgpu::Run &r = toa_lbgpu::g_runs[seq % toa_lbgpu::kRuns];
                m_lbKind = r.kind;
                m_lbCut = r.cut;
                if (r.seq.load(std::memory_order_acquire) != seq || !tpl || !m_renderer)
                {
                    ++g.overrun;
                    lbLose(1u);
                    m_lbKind = 0xFFu; // its pass marker draws nothing
                }
                else if (dropForSkip())
                    lbTouch(); // a cutscene skip: taken, not drawn
                else if (toa_lbgpu::twoPass(m_lbKind))
                {
                    lbTouch();
                    lbRealDraw(seq, tpl, false);
                }
                else
                {
                    if (!m_lbGroup.empty())
                    {
                        const int diff = lbDiff(tpl->state, m_lbGroupBatch.state);
                        if (m_lbGroupKind != m_lbKind || m_lbGroupCut != m_lbCut)
                            lbTouch(-1); // break reasons (the [lbgpu] line): -1 kind, -2 size, -1000 - byte: state
                        else if (m_lbGroup.size() >= 128u)
                            lbTouch(-2);
                        else if (diff >= 0)
                            lbTouch(-1000 - diff);
                    }
                    if (m_lbGroup.empty())
                    {
                        m_lbGroupBatch = *tpl;
                        m_lbGroupKind = m_lbKind;
                        m_lbGroupCut = m_lbCut;
                    }
                    m_lbGroup.push_back(seq);
                }
                // The ring entries of a pending group stay valid: the VU side keeps 1024 entries free behind this seq.
                toa_lbgpu::g_consumed.store(seq, std::memory_order_release);
                return true;
            }

            void lbRealDraw(uint32_t seq, const GSPrimitiveBatch *tpl, bool second)
            {
                toa_lbgpu::GsCounters &g = toa_lbgpu::g_gs;
                const uint32_t drawn = tpl && m_renderer ? m_renderer->lbgpuDraw(&seq, 1u, m_lbKind, *tpl, second) : 0u;
                g.runsDrawn += drawn;
                ++g.draws;
                if (!drawn)
                    lbLose(1u);
            }

            void lbLose(uint32_t runs) { toa_lbgpu::g_lost.fetch_add(runs, std::memory_order_relaxed); }

            // The pending merged group drawn (before anything else reaches the renderer, which keeps the order).
            void lbTouch(int at = __builtin_LINE())
            {
                if (m_lbGroup.empty())
                    return;
                ++m_lbBreaks[at]; // what ended the group: a call site's line, or a reason (lbSubmit)
                toa_lbgpu::GsCounters &g = toa_lbgpu::g_gs;
                if (m_renderer)
                {
                    const uint32_t drawn = m_renderer->lbgpuDraw(m_lbGroup.data(), static_cast<uint32_t>(m_lbGroup.size()), m_lbGroupKind,
                                                                 m_lbGroupBatch, false);
                    g.runsDrawn += drawn;
                    ++g.draws;
                    if (m_lbGroup.size() > 1u)
                        ++g.merged;
                    if (m_lbMode == 4 && drawn < m_lbGroup.size())
                        lbLose(static_cast<uint32_t>(m_lbGroup.size()) - drawn);
                }
                else if (m_lbMode == 4)
                    lbLose(static_cast<uint32_t>(m_lbGroup.size()));
                m_lbGroup.clear();
            }

            // [lbflight] f<field> n<count>: the flight GPU times (us) since the last line, once a second (at a present).
            void lbFlights()
            {
                if (toa_lbgpu::g_mode <= 0) // knob off: no line, no lock
                    return;
                const auto now = std::chrono::steady_clock::now();
                if (now - m_lbLastFlights < std::chrono::seconds(1))
                    return;
                m_lbLastFlights = now;
                if (!toa_lbgpu::takeFlights(m_lbFlightBuf))
                    return;
                std::string line = "[lbflight] f" + std::to_string(m_fields) + " n" + std::to_string(m_lbFlightBuf.size()) + ":";
                for (const uint32_t us : m_lbFlightBuf)
                    line += " " + std::to_string(us);
                std::fprintf(stderr, "%s\n", line.c_str());
            }

            // The lines from the field count (after every ++m_fields), not only from Present(): on the warp path a real
            // field reaches Present() only when no in-between image was shown (the lines would starve for minutes).
            // Only on the thread that takes the batches (the counters' thread).
            void lbTick()
            {
                if (!t_lbNative)
                    return;
                lbReport(false);
                lbFlights();
            }

            // A [lbgpu] line every kLbReportFields fields: the window's counts (per window, not since field 0).
            static constexpr uint64_t kLbReportFields = 250u;
            void lbReport(bool always)
            {
                if (!m_lbMode)
                    return;
                const auto now = std::chrono::steady_clock::now();
                if (!always && m_fields - m_lbLastField < kLbReportFields)
                    return;
                m_lbLastReport = now;
                const toa_lbgpu::GsCounters &g = toa_lbgpu::g_gs, &p = m_lbLast;
                const double f = static_cast<double>(std::max<uint64_t>(m_fields - m_lbLastField, 1u));
                std::fprintf(stderr,
                             "[lbgpu] field %llu mode %d: per field %.1f spans (%.2f empty, %.2f unclosed, %.2f mismatched, %.2f overrun), "
                             "%.1f span batches (%.1f taken, %.2f foreign, %.2f fallback), %.1f runs drawn in %.1f B draws (%.2f merged), "
                             "%.1f KB uploaded, %.2f chunks (%.3f buffers created, %.2f reused); game 0x7F writes %.1f, foreign-thread marks %llu\n",
                             static_cast<unsigned long long>(m_fields), m_lbMode, (g.spans - p.spans) / f, (g.spansEmpty - p.spansEmpty) / f,
                             (g.unclosed - p.unclosed) / f, (g.mismatch - p.mismatch) / f, (g.overrun - p.overrun) / f,
                             (g.spanBatches - p.spanBatches) / f, (g.dropped - p.dropped) / f, (g.foreign - p.foreign) / f,
                             (g.fallbackBatches - p.fallbackBatches) / f, (g.runsDrawn - p.runsDrawn) / f, (g.draws - p.draws) / f,
                             (g.merged - p.merged) / f, (g.uploadBytes - p.uploadBytes) / f / 1024.0, (g.chunks - p.chunks) / f,
                             (g.bufCreated - p.bufCreated) / f, (g.bufReused - p.bufReused) / f,
                             (g.gameMarks - p.gameMarks) / f,
                             static_cast<unsigned long long>(toa_lbgpu::g_foreignMarks.load(std::memory_order_relaxed)));
                m_lbLast = g;
                if (m_lbMode == 4)
                {
                    // the VU side's planner counts of the window, per field (runs kept on level A by rule, taken by level B)
                    const toa_lbgpu::VuCounters &c = toa_lbgpu::g_vu;
                    const std::atomic<uint64_t> *const src[] = {&c.runs, &c.candidates, &c.taken, &c.lights, &c.morphs, &c.otherEntry,
                                                                &c.bigItop, &c.notReady, &c.pressure, &c.tableFull, &c.badKey, &c.checked,
                                                                &c.noKick, &c.inPlace, &c.fails[0], &c.fails[1], &c.fails[2],
                                                                &toa_lbgpu::g_lost, &c.checkedCycles, &c.estimateCycles, &c.estimateError};
                    double d[std::size(src)];
                    for (size_t k = 0; k < std::size(src); ++k)
                    {
                        const uint64_t now = src[k]->load(std::memory_order_relaxed);
                        d[k] = static_cast<double>(now - m_lbVuLast[k]);
                        m_lbVuLast[k] = now;
                    }
                    const double est = d[18] > 0.0 ? 100.0 / d[18] : 0.0;
                    std::fprintf(stderr,
                                 "[lbgpu] field %llu level B: per field %.1f VU runs, %.1f candidates, %.1f taken; kept on A: %.2f light lists, "
                                 "%.2f morphs, %.2f other entries, %.2f ITOP, %.2f not ready, %.2f ring full, %.2f table full, %.2f bad keys, "
                                 "%.2f checked on the CPU (%.2f without a kick, %.2f wrote their input block; fails: end %.3f, packets %.3f, "
                                 "budget %.3f); cycle estimate %.1f %% of the checked runs' cycles, mean error %.1f %%; lost %.3f (total %llu)\n",
                                 static_cast<unsigned long long>(m_fields), d[0] / f, d[1] / f, d[2] / f, d[3] / f, d[4] / f, d[5] / f, d[6] / f,
                                 d[7] / f, d[8] / f, d[9] / f, d[10] / f, d[11] / f, d[12] / f, d[13] / f, d[14] / f, d[15] / f, d[16] / f,
                                 est * d[19], est * d[20], d[17] / f,
                                 static_cast<unsigned long long>(toa_lbgpu::g_lost.load(std::memory_order_relaxed)));
                }
                if (lbCheckKnob())
                    lbCheckReport(f);
                if (m_lbMode >= 3 && !m_lbBreaks.empty())
                {
                    std::vector<std::pair<uint64_t, int>> top;
                    for (const auto &[at, n] : m_lbBreaks)
                        top.emplace_back(n, at);
                    std::sort(top.rbegin(), top.rend());
                    std::string line = "[lbgpu] group breaks per field:";
                    for (size_t k = 0; k < top.size() && k < 8u; ++k)
                        line += " " + std::to_string(top[k].second) + ":" + std::to_string(static_cast<double>(top[k].first) / f).substr(0, 6);
                    std::fprintf(stderr, "%s\n", line.c_str());
                    m_lbBreaks.clear();
                }
                m_lbLastField = m_fields;
            }

        public:

            void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override
            {
                lbTouch(); // level B
                const Timed timed(m_ft, Timed::BackEnd, FrameTiming::kLoadClut); // PS2X_NATIVE_FRAME_TIMING=1 only
                if (tee())
                    m_inner.LoadClut(tex0, texclut);
                if (m_renderer)
                    m_renderer->loadClut(tex0, texclut);
            }

            void BeginTransfer(const GSTransferCommand &command) override
            {
                lbTouch(); // level B
                const Timed timed(m_ft, Timed::BackEnd, FrameTiming::kBeginTransfer); // PS2X_NATIVE_FRAME_TIMING=1 only
                if (command.direction == 1u)
                    ++m_cpuReads.localToHost;
                else if (command.direction == 2u)
                    ++m_cpuReads.localToLocal;
                if (tee())
                    m_inner.BeginTransfer(command);
                if (m_renderer)
                    m_renderer->beginTransfer(command);
                if ((m_shadow || m_authoritative) && command.direction == 1u && m_renderer)
                {
                    // The bytes the EE reads next (B), or the ones compared with the CPU GS's (shadow).
                    m_downloadPos = 0;
                    if (!m_renderer->localToHost(command, m_download))
                        check();
                }
            }

            void UploadImage(const uint8_t *data, uint32_t sizeBytes) override
            {
                lbTouch(); // level B
                const Timed timed(m_ft, Timed::BackEnd, FrameTiming::kUploadImage); // PS2X_NATIVE_FRAME_TIMING=1 only
                if (tee())
                    m_inner.UploadImage(data, sizeBytes);
                if (m_renderer)
                    m_renderer->upload(data, sizeBytes);
            }

            void Flush() override
            {
                // level B: no lbTouch here (the renderer is not touched; the front end flushes after every packet)
                const Timed timed(m_ft, Timed::BackEnd, FrameTiming::kFlush); // PS2X_NATIVE_FRAME_TIMING=1 only
                if (tee())
                    m_inner.Flush();
            }

            void TextureFlush() override
            {
                lbTouch(); // level B
                const Timed timed(m_ft, Timed::BackEnd, FrameTiming::kTextureFlush); // PS2X_NATIVE_FRAME_TIMING=1 only
                if (tee())
                    m_inner.TextureFlush();
                if (m_renderer)
                    m_renderer->textureFlush();
            }

            void Sync(GSSyncReason reason) override
            {
                lbTouch(); // level B
                const Timed timed(m_ft, Timed::BackEnd, FrameTiming::kSync); // PS2X_NATIVE_FRAME_TIMING=1 only
                if (tee())
                {
                    m_inner.Sync(reason);
                    return;
                }
                // Debug readers and a back-end swap read the frontend's GS memory buffer directly: GSMemory with every
                // target's drawn pages into it.
                if ((reason == GSSyncReason::DebugReadback || reason == GSSyncReason::Reset) && m_vram)
                {
                    if (!m_renderer->syncAll())
                    {
                        check();
                        return;
                    }
                    std::memcpy(m_vram, m_memory.data(), std::min<size_t>(m_vramSize, GSMemory::kSize));
                }
            }

            // n3 S4: with the host window attached the field is presented here, on the GS worker (the native frame,
            // or the CPU GS's after a failure); the threaded backend then drops the returned frame.
            // n3 S4b: the merge on the GPU straight into the window when it can (gpuPresent: no read-back, nothing
            // returned); else the CPU merge.
            // How many pictures so far had more draw calls into their shown frame buffer (since that buffer was last shown)
            // than a movie frame (one sprite) or a clear: the game's own pictures. A stopped movie's rows stay until this
            // grows (ps2_movie_view.h). Seen on the opening: 1 draw per movie or black picture, the title screen ~370.
            uint64_t gameDraws(const GSPresentationRequest &request)
            {
                const uint64_t dispfb = (request.pmode & 1u) ? request.dispfb1 : request.dispfb2;
                const uint32_t block = static_cast<uint32_t>(dispfb & 0x1FFu) * 32u;
                const uint32_t bw = std::max<uint32_t>(1u, static_cast<uint32_t>((dispfb >> 9) & 0x3Fu));
                m_renderer->settleMask(GSRenderer::MaskPictureEnd);
                const uint64_t draws = m_renderer->drawsInto(block, bw);
                ShownBuffer *slot = nullptr;
                for (ShownBuffer &b : m_shownBuffers)
                    if (b.block == block && b.bw == bw)
                        slot = &b;
                uint64_t added = draws; // a buffer not seen lately: all its draws
                if (slot)
                    added = draws >= slot->draws ? draws - slot->draws : draws; // fewer: its target was made again
                else
                {
                    slot = &m_shownBuffers[m_shownNext++ % m_shownBuffers.size()];
                    slot->block = block;
                    slot->bw = bw;
                }
                slot->draws = draws;
                if (added > 4u)
                    ++m_gameDraws;
                return m_gameDraws;
            }
            // blink-1222: the draw calls so far into the buffers a request shows (fewer than before: a target was made again).
            uint64_t shownDraws(const GSPresentationRequest &request)
            {
                uint64_t sum = 0;
                for (int i = 0; m_renderer && i < 2; ++i)
                    if ((request.pmode >> i) & 1u)
                    {
                        const uint64_t dispfb = i ? request.dispfb2 : request.dispfb1;
                        sum += m_renderer->drawsIntoNow(static_cast<uint32_t>(dispfb & 0x1FFu) * 32u, std::max<uint32_t>(1u, static_cast<uint32_t>((dispfb >> 9) & 0x3Fu)));
                    }
                return sum;
            }
            // PS2X_FLIP_HOLD_KEEP (default on, =0 as before): a held early flip never brings a picture back that is not the one on the screen: an old one of
            // the in-betweens' ring (WarpKeep), or the last buffer when the game already draws into it again (Present).
            static bool holdKeeps()
            {
                static const bool on = [] { const char *v = std::getenv("PS2X_FLIP_HOLD_KEEP"); return !(v && *v == '0'); }();
                return on;
            }
            uint64_t m_lastDraws = 0;   // shownDraws(m_lastRequest) when it was presented
            uint64_t m_flipRedrawn = 0; // held flips that found draws in that buffer since
            struct ShownBuffer
            {
                uint32_t block = ~0u, bw = 0;
                uint64_t draws = 0;
            };
            std::array<ShownBuffer, 4> m_shownBuffers{};
            uint32_t m_shownNext = 0;
            uint64_t m_gameDraws = 0;

            PresentationFrame Present(const GSPresentationRequest &request) override
            {
                // cutgone-1220: an early flip's buffer is being drawn: the last picture again (m_lastRequest stays its own).
                if (ps2x::fliphold::held(request.dispfb1) && m_haveLastRequest)
                {
                    noteFlipHeld();
                    // The last request names the held buffer too (its own present was skipped): a merge would read it
                    // half drawn, so the window keeps what it shows.
                    if (static_cast<uint32_t>(m_lastRequest.dispfb1) == static_cast<uint32_t>(request.dispfb1))
                        return {};
                    // blink-1222: the last present's buffer can be the one being drawn as well (its picture came earlier than the hold: the
                    // GS thread behind the EE, or fields left out in between). Merged again it was a half drawn picture: black right after
                    // the clear, half bright before the world map's last pass. Then the window keeps its picture too.
                    if (!(m_presenter && m_presenter->lastFromRing())) // the ring has pictures of its own
                    {
                        lbTouch(); // level B
                        const uint64_t draws = shownDraws(m_lastRequest);
                        if (draws != m_lastDraws && (++m_flipRedrawn == 1u || m_flipRedrawn % 100u == 0u))
                            std::fprintf(stderr, "[gs] native flip hold: %llu times the last picture's buffer was being drawn again (%s)\n",
                                         static_cast<unsigned long long>(m_flipRedrawn), holdKeeps() ? "not shown, the window keeps its picture" : "shown, PS2X_FLIP_HOLD_KEEP=0");
                        if (!toa::render::heldFlipShowsLast(draws, m_lastDraws, !holdKeeps()))
                            return {};
                    }
                    if (RepresentLast())
                        return {};
                    // No kept picture (the CPU merge): the last present's buffer merged again, with this field's tick.
                    GSPresentationRequest last = m_lastRequest;
                    last.vsyncTick = request.vsyncTick;
                    last.atVsync = request.atVsync;
                    return Present(last);
                }
                m_lastRequest = request; // overlay-1212: a re-present while the EE is held merges this one again
                m_lastRequest.dispfb1 &= ~ps2x::fliphold::kHeldBit; // a held first present: kept unheld (no re-present loop)
                m_haveLastRequest = true;
                lbTouch(); lbReport(false); lbFlights(); // level B
                m_lastDraws = shownDraws(m_lastRequest);
                const Timed timed(m_ft, Timed::Field); // PS2X_NATIVE_FRAME_TIMING=1 only
                if (m_presenter && m_renderer)
                    m_presenter->noteDraws(gameDraws(request));
                const bool attached = m_presenter && m_presenter->attached();
                const bool shot = attached && shotDue(request);
                if (m_lastDeclined && !m_declineLate && request.vsyncTick != m_declinedTick)
                {
                    m_declineLate = true; // the next field's present comes first: the declined one is shown with it
                    ++m_declinedLate;
                }
                m_declineNow = false;
                if (attached && gpuPresent(request, false, shot))
                {
                    m_lastGpu = true;
                    m_lastDeclined = false;
                    return {};
                }
                if (m_declineNow)
                {
                    // n4c-2: no GPU frame for a present the EE queued at its vsync (cpuFallback): nothing shown and no
                    // CPU merge (80-100 ms on the worker); the main loop presents the field when its latch comes after
                    // this, else the next field's present shows the picture.
                    m_declineNow = false;
                    if (!m_lastDeclined || request.vsyncTick != m_declinedTick)
                    {
                        m_declinedTick = request.vsyncTick;
                        m_declineTries = 0;
                        m_declineLate = false;
                    }
                    m_lastDeclined = true;
                    if (m_declineTries < 16u) // the main loop's latch asks again while the field lasts (latchDeclinedPresent)
                        GSThreadedBackend::NoteVsyncPresentDeclined(request.vsyncTick);
                    return {};
                }
                m_lastGpu = false;
                m_lastDeclined = false;
                PresentationFrame frame = presentFrame(request);
                if (attached)
                {
                    m_presenter->present(frame, m_fields, request.vsyncTick);
                    if (shot)
                        saveShot(request, frame.pixels, frame.width, frame.height);
                }
                return frame;
            }

            bool CanPresent() const override { return m_device && m_device->presentSupported(); }

            bool AttachPresentWindow(const HostNativeWindow &window) override
            {
                lbTouch(); // level B
                if (!CanPresent())
                    return false;
                if (!m_presenter)
                    m_presenter = std::make_unique<NativePresenter>(*m_device);
                if (!m_presenter->attach(window))
                    return false;
                if (!m_shotDir.empty() && !m_shotNoted)
                {
                    m_shotNoted = true;
                    std::fprintf(stderr, "[gs] native: PS2X_SCREENSHOT_DIR=%s: %zu field(s), saved while the renderer presents on the host window\n",
                                 m_shotDir.c_str(), m_shotFields.size());
                }
                return true;
            }

            void DetachPresentWindow() override
            {
                lbTouch(); // level B
                if (m_presenter)
                    m_presenter->detach();
            }

            bool PresentsItself() const override { return m_presenter && m_presenter->attached(); }
            bool RepresentLast() override
            {
                if (!m_presenter || !m_presenter->attached())
                    return false;
                if (m_presenter->representLast())
                    return true; // the warp ring's newest picture, or the CPU path's last one
                // A plain GPU merge: merged again from the last present's request (targets looked up, synced and
                // refreshed as for a present; between: no field counted, no timing summary).
                return m_haveLastRequest && gpuPresent(m_lastRequest, true);
            }
            bool LiveSetting(const char *key, int value) override
            {
                const char *renderer = std::getenv("PS2X_GS_RENDERER"); // Vulkan only, as at start (makeGsBackend)
                if (!key || std::strcmp(key, "texUpscale") != 0 || value < 0 || value > 2 || // esrgan: at start only
                    m_renderer->texUpscaleMode() == TexUpscaleMode::Esrgan ||
                    (renderer && std::strcmp(renderer, "native-dx12") == 0))
                    return false;
                static constexpr TexUpscaleMode kModes[] = {TexUpscaleMode::Off, TexUpscaleMode::Xbrz2, TexUpscaleMode::Hybrid2};
                m_renderer->switchTexUpscale(kModes[value]);
                return true;
            }

            // h1 (PS2X_FRAME_RATE above 60, gs_native_frame_rate.cpp): an in-between image into the window, merged as a
            // field's but without its bookkeeping (field count, report, fail/compare checks, read-back). Only while the
            // renderer works (tee mode too: the CPU GS gets the in-between passes as well and is asked for real fields
            // only): else the field's own present alone.
            void PresentBetween(const GSPresentationRequest &request) override
            {
                if (ps2x::fliphold::held(request.dispfb1))
                {
                    noteFlipHeld();
                    return; // cutgone-1220: no in-between from a half-drawn buffer (the window keeps the last picture)
                }
                m_lastRequest = request; // overlay-1212 (RepresentLast)
                m_haveLastRequest = true;
                lbTouch(); // level B
                m_lastDraws = shownDraws(m_lastRequest);
                if (!BetweenShown())
                    return; // nothing shown: no in-between row (the real frame's row keeps running)
                const Timed timed(m_ft, Timed::Between); // PS2X_NATIVE_FRAME_TIMING=1 only
                if (gpuPresent(request, true))
                    return;
                PresentationFrame frame = presentFrame(request, true);
                if (frame)
                    m_presenter->present(frame, m_fields, request.vsyncTick, true);
            }

            bool BetweenShown() const override { return PresentsItself() && m_renderer && m_renderer->error().empty(); }

            // nft-warp (PS2X_FRAME_RATE_WARP=1, gs_native_frame_rate.cpp): the in-between from the last two real pictures.
            bool WarpSupported() const override
            {
                const bool ok = PresentsItself() && m_renderer && m_renderer->exact() && m_renderer->error().empty() && m_device->mergeSupported() &&
                                m_device->warpSupported() && !m_compare && m_dump.empty() && !m_presenter->hashing();
                static std::atomic<int> logged{0};
                if (!ok && m_presenter && m_renderer && m_device && [&] { const int n = logged.fetch_add(1); return n == 0 || n == 5000; }()) // nft-warp-mac: the first call and the 5000th, why the warp is off (the first can be before the renderer is up)
                    std::fprintf(stderr, "[gs] native warp: not supported: presents itself %d, exact %d, renderer error '%s', merge %d, warp device %d, compare %d, dump %d, hashing %d\n",
                                 PresentsItself() ? 1 : 0, m_renderer->exact() ? 1 : 0, m_renderer->error().c_str(), m_device->mergeSupported() ? 1 : 0,
                                 m_device->warpSupported() ? 1 : 0, m_compare ? 1 : 0, m_dump.empty() ? 0 : 1, m_presenter->hashing() ? 1 : 0);
                return ok;
            }

            void noteFlipHeld()
            {
                if (++m_flipHeld == 1u || m_flipHeld % 100u == 0u)
                    std::fprintf(stderr, "[gs] native flip hold: %llu presents showed the last picture (an early flip's buffer was being drawn)\n",
                                 static_cast<unsigned long long>(m_flipHeld));
            }

            bool WarpKeep(const GSPresentationRequest &request) override
            {
                // cutgone-1220: an early flip's buffer is not kept; the shows until the next real picture stay on the newest one.
                m_warpHeld = ps2x::fliphold::held(request.dispfb1);
                const bool anyRing = !holdKeeps(); // PS2X_FLIP_HOLD_KEEP=0: as before
                if (m_warpHeld && m_warpHave && WarpSupported())
                {
                    const bool onScreen = m_presenter->lastFromRing();
                    if (!onScreen && (++m_heldOldRing == 1u || m_heldOldRing % 20u == 0u))
                        std::fprintf(stderr, "[gs] native flip hold: %llu early flips held at the start of a stretch at 30 (the in-betweens' last picture is an older one: %s)\n",
                                     static_cast<unsigned long long>(m_heldOldRing), anyRing ? "shown, PS2X_FLIP_HOLD_KEEP=0" : "not shown, the screen keeps its picture");
                    if (toa::render::heldFlipShowsRing(true, true, onScreen, anyRing))
                    {
                        noteFlipHeld();
                        return true;
                    }
                    m_warpHeld = false;
                    return false; // the ordinary present: the held flip shows the picture on the screen again
                }
                m_warpHeld = false;
                m_lastRequest = request; // overlay-1212 (RepresentLast)
                m_lastRequest.dispfb1 &= ~ps2x::fliphold::kHeldBit; // cutgone-1220: held with no ring yet: kept unheld
                m_haveLastRequest = true;
                lbTouch(); // level B
                m_lastDraws = shownDraws(m_lastRequest);
                if (!WarpSupported())
                    return false;
                const Timed timed(m_ft, Timed::Field);
                return gpuPresent(request, false, false, 1);
            }

            void WarpShow(const GSPresentationRequest &request, float t) override
            {
                lbTouch(); // level B
                if (!m_warpHave || !WarpSupported())
                {
                    toa::render::warpShowSkips().fetch_add(1, std::memory_order_relaxed); // boss-delay-1217: not shown (the wrapper counts it so)
                    return;
                }
                const Timed timed(m_ft, Timed::Between);
                PresentMerge merge = m_warpMerge;
                merge.warp = 2;
                merge.warpT = m_warpHeld ? 1.0f : t; // cutgone-1220
                std::vector<uint8_t> shown;
                if (m_warpDump.size())
                    merge.readback = &shown;
                m_presenter->presentMerged(merge, m_fields, request.vsyncTick, t < 0.999f);
                if (!shown.empty() && shown.size() == static_cast<size_t>(merge.width) * merge.height * 4u)
                {
                    PresentationFrame frame;
                    frame.width = merge.width;
                    frame.height = merge.height;
                    frame.pixels = std::move(shown);
                    char name[64];
                    std::snprintf(name, sizeof(name), "/show%05u-f%05llu-t%04d.ppm", m_warpShowSeq++, static_cast<unsigned long long>(m_fields),
                                  static_cast<int>(t * 1000.0f + 0.5f));
                    writePpm(m_warpDump + name, frame);
                }
            }

            // h1: a real field the in-between images after it stand for. Its bookkeeping as presentFrame's (report,
            // PS2X_NATIVE_FAIL_AT, the renderer check, the field count); its picture only where it is used without the
            // window: PS2X_NATIVE_DUMP(_ALL) and PS2X_NATIVE_COMPARE (tee mode: against the CPU GS). The renderer failed
            // meanwhile (no in-between image shown): the field's own present.
            void FieldHidden(const GSPresentationRequest &request) override
            {
                lbTouch(); // level B
                const Timed timed(m_ft, Timed::Field); // PS2X_NATIVE_FRAME_TIMING=1 only
                if (!BetweenShown())
                {
                    Present(request);
                    return;
                }
                if (!m_dump.empty() || m_compare || shotDue(request))
                {
                    const bool shot = shotDue(request);
                    const PresentationFrame frame = presentFrame(request);
                    if (shot)
                        saveShot(request, frame.pixels, frame.width, frame.height);
                    return;
                }
                m_renderer->trim();
                adaptSubmits(request.vsyncTick);
                report();
                if (m_fields == m_failAt)
                    m_renderer->fail("PS2X_NATIVE_FAIL_AT=" + std::to_string(m_failAt));
                check();
                ++m_fields;
                lbTick(); // level B
                traceAdvance(request.vsyncTick);
            }

            // The GPU merge of the field (n3 S4b): both read circuits' frame buffers in targets, every pixel they show
            // inside them. Not with what needs the picture on the CPU: PS2X_NATIVE_COMPARE (unless
            // PS2X_NATIVE_COMPARE_GPU=1: the merged picture read back and compared), PS2X_NATIVE_DUMP, PS2X_FRAME_HASH.
            // False before anything is done for the field (then presentFrame); the field's bookkeeping as presentFrame's.
            bool gpuPresent(const GSPresentationRequest &request, bool between = false, bool shot = false, uint8_t warp = 0)
            {
                if (!m_renderer || !m_renderer->exact() || !m_renderer->error().empty() || !m_device->mergeSupported() ||
                    (m_compare && !m_compareGpu) || !m_dump.empty() || m_presenter->hashing())
                    return false;
                const auto started = std::chrono::steady_clock::now();
                const bool mmod = ((request.pmode >> 5) & 1u) != 0u, slbg = ((request.pmode >> 7) & 1u) != 0u;
                const bool halfHeight = (request.smode2 & 3u) == 3u;
                Circuit circuits[2] = {decodeCircuit((request.pmode & 1u) != 0u, request.dispfb1, request.display1, halfHeight),
                                             decodeCircuit((request.pmode & 2u) != 0u, request.dispfb2, request.display2, halfHeight)};
                removeFlickerFilter(circuits);
                if (!circuits[0].enabled && !circuits[1].enabled)
                    return false; // nothing shown: presentFrame's empty frame
                int32_t x0 = INT32_MAX, y0 = INT32_MAX, x1 = INT32_MIN, y1 = INT32_MIN, hstep = INT32_MAX, vstep = INT32_MAX;
                for (const Circuit &c : circuits)
                {
                    if (!c.enabled)
                        continue;
                    x0 = std::min(x0, c.dx);
                    y0 = std::min(y0, c.dy);
                    x1 = std::max(x1, c.dx + c.dw);
                    y1 = std::max(y1, c.dy + c.dh);
                    hstep = std::min(hstep, c.hdiv);
                    vstep = std::min(vstep, c.vdiv);
                }
                const uint32_t width = std::min<uint32_t>(2048u, static_cast<uint32_t>((x1 - x0 + hstep - 1) / hstep));
                uint32_t height = std::min<uint32_t>(2048u, static_cast<uint32_t>((y1 - y0 + vstep - 1) / vstep));
                // A movie with black bars in its frames: only the rows that hold the picture (ps2_movie_view.h).
                bool croppedMovie = false;
                if (const ps2_movie_view::Rows movie = m_presenter->movieRows(request.vsyncTick, width, height);
                    movie.count && height == ps2_movie_view::kFrameRows && movie.top + movie.count <= height && !m_compare)
                {
                    y0 += static_cast<int32_t>(movie.top) * vstep;
                    height = movie.count;
                    // PS2X_MOVIE_UPSCALE: only these movies (their rows come from sofdec's table: the ending AS_009, which the
                    // game draws the staff roll over, and a replaced file are whole frames and stay as they are)
                    croppedMovie = movie.count < ps2_movie_view::kFrameRows && width == 512u;
                }
                const uint32_t S = m_renderer->scale();
                // PS2X_MOVIE_UPSCALE (movie_upscale.h): Anime4K mode A on the movie's picture. Nothing is asked of the device
                // outside a movie; its start and end go to the device once each.
                bool upscale = false;
                if (movie_upscale::mode() != movie_upscale::Mode::Off)
                {
                    if (croppedMovie != m_a4kMovie)
                    {
                        m_a4kMovie = croppedMovie;
                        if (croppedMovie)
                            m_device->movieUpscaleBegin();
                        else
                            m_device->movieUpscaleEnd();
                    }
                    upscale = croppedMovie && m_device->movieUpscaleReady(width, height, S);
                }
                PresentMerge merge;
                merge.x0 = x0;
                merge.y0 = y0;
                merge.hstep = hstep;
                merge.vstep = vstep;
                merge.width = width * (upscale ? 2u : S);
                merge.height = height * (upscale ? 2u : S);
                merge.scale = S;
                merge.movieUpscale = upscale;
                merge.mmod = mmod;
                merge.slbg = slbg;
                merge.alp = static_cast<uint32_t>((request.pmode >> 8) & 0xFFu);
                merge.bgcolor = static_cast<uint32_t>(request.bgcolor) & 0x00FFFFFFu;
                for (int i = 0; i < 2; ++i)
                {
                    const Circuit &c = circuits[i];
                    if (!c.enabled)
                        continue;
                    // Every frame buffer pixel the circuit shows must be in the target (compose reads the others from
                    // GS memory): the GS pixel centres of the displayed area, as compose's tables.
                    const uint32_t rows = c.dby + static_cast<uint32_t>((c.dh + c.vdiv - 1) / c.vdiv);
                    MergeCircuit &m = merge.circuits[i];
                    uint32_t targetWidth = 0, targetHeight = 0;
                    if (!m_renderer->frameTarget(c.fbp << 5, c.fbw, c.psm, rows, m.source, m.originY, targetWidth, targetHeight))
                        return cpuFallback(m_renderer->frameMiss(), request, i, c, rows, 0u, 0u, 0u, between); // the CPU merge's readFrame does it again
                    for (uint32_t gx = 0; gx < width; ++gx)
                    {
                        const int32_t rx = x0 + static_cast<int32_t>(gx) * hstep + hstep / 2;
                        const uint32_t col = (static_cast<uint32_t>((rx - c.dx) / c.hdiv) + c.dbx) & 0x7FFu;
                        if (rx >= c.dx && rx < c.dx + c.dw && col >= targetWidth)
                            return cpuFallback("outside width", request, i, c, rows, targetWidth, targetHeight, col, between);
                    }
                    for (uint32_t gy = 0; gy < height; ++gy)
                    {
                        const int32_t ry = y0 + static_cast<int32_t>(gy) * vstep + vstep / 2;
                        const uint32_t row = (static_cast<uint32_t>((ry - c.dy) / c.vdiv) + c.dby) & 0x7FFu;
                        if (ry >= c.dy && ry < c.dy + c.dh && row >= targetHeight)
                            return cpuFallback("outside height", request, i, c, rows, targetWidth, targetHeight, row, between);
                    }
                    m.dx = c.dx;
                    m.dy = c.dy;
                    m.dw = c.dw;
                    m.dh = c.dh;
                    m.hdiv = c.hdiv;
                    m.vdiv = c.vdiv;
                    m.dbx = c.dbx;
                    m.dby = c.dby;
                    const uint32_t psm = c.psm & 0x0Fu;
                    m.format = psm == GS_PSM_CT24 ? 1u : (psm == GS_PSM_CT16 || psm == GS_PSM_CT16S) ? 2u : 0u;
                }
                std::vector<uint8_t> merged;
                const bool compareIt = m_compareGpu && m_compare && !m_authoritative && !between; // else the CPU GS is not fed (tee())
                if (compareIt || (shot && !between))
                    merge.readback = &merged; // n3 S5a: the screenshot is the merged picture too
                // PS2X_NATIVE_FXAA=1 (toa sets it; =0 for tests): the picture that is shown; a compared one stays as the CPU merge makes it.
                static const bool fxaa = [] { const char *v = environment("PS2X_NATIVE_FXAA"); return v && *v != '0'; }();
                merge.fxaa = fxaa && !compareIt && !upscale;
                // PS2X_NATIVE_TITLE_SMOOTH: on by default, on the title screen only; =0 off, =2 every picture (tests).
                static const int titleSmooth = [] { const char *v = environment("PS2X_NATIVE_TITLE_SMOOTH"); return !v || !*v ? 1 : *v == '0' ? 0 : *v == '2' ? 2 : 1; }();
                merge.smooth = !compareIt && !upscale && (titleSmooth == 2 || (titleSmooth == 1 && live::titleScreen.load(std::memory_order_relaxed)));
                if (fxaa)
                {
                    if (m_uiFrom != m_renderer.get())
                    {
                        m_uiFrom = m_renderer.get();
                        m_renderer->keepUiCells();
                    }
                    for (const Circuit &c : circuits)
                        if (c.enabled)
                            if (const std::array<uint32_t, 28> *cells = m_renderer->takeUiCells(c.fbp))
                            {
                                merge.fxaaKeepUi = true;
                                for (size_t y = 0; y < cells->size(); ++y)
                                    merge.uiCells[y] |= (*cells)[y];
                            }
                }
                if (warp == 1)
                {
                    // nft-warp: the field goes into the device's ring (no window present); its merge geometry is kept for the shows.
                    merge.warp = 1;
                    if (m_warpDump.size() && !compareIt && !shot)
                        merge.readback = &merged;
                    m_warpMerge = merge;
                    m_warpMerge.readback = nullptr;
                    for (MergeCircuit &c : m_warpMerge.circuits)
                        c.source = nullptr;
                    m_warpHave = true;
                }
                m_presenter->presentMerged(merge, m_fields, request.vsyncTick, between);
                if (warp == 1 && !merged.empty() && merged.size() == static_cast<size_t>(merge.width) * merge.height * 4u)
                {
                    PresentationFrame real;
                    real.width = merge.width;
                    real.height = merge.height;
                    real.pixels = merged;
                    char name[48];
                    std::snprintf(name, sizeof(name), "/real%05llu.ppm", static_cast<unsigned long long>(m_fields));
                    writePpm(m_warpDump + name, real);
                    merged.clear();
                }
                if (between)
                {
                    m_renderer->trim();
                    return true;
                }
                ++m_gpuPresents;
                m_presentMicros += static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count());
                m_renderer->trim();
                adaptSubmits(request.vsyncTick);
                report();
                if (m_fields == m_failAt)
                    m_renderer->fail("PS2X_NATIVE_FAIL_AT=" + std::to_string(m_failAt));
                check();
                ++m_fields;
                lbTick(); // level B
                traceAdvance(request.vsyncTick);
                if (shot && !between)
                    saveShot(request, merged, merge.width, merge.height);
                if (compareIt && merged.size() == static_cast<size_t>(merge.width) * merge.height * 4u)
                {
                    PresentationFrame native;
                    native.width = merge.width;
                    native.height = merge.height;
                    native.pixels = std::move(merged);
                    native.displayFbp = circuits[0].enabled ? circuits[0].fbp : circuits[1].fbp;
                    native.sourceFbp = native.displayFbp;
                    PresentationFrame cpu = m_inner.Present(request);
                    if (cpu)
                        compare(native, cpu);
                }
                return true;
            }

            // n4c-1: a field gpuPresent leaves to the CPU merge. The first 64 get a line each: why (frameTarget's miss:
            // no view / error / refresh, or a displayed pixel outside the target: outside width / height, with the
            // first column or row it needs), the circuit's frame buffer, the rows shown, the target's size and who
            // queued the present (the EE at its vsync, PS2X_NATIVE_PRESENT_AT_VSYNC, or the main loop). The counts
            // per reason and path go into the report.
            // n4c-2: a present the EE queued at its vsync is declined instead (Present: nothing shown, the field the
            // main loop's) when the field before was merged on the GPU and not declined itself: a frame buffer a
            // present at the field's end finds between its targets (fight-mid: a Z buffer drawn on frame 0's pages
            // drops the frame 0 target about every 600 fields, a draw later remakes it). Never two fields in a row,
            // so a frame buffer that stays outside the targets (boot, uploaded pictures) still gets the CPU merge;
            // not with =wait (tests: every field presented). The main loop's present of a declined field is declined
            // again while there is no target yet (its latch asks again every 250 us, up to 16 times: Present); the field
            // after it has the CPU merge then.
            bool cpuFallback(const char *why, const GSPresentationRequest &request, int circuit, const Circuit &c, uint32_t rows,
                             uint32_t targetWidth, uint32_t targetHeight, uint32_t needs, bool between)
            {
                static const bool declines = []
                {
                    const char *v = std::getenv("PS2X_NATIVE_PRESENT_AT_VSYNC");
                    return !v || std::strcmp(v, "wait") != 0;
                }();
                const bool again = !request.atVsync && m_lastDeclined && request.vsyncTick == m_declinedTick;
                const bool decline = declines && !between && (again || (request.atVsync && m_lastGpu && !m_lastDeclined));
                if (decline)
                {
                    m_declineNow = true;
                    if (again)
                    {
                        ++m_declineTries;
                        ++m_declinedAgain;
                        return false;
                    }
                    ++m_declined;
                }
                else
                {
                    ++m_cpuPresents;
                    static const char *const reasons[5] = {"no view", "error", "refresh", "outside width", "outside height"};
                    for (int r = 0; r < 5; ++r)
                        if (std::strcmp(why, reasons[r]) == 0)
                            ++m_cpuWhy[r];
                    ++m_cpuWhy[request.atVsync ? 5 : 6];
                }
                if (m_cpuFallbackLines < 64u)
                {
                    ++m_cpuFallbackLines;
                    char extra[48] = "";
                    if (targetWidth != 0u || targetHeight != 0u)
                        std::snprintf(extra, sizeof(extra), " target %ux%u, needs %s %u", targetWidth, targetHeight,
                                      std::strcmp(why, "outside width") == 0 ? "column" : "row", needs);
                    std::fprintf(stderr, "[gs] native CPU fallback: field %llu (vsync %llu), %s, circuit %d fbp %x fbw %u psm %x rows %u%s, %s%s%s\n",
                                 static_cast<unsigned long long>(m_fields), static_cast<unsigned long long>(request.vsyncTick), why[0] ? why : "?",
                                 circuit + 1, c.fbp, c.fbw, c.psm, rows, extra, request.atVsync ? "at the EE's vsync" : "main loop",
                                 between ? ", in-between image" : "", decline ? ", declined (no CPU merge: the main loop's field)" : "");
                }
                return false;
            }

            PresentationFrame presentFrame(const GSPresentationRequest &request, bool between = false)
            {
                PresentationFrame native;
                if (between)
                {
                    // h1: the in-between image only. PS2X_NATIVE_DUMP_ALL: as seq<field>-b<i>.ppm, field = the real
                    // image's after it.
                    native = compose(request);
                    m_renderer->trim();
                    if (native && !m_dump.empty() && m_dumpAll != 0u)
                    {
                        m_betweenIndex = m_betweenField == m_fields ? m_betweenIndex + 1u : 1u;
                        m_betweenField = m_fields;
                        char name[48];
                        std::snprintf(name, sizeof(name), "/seq%05llu-b%u.ppm", static_cast<unsigned long long>(m_fields), m_betweenIndex);
                        if (!writePpm(m_dump + name, native))
                            dumpFailed(m_dump + name);
                    }
                    return native;
                }
                if (m_renderer)
                {
                    const auto started = std::chrono::steady_clock::now();
                    native = compose(request);
                    m_presentMicros += static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count());
                    m_renderer->trim();
                    adaptSubmits(request.vsyncTick);
                    report();
                    if (m_fields == m_failAt)
                        m_renderer->fail("PS2X_NATIVE_FAIL_AT=" + std::to_string(m_failAt));
                    check();
                }
                ++m_fields;
                lbTick(); // level B
                traceAdvance(request.vsyncTick);
                if (native && (!m_compare || m_authoritative))
                {
                    if (!m_dump.empty() && m_dumpAll != 0u)
                    {
                        // PS2X_NATIVE_DUMP_ALL=<n>: the first n fields, each as seq<field>.ppm (flicker hunts).
                        --m_dumpAll;
                        char name[32];
                        std::snprintf(name, sizeof(name), "/seq%05llu.ppm", static_cast<unsigned long long>(m_fields - 1u));
                        if (!writePpm(m_dump + name, native))
                            dumpFailed(m_dump + name);
                    }
                    if (!m_dump.empty() && m_compared++ % 10u == 0u)
                        dumpLast(native, nullptr, 0.0);
                    return native;
                }
                PresentationFrame cpu = m_inner.Present(request);
                if (!native)
                    return cpu;
                if (cpu)
                    compare(native, cpu);
                return native;
            }

            bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override
            {
                lbTouch(); // level B
                const Timed timed(m_ft, Timed::BackEnd, FrameTiming::kClear); // PS2X_NATIVE_FRAME_TIMING=1 only
                if (!tee())
                {
                    if (!m_vram || context.frame.fbw == 0u)
                        return false;
                    m_renderer->clear(context, rgba);
                    return true;
                }
                const bool done = m_inner.ClearFramebuffer(context, rgba);
                if (done && m_renderer)
                    m_renderer->clear(context, rgba);
                return done;
            }

            uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override
            {
                lbTouch(); // level B
                const Timed timed(m_ft, Timed::BackEnd, FrameTiming::kLocalToHost); // PS2X_NATIVE_FRAME_TIMING=1 only
                if (!tee())
                {
                    const uint32_t count = static_cast<uint32_t>(
                        std::min<size_t>(maxBytes, m_download.size() > m_downloadPos ? m_download.size() - m_downloadPos : 0u));
                    if (dst && count)
                        std::memcpy(dst, m_download.data() + m_downloadPos, count);
                    m_downloadPos += count;
                    m_cpuReads.localToHostBytes += count;
                    return count;
                }
                const uint32_t bytes = m_inner.ConsumeLocalToHostBytes(dst, maxBytes);
                m_cpuReads.localToHostBytes += bytes;
                if (m_shadow && m_renderer && bytes)
                {
                    for (uint32_t i = 0; i < bytes; ++i)
                    {
                        const size_t at = m_downloadPos + i;
                        const bool have = at < m_download.size();
                        if (have && m_download[at] == dst[i])
                            continue;
                        ++m_sh.bytesDiffering;
                        if (m_sh.lines < 32u)
                        {
                            ++m_sh.lines;
                            std::fprintf(stderr, "[gs] native shadow: local-to-host transfer %llu, byte %zu: CPU GS %02x, native %s%02x\n",
                                         static_cast<unsigned long long>(m_cpuReads.localToHost), at, dst[i], have ? "" : "(none) ",
                                         have ? m_download[at] : 0u);
                        }
                    }
                    m_downloadPos += bytes;
                    m_sh.bytes += bytes;
                }
                return bytes;
            }

            uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override
            {
                const_cast<NativeBackend *>(this)->lbTouch(); // level B
                const Timed timed(m_ft, Timed::BackEnd, FrameTiming::kReadVram); // PS2X_NATIVE_FRAME_TIMING=1 only
                ++m_cpuReads.readVram;
                if (!tee())
                {
                    uint32_t value = 0;
                    m_renderer->readVram(static_cast<uint8_t>(psm), base, bw, x, y, value);
                    return value;
                }
                const uint32_t value = m_inner.ReadVram(psm, base, bw, x, y);
                uint32_t native = 0;
                if (m_shadow && m_renderer && m_renderer->error().empty() &&
                    m_renderer->readVram(static_cast<uint8_t>(psm), base, bw, x, y, native))
                {
                    ++m_sh.readVram;
                    if (native != value)
                    {
                        ++m_sh.readVramDiffering;
                        if (m_sh.lines < 32u)
                        {
                            ++m_sh.lines;
                            std::fprintf(stderr, "[gs] native shadow: ReadVram psm %x block %x bw %u at %u,%u: CPU GS %08x, native %08x\n", psm,
                                         base, bw, x, y, value, native);
                        }
                    }
                }
                return value;
            }

            void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override
            {
                lbTouch(); // level B
                const Timed timed(m_ft, Timed::BackEnd, FrameTiming::kWriteVram); // PS2X_NATIVE_FRAME_TIMING=1 only
                if (tee())
                    m_inner.WriteVram(psm, base, bw, x, y, value);
                if (m_renderer)
                    m_renderer->writeVram(static_cast<uint8_t>(psm), base, bw, x, y, value);
            }

            void SnapshotVram(std::vector<uint8_t> &out) const override
            {
                const_cast<NativeBackend *>(this)->lbTouch(); // level B
                const Timed timed(m_ft, Timed::BackEnd, FrameTiming::kSnapshotVram); // PS2X_NATIVE_FRAME_TIMING=1 only
                ++m_cpuReads.snapshots;
                if (!tee())
                {
                    // Errors: the frame's state stays as it was; check() (the next command) hands over to the CPU GS.
                    m_renderer->syncAll();
                    out.assign(m_memory.data(), m_memory.data() + std::min<size_t>(m_vramSize ? m_vramSize : GSMemory::kSize, GSMemory::kSize));
                    return;
                }
                m_inner.SnapshotVram(out);
                if (m_shadow && m_renderer && m_renderer->error().empty() && m_renderer->syncAll())
                    compareVram(out);
            }
            GSTransferSnapshot GetTransferSnapshot() const override
            {
                const_cast<NativeBackend *>(this)->lbTouch(); // level B
                if (tee())
                    return m_inner.GetTransferSnapshot();
                GSTransferSnapshot s = m_memory.transferSnapshot();
                s.localToHostPendingBytes = m_download.size() > m_downloadPos ? m_download.size() - m_downloadPos : 0u;
                if (s.localToHostPendingBytes)
                    s.direction = 1u;
                return s;
            }
            void VSync(const GSVSyncRegs &regs) override { m_inner.VSync(regs); }
            void GsReset() override { m_inner.GsReset(); }

            bool ExportState(GSBackendState &out) override
            {
                lbTouch(); // level B
                if (m_renderer)
                    m_renderer->settleMask(GSRenderer::MaskRead);
                ++m_cpuReads.exports;
                if (!tee())
                {
                    exportOwn(out);
                    return true;
                }
                const bool ok = m_inner.ExportState(out);
                if (ok && m_shadow && m_renderer && (out.clut != m_memory.clut() || out.clutCbp != m_memory.clutCbp()))
                {
                    ++m_sh.clutDiffering;
                    if (m_sh.lines < 32u)
                    {
                        ++m_sh.lines;
                        std::fprintf(stderr, "[gs] native shadow: state export %llu: the CLUT buffer differs\n",
                                     static_cast<unsigned long long>(m_cpuReads.exports));
                    }
                }
                return ok;
            }

            bool ImportState(const GSBackendState &state) override
            {
                lbTouch(); // level B
                const bool ok = m_inner.ImportState(state);
                m_download = state.localToHost;
                m_downloadPos = static_cast<size_t>(std::min<uint64_t>(state.localToHostReadPos, m_download.size()));
                if (ok && m_renderer)
                {
                    m_renderer->settleMask(GSRenderer::MaskReset);
                    // Initialize (just before) took the state's VRAM; its CLUT buffer and a transfer under way follow.
                    m_memory.setClut(state.clut, state.clutCbp);
                    if (state.transfer.direction == 0u && state.transferState.copiedPixels < state.transferState.totalPixels)
                        m_memory.resumeTransfer(state.transfer, state.transferState.copiedPixels);
                    else
                        m_memory.beginTransfer(GSTransferCommand{});
                }
                return ok;
            }

        private:
            // GS memory as the CPU GS has it (start, save state): the renderer starts again from it.
            void resync()
            {
                if (!m_renderer || !m_vram)
                    return;
                // load() overwrites all of GSMemory next: no read-back of the GPU's pages first (n4-b).
                m_renderer->reset(m_vramSize < GSMemory::kSize);
                m_memory.load(m_vram, m_vramSize);
                m_memory.setClut({}, {});
                m_memory.beginTransfer(GSTransferCommand{});
            }

            struct Source
            {
                bool target = false;
                std::vector<uint32_t> pixels; // the target's, at the output scale
                uint32_t width = 0, height = 0;
            };
            // compose's per-column / per-row tables of a read circuit.
            struct Axis
            {
                std::vector<uint8_t> in;
                std::vector<uint32_t> gs, at;
                void resize(uint32_t n)
                {
                    in.resize(n);
                    gs.resize(n);
                    at.resize(n);
                }
            };
            // Kept between fields (the read-backs are about 10 MB each at 3x).
            Source m_sources[2];
            Axis m_cols[2], m_rows[2];
            std::vector<uint32_t> m_lines[2]; // a row of each circuit's displayed colours

            // The displayed picture at the output scale, merged from the read circuits like the CPU GS does it
            // (GSCpuBackend::PresentFromLocalMemory), each GS pixel's samples taken from the frame buffer's target.
            PresentationFrame compose(const GSPresentationRequest &request)
            {
                PresentationFrame result;
                const bool mmod = ((request.pmode >> 5) & 1u) != 0u, slbg = ((request.pmode >> 7) & 1u) != 0u;
                const uint32_t alp = static_cast<uint32_t>((request.pmode >> 8) & 0xFFu);
                const bool halfHeight = (request.smode2 & 3u) == 3u;
                Circuit circuits[2] = {decodeCircuit((request.pmode & 1u) != 0u, request.dispfb1, request.display1, halfHeight),
                                             decodeCircuit((request.pmode & 2u) != 0u, request.dispfb2, request.display2, halfHeight)};
                removeFlickerFilter(circuits);
                const Circuit &c1 = circuits[0], &c2 = circuits[1];
                if (!c1.enabled && !c2.enabled)
                    return result;
                int32_t x0 = INT32_MAX, y0 = INT32_MAX, x1 = INT32_MIN, y1 = INT32_MIN, hstep = INT32_MAX, vstep = INT32_MAX;
                for (int i = 0; i < 2; ++i)
                {
                    const Circuit &c = circuits[i];
                    m_sources[i].target = false;
                    if (!c.enabled)
                        continue;
                    x0 = std::min(x0, c.dx);
                    y0 = std::min(y0, c.dy);
                    x1 = std::max(x1, c.dx + c.dw);
                    y1 = std::max(y1, c.dy + c.dh);
                    hstep = std::min(hstep, c.hdiv);
                    vstep = std::min(vstep, c.vdiv);
                    const uint32_t rows = c.dby + static_cast<uint32_t>((c.dh + c.vdiv - 1) / c.vdiv);
                    Source &s = m_sources[i];
                    s.target = m_renderer->readFrame(c.fbp << 5, c.fbw, c.psm, rows, s.pixels, s.width, s.height);
                }
                const auto merging = std::chrono::steady_clock::now();
                const uint32_t width = std::min<uint32_t>(2048u, static_cast<uint32_t>((x1 - x0 + hstep - 1) / hstep));
                const uint32_t height = std::min<uint32_t>(2048u, static_cast<uint32_t>((y1 - y0 + vstep - 1) / vstep));
                // No read circuit has a target (the first field of each frame buffer after a state is loaded): every sample of
                // a GS pixel is the same value from GS memory, so the merge runs at the GS's size and each pixel is repeated
                // below. PS2X_NATIVE_MERGE_1X=0 merges at the output size as before (test A/B only).
                static const bool merge1x = []
                {
                    const char *v = environment("PS2X_NATIVE_MERGE_1X");
                    const bool on = !v || *v != '0';
                    std::fprintf(stderr, "[gs] native merge at the GS's size where no buffer has a target: %s\n", on ? "on" : "off (PS2X_NATIVE_MERGE_1X=0)");
                    return on;
                }();
                const uint32_t scale = m_renderer->scale();
                const uint32_t S = merge1x && !m_sources[0].target && !m_sources[1].target ? 1u : scale;
                const uint32_t W = width * S, H = height * S;
                result.width = W;
                result.height = H;
                result.pixels.assign(static_cast<size_t>(W) * H * 4u, 0u);
                const bool is16[2] = {(c1.psm & 0x0Fu) == GS_PSM_CT16 || (c1.psm & 0x0Fu) == GS_PSM_CT16S,
                                      (c2.psm & 0x0Fu) == GS_PSM_CT16 || (c2.psm & 0x0Fu) == GS_PSM_CT16S};
                // Per circuit, output column and row (the centre of the GS pixel each output pixel is in): whether the
                // circuit covers it, its frame buffer pixel (bx, by), and where its sample is in the target's read-back
                // (kOutside: not in the target, read from GS memory). The same arithmetic as a per-pixel loop, once a
                // column and a row.
                constexpr uint32_t kOutside = UINT32_MAX;
                for (int i = 0; i < 2; ++i)
                {
                    const Circuit &c = circuits[i];
                    const Source &s = m_sources[i];
                    Axis &cols = m_cols[i], &rows = m_rows[i];
                    cols.resize(W);
                    rows.resize(H);
                    for (uint32_t ox = 0; ox < W; ++ox)
                    {
                        const int32_t rx = x0 + static_cast<int32_t>(ox / S) * hstep + hstep / 2;
                        cols.in[ox] = c.enabled && rx >= c.dx && rx < c.dx + c.dw;
                        const uint32_t bx = cols.in[ox] ? (static_cast<uint32_t>((rx - c.dx) / c.hdiv) + c.dbx) & 0x7FFu : 0u;
                        cols.gs[ox] = bx;
                        cols.at[ox] = s.target && bx < s.width ? bx * S + ox % S : kOutside;
                    }
                    for (uint32_t oy = 0; oy < H; ++oy)
                    {
                        const int32_t ry = y0 + static_cast<int32_t>(oy / S) * vstep + vstep / 2;
                        rows.in[oy] = c.enabled && ry >= c.dy && ry < c.dy + c.dh;
                        const uint32_t by = rows.in[oy] ? (static_cast<uint32_t>((ry - c.dy) / c.vdiv) + c.dby) & 0x7FFu : 0u;
                        rows.gs[oy] = by;
                        rows.at[oy] = s.target && by < s.height ? (by * S + oy % S) * s.width * S : kOutside;
                    }
                }
                // A row of a circuit's displayed colours (RGBA8, the CRTC's view of its format) where it covers the row:
                // the samples first, then the format conversion in one loop per format.
                const auto readRow = [&](int i, uint32_t oy, uint32_t *line)
                {
                    const Circuit &c = circuits[i];
                    const Axis &cols = m_cols[i];
                    const uint32_t row = m_rows[i].at[oy];
                    const uint32_t *samples = row != kOutside ? m_sources[i].pixels.data() + row : nullptr;
                    const uint32_t by = m_rows[i].gs[oy];
                    for (uint32_t ox = 0; ox < W; ++ox)
                    {
                        if (!cols.in[ox])
                            continue;
                        const uint32_t col = cols.at[ox];
                        line[ox] = samples && col != kOutside ? (is16[i] ? GSRenderer::packCt16(samples[col]) : samples[col])
                                                              : m_memory.read(c.psm, c.fbp << 5, c.fbw, cols.gs[ox], by);
                    }
                    switch (c.psm & 0x0Fu)
                    {
                    case GS_PSM_CT24:
                        for (uint32_t ox = 0; ox < W; ++ox)
                            line[ox] = displayPixel(GS_PSM_CT24, line[ox]);
                        break;
                    case GS_PSM_CT16:
                    case GS_PSM_CT16S:
                        for (uint32_t ox = 0; ox < W; ++ox)
                            line[ox] = displayPixel(GS_PSM_CT16, line[ox]);
                        break;
                    default:
                        break;
                    }
                };
                m_lines[0].resize(W);
                m_lines[1].resize(W);
                uint32_t *line1 = m_lines[0].data(), *line2 = m_lines[1].data();
                // Without branches per pixel (it vectorizes): circuit 2 (or BGCOLOR with SLBG, or BGCOLOR where only
                // circuit 1 covers) under circuit 1 blended in by its factor; a factor of 0 where circuit 1 does not cover
                // leaves what is under it, and nothing covering leaves black. Alpha is always 0xFF.
                const uint32_t bg = static_cast<uint32_t>(request.bgcolor) & 0x00FFFFFFu;
                for (uint32_t oy = 0; oy < H; ++oy)
                {
                    uint8_t *row = result.pixels.data() + static_cast<size_t>(oy) * W * 4u;
                    const bool row1 = m_rows[0].in[oy] != 0u, row2 = m_rows[1].in[oy] != 0u;
                    if (row1)
                        readRow(0, oy, line1);
                    if (row2 && !slbg)
                        readRow(1, oy, line2);
                    const uint8_t *cols1 = m_cols[0].in.data(), *cols2 = m_cols[1].in.data();
                    const uint32_t rowMask1 = row1 ? 1u : 0u, rowMask2 = row2 ? 1u : 0u, line2Mask = slbg ? 0u : 1u;
                    for (uint32_t ox = 0; ox < W; ++ox)
                    {
                        const uint32_t m1 = cols1[ox] & rowMask1, m2 = cols2[ox] & rowMask2;
                        const uint32_t color2 = line2[ox]; // loaded unconditionally: a select, not a branch
                        const uint32_t under = (m2 & line2Mask) != 0u ? color2 : bg;
                        const uint32_t base = (m1 | m2) != 0u ? under : 0u;
                        const uint32_t color = line1[ox];
                        const uint32_t factor = m1 != 0u ? (mmod ? alp : std::min<uint32_t>(255u, (color >> 24) * 2u)) : 0u;
                        const uint32_t out = blendChannel(color & 0xFFu, base & 0xFFu, factor) |
                                             (blendChannel((color >> 8) & 0xFFu, (base >> 8) & 0xFFu, factor) << 8) |
                                             (blendChannel((color >> 16) & 0xFFu, (base >> 16) & 0xFFu, factor) << 16) | 0xFF000000u;
                        std::memcpy(row + ox * 4u, &out, 4);
                    }
                }
                if (S != scale)
                {
                    const uint32_t outW = W * scale;
                    std::vector<uint8_t> pixels;
                    pixels.reserve(static_cast<size_t>(outW) * H * scale * 4u);
                    m_lines[0].resize(outW);
                    for (uint32_t y = 0; y < H; ++y)
                    {
                        const uint8_t *from = result.pixels.data() + static_cast<size_t>(y) * W * 4u;
                        uint32_t *to = m_lines[0].data();
                        for (uint32_t x = 0; x < W; ++x)
                        {
                            uint32_t pixel;
                            std::memcpy(&pixel, from + x * 4u, 4);
                            for (uint32_t k = 0; k < scale; ++k)
                                *to++ = pixel;
                        }
                        const uint8_t *line = reinterpret_cast<const uint8_t *>(m_lines[0].data());
                        for (uint32_t k = 0; k < scale; ++k)
                            pixels.insert(pixels.end(), line, line + static_cast<size_t>(outW) * 4u);
                    }
                    result.pixels = std::move(pixels);
                    result.width = outW;
                    result.height = H * scale;
                }
                result.displayFbp = c1.enabled ? c1.fbp : c2.fbp;
                result.sourceFbp = result.displayFbp;
                m_mergeMicros += static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - merging).count());
                return result;
            }

            // PS2X_NATIVE_COMPARE: the field box-filtered to 1x against the CPU GS's, PSNR over RGB.
            void compare(const PresentationFrame &native, const PresentationFrame &cpu)
            {
                const uint32_t S = m_renderer ? m_renderer->scale() : 1u;
                double sq = 0.0;
                const bool sameSize = native.width == cpu.width * S && native.height == cpu.height * S;
                if (sameSize)
                    for (uint32_t y = 0; y < cpu.height; ++y)
                        for (uint32_t x = 0; x < cpu.width; ++x)
                            for (uint32_t ch = 0; ch < 3; ++ch)
                            {
                                uint32_t sum = 0;
                                for (uint32_t sy = 0; sy < S; ++sy)
                                    for (uint32_t sx = 0; sx < S; ++sx)
                                        sum += native.pixels[(static_cast<size_t>(y * S + sy) * native.width + x * S + sx) * 4u + ch];
                                const double d = static_cast<double>(sum) / (S * S) - cpu.pixels[(static_cast<size_t>(y) * cpu.width + x) * 4u + ch];
                                sq += d * d;
                            }
                const double samples = static_cast<double>(cpu.width) * cpu.height * 3.0;
                const double psnr = !sameSize ? -1.0 : sq == 0.0 ? 99.0 : 10.0 * std::log10(255.0 * 255.0 * samples / sq);
                if (!m_dump.empty() && psnr < 20.0 && m_dumped < 8)
                {
                    ++m_dumped;
                    const std::string base = m_dump + "/field" + std::to_string(m_fields);
                    if (!writePpm(base + "_native.ppm", native) || !writePpm(base + "_gs.ppm", cpu))
                        dumpFailed(base);
                }
                if (!m_dump.empty() && sameSize && m_compared++ % 10u == 0u)
                    dumpLast(native, &cpu, psnr);
                if (m_compare && m_renderer)
                {
                    const GSRenderer::Stats &st = m_renderer->stats();
                    std::fprintf(m_compare, "%llu,%.2f,%u,%u,%u,%zu,%zu,%u,%u,%u,%u\n", static_cast<unsigned long long>(m_fields), psnr,
                                 cpu.width, cpu.height, S, m_renderer->targetCount(), m_renderer->textureCount(), st.draws, st.targetReads,
                                 st.targetsCreated, st.targetsDropped);
                    std::fflush(m_compare);
                }
            }

            // PS2X_NATIVE_DUMP: the latest field (and the CPU GS's), written aside and renamed, so a killed game leaves a
            // whole pair (the field in last.txt).
            void dumpLast(const PresentationFrame &native, const PresentationFrame *cpu, double psnr)
            {
                // m_fields was counted up in Present before this.
                const unsigned long long field = static_cast<unsigned long long>(m_fields - 1u);
                if (!writePpm(m_dump + "/last_native.tmp", native) || (cpu && !writePpm(m_dump + "/last_gs.tmp", *cpu)))
                    return dumpFailed(m_dump + "/last_native.tmp");
                for (const char *name : {"/last_native", "/last_gs"})
                {
                    if (!cpu && name[6] == 'g')
                        continue;
                    std::remove((m_dump + name + ".ppm").c_str()); // Windows' rename does not replace
                    std::rename((m_dump + name + ".tmp").c_str(), (m_dump + name + ".ppm").c_str());
                }
                if (std::FILE *f = std::fopen((m_dump + "/last.txt").c_str(), "w"))
                {
                    if (cpu)
                        std::fprintf(f, "field %llu, %.2f dB\n", field, psnr);
                    else
                        std::fprintf(f, "field %llu\n", field);
                    std::fclose(f);
                }
                if (!m_dumpAnnounced)
                {
                    m_dumpAnnounced = true;
                    std::fprintf(stderr, "[gs] native: PS2X_NATIVE_DUMP: field %llu written to %s/last_native.ppm\n", field, m_dump.c_str());
                }
            }

            // n3 S5a: the next asked screenshot is due at this real field.
            GSPresentationRequest m_lastRequest{}; // overlay-1212 (RepresentLast)
            uint64_t m_flipHeld = 0;  // cutgone-1220: presents that showed the last picture for an early flip
            bool m_warpHeld = false;  // cutgone-1220: the newest real picture was held (WarpShow shows it whole)
            bool m_haveLastRequest = false;

            bool shotDue(const GSPresentationRequest &request) const
            {
                return !m_shotFields.empty() && request.vsyncTick >= m_shotFields.back();
            }

            // n3 S5a: the field's merged picture (empty: nothing shown, a minimized window or a failed read-back) as
            // field-<tick>.png; the asked field is done either way (one try, as the main loop's).
            void saveShot(const GSPresentationRequest &request, const std::vector<uint8_t> &rgba, uint32_t width, uint32_t height)
            {
                m_shotFields.pop_back();
                const std::string path =
                    (std::filesystem::path(m_shotDir) / ("field-" + std::to_string(request.vsyncTick) + ".png")).string();
                std::string error = "no picture (nothing shown, the window minimized or the read-back failed)";
                if (!rgba.empty() && png::writeRgba(path, rgba.data(), rgba.size(), width, height, error))
                {
                    ++m_shots;
                    return;
                }
                std::fprintf(stderr, "[gs] native: screenshot %s not saved: %s\n", path.c_str(), error.c_str());
            }

            void dumpFailed(const std::string &path)
            {
                if (!m_dumpFailed)
                    std::fprintf(stderr, "[gs] native: PS2X_NATIVE_DUMP: %s cannot be written (%s)\n", path.c_str(), std::strerror(errno));
                m_dumpFailed = true;
            }

            // A line every 600 fields or 10 s (a slow GPU path still reports) on stderr: the renderer's counters so far.
            // n4-6: the GS worker only copies the counters (ReportSnapshot); a reporter thread formats and writes them, so
            // a slow stderr (a console, a full pipe) never holds a present. always (a GPU path failure, the close): written
            // here, after the reporter wrote what it had. PS2X_NATIVE_REPORT_SYNC=1: every report written here (A/B).
            void report(bool always = false)
            {
                if (!m_renderer)
                    return;
                const auto now = std::chrono::steady_clock::now();
                if (!always && m_fields % 600u != 0u && now - m_lastReport < std::chrono::seconds(10))
                    return;
                m_lastReport = now;
                ReportSnapshot s;
                s.fields = m_fields;
                s.gsCpu = toa::render::threadCpuNow();
                s.st = m_renderer->stats();
                s.textures = m_renderer->textureCount();
                s.textureBytes = m_renderer->textureBytes();
                s.targets = m_renderer->targetCount();
                s.dc = m_device->counters();
                if (m_waitStats)
                    s.sites = m_device->waitSites();
                s.cpuReads = m_cpuReads;
                s.sh = m_sh;
                s.presentMicros = m_presentMicros;
                s.mergeMicros = m_mergeMicros;
                s.gpuPresents = m_gpuPresents;
                s.cpuPresents = m_cpuPresents;
                s.declined = m_declined;
                s.declinedAgain = m_declinedAgain;
                s.declinedLate = m_declinedLate;
                std::copy(std::begin(m_cpuWhy), std::end(m_cpuWhy), std::begin(s.cpuWhy));
                s.presenter = m_presenter && m_presenter->attached();
                s.gpuMemory = m_renderer->gpuMemory();
                s.shadow = m_shadow;
                s.copyMicros = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - now).count());
                if (always || m_reportSync)
                {
                    stopReporter();
                    writeReport(s);
                    return;
                }
                postReport(s);
            }

            // The CPU GS gets the commands too (tee and shadow), or takes over after the GPU path failed in B mode.
            bool tee() const { return !m_authoritative || !m_renderer; }

            // B's save-state part (GSCpuBackend::ExportState's fields) from GSMemory: no texture cache page.
            void exportOwn(GSBackendState &out)
            {
                out.clut = m_memory.clut();
                out.clutCbp = m_memory.clutCbp();
                out.cachePageBase = UINT32_MAX;
                out.cacheBytes.fill(0u);
                out.transfer = m_memory.transfer();
                out.transferState = m_memory.transferSnapshot();
                out.localToHost = m_download;
                out.localToHostReadPos = m_downloadPos;
            }

            // A VRAM snapshot of the CPU GS against GSMemory after every target's drawn pages came back, page by page.
            void compareVram(const std::vector<uint8_t> &cpu) const
            {
                constexpr size_t kPage = 8192;
                const size_t pages = std::min<size_t>(cpu.size(), GSMemory::kSize) / kPage;
                const std::bitset<512> &drawn = m_renderer->gpuPages();
                uint32_t drawnDiffering = 0, notDrawnDiffering = 0, first = UINT32_MAX;
                for (size_t page = 0; page < pages && page < 512; ++page)
                {
                    if (std::memcmp(cpu.data() + page * kPage, m_memory.data() + page * kPage, kPage) == 0)
                        continue;
                    if (drawn[page])
                        ++drawnDiffering;
                    else
                    {
                        ++notDrawnDiffering;
                        first = std::min(first, static_cast<uint32_t>(page));
                    }
                }
                ++m_sh.snapshots;
                m_sh.pagesDrawn += drawnDiffering;
                m_sh.pagesNotDrawn += notDrawnDiffering;
                // Every snapshot (save states only: rare), with each target's pixels compared in its own format.
                GSMemory cpuMemory;
                cpuMemory.load(cpu.data(), std::min<size_t>(cpu.size(), GSMemory::kSize));
                for (const GSRenderer::TargetInfo &t : m_renderer->targetInfo())
                {
                    const bool c16 = !t.depth && (t.psm == GS_PSM_CT16 || t.psm == GS_PSM_CT16S);
                    uint64_t pixels = 0, differing = 0, rgbDiffering = 0;
                    uint32_t largest = 0, largestRgb = 0, largestAlpha = 0;
                    double squares = 0.0;
                    for (uint32_t y = 0; y < t.height; ++y)
                        for (uint32_t x = 0; x < t.width; ++x)
                        {
                            const uint32_t a = cpuMemory.read(t.psm, t.block, t.bw, x, y), b = m_memory.read(t.psm, t.block, t.bw, x, y);
                            ++pixels;
                            if (a == b)
                                continue;
                            ++differing;
                            if (t.depth)
                            {
                                largest = std::max(largest, a > b ? a - b : b - a);
                                continue;
                            }
                            bool rgb = false;
                            for (uint32_t c = 0; c < 4; ++c)
                            {
                                // 16-bit: 5-bit channels (and the alpha bit) widened to 8 bits; 32-bit: the bytes.
                                const uint32_t ca = c16 ? ((a >> (5 * c)) & (c == 3 ? 1u : 31u)) * (c == 3 ? 255u : 255u / 31u) : (a >> (8 * c)) & 255u;
                                const uint32_t cb = c16 ? ((b >> (5 * c)) & (c == 3 ? 1u : 31u)) * (c == 3 ? 255u : 255u / 31u) : (b >> (8 * c)) & 255u;
                                const uint32_t d = ca > cb ? ca - cb : cb - ca;
                                if (c == 3)
                                    largestAlpha = std::max(largestAlpha, d);
                                else
                                {
                                    largestRgb = std::max(largestRgb, d);
                                    squares += static_cast<double>(d) * d;
                                    rgb = rgb || d != 0;
                                }
                            }
                            rgbDiffering += rgb ? 1u : 0u;
                        }
                    if (t.depth)
                        std::fprintf(stderr, "[gs] native shadow:   target %x bw %u psm %x %ux%u (Z): %llu of %llu values differ, largest difference %u\n",
                                     t.block, t.bw, t.psm, t.width, t.height, static_cast<unsigned long long>(differing),
                                     static_cast<unsigned long long>(pixels), largest);
                    else
                    {
                        const double mse = pixels ? squares / (static_cast<double>(pixels) * 3.0) : 0.0;
                        std::fprintf(stderr,
                                     "[gs] native shadow:   target %x bw %u psm %x %ux%u: %llu of %llu pixels differ, in RGB %llu (largest %u, PSNR "
                                     "%.1f dB), alpha largest %u\n",
                                     t.block, t.bw, t.psm, t.width, t.height, static_cast<unsigned long long>(differing),
                                     static_cast<unsigned long long>(pixels), static_cast<unsigned long long>(rgbDiffering), largestRgb,
                                     mse > 0.0 ? 10.0 * std::log10(255.0 * 255.0 / mse) : 99.0, largestAlpha);
                    }
                }
                std::fprintf(stderr,
                             "[gs] native shadow: VRAM snapshot %llu at field %llu (%zu bytes): %zu targets, %zu pages drawn on the GPU so far; "
                             "pages differing: %u not drawn (first %x), %u drawn\n",
                             static_cast<unsigned long long>(m_cpuReads.snapshots), static_cast<unsigned long long>(m_fields), cpu.size(),
                             m_renderer->targetCount(), drawn.count(), notDrawnDiffering, first == UINT32_MAX ? 0u : first, drawnDiffering);
            }

            // The GPU path failed: said once with the counters at that point, the CPU GS's frames from now on.
            void check()
            {
                if (!m_renderer || m_renderer->error().empty())
                    return;
                std::fprintf(stderr, "[gs] native renderer: %s; showing the CPU GS's frames from here on\n", m_renderer->error().c_str());
                report(true);
                if (m_authoritative && m_vram)
                {
                    // No CPU GS ran: it takes over from GSMemory and its CLUT and transfer state, with every target's
                    // drawn pages brought back first when the device still works (else they are lost: a glitch until
                    // the game draws them again).
                    const bool rescued = m_renderer->rescue();
                    std::fprintf(stderr, "[gs] native renderer: the CPU GS takes over from the renderer's GS memory (%s)\n",
                                 rescued ? "every drawn page brought back" : "pages drawn on the GPU since their last read-back lost");
                    GSBackendState state;
                    exportOwn(state);
                    std::memcpy(m_vram, m_memory.data(), std::min<size_t>(m_vramSize, GSMemory::kSize));
                    m_inner.ImportState(state);
                }
                // Level B: nothing draws the runs from here on, so the VU side runs them again. Before the reset: g_ready stayed true and
                // their geometry was gone until a restart. lbReal keeps it false while there is no renderer.
                if (s_lbOwner.load() == this)
                    toa_lbgpu::g_ready.store(false, std::memory_order_release);
                m_renderer.reset();
            }

            GSCpuBackend m_inner;
            GSMemory m_memory;
            std::unique_ptr<Device> m_device;
            std::unique_ptr<GSRenderer> m_renderer;
            // submit_adapt.h, on the GS thread only: after a field's trim() no scope is open and no draw is kept, and what was sent stays as it is, so the
            // way changes without a wait and the pictures are the same.
            bool m_adaptOn = false;
            uint32_t m_adaptFlip = 0u, m_adaptLines = 0u;
            uint64_t m_adaptChanges = 0u, m_adaptFields = 0u, m_adaptWhole = 0u;
            int64_t m_adaptCpu = -1;
            SubmitAdapt m_adapt;
            void adaptSubmits(uint64_t tick)
            {
                if (!m_adaptOn)
                    return;
                bool whole = m_adapt.whole(), changed = false;
                if (m_adaptFlip)
                {
                    whole = (m_adaptFields / m_adaptFlip) % 2u == 1u;
                    changed = m_adaptFields != 0u && m_adaptFields % m_adaptFlip == 0u;
                }
                else
                {
                    const int64_t cpu = threadCpuNow();
                    changed = m_adapt.step(tick, threadCpuMs(m_adaptCpu, cpu), fieldTicksAt60().load(std::memory_order_relaxed));
                    whole = m_adapt.whole();
                    m_adaptCpu = cpu;
                }
                ++m_adaptFields;
                m_adaptWhole += whole;
                m_renderer->changeScopeDefer(whole);
                m_device->setSubmitChunks(!whole);
                if (!changed)
                    return;
                ++m_adaptChanges;
                constexpr uint32_t kLines = 200u;
                if (m_adaptLines < kLines)
                    std::fprintf(stderr, "[gs] native submit adapt: tick %llu, %s (GS thread %.1f ms a tick), change %llu, whole in %llu of %llu fields%s\n",
                                 static_cast<unsigned long long>(tick), whole ? "whole fields" : "in pieces", m_adapt.mean(), static_cast<unsigned long long>(m_adaptChanges),
                                 static_cast<unsigned long long>(m_adaptWhole), static_cast<unsigned long long>(m_adaptFields), ++m_adaptLines == kLines ? "; no more of these lines" : "");
            }
            std::unique_ptr<NativePresenter> m_presenter; // n3 S4: made at AttachPresentWindow
            // level B state (GS thread)
            int m_lbMode = 0;
            uint32_t m_lbOpen = 0u, m_lbPasses = 0u, m_lbKind = 0u, m_lbGroupKind = 0u;
            bool m_lbCut = false, m_lbGroupCut = false; // the open run's and the pending group's: cut at the camera (vs_vu1_cut)
            uint32_t m_lbLastSeq = 0u; // mode 4: the last begin marker's seq
            uint64_t m_lbVuLast[21] = {}; // mode 4: the VU side's counts at the last [lbgpu] line
            bool m_lbKnown = false, m_lbFallback = false, m_lbAny = false;
            GSDrawState m_lbState[2];
            GSPrimitiveBatch m_lbGroupBatch;
            std::vector<uint32_t> m_lbGroup;
            toa_lbgpu::GsCounters m_lbLast;
            uint64_t m_lbLastField = 0u;
            uint32_t m_lbTraced = 0u;
            std::string m_lbTraceLine;
            std::chrono::steady_clock::time_point m_lbLastReport = std::chrono::steady_clock::now();
            std::chrono::steady_clock::time_point m_lbLastFlights = std::chrono::steady_clock::now();
            std::vector<uint32_t> m_lbFlightBuf;
            std::map<int, uint64_t> m_lbBreaks;
            uint8_t *m_vram = nullptr;
            uint32_t m_vramSize = 0;
            uint64_t m_fields = 0;
            uint64_t m_traceField = ~0ull; // PS2X_NATIVE_DRAW_TRACE: the vsync tick that ends the traced field
            uint32_t m_traceFields = 1;
            uint64_t m_traceStartTick = 0;
            bool m_traceArmed = false, m_traceDone = false;
            // After each field's vsync: the trace starts with the draws that follow the vsync before the traced one, and ends at the traced vsync.
            void traceAdvance(uint64_t tick)
            {
                if (m_renderer)
                    m_renderer->setGuestTick(tick); // after each field's vsync: the EE tick the next draws belong to (esrgan item picture)
                if (m_traceField == ~0ull || !m_renderer)
                    return;
                if (m_traceArmed)
                {
                    // The window ends when the EE's vsync count has advanced by n ticks, not after n calls: the backend can be called twice for one tick (seen in
                    // a run with MTVU on: tick 393607 twice), which ended a one-field trace at once with 0 draws on the Mac.
                    if (tick >= m_traceStartTick + m_traceFields)
                    {
                        m_renderer->traceMark(tick);
                        m_renderer->setDrawTrace(false, m_traceField);
                        m_traceArmed = false;
                        m_traceDone = true;
                    }
                    else
                        m_renderer->traceMark(tick);
                }
                else if (!m_traceDone && tick + 1u >= m_traceField)
                {
                    m_renderer->setDrawTrace(true, m_traceField);
                    m_traceArmed = true;
                    m_traceStartTick = tick;
                }
            }
            // How often the CPU reads GS memory (finding 011 section 3.19, B0): what a GPU-authoritative back end must
            // answer from its targets. Mutable: ReadVram and SnapshotVram are const (all calls come on the GS worker).
            struct CpuReads
            {
                uint64_t localToHost = 0, localToHostBytes = 0, localToLocal = 0, readVram = 0, snapshots = 0, exports = 0;
            };
            mutable CpuReads m_cpuReads;
            // Time in compose(): the shown frame read back from its target (with the syncs it needs) and merged on the
            // CPU, before the frame goes to the window (decision 6 removes both).
            uint64_t m_presentMicros = 0, m_mergeMicros = 0;
            // n3 S4b: fields merged on the GPU into the window, and the ones gpuPresent left to the CPU merge (a frame
            // buffer not, or not all, in a target). PS2X_NATIVE_COMPARE_GPU=1 (with PS2X_NATIVE_COMPARE): the GPU merge
            // read back and compared instead of the CPU merge.
            uint64_t m_gpuPresents = 0, m_cpuPresents = 0;
            uint64_t m_cpuWhy[7] = {}; // cpuFallback's reasons (5), then at the EE's vsync, main loop
            uint32_t m_cpuFallbackLines = 0;
            // n4c-2 (cpuFallback): declined at-vsync presents; the miss of the present running now; the last present
            // a GPU merge / declined.
            uint64_t m_declined = 0;
            bool m_declineNow = false, m_lastGpu = false, m_lastDeclined = false;
            // The last declined field: its tick, the main loop's presents of it declined too, whether the next field came
            // first; the report's counts.
            uint64_t m_declinedTick = 0, m_declinedAgain = 0, m_declinedLate = 0;
            uint32_t m_declineTries = 0;
            bool m_declineLate = false;
            bool m_compareGpu = false;
            // n3 S5a: PS2X_SCREENSHOT_DIR (empty: off), the asked ticks left (the next one last) and the pictures saved.
            std::string m_shotDir;
            std::vector<uint64_t> m_shotFields;
            uint64_t m_shots = 0;
            bool m_shotNoted = false; // the PS2X_SCREENSHOT_DIR line, once, at the first attach
            // PS2X_NATIVE_REFERENCE=shadow (B2): the renderer's own answer to every CPU read of GS memory, compared with
            // the CPU GS's, which is the one used. Pages no target drew must match to the byte; drawn pages differ by
            // the rasterizers' rounding (finding 011 section 3.19).
            bool m_shadow = false;
            bool m_authoritative = false; // PS2X_NATIVE_REFERENCE=0 (B)
            uint64_t m_failAt = UINT64_MAX; // PS2X_NATIVE_FAIL_AT
            // The renderer's bytes of the current local-to-host transfer (B: what the EE reads; shadow: compared).
            std::vector<uint8_t> m_download;
            mutable size_t m_downloadPos = 0;
            struct Shadow
            {
                uint64_t bytes = 0, bytesDiffering = 0, readVram = 0, readVramDiffering = 0, snapshots = 0, pagesDrawn = 0,
                         pagesNotDrawn = 0, clutDiffering = 0;
                uint32_t lines = 0; // mismatch lines logged (the first 32)
            };
            mutable Shadow m_sh;
            // n4-6: report()'s counters, copied on the GS worker (plain data) for the reporter thread.
            struct ReportSnapshot
            {
                uint64_t fields = 0;
                int64_t gsCpu = -1; // the GS thread's CPU clock when the snapshot was taken (nft-warp stamps line)
                GSRenderer::Stats st;
                size_t textures = 0, textureBytes = 0, targets = 0;
                DeviceCounters dc;
                WaitSiteCounters sites; // PS2X_NATIVE_WAIT_STATS=1 only
                CpuReads cpuReads;
                Shadow sh;
                uint64_t presentMicros = 0, mergeMicros = 0, gpuPresents = 0, cpuPresents = 0;
                uint64_t cpuWhy[7] = {};
                uint64_t declined = 0, declinedAgain = 0, declinedLate = 0;
                uint64_t copyMicros = 0; // the worker's copy
                bool presenter = false, gpuMemory = false, shadow = false;
            };

            static void appendf(std::string &out, const char *format, ...)
            {
                char line[1536];
                va_list args;
                va_start(args, format);
                const int n = std::vsnprintf(line, sizeof line, format, args);
                va_end(args);
                if (n > 0)
                    out.append(line, std::min<size_t>(static_cast<size_t>(n), sizeof line - 1));
            }

            // The report's lines, built from the snapshot alone (the reporter thread touches nothing else of the back
            // end's but the write times below), then one write.
            void writeReport(const ReportSnapshot &s)
            {
                std::string out;
                out.reserve(2048);
                appendf(out,
                             "[gs] native: field %llu, %u batches, %u draws, %u textures (%u hits; %zu kept, %zu MB), targets %zu (%u made, %u "
                             "dropped, %u read back); GPU round trips %llu (ms waiting %llu); ms in read-backs %llu, targets made %llu, "
                             "decoding %llu; %u textures made from targets on the GPU; CPU reads of GS memory: %llu local-to-host transfers "
                             "(%llu KB), %llu local-to-local, %llu ReadVram, %llu VRAM snapshots, %llu state exports; ms presenting %llu (other targets "
                             "read back %llu, the shown frame read back %llu of which waiting for the GPU %llu, CPU merge %llu); GPU submissions %llu\n",
                             static_cast<unsigned long long>(s.fields), s.st.batches, s.st.draws, s.st.textures, s.st.textureHits, s.textures,
                             s.textureBytes >> 20u, s.targets, s.st.targetsCreated, s.st.targetsDropped, s.st.targetReads,
                             static_cast<unsigned long long>(s.dc.waits), static_cast<unsigned long long>(s.dc.waitMicros / 1000u),
                             static_cast<unsigned long long>(s.st.syncMicros / 1000u), static_cast<unsigned long long>(s.st.createMicros / 1000u),
                             static_cast<unsigned long long>(s.st.decodeMicros / 1000u), s.st.gpuTextures,
                             static_cast<unsigned long long>(s.cpuReads.localToHost),
                             static_cast<unsigned long long>(s.cpuReads.localToHostBytes >> 10u),
                             static_cast<unsigned long long>(s.cpuReads.localToLocal),
                             static_cast<unsigned long long>(s.cpuReads.readVram),
                             static_cast<unsigned long long>(s.cpuReads.snapshots),
                             static_cast<unsigned long long>(s.cpuReads.exports), static_cast<unsigned long long>(s.presentMicros / 1000u),
                             static_cast<unsigned long long>(s.st.frameSyncMicros / 1000u), static_cast<unsigned long long>(s.st.frameReadMicros / 1000u),
                             static_cast<unsigned long long>(s.st.frameWaitMicros / 1000u), static_cast<unsigned long long>(s.mergeMicros / 1000u),
                             static_cast<unsigned long long>(s.dc.submits));
                if (s.presenter)
                    appendf(out, "[gs] native present: %llu fields merged on the GPU, %llu left to the CPU merge, %llu declined at the EE's vsync "
                                 "(the main loop's present of them declined %llu times, %llu shown with the next field)\n",
                                 static_cast<unsigned long long>(s.gpuPresents), static_cast<unsigned long long>(s.cpuPresents),
                                 static_cast<unsigned long long>(s.declined), static_cast<unsigned long long>(s.declinedAgain),
                                 static_cast<unsigned long long>(s.declinedLate));
                if (s.presenter && s.cpuPresents != 0u)
                    appendf(out, "[gs] native CPU fallbacks: no view %llu, error %llu, refresh %llu, outside width %llu, outside height %llu; "
                                 "at the EE's vsync %llu, main loop %llu\n",
                            static_cast<unsigned long long>(s.cpuWhy[0]), static_cast<unsigned long long>(s.cpuWhy[1]),
                            static_cast<unsigned long long>(s.cpuWhy[2]), static_cast<unsigned long long>(s.cpuWhy[3]),
                            static_cast<unsigned long long>(s.cpuWhy[4]), static_cast<unsigned long long>(s.cpuWhy[5]),
                            static_cast<unsigned long long>(s.cpuWhy[6]));
                if (s.gpuMemory)
                    appendf(out,
                                 "[gs] native GPU memory: %u uploads (%u pages), %u target stores, %u GPU decodes, fetches to the CPU: "
                                 "%u textures, %u writes, %u reads (%u pages), %u conflicts, ms %llu\n",
                                 s.st.mirrorUploads, s.st.mirrorUploadPages, s.st.mirrorStores, s.st.gpuDecodes, s.st.fetches[GSRenderer::FetchTexture],
                                 s.st.fetches[GSRenderer::FetchWrite], s.st.fetches[GSRenderer::FetchRead], s.st.fetchPages, s.st.mirrorConflicts,
                                 static_cast<unsigned long long>(s.st.mirrorMicros / 1000u));
                if (s.dc.arenaChunks)
                    appendf(out, "[gs] native upload arena: %llu chunks made (%llu large), %llu MB now, peak %llu MB, %llu cap drains\n",
                            static_cast<unsigned long long>(s.dc.arenaChunks), static_cast<unsigned long long>(s.dc.arenaLarge),
                            static_cast<unsigned long long>(s.dc.arenaBytes >> 20u),
                            static_cast<unsigned long long>(s.dc.arenaPeakBytes >> 20u),
                            static_cast<unsigned long long>(s.dc.arenaCapDrains));
                if (s.dc.renderBatches)
                    appendf(out,
                            "[gs] native render thread: %llu batches, %llu MB, replay ms %llu; GS worker waits: %llu ahead (ms %llu), "
                            "%llu for an idle render thread (ms %llu)\n",
                            static_cast<unsigned long long>(s.dc.renderBatches), static_cast<unsigned long long>(s.dc.renderBytes >> 20u),
                            static_cast<unsigned long long>(s.dc.renderReplayMicros / 1000u),
                            static_cast<unsigned long long>(s.dc.renderAheadWaits),
                            static_cast<unsigned long long>(s.dc.renderAheadMicros / 1000u),
                            static_cast<unsigned long long>(s.dc.renderSyncWaits),
                            static_cast<unsigned long long>(s.dc.renderSyncMicros / 1000u));
                if (s.gpuMemory && s.st.maskedMerges)
                    appendf(out,
                            "[gs] native masked writes: %u merges (%u pages), CLUT loads without a read-back: %u written, %u no load, "
                            "%u mismatches\n",
                            s.st.maskedMerges, s.st.maskedPages, s.st.clutCpuLoads, s.st.clutNoLoads, s.st.clutCpuMismatches);
                if (s.shadow)
                    appendf(out,
                                 "[gs] native shadow: local-to-host %llu bytes, %llu differ; ReadVram %llu, %llu differ; VRAM snapshots %llu, "
                                 "pages differing %llu not drawn, %llu drawn; CLUT differing %llu\n",
                                 static_cast<unsigned long long>(s.sh.bytes), static_cast<unsigned long long>(s.sh.bytesDiffering),
                                 static_cast<unsigned long long>(s.sh.readVram), static_cast<unsigned long long>(s.sh.readVramDiffering),
                                 static_cast<unsigned long long>(s.sh.snapshots), static_cast<unsigned long long>(s.sh.pagesNotDrawn),
                                 static_cast<unsigned long long>(s.sh.pagesDrawn), static_cast<unsigned long long>(s.sh.clutDiffering));
                appendWarpStampsBaseline(out, s.fields, s.gsCpu);
                if (m_waitStats)
                {
                    appendf(out, "[gs] native waits: field %llu, %llu presents, present waits %llu (ms %.1f);",
                            static_cast<unsigned long long>(s.fields), static_cast<unsigned long long>(s.sites.presents),
                            static_cast<unsigned long long>(s.sites.presentWaits), s.sites.presentMicros / 1000.0);
                    for (size_t i = 0; i < static_cast<size_t>(WaitSite::Count); ++i)
                    {
                        const WaitSiteCounters::Site &w = s.sites.sites[i];
                        if (w.submits || w.wrapWaits || w.syncWaits)
                            appendf(out, " %s %llu submits, wrap %llu (ms %.1f), sync %llu (ms %.1f);", waitSiteName(static_cast<WaitSite>(i)),
                                    static_cast<unsigned long long>(w.submits), static_cast<unsigned long long>(w.wrapWaits),
                                    w.wrapMicros / 1000.0, static_cast<unsigned long long>(w.syncWaits), w.syncMicros / 1000.0);
                    }
                    if (const auto &t = s.sites.show; t.active)
                    {
                        const double fields = s.fields ? static_cast<double>(s.fields) : 1.0;
                        appendf(out,
                                " show thread (%s, %u acquired ahead, %u images of minimum %u): %llu posted, %llu presented, present %.2f ms wall / %.2f ms CPU "
                                "each (longest %.1f), paced %.1f ms (late %.1f), acquires %llu (not ready %llu, out of date %llu, suboptimal %llu, failures %llu), "
                                "queue depth max %llu; GS lock wait %.3f ms per field (queue mutex %llu waits %.1f ms, ready image %llu waits %.1f ms), in-betweens skipped %llu, "
                                "GS vkQueueSubmit %.3f ms mean over %llu (longest %.2f), stops %llu, fallbacks %llu;",
                                t.secondQueue ? "second queue" : "shared queue + mutex", t.depth, t.images, t.minImages,
                                static_cast<unsigned long long>(t.posted), static_cast<unsigned long long>(t.presents),
                                t.presents ? t.wallMicros / 1000.0 / static_cast<double>(t.presents) : 0.0,
                                t.presents ? t.cpuMicros / 1000.0 / static_cast<double>(t.presents) : 0.0, t.maxWallMicros / 1000.0, t.paceMicros / 1000.0,
                                t.lateMicros / 1000.0, static_cast<unsigned long long>(t.acquires), static_cast<unsigned long long>(t.acquireLater),
                                static_cast<unsigned long long>(t.outOfDate), static_cast<unsigned long long>(t.suboptimal),
                                static_cast<unsigned long long>(t.failures), static_cast<unsigned long long>(t.depthMax),
                                static_cast<double>(t.queueLockMicros + t.readyWaitMicros) / 1000.0 / fields,
                                static_cast<unsigned long long>(t.queueLockWaits), t.queueLockMicros / 1000.0,
                                static_cast<unsigned long long>(t.readyWaits), t.readyWaitMicros / 1000.0, static_cast<unsigned long long>(t.dropped),
                                t.submitCalls ? t.submitMicros / 1000.0 / static_cast<double>(t.submitCalls) : 0.0,
                                static_cast<unsigned long long>(t.submitCalls), t.submitMaxMicros / 1000.0, static_cast<unsigned long long>(t.stops),
                                static_cast<unsigned long long>(t.fallbacks));
                    }
                    appendf(out, " report copy %llu us, last write %llu us (max %llu us), %llu replaced unwritten\n",
                            static_cast<unsigned long long>(s.copyMicros), static_cast<unsigned long long>(m_writeLastMicros),
                            static_cast<unsigned long long>(m_writeMaxMicros), static_cast<unsigned long long>(m_reportsReplaced.load()));
                    const uint32_t *e = s.st.scopeEnds;
                    appendf(out,
                            "[gs] native work: field %llu, %u scopes (%u empty, %u on the scope before's target), ends: other %u, target %u, "
                            "copy %u, decode %u, refill %u, masked %u, upload %u, store %u, refresh %u, fetch %u, frame %u; copies %u "
                            "(new %u, source drew %u, area %u, memory %u; whole %u, feedback %u) %llu texels; GPU decodes %u, %llu texels; feedback kept %u; "
                            "hoisted %u, renamed %u, rename ends %u (part %u, spare read %u); bind ends: colour %u, Z added %u, Z other %u, rows %u, stale %u; Z joined %u; "
                            "idle binds %u; decodes new %u, memory %u, other %u (memory by write %u, captured write %u, GPU %u, load %u); "
                            "writes %llu, unchanged %llu; decoded ahead %u (used %u)\n",
                            static_cast<unsigned long long>(s.fields), s.st.scopes, s.st.emptyScopes, s.st.sameTargetScopes, e[0], e[1], e[2],
                            e[3], e[4], e[5], e[6], e[7], e[8], e[9], e[10], s.st.gpuTextures, s.st.copyWhy[0], s.st.copyWhy[1],
                            s.st.copyWhy[2], s.st.copyWhy[3], s.st.copyWhole, s.st.copyFeedback,
                            static_cast<unsigned long long>(s.st.copyTexels), s.st.gpuDecodes,
                            static_cast<unsigned long long>(s.st.decodeTexels), s.st.feedbackKept, s.st.hoisted, s.st.renamed,
                            s.st.renameClosed, s.st.renameWhy[0], s.st.renameWhy[1], s.st.bindEnds[0], s.st.bindEnds[1], s.st.bindEnds[2],
                            s.st.bindEnds[3], s.st.bindEnds[4], s.st.zJoined, s.st.idleBinds, s.st.decodeWhy[0], s.st.decodeWhy[1],
                            s.st.decodeWhy[2], s.st.decodeMemoryBy[0], s.st.decodeMemoryBy[1], s.st.decodeMemoryBy[2],
                            s.st.decodeMemoryBy[3], static_cast<unsigned long long>(s.st.memoryWrites),
                            static_cast<unsigned long long>(s.st.unchangedWrites), s.st.decodesAhead, s.st.aheadUsed);
                    if (s.st.n5Knobs)
                        appendf(out,
                                "[gs] native n5: field %llu, knobs%s%s%s%s; fast upload %llu pixels; palette hashes %llu (%llu cached); "
                                "CLUT loads %llu (%llu same); vertices %llu in place, %llu copied; spans %llu (%llu vertices, "
                                "%llu spilled, %llu refused), device spans %llu (%llu draws, %llu kept, %llu buffers)\n",
                                static_cast<unsigned long long>(s.fields), (s.st.n5Knobs & 1u) ? " fast-upload" : "",
                                (s.st.n5Knobs & 2u) ? " palette-cache" : "", (s.st.n5Knobs & 4u) ? " vertex-direct" : "",
                                (s.st.n5Knobs & 8u) ? " vertex-span" : "",
                                static_cast<unsigned long long>(s.st.fastPixels),
                                static_cast<unsigned long long>(s.st.paletteHashes), static_cast<unsigned long long>(s.st.paletteHits),
                                static_cast<unsigned long long>(s.st.clutLoads), static_cast<unsigned long long>(s.st.clutSame),
                                static_cast<unsigned long long>(s.st.directVertices),
                                static_cast<unsigned long long>(s.st.copiedVertices),
                                static_cast<unsigned long long>(s.st.spanScopes), static_cast<unsigned long long>(s.st.spanVertices),
                                static_cast<unsigned long long>(s.st.spanSpills), static_cast<unsigned long long>(s.st.spanMisses),
                                static_cast<unsigned long long>(s.dc.vertexSpans), static_cast<unsigned long long>(s.dc.spanDraws),
                                static_cast<unsigned long long>(s.dc.spanKeeps), static_cast<unsigned long long>(s.dc.spanBuffers));
                    // n6: a line of its own (n5_sum.py reads the n5 line as it is); also with the counters of
                    // PS2X_NATIVE_WAIT_STATS (n6-3's sprite share needs no knob).
                    if (s.st.n6Knobs || m_waitStats)
                    {
                        const double spriteVertices = 6.0 * static_cast<double>(s.st.sprites);
                        const double vertices = spriteVertices + 3.0 * static_cast<double>(s.st.primitives - s.st.sprites);
                        appendf(out, "[gs] native n6: field %llu, knobs%s%s%s; span groups %llu; clut replays %llu of %llu loads, kept palette hashes %llu; "
                                     "sprites %llu of %llu primitives (%.1f %% of vertices)\n",
                                static_cast<unsigned long long>(s.fields), s.st.n6Knobs ? "" : " none", (s.st.n6Knobs & 1u) ? " upload-span" : "",
                                (s.st.n6Knobs & 2u) ? " clut-pages" : "", static_cast<unsigned long long>(s.st.spanGroups),
                                static_cast<unsigned long long>(s.st.clutReplays), static_cast<unsigned long long>(s.st.clutLoads),
                                static_cast<unsigned long long>(s.st.clutHashHits), static_cast<unsigned long long>(s.st.sprites),
                                static_cast<unsigned long long>(s.st.primitives), vertices > 0.0 ? 100.0 * spriteVertices / vertices : 0.0);
                    }
                    appendf(out, "[gs] native barriers: field %llu, %llu barriers (%llu image layout changes), %llu device ops, %llu decode batches",
                            static_cast<unsigned long long>(s.fields), static_cast<unsigned long long>(s.dc.barriers),
                            static_cast<unsigned long long>(s.dc.barrierImages), static_cast<unsigned long long>(s.dc.deviceOps),
                            static_cast<unsigned long long>(s.dc.decodeBatches));
                    // b8: barriers / device ops by the op that recorded them (Vulkan; DeviceCounters::Op order).
                    static const char *const opNames[DeviceCounters::OpCount] = {
                        "other", "scope", "store", "load", "decode", "batch copies", "batch decodes",
                        "GS write", "GS read", "copy", "write target", "read-back", "merge", "settle"};
                    appendf(out, "; barriers / ops by op:");
                    for (uint32_t i = 0; i < DeviceCounters::OpCount; ++i)
                        appendf(out, "%s %s %llu/%llu", i ? "," : "", opNames[i], static_cast<unsigned long long>(s.dc.barriersBy[i]),
                                static_cast<unsigned long long>(s.dc.opsBy[i]));
                    appendf(out, "\n");
                }
                const auto from = std::chrono::steady_clock::now();
                std::fwrite(out.data(), 1, out.size(), stderr);
                m_writeLastMicros = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - from).count());
                m_writeMaxMicros = std::max(m_writeMaxMicros, m_writeLastMicros);
            }

            // Latest wins: a snapshot the reporter has not taken yet is replaced (counted).
            void postReport(const ReportSnapshot &s)
            {
                {
                    std::lock_guard<std::mutex> lock(m_reportMutex);
                    if (m_reportHas)
                        ++m_reportsReplaced;
                    m_reportPending = s;
                    m_reportHas = true;
                }
                if (!m_reporter.joinable())
                {
                    try
                    {
                        m_reporter = std::thread([this] { reporterLoop(); });
                    }
                    catch (const std::system_error &e)
                    {
                        // No thread: this report and the later ones are written on the GS worker, as before n4-6.
                        std::fprintf(stderr, "[gs] native: no reporter thread (%s); reports written on the GS thread\n", e.what());
                        m_reportSync = true;
                        ReportSnapshot pending;
                        {
                            std::lock_guard<std::mutex> lock(m_reportMutex);
                            pending = m_reportPending;
                            m_reportHas = false;
                        }
                        writeReport(pending);
                        return;
                    }
                }
                m_reportWake.notify_one();
            }

            void reporterLoop()
            {
                std::unique_lock<std::mutex> lock(m_reportMutex);
                for (;;)
                {
                    m_reportWake.wait(lock, [this] { return m_reportHas || m_reportStop; });
                    if (!m_reportHas)
                        return; // stopped with nothing left to write
                    const ReportSnapshot s = m_reportPending;
                    m_reportHas = false;
                    lock.unlock();
                    writeReport(s);
                    lock.lock();
                }
            }

            // Writes what the reporter still holds, then ends it (a later report starts it again).
            void stopReporter()
            {
                if (!m_reporter.joinable())
                    return;
                {
                    std::lock_guard<std::mutex> lock(m_reportMutex);
                    m_reportStop = true;
                }
                m_reportWake.notify_one();
                m_reporter.join();
                m_reportStop = false;
            }

            bool m_waitStats = false;  // PS2X_NATIVE_WAIT_STATS=1
            bool m_reportSync = false; // PS2X_NATIVE_REPORT_SYNC=1, or no reporter thread
            std::mutex m_reportMutex;
            std::condition_variable m_reportWake;
            ReportSnapshot m_reportPending;
            bool m_reportHas = false, m_reportStop = false;
            std::atomic<uint64_t> m_reportsReplaced{0};
            uint64_t m_writeLastMicros = 0, m_writeMaxMicros = 0; // the writer's (one writer at a time: join orders them)
            std::thread m_reporter; // joined in the destructor's body (stopReporter), before any member goes
            std::chrono::steady_clock::time_point m_lastReport = std::chrono::steady_clock::now();
            std::FILE *m_compare = nullptr;
            std::string m_dump;
            uint32_t m_dumpAll = 0; // PS2X_NATIVE_DUMP_ALL: fields still to write as seq<field>.ppm
            uint32_t m_dumped = 0, m_compared = 0;
            uint64_t m_betweenField = ~0ull; // h1 dump names: the field of the last in-between image and its number
            uint32_t m_betweenIndex = 0;
            PresentMerge m_warpMerge;
            bool m_warpHave = false;
            const GSRenderer *m_uiFrom = nullptr; // the renderer told to keep the 2D cells (edge smoothing)
            uint64_t m_heldOldRing = 0; // blink-1222: held flips while the ring's newest picture was not the one on the screen
            bool m_a4kMovie = false; // PS2X_MOVIE_UPSCALE: the last GPU merge was a movie's (start / end to the device)
            std::string m_warpDump; // PS2X_WARP_DUMP=<dir> (tests): the kept real pictures and every shown image as ppm, read back
            uint32_t m_warpShowSeq = 0;
            bool m_dumpAnnounced = false, m_dumpFailed = false;

            // PS2X_NATIVE_FRAME_TIMING=1 (native-hfps R0, default off, measurement only): the GS thread's CPU time from
            // one field end to the next (a real field's Present or FieldHidden, an in-between image's PresentBetween),
            // split into the back end's calls (recording: batches, CLUT loads, transfers, clears, CPU reads), the
            // device's frame submissions inside them, the present call, and the rest (the GS front end's parse, the
            // threaded queue, the h1 wrapper's match and its GIF stream); with the device's GPU time
            // (native_frame_timing.h). One line per 600 real fields or 20 s (at least 30 fields).
            struct FrameTiming
            {
                const bool on = nativeFrameTimingOn();
                // The observer's own cost: one threadCpuNow pair (a syscall on Linux, QueryThreadCycleTime on Windows),
                // measured once over 1000 pairs, and the timed calls per frame, so the numbers can be corrected.
                const double pairUs = on ? measurePairUs() : 0.0;
                // R0c (PS2X_NATIVE_FRAME_TIMING=2, Vulkan device): the device's call classes (native_frame_timing.h), exact;
                // clsTicks0 / clsCalls0 = their sums at the window's start, clsPairTicks = a class entry + exit measured on
                // a scratch sink (the median of 1000).
                const bool classes = nativeDeviceClassesOn();
                ClassClock *const clock = nativeClassClock(); // =4: switched on / off per print window
                const int64_t clsPairTicks = classes ? measureClassPairTicks() : 0;
                uint64_t clsTicks0[NativeDeviceClasses::Count] = {}, clsCalls0[NativeDeviceClasses::Count] = {};
                // R0b: the back end's calls (about 30000 per frame in the heavy scenes on the PC, 0.5 us a clock pair:
                // 15-25 ms per frame) are sampled, not all timed: per call kind one call in 32-95 (pseudo-random gap,
                // mean 64, so no beat with the game's own call patterns) is timed, and the kind's mean over the frame
                // (over the run when the frame has fewer than 4 samples) times its call count is its time. A sample
                // leaves out the device's submissions inside it (summed exactly by the device) and the clock's own
                // read (biasTicks: the smallest of 1000 back-to-back deltas), since both would be scaled up. Present,
                // FieldHidden and PresentBetween are always timed.
                enum Slot
                {
                    kSubmit,
                    kLoadClut,
                    kBeginTransfer,
                    kUploadImage,
                    kFlush,
                    kTextureFlush,
                    kSync,
                    kClear,
                    kLocalToHost,
                    kReadVram,
                    kWriteVram,
                    kSnapshotVram,
                    kSlots
                };
                // R0b-2: the thread CPU clock is a syscall (Linux) / QueryThreadCycleTime (Windows) of about 0.2-0.3 us,
                // as long as a typical back end call (about 0.1 us), and its in-place cost varies around the
                // back-to-back minimum: samples read with it came out about 2x too high on lavapipe. The kinds that
                // never wait use a cheap wall clock instead (Windows: the TSC, the unit of QueryThreadCycleTime;
                // Linux / macOS: steady_clock ns through the vDSO, the unit of CLOCK_THREAD_CPUTIME_ID); the kinds
                // that may wait for the GPU (sync, local to host, VRAM read-back and snapshot) keep the thread CPU
                // clock, so a wait is not counted. Submit (the primitive batches, most of the calls) is on the wall
                // clock: a device submission inside one is left out by its CPU ns, a fence wait in it would count. Each clock's bias is the median of 1000 back-to-back deltas.
                static bool cheapClockSlot(int s)
                {
                    return s != kSync && s != kLocalToHost && s != kReadVram && s != kSnapshotVram;
                }
                static int64_t wallNow()
                {
#ifdef _WIN32
                    return static_cast<int64_t>(__rdtsc());
#else
                    return std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                        .count();
#endif
                }
                const int64_t biasTicks = on ? measureBiasTicks(&threadCpuNow) : 0;
                const int64_t wallBiasTicks = on ? measureBiasTicks(&wallNow) : 0;
                uint32_t timedCalls = 0, backEndCalls = 0;
                uint32_t slotCalls[kSlots] = {}, slotSampled[kSlots] = {};
                double winTicks[kSlots] = {};      // R0d: the window's sampled, scaled estimate per call kind (not capped) and call counts
                uint64_t winCalls[kSlots] = {};
                int64_t slotTicks[kSlots] = {};                 // this frame's samples
                int64_t runTicks[kSlots] = {}, runSampled[kSlots] = {}; // every sample so far
                int32_t gap[kSlots] = {};                       // calls left before the kind's next sample
                uint32_t rng = 0x9e3779b9u;
                int depth = 0;
                int64_t callFrom = 0;
                uint64_t callSubmitFrom = 0;
                int64_t mark = 0; // thread CPU at the last field end (0: none yet)
                uint64_t submitAtMark = 0; // the device's submission CPU ns at the last field end
                double presentMs = 0, presentSubmitMs = 0;
                uint64_t gpuNs = 0, timed = 0, untimed = 0; // the device's sums at the last field end
                uint64_t flightLast = 0, presentLast = 0, kindLast[NativeGpuTiming::kGpuKinds] = {}, overflowLast = 0, overflowWindow = 0; // R0e
                struct Row
                {
                    float total, frontEnd, backEnd, submit, present, gpu, calls, backEndCalls, over, rawBackEnd;
                    float gFlight = 0, gPresent = 0; // R0e (=5): GPU ms of the flight and the present submissions read since the last row
                    float gKind[NativeGpuTiming::kGpuKinds] = {}; // R0e: GPU ms by op kind inside flights
                };

                static int64_t measureBiasTicks(int64_t (*now)())
                {
                    std::vector<int64_t> d;
                    d.reserve(1000);
                    for (int i = 0; i < 1000; ++i)
                    {
                        const int64_t a = now(), b = now();
                        if (a >= 0 && b >= a)
                            d.push_back(b - a);
                    }
                    if (d.empty())
                        return 0;
                    std::nth_element(d.begin(), d.begin() + d.size() / 2, d.end());
                    return d[d.size() / 2];
                }

                // Pseudo-random gap 32-95 before a kind's next sample (xorshift32).
                int32_t nextGap()
                {
                    rng ^= rng << 13;
                    rng ^= rng >> 17;
                    rng ^= rng << 5;
                    return 32 + static_cast<int32_t>(rng & 63u);
                }

                // The back end's recording time this frame in ms (submissions left out), -1 while the clock rate is
                // not known (Windows, first second).
                // One kind's estimate this frame in clock ticks (backEndEstimateMs's rule).
                double slotEstimateTicks(int k) const
                {
                    if (slotCalls[k] == 0u)
                        return 0.0;
                    double perCall = 0.0;
                    if (slotSampled[k] >= 4u)
                        perCall = static_cast<double>(slotTicks[k]) / slotSampled[k];
                    else if (runSampled[k] > 0)
                        perCall = static_cast<double>(runTicks[k]) / static_cast<double>(runSampled[k]);
                    return perCall * slotCalls[k];
                }

                double backEndEstimateMs() const
                {
                    double ticks = 0.0;
                    for (int k = 0; k < kSlots; ++k)
                    {
                        if (slotCalls[k] == 0u)
                            continue;
                        double perCall = 0.0;
                        if (slotSampled[k] >= 4u)
                            perCall = static_cast<double>(slotTicks[k]) / slotSampled[k];
                        else if (runSampled[k] > 0)
                            perCall = static_cast<double>(runTicks[k]) / static_cast<double>(runSampled[k]);
                        ticks += perCall * slotCalls[k];
                    }
                    const int64_t whole = static_cast<int64_t>(ticks + 0.5);
                    return whole > 0 ? threadCpuMs(0, whole) : 0.0;
                }

                static int64_t measureClassPairTicks()
                {
                    NativeDeviceClasses sink;
                    ClassClock clock;
                    clock.sink = &sink;
                    std::vector<int64_t> d;
                    d.reserve(1000);
                    for (int i = 0; i < 1000; ++i)
                    {
                        const int64_t a = classClockNow();
                        {
                            ClassScope scope(&clock, NativeDeviceClasses::Draw);
                        }
                        const int64_t b = classClockNow();
                        if (b >= a)
                            d.push_back(b - a);
                    }
                    if (d.empty())
                        return 0;
                    std::nth_element(d.begin(), d.begin() + d.size() / 2, d.end());
                    return d[d.size() / 2];
                }

                // R0d: the back end's call kinds, per real frame over the window: sampled, scaled estimate (not capped by the exact
                // total as the back end column is) in ms and the exact call count.
                void printSlots(size_t frames)
                {
                    static const char *const names[kSlots] = {"submit",  "load-clut", "begin-transfer", "upload-image", "flush",     "texture-flush",
                                                              "sync",    "clear",     "local-to-host",  "read-vram",    "write-vram", "snapshot-vram"};
                    if (frames == 0)
                        return;
                    std::string text;
                    for (int k = 0; k < kSlots; ++k)
                    {
                        const double ms = threadCpuMs(0, static_cast<int64_t>(winTicks[k] + 0.5)) / static_cast<double>(frames);
                        char item[96];
                        if (ms >= 0.0)
                            std::snprintf(item, sizeof item, "%s %.3f ms (%.1f); ", names[k], ms, static_cast<double>(winCalls[k]) / static_cast<double>(frames));
                        else
                            std::snprintf(item, sizeof item, "%s - (%.1f); ", names[k], static_cast<double>(winCalls[k]) / static_cast<double>(frames));
                        text += item;
                        winTicks[k] = 0.0;
                        winCalls[k] = 0;
                    }
                    std::fprintf(stderr, "[gs] native back end by call kind, per real frame over the last %zu (sampled and scaled, not capped; ms, calls): %s\n", frames, text.c_str());
                }

                // The R0c line: per frame (real fields and in-between passes of the window, over the real ones) each class's
                // ms and entries, in the order of NativeDeviceClasses::Class; the sum, and the GS thread's total (thread CPU
                // time) minus the device's wall time without the fence waits and the present: what is outside the device.
                void printClasses(size_t frames, double meanTotal)
                {
                    static const char *const names[NativeDeviceClasses::Count] = {
                        "draw",      "pipeline",   "pipeline-make", "vertices",   "scope",     "access",    "barrier",
                        "flush",     "upload",     "descriptor",    "submit",     "retire",    "fence-wait", "timestamps", "recycle", "garbage",
                        "create-texture", "create-target", "create-buffer", "write-target", "copy", "gs-write",
                        "gs-read",   "gs-op",      "gs-merge",      "readback",   "present",
                        "r-flush",   "r-bind",     "r-texture",     "r-sync",     "r-scope"};
                    NativeDeviceClasses &c = nativeDeviceClasses();
                    if (frames == 0)
                        return;
                    std::string text;
                    double sum = 0.0, entries = 0.0, waitMs = 0.0, presentMs = 0.0, renderMs = 0.0, renderEntries = 0.0;
                    for (int k = 0; k < NativeDeviceClasses::Count; ++k)
                    {
                        const uint64_t ticks = c.ticks[k].load(std::memory_order_relaxed), calls = c.calls[k].load(std::memory_order_relaxed);
                        const uint64_t dt = ticks - clsTicks0[k], dc = calls - clsCalls0[k];
                        clsTicks0[k] = ticks;
                        clsCalls0[k] = calls;
                        const double ms = threadCpuMs(0, static_cast<int64_t>(dt)) / static_cast<double>(frames);
                        const double n = static_cast<double>(dc) / static_cast<double>(frames);
                        if (ms < 0.0)
                            continue;
                        if (k >= NativeDeviceClasses::RenderFlush)
                        {
                            renderMs += ms;
                            renderEntries += n;
                        }
                        else
                            sum += ms;
                        entries += n;
                        if (k == NativeDeviceClasses::FenceWait || k == NativeDeviceClasses::Timestamps)
                            waitMs += ms; // both can block on the GPU (the timestamp read does on lavapipe)
                        if (k == NativeDeviceClasses::Present)
                            presentMs = ms;
                        char item[96];
                        std::snprintf(item, sizeof item, "%s %.3f ms (%.1f); ", names[k], ms, n);
                        text += item;
                    }
                    const double pairMs = threadCpuMs(0, clsPairTicks);
                    std::fprintf(stderr,
                                 "[gs] native device classes, per frame over the last %zu real frames (ms, entries; exclusive, wall "
                                 "clock): %sdevice total %.3f ms (%.0f entries); fence waits (and timestamp reads) %.3f + present %.3f of it; "
                                 "renderer classes %.3f ms (%.1f entries); GS thread total %.2f ms (thread CPU) - (device total - fence "
                                 "waits - present + renderer classes) = %.2f ms outside the device and the renderer classes; "
                                 "observer: %.0f entries x one class pair %.3f us = %.3f ms per frame\n",
                                 frames, text.c_str(), sum, entries - renderEntries, waitMs, presentMs, renderMs, renderEntries, meanTotal,
                                 meanTotal - (sum - waitMs - presentMs + renderMs), entries, pairMs * 1000.0, entries * pairMs);
                }

                static double measurePairUs()
                {
                    constexpr int kPairs = 1000;
                    const auto from = std::chrono::steady_clock::now();
                    int64_t sink = 0;
                    for (int i = 0; i < kPairs; ++i)
                        sink += threadCpuNow() - threadCpuNow();
                    const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - from).count();
                    return (sink == 1 ? us + 1e-9 : us) / kPairs; // sink kept so the calls are not dropped
                }
                std::vector<Row> real, between;
                std::chrono::steady_clock::time_point windowFrom = std::chrono::steady_clock::now();
                uint64_t windowTimed = 0, windowUntimed = 0;

                static float percentile(std::vector<float> v, double q)
                {
                    if (v.empty())
                        return 0.0f;
                    std::sort(v.begin(), v.end());
                    return v[std::min(v.size() - 1u, static_cast<size_t>(q * static_cast<double>(v.size() - 1u) + 0.5))];
                }

                static std::vector<float> column(const std::vector<Row> &rows, float Row::*field)
                {
                    std::vector<float> v;
                    v.reserve(rows.size());
                    for (const Row &r : rows)
                        v.push_back(r.*field);
                    return v;
                }

                static double mean(const std::vector<float> &v)
                {
                    double sum = 0;
                    for (float x : v)
                        sum += x;
                    return v.empty() ? 0.0 : sum / static_cast<double>(v.size());
                }

                void end(bool isBetween, int64_t now)
                {
                    NativeGpuTiming &g = nativeGpuTiming();
                    const uint64_t gns = g.ns.load(std::memory_order_relaxed), gt = g.timed.load(std::memory_order_relaxed),
                                   gu = g.untimed.load(std::memory_order_relaxed);
                    const uint64_t submitNow = g.submitCpuNs.load(std::memory_order_relaxed);
                    if (mark != 0)
                    {
                        const double total = threadCpuMs(mark, now);
                        const double backEndMs = backEndEstimateMs();
                        if (total >= 0.0 && backEndMs >= 0.0)
                        {
                            // Every device submission since the last field end: the present's own, the rest the back end's.
                            const double submitMs = static_cast<double>(submitNow - submitAtMark) / 1e6;
                            const double backEndSubmitMs = std::max(0.0, submitMs - presentSubmitMs);
                            Row r;
                            r.total = static_cast<float>(total);
                            // The scaled estimate may exceed what the exact total leaves for it (a frame with few
                            // samples of a kind): capped there, and those frames counted in the line (row.over).
                            const double room = std::max(0.0, total - backEndSubmitMs - presentMs);
                            r.over = backEndMs > room ? 1.0f : 0.0f;
                            r.rawBackEnd = static_cast<float>(backEndMs);
                            r.frontEnd = static_cast<float>(room - std::min(backEndMs, room));
                            r.backEnd = static_cast<float>(std::min(backEndMs, room));
                            r.submit = static_cast<float>(backEndSubmitMs + presentSubmitMs);
                            r.present = static_cast<float>(std::max(0.0, presentMs - presentSubmitMs));
                            r.gpu = static_cast<float>(static_cast<double>(gns - gpuNs) / 1e6);
                            if (nativeGpuKindsOn())
                            {
                                r.gFlight = static_cast<float>(static_cast<double>(g.flightNs.load(std::memory_order_relaxed) - flightLast) / 1e6);
                                r.gPresent = static_cast<float>(static_cast<double>(g.presentNs.load(std::memory_order_relaxed) - presentLast) / 1e6);
                                for (int k = 0; k < NativeGpuTiming::kGpuKinds; ++k)
                                    r.gKind[k] = static_cast<float>(static_cast<double>(g.kindNs[k].load(std::memory_order_relaxed) - kindLast[k]) / 1e6);
                            }
                            r.calls = static_cast<float>(timedCalls);
                            r.backEndCalls = static_cast<float>(backEndCalls);
                            if (!isBetween)
                                for (int k = 0; k < kSlots; ++k)
                                {
                                    winTicks[k] += slotEstimateTicks(k);
                                    winCalls[k] += slotCalls[k];
                                }
                            (isBetween ? between : real).push_back(r);
                            windowTimed += gt - timed;
                            windowUntimed += gu - untimed;
                        }
                    }
                    mark = now;
                    submitAtMark = submitNow;
                    gpuNs = gns;
                    if (nativeGpuKindsOn())
                    {
                        flightLast = g.flightNs.load(std::memory_order_relaxed);
                        presentLast = g.presentNs.load(std::memory_order_relaxed);
                        for (int k = 0; k < NativeGpuTiming::kGpuKinds; ++k)
                            kindLast[k] = g.kindNs[k].load(std::memory_order_relaxed);
                        const uint64_t ov = g.stampOverflow.load(std::memory_order_relaxed);
                        overflowWindow += ov - overflowLast;
                        overflowLast = ov;
                    }
                    timed = gt;
                    untimed = gu;
                    presentMs = presentSubmitMs = 0;
                    timedCalls = backEndCalls = 0;
                    for (int k = 0; k < kSlots; ++k)
                    {
                        slotCalls[k] = slotSampled[k] = 0u;
                        slotTicks[k] = 0;
                    }
                    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - windowFrom).count();
                    if (real.size() >= 600u || (seconds >= 20.0 && real.size() >= 30u))
                        print();
                }

                // R0e (=5): the GPU ms per real frame and per in-between pass: the flights' and the present submissions', and inside the
                // flights by op kind (DeviceCounters::Op names; "start" = from the submission's start to its first op: the staged uploads).
                void printGpuKinds()
                {
                    static const char *const names[NativeGpuTiming::kGpuKinds] = {
                        "other", "scope", "store", "load", "decode", "batch copies", "batch decodes", "GS write", "GS read", "copy",
                        "write target", "read-back", "merge", "settle", "-", "start"};
                    const auto line = [&](const char *what, const std::vector<Row> &rows) {
                        std::fprintf(stderr, " %s (%zu): flights %.2f + present %.2f ms; by op in flights:", what, rows.size(),
                                     mean(column(rows, &Row::gFlight)), mean(column(rows, &Row::gPresent)));
                        for (int k = 0; k < NativeGpuTiming::kGpuKinds; ++k)
                        {
                            std::vector<float> c;
                            c.reserve(rows.size());
                            for (const Row &r : rows)
                                c.push_back(r.gKind[k]);
                            const double m = mean(c);
                            if (m >= 0.005)
                                std::fprintf(stderr, " %s %.2f", names[k], m);
                        }
                        std::fputc(';', stderr);
                    };
                    std::fprintf(stderr, "[gs] native GPU by pass (R0e, PS2X_NATIVE_FRAME_TIMING=5), per frame in ms, a row may hold the submission before:");
                    line("real frames", real);
                    line("in-between passes", between);
                    std::fprintf(stderr, " stamp slots full for %llu ops in this window\n", static_cast<unsigned long long>(overflowWindow));
                    overflowWindow = 0;
                }

                void print()
                {
                    const std::vector<float> total = column(real, &Row::total), gpu = column(real, &Row::gpu),
                                             btotal = column(between, &Row::total), bgpu = column(between, &Row::gpu);
                    const int state = nativeGpuTiming().state.load();
                    char gpuText[512];
                    if (state == 1)
                        std::snprintf(gpuText, sizeof gpuText,
                                      "GPU ms per frame mean %.2f p50 %.2f p99 %.2f max %.2f, per in-between pass mean %.2f p99 %.2f "
                                      "(%llu submissions timed, %llu not; read when a submission's fence is done, so a row may hold the "
                                      "one before)",
                                      mean(gpu), percentile(gpu, 0.5), percentile(gpu, 0.99), percentile(gpu, 1.0), mean(bgpu),
                                      percentile(bgpu, 0.99), static_cast<unsigned long long>(windowTimed),
                                      static_cast<unsigned long long>(windowUntimed));
                    else
                        std::snprintf(gpuText, sizeof gpuText, "GPU: no timestamps (%s)", state == 2 ? "not supported" : "no device");
                    if (nativeFrameTimingMode() == 4 && clock)
                        std::fprintf(stderr, "[gs] native frame timing window: class timers %s\n", clock->enabled ? "on" : "off");
                    std::fprintf(stderr,
                                 "[gs] native frame timing, last %zu frames, %zu in-between passes: GS thread CPU ms per frame mean "
                                 "%.2f p50 %.2f p99 %.2f max %.2f = front end + other %.2f + back end %.2f + submit %.2f + present "
                                 "%.2f (means; back end p99 %.2f); per in-between pass mean %.2f p99 %.2f (front end + other %.2f, "
                                 "back end %.2f, submit %.2f, present %.2f); %s; observer: %.0f timed calls per frame (mean), one "
                                 "thread CPU clock pair %.3f us (1000 pairs at start), so about %.2f ms per frame of the above is the "
                                 "measurement itself; back end calls per frame %.0f (mean), sampled: per call kind 1 in about 64 "
                                 "timed and scaled (clock read left out per sample: thread CPU %lld ticks, wall %lld ticks), estimate over the "
                                 "exact total (capped) in %.0f of %zu frames, uncapped back end mean %.2f\n",
                                 real.size(), between.size(), mean(total), percentile(total, 0.5), percentile(total, 0.99),
                                 percentile(total, 1.0), mean(column(real, &Row::frontEnd)), mean(column(real, &Row::backEnd)),
                                 mean(column(real, &Row::submit)), mean(column(real, &Row::present)),
                                 percentile(column(real, &Row::backEnd), 0.99), mean(btotal), percentile(btotal, 0.99),
                                 mean(column(between, &Row::frontEnd)), mean(column(between, &Row::backEnd)),
                                 mean(column(between, &Row::submit)), mean(column(between, &Row::present)), gpuText,
                                 mean(column(real, &Row::calls)), pairUs, mean(column(real, &Row::calls)) * pairUs / 1000.0,
                                 mean(column(real, &Row::backEndCalls)), static_cast<long long>(biasTicks),
                                 static_cast<long long>(wallBiasTicks), mean(column(real, &Row::over)) * real.size(), real.size(),
                                 mean(column(real, &Row::rawBackEnd)));
                    printSlots(real.size());
                    if (nativeGpuKindsOn())
                        printGpuKinds();
                    if (classes && clock && clock->enabled)
                        printClasses(real.size(), mean(total));
                    if (nativeFrameTimingMode() == 4 && clock)
                        clock->enabled = !clock->enabled; // the next window runs the other way
                    real.clear();
                    between.clear();
                    windowTimed = windowUntimed = 0;
                    windowFrom = std::chrono::steady_clock::now();
                }
            };
            // One outer back end call: always counted; timed when it is its kind's sample (FrameTiming above). Present,
            // FieldHidden and PresentBetween are always timed (nested calls, as FieldHidden's Present, count once, in the
            // outer one) and end the frame.
            struct Timed
            {
                enum Kind
                {
                    BackEnd,
                    Field,
                    Between
                };
                FrameTiming &t;
                const Kind kind;
                const int slot;
                bool sampled = false;
                bool cheap = false; // read with wallNow (FrameTiming::cheapClockSlot)
                Timed(FrameTiming &ft, Kind k, int s = 0) : t(ft), kind(k), slot(s)
                {
                    if (!t.on || t.depth++ != 0)
                        return;
                    if (kind == BackEnd)
                    {
                        ++t.backEndCalls;
                        ++t.slotCalls[slot];
                        if (--t.gap[slot] > 0)
                            return;
                        t.gap[slot] = t.nextGap();
                    }
                    sampled = true;
                    cheap = kind == BackEnd && FrameTiming::cheapClockSlot(slot);
                    ++t.timedCalls;
                    t.callSubmitFrom = nativeGpuTiming().submitCpuNs.load(std::memory_order_relaxed);
                    t.callFrom = cheap ? FrameTiming::wallNow() : threadCpuNow();
                }
                ~Timed()
                {
                    if (!t.on || --t.depth != 0)
                        return;
                    if (!sampled)
                        return;
                    const int64_t now = cheap ? FrameTiming::wallNow() : threadCpuNow();
                    const uint64_t submitNs = nativeGpuTiming().submitCpuNs.load(std::memory_order_relaxed) - t.callSubmitFrom;
                    if (kind == BackEnd)
                    {
                        if (t.callFrom < 0 || now < t.callFrom)
                            return;
                        // The submissions inside, device ns turned into clock ticks (Linux / macOS: the same; Windows: TSC
                        // cycles at the measured rate, none left out in the first second while the rate is not known).
                        const double tickMs = threadCpuMs(0, 1000000);
                        const int64_t submitTicks =
                            tickMs > 0.0 ? static_cast<int64_t>(static_cast<double>(submitNs) / 1e6 / tickMs * 1000000.0) : 0;
                        const int64_t ticks = std::max<int64_t>(0, now - t.callFrom - (cheap ? t.wallBiasTicks : t.biasTicks) - submitTicks);
                        t.slotTicks[slot] += ticks;
                        ++t.slotSampled[slot];
                        t.runTicks[slot] += ticks;
                        ++t.runSampled[slot];
                        return;
                    }
                    const double ms = threadCpuMs(t.callFrom, now);
                    if (ms >= 0.0)
                    {
                        t.presentMs += ms;
                        t.presentSubmitMs += static_cast<double>(submitNs) / 1e6;
                    }
                    t.end(kind == Between, now);
                }
                Timed(const Timed &) = delete;
                Timed &operator=(const Timed &) = delete;
            };
            mutable FrameTiming m_ft;
        };
    }

    namespace
    {
        // The Vulkan device options the back end asks for, from the environment. One place for the start check and the back end,
        // so the check makes the device the back end would make. "say": the back end's lines about a setting it turns off.
        // PS2X_NATIVE_HD_TEXT=1 and PS2X_NATIVE_TEX_FILTER=cubic (Vulkan, default off): sharp edges of the 2D text and HUD draws
        // and bicubic magnification of the linear-filtered textures at a scale above 1 (gs_draw.hlsl, the GS_ANISO shaders).
        void nativeTextureFilters(bool dx12, bool say, bool &hdText, bool &cubic)
        {
            hdText = cubic = false;
            const char *text = environment("PS2X_NATIVE_HD_TEXT");
            const char *filter = environment("PS2X_NATIVE_TEX_FILTER");
            hdText = text && std::strcmp(text, "1") == 0;
            cubic = filter && std::strcmp(filter, "cubic") == 0;
            if (say && text && !hdText && std::strcmp(text, "0") != 0)
                std::fprintf(stderr, "[gs] native: PS2X_NATIVE_HD_TEXT=%s: not 0 or 1, off\n", text);
            if (say && filter && !cubic && std::strcmp(filter, "off") != 0 && std::strcmp(filter, "0") != 0)
                std::fprintf(stderr, "[gs] native: PS2X_NATIVE_TEX_FILTER=%s: not off or cubic, off\n", filter);
            const char *why = dx12 ? "Vulkan only" : nullptr;
#ifdef TOA_RENDER_NO_ANISO_SPIRV
            why = "not built in";
#endif
            if (why && (hdText || cubic))
            {
                if (say)
                    std::fprintf(stderr, "[gs] native: PS2X_NATIVE_HD_TEXT / PS2X_NATIVE_TEX_FILTER: %s, off\n", why);
                hdText = cubic = false;
            }
        }

        DeviceOptions vulkanDeviceOptions(bool dx12, bool say, bool *swRoundingOut = nullptr, uint32_t *anisotropyOut = nullptr)
        {
            DeviceOptions options;
            if (const char *gpu = environment("PS2X_NATIVE_GPU"))
                options.adapter = gpu;
            // PS2X_NATIVE_VALIDATION=1: the Vulkan validation layer or the Direct3D 12 debug layer, when installed (messages on
            // stderr).
            if (const char *validation = environment("PS2X_NATIVE_VALIDATION"))
                options.debug = *validation != '0';
            // n3 S4: the SDL3 host window lets the device present by itself (surface and swapchain extensions).
            if (const char *window = environment("PS2X_HOST_WINDOW"))
                options.present = std::strcmp(window, "sdl3") == 0;
            // PS2X_NATIVE_SW_ROUNDING=1: Gouraud colour and fog truncated like the CPU GS (for PS2X_NATIVE_COMPARE).
            const char *rounding = environment("PS2X_NATIVE_SW_ROUNDING");
            const bool swRounding = rounding && *rounding != '0';
            // PS2X_NATIVE_GS_ROUNDING (Vulkan, default on, =0 off): the pixel shaders with PCSX2's software GS rounding;
            // PS2X_NATIVE_SW_ROUNDING=1 overrides it. Off by default in a build without the shaders (a macOS prebuilt dir).
#ifdef TOA_RENDER_NO_GSROUND_SPIRV
            const bool gsRoundingDefault = false;
#else
            const bool gsRoundingDefault = true;
#endif
            const char *gsRounding = environment("PS2X_NATIVE_GS_ROUNDING");
            options.gsRounding = (gsRounding ? *gsRounding != '0' : gsRoundingDefault) && !swRounding && !dx12;
            // PS2X_NATIVE_ANISOTROPY=2, 4, 8 or 16 (Vulkan, default off): anisotropic filtering of the 3D draws' textures, the
            // most taps along the long axis of a pixel's footprint (GSRenderer::setAnisotropy, gs_draw.hlsl GS_ANISO).
            uint32_t anisotropy = 0;
            if (const char *text = environment("PS2X_NATIVE_ANISOTROPY"))
            {
                const int n = std::atoi(text);
                if (n == 2 || n == 4 || n == 8 || n == 16)
                    anisotropy = static_cast<uint32_t>(n);
                const char *why = !anisotropy ? (std::strcmp(text, "0") == 0 ? nullptr : "not 0, 2, 4, 8 or 16") : dx12 ? "Vulkan only" : nullptr;
#ifdef TOA_RENDER_NO_ANISO_SPIRV
                why = anisotropy ? "not built in" : why;
#endif
                if (why)
                {
                    if (say)
                        std::fprintf(stderr, "[gs] native: PS2X_NATIVE_ANISOTROPY=%s: %s, off\n", text, why);
                    anisotropy = 0;
                }
            }
            bool hdText = false, cubic = false;
            nativeTextureFilters(dx12, false, hdText, cubic);
            options.anisotropy = anisotropy != 0 || hdText || cubic; // the texture filters' shaders (GS_ANISO)
            // Long draws that only add (the world map's haze) on the card's own blending; PS2X_NATIVE_ADD_BLEND=0: as before, n: the fewest vertices.
            const char *addBlend = environment("PS2X_NATIVE_ADD_BLEND");
            options.addBlend = dx12 ? 0u : addBlend ? static_cast<uint32_t>(std::strtoul(addBlend, nullptr, 10)) : 192u;
            if (swRoundingOut)
                *swRoundingOut = swRounding;
            if (anisotropyOut)
                *anisotropyOut = anisotropy;
            return options;
        }
    }

    // The device made here is destroyed again: the back end makes its own after main.cpp has set the knob defaults, because the
    // device reads some of them when it is made (the submit chunks, the show thread). Keeping this one turned both off.
    bool vulkanDeviceUsable(std::string &error)
    {
        DeviceOptions options = vulkanDeviceOptions(false, false);
        // the native-vk knob group asks for the SDL3 window (the device presents itself) unless the environment names another
        if (!environment("PS2X_HOST_WINDOW"))
            options.present = true;
        try
        {
            const std::unique_ptr<Device> device = createVulkanDevice(options, error);
            if (!device)
                return false;
            // Exact mode needs fragment shader interlock (VK_EXT_fragment_shader_interlock). Without it the renderer runs its
            // fixed-function path, which reads every target used as a texture back to the CPU and waits for it: a few frames per
            // second at the automatic scale (PC, 12-06: 2.9 presents/s at Scale 3). Such a device counts as not usable here, so
            // the start-up takes the fallback renderer. A renderer named in the environment is still taken as given.
            if (!device->exactSupported())
            {
                const char *test = std::getenv("PS2X_NATIVE_TEST_NO_INTERLOCK");
                error = test && *test == '1' ? "no fragment shader interlock (PS2X_NATIVE_TEST_NO_INTERLOCK=1, test)"
                                             : "no fragment shader interlock (VK_EXT_fragment_shader_interlock), which its exact mode needs";
                return false;
            }
            return true;
        }
        catch (const std::exception &e)
        {
            error = e.what();
            return false;
        }
    }

    std::unique_ptr<GSRasterBackend> makeGsBackend()
    {
        // h1: the frame-rate wrapper's own GS object asks the runtime for a back end while it is made (GS::GS); it
        // gets a no-op one (replaced at once), not a second device.
        if (frameRateNested())
            return frameRatePlaceholder();
        std::string name = environment("PS2X_GS_RENDERER") ? environment("PS2X_GS_RENDERER") : "";
        std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        // native-vk: Vulkan; native-dx12: Direct3D 12 (Windows).
#ifdef _WIN32
        const bool dx12 = name == "native-dx12";
#else
        const bool dx12 = false;
#endif
        if (name != "native-vk" && !dx12)
            return nullptr;
        bool swRounding = false;
        uint32_t anisotropy = 0;
        const DeviceOptions options = vulkanDeviceOptions(dx12, true, &swRounding, &anisotropy);
        std::string error;
#ifdef _WIN32
        std::unique_ptr<Device> device = dx12 ? createD3D12Device(options, error) : createVulkanDevice(options, error);
#else
        std::unique_ptr<Device> device = createVulkanDevice(options, error);
#endif
        if (!device)
        {
            std::fprintf(stderr, "[gs] PS2X_GS_RENDERER=%s: %s; using the built-in GS\n", name.c_str(), error.c_str());
            return nullptr;
        }
        const char *scaleText = environment("PS2X_GS_SCALE");
        const uint32_t scale = static_cast<uint32_t>(std::clamp(scaleText ? std::atoi(scaleText) : 1, 1, 8));
        const char *exactText = environment("PS2X_NATIVE_EXACT");
        const bool exact = !exactText || *exactText != '0';
        // PS2X_NATIVE_GPU_TEXTURES=0: a texture read from a target goes through a read-back into GS memory and a decode
        // on the CPU, as before textures were made from targets on the GPU (for comparisons).
        const char *gpuText = environment("PS2X_NATIVE_GPU_TEXTURES");
        const bool gpuTextures = !gpuText || *gpuText != '0';
        std::fprintf(stderr, "[gs] native renderer (finding 011): %s, %ux, %s mode, textures from targets %s\n", device->description().c_str(),
                     scale, exact && device->exactSupported() ? "exact" : "fixed-function",
                     gpuTextures ? "made on the GPU" : "read back (PS2X_NATIVE_GPU_TEXTURES=0)");
        // n4-5: PS2X_NATIVE_RENDER_THREAD=1 replays the device calls on a render thread (render_thread.h, default off).
        const char *renderThread = environment("PS2X_NATIVE_RENDER_THREAD");
        if (renderThread && *renderThread && *renderThread != '0')
            device = wrapRenderThread(std::move(device));
        auto native = std::make_unique<NativeBackend>(std::move(device), scale, exact, swRounding, gpuTextures,
                                                      environment("PS2X_NATIVE_COMPARE"), !dx12);
        if (toa_lbgpu::g_mode > 0 && toa_lbgpu::g_runs) // level B
        {
            const int mode = dx12 ? 1 : toa_lbgpu::g_mode;
            native->lbStart(mode);
            // heavy-1222: at 60 the markers come as batches (gs_levelb.h kMarkBatch); above 60 the frame-rate wrapper's
            // inner front end sees them on this thread, or they come as batches too (cook144-1224, the cooked stream).
            const bool markBatches = mode == 4 && toa_lbgpu::markBatchesAsked();
            toa_lbgpu::g_markBatches.store(markBatches, std::memory_order_release);
            const bool at60 = markBatches && toa_lbgpu::at60Asked();
            const bool ready = !at60 || native->lbMakeBuffers(); // without them level B stays off at 60
            if (ready && mode == 4 && exact)
                native->lbMakePipeline();
            std::fprintf(stderr, "[lbgpu] native back end: mode %d%s; %s\n", mode,
                         dx12 && toa_lbgpu::g_mode > 1 ? " (native-dx12: marks only, draws are Vulkan only)" : "",
                         at60 ? "acts at 60 too (PS2X_LEVELB_AT60=1: marker batches)" : markBatches ? "acts above 60 (marker batches, the GS thread parses no GIF data)" : "acts at PS2X_FRAME_RATE above 60 only");
        }
        if (anisotropy)
        {
            native->setAnisotropy(anisotropy);
            std::fprintf(stderr, "[gs] native anisotropy: up to %ux (PS2X_NATIVE_ANISOTROPY)\n", anisotropy);
        }
        bool hdText = false, cubic = false;
        nativeTextureFilters(dx12, true, hdText, cubic);
        if (hdText || cubic)
        {
            if (!anisotropy)
                native->setAnisotropy(1); // the GS_ANISO shaders with no anisotropic taps (limit 1)
            native->setTextureFilters(hdText, cubic);
            std::fprintf(stderr, "[gs] native texture filters: hd text %s, cubic %s (PS2X_NATIVE_HD_TEXT, PS2X_NATIVE_TEX_FILTER)\n", hdText ? "on" : "off", cubic ? "on" : "off");
        }
        // PS2X_NATIVE_SOFT_PLANTS=1 (only with the GS_ANISO shaders; off by default: too heavy for a GTX 1650): leaves, grass and stones without square texels.
#ifndef TOA_RENDER_NO_PLANTS_SPIRV
        if (anisotropy || hdText || cubic)
        {
            const char *plants = environment("PS2X_NATIVE_SOFT_PLANTS");
            native->setSoftPlants(plants && *plants != '0');
        }
#endif
        // PS2X_NATIVE_HD_ICONS=1 (Vulkan): the button icon textures drawn from the port's own art at a scale above 1 (gs_hd_icons.h).
        if (const char *icons = environment("PS2X_NATIVE_HD_ICONS"))
        {
            const bool on = std::strcmp(icons, "1") == 0;
            if (!on && std::strcmp(icons, "0") != 0)
                std::fprintf(stderr, "[gs] native: PS2X_NATIVE_HD_ICONS=%s: not 0 or 1, off\n", icons);
            else if (on && dx12)
                std::fprintf(stderr, "[gs] native: PS2X_NATIVE_HD_ICONS: Vulkan only, off\n");
            else if (on)
            {
                native->setHdIcons(true);
                std::fprintf(stderr, "[gs] native hd icons: on (PS2X_NATIVE_HD_ICONS), button icons drawn from the port's own art at a scale above 1\n");
            }
        }
        // PS2X_NATIVE_HD_FONT=1 (Vulkan): the letters and numbers of the battle display, the menus and the results drawn from the port's own curves at
        // a scale above 1 (gs_hd_font.h); 2 waits for each picture (tests).
        if (const char *font = environment("PS2X_NATIVE_HD_FONT"))
        {
            const bool wait = std::strcmp(font, "2") == 0, on = wait || std::strcmp(font, "1") == 0;
            if (!on && std::strcmp(font, "0") != 0)
                std::fprintf(stderr, "[gs] native: PS2X_NATIVE_HD_FONT=%s: not 0, 1 or 2, off\n", font);
            else if (on && dx12)
                std::fprintf(stderr, "[gs] native: PS2X_NATIVE_HD_FONT: Vulkan only, off\n");
            else if (on)
            {
                native->setHdFont(true, wait);
                std::fprintf(stderr, "[gs] native hd font: on (PS2X_NATIVE_HD_FONT), %u letters, numbers and words, the box of the battle display, the arte names, the results screen with its plates, the text of the game and the title's words, from the port's own curves at a scale above 1\n", HdFont::cellCount());
            }
        }
        // PS2X_NATIVE_TEX_UPSCALE=xbrz2|hybrid2|esrgan (Vulkan, default off): textures loaded into GS memory scaled 2x on a worker
        // (gs_tex_upscale.h; esrgan: the item picture 4x by a network, gs_tex_esrgan.h); PS2X_NATIVE_TEX_UPSCALE_SYNC=1 waits
        // for each one (tests: pictures independent of the worker).
        if (const char *text = environment("PS2X_NATIVE_TEX_UPSCALE"))
        {
            bool known = false;
            const TexUpscaleMode mode = parseTexUpscaleMode(text, known);
            const char *why = !known ? "not off, xbrz2, hybrid2 or esrgan" : mode != TexUpscaleMode::Off && dx12 ? "Vulkan only" : nullptr;
            if (why)
                std::fprintf(stderr, "[gs] native: PS2X_NATIVE_TEX_UPSCALE=%s: %s, off\n", text, why);
            else if (mode != TexUpscaleMode::Off)
            {
                const char *sync = environment("PS2X_NATIVE_TEX_UPSCALE_SYNC");
                native->setTexUpscale(mode, sync && *sync && *sync != '0');
            }
        }
        // h1 (finding 021 on the native renderer): PS2X_FRAME_RATE=120|144|240|unlocked, in-between images (default 60:
        // no wrapper; f60-60ib-1220: at 60 for field60's 30-tick in-betweens, fieldBetweenArmed60). Not with PS2X_GS_RECORD
        // (the recording is the game's stream).
        if ((nativeFrameRate() > 60u || fieldBetweenArmed60()) && !environment("PS2X_GS_RECORD"))
        {
            NativeFrameSink &sink = *native;
            return wrapFrameRate(std::move(native), sink);
        }
        return native;
    }
}
