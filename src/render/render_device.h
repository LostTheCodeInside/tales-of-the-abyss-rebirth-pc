// The native renderer's graphics API layer (finding 011, decision 1A): only what the renderer uses - textures, the
// two targets of a frame (colour and depth), pipelines from a small state key, draws with push/root constants, and
// readback. One shader pair (gs_draw.hlsl, compiled at build time) and one vertex format, so the backends own them.
// Backends: Vulkan (vk_device.cpp, Windows and Linux) and Direct3D 12 (d3d12_device.cpp, Windows).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace toa::render
{
    // Vertex of gs_draw.hlsl: position (GS pixels with the offset removed, GS Z), colour 0-255, S/T/Q (or U/V in
    // 1/16 texel and 1), fog 0-255.
    struct GpuVertex
    {
        float x, y, z;
        float r, g, b, a;
        float s, t, q;
        float fog;
    };
    static_assert(sizeof(GpuVertex) == 44, "GpuVertex must match gs_draw.hlsl");

    // Push constants (Vulkan) / root constants (Direct3D 12) of gs_draw.hlsl.
    struct DrawConstants
    {
        float ndcScale[2];  // GS pixel position to normalised device coordinates (y up)
        float ndcOffset[2];
        float fogColor[3];  // 0-255
        float depthScale;   // 1 / Z range of the Z buffer format
        uint32_t flags;     // DrawFlag bits
        uint32_t texSize;   // width | height << 16
        uint32_t clampU;    // REGION_CLAMP min / REGION_REPEAT mask | max / fix << 16
        uint32_t clampV;
        uint32_t alphaRef;
        float blendFix;     // FIX / 128
        float zMax;         // largest value of the Z buffer format
        uint32_t alpha;     // exact mode: ALPHA A | B << 2 | C << 4 | D << 6 | FIX << 8
        uint32_t test;      // exact mode: TEST bits 0-18 (ATE, ATST, AREF, AFAIL, DATE, DATM, ZTE, ZTST)
        uint32_t fbmsk;     // exact mode: FRAME.FBMSK
        uint32_t exactFlags; // exact mode: ExactFlag bits
        uint32_t vuTop;     // level B: the batch's first qword in VU memory
        uint32_t vuInfo;    // level B: kind | qwords a vertex << 4 | 1 << 9 second pass | 1 << 10 instanced
        uint32_t texScale;  // scale-native: texels per GS texel of a texture made at the target's scale (0 or 1: 1x)
        float gsOffset[2];  // level B: XYOFFSET / 16
    };
    static_assert(sizeof(DrawConstants) == 96, "DrawConstants must match gs_draw.hlsl");

    namespace DrawFlag
    {
        enum : uint32_t
        {
            Tme = 1u << 0,
            Tcc = 1u << 1,
            TfxShift = 2,      // 2 bits
            Fge = 1u << 4,
            Linear = 1u << 5,
            WmsShift = 6,      // 2 bits
            WmtShift = 8,      // 2 bits
            Ate = 1u << 10,
            AtstShift = 11,    // 3 bits
            AteInvert = 1u << 14,
            Fba = 1u << 15,
            BlendFix = 1u << 16,
            Fst = 1u << 17,
            BiasShift = 18,    // 2 bits: blend source factor 0 none/zero, 1 F, 2 one, 3 1-F (floor emulation)
            SwRounding = 1u << 20, // Gouraud colour and fog truncated like the port's software GS (float sums)
            AnisoShift = 24,       // 5 bits: anisotropic filtering, the most taps (0: not filtered; the GS_ANISO shaders only)
            AnisoAlpha = 1u << 29, // its taps weighted by their texel alpha
            HdText = 1u << 21,     // PS2X_NATIVE_HD_TEXT: a 2D alpha-edged draw, its contour re-thresholded (GS_ANISO shaders only)
            MagCubic = 1u << 22,   // PS2X_NATIVE_TEX_FILTER=cubic: magnified pixels Catmull-Rom (GS_ANISO shaders only)
            AnisoCopy = 1u << 23,  // PS2X_NATIVE_AF_COPY: the anisotropic taps read an upscaled copy's mip levels (texScale > 1)
            AnisoNearest = 1u << 30, // with AnisoCopy: the taps of the nearest level only (default: two levels blended)
            AnisoSampler = 1u << 31, // with AnisoCopy: the card's own sampler
        };
    }

    // Exact mode (ps_exact in gs_draw.hlsl): the GS's pixel operations in the shader, ordered per pixel by fragment
    // shader interlock (Vulkan) or rasterizer-ordered views (Direct3D 12) on 32-bit integer targets.
    namespace ExactFlag
    {
        enum : uint32_t
        {
            Abe = 1u << 0,
            Pabe = 1u << 1,
            ColClamp = 1u << 2,
            Zmsk = 1u << 3,
            Ct24 = 1u << 4,    // 24-bit frame buffer: the stored alpha stays
            Early = 1u << 5,   // PipelineKey::add: a pixel that adds nothing ends before its texture is read (PS2X_NATIVE_ADD_EARLY)
            Weak = 1u << 6,    // with Early: MODULATE with the texture's alpha, no fog: the vertex colour and alpha say so too
            Plant = 1u << 20,     // PS2X_NATIVE_SOFT_PLANTS: a cut-out picture of 3D geometry drawn without a filter, its contour and colour filtered (shaders of their own)
            PlantHard = 1u << 21, // with Plant: the draw writes Z, whole pixels only
            Bounds = 1u << 7,  // with Weak: and Texture::bounds; its cells are 1 << bits 10-13 texels wide and 1 << bits 14-17 high
        };
    }

    enum class Format : uint8_t
    {
        RGBA8,
        D32F,
        R32U, // exact mode targets: a GS frame buffer pixel (CT32 bytes) or a GS Z value, read and written by the shader
    };

    enum class BlendFactor : uint8_t
    {
        Zero,
        One,
        Src1Alpha,
        InvSrc1Alpha,
        DstAlpha,
        InvDstAlpha,
    };

    enum class BlendOp : uint8_t
    {
        Add,
        Subtract,        // src - dst
        ReverseSubtract, // dst - src
    };

    enum class CompareOp : uint8_t
    {
        Never,
        Always,
        GreaterEqual,
        Greater,
    };

    struct PipelineKey
    {
        bool blend = false;
        BlendFactor src = BlendFactor::One;
        BlendFactor dst = BlendFactor::Zero;
        BlendOp op = BlendOp::Add;
        uint8_t colorMask = 0xF; // bit 0 red ... bit 3 alpha
        CompareOp depthTest = CompareOp::Always;
        bool depthWrite = true;
        bool exact = false; // ps_exact on R32U targets: the other fields are unused
        bool vu1 = false;   // level B: vs_vu1 pulls a triangle strip's vertices from VU memory (Draw::vu)
        bool own = false;   // exact: the texel is the frame buffer's own pixel (ownPixelSupported), no texture
        uint8_t shadow = 0; // exact, light-hd-1224 (shadowSupported, gs_shadow.hlsl): 1 a character into the shadow mask, 2 its shadow on the ground
        bool add = false;   // exact: only adds to the colour, no alpha or Z write (GSRenderer::addsOnly); the device may blend it itself (addBlendSupported)
        bool lean = false;  // add: the shader made for most of these draws (Vulkan, PS2X_NATIVE_ADD_LEAN; the device sets it)
        bool plant = false; // the shader with the filter of ExactFlag::Plant (Vulkan; the device sets it)
        uint8_t cull = 0;   // level B (Vulkan): 0 both sides drawn, 1 only triangles that turn clockwise on the screen, 2 only the others
        bool cut = false;   // level B (Vulkan): vs_vu1_cut, a triangle list cut at the near plane

        uint32_t packed() const
        {
            const uint32_t vertex = (vu1 ? 1u << 17 : 0u) | static_cast<uint32_t>(cull & 3u) << 19 | (cut ? 1u << 21 : 0u) | (plant ? 1u << 26 : 0u);
            if (exact)
                return 1u << 16 | vertex | (own ? 1u << 18 : 0u) | (add ? 1u << 22 : 0u) | (lean ? 1u << 23 : 0u) | static_cast<uint32_t>(shadow) << 24;
            return (blend ? 1u : 0u) | (static_cast<uint32_t>(src) << 1) | (static_cast<uint32_t>(dst) << 4) |
                   (static_cast<uint32_t>(op) << 7) | (static_cast<uint32_t>(colorMask) << 9) |
                   (static_cast<uint32_t>(depthTest) << 13) | (depthWrite ? 1u << 15 : 0u) | vertex;
        }
    };

    // Data for the shaders: a VU1 run's 16 KB of VU memory read by the vertex shader (StructuredBuffer<float4> vu), or
    // a storage buffer that compute shaders read and write (createStorageBuffer).
    class Buffer
    {
    public:
        virtual ~Buffer() = default;
        uint32_t size = 0;
    };

    // Compute, room for VU1 on the GPU (finding 016; no back end implements it yet): a pipeline from a compute
    // shader's bytecode (SPIR-V for Vulkan, DXIL for Direct3D 12) with `buffers` storage buffers (Vulkan: set 0,
    // bindings 0..n-1; Direct3D 12: u0..un-1) and `constantBytes` of push/root constants.
    struct ComputeLayout
    {
        uint32_t buffers = 0;
        uint32_t constantBytes = 0;
    };

    class ComputePipeline
    {
    public:
        virtual ~ComputePipeline() = default;
    };

    struct Dispatch
    {
        const ComputePipeline *pipeline = nullptr;
        Buffer *const *buffers = nullptr; // the layout's storage buffers, in binding order
        uint32_t bufferCount = 0;
        const void *constants = nullptr;
        uint32_t constantBytes = 0;
        uint32_t groups[3] = {1, 1, 1};
    };

    struct AddTable; // gs_add_boxes.h
    class Texture
    {
    public:
        virtual ~Texture() = default;
        uint32_t width = 0, height = 0;
        Format format = Format::RGBA8;
        uint32_t levels = 1; // mip levels (createTextureLevels; every other texture has 1)
        // addearly-1225: at most 64 x 64 cells over its texels, each the largest colour x alpha (red * 256 + green) a texture read there can give; null: not known
        std::unique_ptr<Texture> bounds;
        std::shared_ptr<AddTable> table; // addbox-1225, a bounds texture's own: what it holds, for the CPU
    };

    struct Rect
    {
        int32_t x0, y0, x1, y1; // x1/y1 exclusive
    };

    // addbox-1225: a run of a draw's vertices with a scissor of its own.
    struct DrawBox
    {
        uint32_t first = 0, count = 0;
        Rect scissor{};
    };

    struct Draw
    {
        PipelineKey pipeline;
        const Texture *texture = nullptr; // RGBA8, read with Load in the pixel shader (no sampler)
        Rect scissor{};
        DrawConstants constants{};
        const GpuVertex *vertices = nullptr; // triangle list (level A)
        uint32_t vertexCount = 0;           // level B: the strip's vertices, pulled from `vu`
        const Buffer *vu = nullptr;         // level B (pipeline.vu1)
        const DrawBox *boxes = nullptr;     // addbox-1225 (Vulkan, pipeline.add, level A): draw these runs of the vertices in place of all of them
        uint32_t boxCount = 0;
    };

    struct DeviceOptions
    {
        bool debug = false;        // validation layer / debug layer
        std::string adapter;       // part of the GPU's name, or its index; empty: the first discrete, else any
        // Presenting on a window (n3 S4, PS2X_HOST_WINDOW=sdl3): the surface and swapchain extensions where the driver
        // has them (presentSupported() says whether it worked). Off: the device stays headless, as before.
        bool present = false;
        // PS2X_NATIVE_GS_ROUNDING (Vulkan only, finding 011): the pixel shaders with the GS's own rounding (gs_draw.hlsl
        // GS_ROUNDING), chosen when the device is made; off: the shaders as they always were.
        bool gsRounding = false;
        // PS2X_NATIVE_ANISOTROPY, PS2X_NATIVE_HD_TEXT, PS2X_NATIVE_TEX_FILTER (Vulkan only): the pixel shaders with the texture
        // filters (gs_draw.hlsl GS_ANISO), which act on the draws flagged with DrawFlag::AnisoShift, HdText or MagCubic; off: the
        // shaders as they always were.
        bool anisotropy = false;
        // PS2X_NATIVE_ADD_BLEND (Vulkan only, wmgpu-1225): long exact draws that only add to the colour go through the card's own blending; the
        // fewest vertices of such a draw (a change of scope costs two barriers), 0: off.
        uint32_t addBlend = 0;
    };

    // The host window a device presents on (attachPresent): its native handles.
    struct PresentWindow
    {
        enum class Kind { Unknown, Win32, X11, Metal } kind = Kind::Unknown; // (not "None": X11's None macro)
        uint64_t window = 0;  // HWND, X11 Window or CAMetalLayer* (macOS)
        uint64_t display = 0; // X11 Display*, else 0
    };

    // n3 S5c: the host UI's overlay (the debug panel F1, the save-state text, the FPS overlay), drawn on top of a
    // present after the picture: Dear ImGui's draw data copied on the main thread (src/host_ui.cpp), so the GS worker
    // never touches ImGui. Positions are in display units (displayX/Y/Width/Height, ImGui's DisplayPos / DisplaySize)
    // and are stretched over the whole window area; colours are RGBA8, alpha-blended (straight alpha).
    struct OverlayVertex
    {
        float x, y, u, v;
        uint32_t color; // R in the low byte
    };
    static_assert(sizeof(OverlayVertex) == 20, "OverlayVertex must match ImDrawVert and gs_overlay.hlsl");
    struct OverlayCommand
    {
        float clip[4];       // x0, y0, x1, y1 in display units
        uint64_t texture;    // an OverlayTexture id
        uint32_t indexOffset, indexCount, vertexOffset;
    };
    // An RGBA8 texture of the overlay (the font atlas). The id is the host's and stays the same while it lives; version
    // changes with each content change, so a device uploads it again only then. The pixels are shared and never
    // changed once in a list (the host copies on write).
    struct OverlayTexture
    {
        uint64_t id = 0, version = 0;
        uint32_t width = 0, height = 0;
        std::shared_ptr<const std::vector<uint8_t>> rgba; // width * height * 4 bytes
    };
    // One overlay. textures = every texture alive on the host, used or not: a device keeps its copies of those and
    // drops the others, so a list dropped on the way (overlaySubmit keeps only the latest) loses nothing.
    struct OverlayList
    {
        float displayX = 0, displayY = 0, displayWidth = 0, displayHeight = 0;
        std::vector<OverlayVertex> vertices;
        std::vector<uint16_t> indices;
        std::vector<OverlayCommand> commands;
        std::vector<OverlayTexture> textures;
    };
    // Limits a list keeps to (the host cuts at a draw list's end, a device draws nothing of a list over them).
    constexpr size_t kOverlayMaxVertices = size_t(1) << 18;
    constexpr size_t kOverlayMaxIndices = size_t(1) << 20;
    constexpr uint32_t kOverlayMaxTextureSide = 4096;
    constexpr size_t kOverlayMaxTextureBytes = size_t(64) << 20; // all textures together
    constexpr size_t kOverlayMaxTextures = 256;
    constexpr size_t kOverlayMaxCommands = size_t(1) << 16;
    // True when the list is inside the limits, its display area is positive, its texture ids are unique and every
    // command's indices, the vertices they name and its texture exist. A device draws nothing of a list it fails.
    inline bool overlayValid(const OverlayList &list)
    {
        const auto finite = [](float v) { return v == v && v > -1e30f && v < 1e30f; };
        if (!finite(list.displayX) || !finite(list.displayY) || !(list.displayWidth >= 1.0f) ||
            !(list.displayHeight >= 1.0f) || !finite(list.displayWidth) || !finite(list.displayHeight))
            return false;
        if (list.vertices.size() > kOverlayMaxVertices || list.indices.size() > kOverlayMaxIndices ||
            list.commands.size() > kOverlayMaxCommands || list.textures.size() > kOverlayMaxTextures)
            return false;
        size_t bytes = 0;
        for (size_t i = 0; i < list.textures.size(); ++i)
        {
            const OverlayTexture &t = list.textures[i];
            if (t.width == 0u || t.height == 0u || t.width > kOverlayMaxTextureSide ||
                t.height > kOverlayMaxTextureSide || !t.rgba || t.rgba->size() != size_t(t.width) * t.height * 4u)
                return false;
            bytes += t.rgba->size();
            if (bytes > kOverlayMaxTextureBytes)
                return false;
            for (size_t k = 0; k < i; ++k)
                if (list.textures[k].id == t.id)
                    return false;
        }
        for (const OverlayCommand &c : list.commands)
        {
            if (c.indexOffset > list.indices.size() || c.indexCount > list.indices.size() - c.indexOffset ||
                c.vertexOffset > list.vertices.size())
                return false;
            const size_t room = list.vertices.size() - c.vertexOffset;
            for (uint32_t i = 0; i < c.indexCount; ++i)
                if (list.indices[c.indexOffset + i] >= room)
                    return false;
            bool found = false;
            for (const OverlayTexture &t : list.textures)
                found = found || t.id == c.texture;
            if (!found)
                return false;
        }
        return true;
    }

    // One present: an RGBA8 image (rows of width * 4 bytes) drawn with linear filtering into `dst` of the window's
    // drawable area (areaWidth x areaHeight pixels), the rest of the area black. vsync: 0 no wait (immediate, else
    // mailbox, else FIFO), 1 FIFO, 2 mailbox (else FIFO), as PS2X_PCSX2_VSYNC.
    struct PresentFrame
    {
        const void *rgba = nullptr;
        uint32_t width = 0, height = 0;
        uint32_t areaWidth = 0, areaHeight = 0;
        Rect dst{};
        uint32_t vsync = 0;
        const OverlayList *overlay = nullptr; // n3 S5c: drawn over the window after the picture; null: none
    };
    enum class PresentResult { Shown, Skipped, Failed };

    // n3 S4b: a present merged on the GPU (gs_present.hlsl) from exact-mode targets, as the native back end's compose()
    // merges the CRTC's read circuits on the CPU: no read-back. A circuit's source is an R32U target (raw GS values at
    // the output scale) whose frame buffer is wholly inside it (the caller checks); originY = the frame buffer's first
    // row in it (output pixels). format: 0 CT32, 1 CT24, 2 CT16 or CT16S (widened in the target). The merged picture
    // (width x height output pixels) is then drawn into the window as PresentFrame's.
    struct MergeCircuit
    {
        Texture *source = nullptr; // null: the circuit is off
        int32_t dx = 0, dy = 0, dw = 0, dh = 0, hdiv = 1, vdiv = 1;
        uint32_t dbx = 0, dby = 0, originY = 0, format = 0;
    };
    struct PresentMerge
    {
        MergeCircuit circuits[2];
        int32_t x0 = 0, y0 = 0, hstep = 1, vstep = 1; // the displayed area's origin and step (CRTC units)
        uint32_t width = 0, height = 0, scale = 1;    // the merged picture, output pixels
        bool mmod = false, slbg = false;
        uint32_t alp = 0, bgcolor = 0;
        uint32_t areaWidth = 0, areaHeight = 0;
        Rect dst{};
        uint32_t vsync = 0;
        std::vector<uint8_t> *readback = nullptr; // also the merged picture, RGBA8 rows (PS2X_NATIVE_COMPARE_GPU)
        const OverlayList *overlay = nullptr;     // as PresentFrame's (not in the read-back)
        // nft-warp (PS2X_FRAME_RATE_WARP=1): 0 a normal present. 1 = merge into the device's warp ring (the last two real
        // pictures) and compute the flow against the previous one, no present (Skipped). 2 = the in-between at warpT
        // (0..1; 1 = the newest picture itself) from the ring, presented; the circuits are not read.
        uint8_t warp = 0;
        float warpT = 0.0f;
        // PS2X_NATIVE_FXAA=1 (Vulkan only, gs_fxaa.hlsl): the merged picture's edges smoothed before the window, the warp's ring
        // and the read-back. Not for a picture that is compared with the CPU merge.
        bool fxaa = false;
        // The cells of the picture (32 x 28) the smoothing leaves as they are: text, HUD and menus are there.
        bool fxaaKeepUi = false;
        uint32_t uiCells[28] = {};
        // PS2X_NATIVE_TITLE_SMOOTH (Vulkan only, gs_smooth.hlsl): the colour steps of the dark title screen smoothed, before the edges.
        bool smooth = false;
        // PS2X_MOVIE_UPSCALE (anime4k-build-1219, Vulkan only, movie_upscale.h): a movie picture of width/2 x height/2 (its own
        // 1x size) upscaled by Anime4K mode A into the width x height picture; set only after Device::movieUpscaleReady said
        // yes for that size. FXAA is not applied to it.
        bool movieUpscale = false;
    };

    // How a target's raw GS values (exact mode) become a texture's texels: the texture's format (0 CT32, 1 CT24, 2 CT16
    // or CT16S, the target holding widened 16-bit pixels) and TEXA, as GSMemory::decodeTexture converts them.
    struct TargetTexels
    {
        uint32_t mode = 0;
        uint32_t ta0 = 0, ta1 = 0;
        bool aem = false;
        bool mean = false; // at an even scale: the mean of each block's 2x2 centre samples (Device::texelsMeanSupported)
    };

    inline uint32_t targetTexel(uint32_t raw, const TargetTexels &how)
    {
        const bool rgbZero = (raw & 0x00FFFFFFu) == 0u;
        if (how.mode == 1u)
            return (raw & 0x00FFFFFFu) | ((how.aem && rgbZero ? 0u : how.ta0) << 24);
        if (how.mode == 2u)
            return (raw & 0x00FFFFFFu) | (((raw & 0x80000000u) != 0u ? how.ta1 : (how.aem && rgbZero ? 0u : how.ta0)) << 24);
        return raw;
    }

    // GS memory on the GPU (gs_memory.hlsl, B5): the device keeps one storage buffer of GSMemory::kSize bytes of GS
    // memory plus kGsMemoryPaletteBytes of CLUT entries (RGBA8, TEXA applied) at kGsMemoryPalette. A pass over it:
    // Decode makes `image` (a texture made gpuWritten) texels 0..size from GS memory as GSMemory::decodeTexture; Store
    // puts an exact target's pixels (the centre sample at `scale`) on the masked pages into GS memory as
    // GSRenderer::sync; Load fills them from GS memory as GSRenderer::readMemory + writeTarget.
    constexpr uint32_t kGsMemoryPalette = 4u << 20u;
    constexpr uint32_t kGsMemoryPaletteBytes = 256u * 4u;
    // Merge (s4g, PS2X_NATIVE_MASKED_WRITE): up to kGsMemoryMergePages slots at kGsMemoryMerge, each a page of words
    // (8 KB) then its write mask (8 KB); slot s goes to page (pages[s >> 1] >> (s & 1) * 16) & 511, size = {2048, slots}:
    // each word becomes (word & ~mask) | (slot word & mask), the bits GSMemory wrote on a page whose GPU copy is newer.
    constexpr uint32_t kGsMemoryMerge = kGsMemoryPalette + 4096u;
    constexpr uint32_t kGsMemoryMergePages = 32u;
    constexpr uint32_t kGsMemoryMergeSlotBytes = 2u * 8192u;
    constexpr uint32_t kGsMemoryBufferBytes = kGsMemoryMerge + kGsMemoryMergePages * kGsMemoryMergeSlotBytes;

    struct GsMemoryConstants // gs_memory.hlsl's push constants
    {
        uint32_t block = 0, bw = 0, psm = 0, flags = 0; // flags: Decode TA0 | TA1 << 8 | AEM << 16; Store/Load 1 = 16-bit colour
        uint32_t origin[2] = {0, 0};                    // Store/Load: the area's first GS pixel; Decode: the first texel
        uint32_t size[2] = {0, 0};                      // GS pixels or texels
        uint32_t scale = 1, palette = kGsMemoryPalette, height = 0, pad = 0;
        uint32_t pages[16] = {};                        // Store/Load: page p is bit p & 31 of pages[p >> 5]
    };
    static_assert(sizeof(GsMemoryConstants) == 112, "GsMemoryConstants must match gs_memory.hlsl");

    inline constexpr uint32_t kGsMemoryDepthMask = 1u << 17; // GsMemoryConstants::flags of a Decode: the depth mask (Device::depthMaskSupported)

    struct GsMemoryOp
    {
        enum Kind : uint32_t
        {
            Decode,
            Store,
            Load,
            Merge // no image
        } kind = Decode;
        Texture *image = nullptr;
        GsMemoryConstants constants{};
    };

    // A byte range of the GS memory buffer and its host copy (written from or read into).
    struct GsMemoryRange
    {
        uint32_t offset = 0, bytes = 0;
        void *host = nullptr;
    };

    // For reports: submissions, those the CPU waited for (GPU round trips: a CPU read of GPU data, or the GPU more
    // than the back end's submissions in flight behind) and the time it waited in them.
    struct DeviceCounters
    {
        uint64_t submits = 0;
        uint64_t waitMicros = 0;
        uint64_t waits = 0;
        // n4-4 upload arenas (PS2X_NATIVE_UPLOAD_ARENA, default on): chunks made, the bytes the arenas hold now and at
        // most, the uploads too large for a chunk (a chunk of their own), and the submissions the arena cap forced.
        uint64_t arenaChunks = 0;
        uint64_t arenaBytes = 0;
        uint64_t arenaPeakBytes = 0;
        uint64_t arenaLarge = 0;
        uint64_t arenaCapDrains = 0;
        // n4-b b3 (PS2X_NATIVE_BARRIERS, Vulkan): pipeline barriers recorded on the frame command buffer and the image
        // layout changes in them, and the device ops recorded on it (draws not counted: a rendering scope is one).
        uint64_t barriers = 0;
        uint64_t barrierImages = 0;
        uint64_t deviceOps = 0;
        // b3b (PS2X_NATIVE_DECODE_BATCH, Vulkan): the batches of GPU decodes recorded (each after its copies, one barrier).
        uint64_t decodeBatches = 0;
        // b8 (Vulkan): the barriers and device ops above by the op that recorded them (a batch flush counts as its
        // own op; a barrier that only takes images back to their home layout is a settle).
        enum Op : uint8_t
        {
            OpOther,
            OpScope,
            OpStore,
            OpLoad,
            OpDecode,
            OpBatchCopies,
            OpBatchDecodes,
            OpGsWrite,
            OpGsRead,
            OpCopy,
            OpWriteTarget,
            OpReadback,
            OpMerge,
            OpSettle,
            OpCount
        };
        uint64_t barriersBy[OpCount] = {};
        uint64_t opsBy[OpCount] = {};
        // n4-5 render thread (PS2X_NATIVE_RENDER_THREAD=1, render_thread.cpp; 0 without it): batches and bytes the
        // render thread replayed and its time in them, the GS worker's waits for the stream (more fields ahead than
        // allowed, or its byte cap) and its waits for an idle render thread before a call that needs the GPU's answer.
        uint64_t renderBatches = 0;
        uint64_t renderBytes = 0;
        uint64_t renderReplayMicros = 0;
        uint64_t renderAheadWaits = 0;
        uint64_t renderAheadMicros = 0;
        uint64_t renderSyncWaits = 0;
        uint64_t renderSyncMicros = 0;
        // n5-4 part 2 (PS2X_NATIVE_VERTEX_SPAN): vertex spans handed out (beginVertices), submissions made while one
        // was open (its buffer kept for the next submission), span buffers made, and draws that took their vertices
        // from a span (no copy).
        uint64_t vertexSpans = 0;
        uint64_t spanKeeps = 0;
        uint64_t spanBuffers = 0;
        uint64_t spanDraws = 0;
    };

    // Where a back end ended a submission (n4-6, PS2X_NATIVE_WAIT_STATS=1 prints them per site). A wrap wait is the CPU
    // waiting for the oldest submission in flight before it reuses its seat; a sync wait is the CPU waiting for every
    // submission (a CPU read of GPU data, or the GPU idle before a swapchain change). Not every site exists in both
    // back ends: Vulkan names its staging callers, D3D12 its transient view slots and its large staging buffers.
    enum class WaitSite : uint8_t
    {
        Other,
        Immediate,          // Vulkan: one-time commands outside a frame
        TargetInFrame,      // Vulkan: a target the frame draws into is read or copied
        Staging,            // D3D12: the staging ring is full
        StagingLarge,       // D3D12: an upload larger than the ring, alone in its submission
        StagingUpload,      // Vulkan: texture uploads fill the staging ring
        StagingWriteTarget, // Vulkan: target writes fill the staging ring
        StagingGsWrite,     // Vulkan: GS memory writes fill the staging ring
        VertexRing,         // the vertex ring is full
        VertexHuge,         // a draw larger than the whole vertex ring
        TexelsSets,         // Vulkan: the texture descriptor sets are used up
        GsMemorySets,       // Vulkan: the GS memory descriptor sets are used up
        GsMemoryMergeSets,  // Vulkan: the same, for the masked write merge
        PresentTexelsSets,  // Vulkan: the present's descriptor sets
        Transient,          // D3D12: the submission's transient view slots are used up
        Readback,           // a target read back to the CPU
        GsMemoryRead,       // GS memory read back to the CPU (the mirror's fetches)
        Present,            // the present's own submission
        Swapchain,          // a swapchain resize or detach: the GPU idle
        Count
    };

    inline const char *waitSiteName(WaitSite site)
    {
        static const char *const names[] = {"other", "immediate", "target-in-frame", "staging", "staging-large", "staging-upload",
                                            "staging-write-target", "staging-gs-write", "vertex-ring", "vertex-huge", "texels-sets",
                                            "gs-memory-sets", "gs-memory-merge-sets", "present-texels-sets", "transient", "readback",
                                            "gs-memory-read", "present", "swapchain"};
        static_assert(sizeof(names) / sizeof(names[0]) == static_cast<size_t>(WaitSite::Count), "one name per site");
        return static_cast<size_t>(site) < static_cast<size_t>(WaitSite::Count) ? names[static_cast<size_t>(site)] : "?";
    }

    struct WaitSiteCounters
    {
        struct Site
        {
            uint64_t submits = 0, wrapWaits = 0, wrapMicros = 0, syncWaits = 0, syncMicros = 0;
        };
        Site sites[static_cast<size_t>(WaitSite::Count)];
        // The present's wait before it records: Vulkan its slot's fence, D3D12 the swapchain's latency object.
        uint64_t presents = 0, presentWaits = 0, presentMicros = 0;
        // nft-warp-1 show thread (PS2X_FRAME_RATE_WARP_SHOWTHREAD=1): the presenter thread's numbers; `active` is 0 without the knob.
        struct ShowThread
        {
            uint32_t active = 0;      // 1 = the thread has run in this process
            uint32_t secondQueue = 0; // 1 = presents on their own VkQueue, 0 = the shared queue behind queueLockMicros' mutex
            uint32_t depth = 0, images = 0, minImages = 0;
            uint64_t posted = 0, presents = 0, wallMicros = 0, cpuMicros = 0, maxWallMicros = 0, paceMicros = 0, lateMicros = 0;
            uint64_t acquires = 0, acquireLater = 0, outOfDate = 0, suboptimal = 0, failures = 0, depthMax = 0;
            uint64_t readyWaits = 0, readyWaitMicros = 0; // the GS thread waiting for an acquired image
            uint64_t dropped = 0;                         // in-between shows skipped: no acquired image ready
            uint64_t queueLockWaits = 0, queueLockMicros = 0; // the GS thread waiting for the shared queue's mutex
            uint64_t submitCalls = 0, submitMicros = 0, submitMaxMicros = 0; // the GS thread's vkQueueSubmit wall (both sites)
            uint64_t stops = 0, fallbacks = 0;
        } show;
    };

    class Device
    {
    public:
        virtual ~Device() = default;

        // "Vulkan 1.4: llvmpipe (...)" or "Direct3D 12: <adapter>".
        virtual std::string description() const = 0;

        // A sampled RGBA8 texture with its texels (rows of width * 4 bytes), uploaded before any GPU work that follows
        // (with that work's submission). `gpuWritten`: copyTargetToTexture writes it too and readback reads it
        // (rgba may then be null: no first contents).
        virtual std::unique_ptr<Texture> createTexture(uint32_t width, uint32_t height, const void *rgba, bool gpuWritten = false) = 0;
        // A sampled RGBA8 texture with `count` mip levels: level i is max(1, width >> i) x max(1, height >> i), its texels
        // at levels[i]. Without level support (textureLevelsSupported() false) only count 1 is made.
        virtual std::unique_ptr<Texture> createTextureLevels(uint32_t width, uint32_t height, uint32_t count, const void *const *levels)
        {
            return count == 1u ? createTexture(width, height, levels[0], false) : nullptr;
        }
        // title-esrgan-1224: the same texture without its texels, and `rows` rows from `y` on of one level, uploaded as createTexture does: a large copy over several
        // pictures. It is drawn once every level is whole. Null: not here (createTextureLevels then).
        virtual std::unique_ptr<Texture> beginTextureLevels(uint32_t /*width*/, uint32_t /*height*/, uint32_t /*count*/) { return nullptr; }
        virtual bool uploadRows(Texture & /*texture*/, uint32_t /*level*/, uint32_t /*y*/, uint32_t /*rows*/, const void * /*texels*/) { return false; }
        virtual bool textureLevelsSupported() const { return false; }
        virtual uint32_t copySamplerTaps() const { return 0u; } // afsamp-1222: the anisotropy of the draws' samplers (0: none, DrawFlag::AnisoSampler is not drawn)
        // Level B: read-only data for the vertex shader.
        virtual std::unique_ptr<Buffer> createBuffer(const void *data, uint32_t bytes) = 0;
        // Level B: one more empty VU buffer (createBuffer(nullptr, bytes)) made ahead of its use, its memory touched. False: no memory; the device
        // goes on without an error.
        virtual bool warmVuBuffer(uint32_t /*bytes*/) { return false; }
        // Level B: the pipeline of its exact draws made ahead of its use. After an update the driver compiles it anew (about 0.5 s on a GTX 1650).
        // False: not made (the first draw makes it); the device goes on without an error.
        virtual bool warmVuPipeline() { return false; }
        // A render target (RGBA8 colour, D32F depth, or R32U for exact mode) with its first contents (4 bytes a pixel).
        virtual std::unique_ptr<Texture> createTarget(uint32_t width, uint32_t height, Format format, const void *initial) = 0;

        // Whether exact mode works here (fragment shader interlock / rasterizer-ordered views).
        virtual bool exactSupported() const = 0;

        // Draws into `color` and `depth` (same size) until endFrame. Two R32U targets make an exact frame (no
        // attachments; draws use PipelineKey::exact). Both back ends record frames, uploads, copies and dispatches into one
        // submission that goes when the CPU needs its results (readback) or when it is full (Vulkan also when a resource
        // it uses goes; Direct3D 12 keeps such resources until then) - a GPU round trip costs far more on a real GPU
        // than on lavapipe.
        virtual bool beginFrame(Texture &color, Texture &depth) = 0;
        // PS2X_NATIVE_SUBMIT_CHUNK_MS: false sends the fields whole from here on, true in pieces again. Any time, no wait; nothing without the knob.
        virtual void setSubmitChunks(bool /*on*/) {}
        // The buffers whole fields write their vertices to, made now instead of at the first change in play. False: no memory for them, nothing was made.
        virtual bool warmVertexBuffers(uint32_t /*bytes each*/) { return false; }
        virtual void draw(const Draw &draw) = 0;
        virtual bool endFrame() = 0;

        // n5-4 part 2 (PS2X_NATIVE_VERTEX_SPAN): room for at least `minCount` vertices in the device's own vertex
        // memory (`capacity`: how many fit), or null (none here: the caller keeps its vertices and draw() copies them).
        // The caller only writes there (the memory may be write-combined). Draws whose vertices lie inside the span
        // take them where they are. One span at a time; every draw of its vertices comes before endVertices, which
        // keeps the first `count` (0: none) until the work that drew them is done.
        virtual GpuVertex *beginVertices(uint32_t minCount, uint32_t &capacity)
        {
            (void)minCount;
            capacity = 0;
            return nullptr;
        }
        virtual void endVertices(uint32_t count) { (void)count; }
        // After a span too small for its scope (ended with 0): true if the next vertex buffers are larger, false if they
        // stay as they are.
        virtual bool growVertices() { return false; }

        // A target's contents, all of it or `area` (in its own pixels): RGBA8 bytes or floats, rows without padding.
        // Everything drawn before it is in them (the device submits and waits).
        virtual bool readback(Texture &target, const Rect &area, std::vector<uint8_t> &out) = 0;
        bool readback(Texture &target, std::vector<uint8_t> &out)
        {
            return readback(target, Rect{0, 0, static_cast<int32_t>(target.width), static_cast<int32_t>(target.height)}, out);
        }
        // Part of a target: `area` in its own pixels (whole multiples of `scale`) from `pixels` at 1x, rows of
        // area width / scale pixels of 4 bytes, each pixel filling scale x scale of the target (Vulkan: scaled up on
        // the GPU). In order with the draws before and after it; not inside a frame.
        virtual bool writeTarget(Texture &target, const Rect &area, uint32_t scale, const void *pixels) = 0;
        // Texels `area` of a texture made gpuWritten from an exact-mode target: each the centre sample of a scale x scale
        // block from target pixel (x, y) on, converted (TargetTexels), by a compute shader (gs_texels.hlsl): no
        // read-back. In order with the draws; not inside a frame.
        virtual bool copyTargetToTexture(Texture &texture, const Rect &area, Texture &target, int32_t x, int32_t y, uint32_t scale,
                                         const TargetTexels &how) = 0;
        // TargetTexels::mean is handled (Vulkan, gs_texels.hlsl -D TEXELS_MEAN): at an even scale the texel is the mean of the
        // block's 2x2 centre samples, the GS pixel's centre; false: the centre sample only (the caller does not ask).
        virtual bool texelsMeanSupported() const { return false; }
        // The whole of an exact-mode target set to one raw value, in order with the draws; not inside a frame (Vulkan: clearTargetSupported).
        virtual bool clearTarget(Texture &, uint32_t) { return false; }
        virtual bool clearTargetSupported() const { return false; }
        // PipelineKey::own can be drawn (Vulkan, gs_draw.hlsl -D OWN_PIXEL).
        virtual bool ownPixelSupported() const { return false; }
        // PipelineKey::shadow (gs_shadow.hlsl; Vulkan only). warmShadow: the mask (width x height, R32U), a depth
        // beside it, the texture it is read as (half the size) and the pipelines, all made now; false: nothing is kept and the device goes on without them.
        virtual bool shadowSupported() const { return false; }
        virtual bool warmShadow(uint32_t, uint32_t, std::unique_ptr<Texture> &, std::unique_ptr<Texture> &, std::unique_ptr<Texture> &) { return false; }
        // Submit chunks, when draws are held back for a moment (the shadows). chunkPoint: what is recorded goes to the GPU now if it has nothing else to do and there is
        // a little of it (a quarter of a chunk); it asks the GPU every 50 us at most. chunkIdle: the GPU has nothing to do (true too where chunks are off).
        virtual void chunkPoint() {}
        virtual bool chunkIdle() { return true; }
        virtual bool addBlendSupported() const { return false; } // PipelineKey::add
        // grow-keep (PS2X_NATIVE_GROW_KEEP, seam-1126): `count` rectangles `areas` (each inside both targets, in their own
        // pixels) of target `from` into the same place of target `to`, pixel for pixel; both exact-mode targets (Format::R32U).
        // In order with the draws; not inside a frame. targetCopySupported: the device has it (Vulkan); else nobody asks.
        virtual bool copyTarget(Texture & /*to*/, Texture & /*from*/, const Rect * /*areas*/, uint32_t /*count*/) { return false; }
        virtual bool targetCopySupported() const { return false; }

        // Compute (see ComputeLayout; not implemented yet: nullptr / false). A storage buffer with first contents `data`
        // (null: zeros), which compute shaders write and read and draws can read as Draw::vu without a read-back.
        virtual std::unique_ptr<Buffer> createStorageBuffer(const void * /*data*/, uint32_t /*bytes*/) { return nullptr; }
        virtual std::unique_ptr<ComputePipeline> createComputePipeline(const void * /*code*/, size_t /*bytes*/,
                                                                       const ComputeLayout & /*layout*/)
        {
            return nullptr;
        }
        // In order with the draws, copies and other dispatches around it (each sees the writes before it); not inside
        // a frame.
        virtual bool writeBuffer(Buffer & /*buffer*/, uint32_t /*offset*/, const void * /*data*/, uint32_t /*bytes*/) { return false; }
        virtual bool dispatch(const Dispatch & /*dispatch*/) { return false; }
        // Waits for everything before it (a GPU round trip).
        virtual bool readBuffer(Buffer & /*buffer*/, uint32_t /*offset*/, uint32_t /*bytes*/, void * /*out*/) { return false; }

        // GS memory on the GPU (GsMemoryOp; false where a back end has none: GSRenderer keeps its CPU path). All in
        // order with the draws, copies and dispatches around them; not inside a frame. gsMemoryRead waits for
        // everything before it (one GPU round trip for all ranges).
        virtual bool gsMemorySupported() const { return false; }
        virtual bool gsMemoryWrite(const GsMemoryRange * /*ranges*/, size_t /*count*/) { return false; }
        virtual bool gsMemoryRead(const GsMemoryRange * /*ranges*/, size_t /*count*/) { return false; }
        virtual bool gsMemoryOp(const GsMemoryOp & /*op*/) { return false; }
        // PS2X_NATIVE_DEPTH_MASK (gs_depth_mask.h): a Decode with kGsMemoryDepthMask gives each texel the palette entry of a 16-bit depth's high byte
        // (Vulkan, with its shader); else nobody asks.
        virtual bool depthMaskSupported() const { return false; }

        // Why the last call failed.
        virtual const std::string &error() const = 0;
        virtual DeviceCounters counters() const { return {}; }
        virtual WaitSiteCounters waitSites() const { return {}; }
        // The GPU memory this process uses on the device's own (local) memory, MB; 0 = unknown. A driver query, not cheap
        // enough for every frame: the FPS bar asks it at most once a second.
        virtual uint64_t localMemoryUsedMB() const { return 0u; }

        // Presenting on a window (DeviceOptions::present). attachPresent makes the surface (false: none, see error());
        // present draws a frame and queues it for the display, waiting at most for an earlier present still in flight;
        // Skipped when the area is empty (minimized). detachPresent waits for the GPU and destroys the swapchain and
        // surface; call it before the window goes. One thread at a time (the GS worker).
        virtual bool presentSupported() const { return false; }
        virtual bool attachPresent(const PresentWindow & /*window*/) { return false; }
        virtual void detachPresent() {}
        virtual PresentResult present(const PresentFrame & /*frame*/) { return PresentResult::Failed; }
        // n3 S4b: the merge on the GPU then the present (PresentMerge); in order after the draws recorded before it.
        // Without it (mergeSupported() false) the caller merges on the CPU and calls present.
        virtual bool mergeSupported() const { return false; }
        // nft-warp: PresentMerge::warp 1 / 2 are handled (Vulkan only; native-dx12 is frozen and keeps the redraw).
        virtual bool warpSupported() const { return false; }
        virtual PresentResult presentMerged(const PresentMerge & /*merge*/) { return PresentResult::Failed; }
        // PS2X_MOVIE_UPSCALE (anime4k-build-1219): asked by the back end only while a movie plays (movie-view rows on). True
        // when PresentMerge::movieUpscale may be used for a w1 x h1 movie picture merged at `scale`. The first ask starts making
        // the pass (false meanwhile); a device without it (Direct3D 12) always says false. Begin / End: a movie's start and end
        // (End frees the pass's images and logs the movie's line).
        virtual bool movieUpscaleReady(uint32_t /*w1*/, uint32_t /*h1*/, uint32_t /*scale*/) { return false; }
        virtual void movieUpscaleBegin()
        {
            static bool said = false;
            if (!said)
                said = true, std::fprintf(stderr, "[movie-upscale] this renderer has no movie upscale (Vulkan only): movies are shown as before\n");
        }
        virtual void movieUpscaleEnd() {}
        // The last present's phases in ms (PS2X_FRAME_TIMES columns, cadence diagnosis): slot = wait for the slot's
        // earlier present, retire = wait for the oldest flight in submit, acquire = swapchain image (Vulkan) or the
        // frame latency wait (Direct3D 12), queue = present command + queue present, submit = the rest of the record +
        // submit. Zero where a back end does not measure.
        struct PresentPhases
        {
            double slot = 0, retire = 0, acquire = 0, queue = 0, submit = 0;
            double queueSubmit = 0, queuePresent = 0; // inside queue: the present's submit (Vulkan), the present call
            double queuePresentCpu = -1; // the present thread's CPU time inside queuePresent; -1 not measured
        };
        virtual PresentPhases presentPhases() const { return {}; }
    };

    std::unique_ptr<Device> createVulkanDevice(const DeviceOptions &options, std::string &error);
#ifdef _WIN32
    std::unique_ptr<Device> createD3D12Device(const DeviceOptions &options, std::string &error);
#endif
}
