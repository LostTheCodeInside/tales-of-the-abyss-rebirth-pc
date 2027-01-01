// Level A of the native renderer (finding 011): draws decoded GS primitives (GSPrimitiveBatch, as the GS front end
// hands them to a GSRasterBackend) with a graphics API through render_device.h, at any integer scale. Consecutive
// batches with the same GS state become one draw; textures are decoded from GSMemory when a draw needs them and
// cached by their registers, palette and the write count of their pages.
//
// Render targets: every frame buffer and Z buffer drawn into is a GPU target, found by its base, width and format,
// as tall as its draws reached. Each 8 KB page of GS memory belongs to at most one target; while a target is dirty
// (drawn since) its GPU copy is the newer one, otherwise GSMemory holds the truth. Before GS memory is read through
// GSMemory (a texture, a CLUT load, the source of a transfer) the targets on those pages copy themselves back into it
// (sync); a write through GSMemory (a transfer, single pixels) or a new target on the same pages drops them, and the
// next draw takes their pages from GSMemory again (at 1x: an upscaled target loses its detail there).
#pragma once

#include "gs_tex_share.h"
#include "gs_depth_mask.h"
#include "gs_memory.h"
#include "gs_shadow.h"
#include "gs_hd_font.h"
#include "gs_tex_pack.h"
#include "gs_tex_upscale.h"
#include "native_frame_timing.h"
#include "gs_add_boxes.h"
#include "render_device.h"

#include <type_traits>
#include <new>
#include <algorithm>
#include <array>
#include <bitset>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <tuple>
#include <unordered_map>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace toa_lbgpu { struct Run; }

namespace toa::render
{
    void lbCutList(const uint8_t *mem, uint32_t kind, uint32_t top, uint32_t itop, uint32_t window, std::vector<uint32_t> &list); // level B: the triangles of a cut run

    // noclear-1224: a vertex list whose resize() leaves the new vertices as they are: they are written whole right after (3 % of the GS thread went into clearing them).
    template <class T> struct NoClear : std::allocator<T>
    {
        template <class U> struct rebind { using other = NoClear<U>; };
        template <class U> void construct(U *p) noexcept { ::new (static_cast<void *>(p)) U; }
        template <class U, class... A> void construct(U *p, A &&...a) { ::new (static_cast<void *>(p)) U(std::forward<A>(a)...); }
    };
    using VertexList = std::vector<GpuVertex, NoClear<GpuVertex>>;
    static_assert(std::is_trivially_default_constructible_v<GpuVertex>);

    class GSRenderer
    {
    public:
        void setGuestTick(uint64_t tick) { m_guestTick = tick; } // the EE vsync tick of the field being drawn
        // GS features a draw used that this renderer does not reproduce exactly (counted per draw).
        enum Inexact
        {
            BlendDestAlpha,     // blend factor Ad: Ad/255 instead of Ad/128
            BlendOverOne,       // a blend coefficient of 1 + factor: clamped to 1
            ColClampOff,        // COLCLAMP 0 (wrap): the target clamps
            DestAlphaTest,      // DATE
            Pabe,
            Dither,
            PartialFbMask,      // FBMSK not whole channels
            FrameFormat,        // frame buffer not PSMCT32/PSMCT24
            TextureFormat,      // a texture format the decoder does not know
            AlphaTestTwoPass,   // AFAIL other than KEEP: a second pass, exact unless primitives of one draw overlap
                                // (all of the above: fixed-function mode only; exact mode does them per pixel)
            DepthOnFrame,       // Z buffer on the frame buffer's pages: drawn without Z
            InexactCount
        };

        struct Stats
        {
            uint32_t batches = 0;
            uint32_t triangles = 0;
            uint32_t draws = 0;          // draw calls (two-pass alpha tests count twice)
            uint32_t textures = 0;       // made or filled again (decoded and uploaded, or made from a target)
            uint32_t textureHits = 0;
            uint32_t otherTarget = 0;    // batches for another frame buffer than begin()'s (drawn into their own target)
            uint32_t unsupported = 0;    // points, lines
            uint32_t targetReads = 0;    // targets copied back into GS memory (a texture, CLUT or transfer reads them)
            uint32_t targetsCreated = 0; // targets made from GS memory (first draw, after a drop, taller)
            uint32_t targetsDropped = 0; // targets dropped (written through GS memory, another target on their pages)
            uint64_t syncMicros = 0;     // time in target copies back into GS memory, targets made, textures decoded
            uint64_t createMicros = 0;
            uint64_t decodeMicros = 0;
            // readFrame (the shown frame): other targets' pages read back into GS memory first, then the shown target's
            // read-back - the time in it, and the part of that the CPU waited for the GPU (the field's work finishing).
            uint64_t frameSyncMicros = 0;
            uint64_t frameReadMicros = 0;
            uint64_t frameWaitMicros = 0;
            uint32_t vu1Runs = 0;        // level B: VU1 runs drawn from their VU memory
            uint32_t gpuTextures = 0;    // textures made from a target on the GPU (no read-back)
            uint32_t vu1Triangles = 0;
            uint32_t inexact[InexactCount] = {};
            // GS memory on the GPU (setGpuMemory, B5): pages written from GSMemory into the GPU's copy, target stores
            // into it (no read-back), textures decoded from it, and the GPU's copy read back into GSMemory per reason
            // (FetchTexture: a texture or CLUT the CPU decodes; FetchWrite: a write through GS memory; FetchRead: a CPU
            // read). mirrorConflicts: pages newer in both copies (a bug: stays 0). mirrorMicros: the CPU time in it all.
            uint32_t mirrorUploads = 0, mirrorUploadPages = 0;
            uint32_t mirrorStores = 0;
            uint32_t gpuDecodes = 0;
            uint32_t fetches[3] = {}, fetchPages = 0;
            uint32_t mirrorConflicts = 0;
            uint64_t mirrorMicros = 0;
            uint32_t maskedMerges = 0, maskedPages = 0; // masked writes: Merge passes, pages merged
            // CLUT loads from stale pages without a read-back (n4-2): every texel written since the GPU's last store /
            // no load with these registers.
            uint32_t clutCpuLoads = 0, clutNoLoads = 0, clutCpuMismatches = 0;
            // Render scopes (n4-b): opened, with no draw, opened on the same target as the scope before; why each one
            // ended (ScopeEnd); textures made from a target per reason (no texture / the source drew since / another
            // area / GS memory newer), of them covering the whole texture (no decode) and on the target being drawn
            // (feedback), the texels copied, and the texels GPU decodes made.
            uint32_t scopes = 0, emptyScopes = 0, sameTargetScopes = 0;
            uint32_t scopeEnds[11] = {};
            uint32_t copyWhy[4] = {}, copyWhole = 0, copyFeedback = 0;
            uint32_t feedbackKept = 0; // primitives that kept their own target's texture (setFeedbackRuns)
            // setScopeDefer: device ops recorded before the open scope's draws instead of ending it, refills that went
            // into a texture's spare while the scope's draws still read the old texels, and refills that ended the
            // scope anyway (the spare read by them as well, or a copy over part of the old texels).
            uint32_t hoisted = 0, renamed = 0, renameClosed = 0;
            // n4-b b4: binds that ended the open scope by reason (another colour target / a Z buffer on the bound one,
            // not joined / another Z buffer / more rows / stale pages), Z buffers taken into the open scope instead
            // (setZJoin), binds of a target no draw followed before the next one, and rename ends by reason (a refill
            // of part of the texture / its spare read by the kept draws as well).
            uint32_t bindEnds[5] = {}, zJoined = 0, idleBinds = 0, renameWhy[2] = {};
            uint64_t copyTexels = 0, decodeTexels = 0;
            // n4-b b6: GPU decodes by reason (no texture yet / GS memory newer / other: another area, the source drew),
            // and the pixels written through GS memory, of them leaving the bytes as they were (setSameWrites).
            uint32_t decodeWhy[3] = {};
            uint32_t decodesAhead = 0, aheadUsed = 0; // setDecodeAhead: textures decoded before their draw, and those a draw then took
            uint32_t decodeMemoryBy[4] = {}; // b7: of decodeWhy[1], newest page by a write / a write into a captured page / a GPU store / a load
            uint64_t memoryWrites = 0, unchangedWrites = 0;
            // n5: the knobs on (bit 0 fast upload, bit 1 palette cache, bit 2 vertex direct), pixels the fast upload path
            // stored, paletteHash() calls and cache hits, CLUT loads and of them the ones that left every entry as it was,
            // the kept draws' vertices built in place (n5-4) and copied into the scope's list.
            uint32_t n5Knobs = 0;
            uint64_t fastPixels = 0, paletteHashes = 0, paletteHits = 0, clutLoads = 0, clutSame = 0;
            uint64_t directVertices = 0, copiedVertices = 0;
            // n5-4 part 2 (bit 3 vertex span): spans opened, vertices drawn from them, spans that ran full (copied to
            // host memory) and scopes the device gave none.
            uint64_t spanScopes = 0, spanVertices = 0, spanSpills = 0, spanMisses = 0;
            // n6: the knobs on (bit 0 upload span) and the groups of a block row the n6-1 upload loop stored.
            uint32_t n6Knobs = 0;
            uint64_t spanGroups = 0;
            uint64_t clutReplays = 0, clutHashHits = 0; // n6-2
            // n6-3 (counters only): primitives drawn and the sprites among them (two triangles, six vertices each).
            uint64_t primitives = 0, sprites = 0;
        };
        // Why a render scope ended (Stats::scopeEnds).
        enum ScopeEnd : uint8_t
        {
            EndOther, EndTarget, EndCopy, EndDecode, EndRefill, EndMasked, EndUpload, EndStore, EndRefresh, EndFetch, EndFrame,
            ScopeEndCount
        };
        static_assert(sizeof(Stats::scopeEnds) / sizeof(uint32_t) == ScopeEndCount);
        enum FetchReason
        {
            FetchTexture,
            FetchWrite,
            FetchRead
        };

        static const char *inexactName(int which);
        // A 16-bit frame buffer pixel from its widened form in a target (readFrame).
        static uint32_t packCt16(uint32_t widened);

        GSRenderer(Device &device, GSMemory &memory, uint32_t scale);
        ~GSRenderer();

