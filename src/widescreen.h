// widescreen-1212: Hor+ wide view (PS2X_WIDESCREEN = off | 16:10 | 16:9 | 21:9 | 43:18 | 32:9, default off) and the census probe
// (PS2X_WIDESCREEN_PROBE=1). Header-only, included once by main.cpp.
//
// S1 camera: the game's per-frame camera setup sub_0032DF90 sets the main RwCamera's view window from a horizontal FOV
// (x = tan(FOV / 2), y = x * 3 / 4) through RwCameraSetViewWindow sub_00194358. The wrap lets the original run, then
// widens x by k = aspect / (4/3) (and its reciprocal at +0x70) when the call comes from an allow-listed site and the
// camera is the main one (*(g_Sys + 0x74)). RW builds the viewMatrix and the frustum planes from these two floats at the
// next BeginUpdate, so the 3D picture and the culling widen together; the picture lands anamorphic in the same frame and
// the presenter fits it to the window at the chosen ratio. The two narrow passes (3D models at fixed screen
// spots, sub_002B4910 / sub_002B5E90) are widened too: with x * k their models come out at their 4:3 size and place,
// like the squeezed 2D.
//
// S2: (1) EE consumers of the camera's screen position see the 4:3 numbers again, bit for bit. RwV3dTransformPoint
// (sub_0018F930) with the main camera's viewMatrix, called from an allow-listed site (the battle characters' screen x,
// the talk balloon anchor and pointer), runs its worker on a 4:3 shadow of the matrix's x column: the viewMatrix
// builders sub_00193658 / sub_00193D70 are wrapped, and after it built the wide matrix the x column is recomputed host side with the
// view window bits knob-off has (same FPU macros and order; checked against the wide column every build). (2) The 2D squeeze: the game draws
// its 2D (g_Menu2D list, HUD, text, balloons) through RW's Im2D (device table 0x5E8C50..: line, triangle, primitive,
// indexed; 64-byte vertices, x float at +0 in raster pixels, then a VU1 microcode = PATH1). From the 2D list
// (sub_0033F630) to the frame's end (sub_0032DEF0) or the next main-camera BeginUpdate, an Im2D call into the main
// camera gets x' = w / 2 + (x - w / 2) / k on its vertices (w = the camera raster's width), so after the stretch the 2D
// shows at its 4:3 size in the middle; the vertex array is put back right after the call (only the packet changes). A
// call whose x span covers 95 % of the width (fades, bars, full-screen copies) is left as it is.
// (3) Skits: their pictures (portraits, frames, backgrounds) are flat 3D shapes of RenderWare's 2D toolkit, which fits a
// skit's 640 x 480 page to the main camera's view window at the skit's start (sub_00308900). It read the widened window
// there and stretched the page. In a skit it gets the 4:3 window, so the page stands in the middle like the squeezed 2D;
// a shape as wide as the page is widened by k again when it is drawn, and a portrait beside the page is moved on to the
// edge of the wide picture. The scenery behind a skit is the game's copy of its last field frame, drawn over the whole
// screen: it has the wide view in it.
// Off (unset, "off", "0" or anything unknown): nothing is bound, the game runs as before.
#pragma once

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_save_state.h"
#include "ps2x/state_io.h"
#include "runtime/ps2_display_options.h"
#include "runtime/ps2_widescreen.h"
#include "runtime/gs/gs_flip_hold.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include "whole_call.h"
#include "wide_rooms.h"
#include "wide_hide.h"
#include "wide_map_page.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <stdexcept>