        // render_proto: the frame buffer `frame` and Z buffer `zbuf`, width x height GS pixels, as targets made from
        // their contents in GSMemory; readColor/readDepth read them.
        bool begin(const GSFrameReg &frame, const GSZbufReg &zbuf, uint32_t width, uint32_t height);
        void submit(const GSPrimitiveBatch &batch);
        // addearly-1225 (PS2X_NATIVE_ADD_EARLY=0: as before): the additive draws' pixels that add nothing end before their texture is read.
        void setAddEarly(bool on) { m_addEarly = on; }
        void setSoftPlants(bool on) { m_softPlants = on; } // PS2X_NATIVE_SOFT_PLANTS (GS_ANISO shaders only): cut-out pictures without a filter are filtered above 1x
        void setSoftLight(bool on) { m_softLight = on; } // PS2X_NATIVE_SOFT_LIGHT: unfiltered light of 3D draws is filtered above 1x
        // addbox-1225 (PS2X_NATIVE_ADD_BOX=0: as before): their large triangles are cut to the part that can add something (gs_add_boxes.h).
        void setAddBox(bool on) { m_addBox = on; }
        // lines-1222 (PS2X_NATIVE_LINES=0: left out, as before): lines and points are drawn as quads one GS pixel wide, so they grow with the scale.
        // log (tests): a line on stderr for each new kind (primitive, GS settings), and the counts every 300 fields.
        void setLines(bool on, bool log)
        {
            m_lines = on;
            m_lineLog = log;
        }
        // Characters' shadows in their own shape (gs_shadow.h, on by default; PS2X_NATIVE_SHADOWS=0: off). Without this call the game's blots stay.
        bool warmShadow()
        {
            if (!m_shadowMask)
                m_device.warmShadow(shadow::kCols * shadow::kCell, shadow::kRows * shadow::kCell, m_shadowMask, m_shadowDepth, m_shadowTexture);
            return m_shadowMask != nullptr;
        }
        // TEXFLUSH: the next batch starts a new draw, so a texture that is a render target is read again.
        void textureFlush();
        // Level B: a VU1 run of the field (kind 0), skinned (kind 1), two-pass field (kind 2, once per pass) or field with
        // scrolling S, T (kind 3)
        // renderer drawn from its 16 KB of VU memory, with the GS state of its (pass's) first primitive (`batch`);
        // stands for the run's primitives, which are not submitted.
        void submitVu1(const uint8_t *vuMemory, uint32_t top, uint32_t itop, uint32_t kind, const GSPrimitiveBatch &batch,
                       bool secondPass = false);
        // Level B (Vulkan only, default off): runs of the shared ring (runtime/gs/gs_levelb.h, by sequence number) drawn
        // with vs_vu1 from windows of the frame's GPU ring (file-static in gs_renderer.cpp: no data member, the layout
        // other files see stays), with `batch`'s GS state: one draw (count 1) or one instanced draw (count up to 128, same
        // kind and state). A run overwritten in the ring meanwhile is left out. Returns the runs drawn.
        uint32_t lbgpuDraw(const uint32_t *seqs, uint32_t count, uint32_t kind, const GSPrimitiveBatch &batch, bool secondPass);
        // ClearFramebuffer: the scissor rectangle of the context's frame buffer filled with RGBA (FBA applies), as an
        // untextured sprite without Z.
        void clear(const GSContext &context, uint32_t rgba);

        // GS memory through the renderer, which keeps the targets on the pages involved coherent.
        void loadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut);
        void beginTransfer(const GSTransferCommand &command);
        void upload(const uint8_t *data, size_t bytes);
        void writeVram(uint8_t psm, uint32_t block, uint32_t bw, uint32_t x, uint32_t y, uint32_t value);
        // GSMemory got new contents (a save state): every target and texture goes. fetchFirst: GSMemory gets the GPU's
        // newer pages back first (false when the caller overwrites all of GSMemory next: the read-back is wasted).
        void reset(bool fetchFirst = true);

        // CPU reads of GS memory answered here, with no CPU GS behind (finding 011 section 3.19, B1); the pages first
        // get the newer contents of any target drawn on them. False when the GPU path failed (error()).
        // The bytes of a local-to-host transfer, packed as GSCpuBackend::PerformLocalToHostTransfer packs them.
        bool localToHost(const GSTransferCommand &command, std::vector<uint8_t> &out);
        // One pixel, as GSCpuBackend::ReadVram gives it.
        bool readVram(uint8_t psm, uint32_t block, uint32_t bw, uint32_t x, uint32_t y, uint32_t &value);
        // Every target's drawn pages into GSMemory: GSMemory is then all of GS memory.
        bool syncAll();
        // The pages whose GSMemory contents came back from a target (drawn on the GPU) since the last reset.
        const std::bitset<512> &gpuPages() const { return m_gpuPages; }
        // The GPU work so far, done.
        bool end();

        // The frame buffer at `block` (64-pixel width bw, `psm`), when a target holds it: its pixels at the output
        // scale (raw GS values: 32-bit RGBA with r in the low byte, 16-bit formats widened), width x height. False
        // when no target holds it; then GSMemory does, the newer contents of any target on its pages copied there.
        bool readFrame(uint32_t block, uint32_t bw, uint8_t psm, uint32_t rows, std::vector<uint32_t> &pixels, uint32_t &width,
                       uint32_t &height);
        // readFrame without the read-back (n3 S4b, Device::presentMerged): the target holding the frame buffer at
        // `block`, brought up to date, its first row of the frame buffer (output pixels) and the frame's size from
        // there in GS pixels. Other targets' newer contents on the frame buffer's pages go into GS memory without a
        // copy to the CPU. False when no target holds it (then readFrame).
        bool frameTarget(uint32_t block, uint32_t bw, uint8_t psm, uint32_t rows, Texture *&texture, uint32_t &originRows,
                         uint32_t &width, uint32_t &height);
        // Why the last frameTarget returned false: "no view", "error" or "refresh" ("" after a true).
        const char *frameMiss() const { return m_frameMiss; }
        // Once a field: textures whose pages were written since (never found again), not used for a while or least
        // recently used above a budget go, and targets not drawn or read for a while.
        void trim();

        // begin()'s targets at the output scale: RGBA8 (r in the low byte) and Z in GS units.
        bool readColor(std::vector<uint32_t> &rgba);
        bool readDepth(std::vector<float> &z);

        uint32_t width() const { return m_mainWidth * m_scale; }
        uint32_t height() const { return m_mainHeight * m_scale; }
        uint32_t scale() const { return m_scale; }
        const Stats &stats() const { return m_stats; }
        // Draw calls so far into the colour targets at this frame buffer (block, width in 64-pixel units); a target made
        // again starts from 0. A stopped movie's frame left on screen keeps its rows until the game draws (ps2_movie_view.h).
        uint64_t drawsInto(uint32_t block, uint32_t bw) const;
        // blink-1222: the same with the batch that still waits (sent first), and into every target the buffer lies in (a taller one that starts below it).
        uint64_t drawsIntoNow(uint32_t block, uint32_t bw);
        size_t targetCount() const { return m_targets.size(); }
        // Where each target sits in GS memory (diagnostics: shadow mode's comparison per target).
        struct TargetInfo
        {
            uint32_t block, bw, width, height;
            uint8_t psm;
            bool depth;
        };
        std::vector<TargetInfo> targetInfo() const;
        size_t textureCount() const { return m_textures.size(); }
        size_t textureBytes() const { return m_textureBytes; }

        // Emulate the GS's floored blend results with fixed-function blending (gs_draw.hlsl); on by default.
        void setBlendFloor(bool on) { m_blendFloor = on; }
        // Exact mode (render_device.h, ps_exact): the GS's pixel operations in the shader, when the device has
        // interlock/ROVs; on by default. exact() tells what the renderer chose (fixed at its first target).
        void setExact(bool on) { m_wantExact = on; }
        // Textures read from a target made from it on the GPU (Device::copyTargetToTexture) instead of a read-back into GS
        // memory and a decode; exact mode, formats CT32, CT24, CT16 and CT16S on the target's own layout. On by default.
        void setGpuTextures(bool on) { m_gpuTextures = on; }
        // n4-b b7 (PS2X_NATIVE_TEXEL_SOURCES, on by default): a texture over several targets' drawn pages is made from
        // each colour target on its layout, and only the rows none of them covers are decoded from GS memory (off: one
        // target at most, the whole texture decoded under its copy, as before).
        void setTexelSources(bool on) { m_texelSources = on; }
        // PS2X_NATIVE_FEEDBACK_SOURCE (on by default): a texture that starts in the draw's own colour target is made from that target
        // also when other targets have drawn pages under it (a 512-row texture over a 448-row frame reaches the Z buffer):
        // those go back into GS memory and only the rows the target does not cover are decoded (off: none is a source then,
        // the whole texture comes from GS memory at 1x, as before).
        void setFeedbackSource(bool on) { m_feedbackSource = on; }
        // n4-b: a draw whose texture is its own colour target keeps that texture (and its draw) for the next primitive
        // while the texels that primitive reads were not drawn since the texture was made (PS2X_NATIVE_FEEDBACK_RUNS=0:
        // every primitive is its own draw with a new copy, as before). On by default.
        void setFeedbackRuns(bool on) { m_feedbackRuns = on; }
        // PS2X_NATIVE_OWN_PIXEL (engeve-save-1222, on by default): a draw whose texture is its own colour target, read at the very pixel it writes (the picture made
        // brighter with itself), takes that pixel in the shader: no copy of the target before it, and the same primitives twice in a row are one draw.
        void setOwnPixel(bool on) { m_wantOwnPixel = on; }
        // PS2X_NATIVE_FAST_CLEAR (engeve-save-1222, on by default): the strips a picture starts with (plain sprites side by side over the whole target, one colour and one Z) are the card's
        // own clear of the two targets instead of draws.
        void setFastClear(bool on) { m_wantFastClear = on; }
        // PS2X_NATIVE_DEPTH_MASK (depth-mask-1223, on by default): the pass that writes the depth of field's mask into the picture's alpha, 7168 sprites that are
        // the same in every picture, is held back while it comes as known (gs_depth_mask.h) and drawn as one sprite. Anything else in between: drawn as it came.
        void setDepthMask(bool on) { m_wantDepthMask = on; }
        // Draws the calls held back so far as they came. Every other entry point does it first; for callers that read or change GSMemory themselves.
        enum MaskEnd : uint8_t
        {
            MaskOtherDraw, MaskOtherPalette, MaskOtherOrder, MaskLevelB, MaskTransfer, MaskRead, MaskPictureEnd, MaskReset, MaskSettings, MaskMode, MaskEndCount
        };
        void settleMask(MaskEnd why)
        {
            if (m_mask.holding() && !m_maskBusy)
                releaseMask(why);
        }
        // n4-b: a render scope's draws are kept until the scope ends and recorded then, as one rendering scope; device
        // ops that touch neither of its targets go in before them instead of ending it (GS memory uploads, masked
        // merges and read-backs, stores and loads of other targets, texture refills; a texture the kept draws read is
        // refilled into a spare of it). PS2X_NATIVE_SCOPE_DEFER=0: every draw is recorded at once and each of those
        // ops ends the scope, as before (A/B). On by default; set before the first draw.
        void setScopeDefer(bool on) { m_scopeDefer = on; }
        // The same between two fields: right after trim() only, where no scope is open and no draw is kept.
        void changeScopeDefer(bool on);
        // PS2X_NATIVE_DECODE_AHEAD (with setScopeDefer off): an indexed texture that is decoded again because the GPU drew
        // its pages takes along the other ones of its kind (same size, format and palette) whose pages are newer too. An
        // effect that reads a whole frame back as tiles then ends the render scope once, not once per tile.
        void setDecodeAhead(bool on) { m_decodeAhead = on; }
        // PS2X_NATIVE_SKIP_OUTSIDE (gsload-1223, on by default): sprites wholly outside the scissor are left out before any vertex is made (submit()).
        void setSkipOutside(bool on) { m_skipOutside = on; }
        // PS2X_NATIVE_DRAW_TRACE=<field> (test, default off; the backend turns scope defer off): for the draws that arrive while the backend's
        // field counter is `field`, one line per draw: the target, the area the draw may touch (its scissor), how many pixels of it changed since the last
        // look, their mean RGBA, a hash of the area, and the draw's state words. Numbers only; the same field on two machines gives comparable lines
        // (draw_trace_diff.py finds the first draw where they differ).
        void setDrawTrace(bool on, uint64_t field);
        void traceMark(uint64_t tick); // PS2X_NATIVE_DRAW_TRACE_FIELDS: a field boundary inside the traced window
        // n4-b b4: the first draw with Z on the bound colour target of an open scope whose draws so far had none takes
        // its Z buffer into the scope instead of ending it (those draws neither test against nor write Z: ZMSK on and
        // ZTE off or ZTST never / always). Only with setScopeDefer. PS2X_NATIVE_Z_JOIN=0 ends the scope, as before (A/B).
        void setZJoin(bool on) { m_zJoin = on; }
        // n5-4: with setScopeDefer, the primitive builder writes its vertices straight to m_pendingVertices (the pending
        // batch is its tail from m_batchStart) instead of m_vertices, and emit() keeps the batch's offset: no copy per
        // draw. PS2X_NATIVE_VERTEX_DIRECT=1; off by default; set before the first draw.
        void setVertexDirect(bool on)
        {
            m_vertexDirect = on;
            m_stats.n5Knobs = on ? (m_stats.n5Knobs | 4u) : (m_stats.n5Knobs & ~4u);
        }
        // n5-4 part 2: with setScopeDefer, the scope's vertices are written straight into device memory
        // (Device::beginVertices: no copy per draw on the device) instead of host memory. PS2X_NATIVE_VERTEX_SPAN=1; off
        // by default; set before the first draw.
        void setVertexSpan(bool on)
        {
            m_pendingVertices.enable(on ? &m_device : nullptr, &m_stats);
            m_stats.n5Knobs = on ? (m_stats.n5Knobs | 8u) : (m_stats.n5Knobs & ~8u);
        }
        // GS memory on the GPU as well (Device::gsMemoryOp, B5): targets are stored into the GPU's copy and textures
        // decoded from it there; GSMemory gets the GPU's copy back only when the CPU reads or writes those pages.
        // Exact mode with GPU textures, where the device has it; on by default, fixed at the first target.
        void setGpuMemory(bool on) { m_wantMirror = on; }
        bool gpuMemory() const { return m_mirror; }
        // Masked writes (s4g; off here, the game's back end turns them on unless PS2X_NATIVE_MASKED_WRITE=0, n4-1): a
        // write through GS memory into pages whose GPU copy is newer no longer reads them back first; GSMemory records
        // the bits it writes there and they are merged into the GPU's copy (GsMemoryOp::Merge) before its next use or
        // read-back.
        void setMaskedWrite(bool on) { m_maskedWrite = on; }
        // n4-b b8 (PS2X_NATIVE_MERGE_TOUCHED, on by default; =0 every masked page at each merge, as before): a pass,
        // upload or decode merges the masked pages it touches alone; the others wait for the op that touches them (a
        // read-back or CLUT check still merges them all), so several transfers' pages go into one merge.
        void setMergeTouched(bool on) { m_mergeTouched = on; }
        // n4-b b6 (PS2X_NATIVE_SAME_WRITES, on by default): writes through GS memory that leave the bytes as they were
        // do not make the page newer (its textures and the GPU's copy stay valid).
        void setSameWrites(bool on) { m_memory.setSameWrites(on); }
        void setUploadBlocks(bool on) { m_memory.setUploadBlocks(on); }
        // n5-1 (PS2X_NATIVE_FAST_UPLOAD, default off): host-to-local uploads store runs of pixels per format (GSMemory).
        void setFastUpload(bool on)
        {
            m_memory.setFastUpload(on);
            m_stats.n5Knobs = on ? (m_stats.n5Knobs | 1u) : (m_stats.n5Knobs & ~1u);
        }
        // n6-1 (PS2X_NATIVE_UPLOAD_SPAN, default off, acts with setFastUpload): the fast upload loop takes one address
        // per group of a block row's pixels (GSMemory::uploadSpan); the same result as n5-1's loop.
        void setUploadSpan(bool on)
        {
            m_memory.setUploadSpan(on);
            m_stats.n6Knobs = on ? (m_stats.n6Knobs | 1u) : (m_stats.n6Knobs & ~1u);
        }
        // n6-2 (PS2X_NATIVE_CLUT_PAGES, default off): a CLUT load whose source pages are unchanged since the same load
        // takes that load's entries, and its palette hash (GSMemory::setClutPages); the same result.
        void setClutPages(bool on)
        {
            m_memory.setClutPages(on);
            m_stats.n6Knobs = on ? (m_stats.n6Knobs | 2u) : (m_stats.n6Knobs & ~2u);
        }
        // n5-2 (PS2X_NATIVE_PALETTE_CACHE, default off): cached palette hashes; a CLUT load that changes no entry keeps
        // the open draw going (GSMemory).
        void setPaletteCache(bool on)
        {
            m_memory.setPaletteCache(on);
            m_stats.n5Knobs = on ? (m_stats.n5Knobs | 2u) : (m_stats.n5Knobs & ~2u);
        }
        // n4-2 (PS2X_NATIVE_CLUT_CPU, on by default, acts with masked writes only): a CLUT load whose texels the CPU
        // wrote since the GPU last stored into their pages reads GSMemory's copy without fetching those pages.
        void setClutFromCpu(bool on, bool verify = false)
        {
            m_clutFromCpu = on;
            m_clutVerify = verify;
        }
        // Truncate Gouraud colour and fog like the port's software GS (DrawFlag::SwRounding), for comparisons with it.
        void setSoftwareRounding(bool on) { m_swRounding = on; }
        // PS2X_NATIVE_ANISOTROPY: the most taps (2, 4, 8, 16) of a 3D draw's bilinear filter, 0 off (the default). Needs a
        // device made with DeviceOptions::anisotropy; issue() flags the draws, gs_draw.hlsl (GS_ANISO) filters them.
        void setAnisotropy(uint32_t limit)
        {
            m_anisotropy = limit;
            syncCopyLevels();
        }
        // PS2X_NATIVE_HD_TEXT / PS2X_NATIVE_TEX_FILTER=cubic (default off): sharp text and HUD edges / bicubic magnification at
        // a scale above 1. Need a device made with DeviceOptions::anisotropy and setAnisotropy(1) at least (the GS_ANISO shaders).
        void setTextureFilters(bool hdText, bool cubic) { m_hdText = hdText; m_cubic = cubic; }
        // PS2X_NATIVE_HD_ICONS: at a scale above 1 the button icon textures (runtime/ps2_button_icons.h's table: the game's
        // PS icons, the Xbox and key cap sets) are drawn from our own art at the targets' scale (gs_hd_icons.h).
        void setHdIcons(bool on) { m_hdIcons = on; }
        // PS2X_NATIVE_HD_FONT: the letters and numbers of the battle display, the menus and the results from our own curves (gs_hd_font.h).
        void setHdFont(bool on, bool wait) { m_hdFont = on ? std::make_unique<HdFont>(m_device, wait) : nullptr; if (on) m_hdFont->keep(m_scale); }
        // edges-1224: keep the cells text, HUD and menus touch (for the edge smoothing), and take a shown frame buffer's.
        void keepUiCells() { m_uiCells.resize(512); }
        const std::array<uint32_t, 28> *takeUiCells(uint32_t fbp)
        {
            if (fbp >= m_uiCells.size())
                return nullptr;
            m_uiCells[fbp].shown = true;
            return &m_uiCells[fbp].rows;
        }
        // PS2X_NATIVE_TEX_UPSCALE (default off): textures loaded into GS memory scaled 2x on a worker (gs_tex_upscale.h) and
        // drawn through the scaled sampler (texScale 2) once there; `sync` (PS2X_NATIVE_TEX_UPSCALE_SYNC, tests): each one
        // waited for, so a run's pictures do not depend on the worker's timing.
        void setTexUpscale(TexUpscaleMode mode, bool sync);
        // overlay-1212 (the settings panel, the EE held): another mode while the game runs. The texture cache, its upscaled
        // copies and the jobs on the way go (they are made again on use); targets and GS memory stay, so the picture does.
        void switchTexUpscale(TexUpscaleMode mode);
        TexUpscaleMode texUpscaleMode() const { return m_upscaler ? m_upscaler->mode() : TexUpscaleMode::Off; }
        bool exact() const { return m_exact; }

        // A target made again starts as tall as it has been (m_heights); on by default.
        void setHeightHints(bool on) { m_heightHints = on; }
        // battle-hitch-1222 (PS2X_NATIVE_DEPTH_ON_SHOWN=0: as before): a draw that only tests its Z (ZMSK) and names a Z buffer that is not there
        // but lies on the picture shown is drawn as if the Z buffer were its own frame buffer: without one. A Z target made there took the
        // shown picture's target away, and a present in between had to read GS memory back (85 ms, about every 10 s in battle).
        void setDepthOnShown(bool on) { m_depthOnShown = on; }
        uint64_t depthOnShown() const { return m_depthOnShownBinds; }
        // Debugging: the first `lines` target events (made, grown, dropped and why) on stderr.
        void setDebug(uint32_t lines) { m_debugLines = lines; }
        // Debugging: called with every texture decoded (RGBA8, its draw's state).
        std::function<void(const GSDrawState &, const std::vector<uint32_t> &, uint32_t, uint32_t)> onTextureDecoded;
        const std::string &error() const { return m_error; }
        // Testing (PS2X_NATIVE_FAIL_AT): the GPU path fails as if a device call had.
        void fail(const std::string &why)
        {
            if (m_error.empty())
                m_error = why;
        }
        // After a failure: every target's drawn pages into GS memory if the device still works (a failure that was not
        // the device's); true when they all came back. error() stays.
        bool rescue();