void sub_00194358_0x194358(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // RwCameraSetViewWindow
void sub_001941F8_0x1941f8(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // RwCameraBeginUpdate
void sub_00194270_0x194270(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // RwCameraShowRaster
void sub_0033F630_0x33f630(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // 2D render states + draw list
void sub_0018F930_0x18f930(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // RwV3dTransformPoint (engine table)
void sub_001BB008_0x1bb008(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // Im2D handler
void sub_001BB398_0x1bb398(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // Im2D handler
void sub_001BB730_0x1bb730(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // Im2D handler
void sub_001BB9B8_0x1bb9b8(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // Im2D handler
void sub_001BBC68_0x1bbc68(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // Im2D handler
void sub_001BBEF0_0x1bbef0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // Im2D indexed handler
void sub_001BC2A0_0x1bc2a0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // Im2D indexed handler
void sub_001BC650_0x1bc650(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // Im2D indexed handler
void sub_001BC910_0x1bc910(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // Im2D indexed handler
void sub_001BCBE0_0x1bcbe0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // Im2D indexed handler
void sub_00308900_0x308900(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // Rt2dDeviceSetCamera
void sub_00308D60_0x308d60(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // the 2D toolkit's matrix of the moment
void sub_001BACF0_0x1bacf0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // Im2D line writer
void sub_001BAE58_0x1bae58(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // Im2D triangle writer
void sub_00194218_0x194218(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // RwCameraEndUpdate
void sub_0032DEF0_0x32def0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // EndUpdate + ShowRaster of the frame
void sub_00193658_0x193658(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // perspective viewMatrix builder
void sub_00193D70_0x193d70(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // parallel viewMatrix builder
void sub_001B1E28_0x1b1e28(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // TransformPoint worker (VU0)
void sub_0018FD90_0x18fd90(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // TransformPoint worker (generic)

namespace toa::widescreen
{
namespace detail
{
    constexpr uint32_t kSetViewWindow = TOA_A(0x194358u), kBeginUpdate = TOA_A(0x1941F8u), kShowRaster = TOA_A(0x194270u), k2DList = TOA_A(0x33F630u);
    constexpr uint32_t kTransform = TOA_A(0x18F930u), kFrameEnd = TOA_A(0x32DEF0u), kCurCamera = TOA_A(0x5E8C28u);
    constexpr uint32_t kSys = TOA_A(0x5D802Cu);      // g_Sys pointer; +0x74 main RwCamera
    constexpr uint32_t kPacketPtr = TOA_A(0x5D7990u); // current DMA packet write pointer
    // SetViewWindow return addresses widened: sub_0032DF90 (per frame), sub_0032FAF0 (restore), sub_0032D900 (title),
    // the narrow passes sub_002B5E90 and sub_002B4910.
    constexpr uint32_t kWidenRa[] = {TOA_A(0x32E058u), TOA_A(0x32FBB0u), TOA_A(0x32DB8Cu), TOA_A(0x2B5F40u), TOA_A(0x2B49A8u)};
    // RwV3dTransformPoint return addresses whose result feeds a 2D position or a screen-space test: talk balloon pointer
    // (sub_002A23F0, 3 calls), balloon anchor (sub_002A4FF0), battle character screen x (BTL overlay FUN_00652370).
    constexpr uint32_t kFourThreeRa[] = {TOA_A(0x2A25D8u), TOA_A(0x2A25E8u), TOA_A(0x2A25F8u), TOA_A(0x2A505Cu), TOA_A(0x6523D8u)};
    // S2 exact: the camera's viewMatrix builders, perspective sub_00193658 and parallel sub_00193D70 (the camera sync
    // callback sub_00194858 calls one by projection, +0x14 == 1 perspective), and the two workers RwV3dTransformPoint jumps to through the engine table (+8; 0x1B1E28 with the sky
    // driver, 0x18FD90 the generic default). Both workers are leaves; their return address inside 0x18F930 is kXfRet.
    constexpr uint32_t kViewBuildPersp = TOA_A(0x193658u), kViewBuildPar = TOA_A(0x193D70u), kWorkerSky = TOA_A(0x1B1E28u), kWorkerGeneric = TOA_A(0x18FD90u), kXfRet = TOA_A(0x18F958u);

    inline float g_k = 1.0f;
    // The logos before the opening movie are pictures as wide as the game's own picture, on black and on white: the squeeze
    // would leave them alone and the present would stretch them, so the whole picture is held at 4:3 while they run
    // (ps2_host_display::setAspectCap), and the squeeze and the camera use g_kNow (1 then, else g_k).
    // Set at each frame's end for the next frame.
    inline float g_kNow = 1.0f;
    constexpr uint32_t kGamePtr = TOA_A(0x5D7808u); // g_Game; +0x3AC the mode word (low 12 bits: 0 the logos, 0xB a skit)
    inline float g_cap = 0.0f; // the shape the picture is held at now, 0 = the wide view's own
    inline bool g_probe = false;

    // 4:3 shadow of the widened main camera's viewMatrix (all EE-thread state: the recompiled EE code, guest threads
    // included, runs on the one EE host thread). setViewWindow keeps the exact view window bits knob-off would have
    // (g_recip43) and the widened ones it wrote (g_recipWide). The builder only reads recipViewWindow x (+0x70) for the
    // matrix's x column (+0x20 / +0x30 / +0x40 / +0x50); the other 12 floats do not depend on it. After the original
    // builder ran wide, viewColX recomputes that column with the same FPU macros in the same order, once with the wide
    // bits (must equal what the builder wrote: the replica check) and once with the 4:3 bits (= knob-off's column).
    inline uint32_t g_vwCam = 0, g_recip43 = 0, g_recipWide = 0;
    inline bool g_vwValid = false;
    inline uint32_t g_shCam = 0;
    inline uint32_t g_shWide[16] = {}, g_shCol43[4] = {}; // the wide matrix as built (flags word not compared), 4:3 column
    inline bool g_shValid = false;
    // An allow-listed TransformPoint in flight: the worker with exactly these arguments gets the 4:3 column for its call.
    // It stays armed when the call stops at the JALR safe point, so the resumed worker still gets it.
    inline bool g_pend = false;
    inline uint32_t g_pendOut = 0, g_pendIn = 0, g_pendM = 0;
    inline std::atomic<uint32_t> g_shBuilt{0}, g_shReplicaMiss{0}, g_xfExact{0}, g_xfNoShadow{0}, g_xfWorkerMiss{0};
    constexpr uint32_t kColX[4] = {0x00u, 0x10u, 0x20u, 0x30u}; // x column word offsets inside the viewMatrix

    struct Site
    {
        std::atomic<uint32_t> ra{0}, calls{0}, mainCam{0}, widened{0}, x{0}, y{0};
    };
    constexpr int kSites = 24;
    constexpr int kXfSites = 64;
    inline Site g_svw[kSites];     // SetViewWindow by return address
    inline Site g_begin[kSites];   // BeginUpdate by return address (widened = last camera pointer)
    inline Site g_xf[kXfSites];    // RwV3dTransformPoint with the main viewMatrix by return address (widened = fixed)
    inline std::atomic<uint32_t> g_svwOther{0}, g_beginOther{0}, g_xfOther{0};
    inline std::atomic<uint32_t> g_frames{0}, g_frames3d{0}, g_frames2dList{0}, g_framesNo3d{0}, g_framesNo3dNo2d{0};
    inline std::atomic<uint32_t> g_mainBeginsThisFrame{0}, g_2dThisFrame{0}, g_2dCalls{0};
    // PS2X_WIDESCREEN_DUMP=<file> (with the trace): frame 60's 2D window packet region (RAM part + scratchpad part) and
    // the allocator words at its start and end, for the packet layout study.
    inline uint32_t g_w0[3] = {}; // 0x5D79B0 (RAM write pos), 0x5D79AC (SPR half base), 0x5D7990 (SPR write ptr) at the 2D list
    inline void dumpWindow(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const char *path = std::getenv("PS2X_WIDESCREEN_DUMP");
        if (!path || !*path)
            return;
        const uint32_t b1 = READ32(TOA_A(0x5D79B0u)), a1 = READ32(TOA_A(0x5D79ACu)), p1 = READ32(TOA_A(0x5D7990u));
        const uint32_t absStart = g_w0[0] + (g_w0[2] - g_w0[1]);
        std::FILE *f = std::fopen(path, "wb");
        if (!f)
            return;
        std::fprintf(f, "WSDUMP start 79b0 %08x 79ac %08x 7990 %08x end 79b0 %08x 79ac %08x 7990 %08x absStart %08x\n", g_w0[0], g_w0[1], g_w0[2],
                     b1, a1, p1, absStart);
        auto blob = [&](const char *name, uint32_t lo, uint32_t hi)
        {
            if (hi < lo || hi - lo > 0x100000u)
                hi = lo;
            std::fprintf(f, "%s %08x %u\n", name, lo, hi - lo);
            for (uint32_t a = lo; a < hi; a += 4u)
            {
                const uint32_t w = READ32(a);
                std::fwrite(&w, 4, 1, f);
            }
            std::fprintf(f, "\n");
        };
        blob("RAM", (absStart & 0x1FFFFFFFu) - 0x100u, b1 & 0x1FFFFFFFu);
        blob("SPR", a1, p1);
        std::fclose(f);
        std::fprintf(stderr, "[ws-dump] frame 60 2D window written to %s\n", path);
    }
    inline std::atomic<uint32_t> g_im2dSqueezed{0}, g_im2dKept{0}, g_im2dOther{0}, g_im2dVerts{0};
    // PS2X_WIDESCREEN_TRACE=1: the EE-side order of the hooked calls in frames 60..62 (one line per frame).
    inline bool g_trace = false;
    inline char g_traceBuf[2048];
    inline size_t g_traceLen = 0;
    inline uint8_t *g_rdram = nullptr;
    inline void trace(const char *fmt, uint32_t v)
    {
        const uint32_t f = g_frames.load(std::memory_order_relaxed);
        if (!g_trace || f < 60u || f > 62u || g_traceLen > sizeof(g_traceBuf) - 64u)
            return;
        g_traceLen += static_cast<size_t>(std::snprintf(g_traceBuf + g_traceLen, sizeof(g_traceBuf) - g_traceLen, fmt, v));
        if (g_rdram)
        {
            uint32_t b0 = 0, p0 = 0;
            std::memcpy(&b0, g_rdram + TOA_A(0x5D79B0u), 4), std::memcpy(&p0, g_rdram + TOA_A(0x5D7990u), 4);
            g_traceLen += static_cast<size_t>(std::snprintf(g_traceBuf + g_traceLen, sizeof(g_traceBuf) - g_traceLen, "[%x/%x] ", b0, p0 & 0xFFFFu));
        }
    }

    inline float asFloat(uint32_t v)
    {
        float f;
        std::memcpy(&f, &v, 4);
        return f;
    }
    inline uint32_t asBits(float f)
    {
        uint32_t v;
        std::memcpy(&v, &f, 4);
        return v;
    }

    inline Site &site(Site *table, int n, std::atomic<uint32_t> &other, uint32_t ra)
    {
        for (int i = 0; i < n; ++i)
        {
            uint32_t cur = table[i].ra.load(std::memory_order_relaxed);
            if (cur == ra)
                return table[i];
            if (cur == 0u && table[i].ra.compare_exchange_strong(cur, ra))
                return table[i];
            if (cur == ra)
                return table[i];
        }
        other.fetch_add(1u, std::memory_order_relaxed);
        return table[n - 1];
    }

    inline uint32_t mainCamera(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        return READ32(ADD32(READ32(kSys), 0x74u));
    }

    // Luke's window (CAP_I06_05, f531): two adjacent pictures at the same depth.
    // The first one covers the old view. Zoom both about the optical axis so the
    // gap and the second picture stay outside it, without a depth tie.
    constexpr uint32_t kAtomicDraw = TOA_A(0x167428u), kRoomDrawRa = TOA_A(0x209F70u), kMatrixMul = TOA_A(0x18BAF0u);
    inline PS2Runtime::RecompiledFunction g_atomicDraw = nullptr, g_matrixMul = nullptr;
    inline Whole<uint32_t> g_windowSky; // the part's world matrix, only during its render callback

    inline bool windowPlane(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t atomic)
    {
        const uint32_t game = READ32(kGamePtr), vars = READ32(TOA_A(0x5F4FC0u));
        if (!game || (READ32(game + 0x3ACu) & 0xFFFu) != 6u || !vars || READ32(vars + 0x88u * 8u + 4u) != 0u)
            return false;
        // The clip slides along X looking down -Z. The same parts are submitted
        // throughout the room scene, even on the reverse angles.
        const uint32_t cam = READ32(kCurCamera);
        if (!cam || cam != mainCamera(rdram, ctx, runtime) ||
            !(std::fabs(asFloat(READ32(cam + 0x48u)) + 1.0f) < 0.00001f && std::fabs(asFloat(READ32(cam + 0x6Cu)) - 0.27f) < 0.00001f))
            return false;
        const uint32_t geom = READ32(atomic + 0x18u);
        if (!geom || READ32(geom + 0x14u) != 4u)
            return false;
        const uint32_t list = READ32(geom + 0x20u), count = READ32(geom + 0x24u);
        for (uint32_t i = 0; list && i < count && i < 64u; ++i)
        {
            const uint32_t mat = READ32(list + 4u * i), tex = mat ? READ32(mat) & 0x1FFFFFFFu : 0u;
            if (tex && tex <= PS2_RAM_SIZE - 0x30u)
            {
                const uint8_t *name = rdram + tex + 0x10u;
                if (!std::memcmp(name, "I_cap_i06_05_p11", sizeof("I_cap_i06_05_p11")) ||
                    !std::memcmp(name, "I_cap_i06_05_p13", sizeof("I_cap_i06_05_p13")))
                    return true;
            }
        }
        return false;
    }

    inline void atomicDraw(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kAtomicDraw)
        {
            g_windowSky.open = false;
            const uint32_t atomic = GPR_U32(ctx, 4);
            if (GPR_U32(ctx, 31) == kRoomDrawRa && READ32(TOA_A(0x5D7AE0u)) == 103u && atomic && windowPlane(rdram, ctx, runtime, atomic))
                g_windowSky.begin(ctx, READ32(atomic + 4u) + 0x50u); // RwFrameGetLTM
        }
        g_atomicDraw(rdram, ctx, runtime);
        (void)g_windowSky.ended(ctx);
    }

    // RwMatrixMultiply is a leaf. Change only its draw result, never the frame
    // or camera, even if the pipeline yields. Screen centre is (Z/2, Z/2).
    inline void skyMultiply(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!g_windowSky.open || GPR_U32(ctx, 5) != g_windowSky.keep || !g_windowSky.live())
            return g_matrixMul(rdram, ctx, runtime);
        const uint32_t out = GPR_U32(ctx, 4), view = GPR_U32(ctx, 6);
        const bool adjust = view == mainCamera(rdram, ctx, runtime) + 0x20u && out != view && out != g_windowSky.keep;
        g_matrixMul(rdram, ctx, runtime);
        if (adjust)
            for (uint32_t row = out; row < out + 0x40u; row += 0x10u)
            {
                const float c = 0.5f * asFloat(READ32(row + 8u));
                WRITE32(row, asBits(c + (asFloat(READ32(row)) - c) * g_kNow));
                WRITE32(row + 4u, asBits(c + (asFloat(READ32(row + 4u)) - c) * g_kNow));
            }
    }

    // S2 2D squeeze, at the source: RW's Im2D primitive handlers (tables 0x508230 / 0x508248: line list, polyline,
    // triangle list / strip / fan, plain and indexed) copy a 64-byte-stride vertex array (x float at +0, raster pixels)
    // into the VU1 2D pipeline's DMA blocks. A call into the main camera gets x' = w/2 + (x - w/2) / k on its vertices
    // for the copy, and the array is put back after it; a call spanning 95 % of the width (bloom, fades) stays.
    inline bool g_win = false;
    inline std::atomic<uint32_t> g_hBlocks{0}, g_fBlocks{0};
    // Probe proof: the chain ranges (absolute = 0x5D79B0 + (0x5D7990 - 0x5D79AC)) each Im2D handler call wrote in the
    // current frame; the frame scan counts its Im2D blocks that lie outside all of them (must be 0).
    inline uint32_t g_rangeLo[16384], g_rangeHi[16384];
    inline uint32_t g_nRanges = 0, g_rangeOverflow = 0;
    inline std::atomic<uint32_t> g_fForeign{0}, g_pcMiss{0}, g_outWin{0};
    inline uint32_t chainPos(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        return (READ32(TOA_A(0x5D79B0u)) + (READ32(TOA_A(0x5D7990u)) - READ32(TOA_A(0x5D79ACu)))) & 0x1FFFFFFFu;
    }
    inline void addRange(uint32_t lo, uint32_t hi)
    {
        if (hi <= lo)
            return;
        if (g_nRanges >= 16384u)
        {
            ++g_rangeOverflow;
            return;
        }
        g_rangeLo[g_nRanges] = lo, g_rangeHi[g_nRanges] = hi, ++g_nRanges;
    }
    inline bool inRanges(uint32_t a)
    {
        for (uint32_t i = 0; i < g_nRanges; ++i)
            if (a >= g_rangeLo[i] && a < g_rangeHi[i])
                return true;
        return false;
    }

    // Count the Im2D vertex blocks (DMA CNT qwc = num + 2 with VIF ITOP + STCYCL 4/4, then STMASK, mask, NOP, UNPACK
    // V4-32 masked num) in the packet bytes written since the allocator state `from` (0x5D79B0, 0x5D79AC, 0x5D7990).
    // Read only: the probe's proof that every such block of a frame came out of the Im2D handlers.
    inline uint32_t countBlocks(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, const uint32_t from[3], bool checkForeign = false)
    {
        if ((from[1] & 0xFFFFC000u) != 0x70000000u || (from[2] & 0xFFFFC000u) != 0x70000000u)
            return 0u;
        // Bytes still in the same scratchpad half (no flush to RAM since `from`): only SPR [from 7990, 7990).
        const bool sameHalf = READ32(TOA_A(0x5D79B0u)) == from[0] && READ32(TOA_A(0x5D79ACu)) == from[1];
        const uint32_t absStart = sameHalf ? 0u : (from[0] + (from[2] - from[1])) & 0x1FFFFFFFu;
        const uint32_t ramEnd = sameHalf ? 0u : READ32(TOA_A(0x5D79B0u)) & 0x1FFFFFFFu;
        const uint32_t sprLo = sameHalf ? from[2] : READ32(TOA_A(0x5D79ACu)), sprHi = READ32(TOA_A(0x5D7990u));
        if (ramEnd < absStart || ramEnd - absStart > 0x400000u || sprHi < sprLo || sprHi - sprLo > 0x4000u)
            return 0u;
        const uint32_t ramLen = ramEnd - absStart, total = ramLen + (sprHi - sprLo);
        auto at = [&](uint32_t off) { return off < ramLen ? absStart + off : sprLo + (off - ramLen); };
        uint32_t blocks = 0;
        for (uint32_t off = 16u; off + 16u <= total; off += 16u)
        {
            if (READ32(at(off)) != 0x20000000u || READ32(at(off + 8u)) != 0u)
                continue;
            const uint32_t w3 = READ32(at(off + 12u)), num = (w3 >> 16) & 0xFFu;
            if ((w3 & 0xFF000000u) != 0x7C000000u || num == 0u || off + 16u + num * 16u > total)
                continue;
            const uint32_t t0 = READ32(at(off - 16u)), t2 = READ32(at(off - 8u)), t3 = READ32(at(off - 4u));
            if (((t0 >> 28) & 7u) != 1u || (t0 & 0xFFFFu) != num + 2u || (t2 & 0xFF000000u) != 0x04000000u || t3 != 0x01000404u)
                continue;
            ++blocks;
            if (checkForeign && !sameHalf && !inRanges(absStart + off - 16u))
            {
                g_fForeign.fetch_add(1u, std::memory_order_relaxed);
                static int shown = 0;
                if (g_trace && shown < 12)
                {
                    ++shown;
                    const uint32_t a = absStart + off - 16u;
                    uint32_t before = 0, after = 0xFFFFFFFFu;
                    for (uint32_t i = 0; i < g_nRanges; ++i)
                    {
                        if (g_rangeHi[i] <= a && g_rangeHi[i] > before)
                            before = g_rangeHi[i];
                        if (g_rangeLo[i] > a && g_rangeLo[i] < after)
                            after = g_rangeLo[i];
                    }
                    std::fprintf(stderr, "[ws-foreign] frame %u block at %08x num %u (window start %08x, ranges %u, prev range end %08x, next range start %08x) v0 x %.1f y %.1f z %08x; tag %08x %08x\n",
                                 g_frames.load(std::memory_order_relaxed), a, num, absStart, g_nRanges, before, after, asFloat(READ32(at(off + 16u))),
                                 asFloat(READ32(at(off + 20u))), READ32(at(off + 24u)), READ32(at(off - 16u)), READ32(at(off - 8u)));
                }
            }
            off += num * 16u;
        }
        return blocks;
    }

    inline void report(const char *why)
    {
        std::fprintf(stderr, "[widescreen-probe] %s: frames %u (main-camera BeginUpdate %u, 2D list %u, no 3D %u, no 3D + no 2D list %u); Im2D handler calls: squeezed %u (%u vertices), kept (full width) %u, other camera %u; 2D blocks: from handlers %u, in the frames %u, of them outside every handler call %u (range overflow %u); handler entries with pc != entry %u, outside the window %u\n",
                     why, g_frames.load(), g_frames3d.load(), g_frames2dList.load(), g_framesNo3d.load(), g_framesNo3dNo2d.load(), g_im2dSqueezed.load(),
                     g_im2dVerts.load(), g_im2dKept.load(), g_im2dOther.load(), g_hBlocks.load(), g_fBlocks.load(), g_fForeign.load(), g_rangeOverflow, g_pcMiss.load(), g_outWin.load());
        for (int i = 0; i < kSites; ++i)
            if (const uint32_t ra = g_svw[i].ra.load())
                std::fprintf(stderr, "[widescreen-probe]   SetViewWindow ra %06x: calls %u, main camera %u, widened %u, last vw %.5f x %.5f\n", ra,
                             g_svw[i].calls.load(), g_svw[i].mainCam.load(), g_svw[i].widened.load(), asFloat(g_svw[i].x.load()),
                             asFloat(g_svw[i].y.load()));
        for (int i = 0; i < kSites; ++i)
            if (const uint32_t ra = g_begin[i].ra.load())
                std::fprintf(stderr, "[widescreen-probe]   BeginUpdate ra %06x: calls %u, main camera %u, last camera %06x (vw %.5f x %.5f)\n", ra,
                             g_begin[i].calls.load(), g_begin[i].mainCam.load(), g_begin[i].widened.load(), asFloat(g_begin[i].x.load()),
                             asFloat(g_begin[i].y.load()));
        for (int i = 0; i < kXfSites; ++i)
            if (const uint32_t ra = g_xf[i].ra.load())
                std::fprintf(stderr, "[widescreen-probe]   TransformPoint (main viewMatrix) ra %06x: calls %u, 4:3 fixed %u\n", ra, g_xf[i].calls.load(),
                             g_xf[i].widened.load());
        std::fprintf(stderr, "[widescreen-probe]   4:3 shadow: built %u, replica mismatch %u; transform exact %u, no shadow %u, worker miss %u\n",
                     g_shBuilt.load(), g_shReplicaMiss.load(), g_xfExact.load(), g_xfNoShadow.load(), g_xfWorkerMiss.load());
        std::fprintf(stderr, "[widescreen-probe]   2D list calls %u; table overflow svw %u begin %u transform %u\n", g_2dCalls.load(), g_svwOther.load(),
                     g_beginOther.load(), g_xfOther.load());
    }

    inline void setViewWindow(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_rdram = rdram;
        static Whole<uint32_t> call; // the camera
        if (ctx->pc == kSetViewWindow)
            call.begin(ctx, GPR_U32(ctx, 4));
        sub_00194358_0x194358(rdram, ctx, runtime);
        if (!call.ended(ctx)) // it stopped half way: the rest comes later
            return;
        const uint32_t ra = call.ra, cam = call.keep;
        const bool mainCam = cam == mainCamera(rdram, ctx, runtime);
        bool widened = false;
        if (mainCam && g_k != 1.0f)
            for (const uint32_t w : kWidenRa)
                if (ra == w)
                {
                    g_recip43 = READ32(ADD32(cam, 0x70u)); // the bits knob-off keeps
                    const float x = asFloat(READ32(ADD32(cam, 0x68u))) * g_kNow;
                    WRITE32(ADD32(cam, 0x68u), asBits(x));
                    g_recipWide = asBits(1.0f / x);
                    WRITE32(ADD32(cam, 0x70u), g_recipWide);
                    g_vwCam = cam;
                    widened = true;
                }
        if (mainCam)
            g_vwValid = widened; // a main-camera view window set and not widened is 4:3 already
        if (g_probe)
        {
            Site &s = site(g_svw, kSites, g_svwOther, ra);
            s.calls.fetch_add(1u, std::memory_order_relaxed);
            if (mainCam)
                s.mainCam.fetch_add(1u, std::memory_order_relaxed);
            if (widened)
                s.widened.fetch_add(1u, std::memory_order_relaxed);
            s.x.store(READ32(ADD32(cam, 0x68u)), std::memory_order_relaxed);
            s.y.store(READ32(ADD32(cam, 0x6Cu)), std::memory_order_relaxed);
        }
    }

    // The builder's x column (perspective 0x193658..0x193720, parallel 0x193D70..0x193E38; they differ in one op: the
    // offset term is 0.5 - o and -o) for recipViewWindow x bits `recip`: same reads, same FPU macros, same operand order
    // as the recompiled code (the build uses -ffp-contract=off).
    template <bool kPersp>
    inline void viewColX(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t cam, uint32_t recip, uint32_t col[4])
    {
        const uint32_t ltm = ADD32(READ32(ADD32(cam, 4u)), 0x50u);
        auto rf = [&](uint32_t a) { return asFloat(READ32(a)); };
        float f8 = FPU_MUL_S(asFloat(recip), asFloat(0xBF000000u)); // * -0.5
        float f4 = FPU_MUL_S(rf(ltm), f8);
        float f3 = FPU_MUL_S(rf(ADD32(ltm, 0x04u)), f8);
        float f2 = FPU_MUL_S(rf(ADD32(ltm, 0x08u)), f8);
        const float f1 = FPU_MUL_S(f8, rf(ADD32(cam, 0x78u))); // view offset x
        f8 = kPersp ? FPU_SUB_S(asFloat(0x3F000000u), f1) : FPU_NEG_S(f1);
        f4 = FPU_ADD_S(f4, FPU_MUL_S(rf(ADD32(ltm, 0x20u)), f8));
        f3 = FPU_ADD_S(f3, FPU_MUL_S(rf(ADD32(ltm, 0x24u)), f8));
        f2 = FPU_ADD_S(f2, FPU_MUL_S(rf(ADD32(ltm, 0x28u)), f8));
        float f0 = FPU_MUL_S(rf(ADD32(ltm, 0x30u)), f4);
        const float f5 = FPU_MUL_S(rf(ADD32(ltm, 0x34u)), f3);
        const float f1b = FPU_MUL_S(rf(ADD32(ltm, 0x38u)), f2);
        f0 = FPU_ADD_S(f0, f5);
        f0 = FPU_ADD_S(f0, f1b);
        f0 = FPU_ADD_S(f8, f0);
        f0 = FPU_SUB_S(asFloat(0x3F000000u), f0); // 0.5 - ...
        col[0] = asBits(f4), col[1] = asBits(f3), col[2] = asBits(f2), col[3] = asBits(f0);
    }

    inline bool shadowMatches(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t cam)
    {
        if (!g_shValid || cam != g_shCam)
            return false;
        for (uint32_t i = 0; i < 16u; ++i)
            if (i != 3u && READ32(ADD32(cam, 0x20u + 4u * i)) != g_shWide[i]) // word 3 = RwMatrix flags (not read by the workers)
                return false;
        return true;
    }

    inline void actorPicture(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t cam)
    {
        const bool wide = g_kNow > 1.0f && toa::wide_hide::ram(cam, 0x84) && g_vwValid && cam == g_vwCam && g_recipWide != g_recip43 &&
                          shadowMatches(rdram, ctx, runtime, cam);
        toa::wide_hide::picture(rdram, cam, g_kNow, wide ? g_shCol43 : nullptr);
    }

    // The builders (camera): every float it writes is stored before its one call (RwMatrixUpdate for
    // the flags word), so after an entry call the matrix floats are final even when that call stopped at a safe point.
    template <uint32_t kEntry, void (*kOrig)(uint8_t *, R5900Context *, PS2Runtime *), bool kPersp>
    inline void viewBuild(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const bool entry = ctx->pc == kEntry;
        const uint32_t cam = GPR_U32(ctx, 4);
        kOrig(rdram, ctx, runtime);
        if (!entry)
            return;
        if (cam != mainCamera(rdram, ctx, runtime))
            return;
        g_shValid = false;
        if (!g_vwValid || cam != g_vwCam || READ32(ADD32(cam, 0x70u)) != g_recipWide)
            return;
        uint32_t wide[4], col43[4];
        viewColX<kPersp>(rdram, ctx, runtime, cam, g_recipWide, wide);
        for (int i = 0; i < 4; ++i)
            if (READ32(ADD32(cam, 0x20u + kColX[i])) != wide[i])
            {
                g_shReplicaMiss.fetch_add(1u, std::memory_order_relaxed);
                return;
            }
        viewColX<kPersp>(rdram, ctx, runtime, cam, g_recip43, col43);
        for (uint32_t i = 0; i < 16u; ++i)
            g_shWide[i] = READ32(ADD32(cam, 0x20u + 4u * i));
        std::memcpy(g_shCol43, col43, sizeof(col43));
        g_shCam = cam, g_shValid = true;
        g_shBuilt.fetch_add(1u, std::memory_order_relaxed);
    }

    // S2 exact: an allow-listed call with the main camera's viewMatrix runs the worker on the 4:3 x column (the shadow),
    // so out is bit for bit what knob-off computes; the wide column is back right after the worker.
    inline void transformPoint(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const bool entry = ctx->pc == kTransform;
        const uint32_t ra = GPR_U32(ctx, 31), out = GPR_U32(ctx, 4), in = GPR_U32(ctx, 5), matrix = GPR_U32(ctx, 6);
        bool listed = false, armed = false;
        uint32_t cam = 0;
        if (entry && g_k != 1.0f)
        {
            cam = mainCamera(rdram, ctx, runtime);
            if (cam && matrix == ADD32(cam, 0x20u))
                for (const uint32_t w : kFourThreeRa)
                    listed = listed || ra == w;
            if (listed && shadowMatches(rdram, ctx, runtime, cam))
            {
                g_pend = true, g_pendOut = out, g_pendIn = in, g_pendM = matrix;
                armed = true;
            }
            else if (listed)
                g_xfNoShadow.fetch_add(1u, std::memory_order_relaxed);
        }
        sub_0018F930_0x18f930(rdram, ctx, runtime);
        // Finished here (pc back at ra) with the worker never taking it: an unknown worker in the engine table.
        if (armed && g_pend && ctx->pc == ra && g_pendOut == out && g_pendIn == in && g_pendM == matrix)
        {
            g_pend = false;
            g_xfWorkerMiss.fetch_add(1u, std::memory_order_relaxed);
        }
        if (g_probe && cam && matrix == ADD32(cam, 0x20u))
        {
            Site &s = site(g_xf, kXfSites, g_xfOther, ra);
            s.calls.fetch_add(1u, std::memory_order_relaxed);
            if (armed)
                s.widened.fetch_add(1u, std::memory_order_relaxed);
        }
    }

    template <uint32_t kEntry, void (*kOrig)(uint8_t *, R5900Context *, PS2Runtime *)>
    inline void xfWorker(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!g_pend || ctx->pc != kEntry || GPR_U32(ctx, 31) != kXfRet || GPR_U32(ctx, 4) != g_pendOut || GPR_U32(ctx, 5) != g_pendIn ||
            GPR_U32(ctx, 6) != g_pendM)
            return kOrig(rdram, ctx, runtime);
        g_pend = false;
        const uint32_t m = g_pendM;
        if (!shadowMatches(rdram, ctx, runtime, m - 0x20u)) // rebuilt since the call was armed
        {
            g_xfNoShadow.fetch_add(1u, std::memory_order_relaxed);
            return kOrig(rdram, ctx, runtime);
        }
        for (int i = 0; i < 4; ++i)
            WRITE32(ADD32(m, kColX[i]), g_shCol43[i]);
        kOrig(rdram, ctx, runtime); // a leaf: loads the matrix, writes out, returns
        for (int i = 0; i < 4; ++i)
            WRITE32(ADD32(m, kColX[i]), g_shWide[kColX[i] / 4u]);
        g_xfExact.fetch_add(1u, std::memory_order_relaxed);
    }

    inline void beginUpdate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_rdram = rdram;
        const bool entry = ctx->pc == kBeginUpdate;
        const uint32_t ra = GPR_U32(ctx, 31), cam = GPR_U32(ctx, 4);
        const bool mainCam = entry && cam && cam == mainCamera(rdram, ctx, runtime);
        if (entry && g_probe)
        {
            Site &s = site(g_begin, kSites, g_beginOther, ra);
            s.calls.fetch_add(1u, std::memory_order_relaxed);
            s.widened.store(cam, std::memory_order_relaxed);
            if (cam)
            {
                s.x.store(READ32(ADD32(cam, 0x68u)), std::memory_order_relaxed);
                s.y.store(READ32(ADD32(cam, 0x6Cu)), std::memory_order_relaxed);
            }
            if (mainCam)
                s.mainCam.fetch_add(1u, std::memory_order_relaxed);
        }
        if (mainCam)
        {
            g_mainBeginsThisFrame.fetch_add(1u, std::memory_order_relaxed);
            trace("BU%x ", ra);
            // The frame's first main-camera BeginUpdate: its packet buffer (one of two, swapped per frame) is set by
            // now, so the frame's packet bytes start here.
            // (The world map's first one comes before the packet buffer is open: scratchpad pointer 0; take the next.)
            const uint32_t spr = READ32(TOA_A(0x5D7990u)), sprBase = READ32(TOA_A(0x5D79ACu));
            if (!g_win && g_k != 1.0f && (spr & 0xFFFFC000u) == 0x70000000u && (sprBase & 0xFFFFC000u) == 0x70000000u && spr >= sprBase)
            {
                g_win = true;
                g_w0[0] = READ32(TOA_A(0x5D79B0u)), g_w0[1] = sprBase, g_w0[2] = spr;
                g_nRanges = 0;
            }
        }
        sub_001941F8_0x1941f8(rdram, ctx, runtime);
    }

    // A handler can be cut off at a scheduler checkpoint (in its own copy loop, or in a callee such as the DMA wait):
    // it then returns to the wrapper with pc inside the call, and the rest of the copy runs later, entered at a resume
    // address of the handler. Putting the vertices back at that point drew the rest of the call unsqueezed for that
    // frame (issue 26: menu parts flashing at their 4:3 place). So a cut-off call keeps its squeezed x in a record, and
    // every function table slot inside the handlers' code runs through resumeHandler, which puts them back once the call
    // has really returned (pc = the call's ra, sp as at its entry). EE thread only.
    constexpr uint32_t kIm2dMaxVerts = 4096u;
    constexpr uint32_t kHeld = 16u;
    // One squeezed call: in the original handler (inOrig) or cut off and waiting for its resume (held). gen tells the
    // wrapper whether its record is still its own after kOrig (a state load replaces the records).
    struct Pending
    {
        bool used = false, ptrs = false, inOrig = false;
        uint32_t gen = 0, entry = 0, ra = 0, sp = 0, n = 0, base = 0;
        uint32_t ptr[3] = {};
        uint32_t saved[kIm2dMaxVerts];
    };
    inline Pending g_pending[kHeld];
    // Records read from a state file (EEXT "toa.widescreen.im2d"): taken over by the load they came with.
    inline Pending g_loaded[kHeld];
    inline uint32_t g_loadedCount = 0, g_loadedFor = 0;
    inline bool g_loadedValid = false;
    inline uint32_t g_pendingLoads = 0, g_pendingFull = 0, g_heldMax = 0, g_usedMax = 0, g_gen = 0;
    inline std::atomic<uint32_t> g_cutCalls{0};
    // The handlers' code (contiguous; the same layout in both regions) and, per word, the function the generated table
    // held there (nullptr: no slot) and the handler it belongs to.
    using GuestFn = void (*)(uint8_t *, R5900Context *, PS2Runtime *);
    inline uint32_t g_resumeBase = 0, g_resumeWords = 0;
    inline uint32_t g_entries[12] = {}; // the 12 handler entries (this region): a loaded record must name one
    inline uint8_t *g_im2dRam = nullptr; // EE RAM, for a load with the squeeze off
    inline GuestFn g_resumeOrig[(0x1BCE98u - 0x1BACF0u) / 4u] = {};
    inline uint32_t g_resumeEntry[(0x1BCE98u - 0x1BACF0u) / 4u] = {};
    inline void putBack(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, const Pending &p)
    {
        if (p.ptrs)
            for (int i = static_cast<int>(p.n) - 1; i >= 0; --i)
                WRITE32(p.ptr[i], p.saved[i]);
        else
            for (uint32_t i = 0; i < p.n; ++i)
                WRITE32(p.base + i * 0x40u, p.saved[i]);
    }
    // A state load replaces the records with the ones its file held (none for a file without them): the loaded RAM
    // holds those calls' squeezed x, nothing of this run goes into it.
    inline void dropOnLoad()
    {
        if (const uint32_t loads = ps2x::savestate::loadCount(); loads != g_pendingLoads)
        {
            g_pendingLoads = loads;
            const bool take = g_loadedValid && g_loadedFor == loads;
            for (uint32_t i = 0; i < kHeld; ++i)
            {
                if (take && i < g_loadedCount)
                    g_pending[i] = g_loaded[i], g_pending[i].inOrig = false;
                else
                    g_pending[i].used = false;
                g_pending[i].gen = ++g_gen;
            }
            if (take && g_loadedCount)
                std::fprintf(stderr, "[widescreen] state load: %u held Im2D call(s) taken over from the file\n", g_loadedCount);
            g_loadedValid = false;
        }
    }
    // State file extension: every squeezed call not finished at the save (in its handler, or cut off), so a load
    // finishes those calls as the running game would (the file's RAM holds their squeezed x). Version 1: count, then per
    // record ptrs, entry, ra, sp, n, base, ptr[3], saved[n].
    inline void saveHeld(ps2x::state::Writer &w)
    {
        // A save right after a load, before any handler ran: the loaded file's records first (they match its RAM).
        if (g_k != 1.0f)
            dropOnLoad();
        uint32_t version = 1u, count = 0u, inOrig = 0u;
        for (const Pending &p : g_pending)
            count += p.used && g_k != 1.0f ? 1u : 0u, inOrig += p.used && p.inOrig && g_k != 1.0f ? 1u : 0u;
        w.raw(&version, sizeof(version)), w.raw(&count, sizeof(count));
        for (const Pending &p : g_pending)
            if (p.used && g_k != 1.0f)
            {
                const uint32_t head[9] = {p.ptrs ? 1u : 0u, p.entry, p.ra, p.sp, p.n, p.base, p.ptr[0], p.ptr[1], p.ptr[2]};
                w.raw(head, sizeof(head)), w.raw(p.saved, p.n * sizeof(uint32_t));
            }
        if (count)
            std::fprintf(stderr, "[widescreen] state save: %u unfinished Im2D call(s) written (%u inside a handler, %u cut off)\n",
                         count, inOrig, count - inOrig);
    }
    inline void loadHeld(ps2x::state::Reader &r)
    {
        g_loadedValid = false, g_loadedCount = 0;
        try
        {
            uint32_t version = 0, count = 0;
            r.raw(&version, sizeof(version)), r.raw(&count, sizeof(count));
            if (version != 1u || count > kHeld)
                throw std::runtime_error("unknown version or count");
            for (uint32_t i = 0; i < count; ++i)
            {
                uint32_t head[9];
                r.raw(head, sizeof(head));
                Pending &p = g_loaded[i];
                p.used = true, p.ptrs = head[0] != 0u, p.entry = head[1], p.ra = head[2], p.sp = head[3], p.n = head[4],
                p.base = head[5], p.ptr[0] = head[6], p.ptr[1] = head[7], p.ptr[2] = head[8];
                if (p.n == 0u || p.n > (p.ptrs ? 3u : kIm2dMaxVerts))
                    throw std::runtime_error("vertex count out of range");
                bool known = false;
                for (const uint32_t e : g_entries)
                    known = known || (e != 0u && p.entry == e);
                if (!known)
                    throw std::runtime_error("not an Im2D handler entry");
                const auto inRam = [](uint32_t a) { return (a & 3u) == 0u && (a & 0x1FFFFFFFu) < 0x2000000u; };
                if (p.ptrs ? !(inRam(p.ptr[0]) && (p.n < 2u || inRam(p.ptr[1])) && (p.n < 3u || inRam(p.ptr[2])))
                           : !(inRam(p.base) && inRam(p.base + (p.n - 1u) * 0x40u) && p.base + (p.n - 1u) * 0x40u >= p.base))
                    throw std::runtime_error("vertex address outside EE RAM");
                r.raw(p.saved, p.n * sizeof(uint32_t));
            }
            if (g_k == 1.0f)
            {
                // Squeeze off: the file's RAM holds these calls' squeezed x; put the original x back now (the RAM is
                // loaded already) and keep nothing.
                for (uint32_t i = 0; i < count && g_im2dRam; ++i)
                {
                    const Pending &p = g_loaded[i];
                    for (int v = static_cast<int>(p.n) - 1; v >= 0; --v)
                    {
                        const uint32_t a = (p.ptrs ? p.ptr[v] : p.base + static_cast<uint32_t>(v) * 0x40u) & 0x1FFFFFFFu;
                        std::memcpy(g_im2dRam + a, &p.saved[v], sizeof(uint32_t));
                    }
                }
                if (count)
                    std::fprintf(stderr, "[widescreen] state load with the wide view off: %u held Im2D call(s) put back to 4:3\n", count);
                return;
            }
            g_loadedCount = count, g_loadedValid = true;
            g_loadedFor = ps2x::savestate::loadCount() + 1u; // the load counter steps once the load is complete
        }
        catch (const std::exception &e)
        {
            std::fprintf(stderr, "[widescreen] state file's held Im2D calls not read (%s): none taken over\n", e.what());
        }
    }
    // A free record for a call about to be squeezed (nullptr: none, the call is drawn unsqueezed).
    inline Pending *takeRecord(uint32_t entry, uint32_t ra, uint32_t sp, bool ptrs, uint32_t base, const uint32_t *ptr, uint32_t n)
    {
        dropOnLoad();
        uint32_t used = 1u;
        Pending *slot = nullptr;
        for (Pending &p : g_pending)
            if (p.used)
                ++used;
            else if (!slot)
                slot = &p;
        if (!slot)
        {
            if (g_pendingFull++ < 4u)
                std::fprintf(stderr, "[widescreen] more than %u unfinished Im2D calls at once: this one drawn unsqueezed\n", kHeld);
            return nullptr;
        }
        if (used > g_usedMax)
            g_usedMax = used, std::fprintf(stderr, "[widescreen] unfinished Im2D calls at once: %u (most so far)\n", used);
        Pending &p = *slot;
        p.used = true, p.inOrig = true, p.gen = ++g_gen, p.ptrs = ptrs, p.entry = entry, p.ra = ra, p.sp = sp, p.n = n, p.base = base;
        for (uint32_t i = 0; ptrs && i < n; ++i)
            p.ptr[i] = ptr[i];
        return slot;
    }
    // After kOrig: a returned call is put back; a cut-off one stays held for its resume.
    inline void finishCall(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, Pending *p, uint32_t gen)
    {
        if (!p->used || p->gen != gen) // a state load during the call: the record is not this call's any more
            return;
        p->inOrig = false;
        if (ctx->pc == p->ra && GPR_U32(ctx, 29) == p->sp)
        {
            putBack(rdram, ctx, runtime, *p), p->used = false;
            return;
        }
        g_cutCalls.fetch_add(1u, std::memory_order_relaxed);
        uint32_t held = 0;
        for (const Pending &q : g_pending)
            held += q.used && !q.inOrig ? 1u : 0u;
        if (held > g_heldMax)
            g_heldMax = held, std::fprintf(stderr, "[widescreen] cut-off Im2D calls held at once: %u (most so far)\n", held);
    }
    // Every function table slot inside the handlers' code but their entries: runs what the table held there, then puts
    // a held call's x back when that call has returned.
    inline void resumeHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        dropOnLoad();
        const uint32_t i = (ctx->pc - g_resumeBase) >> 2;
        if (ctx->pc < g_resumeBase || i >= g_resumeWords || !g_resumeOrig[i])
        {
            std::fprintf(stderr, "[widescreen] Im2D resume slot at pc %08x has no function: stopping\n", ctx->pc);
            std::abort();
        }
        const uint32_t entry = g_resumeEntry[i];
        g_resumeOrig[i](rdram, ctx, runtime);
        for (Pending &p : g_pending)
            if (p.used && !p.inOrig && p.entry == entry && ctx->pc == p.ra && GPR_U32(ctx, 29) == p.sp)
                putBack(rdram, ctx, runtime, p), p.used = false;
    }
    // Binds every slot of one handler [entry, end) but the entry (its own wrapper): the generated table is dense in the
    // USA build and sparse in the JP build (only branch targets, and the last handler's tail is a function of its own),
    // so each slot keeps whatever function the table held. Returns the slot count (0 = the handler cannot resume).
    inline uint32_t bindResume(PS2Runtime &runtime, uint32_t entry, uint32_t end, bool &ok)
    {
        uint32_t slots = 0;
        for (uint32_t a = entry + 4u; a < end; a += 4u)
        {
            if (a < g_ps2RecompiledFunctionTableBase || a >= g_ps2RecompiledFunctionTableEnd || a < g_resumeBase ||
                ((a - g_resumeBase) >> 2) >= g_resumeWords)
            {
                ok = false;
                break;
            }
            const GuestFn fn = g_ps2RecompiledFunctionTable[(a - g_ps2RecompiledFunctionTableBase) >> 2];
            if (!fn)
                continue;
            g_resumeOrig[(a - g_resumeBase) >> 2] = fn, g_resumeEntry[(a - g_resumeBase) >> 2] = entry;
            ok = runtime.replaceFunction(a, &resumeHandler) && ok, ++slots;
        }
        if (!slots)
            ok = false;
        return slots;
    }

    // The changes into and out of a battle draw over the whole picture in pieces, each its own Im2D call, so the size of
    // a call does not tell: none of them is squeezed.
    // In: the battle overlay copies the last picture (raster at work +8) and lets it break into pieces (0x6A8370) that
    // tumble away. The copy is already the wide picture. A piece's u, v is where it was cut from; the game turned it as
    // if the frame were 4:3, so the share of x that comes from v (and of y from u) is put right for the wide frame and
    // a turning piece keeps its shape. A piece that has not turned stays exactly where it is.
    // Out: 480 black lines (vertex buffer work +0x80D00, 0x68F010) grow from the left edge.
    constexpr uint32_t kBattleWork = TOA_A(0x5D86E0u), kTexRaster = TOA_A(0x5D7A30u);
    inline bool battleChange(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t verts, uint32_t n)
    {
        const uint32_t game = READ32(kGamePtr), work = READ32(kBattleWork);
        if (!game || !work || (READ32(ADD32(game, 0x3ACu)) & 0xFFFu) != 8u)
            return false;
        if (verts == work + 0x80D00u)
            return true;
        const uint32_t raster = READ32(kTexRaster);
        if (!raster || raster != READ32(ADD32(work, 8u)))
            return false;
        if (n != 3u && n != 4u)
            return true;
        float x[4], y[4], u[4], v[4], mx = 0.0f, my = 0.0f, mu = 0.0f, mv = 0.0f;
        for (uint32_t i = 0; i < n; ++i)
        {
            const uint32_t p = verts + i * 0x40u;
            x[i] = asFloat(READ32(p)), y[i] = asFloat(READ32(p + 4u)), u[i] = asFloat(READ32(p + 0x10u)), v[i] = asFloat(READ32(p + 0x14u));
            mx += x[i], my += y[i], mu += u[i], mv += v[i];
        }
        const float part = 1.0f / static_cast<float>(n);
        mx *= part, my *= part, mu *= part, mv *= part;
        // x = mx + a u + b v, y = my + c u + d v over the piece (least squares; exact, a turn is linear)
        float uu = 0.0f, uv = 0.0f, vv = 0.0f, xu = 0.0f, xv = 0.0f, yu = 0.0f, yv = 0.0f;
        for (uint32_t i = 0; i < n; ++i)
        {
            const float du = u[i] - mu, dv = v[i] - mv, dx = x[i] - mx, dy = y[i] - my;
            uu += du * du, uv += du * dv, vv += dv * dv, xu += dx * du, xv += dx * dv, yu += dy * du, yv += dy * dv;
        }
        const float det = uu * vv - uv * uv;
        if (!(det > 1e-4f * uu * vv))
            return true; // no area
        const float b = (xv * uu - xu * uv) / det, c = (yu * vv - yv * uv) / det;
        for (uint32_t i = 0; i < n; ++i)
        {
            // The vertices are the game's own scratch for this one call: nothing reads them later.
            const float ex = b * (v[i] - mv) * (1.0f / g_kNow - 1.0f), ey = c * (u[i] - mu) * (g_kNow - 1.0f);
            if (std::fabs(ex) > 0.01f || std::fabs(ey) > 0.01f)
            {
                WRITE32(verts + i * 0x40u, asBits(x[i] + ex));
                WRITE32(verts + i * 0x40u + 4u, asBits(y[i] + ey));
            }
        }
        return true;
    }

    // The air shimmering in the heat (0x2D76D0, the desert oasis; the map's script turns it on) copies the frame strip by
    // strip, 32 wide, into a small texture and draws it back swaying. The strips are the wide picture itself, so none of
    // them is squeezed (GitHub issue 48). Its work: strips +0x30; vertices of a strip and first strip, copy +0xB4, +0xB8,
    // draw back +0xC4, +0xC8. Bit 1 of the screen flags (g_Sys +0xFB) says it runs, so the pointers are good.
    constexpr uint32_t kHaze = TOA_A(0x5E5880u);
    inline bool heatHaze(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t verts)
    {
        const uint32_t sys = READ32(kSys);
        if (!sys || !(READ8(ADD32(sys, 0xFBu)) & 2u))
            return false;
        const uint32_t strips = READ32(kHaze + 0x30u);
        for (const uint32_t at : {0xB4u, 0xC4u})
        {
            const uint32_t first = READ32(kHaze + at + 4u);
            if (first && verts >= first && verts - first < strips * READ32(kHaze + at) * 0x40u)
                return true;
        }
        return false;
    }

    // Im2D primitive handler wrapper: (a0 pipe, a1 0, a2 vertices, a3 count) or, indexed, (a2 vertices, a3 indices
    // u16, t0 index count).
    template <uint32_t kEntry, void (*kOrig)(uint8_t *, R5900Context *, PS2Runtime *), bool kIndexed>
    inline void im2dHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        constexpr uint32_t kMaxVerts = kIm2dMaxVerts;
        if (ctx->pc != kEntry)
            g_pcMiss.fetch_add(1u, std::memory_order_relaxed);
        if (!g_win)
            g_outWin.fetch_add(1u, std::memory_order_relaxed);
        if (ctx->pc != kEntry || g_k == 1.0f)
            return kOrig(rdram, ctx, runtime);
        const uint32_t cam = READ32(kCurCamera), mainCam = mainCamera(rdram, ctx, runtime);
        const uint32_t verts = GPR_U32(ctx, 6);
        uint32_t n = 0;
        if (kIndexed)
        {
            const uint32_t idx = GPR_U32(ctx, 7), ni = GPR_U32(ctx, 8);
            if (idx && ni <= 3u * kMaxVerts)
                for (uint32_t i = 0; i < ni; ++i)
                {
                    const uint32_t v = static_cast<uint32_t>(READ16(idx + 2u * i)) + 1u;
                    n = v > n ? v : n;
                }
        }
        else
            n = GPR_U32(ctx, 7);
        const uint32_t raster = cam ? READ32(ADD32(cam, 0x60u)) : 0u;
        const uint32_t w = raster ? READ32(ADD32(raster, 0x0Cu)) : 0u;
        if (!cam || cam != mainCam || !verts || n == 0u || n > kMaxVerts || w == 0u || w > 4096u)
        {
            g_im2dOther.fetch_add(1u, std::memory_order_relaxed);
            if (!g_probe || !g_win)
                return kOrig(rdram, ctx, runtime);
            const uint32_t from[3] = {READ32(TOA_A(0x5D79B0u)), READ32(TOA_A(0x5D79ACu)), READ32(TOA_A(0x5D7990u))};
            kOrig(rdram, ctx, runtime);
            g_hBlocks.fetch_add(countBlocks(rdram, ctx, runtime, from), std::memory_order_relaxed);
            addRange((from[0] + (from[2] - from[1])) & 0x1FFFFFFFu, chainPos(rdram, ctx, runtime));
            return;
        }
        const uint32_t ra = GPR_U32(ctx, 31), sp = GPR_U32(ctx, 29);
        Pending *rec = takeRecord(kEntry, ra, sp, false, verts, nullptr, n);
        if (!rec)
        {
            ps2_widescreen::g_squeeze2d = 1.0f;
            return kOrig(rdram, ctx, runtime);
        }
        uint32_t *saved = rec->saved;
        float lo = 1e30f, hi = -1e30f;
        for (uint32_t i = 0; i < n; ++i)
        {
            saved[i] = READ32(verts + i * 0x40u);
            const float x = asFloat(saved[i]);
            lo = x < lo ? x : lo, hi = x > hi ? x : hi;
        }
        uint32_t from[3] = {};
        if (g_probe)
            from[0] = READ32(TOA_A(0x5D79B0u)), from[1] = READ32(TOA_A(0x5D79ACu)), from[2] = READ32(TOA_A(0x5D7990u));
        const float c = 0.5f * static_cast<float>(w);
        // A call wholly outside the 4:3 frame is something the game keeps out of sight (labels parked off the screen):
        // squeezed, it would land in the wide side bands. It is drawn where the game put it, and the frame cuts it off.
        // Not so the map page's Zoom view (wide_map_page.h): its map fills the wide picture, its names and marks belong there.
        const bool wide = battleChange(rdram, ctx, runtime, verts, n) || heatHaze(rdram, ctx, runtime, verts) || hi - lo >= 0.95f * static_cast<float>(w) || ((hi <= 0.0f || lo >= static_cast<float>(w)) && !toa::wide_map_page::owns(rdram, verts));
        const uint32_t gen = rec->gen;
        if (wide)
            rec->used = false;
        else
        {
            ps2_widescreen::g_squeeze2d = g_kNow;
            for (uint32_t i = 0; i < n; ++i)
                WRITE32(verts + i * 0x40u, asBits(c + (asFloat(saved[i]) - c) / g_kNow));
        }
        kOrig(rdram, ctx, runtime);
        if (!wide)
            finishCall(rdram, ctx, runtime, rec, gen);
        if (g_probe)
        {
            const uint32_t got = countBlocks(rdram, ctx, runtime, from);
            if (g_win) // counted like the frame scan: inside a frame's window only
            {
                g_hBlocks.fetch_add(got, std::memory_order_relaxed);
                addRange((from[0] + (from[2] - from[1])) & 0x1FFFFFFFu, chainPos(rdram, ctx, runtime));
            }
            if (g_trace && g_frames.load(std::memory_order_relaxed) == 60u)
            {
                static int lines = 0;
                if (lines++ < 12)
                    std::fprintf(stderr, "[ws-h] %06x n %u from %08x/%08x/%08x to %08x/%08x/%08x blocks %u\n", kEntry, n, from[0], from[1], from[2],
                                 READ32(TOA_A(0x5D79B0u)), READ32(TOA_A(0x5D79ACu)), READ32(TOA_A(0x5D7990u)), got);
            }
        }
        if (wide)
            g_im2dKept.fetch_add(1u, std::memory_order_relaxed);
        else
        {
            g_im2dSqueezed.fetch_add(1u, std::memory_order_relaxed);
            g_im2dVerts.fetch_add(n, std::memory_order_relaxed);
        }
    }

    // Im2D single line / triangle writers (0x1BACF0, 0x1BAE58; reached from RwIm2DRenderLine / RenderTriangle):
    // (a0 pipe, a1 0, a2.. one pointer per vertex).
    template <uint32_t kEntry, void (*kOrig)(uint8_t *, R5900Context *, PS2Runtime *), int kVerts>
    inline void im2dPtrHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc != kEntry || g_k == 1.0f)
            return kOrig(rdram, ctx, runtime);
        const uint32_t cam = READ32(kCurCamera), mainCam = mainCamera(rdram, ctx, runtime);
        const uint32_t raster = cam ? READ32(ADD32(cam, 0x60u)) : 0u;
        const uint32_t w = raster ? READ32(ADD32(raster, 0x0Cu)) : 0u;
        uint32_t ptr[kVerts], saved[kVerts];
        bool okPtr = true;
        for (int i = 0; i < kVerts; ++i)
            ptr[i] = GPR_U32(ctx, 6 + i), okPtr = okPtr && ptr[i] != 0u;
        uint32_t from[3] = {};
        if (g_probe && g_win)
            from[0] = READ32(TOA_A(0x5D79B0u)), from[1] = READ32(TOA_A(0x5D79ACu)), from[2] = READ32(TOA_A(0x5D7990u));
        bool squeeze = false;
        if (cam && cam == mainCam && okPtr && w != 0u && w <= 4096u)
        {
            float lo = 1e30f, hi = -1e30f;
            for (int i = 0; i < kVerts; ++i)
            {
                saved[i] = READ32(ptr[i]);
                const float x = asFloat(saved[i]);
                lo = x < lo ? x : lo, hi = x > hi ? x : hi;
            }
            squeeze = hi - lo < 0.95f * static_cast<float>(w) && hi > 0.0f && lo < static_cast<float>(w); // as above
            (squeeze ? g_im2dSqueezed : g_im2dKept).fetch_add(1u, std::memory_order_relaxed);
        }
        else
            g_im2dOther.fetch_add(1u, std::memory_order_relaxed);
        const float c = 0.5f * static_cast<float>(w);
        const uint32_t ra = GPR_U32(ctx, 31), sp = GPR_U32(ctx, 29);
        Pending *rec = squeeze ? takeRecord(kEntry, ra, sp, true, 0u, ptr, static_cast<uint32_t>(kVerts)) : nullptr;
        squeeze = rec != nullptr;
        const uint32_t gen = rec ? rec->gen : 0u;
        if (squeeze)
            std::memcpy(rec->saved, saved, sizeof(saved));
        if (squeeze)
            for (int i = 0; i < kVerts; ++i) // a vertex shared by two pointers is written once
            {
                bool dup = false;
                for (int j = 0; j < i; ++j)
                    dup = dup || ptr[j] == ptr[i];
                if (!dup)
                    WRITE32(ptr[i], asBits(c + (asFloat(saved[i]) - c) / g_kNow));
            }
        kOrig(rdram, ctx, runtime);
        if (squeeze)
            finishCall(rdram, ctx, runtime, rec, gen);
        if (squeeze)
            g_im2dVerts.fetch_add(static_cast<uint32_t>(kVerts), std::memory_order_relaxed);
        if (g_probe && g_win)
        {
            g_hBlocks.fetch_add(countBlocks(rdram, ctx, runtime, from), std::memory_order_relaxed);
            addRange((from[0] + (from[2] - from[1])) & 0x1FFFFFFFu, chainPos(rdram, ctx, runtime));
        }
    }

    inline void endUpdate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_rdram = rdram;
        if (ctx->pc == TOA_A(0x194218u) && GPR_U32(ctx, 4) == mainCamera(rdram, ctx, runtime))
            trace("EU%x ", GPR_U32(ctx, 31));
        sub_00194218_0x194218(rdram, ctx, runtime);
    }

    inline void list2d(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_rdram = rdram;
        if (ctx->pc == k2DList)
        {
            g_2dCalls.fetch_add(1u, std::memory_order_relaxed);
            g_2dThisFrame.fetch_add(1u, std::memory_order_relaxed);
            trace("2D%u ", 0u);
        }
        sub_0033F630_0x33f630(rdram, ctx, runtime);
    }

    inline void frameEnd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_rdram = rdram;
        if (ctx->pc == kFrameEnd)
        {
            trace("FE%u ", 0u);
            toa::wide_rooms::frameEnd(rdram);
            toa::wide_hide::frameEnd(rdram);
        }
        sub_0032DEF0_0x32def0(rdram, ctx, runtime);
        if (g_k > 1.0f)
        {
            const uint32_t game = READ32(kGamePtr) & 0x1FFFFFFu;
            const uint32_t mode = game != 0u && game + 0x3B0u <= 0x2000000u ? READ32(game + 0x3ACu) & 0xFFFu : ~0u;
            const bool logos = mode == 0u; // the boot's logos and memory card page
            g_kNow = logos ? 1.0f : g_k;
            const float cap = logos ? ps2_widescreen::kGameRatio : 0.0f;
            if (cap != g_cap)
            {
                g_cap = cap;
                ps2_host_display::setAspectCap(cap);
                std::fprintf(stderr, "[widescreen] %s\n", logos ? "logos: shown at 4:3" : "wide view again");
            }
        }
    }

    // Skits: RenderWare's 2D toolkit (see (3) at the top).
    constexpr uint32_t kToolkitCamera = TOA_A(0x308900u), kToolkitMatrix = TOA_A(0x308D60u);
    constexpr uint32_t kShapeRa = TOA_A(0x313A2Cu);     // its call in the shape's draw function: $s2 = the shape
    constexpr uint32_t kToolkitWindow = TOA_A(0x6165E4u); // view window x 2: width, height
    constexpr uint32_t kToolkitAspect = TOA_A(0x6166E8u); // width / height, 1
    constexpr uint32_t kToolkitPage = TOA_A(0x616600u); // page -> camera space: right, up, at, position (4 words each)
    constexpr uint32_t kToolkitDepth = TOA_A(0x6166C8u);
    inline bool inSkit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t game = READ32(kGamePtr) & 0x1FFFFFFu;
        return game != 0u && game + 0x3B0u <= PS2_RAM_SIZE && (READ32(game + 0x3ACu) & 0xFFFu) == 0xBu;
    }

    // How much wider than 4:3 the page is: 1, but in a state an older build saved inside a skit it was fitted to that
    // run's wide window.
    inline float pageK(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const float w = asFloat(READ32(kToolkitWindow)), h = asFloat(READ32(kToolkitWindow + 4u));
        const float k = h > 0.0f ? w / (h * (4.0f / 3.0f)) : 1.0f;
        return k > 1.01f && k < 4.0f ? k : 1.0f;
    }

    // Where a shape lies on the page: 0 its left edge, 1 its right edge.
    struct Span { float lo = 0.0f, hi = 0.0f; };

    // A portrait that waits or leaves beside the page is out of sight at 4:3; here the side bands would show it. The way
    // out of the page is stretched instead: from where a shape's edge reaches the page's edge to where the shape is
    // outside, it moves on by the width of the band, so it comes from and goes to the edge of the wide picture.
    inline float bandShift(const Span &s, float k)
    {
        const float out = s.hi > 1.0f ? s.hi - 1.0f : s.lo < 0.0f ? -s.lo : 0.0f, width = s.hi - s.lo;
        const float t = out <= 0.0f ? 0.0f : out >= width ? 1.0f : out / width;
        const float shift = 0.5f * (k - 1.0f) * t * t * (3.0f - 2.0f * t);
        return s.hi > 1.0f ? shift : -shift;
    }

    // The eyes and the mouth lie on the face, off its middle, and are drawn after it: a clearly smaller shape inside the
    // last bigger one moves with that one.
    struct Portrait
    {
        Span span;
        float shift = 0.0f;
        float shiftOf(const Span &s, float k)
        {
            constexpr float kSlack = 0.02f;
            const float width = s.hi - s.lo;
            if (width < 0.8f * (span.hi - span.lo) && s.lo >= span.lo - kSlack && s.hi <= span.hi + kSlack)
                return shift;
            span = s, shift = bandShift(s, k);
            return shift;
        }
    };
    inline Portrait g_portrait;

    inline void toolkitCamera(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static Whole<uint32_t> call; // the camera
        if (ctx->pc == kToolkitCamera)
            call.begin(ctx, GPR_U32(ctx, 4));
        sub_00308900_0x308900(rdram, ctx, runtime);
        g_portrait = {};
        if (!call.ended(ctx))
            return;
        const uint32_t cam = call.keep;
        if (cam == 0u || g_k == 1.0f || cam != mainCamera(rdram, ctx, runtime) || !inSkit(rdram, ctx, runtime))
            return;
        const float h = asFloat(READ32(kToolkitWindow + 4u)), w = h * (4.0f / 3.0f);
        if (!(h > 0.0f) || !(asFloat(READ32(kToolkitWindow)) > w))
            return; // already 4:3
        WRITE32(kToolkitWindow, asBits(w));
        WRITE32(kToolkitAspect, asBits(w / h));
    }

    // Where a shape lies on the page. page: the page's width in camera space.
    inline bool spanOf(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t shape, float page, Span &span)
    {
        const auto ok = [](uint32_t a, uint32_t size) { return a != 0u && a < PS2_RAM_SIZE && size <= PS2_RAM_SIZE - a; };
        const auto ptr = [&](uint32_t a) { return READ32(a) & 0x1FFFFFFFu; };
        shape &= 0x1FFFFFFFu;
        if (!(page > 0.0f) || !ok(shape, 0xC0u) || !ok(ptr(shape + 0xB0u), 12u))
            return false;
        const uint32_t geometry = ptr(ptr(shape + 0xB0u) + 8u);
        if (!ok(geometry, 0x60u) || !ok(ptr(geometry + 0x5Cu), 0x18u))
            return false;
        const uint32_t n = READ32(geometry + 0x14u), verts = ptr(ptr(geometry + 0x5Cu) + 0x14u);
        if (n == 0u || n > 65535u || !ok(verts, n * 12u))
            return false;
        const float rx = asFloat(READ32(kToolkitPage)), ux = asFloat(READ32(kToolkitPage + 0x10u)), x0 = asFloat(READ32(kToolkitPage + 0x30u));
        span = {1e30f, -1e30f};
        for (uint32_t i = 0u; i < n; ++i) // the camera's x grows to the left
        {
            const float x = 0.5f - (x0 + rx * asFloat(READ32(verts + i * 12u)) + ux * asFloat(READ32(verts + i * 12u + 4u))) / page;
            span.lo = x < span.lo ? x : span.lo, span.hi = x > span.hi ? x : span.hi;
        }
        return true;
    }

    inline void toolkitMatrix(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static Whole<uint32_t> call; // the shape
        if (ctx->pc == kToolkitMatrix)
        {
            call.open = false;
            if (GPR_U32(ctx, 31) == kShapeRa)
                call.begin(ctx, GPR_U32(ctx, 18));
        }
        sub_00308D60_0x308d60(rdram, ctx, runtime);
        if (!call.ended(ctx))
            return;
        const uint32_t shape = call.keep;
        if (g_kNow == 1.0f || !inSkit(rdram, ctx, runtime))
            return;
        const float page = asFloat(READ32(kToolkitWindow)) * asFloat(READ32(kToolkitDepth)); // its width in camera space
        Span span;
        if (!spanOf(rdram, ctx, runtime, shape, page, span))
            return;
        const bool wide = span.hi - span.lo >= 0.95f;
        const float shift = wide ? 0.0f : g_portrait.shiftOf(span, g_kNow);
        const float fit = 1.0f / pageK(rdram, ctx, runtime), scale = wide ? fit * g_kNow : fit;
        if (scale == 1.0f && shift == 0.0f)
            return;
        // The result is the page's matrix x the camera's: along the camera's right axis the rows get (scale - 1) times
        // their own part, a portrait's position gets the shift. It is made anew at every call, nothing has to be put back.
        const uint32_t out = GPR_U32(ctx, 2) & 0x1FFFFFFFu, camera = mainCamera(rdram, ctx, runtime);
        const uint32_t right = (READ32(ADD32(camera, 4u)) & 0x1FFFFFFFu) + 0x50u;
        if (out + 0x40u > PS2_RAM_SIZE || right + 12u > PS2_RAM_SIZE)
            return;
        for (uint32_t row = scale == 1.0f ? 3u : 0u; row < 4u; ++row)
        {
            const float more = (scale - 1.0f) * asFloat(READ32(kToolkitPage + row * 0x10u)) - (row == 3u ? shift * page * fit : 0.0f);
            for (uint32_t c = 0u; c < 3u; ++c)
                WRITE32(out + row * 0x10u + c * 4u, asBits(asFloat(READ32(out + row * 0x10u + c * 4u)) + more * asFloat(READ32(right + c * 4u))));
        }
    }

    // cutgone-1220: the flip hold's frame count (ps2x::fliphold), every show-raster call. Bound on its own while the
    // wide view's hooks are off; showRaster below counts too.
    inline void flipHoldShow(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kShowRaster)
            ps2x::fliphold::noteFrameShown();
        sub_00194270_0x194270(rdram, ctx, runtime);
    }

    inline void showRaster(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_rdram = rdram;
        if (ctx->pc == kShowRaster)
            ps2x::fliphold::noteFrameShown(); // cutgone-1220
        const bool mainShow = ctx->pc == kShowRaster && g_k != 1.0f && GPR_U32(ctx, 4) == mainCamera(rdram, ctx, runtime);
        if (mainShow && g_win)
        {
            g_win = false;
            if (g_probe)
                g_fBlocks.fetch_add(countBlocks(rdram, ctx, runtime, g_w0, true), std::memory_order_relaxed);
            g_nRanges = 0;
        }
        if (ctx->pc == kShowRaster && GPR_U32(ctx, 4) == mainCamera(rdram, ctx, runtime))
        {
            trace("SR%u", 0u);
            if (g_trace && g_frames.load(std::memory_order_relaxed) == 60u)
                dumpWindow(rdram, ctx, runtime);
            if (g_trace && g_traceLen)
            {
                std::fprintf(stderr, "[ws-ee] frame %u: %s\n", g_frames.load(), g_traceBuf);
                g_traceLen = 0;
            }
            const uint32_t n = g_frames.fetch_add(1u, std::memory_order_relaxed) + 1u;
            const bool has3d = g_mainBeginsThisFrame.exchange(0u, std::memory_order_relaxed) != 0u;
            const bool has2d = g_2dThisFrame.exchange(0u, std::memory_order_relaxed) != 0u;
            (has3d ? g_frames3d : g_framesNo3d).fetch_add(1u, std::memory_order_relaxed);
            if (has2d)
                g_frames2dList.fetch_add(1u, std::memory_order_relaxed);
            if (!has3d && !has2d)
                g_framesNo3dNo2d.fetch_add(1u, std::memory_order_relaxed);
            if (n % 100u == 0u)
                report("every 100 frames");
        }
        sub_00194270_0x194270(rdram, ctx, runtime);
    }

    inline float parseK(const char *v)
    {
        return v ? ps2_widescreen::widening(v) : 1.0f;
    }
} // namespace detail

// Before the runtime opens the GS: a wide mode presents the frame at its own ratio (letterbox / pillarbox when the
// window ratio differs; 16:9 on a 16:9 window fills it). Overrides toa.ini Aspect only while the knob is on.
inline void applyAspect()
{
    const char *mode = std::getenv("PS2X_WIDESCREEN");
    if (detail::parseK(mode) != 1.0f)
    {
#ifdef _WIN32
        _putenv_s("PS2X_ASPECT", mode);
#else
        setenv("PS2X_ASPECT", mode, 1);
#endif
    }
}

inline void install(PS2Runtime &runtime)
{
    using namespace detail;
    const char *mode = std::getenv("PS2X_WIDESCREEN");
    g_k = parseK(mode);
    g_kNow = g_k;
    ps2_widescreen::g_squeeze2d = g_k;
    const char *probe = std::getenv("PS2X_WIDESCREEN_PROBE");
    g_probe = probe && !std::strcmp(probe, "1");
    if (mode && *mode && g_k == 1.0f && std::strcmp(mode, "off") && std::strcmp(mode, "0"))
        std::fprintf(stderr, "[widescreen] PS2X_WIDESCREEN=%s not known (%s): off\n", mode, ps2_widescreen::kModeList);
    {
        // The state file extension in every mode: a file saved with calls held is put right even when loaded with the
        // wide view off (an empty chunk is written then).
        const uint32_t entries[12] = {TOA_A(0x1BACF0u), TOA_A(0x1BAE58u), TOA_A(0x1BB008u), TOA_A(0x1BB398u),
                                      TOA_A(0x1BB730u), TOA_A(0x1BB9B8u), TOA_A(0x1BBC68u), TOA_A(0x1BBEF0u),
                                      TOA_A(0x1BC2A0u), TOA_A(0x1BC650u), TOA_A(0x1BC910u), TOA_A(0x1BCBE0u)};
        std::memcpy(g_entries, entries, sizeof(entries));
        g_im2dRam = runtime.memory().getRDRAM();
        ps2x::savestate::registerExtension("toa.widescreen.im2d", &saveHeld, &loadHeld);
    }
    if (ps2x::fliphold::enabled() && !runtime.replaceFunction(kShowRaster, &flipHoldShow)) // cutgone-1220
        std::fprintf(stderr, "[gs] flip hold: the show-raster hook is not bound: off\n");
    if (g_k == 1.0f && !g_probe)
        return;
    bool bound = bindEntries(runtime, kSetViewWindow, &setViewWindow);
    bound = runtime.replaceFunction(kTransform, &transformPoint) && bound;
    bound = runtime.replaceFunction(kViewBuildPersp, &viewBuild<kViewBuildPersp, &sub_00193658_0x193658, true>) && bound;
    bound = runtime.replaceFunction(kViewBuildPar, &viewBuild<kViewBuildPar, &sub_00193D70_0x193d70, false>) && bound;
    bound = runtime.replaceFunction(kWorkerSky, &xfWorker<kWorkerSky, &sub_001B1E28_0x1b1e28>) && bound;
    bound = runtime.replaceFunction(kWorkerGeneric, &xfWorker<kWorkerGeneric, &sub_0018FD90_0x18fd90>) && bound;
    if (g_probe) // census and proof counters only
    {
        bound = runtime.replaceFunction(kBeginUpdate, &beginUpdate) && bound;
        bound = runtime.replaceFunction(k2DList, &list2d) && bound;
        bound = runtime.replaceFunction(kShowRaster, &showRaster) && bound;
    }
    bound = runtime.replaceFunction(kFrameEnd, &frameEnd) && bound; // census counters; the logo check
    bound = runtime.replaceFunction(TOA_A(0x1BACF0u), &im2dPtrHandler<TOA_A(0x1BACF0u), &sub_001BACF0_0x1bacf0, 2>) && bound;
    bound = runtime.replaceFunction(TOA_A(0x1BAE58u), &im2dPtrHandler<TOA_A(0x1BAE58u), &sub_001BAE58_0x1bae58, 3>) && bound;
    bound = bindEntries(runtime, kToolkitCamera, &toolkitCamera) && bound;
    bound = bindEntries(runtime, kToolkitMatrix, &toolkitMatrix) && bound;
    bound = runtime.replaceFunction(TOA_A(0x1BB008u), &im2dHandler<TOA_A(0x1BB008u), &sub_001BB008_0x1bb008, false>) && bound;
    bound = runtime.replaceFunction(TOA_A(0x1BB398u), &im2dHandler<TOA_A(0x1BB398u), &sub_001BB398_0x1bb398, false>) && bound;
    bound = runtime.replaceFunction(TOA_A(0x1BB730u), &im2dHandler<TOA_A(0x1BB730u), &sub_001BB730_0x1bb730, false>) && bound;
    bound = runtime.replaceFunction(TOA_A(0x1BB9B8u), &im2dHandler<TOA_A(0x1BB9B8u), &sub_001BB9B8_0x1bb9b8, false>) && bound;
    bound = runtime.replaceFunction(TOA_A(0x1BBC68u), &im2dHandler<TOA_A(0x1BBC68u), &sub_001BBC68_0x1bbc68, false>) && bound;
    bound = runtime.replaceFunction(TOA_A(0x1BBEF0u), &im2dHandler<TOA_A(0x1BBEF0u), &sub_001BBEF0_0x1bbef0, true>) && bound;
    bound = runtime.replaceFunction(TOA_A(0x1BC2A0u), &im2dHandler<TOA_A(0x1BC2A0u), &sub_001BC2A0_0x1bc2a0, true>) && bound;
    bound = runtime.replaceFunction(TOA_A(0x1BC650u), &im2dHandler<TOA_A(0x1BC650u), &sub_001BC650_0x1bc650, true>) && bound;
    bound = runtime.replaceFunction(TOA_A(0x1BC910u), &im2dHandler<TOA_A(0x1BC910u), &sub_001BC910_0x1bc910, true>) && bound;
    bound = runtime.replaceFunction(TOA_A(0x1BCBE0u), &im2dHandler<TOA_A(0x1BCBE0u), &sub_001BCBE0_0x1bcbe0, true>) && bound;
    // Resume slots only while the squeeze runs (the probe alone squeezes nothing).
    char slotText[160] = "not bound (squeeze off)";
    if (g_k != 1.0f)
    {
        static constexpr uint32_t kUsa[13] = {0x1BACF0u, 0x1BAE58u, 0x1BB008u, 0x1BB398u, 0x1BB730u, 0x1BB9B8u, 0x1BBC68u,
                                              0x1BBEF0u, 0x1BC2A0u, 0x1BC650u, 0x1BC910u, 0x1BCBE0u, 0x1BCE98u};
        const uint32_t *entries = g_entries;
        g_resumeBase = entries[0], g_resumeWords = (kUsa[12] - kUsa[0]) / 4u;
        bool slotsOk = true;
        int len = std::snprintf(slotText, sizeof(slotText), "resume slots");
        for (uint32_t h = 0; h < 12u; ++h)
        {
            // Same layout in both regions: each handler is kUsa[h + 1] - kUsa[h] bytes from its own entry.
            if (entries[h] - entries[0] != kUsa[h] - kUsa[0])
                slotsOk = false;
            const uint32_t n = bindResume(runtime, entries[h], entries[h] + (kUsa[h + 1] - kUsa[h]), slotsOk);
            if (!n)
                std::fprintf(stderr, "[widescreen] ERROR: Im2D handler %08x has no resume slot: its cut-off calls cannot be finished squeezed\n", entries[h]);
            if (len > 0 && static_cast<size_t>(len) < sizeof(slotText))
                len += std::snprintf(slotText + len, sizeof(slotText) - len, "%s%u", h ? "/" : " ", n);
        }
        bound = slotsOk && bound;
    }
    if (g_k != 1.0f)
    {
        if (!toa::wide_map_page::install(runtime, &toa::wide_map_page::hide<g_kNow>))
            std::fprintf(stderr, "[widescreen] the World Map page's names and marks are not bound: they end at the 4:3 picture's edge\n");
        const bool observe = bound && toa::wide_hide::install(runtime);
        bound = toa::wide_rooms::install(runtime, g_k, observe ? &actorPicture : nullptr) && bound;
        const char *sky = std::getenv("PS2X_WINDOW_SKY");
        if (!sky || (std::strcmp(sky, "0") && std::strcmp(sky, "off")))
        {
            g_atomicDraw = runtime.lookupFunction(kAtomicDraw);
            g_matrixMul = runtime.lookupFunction(kMatrixMul);
            if (!g_atomicDraw || !g_matrixMul || !bindEntries(runtime, kAtomicDraw, &atomicDraw) || !runtime.replaceFunction(kMatrixMul, &skyMultiply))
                std::fprintf(stderr, "[widescreen] window sky not bound\n");
        }
    }
    const char *tr = std::getenv("PS2X_WIDESCREEN_TRACE");
    g_trace = g_probe && tr && *tr == '1';
    if (g_trace)
        bound = runtime.replaceFunction(TOA_A(0x194218u), &endUpdate) && bound;
    std::fprintf(stderr, "[widescreen] %s: main camera view window x * %.4f (5 sites), 4:3 screen x at 5 transform sites, Im2D handler squeeze (%s, %s)%s\n",
                 g_k == 1.0f ? "off" : mode, g_k, bound ? "bound" : "NOT all bound", slotText, g_probe ? "; census probe on" : "");
}
} // namespace toa::widescreen