    private:
        struct Target
        {
            uint32_t block = 0, bw = 1;       // FBP / ZBP in blocks, FBW
            uint8_t psm = 0;                  // CT32 (also CT24), CT16, CT16S or a Z format
            bool depth = false;
            uint32_t width = 0, height = 0;   // GS pixels
            std::unique_ptr<Texture> texture; // at the output scale
            std::bitset<512> pages;
            std::bitset<512> dirty;           // its pages drawn since they were last copied into GS memory
            std::bitset<512> stale;           // its pages written through GS memory since (refresh: GS memory into it)
            uint64_t used = 0;                // m_field when last drawn or read
            uint64_t id = 0, version = 0;     // which target, and a count of its content changes (textures made from it)
            uint64_t draws = 0;               // draw calls into it (drawsInto)
            uint64_t shown = 0;               // m_field + 1 when last presented (frameTarget, readFrame)
        };
        static constexpr uint32_t kTexelSources = 4; // n4-b b7: targets one texture is made from at most
        struct CachedTexture
        {
            std::unique_ptr<Texture> texture;
            uint64_t used = 0;
            std::bitset<512> pages; // its texels' pages and their write count when it was decoded (part of its key)
            uint64_t version = 0;
            size_t bytes = 0;
            struct Part
            {
                uint64_t id = 0, version = 0; // made from that target (id) at that version on the GPU
                Rect area{};                  // the texels made from it
            };
            std::array<Part, kTexelSources> parts{}; // texelSources' targets (the first partCount)
            uint32_t partCount = 0;
            bool decoded = false;                   // the other texels are GS memory's at `version`
            uint64_t aheadVersion = 0;              // setDecodeAhead: `texture` holds the texels of this version already (0: no)
            uint8_t aheadWaste = 0;                 // how often in a row no draw took them
            bool storage = false;                   // made gpuWritten: the GPU can decode into it (B5)
            uint32_t scale = 1;                     // scale-native: texels per GS texel (m_scale for a scaled one)
            bool fromTarget = false;                // anisotropy: some texels were drawn by the GS (kept for the draws: never filtered)
            std::unique_ptr<Texture> spare;         // setScopeDefer: the other texture of a refill the kept draws read
            // setTexUpscale: the 2x copy the worker made of this texture at `version` (dropped when it is filled again).
            uint64_t tag = 0;          // which slot (a result for an earlier one under the same key is not taken)
            uint64_t filled = 0;       // m_field when its texels were last filled
            bool animated = false;     // its place in GS memory changes too often (m_upMotion): never upscaled
            uint8_t upState = 0;       // 0: not asked at this version, 1: a job queued, 2: done or not to ask again
            uint16_t upWrap = 0;       // the padding of `upscaled` (kTexUpscaleWrapU / V), its scale, kUpAi
            bool upPicture = false;    // esrgan: marked as the item picture at this version (its copy goes before HD text)
            // esrgan: the hash of the pages' bytes at the last fill (0: not known), and the version the copy is for. A load of the
            // same bytes again (R5) keeps the copy: the slot takes the new version, upVersion stays.
            uint64_t upHash = 0, upVersion = 0;
            std::shared_ptr<Texture> upscaled;
            size_t upBytes = 0;
            // sharpentry-1226: upContent: its texels and palette whatever its address (0: not known); upCopy: `upscaled` is one of m_share's;
            // upStandIn: bound by the content before this slot's own answer came (still asked for, as without it).
            uint64_t upContent = 0;
            TexShare<Texture>::Ref upCopy;
            bool upStandIn = false;
            // addearly-1225: an additive draw read it (its copy gets Texture::bounds too); m_field of its last fill; bounds made or not to be made at this version
            bool boundsWanted = false, boundsDone = false;
            uint64_t boundsFill = 0;
            // setHdIcons: our high-resolution art of a button icon texture (0: not checked at this version, 1: checked,
            // 2: made), at hdScale texels per GS texel; drawn in place of the texture and of its upscaled copy.
            uint8_t hdState = 0;
            uint8_t hdScale = 0;
            std::unique_ptr<Texture> hdIcon;
            // gs_hd_font.h: the letters known in this texture (0: not looked up at these texels, 1: none, 2: `font`).
            uint8_t fontState = 0;
            std::shared_ptr<HdFont::Face> font;
            // texpack-native (PS2X_NATIVE_TEXTURE_PACK): the pack's replacement of this texture at `packVersion` (0: not
            // looked up at this version, 1: a load queued, 2: made or none), at packScale texels per GS texel. Drawn only in
            // state 2: after new texels the replacement is kept unbound until the lookup finds the same name again (packPath).
            uint8_t packState = 0;
            bool packKnown = false; // the pack has a file for these texels
            uint64_t packRetry = 0; // packState 3 (no room within the limit): the field to ask again
            const std::string *packPath = nullptr; // the pack file packTex (or the queued load) is from (owned by m_pack)
            uint8_t packScale = 0;
            uint64_t packTag = 0;
            std::shared_ptr<Texture> packTex; // shared with m_packGpu (and other slots with the same replacement)
        };

        void flush();
        // fromTarget: CachedTexture::fromTarget of `texture`; perspective: the draw has a triangle whose Q changes.
        // up / upWrap: the texture's upscaled copy (setTexUpscale), drawn instead where the draw can read it.
        void issue(const GSDrawState &state, const Texture *texture, uint32_t texScale, bool fromTarget, bool perspective, Draw &draw,
                   const Texture *up = nullptr, uint16_t upWrap = 0, uint64_t place = 0);
        // Targets for a draw of `state` reaching `rows` rows; false when there is none (error, or nothing to draw).
        bool bind(const GSDrawState &state, uint32_t rows);
        Target *find(uint32_t block, uint32_t bw, uint8_t psm, bool depth) const;
        // find, or a target of the same layout (width, format) that starts whole page rows before `block` and reaches
        // it: the same memory, `offset` rows down in that target.
        Target *findView(uint32_t block, uint32_t bw, uint8_t psm, bool depth, uint32_t &offset) const;
        bool isMain(uint32_t block, uint32_t bw, uint8_t psm, bool depth) const;
        // The most rows a target there can have (begin()'s: their height).
        uint32_t rowLimit(uint32_t block, uint32_t bw, uint8_t psm, bool depth) const;
        // The target, at least `rows` tall, made from GS memory when missing or too short (as tall as `reach`, the rows the
        // draw's scissor allows, when no other target is there); others on its pages copied back and dropped. nullptr
        // when `keep` (the draw's frame buffer) is on its pages. With `offset`, a view inside a target of the same layout
        // (findView) is that target, `*offset` rows down.
        Target *acquire(uint32_t block, uint32_t bw, uint8_t psm, bool depth, uint32_t rows, const Target *keep, uint32_t reach = 0,
                        uint32_t *offset = nullptr);
        // keep (grow-keep): the target's texture is moved there instead of freed (a taller target copies from it).
        void drop(Target *target, const char *why, std::unique_ptr<Texture> *keep = nullptr);
        // grow-keep: `old`'s pixels (a target `width` x `height` on the same layout, gone) on `pages` into `target`.
        bool keepGrown(Target &target, Texture &old, uint32_t width, uint32_t height, const std::bitset<512> &pages);
        void event(const char *what, const Target &target, const char *why);
        // The target's dirty pages among `pages` copied back into GS memory.
        bool sync(Target &target, const std::bitset<512> &pages);
        // GS memory on the GPU (B5). chooseMode: exact and mirror mode, fixed at the first call. store: sync into the
        // GPU's copy only (no read-back). uploadMirror: pages GSMemory has newer into the GPU's copy. fetch: pages the
        // GPU's copy has newer back into GSMemory (outside a frame). mirrorBox: a target's pixels on `pages`.
        void chooseMode();
        bool store(Target &target, const std::bitset<512> &pages);
        bool uploadMirror(const std::bitset<512> &pages);
        bool flushMasked(); // masked writes into the GPU's copy (all pages GSMemory recorded bits on)
        bool flushMasked(const std::bitset<512> &pages); // those of `pages` (all with setMergeTouched off)
        bool fetch(const std::bitset<512> &pages, FetchReason why);
        bool mirrorPass(GsMemoryOp::Kind kind, Target &target, const std::bitset<512> &pages);
        bool gpuDecode(const GSDrawState &state) const;
        static std::bitset<512> spill(const Target &target, const std::bitset<512> &pages);
        // Targets on `pages` copied back into GS memory (a read through it), or that and their copies of `pages` stale (a
        // write through it: refreshed from GS memory before the target is drawn or read again).
        // In mirror mode (setGpuMemory) the targets go into the GPU's copy and GSMemory gets the pages back (fetch) unless
        // `toCpu` is false (the GPU decodes the texture that reads them).
        void syncPages(const std::bitset<512> &pages, FetchReason why = FetchRead, bool toCpu = true);
        bool syncTargets(const std::bitset<512> &pages);
        bool clutMatchesGpu(const GSTex0Reg &tex0, const GSTexClutReg &texclut, const std::bitset<512> &stale); // syncPages without the fetch; false: a store failed
        void writePages(const std::bitset<512> &pages);
        // A target's stale pages from GS memory (page-row runs, at 1x, scaled up by the device).
        bool refresh(Target &target);
        // Part of a target from GS memory at 1x, as the target holds it.
        void readMemory(const Target &target, uint32_t x0, uint32_t y0, uint32_t width, uint32_t height, std::vector<uint32_t> &out) const;
        bool open();
        void close(ScopeEnd why = EndOther);
        void prepareTexture(const GSDrawState &state);
        // The one target whose drawn pages a texture reads, when the GPU can make the texels from it (setGpuTextures).
        struct TexelSource
        {
            Target *target = nullptr;
            Rect area;              // the texels it holds (the texture may start above it or reach below it)
            uint32_t x = 0, y = 0;  // the target pixel of texel (area.x0, area.y0)
            TargetTexels how;
        };
        // Those targets in `out` (at most kTexelSources), their number returned; 0: none, the texels are decoded from GS
        // memory. `several` (n4-b b7, setTexelSources; not for a draw that reads its own targets): every target drawn
        // there that is such a source (up to kTexelSources), the drawn pages of the others there going back into GS
        // memory and being decoded with the texels no source covers; else only when one target drew there.
        // own: the target to take when several is off, more than one has drawn pages there and the texture starts in it (null: none).
        uint32_t texelSources(const GSDrawState &state, const std::bitset<512> &pages, bool several, Target *own, TexelSource *out) const;
        // setFeedbackRuns: the texels the primitive can read (its U/V bounds, the wrap mode) are inside the texture's
        // copied area and were not drawn since the copy (m_feedbackDrawn).
        bool feedbackClean(const GSPrimitiveBatch &batch, bool sprite) const;
        const Texture *texture(const GSDrawState &state);
        // setTexUpscale: a hit on `slot` (asks the worker for its copy, or hands the copy out in m_textureUp); a slot
        // filled (`refill`: again); the worker's results made into textures (kUpFieldUpload bytes a field at most).
        void upscaleHit(const GSDrawState &state, CachedTexture &slot, const std::vector<uint64_t> &key, const std::bitset<512> &pages,
                        uint32_t partCount);
        void upscaleFilled(CachedTexture &slot, bool refill, const std::vector<uint64_t> &key, uint32_t cbp);
        void upscaleTake();
        void upscaleTakeTimed(); // upscaleTake without its timing
        // title-esrgan-1224 (gs_tex_title.h): the title screen's logo and library, known by their content wherever and however often the game loads them. knownBind: a
        // texture just looked up; its copy if there is one (asked for once per content), true: nothing else to ask. The copies go up kKnownRows bytes a field.
        struct KnownCopy
        {
            uint8_t state = 0; // 0 not asked, 1 not one of them, 2 asked, 3 one of them without a copy yet, 4 its copy goes up, 5 drawn
            uint16_t wrap = 0;
            uint64_t used = 0;
            size_t bytes = 0;
            std::unique_ptr<Texture> texture;
            TexUpscaleResult copy; // state 4
            uint32_t level = 0, row = 0;
            bool library = false;
            size_t at = 0; // of copy.mips
        };
        bool knownCandidate(const GSDrawState &st) const; // its format, size and wrap could be one's
        bool knownBind(const GSDrawState &st, CachedTexture &slot, const std::vector<uint64_t> &key, const std::bitset<512> &pages, uint32_t partCount);
        void knownTake(TexUpscaleResult &&r);
        // The soft half-size picture the game lays over the title's library by distance, while the library is drawn with its copies: left out.
        bool titleBlur(const GSDrawState &st) const;
        uint64_t m_libraryField = 0; // the last field with a library copy drawn (0: none)
        void knownUpload();
        void knownEndField();
        std::unordered_map<uint64_t, KnownCopy> m_known;
        std::vector<uint64_t> m_knownGoing; // state 4, in order
        bool m_knownOn = false, m_titleOn = false; // the title's (network) or the world map's corner (drawn), the title's
        size_t m_knownBytes = 0, m_knownPeak = 0;
        uint64_t m_knownAsked = 0, m_knownDraws = 0, m_knownField = ~0ull;
        // esrgan (R1): note a batch's magnification on its texture's place; whether a place's median passes at this scale.
        void noteMag(const GSDrawState &st, const Draw &d, uint64_t place);
        bool upMagPass(uint64_t place, bool statusPicture = false);
        void notePicture(const GSDrawState &st, const Texture *texture); // esrgan: remember a picture-shaped texture
        void markPicture(float x0, float y0, float x1, float y1);         // esrgan: its sprite on the published rect
        Texture *scratchDepth(uint32_t width, uint32_t height);
        // setScopeDefer: flushes the pending primitive, then ends the open scope unless deferral is on and the device op
        // that follows touches neither of its targets (`a`, `b`; null: no target), which then goes in before its draws.
        void closeUnless(ScopeEnd why, const Target *a, const Target *b = nullptr);
        // The texture a refill of `slot` writes: its own, or its spare when the kept draws read it and the refill writes
        // every texel (`whole`); else the scope ends first. nullptr: error.
        Texture *refillTexture(CachedTexture &slot, bool whole);
        // setDecodeAhead: the textures like `key` (just decoded with op's constants, its palette still the last one
        // written) whose pages are newer than their texels, decoded too. False on a device error.
        bool decodeAhead(const std::vector<uint64_t> &key, GsMemoryOp op);
        void emit(const Draw &draw); // to the device, or kept for the scope's end (setScopeDefer)
        void traceDraw(const Draw &draw); // PS2X_NATIVE_DRAW_TRACE: the draw's effect on its target, read back (numbers only)

        Device &m_device;
        ClassClock *m_cls = nativeClassClockR(); // R0d: PS2X_NATIVE_FRAME_TIMING >= 3, the shared class clock, else null
        GSMemory &m_memory;
        uint32_t m_scale;
        std::vector<std::unique_ptr<Target>> m_targets;
        // The tallest each layout's target has been (key: block, bw, psm, depth), kept when the target goes: made again,
        // it starts that tall where the pages are free (s4c: a game that draws a buffer strip by strip every frame
        // made it a page row taller per strip, each step a store, a drop and a new target).
        std::map<uint64_t, uint32_t> m_heights;
        Target *m_color = nullptr, *m_depth = nullptr; // the draws' (m_depth null: no Z, a scratch buffer)
        uint32_t m_yOffset = 0;                        // the draws' rows down in m_color (a view inside it, findView)
        struct BindKey
        {
            uint32_t colorBlock = 0, bw = 0, zBlock = 0;
            uint8_t colorPsm = 0, zPsm = 0;
            bool z = false;
            bool zSkipped = false; // battle-hitch-1222: z, but bound without its Z buffer (setDepthOnShown): good for draws that only test it
        } m_bound;                                     // what bind() bound them for
        bool m_open = false;                           // the device records draws into them
        uint64_t m_lastScopeTarget = 0;                // Stats::sameTargetScopes
        uint32_t m_scopeDraws = 0;                     // Stats::draws when the scope opened
        bool m_scopeDefer = true;
        bool m_decodeAhead = false;
        bool m_skipOutside = false;
        uint64_t m_outside = 0; // sprites left out by it
        uint32_t m_aheadMost = 0; // the largest group so far (the log names each new one)
        bool m_zJoin = true; // setZJoin
        bool m_vertexDirect = false; // setVertexDirect
        size_t m_batchStart = 0;     // setVertexDirect: the pending batch's first vertex in m_pendingVertices
        // maghost-1224: a batch whose texture is still to be measured (noteMag) is gathered in m_vertices, normal memory, and copied like without setVertexDirect: the
        // span may be write-combined memory, where reading it back cost 1 to 5 ms a texture (a new scene stood for 50 to 100 ms). PS2X_NATIVE_MAG_HOST=0: as before.
        bool m_batchHost = false;
        bool batchDirect() const { return m_vertexDirect && m_scopeDefer && !m_batchHost; }
        bool magWanted(uint64_t place); // noteMag would measure a draw of this place
        bool m_addBlend = false; // Device::addBlendSupported
        bool addsOnly(const GSDrawState &st) const;
        bool m_addEarly = false; // setAddEarly
        bool m_softPlants = false; // setSoftPlants
        uint64_t m_softPlantDraws = 0; // exit line
        bool m_softLight = false; // setSoftLight
        uint64_t m_softLightDraws = 0; // exit line
        bool m_addBox = false;   // setAddBox
        std::vector<AddTriangle> m_addTriangles; // of the batch being built; flush() empties it
        AddRuns m_addRuns;
        std::vector<DrawBox> m_pendingBoxes; // setScopeDefer: the runs of the open scope's draws
        uint64_t m_boxDraws = 0, m_boxLooked = 0, m_boxRuns = 0, m_boxSaved = 0, m_boxHulls = 0, m_boxNs = 0, m_boxMaxNs = 0;
        bool addsModulated(const GSDrawState &st) const; // addsOnly, and its texture and vertex values bound what it adds
        void boundsHit(const GSDrawState &st, CachedTexture &slot, const std::bitset<512> &pages, uint32_t partCount);
        std::unique_ptr<Texture> makeBounds(const uint32_t *texels, uint32_t width, uint32_t height, uint32_t scale);
        static constexpr uint32_t kBoundsTexels = 128u * 128u; // a table is made on the GS thread: 0.7 ms at most on the user's PC, one a field
        uint64_t m_boundsField = 0; // the field the last one was made in
        uint64_t m_boundsMade[2] = {}, m_boundsUs = 0, m_boundsMaxUs = 0, m_earlyDraws = 0, m_earlyBounds[2] = {}; // [0] the game's texture, [1] its copy
        bool m_batchKept = false;    // setVertexDirect: emit() kept a draw of the batch being issued
        bool m_bindIdle = false; // Stats::idleBinds: a target bound since the last scope opened
        Texture *m_scopeColor = nullptr, *m_scopeDepth = nullptr; // the open scope's targets
        struct PendingDraw
        {
            Draw draw;
            size_t vertices = 0; // its first vertex in m_pendingVertices
            size_t boxes = 0;    // its first run in m_pendingBoxes
        };
        std::vector<PendingDraw> m_pending; // setScopeDefer: the open scope's draws, recorded when it ends
        // the scope's shadows. The blot is kept as it came; when the scope ends and its character came in the same scope, the character is
        // drawn into the mask first and the blot's place in the scope is taken by the shadow. So the ground is there, the character is not yet: no shadow of
        // a character on itself, and never both. Draws recorded at once (scope defer off): defer is on from a blot to the first draw after the characters.
        struct Shadow
        {
            size_t blot0 = 0, blot1 = 0;    // the blot's draws in m_pending
            struct Caster { size_t draw = 0; uint32_t top = 0, info = 0, vertices = 0; }; // vertices: a run cut for the screen; its whole strip (vuTop, vuInfo) for the mask
            std::vector<Caster> casters;    // the character's
            shadow::Frame frame;
            float dark = 0.0f;              // the blot's own darkness (it fades with the character) times the strength
            uint32_t fog = 0;               // what the blot's black became in the fog, RGB
            Draw draw;                      // the shadow on the ground
            std::array<GpuVertex, 6> rect{};
        };
        enum class ShadowState : uint8_t { None, Blot, Casters };
        ShadowState m_shadowState = ShadowState::None;
        std::vector<Shadow> m_shadows;
        std::array<shadow::Corner, 4> m_blot{};
        uint32_t m_blotBatches = 0, m_blotColor = 0, m_blotFog = 0; // batches in the blot's state; its alpha; its fog
        size_t m_blotPending = 0;
        shadow::DepthLaw m_shadowLaw;
        uint32_t m_casterSeen = 0, m_casterTested = 0, m_casterNear = 0, m_casterColor = 0;
        bool m_casterFlat = true;
        uint32_t m_casterPassed = 0;
        Shadow::Caster m_casterStrip; // level B: the cut run's strip, for shadowKept
        int m_casterKind = -1; // level B: the run's kind; -1: a level A draw
        bool m_shadowHold = false, m_shadowReleaseDue = false; // scope defer is on for a blot and its characters only; the first other draw came
        float m_shadowWant = 0.0f;
        std::unique_ptr<Texture> m_shadowMask, m_shadowTexture;
        uint64_t m_shadowDrawn = 0, m_shadowCut = 0, m_shadowNoCaster = 0, m_shadowFar = 0, m_shadowPasses = 0, m_shadowLogField = 0;
        bool shadowBlotState(const GSDrawState &st) const;
        size_t m_shadowCell = 0;                // the atlas cell the next shadow takes
        bool m_shadowLive = false;              // in a hold: the device's scope is still open, as it was before the hold
        void shadowRelease();                   // the hold's draws go to the device, masks first; draws are recorded at once again
        void shadowLiveEnd();                   // something other than a draw is coming: the device's scope ends, the kept draws get one of their own
        std::chrono::steady_clock::time_point m_holdFrom{};
        double m_holdMs = 0.0, m_holdMost = 0.0; // time draws were held back
        uint64_t m_holds = 0;
        void shadowNext(const GSDrawState &st); // a new state is coming, the draws of the last one are out
        void shadowArm(const GSDrawState &st);  // its targets are bound: a blot starts the hold
        void shadowBlotDone();
        void shadowBlotRun(const toa_lbgpu::Run &run, const GSDrawState &st);
        void shadowRunNear(const toa_lbgpu::Run &run, uint32_t kind, const GSDrawState &st);
        void shadowKept();                      // emit() kept a draw
        void shadowPass();                      // the scope ends: masks, and the blots' draws replaced
        struct Seen { uint64_t field = 0; int32_t x = 0, y = 0; double depth = 0.0; uint64_t vertices = 0; uint32_t refused = 0; };
        std::array<Seen, 64> m_shadowSeen{};
        size_t m_shadowSeenAt = 0;
        uint64_t m_shadowHalf = 0;
        std::unique_ptr<Texture> m_shadowDepth;
        std::array<uint32_t, 7> m_shadowWhy{}; // tests: blots seen, taken, and why not
        uint32_t m_trimOwed = 0;
        uint64_t m_shadowLate = 0;
        void shadowLog();
        void shadowGuard();                     // once a picture: F7's step, and off by itself when the card has no room
        std::chrono::steady_clock::time_point m_shadowGuardAt{}, m_shadowOffAt{};
        uint64_t m_shadowGuardAll = 0, m_shadowGuardShows = 0, m_shadowGuardTimed = 0;
        int m_shadowBusy = 0, m_shadowOffs = 0;
        // The scope's vertices. Without setVertexSpan a std::vector, as before. With it, a device span opened at the
        // first vertex and ended by clear() once the scope's draws are recorded; a span that runs full is copied to
        // host memory (the rest of the scope goes there) and the next one asks the device for more room. Only written
        // (device memory may be write-combined); the device draws the vertices inside its span where they are.
        class VertexSink
        {
        public:
            ~VertexSink() { end(0); }
            void enable(Device *device, Stats *stats)
            {
                clear();
                m_device = device;
                m_stats = stats;
            }
            size_t size() const { return m_span ? m_size : m_host.size(); }
            bool empty() const { return size() == 0; }
            GpuVertex *data() { return m_span ? m_span : m_host.data(); }
            void push_back(const GpuVertex &v)
            {
                if (room(1))
                    m_span[m_size++] = v;
                else
                    m_host.push_back(v);
            }
            // Room for n more vertices, to be written whole and in their order (the span may be write-combined memory).
            GpuVertex *append(size_t n)
            {
                if (room(n))
                {
                    GpuVertex *at = m_span + m_size;
                    m_size += n;
                    return at;
                }
                const size_t old = m_host.size();
                m_host.resize(old + n);
                return m_host.data() + old;
            }
            void insert_end(const GpuVertex *first, const GpuVertex *last)
            {
                const size_t n = static_cast<size_t>(last - first);
                if (room(n))
                {
                    std::memcpy(m_span + m_size, first, n * sizeof(GpuVertex));
                    m_size += n;
                }
                else
                    m_host.insert(m_host.end(), first, last);
            }
            void shrink(size_t n) // to n vertices (n <= size())
            {
                if (m_span)
                    m_size = std::min(m_size, n);
                else
                    m_host.resize(std::min(m_host.size(), n));
            }
            // After the scope's draws: the span ends with its vertices (the device keeps them until the GPU drew them).
            void clear()
            {
                end(m_size);
                m_host.clear();
                m_tried = false;
            }

        private:
            // True: n more vertices go to the span (opened at the scope's first vertex). False: to m_host.
            bool room(size_t n)
            {
                if (m_span)
                {
                    if (m_cap - m_size >= n)
                        return true;
                    spill();
                    return false;
                }
                return m_device && !m_tried && m_host.empty() && attach(n);
            }
            bool attach(size_t n);
            void spill();
            void end(size_t count);

            Device *m_device = nullptr; // setVertexSpan
            Stats *m_stats = nullptr;
            VertexList m_host;
            GpuVertex *m_span = nullptr;
            size_t m_size = 0, m_cap = 0;
            uint32_t m_ask = 16384u; // vertices asked for at least (grows after a spill where the device's buffers do not)
            bool m_tried = false;    // a span was asked for in this scope already
        };
        VertexSink m_pendingVertices;
        std::unordered_set<const Texture *> m_pendingTextures; // the textures they read
        const GpuVertex *m_emitSource = nullptr;              // issue()'s vertices kept last (both alpha test passes)
        uint32_t m_emitCount = 0;
        size_t m_emitOffset = 0;
        uint32_t m_width = 0, m_height = 0;            // m_color's, GS pixels
        float m_depthScale = 1.0f / 65536.0f;
        float m_zMax = 65535.0f;
        std::map<std::pair<uint32_t, uint32_t>, std::unique_ptr<Texture>> m_scratch; // depth for draws without Z
        // begin()'s targets (render_proto).
        GSFrameReg m_mainFrame{};
        GSZbufReg m_mainZbuf{};
        uint32_t m_mainWidth = 0, m_mainHeight = 0;
        bool m_haveMain = false;
        std::map<std::vector<uint64_t>, CachedTexture> m_textures;
        // gscost-1219 lever 2 (PS2X_NATIVE_TEX_MEMO, default on, =0 off; =2 also runs the plain path and stops on a difference):
        // texture()'s page set per (psm, tbp0, tbw, w, h) memoised with its page list (GSMemory::pagesOf is a pure function
        // of them), the write count taken over that list only, and the key built in a kept vector (no allocation).
        struct PagesMemo
        {
            uint64_t tag = 0;
            bool valid = false;
            uint8_t count = 0; // pages in list; 0xFF: more than kMemoPages (version() over the bit set)
            static constexpr uint32_t kMemoPages = 32;
            uint16_t list[kMemoPages] = {};
            std::bitset<512> pages;
        };
        std::array<PagesMemo, 64> m_pagesMemo{};
        std::vector<uint64_t> m_keyKept;
        uint32_t m_textureDepth = 0;
        const PagesMemo &pagesMemo(uint8_t psm, uint32_t tbp0, uint32_t tbw, uint32_t w, uint32_t h);
        size_t m_textureBytes = 0;
        GSDrawState m_state{};
        bool m_haveState = false;
        const Texture *m_texture = nullptr; // the current draw's, decoded when its first batch arrived
        uint64_t m_clutVersion = 0;
        bool m_blendFloor = true;
        bool m_wantExact = true, m_exact = false, m_modeChosen = false, m_swRounding = false;
        bool m_feedback = false;     // the current draw's texture is one of its targets: one batch a draw
        bool m_feedbackColor = false; // m_feedback through the colour target alone, its texels copied from it on the GPU
        bool m_feedbackRuns = true;
        uint64_t m_writeEpoch = 0, m_feedbackEpoch = 0; // writePages calls, and their count when the texture was made
        // The target pixels drawn since the texture was made (inclusive, a pixel of margin; empty when x0 > x1).
        int32_t m_feedbackDrawn[4] = {INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN};
        bool m_gpuTextures = true;
        std::unique_ptr<Texture> m_samples; // sync at an upscale: a target's centre samples, read back at 1x
        TexelSource m_source;        // prepareTexture's for texture()
        std::array<TexelSource, kTexelSources - 1> m_moreSources{}; // the others texture() makes its texels from (b7)
        uint32_t m_moreCount = 0;
        bool m_texelSources = true;
        bool m_feedbackSource = true;
        // scale-native (PS2X_NATIVE_RT_SCALE=1, off by default; read by the constructor, upscaled targets only): a texture
        // the targets cover whole (no band from GS memory), not indexed and not REGION_REPEAT, is made at m_scale texels
        // per GS texel from the targets' own pixels instead of their centre samples; gs_draw.hlsl samples it through
        // DrawConstants::texScale. Past kScaledBudget bytes of such textures a new one is made at 1x. Exit line: counts.
        bool m_rtScale = false;
        uint64_t m_scaledMade = 0, m_scaledFallback = 0, m_scaledDraws = 0;
        size_t m_scaledPeak = 0;
        // bloom-native (PS2X_NATIVE_BLOOM_1X=1, off by default; read by the constructor, needs m_rtScale; an even scale also needs
        // Device::texelsMeanSupported, m_bloomMean: the mean of the 2x2 centre samples of each block, bloom-even): a
        // pass of the game's bloom chain reads the centre samples of its target (a 1x texture) instead of its scaled texels. The GS
        // filters a target one GS texel at a time; between the scaled texels the footprint is 1 / m_scale of that, so every
        // stage of the chain blurred too little and the halo came out 1 / m_scale as wide. bloomPass() and bloomShape()
        // (gs_renderer.cpp) say which draws. m_bloomKey: the kept state is a bloom pass; m_bloomShape: bloomShape() of the
        // current draw's first primitive, 0 when it is not one. Exit line: the draws that read the 1x texture.
        bool m_bloom1x = false, m_bloomKey = false, m_bloomMean = false;
        uint32_t m_bloomShape = 0;
        uint64_t m_bloomDraws = 0;
        // grow-keep (PS2X_NATIVE_GROW_KEEP=1, off by default; read by the constructor, needs m_rtScale and
        // Device::targetCopySupported, used in mirror mode; seam-1126): a target that has to grow is made again (acquire)
        // from GS memory at 1x, so the pages it had drawn at the scale came back as m_scale x m_scale blocks, a seam at its old
        // height in every texture made from it. With the knob the old target's own pixels are copied into the new one after
        // that load, on its pages nothing wrote in GS memory since (not stale: transfers and CPU writes there come from GS
        // memory); its store into GS memory stays. Exit line: counts.
        bool m_growKeep = false;
        uint64_t m_growTargets = 0, m_growPages = 0, m_growStalePages = 0;
        // grow-keep, the batch drawn again (submit): at an upscale the block of a target row y starts above y (its first
        // S / 2 rows sample inside row y - 1), so a primitive ending in the old target's last row also draws on the top of the
        // next row's block, outside the old target; when a primitive outgrows the bound target in the same state, the pending
        // batch of that state (drawn into the old target) goes again into the grown one over that next row only.
        // m_grewBlock / m_grewHeight: the last kept grow (keepGrown); m_spillRow0 / 1: issue()'s scissor rows meanwhile.
        uint32_t m_grewBlock = UINT32_MAX, m_grewHeight = 0, m_spillRow0 = 0, m_spillRow1 = 0;
        uint64_t m_growRedraws = 0;
        // sprite cover (PS2X_NATIVE_SPRITE_COVER=1, off by default; read by the constructor, a scale above 1; top-edge-1126):
        // GPU pixel i samples GS (i + 0.5) / S - 0.5, so at an upscale a sprite from a whole GS coordinate e leaves the first
        // subpixel row (column) of pixel e's block, which samples e - (S - 1) / 2S, and draws the first one of the block past
        // its end; a sprite from e - 1/16 (a filter's half-texel strip) leaves it too, a dark line on the top and left of a
        // picture made of them. With the knob each edge goes to ceil(e) - 0.5 (the edge of the 1x pixels the GS covers), S and T
        // (U and V with FST) extended along the same line: every subpixel is drawn iff the GS draws its 1x pixel. Exit line.
        // A triangle with its legs on the axes (vertices on two x and two y values: half of a quad, as full-screen passes draw
        // them) and Z, fog, Q (with Gouraud the colour) the same at its vertices goes the same way: each vertex to ceil(e) - 0.5,
        // S and T along its plane; a quad's halves share their corners, which move the same. Other triangles stay as they are.
        // rev3: a sprite's edge band (its subpixels between a moved edge and the GS's outermost sample on that axis, the 1x
        // pixel centre ceil(e) at the low edge, ceil(e) - 1 at the high one) keeps S, T (U, V) at that centre's value: the GS
        // reads no texel past it for that pixel, so the band reads none either (extended along the line, a bilinear REPEAT
        // read the texture's far side there: a 1-subpixel line). Such a sprite goes out as up to 3 x 3 quads (S follows x
        // only, T y only); a Gouraud sprite with two colours stays one quad. A covered triangle is cut at those centres into up to
        // 3 x 3 cells (convex polygons, fanned), S and T on its plane at the position clamped into the centres' range.
        bool m_spriteCover = false;
        bool m_wideView = false;  // the game's 2D is drawn narrower than the picture (src/widescreen.h)
        bool m_coverThin = false; // the wide view is on: a stroke that covers no GS pixel centre keeps its own edges
        bool m_ownLetters = false; // the wide view is wider than 16:9: letters keep their own edges
        uint64_t m_coverSprites = 0, m_coverEmpty = 0, m_coverLeft = 0, m_coverTriangles = 0, m_coverBands = 0;
        bool m_coverSparks = false; // PS2X_NATIVE_COVER_SPARKS=1 (tests): small added sprites (spray, sparks) in one piece
        uint64_t m_coverSparkSprites = 0;
        uint64_t m_coverPlain = 0, m_coverSame = 0, m_coverPieces = 0; // rev4: one piece (no texture / the same texels), pieces of the edge bands
        uint32_t m_textureScale = 1;     // CachedTexture::scale of the texture texture() last returned (1 with the knob off)
        uint32_t m_textureKeptScale = 1; // m_textureScale of m_texture (the kept batch's texture)
        // PS2X_NATIVE_ANISOTROPY (setAnisotropy): the limit (0 off), CachedTexture::fromTarget of the texture texture() last
        // returned and of m_texture, whether the pending batch has a triangle whose Q changes (3D: 2D triangles have one
        // Q), and the exit line's counts: draws filtered, left out as 2D, left out for a texture made from a target.
        uint32_t m_anisotropy = 0;
        // setTexUpscale. m_upBytes: GPU memory of the upscaled copies (kUpBudget at most); m_upField*: this field's uploads
        // and page copies; m_upRetired: copies dropped while kept draws may read them (freed at trim()).
        std::unique_ptr<TexUpscaler> m_upscaler;
        bool m_upSync = false;
        uint64_t m_upNextTag = 0;
        size_t m_upBytes = 0, m_upPeak = 0, m_upFieldBytes = 0, m_upFieldPages = 0;
        std::vector<TexUpscaleResult> m_upWaiting;
        // Per place in GS memory (TBP0, TBW, PSM, size; any palette): how often its texels or palette changed. A slot is
        // filled for new texels (a new version) and made for a new palette (another key). A change: new texels, or a new
        // palette from the same CBP and CSA (CLUT written again: palette cycling); kUpAnimatedRefills of them within
        // kUpAnimatedFields fields mark the place animated. Palettes from other places (a font in several colours) count
        // apart: kUpPaletteKinds new ones within kUpAnimatedFields fields (switching between many stored palettes).
        struct UpMotion
        {
            uint64_t since = 0, seen = 0, palette = 0, version = 0;
            uint32_t cbp = 0, csa = 0, changes = 0, kinds = 0;
            bool animated = false;
            // esrgan (R1): the draws' magnification (screen px per texel, linear) since the texels last changed, weighted by
            // screen area, in 1/8 octaves from 2^-4 to 2^4 (kUpMagBins); levelB: drawn by the VU1 GPU path (no CPU vertices).
            std::array<float, 64> mag{};
            float magWeight = 0.0f;
            bool levelB = false;
            // R1's measurement ends once its decision for these texels is taken (upMagPass, the ask) or after kUpMagDraws
            // draws: the vertices are read back from the draw's span, device memory that may be write-combined (uncached
            // reads on a discrete GPU), so every draw measured costs the GS thread (esrall-af-1202 Scale 1 fix).
            uint32_t magDraws = 0;
            bool magDone = false;
            // esrgan's lazy ask (esrall-af-1202): a draw of this place would have taken its copy since the texels last changed.
            bool wanted = false;
        };
        std::unordered_map<uint64_t, UpMotion> m_upMotion;
        // upnotes-1224: what every draw asks m_upMotion about its place, kept beside it: not to be measured (noteMag), wanted already (the lazy ask). A bit here holds
        // until the place is filled again, or m_upMotion loses entries. PS2X_NATIVE_UP_NOTES=0: looked up each time (A/B).
        struct UpNote
        {
            uint64_t place = 0;
            bool done = false, wanted = false;
        };
        std::array<UpNote, 256> m_upNotes{};
        UpNote &upNote(uint64_t place)
        {
            UpNote &n = m_upNotes[(place * 0x9E3779B97F4A7C15ull) >> 56u];
            if (n.place != place)
                n = {place, false, false};
            return n;
        }
        // Changes seen: new texels, a new palette from the same CBP / CSA (CLUT written again), one from another place;
        // places marked animated by the first two, by the third.
        uint64_t m_upTexelChanges = 0, m_upClutRewrites = 0, m_upOtherPalettes = 0, m_upAnimatedKinds = 0;
        std::vector<std::shared_ptr<Texture>> m_upRetired;
        // sharpentry-1226 (gs_tex_share.h, PS2X_NATIVE_TEX_ENTRY; 0: as before). m_entryBlack: fields with draws left in which the picture
        // counts as black (a flat black quad over all of it, alpha 96 or more, was drawn); m_entryLater: textures filled while it was.
        const uint32_t m_entry = texEntry();
        TexShare<Texture> m_share;
        uint32_t m_entryBlack = 0;
        bool m_entryDrawn = false, m_entryBurst = false;
        struct EntryAsk
        {
            std::vector<uint64_t> key;
            GSDrawState st;
            std::array<uint16_t, 512> clut;
            std::array<uint32_t, 2> clutCbp;
        };
        std::vector<EntryAsk> m_entryLater;
        uint64_t m_shareBound = 0, m_shareSame = 0, m_entryAsked = 0, m_entryUs = 0, m_entryMaxUs = 0, m_entryKeyUs = 0, m_entryKeys = 0, m_entryBlackFields = 0;
        size_t m_shareIdlePeak = 0;
        void upDrop(CachedTexture &slot); // its copy goes (m_upBytes, m_upRetired)
        void entryFilled(const GSDrawState &st, CachedTexture &slot, const std::vector<uint64_t> &key);
        bool entryBind(const GSDrawState &st, CachedTexture &slot);
        void entryEndField();
        const Texture *m_textureUp = nullptr, *m_textureKeptUp = nullptr; // texture()'s copy of the texture it returned
        uint16_t m_textureUpWrap = 0, m_textureKeptUpWrap = 0;
        uint64_t m_fontPiece = 0, m_fontKeptPiece = 0; // HdFont::piece() of this primitive and of the kept draw's
        uint64_t m_texturePlace = 0, m_textureKeptPlace = 0; // esrgan: the bound texture's place in m_upMotion (0: none)
        uint64_t m_upAsked = 0, m_upFull = 0, m_upMade = 0, m_upStale = 0, m_upFailed = 0, m_upBudgetOut = 0, m_upAnimated = 0;
        uint64_t m_upSkipped[3] = {}; // not asked: made from a target, size, drawn by the GS
        // Draws of a texture with a copy: drawn with it, and with the 1x texture as anisotropic filtering, REGION modes or the
        // other wrap than the copy's padding needed (the draws and the GS pixels of their boxes).
        uint64_t m_upDraws = 0, m_upPx = 0, m_upAfDraws = 0, m_upAfPx = 0, m_upRegionDraws = 0, m_upRegionPx = 0, m_upWrapDraws = 0, m_upWrapPx = 0;
        uint64_t m_upHdTextDraws = 0, m_upHdTextPx = 0; // the copy left for HD text
        uint64_t m_upAiDraws = 0, m_upAiPx = 0, m_upPicXbrzDraws = 0, m_upPicXbrzPx = 0; // esrgan: the item picture drawn with its network / xbrz2 copy
        // esrgan's class: draws with a network copy; loads of the same bytes again (R5); asks the magnification rule (R1) let
        // through, kept on xbrz2, let through unmeasured (VU1 GPU draws only); network copies that replaced an xbrz2 one.
        uint64_t m_upClassAiDraws = 0, m_upClassAiPx = 0, m_upSameUploads = 0, m_upR1Pass = 0, m_upR1Fail = 0, m_upR1LevelB = 0, m_upUpgrades = 0;
        uint64_t m_upMagDraws = 0, m_upMagSkipped = 0; // esrgan R1: draws measured, draws not (decided, enough, animated)
        // esrgan's lazy ask (PS2X_NATIVE_TEX_LAZY, default on): places a draw wanted a copy of, asks held back until then.
        bool m_upLazy = true;
        uint64_t m_upLazyWanted = 0, m_upLazyHeld = 0;
        // PS2X_NATIVE_AF_COPY (anisotropic filtering above 1x): 3D draws filter the upscaled copy through its mip levels
        // instead of keeping the 1x texture. 0: off (the 1x texture, as before), 1: two levels blended, 2: the
        // nearest level. m_afCopyOn: on, with AF above 1x, a copy mode and a device with mip levels (the worker makes them).
        // 3 (=sampler, the default for upscaled copies): the card's own sampler; 1 (=1): by hand in the shader, as before.
        uint32_t m_afCopy = 1;
        uint64_t m_upSampDraws = 0, m_upSampPx = 0, m_upSampAlphaDraws = 0, m_upSampAlphaPx = 0; // drawn through it; of those: the alpha from the pixel's centre
        bool m_afCopyOn = false, m_afCopyLogged = false;
        uint64_t m_upAfCopyDraws = 0, m_upAfCopyPx = 0, m_upLevelsMade = 0;
        // esrall-af-1202 round 3: GS-thread time of upscaleTake (all of it) and of each copy's texture create + upload
        uint64_t m_upTakeUs = 0, m_upTakeMaxUs = 0, m_upTakeN = 0, m_upCreateUs = 0, m_upCreateMaxUs = 0, m_upCreateSlow = 0, m_upSlowLogged = 0;
        // ... and whether copies are fetched and thrown away: results seen per take, why a result is not used (gone, tag, version,
        // state, no texels, past the budget, create failed; deferred to the next field by the upload cap), asks of the same
        // texture again within 2 fields, LRU evictions (of copies used this or the last field) and copies made again after one.
        uint64_t m_upResults = 0, m_upRejGone = 0, m_upRejTag = 0, m_upRejVersion = 0, m_upRejState = 0, m_upDeferred = 0, m_upCreateFailed = 0;
        uint64_t m_upReask2 = 0, m_upEvicted = 0, m_upEvictedHot = 0, m_upEvictRetaken = 0, m_upFirstField = UINT64_MAX;
        std::unordered_map<uint64_t, uint64_t> m_upAskField;  // key hash -> field of its last ask (cleared past 8192)
        std::unordered_set<uint64_t> m_upEvictedKeys;          // key hashes of evicted copies (cleared past 8192)
        static uint64_t upKeyHash(const std::vector<uint64_t> &key)
        {
            uint64_t h = 0xcbf29ce484222325ull;
            for (const uint64_t w : key)
                h = (h ^ w) * 0x100000001b3ull;
            return h;
        }
        void syncCopyLevels();
        bool m_textureFromTarget = false, m_textureKeptFromTarget = false, m_perspective = false;
        uint64_t m_anisoDraws = 0, m_anisoFlat = 0, m_anisoTarget = 0;
        bool m_hdText = false, m_cubic = false;
        // setHdIcons: the icon textures' upload hashes per set (made from the table, the key caps with the labels they
        // were made for), what was made and drawn.
        struct HdIconHash
        {
            uint64_t hash;
            uint8_t button, set;
        };
        void hdIconCheck(const GSDrawState &st, CachedTexture &slot, const std::bitset<512> &pages, uint32_t partCount);
        bool m_hdIcons = false;
        // The camp menu's party photos and their tape lie at a slant, each half of a picture on a triangle. Its corners as x, s, y, t and the part of the alpha each keeps, with
        // the picture's two edges on this half faded over a target pixel: 15, or 0 for anything else.
        int slantedPicture(const GSPrimitiveBatch &batch, float ox, float oy, float (&corner)[15][4], bool (&clear)[15]) const;
        // Once per primitive of a texture of the font's shape: the letter and the size of its picture (HdFont::wanted).
        uint32_t fontWanted(const GSPrimitiveBatch &batch);
        // An HP, TP or Over Limit bar's outline and strokes (HdFont::bar): the corners they get, x, s, y, t. False: not one, or strokes without an outline.
        bool tagString(const GSPrimitiveBatch &batch, float ox, float oy, float (&corner)[6][4]) const;
        bool barPicture(const GSPrimitiveBatch &batch, float ox, float oy, float (&corner)[3][4]);
        struct BarPiece
        {
            float x0, y0, x1, y1, rows, line; // target pixels; the texture's rows it shows; how wide its end line is
            uint64_t field;
        };
        std::array<BarPiece, 128> m_barPieces{}; // the last ones of the outlines
        uint32_t m_barNext = 0;
        uint64_t m_battleField = 0; // the last one that showed the battle display
        void hdFontCheck(const GSDrawState &st, CachedTexture &slot, const std::bitset<512> &pages, uint32_t partCount);
        std::unique_ptr<HdFont> m_hdFont;
        uint32_t m_fontWant = 0;                // for texture(): fontWanted of the primitive that starts the draw
        std::shared_ptr<HdFont::Face> m_font;   // texture()'s, of the kept draw; null: no letters of ours
        uint32_t m_fontScale = 0;               // the kept draw's: one picture's scale, or 0 (the game's own texels)
        uint64_t m_fontStale = 0, m_fontDraws = 0, m_fontLater = 0, m_fontOld = 0;
        uint64_t m_fontKinds[10] = {}; // the draws by what they show: the sheets, "New", the status icons
        uint32_t m_fontKind = 0;      // the kept draw's
        // Edge smoothing keeps off text, HUD and menus: per frame buffer, the cells (32 x 28 to the picture) its 2D draws touch.
        struct UiCells
        {
            std::array<uint32_t, 28> rows{};
            bool shown = false; // on the screen since: the next draw starts a new picture
        };
        std::vector<UiCells> m_uiCells; // by FBP; empty: not kept
        float m_uiQ = 0.0f;             // the Q of the last 2D draw at the nearest depth: 1 / the near plane
        // The bounds of the batch's triangles that may be 2D (one Q), taken from the values as they are built: the vertices themselves may already be in
        // the device's span, write-combined memory that must not be read (maghost-1224). flush() empties it with the batch.
        struct UiTri
        {
            float x0, y0, x1, y1, z, q; // z: the furthest of the three
        };
        std::vector<UiTri> m_uiTris;
        UiTri m_uiPart{};           // the triangle being built
        uint32_t m_uiPartCount = 0; // its vertices so far
        void uiVertex(const GpuVertex &v)
        {
            UiTri &p = m_uiPart;
            if (m_uiPartCount == 0u)
                p = {v.x, v.y, v.x, v.y, v.z, v.q};
            else if (!(std::fabs(v.q - p.q) <= p.q * 1e-5f))
                m_uiPartCount |= 4u; // not flat
            else
                p = {std::min(p.x0, v.x), std::min(p.y0, v.y), std::max(p.x1, v.x), std::max(p.y1, v.y), std::min(p.z, v.z), p.q};
            if (((++m_uiPartCount) & 3u) != 3u)
                return;
            if (m_uiPartCount == 3u)
                m_uiTris.push_back(p);
            m_uiPartCount = 0u;
        }
        void noteUi(const GSDrawState &st, bool vertices, bool fromTarget, bool perspective);
        bool m_packAlpha = true;  // setTexturePack: files with 0..255 alpha are scaled (PS2X_NATIVE_TEXTURE_PACK_ALPHA)
        bool m_packAfMips = true; // pack draws under AF read one level, no taps (PS2X_NATIVE_TEXTURE_PACK_AF=taps: AF taps)
        // texpack-native-1208: PCSX2-format replacement packs (PS2X_NATIVE_TEXTURE_PACK=<folder>, unset or 0 = off; main.cpp sets it
        // from toa.ini Display.TexturePack when the PCSX2 GS's pack folder holds replacements/). The key is
        // PCSX2's name (gs_tex_pack_key.h), the load runs on its own worker (gs_tex_pack.h); a replacement is drawn through the
        // HD icon path (scaled sampler at packScale). Budget m_packBudget of GPU memory, LRU by CachedTexture::used.
        void packCheck(const GSDrawState &st, CachedTexture &slot, const std::bitset<512> &pages, uint32_t partCount);
        void packTake();
        bool packStaleReady(const GSTex0Reg &t, uint64_t clamp, const std::bitset<512> &pages);
        void packDrop(CachedTexture &slot);
        void packRelease(CachedTexture &slot);
        std::unique_ptr<texpack::Index> m_pack;
        std::unique_ptr<texpack::Worker> m_packWorker;
        std::vector<uint8_t> m_packTemp;
        uint64_t m_packNextTag = 0;
        size_t m_packBytesNow = 0, m_packBudget = 0, m_packFieldBytes = 0; // m_packBytesNow: m_packGpu's textures
        // The GPU copies of the replacements by (pack file, game texture size), shared by every slot that finds that name: a
        // slot made again (battle textures come and go) binds the copy at once, with no worker job and no upload. LRU within
        // m_packBudget; an entry out takes its slots' binds with it.
        struct PackGpu
        {
            std::shared_ptr<Texture> tex;
            uint8_t scale = 1;
            size_t bytes = 0;
            uint64_t used = 0;
        };
        std::map<std::tuple<const std::string *, uint32_t, uint32_t>, PackGpu> m_packGpu;
        std::vector<std::shared_ptr<Texture>> m_packRetired; // released this field: kept draws may still read them
        // At the limit with every replacement on screen: the files refused, until the field they may ask again.
        std::unordered_map<const std::string *, uint64_t> m_packNoRoom;
        bool m_packTrade = false;
        // Draws with the game's own texture though the pack has it: still loading / no room / anything else.
        uint64_t m_packRefused = 0, m_packOwnLoading = 0, m_packOwnNoRoom = 0, m_packOwnOther = 0;
        uint64_t m_packShared = 0;                           // lookups bound from m_packGpu
        uint64_t m_packHashed = 0, m_packHashMicros = 0, m_packMisses = 0, m_packHits = 0, m_packMade = 0, m_packFailed = 0, m_packEvicted = 0,
                 m_packStale = 0, m_packFiltered = 0, m_packIneligible = 0, m_packDraws = 0, m_packAfDraws = 0, m_packRegionSkipped = 0, m_packQueueFull = 0,
                 m_packFieldCapped = 0;
        // Stale class: the CPU copy of a texture's pages is older than the GPU's (a draw wrote them last). Hashed from the CPU copy
        // when the CPU wrote every hashed bit since (GSMemory::validWords); else the texture keeps its own texels until they
        // change (no read-back: a GPU wait). m_packStaleDropped: such lookups of a slot that had a replacement drawn before.
        uint32_t m_packLogged = 0;
        uint64_t m_packKept = 0, m_packStaleWritten = 0, m_packStaleDropped = 0;
        size_t m_packBytesPeak = 0, m_packMaxFieldBytes = 0;
        uint64_t m_packUploadBytes = 0, m_packTakeMicros = 0, m_packFieldHashUs = 0, m_packFieldTakeUs = 0,
                 m_packMaxHashUs = 0, m_packMaxTakeUs = 0;
        bool m_vramLog = false, m_packNoBind = false, m_packCappedNow = false; // m_packCappedNow: the field's upload cap is reached
        uint64_t m_vramPeakMB = 0;
        std::vector<texpack::Result> m_packWaiting;              // results over the field's upload cap: next field
        void packLine(bool final);
        std::vector<HdIconHash> m_hdIconHashes;
        struct HdSheet // a 128 x 64 icon sheet painted in one palette
        {
            uint64_t hash = 0;
            uint32_t scale = 0;
            std::array<uint32_t, 16> palette{};
            std::vector<uint32_t> texels;
        };
        std::vector<HdSheet> m_hdSheets; // at most 8
        const void *m_hdIconTable = nullptr;
        std::array<uint32_t, 12> m_hdIconLabels{};
        uint64_t m_hdIconChecked = 0, m_hdIconStale = 0, m_hdIconFailed = 0, m_hdIconDraws = 0, m_hdIconPx = 0, m_hdIconRepeat = 0;
        std::array<uint64_t, 3> m_hdIconMade{};
        uint64_t m_hdTextDraws = 0, m_hdTextNearest = 0, m_hdTextOther = 0, m_cubicDraws = 0, m_filtersLeftOut = 0; // exit line
        uint64_t m_nextTargetId = 1;
        std::bitset<512> m_transferPages; // the destination of the transfer under way
        uint64_t m_field = 0;
        // esrgan item picture (gs_item_picture.h): the last bound 32x32 PSMT4 clamped texture and its key, the key whose draw
        // matched the published picture rect and the guest tick of that draw, the guest tick of the current field.
        const Texture *m_picTex = nullptr;
        std::vector<uint64_t> m_lastKey, m_picKey, m_markKey;
        uint64_t m_markTick = 0, m_guestTick = 0;
        // esrgan picture marking chain (exit line): candidates bound, picture draws, no active update for the field, rect
        // misses, marks, candidates past the wait (xbrz2), marked at an animated place, ai jobs
        uint64_t m_picCand = 0, m_picDraws = 0, m_picNoUpdate = 0, m_picRectMiss = 0, m_picMarks = 0, m_picWaitOut = 0, m_picAnimated = 0, m_picJobs = 0;
        std::vector<uint8_t> m_frameBytes; // readFrame's read-back, kept (about 10 MB at 3x)
        uint32_t m_debugLines = 0;
        const char *m_syncReason = ""; // why the next copy back happens (debug lines)
        const char *m_frameMiss = "";  // frameMiss()
        std::bitset<512> m_gpuPages;   // gpuPages()
        bool m_wantMirror = true, m_mirror = false;
        bool m_maskedWrite = false, m_mergeTouched = true;
        bool m_clutFromCpu = true, m_clutVerify = false;
        std::vector<uint8_t> m_clutVerifyCopy; // PS2X_NATIVE_CLUT_CPU=verify: the GPU's copy of the pages of a CLUT load
        bool m_heightHints = true;
        void submitLine(const GSPrimitiveBatch &batch);
        bool ownPixel(const GSPrimitiveBatch &batch) const;
        bool m_wantDepthMask = true;
        bool m_maskBusy = false;    // the held calls or the one sprite on their way through submit()
        bool m_maskWhole = false;   // submit() draws the one sprite: its texture is depthMaskTexture()'s
        bool m_maskLogged = false;
        uint16_t m_maskEndsLogged = 0u;
        uint64_t m_maskUsed = 0u, m_maskFell = 0u, m_maskUsedSaid = 0u, m_maskFellSaid = 0u;
        DepthMaskList m_mask;
        CachedTexture m_maskSlot; // the mask, 512 x 448
        bool holdMask(const GSPrimitiveBatch &batch);
        void drawMask();
        void releaseMask(MaskEnd why);
        const Texture *depthMaskTexture(const GSDrawState &st);
        bool m_wantOwnPixel = true, m_own = false; // m_own: the kept state's primitives read their own pixel
        bool m_ownIssue = false, m_ownLogged = false;
        std::vector<std::array<GSVertex, 3>> m_ownPrims; // the pending ones, at most 5
        std::array<GpuVertex, 6> m_ownRect{};            // the rectangle drawn for them (flush)
        // setFastClear: the pending batch as strips from the left edge on, each over the whole height. next: where the next one has to start.
        struct Fill
        {
            bool on = false;
            float next = 0.0f;
            uint32_t color = 0, z = 0;
        };
        bool fillState(const GSDrawState &st) const;
        void fillStrip(const GSPrimitiveBatch &batch);
        void fillClear();
        Fill m_fill;
        bool m_wantFastClear = true, m_fillLogged = false;
        bool m_lines = false, m_lineQuad = false, m_lineLog = false; // m_lineQuad: submit() gets a piece of a line (no sprite cover)
        std::vector<std::array<uint64_t, 5>> m_lineKinds;            // m_lineLog: the kinds logged
        uint64_t m_linesDrawn = 0, m_pointsDrawn = 0;
        bool m_depthOnShown = true;
        uint64_t m_depthOnShownBinds = 0;
        // The GSMemory page version the GPU's copy of each page holds (UINT64_MAX: unknown), and the pages whose GPU copy
        // is newer than GSMemory's (a target stored there). GSMemory never writes those before fetch().
        std::array<uint64_t, 512> m_mirrorVersion;
        std::bitset<512> m_cpuStale;
        VertexList m_vertices;
        int32_t m_box[4] = {INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN}; // the pending draw's pixels (x1, y1 exclusive)
        std::vector<std::unique_ptr<Buffer>> m_vuBuffers; // level B draws of the frame
        Stats m_stats;
        std::string m_error;
    };
}
