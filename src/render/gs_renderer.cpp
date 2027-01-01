#include "gs_renderer.h"
#include "gs_tex_pack_key.h"
#include "gs_item_picture.h"
#include "gs_hd_icons.h"
#include "runtime/gs/gs_levelb.h"
#include "runtime/gs/gs_state_padding.h"
#include "runtime/ps2_button_icons.h"
#include "gs_tex_title.h"
#include "gs_tex_content.h"
#include "runtime/ps2_widescreen.h"

#include <bit>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>

namespace toa::render
{
    // texpack-native-1208 S2: PS2X_NATIVE_TEXTURE_DUMP=<file> (test only) writes the PCSX2 dump name of every texture a draw
    // binds, once per name: "<name> <flags> tbp0 tbw psm tw th clamp field". Flags: ok (CPU copy of GS memory valid and the
    // texture is not made from a target: the textures a pack can replace), target (made from a target), gpu (a page a draw
    // was the last to write). No name where the CPU copy is stale (m_cpuStale). The textures and the pictures stay as they are.
    namespace
    {
        struct TexDump
        {
            std::FILE *file = nullptr;
            std::unordered_set<uint64_t> seen;   // bound states already looked at
            std::unordered_set<std::string> names;
            std::unordered_set<uint64_t> staleSeen; // places already logged as stale
            std::vector<uint8_t> temp;
            uint64_t looked = 0, stale = 0, written = 0;
            bool fetchStale = false; // PS2X_NATIVE_TEXTURE_DUMP_FETCH=1: read stale pages back (fetch()) and name them too
        };
        TexDump *texDump()
        {
            static TexDump *d = [] {
                const char *path = std::getenv("PS2X_NATIVE_TEXTURE_DUMP");
                if (!path || !*path)
                    return static_cast<TexDump *>(nullptr);
                TexDump *t = new TexDump;
                const char *fetch = std::getenv("PS2X_NATIVE_TEXTURE_DUMP_FETCH");
                t->fetchStale = fetch && fetch[0] == '1';
                t->file = std::fopen(path, "w");
                std::fprintf(stderr, "[gs] native texture dump names to %s (PS2X_NATIVE_TEXTURE_DUMP)%s\n", path, t->file ? "" : ": cannot open, off");
                if (!t->file)
                {
                    delete t;
                    return static_cast<TexDump *>(nullptr);
                }
                return t;
            }();
            return d;
        }
    }

    namespace
    {
        // A blend coefficient of Cs or Cd in the GS formula ((A - B) * C >> 7) + D: one + f * factor.
        struct Coefficient
        {
            int one;
            int f;
        };

        // Adds the microseconds since it was made to a counter when it goes.
        struct Timer
        {
            uint64_t &total;
            std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
            ~Timer()
            {
                total += static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
            }
        };

        // Fields a texture stays cached unused, and a target stays undrawn and unread.
        constexpr uint64_t kTextureFields = 120, kTargetFields = 600;
        constexpr uint64_t kPackIdle = 120, kPackRetry = 60; // a texture pack at its limit: fields undrawn before one may go, fields until a refused one asks again
        constexpr size_t kTextureBudget = 256u << 20u; // decoded textures kept (GPU memory), least recently used go first
        constexpr size_t kScaledBudget = 256u << 20u;  // scale-native: textures kept at the targets' scale (GPU memory)
        // tex-upscale (setTexUpscale): GPU memory of the 2x copies, the worker's cache of scaled texels (host memory), the
        // copies made into textures a field and the GS memory pages copied into jobs a field (no cap with the sync knob).
        constexpr size_t kUpBudget = 256u << 20u, kUpHostBudget = 128u << 20u, kUpFieldUpload = 8u << 20u, kUpFieldPages = 4u << 20u;
        constexpr uint32_t kUpMinSize = 8u, kUpMaxSize = 512u;              // both axes (texels)
        // texture()'s m_textureUpWrap for an HD icon (setHdIcons): this bit, the icon's scale in bits 2-5.
        constexpr uint8_t kUpHdIcon = 0x80u;
        // texture()'s m_textureUpWrap for a copy of a texture marked as the item picture (esrgan): drawn before the HD text rule.
        constexpr uint8_t kUpPicture = 0x40u;
        // texture()'s m_textureUpWrap for a network copy (esrgan; the copy's scale alone does not tell it at Scale 2).
        constexpr uint16_t kUpAi = 0x100u;
        constexpr uint16_t kUpStandIn = 0x400u; // sharpentry-1226: CachedTexture::upStandIn (still to be asked for)
        constexpr size_t kEntryPages = 16u << 20u, kEntryUpload = 16u << 20u, kEntryIdle = 64u << 20u; // while the picture is black; copies no slot holds
        constexpr uint16_t kUpFlatAlpha = 0x200u; // afsamp-1222: TexUpscaleResult::flatAlpha
        constexpr uint16_t kUpButton = 0x1000u; // with kUpHdIcon: a button or the direction pad of gs_hd_icons.h
        constexpr uint16_t kUpFont = 0x800u; // with kUpHdIcon: letters of gs_hd_font.h
        uint32_t afCopyMode(const char *v) // PS2X_NATIVE_AF_COPY
        {
            return v[0] == '0' ? 0u : std::strcmp(v, "nearest") == 0 ? 2u : std::strcmp(v, "sampler") == 0 ? 3u : 1u;
        }
        // esrgan R1: triangles of a batch measured at most (evenly spread), and the rule: median screen px per texel x Scale.
        constexpr uint32_t kUpMagTris = 64u;
        constexpr float kUpMagRule = 3.0f;
        constexpr uint32_t kUpMagDraws = 32u; // R1 measures at most this many draws of a place per version of its texels

        const bool g_upNotes = [] { const char *v = std::getenv("PS2X_NATIVE_UP_NOTES"); return !v || *v != '0'; }(); // upnotes-1224

        // A texture's place in GS memory (m_upMotion): TBP0, TBW, PSM, width, height of its key.
        uint64_t upPlace(const std::vector<uint64_t> &key)
        {
            return key[0] | key[1] << 14u | key[2] << 20u | key[3] << 26u | key[4] << 37u;
        }

        // esrgan R5: the bytes of the texture's pages (equal hashes: the same load again).
        uint64_t upPagesHash(const uint8_t *memory, const std::bitset<512> &pages)
        {
            uint64_t h = 0x243F6A8885A308D3ull;
            for (uint32_t page = 0; page < 512u; ++page)
            {
                if (!pages[page])
                    continue;
                const uint8_t *p = memory + static_cast<size_t>(page) * kGsPageBytes;
                h = (h ^ page) * 0x9E3779B97F4A7C15ull;
                for (size_t i = 0; i < kGsPageBytes; i += 8u)
                {
                    uint64_t w;
                    std::memcpy(&w, p + i, 8u);
                    h = (h ^ w) * 0x9E3779B97F4A7C15ull;
                    h ^= h >> 29u;
                }
            }
            return h ? h : 1u;
        }
        constexpr uint32_t kUpAnimatedRefills = 3u, kUpAnimatedFields = 60u; // that often changed (UpMotion): never upscaled
        constexpr uint32_t kUpPaletteKinds = 8u;
        constexpr uint64_t kUpMotionFields = 600u;

        // bloom-native (PS2X_NATIVE_BLOOM_1X): what a primitive of a bloom pass does with its texture (bloomShape()).
        constexpr uint32_t kBloomNone = 0;      // not a bloom pass
        constexpr uint32_t kBloomReduce = 1;    // the chain's 2:1 reductions (bright pass and the two after it)
        constexpr uint32_t kBloomMagnify = 2;   // the composite, 4x or 8x
        constexpr uint32_t kBloomHalfTexel = 3; // the blur: 1:1, samples half way between texels
        constexpr uint32_t kBloomOther = 4;     // anything else with the same state: keeps the scaled texture
        // Their rates in texels a pixel. Measured in the recordings of the bloom scenes: reductions 2.00 (2.01 once),
        // composites 0.125 and 0.25, blur 1.00 with its samples 0.44 texels from the nearest texel centre in both axes.
        constexpr float kBloomReduceMin = 1.5f;       // both axes at least this
        constexpr float kBloomMagnifyMax = 0.67f;     // both axes at most this
        constexpr float kBloomCopyTolerance = 0.02f;  // both axes within this of 1.0 (a 1:1 copy)
        // ... and the distance of its samples from the nearest texel centre, both axes (0.5 = half way). An aligned
        // 1:1 copy has 0.0 in at least one axis: map-439's heat haze draws the whole frame as one-line quads at 0.90 to
        // 1.10 texels a pixel with 0.0 in v, or 1:1 with 0.0 in both; a 1x texture would blur the 3x picture there.
        constexpr float kBloomPhaseMin = 0.3f;
        constexpr float kBloomSkewMax = 0.05f;        // texels a pixel across: more is a rotated or sheared primitive

        // A pass of the game's bloom chain by GS state alone: a triangle textured through S/T/Q with the bilinear filter,
        // REGION_CLAMP both ways, blended as Cs * FIX + (Cd or 0). Nothing is matched by address, size or draw list.
        // In the recordings and coverage scenes surveyed the only other draws with it are map-439's heat haze (kBloomOther).
        bool bloomPass(const GSDrawState &st)
        {
            const GSContext &c = st.context;
            const uint32_t d = (c.alpha >> 6u) & 3u; // D of (A - B) * C + D: 1 Cd, 2 zero
            return st.linearFilter && !st.prim.fst && st.prim.type != GS_PRIM_SPRITE && (c.clamp & 0xFu) == 0xAu && st.prim.abe &&
                   (c.alpha & 0x3Fu) == 0x28u && (d == 1u || d == 2u);
        }

        // The shape of one triangle of such a pass, from its vertices in GS pixels (samples at integer positions) and its
        // S/Q, T/Q in texels. A degenerate one, or one that is rotated, stretched or an aligned 1:1 copy, is kBloomOther: it
        // keeps the scaled texture and looks as it does with the knob off.
        uint32_t bloomShape(const GSPrimitiveBatch &b)
        {
            const GSContext &c = b.state.context;
            const float w = static_cast<float>(1u << c.tex0.tw), h = static_cast<float>(1u << c.tex0.th);
            float x[3], y[3], u[3], v[3];
            for (uint32_t i = 0; i < 3u; ++i)
            {
                const GSVertex &p = b.vertices[i];
                if (!(std::fabs(p.q) > 1e-9f))
                    return kBloomOther;
                x[i] = p.x - c.xyoffset.ofx / 16.0f;
                y[i] = p.y - c.xyoffset.ofy / 16.0f;
                u[i] = p.s / p.q * w;
                v[i] = p.t / p.q * h;
            }
            const float d = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
            if (std::fabs(d) < 1e-6f)
                return kBloomOther;
            const float dudx = ((u[1] - u[0]) * (y[2] - y[0]) - (u[2] - u[0]) * (y[1] - y[0])) / d;
            const float dudy = ((u[2] - u[0]) * (x[1] - x[0]) - (u[1] - u[0]) * (x[2] - x[0])) / d;
            const float dvdx = ((v[1] - v[0]) * (y[2] - y[0]) - (v[2] - v[0]) * (y[1] - y[0])) / d;
            const float dvdy = ((v[2] - v[0]) * (x[1] - x[0]) - (v[1] - v[0]) * (x[2] - x[0])) / d;
            if (std::fabs(dudy) > kBloomSkewMax || std::fabs(dvdx) > kBloomSkewMax)
                return kBloomOther;
            const float ax = std::fabs(dudx), ay = std::fabs(dvdy);
            if (ax >= kBloomReduceMin && ay >= kBloomReduceMin)
                return kBloomReduce;
            if (ax <= kBloomMagnifyMax && ay <= kBloomMagnifyMax)
                return kBloomMagnify;
            if (std::fabs(ax - 1.0f) > kBloomCopyTolerance || std::fabs(ay - 1.0f) > kBloomCopyTolerance)
                return kBloomOther;
            // The texel position of the first sample at or after the first vertex, less half a texel: its distance from
            // the nearest texel centre.
            const float px = std::ceil(x[0]) - x[0], py = std::ceil(y[0]) - y[0];
            const float fu = u[0] + px * dudx + py * dudy - 0.5f, fv = v[0] + px * dvdx + py * dvdy - 0.5f;
            const float su = fu - std::floor(fu), sv = fv - std::floor(fv);
            return std::min(su, 1.0f - su) >= kBloomPhaseMin && std::min(sv, 1.0f - sv) >= kBloomPhaseMin ? kBloomHalfTexel : kBloomOther;
        }

        void zRange(uint8_t zpsm, float &scale, float &max)
        {
            switch (zpsm)
            {
            case GS_PSM_Z32:
                scale = 1.0f / 4294967296.0f;
                max = 4294967295.0f;
                break;
            case GS_PSM_Z24:
                scale = 1.0f / 16777216.0f;
                max = 16777215.0f;
                break;
            default: // Z16, Z16S
                scale = 1.0f / 65536.0f;
                max = 65535.0f;
                break;
            }
        }

        // Frame buffer formats that share a target: CT24 is CT32 with the alpha byte left alone.
        uint8_t targetFormat(uint8_t psm)
        {
            return psm == GS_PSM_CT24 ? GS_PSM_CT32 : psm;
        }

        bool is16(uint8_t psm)
        {
            return psm == GS_PSM_CT16 || psm == GS_PSM_CT16S || psm == GS_PSM_Z16 || psm == GS_PSM_Z16S;
        }

        // 16-bit frame buffer pixels in a 32-bit target: RGB5 << 3, A1 as 0x80 (as the GS blends them).
        uint32_t widen16(uint32_t v)
        {
            return ((v & 0x1Fu) << 3) | (((v >> 5) & 0x1Fu) << 11) | (((v >> 10) & 0x1Fu) << 19) | ((v & 0x8000u) ? 0x80000000u : 0u);
        }

        // Z read or written: a test that compares, or Z written.
        bool usesDepth(const GSContext &c)
        {
            const bool zte = (c.test >> 16) & 1u;
            return !c.zbuf.zmask || (zte && ((c.test >> 17) & 3u) >= 2u);
        }
    }

    const char *GSRenderer::inexactName(int which)
    {
        static const char *const names[InexactCount] = {"blend factor Ad", "blend coefficient above 1", "COLCLAMP 0",
                                                        "DATE", "PABE", "dithering", "partial FBMSK",
                                                        "frame format", "texture format", "two-pass alpha test",
                                                        "Z buffer on the frame buffer"};
        return which >= 0 && which < InexactCount ? names[which] : "?";
    }

    uint32_t GSRenderer::packCt16(uint32_t v)
    {
        return ((v >> 3) & 0x1Fu) | (((v >> 11) & 0x1Fu) << 5) | (((v >> 19) & 0x1Fu) << 10) | ((v >> 31) ? 0x8000u : 0u);
    }

    GSRenderer::GSRenderer(Device &device, GSMemory &memory, uint32_t scale)
        : m_device(device), m_memory(memory), m_scale(std::max<uint32_t>(scale, 1u))
    {
        m_mirrorVersion.fill(UINT64_MAX); // the GPU's copy unknown (a device may hold an earlier renderer's)
        // PS2X_NATIVE_AF_COPY read here too: pack replacements use it without the tex upscaler (setTexUpscale reads it again).
        if (const char *afCopy = std::getenv("PS2X_NATIVE_AF_COPY"); afCopy && *afCopy)
            m_afCopy = afCopyMode(afCopy);
        // texpack-native-1208: PS2X_NATIVE_TEXTURE_PACK=<folder> (a folder holding replacements/, or SLUS-21386/replacements,
        // or the files); PS2X_NATIVE_TEXTURE_PACK_VRAM_MB (default 1024) caps the replacements' GPU memory.
        if (const char *pack = std::getenv("PS2X_NATIVE_TEXTURE_PACK"); pack && *pack && std::strcmp(pack, "0") != 0)
        {
            m_pack = std::make_unique<texpack::Index>();
            m_pack->scan(pack);
            const char *vram = std::getenv("PS2X_NATIVE_TEXTURE_PACK_VRAM_MB");
            const long mb = vram && *vram ? std::strtol(vram, nullptr, 10) : 1024;
            m_packBudget = static_cast<size_t>(std::clamp(mb, 16l, 16384l)) << 20u;
            // wsflick2-1226: at the limit only replacements not drawn for kPackIdle fields go. Before, one still on screen went for
            // the next one and came back a field later: the picture flickered. PS2X_NATIVE_TEXTURE_PACK_TRADE=1 (test only): as before.
            const char *trade = std::getenv("PS2X_NATIVE_TEXTURE_PACK_TRADE");
            m_packTrade = trade && *trade == '1';
            std::fprintf(stderr, "[gs] native texture pack: %s: %zu replacements (%u DDS, %u PNG), %u names not PCSX2's, %u zip "
                                 "(not read), %u other files; GPU budget %zu MB\n",
                         m_pack->root().c_str(), m_pack->size(), m_pack->dds(), m_pack->png(), m_pack->badNames(), m_pack->zips(), m_pack->other(),
                         m_packBudget >> 20u);
            // PS2X_NATIVE_TEXTURE_PACK_TEST (test only, to split the pack's cost): nobind = every step but the draw keeps its own
            // texture; scale1 = replacements made at the game texture's size (1 texel per GS texel).
            uint32_t maxSide = 4096u;
            if (const char *test = std::getenv("PS2X_NATIVE_TEXTURE_PACK_TEST"); test && *test)
            {
                const std::string t = test;
                m_packNoBind = t == "nobind";
                if (t == "scale1")
                    maxSide = 1u;
                std::fprintf(stderr, "[gs] native texture pack: PS2X_NATIVE_TEXTURE_PACK_TEST=%s: TEST, %s\n", test,
                             m_packNoBind ? "replacements made but never drawn" : maxSide == 1u ? "replacements made at 1x" : "unknown value, ignored");
            }
            // Under AF (default): one read at the mip level the footprint picks, no taps (PC 12-08: the taps cost +27..50 % of
            // a real frame on a GTX 1650, the mips read +6..23 %). PS2X_NATIVE_TEXTURE_PACK_AF=taps: the nearest level with at
            // most AF / scale taps. PS2X_NATIVE_AF_COPY=0: level 0 without AF.
            const char *packAf = std::getenv("PS2X_NATIVE_TEXTURE_PACK_AF");
            m_packAfMips = !(packAf && std::strcmp(packAf, "taps") == 0);
            std::fprintf(stderr, "[gs] native texture pack: under anisotropic filtering %s\n",
                         m_afCopy == 0u ? "level 0, no filter (PS2X_NATIVE_AF_COPY=0)"
                         : m_packAfMips ? "one read at the footprint's mip level, no taps"
                                        : "the nearest mip level, at most AF / scale taps (PS2X_NATIVE_TEXTURE_PACK_AF=taps)");
            // Replacement scale at most the renderer's (default; PS2X_NATIVE_TEXTURE_PACK_SCALE_CAP=0 turns it off, test only).
            const char *cap = std::getenv("PS2X_NATIVE_TEXTURE_PACK_SCALE_CAP");
            const bool capOn = !(cap && *cap == '0');
            std::fprintf(stderr, "[gs] native texture pack: replacement scale cap %s\n", capOn ? (std::to_string(m_scale) + "x (the renderer's scale)").c_str()
                                                                                          : "off (PS2X_NATIVE_TEXTURE_PACK_SCALE_CAP=0: TEST)");
            // Replacements whose alpha is made for 0..255 scaled to the GS's 0..128 (texpack::stretchedAlpha); 0 = as stored, as before.
            const char *packAlpha = std::getenv("PS2X_NATIVE_TEXTURE_PACK_ALPHA");
            m_packAlpha = !(packAlpha && *packAlpha == '0');
            std::fprintf(stderr, "[gs] native texture pack: alpha %s (PS2X_NATIVE_TEXTURE_PACK_ALPHA)\n", m_packAlpha ? "from 0..255 files scaled to the game's range" : "as stored");
            if (m_pack->size())
                m_packWorker = std::make_unique<texpack::Worker>(static_cast<size_t>(512) << 20u, maxSide, capOn ? m_scale : 15u,
                                                                 m_device.textureLevelsSupported()); // levels: the AF copy path
            else
                m_pack.reset();
        }
        // PS2X_NATIVE_VRAM_LOG=1 (measurement only): device-local memory use (VK_EXT_memory_budget) every 30 fields, a line
        // with the peak every 300.
        if (const char *v = std::getenv("PS2X_NATIVE_VRAM_LOG"); v && *v == '1')
            m_vramLog = true;
        const char *rt = std::getenv("PS2X_NATIVE_RT_SCALE");
        m_rtScale = rt && *rt && *rt != '0' && m_scale > 1;
        if (m_rtScale)
            std::fprintf(stderr, "[gs] native rt scale: on at %ux (PS2X_NATIVE_RT_SCALE), budget %zu MB\n", m_scale, kScaledBudget >> 20u);
        const char *bloom = std::getenv("PS2X_NATIVE_BLOOM_1X");
        const bool bloomAsked = m_rtScale && bloom && *bloom && *bloom != '0';
        // The 1x texture of a target takes sample [S / 2, S / 2] of each block (gs_texels.hlsl): the GS pixel's own one at an
        // odd scale. At an even one that sample lies 0.5 / S pixels right and down, each stage of the chain added that and the
        // composite magnified it (the halo moved): there the texel is the mean of the block's 2x2 centre samples instead
        // (bloom-even, TargetTexels::mean: the GS pixel's centre), where the device has it (Vulkan); else the knob does
        // nothing there.
        m_bloomMean = bloomAsked && (m_scale & 1u) == 0u && m_device.texelsMeanSupported();
        m_bloom1x = bloomAsked && ((m_scale & 1u) != 0u || m_bloomMean);
        if (bloomAsked)
            std::fprintf(stderr, "[gs] native bloom 1x: %s at %ux (PS2X_NATIVE_BLOOM_1X%s)\n",
                         m_bloom1x ? "on" : "not used, an even scale has no centre sample,", m_scale,
                         m_bloomMean ? ", the mean of the 2x2 centre samples" : "");
        const char *grow = std::getenv("PS2X_NATIVE_GROW_KEEP");
        if (grow && *grow && *grow != '0')
        {
            m_growKeep = m_rtScale && m_device.targetCopySupported();
            std::fprintf(stderr, "[gs] native grow keep: %s (PS2X_NATIVE_GROW_KEEP%s)\n", m_growKeep ? "on" : "not used",
                         m_growKeep  ? ", a growing target keeps its pixels"
                         : m_rtScale ? ": the device has no target copy"
                                     : ": needs PS2X_NATIVE_RT_SCALE=1 and a scale above 1");
        }
        const char *cover = std::getenv("PS2X_NATIVE_SPRITE_COVER");
        if (cover && *cover && *cover != '0')
        {
            m_spriteCover = m_scale > 1u;
            const char *sparks = std::getenv("PS2X_NATIVE_COVER_SPARKS");
            m_coverSparks = sparks && *sparks == '1';
            const char *wide = std::getenv("PS2X_WIDESCREEN");
            m_wideView = m_scale > 1u && wide && ps2_widescreen::ratio(wide) > 0.0f;
            m_coverThin = m_spriteCover && wide && ps2_widescreen::ratio(wide) > 0.0f;
            m_ownLetters = m_spriteCover && wide && ps2_widescreen::ratio(wide) > ps2_widescreen::ratio("16:9");
            std::fprintf(stderr, "[gs] native sprite cover: %s at %ux (PS2X_NATIVE_SPRITE_COVER%s)\n", m_spriteCover ? "on" : "not used", m_scale,
                         m_spriteCover ? ", a sprite (or a flat triangle of an axis-aligned quad) draws the subpixels of the GS pixels it covers at 1x" : ": Scale 1 draws them already");
        }
    }

    void GSRenderer::syncCopyLevels()
    {
        if (m_afCopy == 3u && m_device.copySamplerTaps() < 2u)
            m_afCopy = 1u; // no anisotropic sampler on this card: by hand
        m_afCopyOn = m_upscaler && m_afCopy != 0u && m_anisotropy > 1u && m_device.textureLevelsSupported();
        if (m_upscaler)
            m_upscaler->setLevels(m_afCopyOn);
        if (m_upscaler && m_anisotropy > 1u && !m_afCopyLogged)
        {
            m_afCopyLogged = true;
            std::fprintf(stderr, "[gs] native anisotropic copy: %s (PS2X_NATIVE_AF_COPY%s)\n", m_afCopyOn ? (m_afCopy == 2u ? "nearest level" : m_afCopy == 3u ? "the card's sampler" : "two levels blended") : "off",
                         m_afCopyOn ? ", 3D draws filter the upscaled copy through its mip levels"
                         : m_afCopy == 0u ? "=0: those draws keep the 1x texture"
                                          : ": the device has no mip levels, those draws keep the 1x texture");
        }
    }

    void GSRenderer::switchTexUpscale(TexUpscaleMode mode)
    {
        settleMask(MaskSettings);
        if ((m_upscaler ? m_upscaler->mode() : TexUpscaleMode::Off) == mode)
            return;
        close(EndFrame);
        m_upWaiting.clear();
        m_upMotion.clear();
        m_upNotes.fill({});
        if (m_upscaler)
            m_upscaler->cancelAll();
        m_textures.clear();
        m_share.clear();
        m_entryLater.clear();
        m_maskSlot = {};
        m_packGpu.clear(); // the replacements go with their slots
        m_packNoRoom.clear();
        m_packBytesNow = 0;
        m_textureBytes = 0;
        m_upBytes = 0;
        m_textureUp = m_textureKeptUp = nullptr;
        m_texture = nullptr;
        m_haveState = false;
        setTexUpscale(mode, m_upSync);
        if (mode == TexUpscaleMode::Off)
            std::fprintf(stderr, "[gs] native tex upscale: off (settings panel)\n");
    }

    void GSRenderer::setTexUpscale(TexUpscaleMode mode, bool sync)
    {
        m_upscaler.reset();
        m_upSync = sync;
        if (mode == TexUpscaleMode::Off)
            return;
        // esrgan: the network's copies are kept at the play scale (2..4: the net's 4x output box-filtered down), the scale that
        // is also part of their key on disk.
        const uint32_t aiScale = std::clamp(m_scale, 2u, 4u);
        m_upscaler = std::make_unique<TexUpscaler>(mode, kUpHostBudget, aiScale);
        m_known.clear();
        m_knownGoing.clear();
        m_knownBytes = 0;
        m_titleOn = mode == TexUpscaleMode::Esrgan && titleTexOn() && m_scale > 1u;
        m_knownOn = m_titleOn || (mapCornerOn() && m_scale > 1u);
        if (m_titleOn)
            std::fprintf(stderr, "[tex-upscale] title screen through the network: on (PS2X_NATIVE_TITLE_ESRGAN), %ux\n", aiScale);
        m_entryBurst = false;
        if (m_entry)
            std::fprintf(stderr, "[tex-entry] on: PS2X_NATIVE_TEX_ENTRY=%s\n", std::getenv("PS2X_NATIVE_TEX_ENTRY") ? std::getenv("PS2X_NATIVE_TEX_ENTRY") : "all (default)");
        const char *lazy = std::getenv("PS2X_NATIVE_TEX_LAZY");
        m_upLazy = !(lazy && lazy[0] == '0');
        const char *afCopy = std::getenv("PS2X_NATIVE_AF_COPY");
        m_afCopy = !afCopy || !*afCopy ? 3u : afCopyMode(afCopy); // not set: the card's sampler
        syncCopyLevels();
        std::fprintf(stderr, "[gs] native tex upscale: %s (PS2X_NATIVE_TEX_UPSCALE%s%s), textures loaded into GS memory scaled 2x on a worker, "
                     "budget %zu MB\n", texUpscaleModeName(mode), texUpscaleHasXbrz() ? "" : "; xBRZ not built in: texels repeated",
                     sync ? "; each one waited for (PS2X_NATIVE_TEX_UPSCALE_SYNC)" : "", kUpBudget >> 20u);
        if (mode == TexUpscaleMode::Esrgan)
            std::fprintf(stderr, "[gs] native tex upscale: esrgan copies at %ux (play scale %u), class rule R1: median magnification x scale >= %.0f\n",
                         aiScale, m_scale, static_cast<double>(kUpMagRule));
    }

    namespace
    {
        bool b3Log()
        {
            static const bool on = [] { const char *v = std::getenv("PS2X_ESRGAN_B3_LOG"); return v && *v == '1'; }();
            return on;
        }
    }

    bool GSRenderer::knownCandidate(const GSDrawState &st) const
    {
        const GSTex0Reg &t = st.context.tex0;
        const uint32_t w = st.textureWidth, h = st.textureHeight, wms = static_cast<uint32_t>(st.context.clamp & 3u), wmt = static_cast<uint32_t>((st.context.clamp >> 2) & 3u);
        return m_knownOn && wms <= 1u && wmt <= 1u &&
               ((m_titleOn && t.psm == GS_PSM_T8 && titleSize(w, h)) ||
                (m_titleOn && portraitsOn() && t.psm == GS_PSM_T8 && t.tbw == (w == 256u ? 4u : 2u) && wms == 1u && wmt == 1u && titlePhoto(w, h, [&](uint32_t x, uint32_t y) { return m_memory.read(GS_PSM_T8, t.tbp0, t.tbw, x, y); })) ||
                (m_titleOn && portraitsOn() && t.psm == GS_PSM_T8 && t.tbw == (w == 256u ? 4u : 2u) && wms == 1u && wmt == 1u && placeCandidate(w, h, [&](uint32_t x, uint32_t y) { return m_memory.read(GS_PSM_T8, t.tbp0, t.tbw, x, y); })) ||
                (m_titleOn && t.psm == GS_PSM_T4 && t.tbw == (w == 256u ? 4u : 2u) && titleMenu(w, h, [&](uint32_t x, uint32_t y) { return m_memory.read(GS_PSM_T4, t.tbp0, t.tbw, x, y); })) ||
                // an enemy's picture: flat ones are fans, a model's small textures are strips
                (m_titleOn && portraitsOn() && t.psm == GS_PSM_T4 && t.tbw == 2u && w == kEnemySide && h == kEnemySide && st.prim.type == GS_PRIM_TRIFAN) ||
                // an item's: a flat strip that leaves the depth alone
                (m_titleOn && portraitsOn() && t.psm == GS_PSM_T4 && t.tbw == 2u && w == kItemSide && h == kItemSide && st.prim.type == GS_PRIM_TRISTRIP && wms == 1u && wmt == 1u && st.prim.abe &&
                 st.context.zbuf.zmask) ||
                (mapCornerOn() && wms == 0u && wmt == 0u && mapCornerSize(t.psm == GS_PSM_T4, t.psm == GS_PSM_T8, w, h)));
    }

    bool GSRenderer::knownBind(const GSDrawState &st, CachedTexture &slot, const std::vector<uint64_t> &key, const std::bitset<512> &pages, uint32_t partCount)
    {
        const GSTex0Reg &t = st.context.tex0;
        const uint32_t w = st.textureWidth, h = st.textureHeight, wms = static_cast<uint32_t>(st.context.clamp & 3u), wmt = static_cast<uint32_t>((st.context.clamp >> 2) & 3u);
        if (partCount || !slot.upHash || !knownCandidate(st))
            return false;
        const uint8_t wrap = static_cast<uint8_t>((wms == 0u ? kTexUpscaleWrapU : 0u) | (wmt == 0u ? kTexUpscaleWrapV : 0u));
        // The pages' bytes, the palette read through this TEX0 (key[8]) and how they are read.
        uint64_t id = slot.upHash;
        for (const uint64_t v : {key[8], static_cast<uint64_t>(w) << 32u | h, static_cast<uint64_t>(t.tbw) << 8u | wrap, static_cast<uint64_t>(t.tbp0 & 31u)})
            id = (id ^ v) * 0x9E3779B97F4A7C15ull, id ^= id >> 29u;
        KnownCopy &k = m_known[id];
        k.used = m_field;
        if (k.state == 0u && (pages & m_cpuStale).none())
        {
            const size_t bytes = pages.count() * kGsPageBytes;
            if (!m_upSync && m_upFieldPages != 0u && m_upFieldPages + bytes > kUpFieldPages)
                return false; // a later field
            TexUpscaleJob job;
            job.known = true;
            job.key = {~0ull, id};
            job.tex0 = t;
            job.texa = st.texa;
            job.width = w;
            job.height = h;
            job.wrap = wrap;
            job.pages = pages;
            job.bytes.resize(bytes);
            size_t at = 0;
            for (uint32_t page = 0; page < 512u; ++page)
                if (pages[page])
                {
                    std::memcpy(job.bytes.data() + at, m_memory.data() + static_cast<size_t>(page) * kGsPageBytes, kGsPageBytes);
                    at += kGsPageBytes;
                }
            job.clut = m_memory.clut();
            job.clutCbp = m_memory.clutCbp();
            if (!m_upscaler->submit(std::move(job)))
                return false;
            k.state = 2u;
            ++m_knownAsked;
            m_upFieldPages += bytes;
            if (m_upSync)
            {
                m_upscaler->waitIdle();
                upscaleTake();
                while (m_known[id].state == 4u)
                    knownUpload();
            }
        }
        const KnownCopy &c = m_known[id];
        if (c.state != 5u)
            return false;
        m_textureUp = c.texture.get();
        m_textureUpWrap = c.wrap;
        if (c.library)
            m_libraryField = m_field;
        ++m_knownDraws;
        return true;
    }

    bool GSRenderer::titleBlur(const GSDrawState &st) const
    {
        // Only in a picture of the title: one of the library's textures was drawn with its copy in this field or the one before (a picture's draws may lie on both sides of
        // the field's end). There it is this one pass: sprites with a 256 x 256 CT32 picture of block 14560 (half the size, softened), (Cs - Cd) x Ad + Cd, Ad from the depth.
        if (!m_libraryField || m_field > m_libraryField + 1u)
            return false;
        const GSContext &c = st.context;
        return st.prim.type == GS_PRIM_SPRITE && st.prim.tme && st.prim.abe && st.prim.fst && c.tex0.tbp0 == 14560u && c.tex0.psm == GS_PSM_CT32 && st.textureWidth == 256u && st.textureHeight == 256u &&
               (c.alpha & 0xFFu) == 0x54u;
    }

    void GSRenderer::knownTake(TexUpscaleResult &&r)
    {
        const auto it = m_known.find(r.key[1]);
        if (it == m_known.end() || it->second.state >= 4u)
            return;
        KnownCopy &k = it->second;
        k.state = r.known;
        if (r.known != 2u)
            return; // 1: not one of them, 3: later
        k.state = 3u;
        if (!r.texels)
            return;
        const bool levels = m_afCopyOn && r.levels > 1u && r.mips;
        const uint32_t w = r.width * r.scale, h = r.height * r.scale;
        k.texture = m_device.beginTextureLevels(w, h, levels ? r.levels : 1u);
        if (!k.texture)
            return; // no memory, or a device without it: today's texture
        k.wrap = static_cast<uint16_t>(r.wrap | (r.scale != 2u ? (r.scale & 15u) << 2u : 0u) | (r.ai ? kUpAi : 0u) | kUpPicture | (r.flatAlpha ? kUpFlatAlpha : 0u));
        k.bytes = (r.texels->size() + (levels ? r.mips->size() : 0u)) * 4u;
        k.copy = std::move(r);
        k.library = k.copy.library;
        k.level = k.row = 0u;
        k.at = 0u;
        k.state = 4u;
        m_knownBytes += k.bytes;
        m_knownPeak = std::max(m_knownPeak, m_knownBytes);
        m_knownGoing.push_back(it->first);
    }

    void GSRenderer::knownUpload()
    {
        constexpr size_t kKnownRows = 3u << 20u; // a field
        size_t left = kKnownRows;
        while (!m_knownGoing.empty() && left)
        {
            const auto it = m_known.find(m_knownGoing.front());
            if (it == m_known.end() || it->second.state != 4u)
            {
                m_knownGoing.erase(m_knownGoing.begin());
                continue;
            }
            KnownCopy &k = it->second;
            const uint32_t w = std::max(k.texture->width >> k.level, 1u), h = std::max(k.texture->height >> k.level, 1u);
            const uint32_t rows = std::min(h - k.row, std::max<uint32_t>(1u, static_cast<uint32_t>(left / (static_cast<size_t>(w) * 4u))));
            const uint32_t *from = (k.level ? k.copy.mips->data() + k.at : k.copy.texels->data()) + static_cast<size_t>(k.row) * w;
            if (!m_device.uploadRows(*k.texture, k.level, k.row, rows, from))
            {
                k.state = 3u;
                m_upRetired.push_back(std::move(k.texture));
                k.copy = {};
                m_knownBytes -= k.bytes;
                k.bytes = 0;
                continue;
            }
            left -= std::min(left, static_cast<size_t>(w) * rows * 4u);
            k.row += rows;
            if (k.row < h)
                continue;
            k.at += k.level ? static_cast<size_t>(w) * h : 0u;
            k.row = 0u;
            if (++k.level < k.texture->levels)
                continue;
            k.state = 5u;
            k.copy = {};
            m_knownGoing.erase(m_knownGoing.begin());
        }
    }

    void GSRenderer::knownEndField()
    {
        if (!m_knownOn || m_known.empty() || m_field == m_knownField)
            return;
        m_knownField = m_field;
        knownUpload();
        if (m_field % 60u)
            return;
        for (auto it = m_known.begin(); it != m_known.end();)
        {
            KnownCopy &k = it->second;
            if (m_field - k.used < 900u || k.state == 2u) // 15 s without a draw: the title is over
            {
                ++it;
                continue;
            }
            if (k.texture)
                m_upRetired.push_back(std::move(k.texture)); // kept draws may still read it
            m_knownBytes -= k.bytes;
            it = m_known.erase(it);
        }
    }

    void GSRenderer::upscaleHit(const GSDrawState &st, CachedTexture &slot, const std::vector<uint64_t> &key, const std::bitset<512> &pages,
                                uint32_t partCount)
    {
        // Ask for a copy (at most once per version), then bind the copy if one is there.
        // esrgan's picture candidate (32x32 PSMT4, CLAMP both ways) and its mark, read in ask() and kept on the slot below.
        const bool candidate = m_upscaler->mode() == TexUpscaleMode::Esrgan && st.context.tex0.psm == GS_PSM_T4 && st.textureWidth == 32u &&
                               st.textureHeight == 32u && (st.context.clamp & 3u) == 1u && ((st.context.clamp >> 2) & 3u) == 1u;
        const bool marked = candidate && !m_markKey.empty() && key == m_markKey && m_guestTick <= m_markTick + 1u;
        const bool esrgan = m_upscaler->mode() == TexUpscaleMode::Esrgan;
        const uint64_t place = esrgan ? upPlace(key) : 0u;
        m_texturePlace = place;
        const auto ask = [&] {
            if ((slot.upscaled && !slot.upStandIn) || slot.upState != 0u || slot.filled >= m_field) // a later field: not one uploaded each field
                return;
            // esrgan's lazy ask: a texture goes to the worker once a draw of its place would take the copy (asked at a later
            // hit); one drawn only at 1x (anisotropic 3D, REGION modes, HD text) costs no job. The item picture is asked at once.
            if (esrgan && !candidate && m_upLazy)
            {
                const auto motion = m_upMotion.find(place);
                if (motion == m_upMotion.end() || !motion->second.wanted)
                {
                    ++m_upLazyHeld;
                    return;
                }
            }
            const GSTex0Reg &t = st.context.tex0;
            const uint32_t w = st.textureWidth, h = st.textureHeight;
            const uint32_t wms = static_cast<uint32_t>(st.context.clamp & 3u), wmt = static_cast<uint32_t>((st.context.clamp >> 2) & 3u);
            // esrgan: only the camp menu's item picture goes through the network, and only once its draw matched the rect the
            // picture object published (markPicture) in this or the last field. A candidate (32x32 PSMT4, clamped) not marked
            // yet waits a few fields for its mark before it takes xbrz2, since the job is made once per version. A marked picture
            // is scaled even at an animated place (the list's pictures change in place as the cursor moves); every other texture
            // at an animated place is left as it is.
            constexpr uint32_t kPictureWait = 4u;
            if (slot.animated && !marked)
                return;
            m_picAnimated += slot.animated ? 1u : 0u;
            if (candidate && b3Log())
                std::fprintf(stderr, "[esrgan-b3] cand tbp %x marked %d animated %d tick %llu mtick %llu field %llu filled %llu same %d\n",
                             t.tbp0, marked, slot.animated ? 1 : 0, static_cast<unsigned long long>(m_guestTick),
                             static_cast<unsigned long long>(m_markTick), static_cast<unsigned long long>(m_field),
                             static_cast<unsigned long long>(slot.filled), key == m_markKey);
            if (candidate && !marked && m_field < slot.filled + kPictureWait)
                return;
            m_picWaitOut += candidate && !marked ? 1u : 0u;
            {
                // Not at this version: texels a draw made (a target's, or pages a draw wrote last), a size out of range. A palette in
                // the texture's pages needs no rule: a write there is a new version (the slot is filled again and its copy dropped).
                int skip = -1;
                if (partCount)
                    skip = 0;
                else if (w < kUpMinSize || h < kUpMinSize || w > kUpMaxSize || h > kUpMaxSize)
                    skip = 1;
                else
                {
                    for (uint32_t page = 0; page < 512u && skip < 0; ++page)
                        if (pages[page] && m_memory.pageBy(page) == GSMemory::ByGpu)
                            skip = 2;
                }
                if (skip >= 0)
                {
                    slot.upState = 2u;
                    ++m_upSkipped[skip];
                }
                // Not now: the CPU's copy of a page is older than the GPU's (a read-back is a GPU wait), a REGION mode (the copy is
                // not drawn there), this field's page copies used up.
                else if ((pages & m_cpuStale).none() && wms < 2u && wmt < 2u && m_bloomShape == kBloomNone)
                {
                    const size_t bytes = pages.count() * kGsPageBytes;
                    if (m_upSync || m_upFieldPages == 0u || m_upFieldPages + bytes <= ((m_entry & kTexEntryLimits) && m_entryBlack ? kEntryPages : kUpFieldPages))
                    {
                        TexUpscaleJob job;
                        job.key = key;
                        job.tag = slot.tag;
                        job.version = slot.upVersion;
                        job.tex0 = t;
                        job.texa = st.texa;
                        job.width = w;
                        job.height = h;
                        job.wrap = static_cast<uint8_t>((wms == 0u ? kTexUpscaleWrapU : 0u) | (wmt == 0u ? kTexUpscaleWrapV : 0u));
                        job.ai = marked;
                        // esrgan's class (not the picture or a picture candidate): the texel rules, memory, disk and the network
                        // run on the worker; here the magnification rule (R1) of the draws of this place since its texels changed.
                        job.esr = esrgan && !candidate && upMagPass(place, m_scale > 1u && t.psm == GS_PSM_T8 && t.tbw == 4u && w == 256u && h == 512u && wms == 1u && wmt == 1u);
                        m_picJobs += marked ? 1u : 0u;
                        if (job.ai && b3Log())
                            std::fprintf(stderr, "[esrgan-b3] ai job tbp %x tick %llu\n", t.tbp0, static_cast<unsigned long long>(m_guestTick));
                        job.pages = pages;
                        job.bytes.resize(bytes);
                        size_t at = 0;
                        for (uint32_t page = 0; page < 512u; ++page)
                            if (pages[page])
                            {
                                std::memcpy(job.bytes.data() + at, m_memory.data() + static_cast<size_t>(page) * kGsPageBytes, kGsPageBytes);
                                at += kGsPageBytes;
                            }
                        job.clut = m_memory.clut();
                        job.clutCbp = m_memory.clutCbp();
                        const uint64_t keyHash = upKeyHash(key);
                        if (m_upscaler->submit(std::move(job)))
                        {
                            slot.upState = 1u;
                            ++m_upAsked;
                            if (m_upAskField.size() > 8192u)
                                m_upAskField.clear();
                            const auto [ask, fresh] = m_upAskField.try_emplace(keyHash, m_field);
                            if (!fresh)
                            {
                                m_upReask2 += m_field - ask->second <= 2u ? 1u : 0u;
                                ask->second = m_field;
                            }
                            m_upFieldPages += bytes;
                            if (m_upSync)
                            {
                                m_upscaler->waitIdle();
                                upscaleTake();
                            }
                        }
                        else
                            ++m_upFull; // asked again on a later hit
                    }
                }
            }
        };
        if ((m_entry & kTexEntryShare) && !slot.upscaled && slot.upContent && slot.upState < 2u)
            entryBind(st, slot);
        ask();
        // A mark holds for the texture's version (the copy is made once per version): every draw of it takes the copy, also
        // in a field the picture object did not update, and one marked after its wait ran out (an xbrz2 copy).
        slot.upPicture = slot.upPicture || marked;
        if (slot.upscaled)
        {
            m_textureUp = slot.upscaled.get();
            m_textureUpWrap = static_cast<uint16_t>(slot.upWrap | (slot.upPicture ? kUpPicture : 0u) | (slot.upStandIn ? kUpStandIn : 0u));
        }
    }

    void GSRenderer::upDrop(CachedTexture &slot)
    {
        if (slot.upCopy)
            m_upBytes -= m_share.drop(slot.upCopy, m_field, m_upRetired);
        else if (slot.upscaled)
        {
            m_upBytes -= slot.upBytes;
            m_upRetired.push_back(std::move(slot.upscaled)); // kept draws may still read it
        }
        slot.upscaled.reset();
        slot.upBytes = 0;
        slot.upStandIn = false;
    }

    // sharpentry-1226: new texels in the slot. Not the item picture (it waits for its mark) nor a place that changes all the time.
    void GSRenderer::entryFilled(const GSDrawState &st, CachedTexture &slot, const std::vector<uint64_t> &key)
    {
        slot.upContent = 0;
        const uint32_t w = st.textureWidth, h = st.textureHeight;
        if (!m_entry || !slot.upHash || slot.animated || m_upscaler->mode() != TexUpscaleMode::Esrgan || w < kUpMinSize || h < kUpMinSize || w > kUpMaxSize ||
            h > kUpMaxSize || (st.context.tex0.psm == GS_PSM_T4 && w == 32u && h == 32u))
            return;
        if (m_entry & kTexEntryShare)
        {
            const auto t0 = std::chrono::steady_clock::now();
            slot.upContent = texContentKey(m_memory, st.context.tex0, st.texa, w, h);
            m_entryKeyUs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
            ++m_entryKeys;
            if (slot.upContent && entryBind(st, slot))
            {
                m_textureUp = slot.upscaled.get();
                m_textureUpWrap = static_cast<uint16_t>(slot.upWrap | kUpStandIn);
            }
        }
        if ((m_entry & kTexEntryAsk) && m_entryBlack && m_entryLater.size() < 256u)
            m_entryLater.push_back({key, st, m_memory.clut(), m_memory.clutCbp()});
    }

    // The copy made of the same texels at another address, if there is one. It stands in until this slot's own answer comes: which kind of
    // copy (the network's or not) is decided for its place, as without it.
    bool GSRenderer::entryBind(const GSDrawState &st, CachedTexture &slot)
    {
        const uint32_t wms = static_cast<uint32_t>(st.context.clamp & 3u), wmt = static_cast<uint32_t>((st.context.clamp >> 2) & 3u);
        if (wms > 1u || wmt > 1u || m_bloomShape != kBloomNone)
            return false;
        const auto copy = m_share.find(m_share.key(slot.upContent, static_cast<uint8_t>((wms == 0u ? kTexUpscaleWrapU : 0u) | (wmt == 0u ? kTexUpscaleWrapV : 0u))));
        if (!copy)
            return false;
        m_share.hold(copy);
        slot.upscaled = copy->texture;
        slot.upBytes = copy->bytes;
        slot.upWrap = copy->word;
        slot.upCopy = copy;
        slot.upStandIn = true;
        ++m_shareBound;
        return true;
    }

    // trim(), a new field begun: what the black picture filled is asked for now that its draws are measured (R1), with its own CLUT.
    void GSRenderer::entryEndField()
    {
        if (!m_entry)
            return;
        const auto t0 = std::chrono::steady_clock::now();
        const bool black = m_entryBlack != 0u;
        m_entryBlackFields += black ? 1u : 0u;
        if (m_upscaler && black && !m_entryLater.empty())
        {
            const auto clut = m_memory.clut();
            const auto cbp = m_memory.clutCbp();
            const uint32_t bloom = m_bloomShape;
            m_bloomShape = kBloomNone;
            const uint64_t asked = m_upAsked;
            for (const EntryAsk &a : m_entryLater)
            {
                const auto it = m_textures.find(a.key);
                if (it == m_textures.end() || it->second.partCount || it->second.upState != 0u || it->second.version != m_memory.version(it->second.pages))
                    continue;
                m_memory.setClut(a.clut, a.clutCbp);
                upscaleHit(a.st, it->second, a.key, it->second.pages, 0u);
            }
            m_entryAsked += m_upAsked - asked;
            m_memory.setClut(clut, cbp);
            m_bloomShape = bloom;
            m_textureUp = nullptr;
            m_textureUpWrap = 0u;
            m_texturePlace = 0u;
        }
        m_entryLater.clear();
        m_upBytes -= m_share.trim(kEntryIdle, m_upRetired);
        m_shareIdlePeak = std::max(m_shareIdlePeak, m_share.idle());
        if (m_entryDrawn && m_entryBlack)
            --m_entryBlack;
        m_entryDrawn = false;
        entryBlackNow().store(m_entryBlack != 0u, std::memory_order_relaxed);
        if (const bool burst = (m_entry & kTexEntryWorkers) && m_entryBlack; m_upscaler && burst != m_entryBurst)
            m_upscaler->setBurst(m_entryBurst = burst);
        const uint64_t us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
        m_entryUs += us;
        m_entryMaxUs = std::max(m_entryMaxUs, us);
    }

    // setHdIcons: an icon texture is known by its content: the PSMT4 index map read as the draw reads it, packed as the game
    // uploads it (runtime/ps2_button_icons.h) and hashed like the swap hashes uploads. The game's PS icons, our Xbox art and
    // our key caps with the labels shown are told apart; the art takes its colours from the texture's own CLUT.
    void GSRenderer::hdIconCheck(const GSDrawState &st, CachedTexture &slot, const std::bitset<512> &pages, uint32_t partCount)
    {
        namespace bi = ps2x::btnicons;
        if (slot.hdState == 0u)
        {
            const GSTex0Reg &t = st.context.tex0;
            const uint32_t w = st.textureWidth, h = st.textureHeight;
            const bi::Table *table = bi::g_table.load(std::memory_order_acquire);
            bool gpu = false;
            for (uint32_t page = 0; page < 512u && !gpu; ++page)
                gpu = pages[page] && m_memory.pageBy(page) == GSMemory::ByGpu;
            if (m_scale < 2u || partCount || gpu || t.psm != GS_PSM_T4 || !((w == 64u && (h == 32u || h == 64u)) || (w == 128u && h == 64u && t.tbw == 2u)) || !table)
                slot.hdState = 1u;
            else if ((pages & m_cpuStale).any())
                ++m_hdIconStale; // GS memory's CPU copy is older: checked at a later hit
            else
            {
                slot.hdState = 1u;
                ++m_hdIconChecked;
                if (w == 128u) // the menu's direction pad, the marks on the World Map page
                {
                    std::array<uint8_t, 128u * 64u> map;
                    for (uint32_t y = 0; y < h; ++y)
                        for (uint32_t x = 0; x < w; ++x)
                            map[static_cast<size_t>(y) * w + x] = static_cast<uint8_t>(m_memory.read(GS_PSM_T4, t.tbp0, t.tbw, x, y) & 0xFu);
                    const uint64_t hash = bi::hash(map.data(), static_cast<uint32_t>(map.size()));
                    if (hash != kDpadHash && hash != kMapMarksHash)
                        return;
                    uint32_t palette[16];
                    for (uint32_t i = 0; i < 16u; ++i)
                        palette[i] = m_memory.clutEntry(st.texa, i, t);
                    const uint32_t s = hash == kMapMarksHash ? 4u : std::min(m_scale, 8u);
                    // Kept: the game takes the sheets out of GS memory with every page it opens, and painting one costs milliseconds of this thread.
                    auto kept = std::find_if(m_hdSheets.begin(), m_hdSheets.end(), [&](const HdSheet &k) { return k.hash == hash && k.scale == s && std::equal(palette, palette + 16, k.palette.begin()); });
                    if (kept == m_hdSheets.end())
                    {
                        if (m_hdSheets.size() >= 8u) // the pad and the marks' five palettes
                            m_hdSheets.erase(m_hdSheets.begin());
                        HdSheet sheet;
                        sheet.hash = hash;
                        sheet.scale = s;
                        std::copy_n(palette, 16, sheet.palette.begin());
                        if (hash == kMapMarksHash)
                            paintMapMarks(map.data(), palette, sheet.texels);
                        else
                            paintHdDpad(s, palette, sheet.texels);
                        m_hdSheets.push_back(std::move(sheet));
                        kept = m_hdSheets.end() - 1;
                    }
                    const std::vector<uint32_t> &texels = kept->texels;
                    if (auto texture = m_device.createTexture(w * s, h * s, texels.data(), false))
                    {
                        slot.hdIcon = std::move(texture);
                        slot.hdScale = static_cast<uint8_t>(s);
                        slot.hdState = 2u;
                        ++m_hdIconMade[0];
                        m_textureUp = slot.hdIcon.get();
                        m_textureUpWrap = static_cast<uint16_t>(kUpHdIcon | kUpButton | (slot.hdScale << 2u));
                    }
                    else
                        ++m_hdIconFailed;
                    return;
                }
                std::array<uint32_t, 12> labels{};
                if (bi::g_labelsReady.load(std::memory_order_acquire))
                    for (size_t b = 0; b < labels.size(); ++b)
                        labels[b] = bi::g_keyLabels[b].load(std::memory_order_relaxed);
                if (m_hdIconTable != table || labels != m_hdIconLabels)
                {
                    m_hdIconTable = table;
                    m_hdIconLabels = labels;
                    m_hdIconHashes.clear();
                    for (uint32_t i = 0; i < table->count; ++i)
                    {
                        const bi::Icon &icon = table->icons[i];
                        const uint8_t b = static_cast<uint8_t>(icon.button);
                        if (b >= labels.size())
                            continue;
                        m_hdIconHashes.push_back({icon.hash, b, 0u});
                        const std::vector<uint8_t> xbox = bi::uploadBytes(bi::indexMap(*table, icon, bi::Xbox, {}), icon.width, icon.height);
                        m_hdIconHashes.push_back({bi::hash(xbox.data(), static_cast<uint32_t>(xbox.size())), b, 1u});
                        char buf[4];
                        const std::string_view label = bi::label(labels[b], buf);
                        if (!label.empty())
                        {
                            const std::vector<uint8_t> key = bi::uploadBytes(bi::indexMap(*table, icon, bi::Keyboard, label), icon.width, icon.height);
                            m_hdIconHashes.push_back({bi::hash(key.data(), static_cast<uint32_t>(key.size())), b, 2u});
                        }
                    }
                }
                std::vector<uint8_t> map(static_cast<size_t>(w) * h);
                for (uint32_t y = 0; y < h; ++y)
                    for (uint32_t x = 0; x < w; ++x)
                        map[static_cast<size_t>(y) * w + x] = static_cast<uint8_t>(m_memory.read(GS_PSM_T4, t.tbp0, t.tbw, x, y) & 0xFu);
                const std::vector<uint8_t> bytes = bi::uploadBytes(map, w, h);
                const uint64_t hash = bi::hash(bytes.data(), static_cast<uint32_t>(bytes.size()));
                const auto found = std::find_if(m_hdIconHashes.begin(), m_hdIconHashes.end(), [&](const HdIconHash &e) { return e.hash == hash; });
                if (found != m_hdIconHashes.end())
                {
                    uint32_t palette[16];
                    for (uint32_t i = 0; i < 16u; ++i)
                        palette[i] = m_memory.clutEntry(st.texa, i, t);
                    char buf[4];
                    const std::string_view label = found->set == 2u ? bi::label(labels[found->button], buf) : std::string_view{};
                    const uint32_t s = std::min(m_scale, 8u);
                    std::vector<uint32_t> texels;
                    std::unique_ptr<Texture> texture;
                    if (paintHdIcon(found->button, static_cast<HdIconSet>(found->set), label, w, h, s, palette, texels))
                        texture = m_device.createTexture(w * s, h * s, texels.data(), false);
                    if (!texture)
                        ++m_hdIconFailed; // the 1x texture stays
                    else
                    {
                        slot.hdIcon = std::move(texture);
                        slot.hdScale = static_cast<uint8_t>(s);
                        slot.hdState = 2u;
                        ++m_hdIconMade[found->set];
                    }
                }
            }
        }
        if (slot.hdIcon)
        {
            m_textureUp = slot.hdIcon.get();
            m_textureUpWrap = static_cast<uint16_t>(kUpHdIcon | kUpButton | (slot.hdScale << 2u));
        }
    }

    bool GSRenderer::barPicture(const GSPrimitiveBatch &batch, float ox, float oy, float (&corner)[3][4])
    {
        // The outline is drawn where the game has it, as the colour below it is: moved to whole pixels (sprite cover) a short bar loses its right end.
        // The game lays the strokes over the outline, a little lower or higher from page to page: at its own size nobody sees that, in sharp lines they cut
        // the outline into dashes and hang out below it. Here they fill its inside: rows 2 to 6 of the outline's 8, and one texel in from its ends.
        const HdFont::Bar bar = m_font && batch.vertexCount == 3u && (m_textureUpWrap & kUpFont) != 0u ? HdFont::bar(*m_font) : HdFont::NoBar;
        if (bar == HdFont::NoBar)
            return false;
        const GSDrawState &st = batch.state;
        const float height = static_cast<float>(HdFont::height(st.context.tex0)), q = st.prim.fst ? 16.0f * height : batch.vertices[0].q;
        float x[3], y[3], v[3];
        for (int i = 0; i < 3; ++i)
        {
            const GSVertex &p = batch.vertices[i];
            if (!st.prim.fst && (p.q != q || q == 0.0f))
                return false;
            x[i] = p.x - ox;
            y[i] = p.y - oy;
            v[i] = (st.prim.fst ? static_cast<float>(p.v) : p.t) / q * height;
        }
        const auto [x0, x1] = std::minmax({x[0], x[1], x[2]});
        const auto [y0, y1] = std::minmax({y[0], y[1], y[2]});
        for (int i = 0; i < 3; ++i)
            if ((x[i] != x0 && x[i] != x1) || (y[i] != y0 && y[i] != y1))
                return false; // not upright
        const float rows = std::max({v[0], v[1], v[2]});
        if (bar != HdFont::BarStrokes)
        {
            // Below three ends' length the game squeezes the ends, their line (one texel of 8) with them until no pixel is left of it. It stays about as wide as the
            // lines are thick, and at least one pixel; the end reaches further in for it, never past the bar's three thirds, and leaves a pixel of the fill if it can.
            const float width = x1 - x0, own = width / 8.0f, pixel = 1.0f / static_cast<float>(m_scale), wanted = 0.85f * (y1 - y0) / std::max(rows, 1.0f);
            const bool squeezed = bar == HdFont::BarEnd && rows > 7.5f && own < 0.95f * wanted;
            const float line = squeezed ? std::max({own, pixel, std::min(wanted, (3.0f * width - pixel) * 0.5f)}) : own;
            const BarPiece &last = m_barPieces[(m_barNext + 127u) % 128u];
            if (last.x0 != x0 || last.y0 != y0 || last.x1 != x1 || last.y1 != y1 || last.field != m_field) // not its other half
                m_barPieces[m_barNext++ % 128u] = {x0, y0, x1, y1, rows, line, m_field};
            for (int i = 0; i < 3; ++i)
            {
                const GSVertex &p = batch.vertices[i];
                corner[i][0] = x[i];
                corner[i][1] = st.prim.fst ? static_cast<float>(p.u) : p.s;
                corner[i][2] = y[i];
                corner[i][3] = st.prim.fst ? static_cast<float>(p.v) : p.t;
            }
            if (squeezed)
            {
                const auto s = [&](int i) { return corner[i][1]; };
                const int a = x[1] != x[0] ? 1 : 2, outer = s(a) < s(0) ? a : 0, inner = outer == a ? 0 : a; // the line is at the picture's left
                const float from = x[outer], way = x[inner] > from ? 1.0f : -1.0f, reach = std::min(std::max(width, line), 3.0f * width);
                const float s0 = s(outer), s1 = s0 + (s(inner) - s0) * std::min(reach / (8.0f * line), 1.0f);
                for (int i = 0; i < 3; ++i)
                {
                    const bool in = x[i] != from;
                    corner[i][0] = in ? from + way * reach : from;
                    corner[i][1] = in ? s1 : s0;
                }
            }
            return true;
        }
        const auto closeTo = [](float a, float b) { return std::fabs(a - b) < 0.3f; };
        for (uint32_t n = 1; n <= 128u; ++n)
        {
            const BarPiece &p = m_barPieces[(m_barNext + 128u - n) % 128u];
            if (p.field + 1u < m_field || p.rows < 3.0f)
                break; // an older picture's, or none
            if (!closeTo(p.x0, x0) || !(p.y1 > y0 && p.y0 < y1) || x1 <= x0)
                continue; // not its left end
            const float row = (p.y1 - p.y0) / p.rows, line = std::min(p.line, (x1 - x0) / 2.0f), inside = std::min(p.rows, 6.0f) - 2.0f;
            for (int i = 0; i < 3; ++i)
            {
                const GSVertex &v0 = batch.vertices[i];
                const bool right = x[i] == x1, bottom = y[i] == y1;
                // s goes on as the game has it.
                int other = i;
                for (int k = 0; k < 3; ++k)
                    other = x[k] != x[i] ? k : other;
                const float s = st.prim.fst ? static_cast<float>(v0.u) : v0.s, so = st.prim.fst ? static_cast<float>(batch.vertices[other].u) : batch.vertices[other].s;
                corner[i][0] = right ? x1 - line : x0 + line;
                corner[i][1] = s + (so - s) * line / (x1 - x0);
                corner[i][2] = p.y0 + row * (bottom ? 2.0f + inside : 2.0f);
                corner[i][3] = (bottom ? 3.0f + inside : 3.0f) / height * q; // the middle of the strokes' picture
            }
            return true;
        }
        return false;
    }

    // The string of the paper tag (the camp menu's Items and World Map pages and others) runs off the left of the 4:3 picture. In the wide view that place lies inside the picture and
    // the string ended there. Its two threads leave the tag's picture straight, so the picture's first column goes on to the screen's own edge.
    bool GSRenderer::tagString(const GSPrimitiveBatch &batch, float ox, float oy, float (&corner)[6][4]) const
    {
        const GSDrawState &st = batch.state;
        const GSContext &c = st.context;
        const GSTex0Reg &tex = c.tex0;
        if (!m_wideView || !m_hdFont || m_scale < 2u || batch.vertexCount != 3 || !st.prim.tme || !st.prim.abe || !tex.tcc || tex.psm != GS_PSM_T4 || tex.tw != 6u || tex.th != 5u || tex.tbw != 2u ||
            c.frame.fbw != 8u)
            return false;
        float x[3], y[3], s[3], t[3];
        for (int i = 0; i < 3; ++i)
        {
            const GSVertex &v = batch.vertices[i];
            if (!st.prim.fst && v.q != 1.0f && (v.q == 0.0f || v.q != batch.vertices[0].q))
                return false;
            x[i] = v.x - ox;
            y[i] = v.y - oy;
            s[i] = st.prim.fst ? static_cast<float>(v.u) : v.s;
            t[i] = st.prim.fst ? static_cast<float>(v.v) : v.t;
        }
        const float x0 = std::min({x[0], x[1], x[2]});
        int a = -1, b = -1; // the half with the picture's whole left side
        for (int i = 0; i < 3; ++i)
            if (x[i] == x0)
                (a < 0 ? a : b) = i;
        if (b < 0 || x0 <= 0.5f || x0 > 256.0f || s[a] != 0.0f || s[b] != 0.0f || y[a] == y[b] || x[3 - a - b] == x0)
            return false;
        if (y[a] > y[b])
            std::swap(a, b);
        // Its texels, read last: the two threads at the left side and nothing beside them, the hole's ring, the leather.
        static constexpr uint8_t kTexels[][3] = {{0, 10, 0}, {0, 11, 15}, {0, 14, 15}, {0, 15, 0}, {0, 23, 0}, {0, 24, 15}, {0, 26, 15}, {0, 27, 0}, {11, 9, 0}, {13, 9, 15}, {24, 12, 10}, {27, 16, 6}, {16, 0, 3}, {39, 31, 2}, {63, 5, 0}};
        for (const auto &e : kTexels)
            if ((m_memory.read(GS_PSM_T4, tex.tbp0, tex.tbw, e[0], e[1]) & 15u) != e[2])
                return false;
        const double k = (static_cast<double>(t[b]) - t[a]) / (static_cast<double>(y[b]) - y[a]);
        const auto whole = [&](float e) { return m_spriteCover ? std::ceil(static_cast<double>(e)) - 0.5 : static_cast<double>(e); }; // as the tag itself
        const float right = static_cast<float>(whole(x0)), top = static_cast<float>(whole(y[a])), bottom = static_cast<float>(whole(y[b]));
        const float half = st.prim.fst ? 8.0f : 0.5f / 64.0f * batch.vertices[0].q; // the middle of the first column
        static constexpr uint8_t kCorner[6] = {0, 1, 2, 2, 1, 3};
        for (int i = 0; i < 6; ++i)
        {
            const float at = kCorner[i] & 2u ? bottom : top;
            corner[i][0] = kCorner[i] & 1u ? right : -1.0f;
            corner[i][1] = half;
            corner[i][2] = at;
            corner[i][3] = static_cast<float>(t[a] + k * (at - y[a]));
        }
        return true;
    }

    int GSRenderer::slantedPicture(const GSPrimitiveBatch &batch, float ox, float oy, float (&corner)[15][4], bool (&clear)[15]) const
    {
        const GSDrawState &st = batch.state;
        const GSContext &c = st.context;
        const GSTex0Reg &tex = c.tex0;
        const bool photo = tex.psm == GS_PSM_T8 && tex.tw == 7u && tex.th == 7u, tape = tex.psm == GS_PSM_T4 && tex.tw == 4u && tex.th == 5u;
        const bool large = tex.psm == GS_PSM_T8 && tex.tw == 8u && tex.th == 9u; // the Status page's
        if (!m_hdFont || m_scale < 2u || m_lineQuad || !(photo || tape || large) || !st.prim.tme || st.prim.fst || !st.prim.abe || !tex.tcc || tex.tfx != 0u || tex.tbw != (large ? 4u : 2u) || (c.clamp & 15u) != 5u ||
            (c.alpha & 0xFFu) != 0x44u)
            return 0;
        const GSVertex(&v)[3] = {batch.vertices[0], batch.vertices[1], batch.vertices[2]};
        const auto colour = [&](int i) { return v[i].r == v[2].r && v[i].g == v[2].g && v[i].b == v[2].b && v[i].a == v[2].a; };
        const float q = v[0].q;
        const bool place = photo && q != 0.0f && std::max({v[0].s, v[1].s, v[2].s}) / q > 0.9f; // the World Map page's: the whole width, 96 rows
        const float right = (large ? 256.0f : place ? 128.0f : photo ? 104.0f : 16.0f) / static_cast<float>(1u << tex.tw), bottom = (large ? 320.0f : place ? 96.0f : photo ? 80.0f : 24.0f) / static_cast<float>(1u << tex.th);
        if (q == 0.0f || v[1].q != q || v[2].q != q || (st.prim.iip && !(colour(0) && colour(1))))
            return 0;
        // Which corner of the picture each vertex is: bit 0 right, bit 1 bottom.
        int at[4] = {-1, -1, -1, -1};
        for (int i = 0; i < 3; ++i)
        {
            const float s = v[i].s / q / right, t = v[i].t / q / bottom;
            const int x = std::fabs(s) < 0.002f ? 0 : std::fabs(s - 1.0f) < 0.002f ? 1 : -1, y = std::fabs(t) < 0.002f ? 0 : std::fabs(t - 1.0f) < 0.002f ? 2 : -1;
            if (x < 0 || y < 0 || at[x + y] >= 0)
                return 0;
            at[x + y] = i;
        }
        const int own = (at[0] < 0 ? 0 : at[1] < 0 ? 1 : at[2] < 0 ? 2 : 3) ^ 3; // the corner between this half's two edges: across from the one it lacks
        const GSVertex &o = v[at[own]], &a = v[at[own ^ 1]], &b = v[at[own ^ 2]];
        const float ax = a.x - o.x, ay = a.y - o.y, bx = b.x - o.x, by = b.y - o.y, area = std::fabs(ax * by - ay * bx), la = std::hypot(ax, ay), lb = std::hypot(bx, by);
        if ((ax == 0.0f || ay == 0.0f) && (bx == 0.0f || by == 0.0f))
            return 0; // upright: covered as every other
        const float half = 0.5f / static_cast<float>(m_scale), da = half * lb / std::max(area, 1.0e-6f), db = half * la / std::max(area, 1.0e-6f); // half a target pixel, as a part of each side
        if (!(da < 0.1f && db < 0.1f))
            return 0;
        const float spot[6][2] = {{da, db}, {1.0f - da, db}, {da, 1.0f - db}, {-da, -db}, {1.0f + da, -db}, {-da, 1.0f + db}}; // inside, then outside; along the first edge, along the second
        static constexpr uint8_t kOrder[15] = {0, 1, 2, 3, 4, 1, 3, 1, 0, 3, 5, 2, 3, 2, 0};
        for (int i = 0; i < 15; ++i)
        {
            const float *p = spot[kOrder[i]], s = std::clamp(p[0], 0.0f, 1.0f), t = std::clamp(p[1], 0.0f, 1.0f); // nothing is read past the picture
            corner[i][0] = o.x - ox + p[0] * ax + p[1] * bx;
            corner[i][1] = o.s + s * (a.s - o.s) + t * (b.s - o.s);
            corner[i][2] = o.y - oy + p[0] * ay + p[1] * by;
            corner[i][3] = o.t + s * (a.t - o.t) + t * (b.t - o.t);
            clear[i] = kOrder[i] >= 3u;
        }
        return 15;
    }

    uint32_t GSRenderer::fontWanted(const GSPrimitiveBatch &batch)
    {
        m_fontPiece = 0u;
        const GSDrawState &st = batch.state;
        if (m_scale < 2u || !st.prim.tme || !st.linearFilter || batch.vertexCount < 2u || batch.vertexCount > 3u || !HdFont::candidate(st.context.tex0))
            return 0u;
        if (st.prim.abe && (st.context.alpha & 0xFFu) == 0x48u)
            return 0u; // added on top: the soft light behind a word ("OVER LIMIT"), a stretched copy of it
        float x[3] = {}, y[3] = {}, u[3] = {}, v[3] = {};
        for (uint32_t i = 0; i < batch.vertexCount; ++i)
        {
            const GSVertex &p = batch.vertices[i];
            x[i] = p.x;
            y[i] = p.y;
            if (st.prim.fst)
                u[i] = p.u / 16.0f, v[i] = p.v / 16.0f;
            else if (p.q != 0.0f)
                u[i] = p.s / p.q * static_cast<float>(HdFont::width(st.context.tex0)), v[i] = p.t / p.q * static_cast<float>(HdFont::height(st.context.tex0));
            else
                return 0u;
        }
        const HdFont::Sheet sheet = HdFont::sheet(st.context.tex0);
        const uint32_t whole = HdFont::menuSize(st.context.tex0) ? HdFont::whole(x, y, u, v, batch.vertexCount, m_scale, HdFont::width(st.context.tex0), HdFont::height(st.context.tex0)) : 0u;
        if (HdFont::menuSize(st.context.tex0))
            m_fontPiece = HdFont::piece(u, v, batch.vertexCount, HdFont::width(st.context.tex0), HdFont::height(st.context.tex0));
        if (sheet == HdFont::Menu)
            return HdFont::text(0u, whole);
        const uint32_t want = HdFont::wanted(sheet, x, y, u, v, batch.vertexCount, m_scale, HdFont::width(st.context.tex0));
        if (sheet != HdFont::Box)
            return HdFont::text(want, whole);
        uint32_t letter = HdFont::wanted(HdFont::Text, x, y, u, v, batch.vertexCount, m_scale);
        if (!letter)
            letter = HdFont::wanted(HdFont::Print, x, y, u, v, batch.vertexCount, m_scale);
        if (HdFont::part(want) == HdFont::StatusIcon && (m_battleField == 0u || m_battleField + 2u <= m_field))
            return HdFont::text(0u, letter); // no status icon: the battle display was not drawn in this field or the one before
        return HdFont::text(want, letter);
    }

    // The game's drawn letters (gs_hd_font.h): known in the texture's indices as GS memory holds them, one cell at a time. The draw takes the
    // picture of the size it wants; a letter that is not known, and every other texel, stays the game's. A texture pack goes before it.
    void GSRenderer::hdFontCheck(const GSDrawState &st, CachedTexture &slot, const std::bitset<512> &pages, uint32_t partCount)
    {
        m_font = nullptr;
        m_fontScale = 0u;
        const GSTex0Reg &t = st.context.tex0;
        if (m_scale < 2u || slot.hdIcon || !HdFont::candidate(t)) // setHdIcons' art goes before the menu's button pictures
            return;
        if (slot.fontState == 0u)
        {
            // The whole sheet is read, not only what this draw's clamp lets through.
            const std::bitset<512> read = pages | HdFont::pages(t);
            bool gpu = partCount != 0u;
            for (uint32_t page = 0; page < 512u && !gpu; ++page)
                gpu = read[page] && m_memory.pageBy(page) == GSMemory::ByGpu;
            if (gpu)
                slot.fontState = 1u;
            else if ((read & m_cpuStale).any() && !texpack::cpuCurrent(m_memory.validWords(), read & m_cpuStale, t, 0u))
            {
                ++m_fontStale; // GS memory's CPU copy is older: looked up at a later hit
                m_fontOld += (m_fontWant & 0xFF00u) != 0u && m_fontWant >> 24u != 0xFFu;
            }
            else
            {
                uint32_t palette[16];
                for (uint32_t i = 0; i < 16u; ++i)
                    palette[i] = m_memory.clutEntry(st.texa, i, t);
                slot.font = m_hdFont->find(m_memory, t, palette, m_field);
                slot.fontState = slot.font ? 2u : 1u;
            }
        }
        if (slot.fontState != 2u)
            return;
        m_font = slot.font;
        m_fontScale = HdFont::has(*slot.font, m_fontWant);
        if (!m_fontScale)
            return;
        uint32_t scale = m_fontScale & HdFont::kScaleBits;
        const Texture *picture = m_hdFont->picture(slot.font, scale, m_field);
        if (!picture)
        {
            ++m_fontLater;
            m_fontOld += HdFont::dialogue(*slot.font);
            return;
        }
        m_fontKind = HdFont::kind(*slot.font, m_fontWant);
        m_textureUp = picture;
        m_textureUpWrap = static_cast<uint16_t>(kUpHdIcon | kUpFont | (scale << 2u) | ((m_fontScale & HdFont::kClampU) != 0u ? kTexUpscaleWrapU : 0u) | ((m_fontScale & HdFont::kClampV) != 0u ? kTexUpscaleWrapV : 0u)); // here: clamped
    }

    void GSRenderer::noteUi(const GSDrawState &st, bool vertices, bool fromTarget, bool perspective)
    {
        const GSContext &c = st.context;
        if (c.frame.fbp >= m_uiCells.size() || c.frame.fbw < 8u) // a smaller one: a helper picture of the glow, never shown
            return;
        UiCells &cells = m_uiCells[c.frame.fbp];
        if (cells.shown)
            cells = {};
        const double cw = static_cast<double>(m_width) / 32.0, ch = 16.0;
        if (fromTarget && st.prim.tme && c.tex0.tbp0 % 32u == 0u && c.tex0.tbp0 / 32u < m_uiCells.size() && c.tex0.tbp0 / 32u != c.frame.fbp && c.tex0.tbw == c.frame.fbw &&
            m_box[2] - m_box[0] >= static_cast<int32_t>(m_width) * 9 / 10) // the whole picture drawn into another buffer: its text goes along
        {
            const UiCells &from = m_uiCells[c.tex0.tbp0 / 32u];
            for (size_t y = 0; y < cells.rows.size(); ++y)
                cells.rows[y] |= from.rows[y];
            return;
        }
        // The game draws text, menus and HUD on the camera's near plane: one Q, 1 / its distance (150 in towns, 100 in battles, 500 on the world
        // map), where the scene is cut off. Nearly all have the nearest depth too; the world map's small map has a depth of its own and is known
        // by that Q. Glows, smoke and the like are further away, and are smoothed.
        if (perspective || fromTarget || !vertices || (c.frame.fbmsk & 0xFFFFFFu) == 0xFFFFFFu) // alpha alone (the depth of field's mask): nothing to see
            return;
        const bool own = st.prim.tme && !st.prim.fst && !m_ownIssue; // else the vertices carry a Q of 1 made here, not the game's
        for (const UiTri &t : m_uiTris)
        {
            if (t.z >= m_zMax - 1.0f)
                m_uiQ = own ? t.q : m_uiQ;
            else if (!own || !(m_uiQ > 0.0f) || !(std::fabs(t.q - m_uiQ) <= t.q * 1e-5f))
                continue;
            const double x0 = t.x0, x1 = t.x1, y0 = static_cast<double>(t.y0) - m_yOffset, y1 = static_cast<double>(t.y1) - m_yOffset;
            if (!(x1 >= 0.0) || !(y1 >= 0.0) || !(x0 < m_width) || !(y0 < 448.0) || ((x1 - x0) >= m_width * 0.9 && (y1 - y0) >= 400.0)) // a fade
                continue;
            const int cx0 = std::max(0, static_cast<int>((x0 - 1.0) / cw)), cx1 = std::min(31, static_cast<int>((x1 + 1.0) / cw));
            const int cy0 = std::max(0, static_cast<int>((y0 - 1.0) / ch)), cy1 = std::min(27, static_cast<int>((y1 + 1.0) / ch));
            const uint32_t bits = static_cast<uint32_t>(((uint64_t{1} << (cx1 - cx0 + 1)) - 1u) << cx0);
            for (int y = cy0; y <= cy1; ++y)
                cells.rows[static_cast<size_t>(y)] |= bits;
        }
    }

    void GSRenderer::packRelease(CachedTexture &slot)
    {
        if (slot.packTex)
            m_packRetired.push_back(std::move(slot.packTex)); // kept draws may still read it (m_packGpu may keep it too)
        slot.packScale = 0;
        slot.packPath = nullptr;
    }

    void GSRenderer::packDrop(CachedTexture &slot)
    {
        if (slot.packState == 1u && m_packWorker)
            m_packWorker->cancel(slot.packTag);
        packRelease(slot);
        slot.packState = 0;
    }

    // True when GS memory's CPU copy of the texture's pages is current: no page stale, or every hashed bit CPU-written
    // since the GPU's last store. Never a read-back (a GPU wait): a texture that is neither keeps its own texels.
    bool GSRenderer::packStaleReady(const GSTex0Reg &t, uint64_t clamp, const std::bitset<512> &pages)
    {
        if ((pages & m_cpuStale).none())
            return true;
        if (texpack::cpuCurrent(m_memory.validWords(), pages & m_cpuStale, t, clamp))
        {
            ++m_packStaleWritten;
            return true;
        }
        return false;
    }

    void GSRenderer::packCheck(const GSDrawState &st, CachedTexture &slot, const std::bitset<512> &pages, uint32_t partCount)
    {
        const GSTex0Reg &t = st.context.tex0;
        const texpack::Region region = texpack::makeRegion(t, st.context.clamp);
        const bool regionDraw = region.width() != 0 || region.height() != 0; // PCSX2 names it with -r<W>x<H>: not in v1
        if (slot.packState == 3u && m_field >= slot.packRetry)
            slot.packState = 0u; // no room then: looked up again
        if (slot.packState == 0u)
        {
            slot.packKnown = false;
            bool kept = false; // packTex (from before new texels) is the replacement the lookup finds again
            const uint32_t w0 = 1u << (t.tw & 15u), h0 = 1u << (t.th & 15u);
            if (slot.hdIcon || partCount || st.textureWidth != w0 || st.textureHeight != h0)
            {
                slot.packState = 2u;
                ++m_packIneligible;
            }
            else if (regionDraw)
                ++m_packRegionSkipped; // a draw without a region may look it up
            else if (!m_pack->mayHave(texpack::nameBits(t, st.texa), 0u, 0u))
            {
                slot.packState = 2u;
                ++m_packFiltered;
            }
            else if (!packStaleReady(t, st.context.clamp, pages))
            {
                // Stale and not CPU-written: its own texels until they change (then looked up again), never a replacement
                // for texels the CPU copy does not hold.
                slot.packState = 2u;
                ++m_packStale;
                if (slot.packTex)
                    ++m_packStaleDropped; // a replacement was drawn at the texture's earlier texels
            }
            else
            {
                const auto from = std::chrono::steady_clock::now();
                const texpack::Key k = texpack::makeKey(m_memory, t, st.texa, st.context.clamp, m_packTemp);
                const uint64_t hashUs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - from).count());
                m_packHashMicros += hashUs;
                m_packFieldHashUs += hashUs;
                ++m_packHashed;
                const std::string *path = k.valid ? m_pack->find(texpack::NameKey{k.tex, k.palette ? k.clut : 0u, 0u, 0u, k.bits}) : nullptr;
                if (!path)
                {
                    slot.packState = 2u;
                    ++m_packMisses;
                }
                else
                {
                    ++m_packHits;
                    slot.packKnown = true;
                    const auto full = m_packNoRoom.find(path);
                    if (slot.packTex && slot.packPath == path)
                    {
                        kept = true; // same texels as far as the pack is concerned: no new load
                        slot.packState = 2u;
                        ++m_packKept;
                    }
                    else if (const auto gpu = m_packGpu.find({path, w0, h0}); gpu != m_packGpu.end())
                    {
                        packRelease(slot); // made already, for another slot or an earlier one: bound at once
                        slot.packTex = gpu->second.tex;
                        slot.packScale = gpu->second.scale;
                        slot.packPath = path;
                        slot.packState = 2u;
                        gpu->second.used = m_field;
                        kept = true; // bound: the release below is for misses and stale texels only
                        ++m_packShared;
                    }
                    else if (full != m_packNoRoom.end() && m_field < full->second)
                    {
                        packRelease(slot); // the limit is full of replacements on screen: the game's own texture, steadily
                        slot.packState = 3u;
                        slot.packRetry = full->second;
                    }
                    else
                    {
                        packRelease(slot);
                        slot.packTag = ++m_packNextTag;
                        slot.packPath = path;
                        const texpack::AlphaRange own = m_packAlpha ? texpack::alphaRange(m_memory, t, st.texa) : texpack::AlphaRange{};
                        if (m_packWorker->submit(texpack::Job{slot.packTag, *path, w0, h0, own.max, own.mean}))
                            slot.packState = 1u;
                        else
                            ++m_packQueueFull; // asked again at a later hit
                    }
                }
            }
            if (slot.packState == 2u && !kept && slot.packTex)
                packRelease(slot); // no replacement at these texels
        }
        if (slot.packTex && slot.packState == 2u && !slot.hdIcon && !regionDraw && !m_packNoBind)
        {
            m_textureUp = slot.packTex.get();
            m_textureUpWrap = static_cast<uint8_t>(kUpHdIcon | (slot.packScale << 2u));
            ++m_packDraws;
        }
        else if (slot.packKnown && !regionDraw)
            ++(slot.packState == 1u ? m_packOwnLoading : slot.packState == 3u ? m_packOwnNoRoom : m_packOwnOther);
    }

    void GSRenderer::packLine(bool final)
    {
        const auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
        std::fprintf(stderr, "[gs] native texture pack: %s %llu, %llu hashed in %llu us, %llu hits, %llu misses, %llu filtered, %llu region left out, "
                             "%llu not replaceable, %llu kept at new texels, %llu stale but CPU-written, %llu stale kept their own texels (%llu had a replacement before); %llu made, "
                             "%llu from the GPU cache, %llu failed, %llu evicted, %llu refused at the limit (own texture drawn while loading %llu, no room %llu, else %llu), %llu queue full, %llu fields at the upload cap; %zu MB on the GPU (peak %zu MB); worker %llu decodes, %llu cache hits, "
                             "%llu us, alpha scaled in %llu files, none of their own in %llu; %llu binds (%llu under AF through their mips); uploads %llu KB, take %llu us; per field max: hash %llu us, take %llu us, upload %llu KB\n",
                     final ? "end at field" : "field", u(m_field), u(m_packHashed), u(m_packHashMicros), u(m_packHits), u(m_packMisses),
                     u(m_packFiltered), u(m_packRegionSkipped), u(m_packIneligible), u(m_packKept), u(m_packStaleWritten), u(m_packStale), u(m_packStaleDropped),
                     u(m_packMade), u(m_packShared), u(m_packFailed), u(m_packEvicted), u(m_packRefused), u(m_packOwnLoading), u(m_packOwnNoRoom), u(m_packOwnOther), u(m_packQueueFull),
                     u(m_packFieldCapped), m_packBytesNow >> 20u, m_packBytesPeak >> 20u, u(m_packWorker->decodes()), u(m_packWorker->cacheHits()),
                     u(m_packWorker->workMicros()), u(m_packWorker->alphaScaled()), u(m_packWorker->noAlpha()), u(m_packDraws), u(m_packAfDraws), u(m_packUploadBytes >> 10u), u(m_packTakeMicros), u(m_packMaxHashUs),
                     u(m_packMaxTakeUs), u(static_cast<uint64_t>(m_packMaxFieldBytes) >> 10u));
    }

    void GSRenderer::packTake()
    {
        constexpr size_t kFieldCap = static_cast<size_t>(4) << 20u; // GPU uploads per field (a larger one still goes alone)
        std::vector<texpack::Result> results = m_packWorker->take();
        results.insert(results.begin(), std::make_move_iterator(m_packWaiting.begin()), std::make_move_iterator(m_packWaiting.end()));
        m_packWaiting.clear();
        // The slots waiting for a load, by tag (one pass; m_textures' nodes stay put while this runs).
        std::unordered_map<uint64_t, CachedTexture *> queued;
        for (auto &kv : m_textures)
            if (kv.second.packState == 1u)
                queued.emplace(kv.second.packTag, &kv.second);
        for (texpack::Result &r : results)
        {
            const auto q = queued.find(r.tag);
            CachedTexture *slot = q == queued.end() ? nullptr : q->second;
            if (!slot)
                continue; // filled again or gone since
            const size_t bytes = r.rgba ? r.rgba->size() : static_cast<size_t>(r.w) * r.h * 4u; // with its levels
            const auto key = std::make_tuple(slot->packPath, r.ok && r.scale ? r.w / r.scale : 0u, r.ok && r.scale ? r.h / r.scale : 0u);
            if (const auto gpu = m_packGpu.find(key); r.ok && gpu != m_packGpu.end())
            {
                slot->packTex = gpu->second.tex; // another slot's result made it first
                slot->packScale = gpu->second.scale;
                slot->packState = 2u;
                gpu->second.used = m_field;
                ++m_packShared;
                continue;
            }
            if (!r.ok || bytes > m_packBudget)
            {
                if (m_packLogged < 20u)
                {
                    ++m_packLogged;
                    std::fprintf(stderr, "[gs] native texture pack: %s: %s\n", r.path.c_str(), r.ok ? "larger than the GPU budget" : r.error.c_str());
                }
                slot->packState = 2u;
                ++m_packFailed;
                continue;
            }
            if (m_packFieldBytes && m_packFieldBytes + bytes > kFieldCap)
            {
                if (!m_packCappedNow)
                    ++m_packFieldCapped; // fields whose upload cap held results back
                m_packCappedNow = true;  // no more tries this field
                m_packWaiting.push_back(std::move(r));
                continue;
            }
            if (m_packBytesNow + bytes > m_packBudget) // least recently used replacements out (an entry's use: its slots' latest)
            {
                std::unordered_map<const Texture *, uint64_t> lastUse;
                for (auto &kv : m_textures)
                    if (kv.second.packTex)
                    {
                        uint64_t &u = lastUse[kv.second.packTex.get()];
                        u = std::max(u, kv.second.used);
                    }
                if (!m_packTrade)
                {
                    size_t idle = 0;
                    for (const auto &kv : m_packGpu)
                    {
                        const auto lu = lastUse.find(kv.second.tex.get());
                        if (std::max(kv.second.used, lu == lastUse.end() ? 0u : lu->second) + kPackIdle < m_field)
                            idle += kv.second.bytes;
                    }
                    if (m_packBytesNow + bytes > m_packBudget + idle)
                    {
                        if (m_packNoRoom.empty())
                            std::fprintf(stderr, "[gs] native texture pack: the GPU budget of %zu MB is full of textures on screen: the others keep the "
                                                 "game's own (PS2X_NATIVE_TEXTURE_PACK_VRAM_MB)\n", m_packBudget >> 20u);
                        m_packNoRoom[slot->packPath] = slot->packRetry = m_field + kPackRetry;
                        slot->packState = 3u;
                        ++m_packRefused;
                        continue;
                    }
                }
                while (m_packBytesNow + bytes > m_packBudget && !m_packGpu.empty())
                {
                    auto oldest = m_packGpu.end();
                    uint64_t oldestUse = 0;
                    for (auto it = m_packGpu.begin(); it != m_packGpu.end(); ++it)
                    {
                        const auto lu = lastUse.find(it->second.tex.get());
                        const uint64_t use = std::max(it->second.used, lu == lastUse.end() ? 0u : lu->second);
                        if (oldest == m_packGpu.end() || use < oldestUse)
                            oldest = it, oldestUse = use;
                    }
                    for (auto &kv : m_textures)
                        if (kv.second.packTex == oldest->second.tex)
                        {
                            packRelease(kv.second);
                            kv.second.packState = 2u; // not again at this version
                        }
                    m_packBytesNow -= oldest->second.bytes;
                    m_packRetired.push_back(std::move(oldest->second.tex));
                    m_packGpu.erase(oldest);
                    ++m_packEvicted;
                }
            }
            std::shared_ptr<Texture> texture;
            if (r.levels > 1u)
            {
                const void *level[8];
                const uint32_t count = std::min(r.levels, 8u);
                size_t at = 0;
                for (uint32_t i = 0; i < count; ++i)
                {
                    level[i] = r.rgba->data() + at;
                    at += static_cast<size_t>(std::max(r.w >> i, 1u)) * std::max(r.h >> i, 1u) * 4u;
                }
                if (at <= r.rgba->size())
                    texture = m_device.createTextureLevels(r.w, r.h, count, level);
            }
            if (!texture)
                texture = m_device.createTexture(r.w, r.h, r.rgba->data(), false);
            if (!texture)
            {
                slot->packState = 2u;
                ++m_packFailed;
                continue;
            }
            m_packGpu[key] = PackGpu{texture, static_cast<uint8_t>(r.scale), bytes, m_field};
            slot->packTex = std::move(texture);
            slot->packScale = static_cast<uint8_t>(r.scale);
            slot->packState = 2u;
            m_packBytesNow += bytes;
            m_packBytesPeak = std::max(m_packBytesPeak, m_packBytesNow);
            m_packFieldBytes += bytes;
            m_packUploadBytes += bytes;
            ++m_packMade;
        }
    }

    void GSRenderer::upscaleFilled(CachedTexture &slot, bool refill, const std::vector<uint64_t> &key, uint32_t cbp)
    {
        if (!refill)
            slot.tag = ++m_upNextTag;
        else
        {
            if (slot.upState == 1u)
                m_upscaler->cancel(slot.tag); // its job is for the old texels
            upDrop(slot);
        }
        // key: TBP0, TBW, PSM, width, height, CPSM, CSM, CSA, palette hash, ...
        const uint64_t place = upPlace(key);
        if (m_upscaler->mode() == TexUpscaleMode::Esrgan)
            m_texturePlace = place;
        const auto [it, fresh] = m_upMotion.try_emplace(place);
        UpMotion &motion = it->second;
        upNote(place) = {};
        const uint32_t csa = static_cast<uint32_t>(key[7]);
        if (fresh)
            motion = {m_field, m_field, key[8], slot.version, cbp, csa, 0u, 0u, false};
        else if (key[8] != motion.palette || slot.version != motion.version)
        {
            if (slot.version != motion.version) // new texels: R1 measures the draws of these
            {
                motion.mag.fill(0.0f);
                motion.magWeight = 0.0f;
                motion.levelB = false;
                motion.wanted = false;
                motion.magDraws = 0;
                motion.magDone = false;
            }
            if (m_field - motion.since > kUpAnimatedFields)
            {
                motion.since = m_field;
                motion.changes = motion.kinds = 0;
            }
            const bool otherPalette = key[8] != motion.palette && slot.version == motion.version && (cbp != motion.cbp || csa != motion.csa);
            ++(otherPalette ? m_upOtherPalettes : slot.version != motion.version ? m_upTexelChanges : m_upClutRewrites);
            if (otherPalette ? ++motion.kinds >= kUpPaletteKinds : ++motion.changes >= kUpAnimatedRefills)
                if (!motion.animated)
                {
                    motion.animated = true;
                    ++(otherPalette ? m_upAnimatedKinds : m_upAnimated);
                }
            motion.palette = key[8];
            motion.version = slot.version;
            motion.cbp = cbp;
            motion.csa = csa;
        }
        motion.seen = m_field;
        slot.animated = motion.animated;
        slot.upState = 0u;
        slot.upPicture = false;
        slot.upVersion = slot.version;
        slot.filled = m_field;
    }

    bool GSRenderer::magWanted(uint64_t place)
    {
        static const bool on = [] { const char *v = std::getenv("PS2X_NATIVE_MAG_HOST"); return !v || *v != '0'; }();
        if (!on || (g_upNotes && upNote(place).done))
            return false;
        const auto it = m_upMotion.find(place);
        return it != m_upMotion.end() && !it->second.magDone && it->second.magDraws < kUpMagDraws && !it->second.animated;
    }

    void GSRenderer::noteMag(const GSDrawState &st, const Draw &d, uint64_t place)
    {
        // R1: screen px per texel of each triangle (linear: the square root of screen area over UV area, both at 1x), into the
        // place's histogram weighted by screen area. A long batch: kUpMagTris triangles spread over it, weighted for the rest.
        if (g_upNotes && d.vertices && upNote(place).done)
        {
            ++m_upMagSkipped;
            return;
        }
        const auto it = m_upMotion.find(place);
        if (it == m_upMotion.end())
            return;
        UpMotion &m = it->second;
        if (!d.vertices)
        {
            m.levelB = true; // the VU1 GPU path: its vertices are made on the GPU
            return;
        }
        // Not needed: the decision for these texels is taken, enough draws are in, or the place is animated (never asked by R1).
        if (m.magDone || m.magDraws >= kUpMagDraws || m.animated)
        {
            ++m_upMagSkipped;
            upNote(place).done = true;
            return;
        }
        ++m.magDraws;
        ++m_upMagDraws;
        const uint32_t tris = d.vertexCount / 3u;
        const uint32_t step = tris > kUpMagTris ? tris / kUpMagTris : 1u;
        const float W = static_cast<float>(st.textureWidth), H = static_cast<float>(st.textureHeight);
        for (uint32_t i = 0; i < tris; i += step)
        {
            GpuVertex v[3]; // one copy of the triangle: a few wide reads of the span, not one read per field
            std::memcpy(v, d.vertices + static_cast<size_t>(i) * 3u, sizeof(v));
            float u[3], t[3];
            for (int k = 0; k < 3; ++k)
            {
                if (st.prim.fst)
                {
                    u[k] = v[k].s / 16.0f;
                    t[k] = v[k].t / 16.0f;
                }
                else
                {
                    const float q = v[k].q != 0.0f ? v[k].q : 1.0f;
                    u[k] = v[k].s / q * W;
                    t[k] = v[k].t / q * H;
                }
            }
            const float screen = std::fabs((v[1].x - v[0].x) * (v[2].y - v[0].y) - (v[2].x - v[0].x) * (v[1].y - v[0].y)) * 0.5f;
            const float uv = std::fabs((u[1] - u[0]) * (t[2] - t[0]) - (u[2] - u[0]) * (t[1] - t[0])) * 0.5f;
            if (!(screen > 0.0f) || !(uv > 0.0f) || !std::isfinite(screen) || !std::isfinite(uv))
                continue;
            const float bin = (0.5f * std::log2(screen / uv) + 4.0f) * 8.0f;
            const int b = bin <= 0.0f ? 0 : bin >= 63.0f ? 63 : static_cast<int>(bin);
            const float weight = screen * static_cast<float>(step);
            m.mag[static_cast<size_t>(b)] += weight;
            m.magWeight += weight;
        }
    }

    bool GSRenderer::upMagPass(uint64_t place, bool statusPicture)
    {
        // statusPicture: the large picture of a party member on the Status page (_S_STATUS_C0n.TXD: 256 x 320 texels of 256 x 512) is drawn a little smaller than its
        // texels, so below Scale 4 it just missed the limit; yet it is a painting looked at from near.
        // The weighted median, interpolated inside its bin, x the play scale against kUpMagRule. A place drawn only by the VU1
        // GPU path is not measured: it passes (in the texai study the 3D models' textures did: 3.5 to 13 px per texel at 3x).
        const auto it = m_upMotion.find(place);
        if (it == m_upMotion.end())
            return false;
        UpMotion &m = it->second;
        m.magDone = true; // the decision for these texels: the draws after it are not measured
        if (statusPicture)
        {
            ++m_upR1Pass;
            return true;
        }
        if (!(m.magWeight > 0.0f))
        {
            ++(m.levelB ? m_upR1LevelB : m_upR1Fail);
            return m.levelB;
        }
        const float half = m.magWeight * 0.5f;
        float below = 0.0f;
        size_t b = 0;
        for (; b + 1u < m.mag.size() && below + m.mag[b] < half; ++b)
            below += m.mag[b];
        const float within = m.mag[b] > 0.0f ? std::clamp((half - below) / m.mag[b], 0.0f, 1.0f) : 0.0f;
        const float mag50 = std::exp2((static_cast<float>(b) + within) / 8.0f - 4.0f);
        const bool pass = mag50 * static_cast<float>(m_scale) >= kUpMagRule;
        ++(pass ? m_upR1Pass : m_upR1Fail);
        return pass;
    }

    void GSRenderer::notePicture(const GSDrawState &st, const Texture *texture)
    {
        if (!m_upscaler || m_upscaler->mode() != TexUpscaleMode::Esrgan || !texture)
            return;
        const uint32_t wms = static_cast<uint32_t>(st.context.clamp & 3u), wmt = static_cast<uint32_t>((st.context.clamp >> 2) & 3u);
        if (st.context.tex0.psm == GS_PSM_T4 && st.textureWidth == 32u && st.textureHeight == 32u && wms == 1u && wmt == 1u)
        {
            m_picTex = texture;
            m_picKey = m_lastKey;
            ++m_picCand;
        }
    }

    void GSRenderer::markPicture(float x0, float y0, float x1, float y1)
    {
        // The picture's draw: a sprite or triangle of the remembered picture-shaped texture, its corners in 1x target pixels as the
        // GS got them (before sprite cover splits it or the scale), on the rect the EE side published for this or the field before.
        // Anything else leaves the texture on xbrz2.
        ++m_picDraws;
        const ItemPicture p = itemPictureAt(m_guestTick);
        // Fresh: the object's update of the draw's own field or the one before, with a picture showing. Exact: every corner
        // equals the sprite's float corner at the GS's 1/16 px.
        const bool fresh = p.active;
        const auto same = [](float drawn, float published) { return std::fabs(drawn - published) < 0.0625f; };
        const bool exact = same(x0, p.x0) && same(y0, p.y0) && same(x1, p.x1) && same(y1, p.y1);
        m_picNoUpdate += fresh ? 0u : 1u;
        m_picRectMiss += fresh && !exact ? 1u : 0u;
        if (fresh && exact)
        {
            ++m_picMarks;
            m_markKey = m_picKey;
            m_markTick = m_guestTick;
        }
        if (b3Log())
            std::fprintf(stderr, "[esrgan-b3] tick %llu match %d draw %.3f,%.3f-%.3f,%.3f published tick %llu active %d %.3f,%.3f-%.3f,%.3f key tbp %llx\n",
                         static_cast<unsigned long long>(m_guestTick), fresh && exact ? 1 : 0, x0, y0, x1, y1, static_cast<unsigned long long>(p.tick), p.active ? 1 : 0,
                         p.x0, p.y0, p.x1, p.y1, static_cast<unsigned long long>(m_picKey.empty() ? 0u : m_picKey[0]));
    }

    void GSRenderer::upscaleTake()
    {
        const auto t0 = std::chrono::steady_clock::now();
        const size_t waiting0 = m_upWaiting.size();
        upscaleTakeTimed();
        const uint64_t us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
        m_upTakeUs += us; m_upTakeMaxUs = std::max(m_upTakeMaxUs, us); ++m_upTakeN;
        if (us >= 4000u && m_upSlowLogged < 32u)
        {
            ++m_upSlowLogged;
            std::fprintf(stderr, "[tex-upscale] slow take: tick %llu, %.2f ms, results waiting %zu -> %zu\n", static_cast<unsigned long long>(m_guestTick),
                         us / 1000.0, waiting0, m_upWaiting.size());
        }
    }

    void GSRenderer::upscaleTakeTimed()
    {
        if (m_upscaler->ready())
            m_upscaler->take(m_upWaiting);
        m_upFirstField = std::min(m_upFirstField, m_field);
        size_t i = 0;
        for (; i < m_upWaiting.size(); ++i)
        {
            const TexUpscaleResult &r = m_upWaiting[i];
            if (r.key.size() == 2u && r.key[0] == ~0ull)
            {
                knownTake(std::move(m_upWaiting[i]));
                continue;
            }
            ++m_upResults;
            const auto it = m_textures.find(r.key);
            // An upgrade (esrgan: the network's copy after the xbrz2 one) finds its slot done (2); every other result one asked (1).
            if (it == m_textures.end() || it->second.tag != r.tag || it->second.upVersion != r.version || it->second.upState != (r.upgrade ? 2u : 1u))
            {
                ++m_upStale; // filled again or gone since: asked again at the new version
                ++(it == m_textures.end() ? m_upRejGone : it->second.tag != r.tag ? m_upRejTag : it->second.upVersion != r.version ? m_upRejVersion : m_upRejState);
                continue;
            }
            CachedTexture &slot = it->second;
            slot.upState = 2u;
            if (!r.texels)
            {
                ++m_upFailed; // an upgrade: the xbrz2 copy stays
                continue;
            }
            const bool levels = m_afCopyOn && r.levels > 1u && r.mips;
            const size_t bytes = (r.texels->size() + (levels ? r.mips->size() : 0u)) * sizeof(uint32_t);
            const uint16_t word = static_cast<uint16_t>(r.wrap | (r.scale != 2u ? (r.scale & 15u) << 2u : 0u) | (r.ai ? kUpAi : 0u) | (r.flatAlpha ? kUpFlatAlpha : 0u));
            const uint64_t shareKey = slot.upContent ? m_share.key(slot.upContent, r.wrap) : 0u;
            if (shareKey)
                if (const auto same = m_share.find(shareKey); same && same->word == word && same->levels == (levels ? r.levels : 1u) && (same->texture->bounds || !(m_addEarly && slot.boundsWanted)))
                {
                    // The same copy is on the card already: this slot takes that one.
                    if (slot.upCopy != same)
                    {
                        upDrop(slot);
                        m_share.hold(same);
                        slot.upscaled = same->texture;
                        slot.upBytes = same->bytes;
                        slot.upWrap = same->word;
                        slot.upCopy = same;
                    }
                    slot.upStandIn = false;
                    ++m_shareSame;
                    continue;
                }
            if (!m_upSync && m_upFieldBytes != 0u && m_upFieldBytes + bytes > ((m_entry & kTexEntryLimits) && m_entryBlack ? kEntryUpload : kUpFieldUpload))
            {
                slot.upState = r.upgrade ? 2u : 1u; // the next field
                --m_upResults; // seen again next field
                ++m_upDeferred;
                break;
            }
            const size_t replaced = r.upgrade && slot.upscaled && !slot.upCopy ? slot.upBytes : 0u; // the copy an upgrade replaces
            // Past the budget: the least recently used copies go (their 1x textures stay).
            while (m_upBytes - replaced + bytes > kUpBudget)
            {
                if (const size_t freed = m_share.evictIdle(m_upRetired)) // no slot holds it
                {
                    m_upBytes -= freed;
                    continue;
                }
                CachedTexture *oldest = nullptr;
                const std::vector<uint64_t> *oldestKey = nullptr;
                for (auto &[k, c] : m_textures)
                    if (c.upscaled && &c != &slot && (!oldest || c.used < oldest->used))
                    {
                        oldest = &c;
                        oldestKey = &k;
                    }
                if (!oldest)
                    break;
                ++m_upEvicted;
                m_upEvictedHot += oldest->used + 1u >= m_field ? 1u : 0u;
                if (m_upEvictedKeys.size() > 8192u)
                    m_upEvictedKeys.clear();
                m_upEvictedKeys.insert(upKeyHash(*oldestKey));
                upDrop(*oldest);
            }
            if (m_upBytes - replaced + bytes > kUpBudget)
            {
                ++m_upBudgetOut;
                continue;
            }
            std::unique_ptr<Texture> texture;
            const auto c0 = std::chrono::steady_clock::now();
            if (levels)
            {
                const void *level[8];
                const uint32_t w0 = r.width * r.scale, h0 = r.height * r.scale, count = std::min<uint32_t>(r.levels, 8u);
                level[0] = r.texels->data();
                size_t at = 0;
                for (uint32_t i = 1; i < count; ++i)
                {
                    level[i] = r.mips->data() + at;
                    at += static_cast<size_t>(std::max(w0 >> i, 1u)) * std::max(h0 >> i, 1u);
                }
                if (at <= r.mips->size())
                    texture = m_device.createTextureLevels(w0, h0, count, level);
                m_upLevelsMade += texture && texture->levels > 1u ? 1u : 0u;
            }
            else
                texture = m_device.createTexture(r.width * r.scale, r.height * r.scale, r.texels->data(), false);
            {
                const uint64_t us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - c0).count());
                m_upCreateUs += us; m_upCreateMaxUs = std::max(m_upCreateMaxUs, us);
                if (us >= 2000u)
                {
                    ++m_upCreateSlow;
                    if (m_upSlowLogged < 32u)
                    {
                        ++m_upSlowLogged;
                        std::fprintf(stderr, "[tex-upscale] slow copy upload: tick %llu, %.2f ms, %ux%u%s, %s, %.1f MB\n", static_cast<unsigned long long>(m_guestTick),
                                     us / 1000.0, r.width * r.scale, r.height * r.scale, levels ? " with levels" : "", r.ai ? "network" : "xbrz", bytes / 1048576.0);
                    }
                }
            }
            if (!texture)
            {
                ++m_upCreateFailed;
                ++m_upFailed; // the 1x texture stays; the device's error comes back with its next real call if it is broken
                continue;
            }
            if (slot.upscaled)
            {
                m_upUpgrades += slot.upStandIn ? 0u : 1u;
                upDrop(slot);
            }
            if (m_addEarly && slot.boundsWanted && r.width * r.height <= kBoundsTexels)
                texture->bounds = makeBounds(r.texels->data(), r.width, r.height, r.scale); // its smaller levels are means of these texels
            slot.upscaled = std::move(texture);
            slot.upBytes = bytes;
            // bits 2-5: a scale other than 2; kUpAi: the network's
            slot.upWrap = word;
            m_upBytes += bytes;
            if (shareKey)
                if (const auto had = m_share.find(shareKey); !had || !(had->word & kUpAi) || r.ai) // the network's copy stays the listed one
                {
                    auto copy = std::make_shared<TexShare<Texture>::Copy>();
                    copy->texture = slot.upscaled;
                    copy->key = shareKey;
                    copy->used = m_field;
                    copy->bytes = bytes;
                    copy->word = word;
                    copy->levels = levels ? r.levels : 1u;
                    m_upBytes -= m_share.add(copy, m_upRetired);
                    m_share.hold(copy);
                    slot.upCopy = std::move(copy);
                }
            m_upPeak = std::max(m_upPeak, m_upBytes);
            m_upFieldBytes += bytes;
            ++m_upMade;
            if (!m_upEvictedKeys.empty() && m_upEvictedKeys.erase(upKeyHash(r.key)))
                ++m_upEvictRetaken;
        }
        m_upWaiting.erase(m_upWaiting.begin(), m_upWaiting.begin() + static_cast<std::ptrdiff_t>(i));
    }

    void GSRenderer::chooseMode()
    {
        if (m_modeChosen)
            return;
        m_exact = m_wantExact && m_device.exactSupported();
        m_addBlend = m_device.addBlendSupported();
        m_mirror = m_exact && m_gpuTextures && m_wantMirror && m_device.gsMemorySupported();
        m_modeChosen = true;
    }

    GSRenderer::~GSRenderer()
    {
        close(EndOther);
        if (m_pack)
            packLine(true);
        if (m_softPlantDraws)
            std::fprintf(stderr, "[gs] native soft plants: %llu draws filtered (PS2X_NATIVE_SOFT_PLANTS)\n", static_cast<unsigned long long>(m_softPlantDraws));
        if (m_softLightDraws)
            std::fprintf(stderr, "[gs] native soft light: %llu draws filtered (PS2X_NATIVE_SOFT_LIGHT)\n", static_cast<unsigned long long>(m_softLightDraws));
        if (m_earlyDraws)
            std::fprintf(stderr, "[gs] native add early draws: %llu, with bounds %llu on the texture and %llu on its copy; bounds made for %llu textures and %llu copies, %.1f ms in all, at most %.2f ms\n",
                         static_cast<unsigned long long>(m_earlyDraws), static_cast<unsigned long long>(m_earlyBounds[0]), static_cast<unsigned long long>(m_earlyBounds[1]),
                         static_cast<unsigned long long>(m_boundsMade[0]), static_cast<unsigned long long>(m_boundsMade[1]), m_boundsUs / 1000.0, m_boundsMaxUs / 1000.0);
        if (m_boxLooked)
            std::fprintf(stderr, "[gs] native add box draws: %llu, %llu triangles looked at, %llu runs, %.1f screens left out, %llu hulls, %.2f ms in all, at most %.3f ms a draw\n",
                         static_cast<unsigned long long>(m_boxDraws), static_cast<unsigned long long>(m_boxLooked), static_cast<unsigned long long>(m_boxRuns), m_boxSaved / 229376.0,
                         static_cast<unsigned long long>(m_boxHulls), m_boxNs / 1e6, m_boxMaxNs / 1e6);
        if (m_hdText || m_cubic)
            std::fprintf(stderr, "[gs] native hd text %s, cubic %s at %ux: %llu text draws (%llu nearest; %llu 2D draws of other formats not flagged), %llu cubic draws, %llu left out (target, REGION, scaled texture)\n",
                         m_hdText ? "on" : "off", m_cubic ? "on" : "off", m_scale, static_cast<unsigned long long>(m_hdTextDraws),
                         static_cast<unsigned long long>(m_hdTextNearest), static_cast<unsigned long long>(m_hdTextOther),
                         static_cast<unsigned long long>(m_cubicDraws), static_cast<unsigned long long>(m_filtersLeftOut));
        if (m_anisotropy > 1u)
            std::fprintf(stderr, "[gs] native anisotropy: up to %ux, %llu draws filtered, %llu not (2D: one Q), %llu not (a texture drawn by the GS)\n", m_anisotropy,
                         static_cast<unsigned long long>(m_anisoDraws), static_cast<unsigned long long>(m_anisoFlat),
                         static_cast<unsigned long long>(m_anisoTarget));
        if (m_knownOn)
            std::fprintf(stderr, "[gs] title screen copies: %llu contents asked, %llu lookups with a copy, at most %.1f MB on the card\n", static_cast<unsigned long long>(m_knownAsked),
                         static_cast<unsigned long long>(m_knownDraws), m_knownPeak / 1048576.0);
        if (m_upscaler && m_upscaler->mode() == TexUpscaleMode::Esrgan)
        {
            const ItemPictureCounts pc = itemPictureCounts();
            std::fprintf(stderr, "[gs] esrgan picture chain: %llu updates (%llu active), %llu candidates bound, %llu picture draws, %llu without an active "
                                 "update of their field, %llu rect misses, %llu marked, %llu past the wait (xbrz2), %llu marked at an animated place, %llu ai jobs\n",
                         static_cast<unsigned long long>(pc.updates), static_cast<unsigned long long>(pc.active),
                         static_cast<unsigned long long>(m_picCand), static_cast<unsigned long long>(m_picDraws),
                         static_cast<unsigned long long>(m_picNoUpdate), static_cast<unsigned long long>(m_picRectMiss),
                         static_cast<unsigned long long>(m_picMarks), static_cast<unsigned long long>(m_picWaitOut),
                         static_cast<unsigned long long>(m_picAnimated), static_cast<unsigned long long>(m_picJobs));
            const auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
            std::fprintf(stderr, "[gs] esrgan class: R1 %llu asks passed, %llu kept on xbrz2, %llu passed unmeasured (VU1 GPU draws only); "
                                 "R5 %llu loads of the same bytes kept; %llu network copies replaced an xbrz2 one; %llu draws with a network "
                                 "copy (%llu px); R1 measured %llu draws, %llu not (decided, enough, animated)\n",
                         u(m_upR1Pass), u(m_upR1Fail), u(m_upR1LevelB), u(m_upSameUploads), u(m_upUpgrades), u(m_upClassAiDraws), u(m_upClassAiPx),
                         u(m_upMagDraws), u(m_upMagSkipped));
        }
        if (m_rtScale)
            std::fprintf(stderr, "[gs] native rt scale: %llu textures made at %ux (peak %.1f MB), %llu at 1x past the %zu MB budget, %llu draws read one\n",
                         static_cast<unsigned long long>(m_scaledMade), m_scale, m_scaledPeak / 1048576.0,
                         static_cast<unsigned long long>(m_scaledFallback), kScaledBudget >> 20u, static_cast<unsigned long long>(m_scaledDraws));
        if (m_outside)
            std::fprintf(stderr, "[gs] native skip outside: %llu sprites outside the picture left out (PS2X_NATIVE_SKIP_OUTSIDE)\n", static_cast<unsigned long long>(m_outside));
        if (m_bloom1x)
            std::fprintf(stderr, "[gs] native bloom 1x: %llu draws read the 1x texture\n", static_cast<unsigned long long>(m_bloomDraws));
        if (m_growKeep)
            std::fprintf(stderr, "[gs] native grow keep: %llu targets grew, %llu pages kept at %ux, %llu from GS memory (written there since), "
                         "%llu batches drawn again below the old height\n",
                         static_cast<unsigned long long>(m_growTargets), static_cast<unsigned long long>(m_growPages), m_scale,
                         static_cast<unsigned long long>(m_growStalePages), static_cast<unsigned long long>(m_growRedraws));
        if (m_upscaler)
        {
            const TexUpscaleStats w = m_upscaler->stats();
            const auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
            std::fprintf(stderr, "[gs] native tex upscale: %s%s, %llu asked, %llu made (peak %.1f of %zu MB), %llu queue full, %llu dropped stale from the "
                         "queue, %llu stale when done, queue max %zu jobs (%.1f MB), %llu failed, "
                         "%llu past the budget; animated places %llu (changes: %llu new texels, %llu CLUT rewrites) + %llu (%llu other palettes); "
                         "not asked: %llu from a target, %llu size, %llu drawn by the GS; "
                         "worker %llu scaled (%llu texels, ms p50 %.2f p99 %.2f max %.2f), %llu cache hits (peak %.1f MB)\n",
                         texUpscaleModeName(m_upscaler->mode()), texUpscaleHasXbrz() ? "" : " (xBRZ not built in: texels repeated)", u(m_upAsked),
                         u(m_upMade), m_upPeak / 1048576.0, kUpBudget >> 20u, u(m_upFull), u(w.cancelled), u(m_upStale), w.queueMax, w.queueBytesMax / 1048576.0, u(m_upFailed), u(m_upBudgetOut),
                         u(m_upAnimated), u(m_upTexelChanges), u(m_upClutRewrites), u(m_upAnimatedKinds), u(m_upOtherPalettes), u(m_upSkipped[0]), u(m_upSkipped[1]), u(m_upSkipped[2]), u(w.done), u(w.texelsIn),
                         w.msP50, w.msP99, w.msMax, u(w.cacheHits), w.hostPeak / 1048576.0);
            if (m_entry)
                std::fprintf(stderr, "[tex-entry] %s%s%s%s: %llu fields black, %llu asked at a picture's end, %llu bound by content, %llu answers already on the card, "
                             "copies %.1f MB at most of %zu MB (%.1f MB held by no texture at most), GS thread %.1f ms (max %.2f) + %llu keys %.2f ms\n",
                             m_entry & 1u ? "1" : "", m_entry & 2u ? "2" : "", m_entry & 4u ? "3" : "", m_entry & 8u ? "4" : "", u(m_entryBlackFields), u(m_entryAsked), u(m_shareBound),
                             u(m_shareSame), m_upPeak / 1048576.0, kUpBudget >> 20u, m_shareIdlePeak / 1048576.0, m_entryUs / 1000.0, m_entryMaxUs / 1000.0, u(m_entryKeys), m_entryKeyUs / 1000.0);
            std::fprintf(stderr, "[gs] native tex upscale GS-thread time: %llu takes %.1f ms (max %.2f), %llu copies made, create + upload %.1f ms "
                         "(max %.2f, %llu over 2 ms)\n",
                         u(m_upTakeN), m_upTakeUs / 1000.0, m_upTakeMaxUs / 1000.0, u(m_upMade), m_upCreateUs / 1000.0, m_upCreateMaxUs / 1000.0, u(m_upCreateSlow));
            {
                const double fields = m_upFirstField == UINT64_MAX || m_field <= m_upFirstField ? 1.0 : static_cast<double>(m_field - m_upFirstField);
                std::fprintf(stderr, "[gs] native tex upscale churn: over %.0f fields %.3f takes and %.3f results per field; results not used: %llu gone, "
                             "%llu tag, %llu version, %llu state, %llu no texels, %llu past the budget, %llu create failed; %llu deferred by the "
                             "upload cap; %llu asks of the same texture within 2 fields; %llu evictions (%.3f per field, %llu of copies used this or "
                             "the last field), %llu copies made again after an eviction\n",
                             fields, m_upTakeN / fields, m_upResults / fields, u(m_upRejGone), u(m_upRejTag), u(m_upRejVersion), u(m_upRejState),
                             u(m_upFailed - m_upCreateFailed), u(m_upBudgetOut), u(m_upCreateFailed), u(m_upDeferred), u(m_upReask2), u(m_upEvicted),
                             m_upEvicted / fields, u(m_upEvictedHot), u(m_upEvictRetaken));
            }
            std::fprintf(stderr, "[gs] native tex upscale draws: %llu with the copy (%llu px), 1x for anisotropic filtering %llu (%llu px), "
                         "1x for REGION modes %llu (%llu px), 1x for the other wrap %llu (%llu px), 1x for HD text %llu (%llu px); "
                         "item picture with the copy: %llu ai 4x (%llu px), %llu xbrz2 (%llu px); lazy ask: %llu places wanted a copy, %llu asks held; "
                         "anisotropic copy: %llu draws (%llu px) through mip levels, %llu copies made with levels\n",
                         u(m_upDraws), u(m_upPx), u(m_upAfDraws), u(m_upAfPx), u(m_upRegionDraws), u(m_upRegionPx), u(m_upWrapDraws), u(m_upWrapPx),
                         u(m_upHdTextDraws), u(m_upHdTextPx), u(m_upAiDraws), u(m_upAiPx), u(m_upPicXbrzDraws), u(m_upPicXbrzPx), u(m_upLazyWanted), u(m_upLazyHeld),
                         u(m_upAfCopyDraws), u(m_upAfCopyPx), u(m_upLevelsMade));
            if (m_afCopy == 3u)
                std::fprintf(stderr, "[gs] native anisotropic copy: the card's sampler (%ux): %llu draws (%llu px); of them %llu draws (%llu px) take their alpha from the pixel's centre\n",
                             m_device.copySamplerTaps(), u(m_upSampDraws), u(m_upSampPx), u(m_upSampAlphaDraws), u(m_upSampAlphaPx));
        }
        if (m_hdIcons)
        {
            const auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
            std::fprintf(stderr, "[gs] native hd icons at %ux: %llu textures made (PS %llu, Xbox %llu, keys %llu), %llu icon-sized PSMT4 textures checked, "
                         "%llu waited for a GPU read-back, %llu failed; %llu draws replaced (%llu px), %llu at 1x (REGION_REPEAT)\n",
                         std::min(m_scale, 8u), u(m_hdIconMade[0] + m_hdIconMade[1] + m_hdIconMade[2]), u(m_hdIconMade[0]), u(m_hdIconMade[1]),
                         u(m_hdIconMade[2]), u(m_hdIconChecked), u(m_hdIconStale), u(m_hdIconFailed), u(m_hdIconDraws), u(m_hdIconPx),
                         u(m_hdIconRepeat));
        }
        if (m_hdFont)
        {
            const auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
            const HdFont::Stats s = m_hdFont->stats();
            std::fprintf(stderr, "[gs] native hd font at %ux: %llu textures looked up (%llu read whole, %llu us), %llu palettes, %llu pictures made (%llu us on the worker), "
                                 "%llu failed, %llu dropped, %.1f MB at most; %llu draws, %llu before their picture was there, %llu waited for a GPU read-back; %llu of the dialogue font drawn with the game's letters; "
                                 "by kind: numbers %llu, box %llu, text %llu, plates %llu, title words %llu, ornament %llu, New %llu, status icons %llu, menu %llu, small print %llu\n",
                         m_scale, u(s.looked), u(s.looks), u(s.lookUs), u(s.faces), u(s.made), u(s.workUs), u(s.failed), u(s.dropped), static_cast<double>(s.peak) / 1048576.0,
                         u(m_fontDraws), u(m_fontLater), u(m_fontStale), u(m_fontOld),
                         u(m_fontKinds[HdFont::Letters]), u(m_fontKinds[HdFont::Box]), u(m_fontKinds[HdFont::Text]), u(m_fontKinds[HdFont::Panel]), u(m_fontKinds[HdFont::Title]), u(m_fontKinds[HdFont::Deco]),
                         u(m_fontKinds[8]), u(m_fontKinds[9]), u(m_fontKinds[HdFont::Menu]), u(m_fontKinds[HdFont::Print]));
        }
        if (m_spriteCover)
            std::fprintf(stderr, "[gs] native sprite cover: %llu sprites drawn over their 1x pixels at %ux, %llu of them cover none (drawn empty), "
                         "%llu left as they are (Q 0); %llu triangles (halves of axis-aligned quads); %llu sprites and triangles cut into edge bands\n",
                         static_cast<unsigned long long>(m_coverSprites), m_scale, static_cast<unsigned long long>(m_coverEmpty),
                         static_cast<unsigned long long>(m_coverLeft), static_cast<unsigned long long>(m_coverTriangles),
                         static_cast<unsigned long long>(m_coverBands));
        if (m_spriteCover)
            std::fprintf(stderr, "[gs] native sprite cover: %llu sprites and triangles without a texture kept in one piece, %llu sprites whose extended coordinates read "
                         "the bands' texels (nearest, 1x texture, 1 texel per pixel) too, %llu small added ones (spray, sparks: PS2X_NATIVE_COVER_SPARKS); the edge bands made %llu pieces (a sprite's are 2 triangles each, a triangle's 1)\n",
                         static_cast<unsigned long long>(m_coverPlain), static_cast<unsigned long long>(m_coverSame), static_cast<unsigned long long>(m_coverSparkSprites), static_cast<unsigned long long>(m_coverPieces));
    }

    bool GSRenderer::begin(const GSFrameReg &frame, const GSZbufReg &zbuf, uint32_t width, uint32_t height)
    {
        settleMask(MaskSettings);
        m_mainFrame = frame;
        m_mainZbuf = zbuf;
        m_mainWidth = width;
        m_mainHeight = height;
        m_haveMain = true;
        const uint32_t bw = std::max<uint32_t>(frame.fbw, 1u);
        Target *color = acquire(frame.fbp << 5, bw, targetFormat(frame.psm), false, height, nullptr);
        Target *depth = color ? acquire(zbuf.zbp << 5, bw, zbuf.psm, true, height, color) : nullptr;
        if (!color || !depth)
        {
            if (m_error.empty())
                m_error = "the frame buffer and the Z buffer share pages";
            return false;
        }
        return true;
    }

    bool GSRenderer::isMain(uint32_t block, uint32_t bw, uint8_t psm, bool depth) const
    {
        return m_haveMain && bw == std::max<uint32_t>(m_mainFrame.fbw, 1u) &&
               (depth ? block == (m_mainZbuf.zbp << 5) && psm == m_mainZbuf.psm
                      : block == (m_mainFrame.fbp << 5) && psm == targetFormat(m_mainFrame.psm));
    }

    uint32_t GSRenderer::rowLimit(uint32_t block, uint32_t bw, uint8_t psm, bool depth) const
    {
        if (isMain(block, bw, psm, depth))
            return m_mainHeight;
        // Whole rows of pages before the end of GS memory, at most 2048 rows.
        const uint32_t pageRows = (512u - std::min(block >> 5, 511u)) / bw;
        return std::min<uint32_t>(2048u, std::max(pageRows, 1u) * (is16(psm) ? 64u : 32u));
    }

    uint64_t GSRenderer::drawsInto(uint32_t block, uint32_t bw) const
    {
        uint64_t sum = 0;
        for (const auto &t : m_targets)
            if (!t->depth && t->block == block && t->bw == bw)
                sum += t->draws;
        return sum;
    }

    uint64_t GSRenderer::drawsIntoNow(uint32_t block, uint32_t bw)
    {
        settleMask(MaskPictureEnd);
        flush();
        uint64_t sum = 0;
        for (const auto &t : m_targets)
            if (!t->depth && t->bw == bw && t->block <= block && ((block >> 5) - (t->block >> 5)) / std::max(bw, 1u) * (is16(t->psm) ? 64u : 32u) < t->height)
                sum += t->draws; // findView's rule: the buffer starts inside it
        return sum;
    }

    GSRenderer::Target *GSRenderer::find(uint32_t block, uint32_t bw, uint8_t psm, bool depth) const
    {
        for (const auto &t : m_targets)
            if (t->block == block && t->bw == bw && t->psm == psm && t->depth == depth)
                return t.get();
        return nullptr;
    }

    GSRenderer::Target *GSRenderer::findView(uint32_t block, uint32_t bw, uint8_t psm, bool depth, uint32_t &offset) const
    {
        offset = 0;
        if (Target *t = find(block, bw, psm, depth))
            return t;
        const uint32_t pageHeight = is16(psm) ? 64u : 32u;
        for (const auto &t : m_targets)
        {
            if (t->bw != bw || t->psm != psm || t->depth != depth || block <= t->block)
                continue;
            const uint32_t pages = (block >> 5) - (t->block >> 5);
            if (pages % bw == 0 && pages / bw * pageHeight < t->height)
            {
                offset = pages / bw * pageHeight;
                return t.get();
            }
        }
        return nullptr;
    }

    GSRenderer::Target *GSRenderer::acquire(uint32_t block, uint32_t bw, uint8_t psm, bool depth, uint32_t rows, const Target *keep,
                                            uint32_t reach, uint32_t *offset)
    {
        chooseMode();
        // A view inside a target of the same layout is that target (a game draws one effect buffer as several views:
        // as targets of their own they dropped each other all the time).
        uint32_t off = 0;
        Target *found = offset ? findView(block, bw, psm, depth, off) : find(block, bw, psm, depth);
        if (found)
            block = found->block;
        if (offset)
            *offset = off;
        // begin()'s targets keep their size; others are as wide as the buffer and grow by whole pages.
        const bool main = isMain(block, bw, psm, depth);
        const uint32_t pageHeight = is16(psm) ? 64u : 32u, limit = rowLimit(block, bw, psm, depth);
        rows = std::min(std::max(rows + off, 1u), limit);
        if (found && found->height >= rows)
        {
            found->used = m_field;
            return found;
        }
        const auto roundUp = [&](uint32_t r) { return std::min(limit, (r + pageHeight - 1u) / pageHeight * pageHeight); };
        const uint32_t width = main ? m_mainWidth : std::min<uint32_t>(bw * 64u, 2048u);
        uint32_t height = main ? m_mainHeight : roundUp(rows);
        const bool taller = found != nullptr;
        if (found)
            height = std::max(height, found->height);
        // A target that has to grow goes as tall as the draw's scissor allows at once, where no other target lives:
        // drawn strip by strip, it grew a page row at a time, each a copy back, a drop and a new target. Not a new one:
        // scissors reach to 2048 rows (all of GS memory), so it starts as tall as its draw.
        if (taller && !main && reach > 0 && roundUp(reach + off) > height)
        {
            const uint32_t tall = roundUp(reach + off);
            const std::bitset<512> more = GSMemory::pagesOf(psm, block, bw, 0, 0, width, tall);
            bool free = !(keep && (keep->pages & more).any());
            for (const auto &t : m_targets)
                free = free && (t.get() == found || (t->pages & more).none());
            if (free)
                height = tall;
        }
        const uint64_t layout = (uint64_t{block} << 32u) | (uint64_t{bw} << 16u) | (uint64_t{psm} << 8u) | (depth ? 1u : 0u);
        if (!main && m_heightHints)
        {
            // As tall as it has been before, or as much of that as is free: only targets that go anyway may be there.
            const auto hint = m_heights.find(layout);
            if (hint != m_heights.end() && hint->second > height)
            {
                const std::bitset<512> needed = GSMemory::pagesOf(psm, block, bw, 0, 0, width, height);
                for (uint32_t tall = std::min(hint->second, limit); tall > height; tall -= std::min(tall, pageHeight))
                {
                    const std::bitset<512> more = GSMemory::pagesOf(psm, block, bw, 0, 0, width, tall);
                    bool free = !(keep && (keep->pages & more).any());
                    for (const auto &t : m_targets)
                        free = free && (t.get() == found || (t->pages & needed).any() || (t->pages & more).none());
                    if (free)
                    {
                        height = tall;
                        break;
                    }
                }
            }
            if (m_heights.size() >= 256u && hint == m_heights.end())
                m_heights.clear();
            uint32_t &tallest = m_heights[layout];
            tallest = std::max(tallest, height);
        }
        const std::bitset<512> pages = GSMemory::pagesOf(psm, block, bw, 0, 0, width, height);
        if (keep && (keep->pages & pages).any())
            return nullptr;
        // Pages belong to one target: the others there (and this one, too short) go back into GS memory and go.
        std::unique_ptr<Texture> grown; // grow-keep: the too-short one's pixels, copied into the new target after its load
        std::bitset<512> grownPages;
        uint32_t grownWidth = 0, grownHeight = 0;
        for (size_t i = 0; i < m_targets.size();)
        {
            Target *other = m_targets[i].get();
            if (other == found || (other->pages & pages).any())
            {
                m_syncReason = "a target there goes";
                if (!sync(*other, other->pages))
                    return nullptr;
                const bool keepPixels = other == found && m_growKeep && m_mirror && (found->block & 31u) == 0u;
                if (keepPixels)
                {
                    grownPages = found->pages & ~found->stale; // written in GS memory since: from there
                    grownWidth = found->width;
                    grownHeight = found->height;
                    m_growStalePages += (found->pages & found->stale).count();
                }
                drop(other, other == found ? "grows" : "a new target on its pages", keepPixels ? &grown : nullptr);
                continue;
            }
            ++i;
        }

        close(EndTarget); // the target's first contents go in after what is drawn so far
        Timer timer{m_stats.createMicros};
        auto t = std::make_unique<Target>();
        t->block = block;
        t->bw = bw;
        t->psm = psm;
        t->depth = depth;
        t->width = width;
        t->height = height;
        t->pages = pages;
        t->used = m_field;
        t->id = m_nextTargetId++;
        t->version = 1;
        // GS memory at 1x; the device scales it up (Vulkan on the GPU).
        const uint32_t S = m_scale;
        if (m_mirror)
        {
            // From the GPU's copy of GS memory (its pages GSMemory has newer put there first): no CPU pass.
            t->texture = m_device.createTarget(width * S, height * S, Format::R32U, nullptr);
            if (!t->texture)
            {
                m_error = m_device.error();
                return nullptr;
            }
            if (!uploadMirror(spill(*t, pages)) || !mirrorPass(GsMemoryOp::Load, *t, pages))
                return nullptr;
            if (grown && !keepGrown(*t, *grown, grownWidth, grownHeight, grownPages))
                return nullptr;
        }
        else
        {
            std::vector<uint32_t> initial;
            readMemory(*t, 0, 0, width, height, initial);
            t->texture = m_device.createTarget(width * S, height * S, m_exact ? Format::R32U : depth ? Format::D32F : Format::RGBA8, nullptr);
            if (!t->texture ||
                !m_device.writeTarget(*t->texture, Rect{0, 0, static_cast<int32_t>(width * S), static_cast<int32_t>(height * S)}, S, initial.data()))
            {
                m_error = m_device.error();
                return nullptr;
            }
        }
        ++m_stats.targetsCreated;
        event("made", *t, taller ? "taller" : nullptr);
        m_targets.push_back(std::move(t));
        return m_targets.back().get();
    }

    void GSRenderer::event(const char *what, const Target &t, const char *why)
    {
        if (m_debugLines == 0)
            return;
        --m_debugLines;
        std::fprintf(stderr, "[gs] native target %s: %s %x bw %u psm %x, %ux%u, field %llu%s%s\n", what, t.depth ? "Z" : "frame", t.block >> 5,
                     t.bw, t.psm, t.width, t.height, static_cast<unsigned long long>(m_field), why ? ": " : "", why ? why : "");
    }

    void GSRenderer::drop(Target *target, const char *why, std::unique_ptr<Texture> *keep)
    {
        ClassScope clsScope_(m_cls, NativeDeviceClasses::RenderScope); // R0d
        event("dropped", *target, why);
        close(EndTarget);
        if (m_color == target || m_depth == target)
        {
            m_color = m_depth = nullptr; // bound again by the next draw
            m_yOffset = 0;
        }
        {
            // n4-b b7: the other sources stay, in their order (the dropped one's pages were synced: decoded now).
            std::array<TexelSource, kTexelSources> parts{};
            uint32_t count = 0;
            if (m_source.target && m_source.target != target)
                parts[count++] = m_source;
            for (uint32_t i = 0; i < m_moreCount; ++i)
                if (m_moreSources[i].target != target)
                    parts[count++] = m_moreSources[i];
            m_source = count ? parts[0] : TexelSource{};
            m_moreCount = count ? count - 1u : 0u;
            for (uint32_t i = 0; i < m_moreCount; ++i)
                m_moreSources[i] = parts[i + 1u];
        }
        for (auto it = m_targets.begin(); it != m_targets.end(); ++it)
            if (it->get() == target)
            {
                if (keep)
                    *keep = std::move((*it)->texture); // freed when the taller target has copied from it
                m_targets.erase(it);
                ++m_stats.targetsDropped;
                return;
            }
    }

    bool GSRenderer::keepGrown(Target &t, Texture &old, uint32_t width, uint32_t height, const std::bitset<512> &pages)
    {
        ClassScope clsScope_(m_cls, NativeDeviceClasses::RenderSync); // R0d
        // Runs of the kept pages along each row of pages, at the scale (as mirrorPass: pages 64 pixels wide, 32 or 64
        // tall, bw to a row from the base; the same base and bw, so the same place in both targets).
        const uint32_t pageHeight = is16(t.psm) ? 64u : 32u, base = t.block >> 5, S = m_scale;
        width = std::min(width, t.width);
        height = std::min(height, t.height);
        std::array<Rect, 64> areas;
        uint32_t count = 0;
        const auto copy = [&]() {
            if (count && !m_device.copyTarget(*t.texture, old, areas.data(), count))
            {
                m_error = m_device.error();
                return false;
            }
            count = 0;
            return true;
        };
        for (uint32_t row = 0; row * pageHeight < height; ++row)
            for (uint32_t col = 0; col < t.bw;)
            {
                const auto kept = [&](uint32_t c) { return c < t.bw && c * 64u < width && pages[(base + row * t.bw + c) & 511u]; };
                if (!kept(col))
                {
                    ++col;
                    continue;
                }
                uint32_t end = col;
                while (kept(end))
                    ++end;
                if (count == areas.size() && !copy())
                    return false;
                areas[count++] = Rect{static_cast<int32_t>(col * 64u * S), static_cast<int32_t>(row * pageHeight * S),
                                      static_cast<int32_t>(std::min(end * 64u, width) * S),
                                      static_cast<int32_t>(std::min((row + 1u) * pageHeight, height) * S)};
                m_growPages += end - col;
                col = end;
            }
        if (!copy())
            return false;
        m_grewBlock = t.block;
        m_grewHeight = height;
        ++m_growTargets;
        return true;
    }

    bool GSRenderer::sync(Target &t, const std::bitset<512> &wanted)
    {
        ClassScope clsScope_(m_cls, NativeDeviceClasses::RenderSync); // R0d
        const std::bitset<512> pages = t.dirty & wanted;
        if (pages.none())
            return true;
        if (m_mirror)
            return store(t, pages); // into the GPU's copy; syncPages and writePages fetch what the CPU needs
        closeUnless(EndStore, &t);
        Timer timer{m_stats.syncMicros};
        // Pages are 64 pixels wide in every frame and Z format, 32 (64 for 16-bit) tall, bw to a row from the base.
        const uint32_t pageHeight = is16(t.psm) ? 64u : 32u, base = t.block >> 5;
        uint32_t x0 = UINT32_MAX, y0 = UINT32_MAX, x1 = 0, y1 = 0;
        for (uint32_t page = 0; page < 512; ++page)
            if (pages[page])
            {
                const uint32_t rel = (page - base) & 511u, px = rel % t.bw * 64u, py = rel / t.bw * pageHeight;
                x0 = std::min(x0, px);
                y0 = std::min(y0, py);
                x1 = std::max(x1, std::min(px + 64u, t.width));
                y1 = std::max(y1, std::min(py + pageHeight, t.height));
            }
        t.dirty &= ~pages;
        if (x0 >= x1 || y0 >= y1)
            return true;
        if (m_debugLines)
        {
            --m_debugLines;
            std::fprintf(stderr, "[gs] native read-back: %s %x bw %u psm %x, %ux%u at %u,%u, field %llu: %s\n", t.depth ? "Z" : "frame", t.block >> 5,
                         t.bw, t.psm, x1 - x0, y1 - y0, x0, y0, static_cast<unsigned long long>(m_field), m_syncReason);
        }
        const uint32_t S = m_scale, W = (x1 - x0) * S;
        std::vector<uint8_t> bytes;
        // At an upscale an exact target's centre samples are taken on the GPU (gs_texels.hlsl, raw values into
        // m_samples) and only they come back: 1/S^2 of the read-back.
        const bool sampled = S > 1 && m_exact && m_gpuTextures && t.texture->format == Format::R32U;
        if (sampled)
        {
            const uint32_t w = x1 - x0, h = y1 - y0;
            if (!m_samples || m_samples->width < w || m_samples->height < h)
            {
                const uint32_t sw = std::max(w, m_samples ? m_samples->width : 0u), sh = std::max(h, m_samples ? m_samples->height : 0u);
                m_samples.reset();
                m_samples = m_device.createTexture(sw, sh, nullptr, true);
            }
            const Rect area{0, 0, static_cast<int32_t>(w), static_cast<int32_t>(h)};
            if (!m_samples ||
                !m_device.copyTargetToTexture(*m_samples, area, *t.texture, static_cast<int32_t>(x0 * S), static_cast<int32_t>(y0 * S), S,
                                              TargetTexels{}) ||
                !m_device.readback(*m_samples, area, bytes))
            {
                m_error = m_device.error();
                return false;
            }
        }
        else
        {
            const Rect area{static_cast<int32_t>(x0 * S), static_cast<int32_t>(y0 * S), static_cast<int32_t>(x1 * S), static_cast<int32_t>(y1 * S)};
            if (!m_device.readback(*t.texture, area, bytes))
            {
                m_error = m_device.error();
                return false;
            }
        }
        const auto sample = [&](uint32_t x, uint32_t y) {
            return sampled ? (static_cast<size_t>(y - y0) * (x1 - x0) + (x - x0)) * 4
                           : (static_cast<size_t>((y - y0) * S + S / 2) * W + (x - x0) * S + S / 2) * 4;
        };
        float zScale = 1.0f, zMax = 0.0f;
        if (t.depth)
            zRange(t.psm, zScale, zMax);
        // Each GS pixel's own sample (the centre one at an upscale) back into GS memory, page by page.
        const uint8_t psm = t.depth || is16(t.psm) ? t.psm : GS_PSM_CT32;
        for (uint32_t page = 0; page < 512; ++page)
        {
            if (!pages[page])
                continue;
            const uint32_t rel = (page - base) & 511u, px = rel % t.bw * 64u, py = rel / t.bw * pageHeight;
            for (uint32_t y = py; y < std::min(py + pageHeight, t.height); ++y)
                for (uint32_t x = px; x < std::min(px + 64u, t.width); ++x)
                {
                    uint32_t v;
                    std::memcpy(&v, bytes.data() + sample(x, y), 4);
                    if (t.depth && !m_exact)
                    {
                        float normalized;
                        std::memcpy(&normalized, &v, 4);
                        v = static_cast<uint32_t>(std::clamp(static_cast<double>(normalized) / zScale + 0.5, 0.0, static_cast<double>(zMax)));
                    }
                    else if (!t.depth && is16(t.psm))
                        v = packCt16(v);
                    m_memory.write(psm, t.block, t.bw, x, y, v);
                }
        }
        if (m_anisotropy)
            m_memory.wroteTarget(pages); // a texture read from here holds a target's pixels
        m_gpuPages |= pages;
        t.used = m_field;
        ++m_stats.targetReads;
        return true;
    }

    std::bitset<512> GSRenderer::spill(const Target &t, const std::bitset<512> &pages)
    {
        // A target that starts inside a page reaches into the page after each of its own (GSMemory::pagesOf's extra).
        return (t.block & 31u) != 0u ? pages | (pages << 1) | (pages >> 511) : pages;
    }

    bool GSRenderer::gpuDecode(const GSDrawState &st) const
    {
        if (!m_mirror || onTextureDecoded) // the debugging hook wants the CPU's texels
            return false;
        switch (st.context.tex0.psm)
        {
        case GS_PSM_CT32:
        case GS_PSM_CT24:
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z32:
        case GS_PSM_Z24:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
        case GS_PSM_T8:
        case GS_PSM_T4:
        case GS_PSM_T8H:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
            return true;
        default:
            return false; // the CPU decode counts it (inexact TextureFormat)
        }
    }

    bool GSRenderer::flushMasked()
    {
        ClassScope clsScope_(m_cls, NativeDeviceClasses::RenderSync); // R0d
        return flushMasked(std::bitset<512>().set());
    }

    bool GSRenderer::flushMasked(const std::bitset<512> &pages)
    {
        ClassScope clsScope_(m_cls, NativeDeviceClasses::RenderSync); // R0d
        constexpr uint32_t kPageBytes = GSMemory::kSize / 512u;
        // The GPU ops on GS memory reach only the pages they are given (stores, loads and decodes their page sets, a
        // store's spill included): a masked page outside them can wait for the op that touches it.
        const std::bitset<512> dirty = m_mergeTouched ? m_memory.maskedPages() & pages : m_memory.maskedPages();
        if (dirty.none())
            return true;
        closeUnless(EndMasked, nullptr); // into GS memory's GPU copy alone
        Timer timer{m_stats.mirrorMicros};
        GsMemoryRange ranges[2u * kGsMemoryMergePages];
        GsMemoryOp op{};
        uint32_t slots = 0;
        const auto submit = [&]() -> bool
        {
            if (slots == 0)
                return true;
            op.kind = GsMemoryOp::Merge;
            op.constants.size[0] = 2048u;
            op.constants.size[1] = slots;
            // The copies into the slots, then the merge: in order after earlier GPU work on these pages (the device
            // keeps recorded work in order) and before any later pass, draw or read-back.
            if (!m_device.gsMemoryWrite(ranges, 2u * slots) || !m_device.gsMemoryOp(op))
            {
                m_error = m_device.error();
                return false;
            }
            ++m_stats.maskedMerges;
            m_stats.maskedPages += slots;
            slots = 0;
            op = {};
            return true;
        };
        for (uint32_t p = 0; p < 512u; ++p)
        {
            if (!dirty[p])
                continue;
            const uint32_t slot = kGsMemoryMerge + slots * kGsMemoryMergeSlotBytes;
            ranges[2u * slots] = GsMemoryRange{slot, kPageBytes, m_memory.data() + static_cast<size_t>(p) * kPageBytes};
            ranges[2u * slots + 1u] = GsMemoryRange{slot + kPageBytes, kPageBytes, const_cast<uint32_t *>(m_memory.writtenMask(p))};
            op.constants.pages[slots >> 1] |= p << ((slots & 1u) * 16u);
            // The GPU's copy now holds this page's CPU writes too (it stays newer than GSMemory's: m_cpuStale stays).
            m_mirrorVersion[p] = m_memory.pageVersion(p);
            if (++slots == kGsMemoryMergePages && !submit())
                return false;
        }
        if (!submit())
            return false;
        m_memory.clearWritten(dirty);
        return true;
    }

    bool GSRenderer::uploadMirror(const std::bitset<512> &pages)
    {
        ClassScope clsScope_(m_cls, NativeDeviceClasses::RenderSync); // R0d
        constexpr uint32_t kPageBytes = GSMemory::kSize / 512u;
        if (!flushMasked(pages))
            return false;
        std::vector<GsMemoryRange> ranges;
        uint32_t count = 0;
        const auto stale = [&](uint32_t p) { return p < 512u && pages[p] && m_mirrorVersion[p] != m_memory.pageVersion(p); };
        for (uint32_t p = 0; p < 512u;)
        {
            if (!stale(p))
            {
                ++p;
                continue;
            }
            uint32_t end = p;
            for (; stale(end); ++end)
            {
                if (m_cpuStale[end])
                {
                    // Newer in both copies: GSMemory was written without a fetch first (must not happen).
                    ++m_stats.mirrorConflicts;
                    m_cpuStale[end] = false;
                    std::bitset<512> one;
                    one[end] = true;
                    m_memory.releaseWrites(one); // GSMemory's copy goes up whole: nothing left to merge
                }
                m_mirrorVersion[end] = m_memory.pageVersion(end);
            }
            ranges.push_back(GsMemoryRange{p * kPageBytes, (end - p) * kPageBytes, m_memory.data() + static_cast<size_t>(p) * kPageBytes});
            count += end - p;
            p = end;
        }
        if (ranges.empty())
            return true;
        closeUnless(EndUpload, nullptr);
        Timer timer{m_stats.mirrorMicros};
        if (!m_device.gsMemoryWrite(ranges.data(), ranges.size()))
        {
            m_error = m_device.error();
            return false;
        }
        ++m_stats.mirrorUploads;
        m_stats.mirrorUploadPages += count;
        return true;
    }

    bool GSRenderer::clutMatchesGpu(const GSTex0Reg &tex0, const GSTexClutReg &texclut, const std::bitset<512> &stale)
    {
        constexpr uint32_t kPageBytes = GSMemory::kSize / 512u;
        // As fetch(), but into a buffer of its own: GSMemory, the stale pages and their written bits stay as the
        // load without a read-back leaves them, so the game goes on along the path that is being checked.
        if (!flushMasked())
            return false;
        closeUnless(EndFetch, nullptr);
        m_clutVerifyCopy.resize(GSMemory::kSize);
        std::vector<GsMemoryRange> ranges;
        for (uint32_t p = 0; p < 512u; ++p)
            if (stale[p])
                ranges.push_back(GsMemoryRange{p * kPageBytes, kPageBytes, m_clutVerifyCopy.data() + static_cast<size_t>(p) * kPageBytes});
        if (!m_device.gsMemoryRead(ranges.data(), ranges.size()))
        {
            m_error = m_device.error();
            return false;
        }
        return m_memory.clutMatches(tex0, texclut, stale, m_clutVerifyCopy.data());
    }

    bool GSRenderer::fetch(const std::bitset<512> &pages, FetchReason why)
    {
        ClassScope clsScope_(m_cls, NativeDeviceClasses::RenderSync); // R0d
        constexpr uint32_t kPageBytes = GSMemory::kSize / 512u;
        const std::bitset<512> wanted = pages & m_cpuStale;
        if (wanted.none())
            return true;
        if (!flushMasked()) // the GPU's copy gets GSMemory's recorded writes first: the read-back brings them along
            return false;
        closeUnless(EndFetch, nullptr);
        Timer timer{m_stats.mirrorMicros};
        std::vector<GsMemoryRange> ranges;
        for (uint32_t p = 0; p < 512u;)
        {
            if (!wanted[p])
            {
                ++p;
                continue;
            }
            uint32_t end = p;
            while (end < 512u && wanted[end])
                ++end;
            ranges.push_back(GsMemoryRange{p * kPageBytes, (end - p) * kPageBytes, m_memory.data() + static_cast<size_t>(p) * kPageBytes});
            p = end;
        }
        if (m_debugLines)
        {
            --m_debugLines;
            std::fprintf(stderr, "[gs] native GS memory read-back: %zu pages, field %llu: %s\n", wanted.count(),
                         static_cast<unsigned long long>(m_field), m_syncReason);
        }
        // Raw bytes into GSMemory, page versions unchanged: they are what the GPU's copy holds (m_mirrorVersion).
        m_memory.rawWritten(wanted); // n6-2: kept CLUT loads from these pages are void (before the read: also on failure)
        if (!m_device.gsMemoryRead(ranges.data(), ranges.size()))
        {
            m_error = m_device.error();
            return false;
        }
        m_cpuStale &= ~wanted;
        m_memory.releaseWrites(wanted); // GSMemory has these pages whole again
        ++m_stats.fetches[why];
        m_stats.fetchPages += static_cast<uint32_t>(wanted.count());
        return true;
    }

    bool GSRenderer::mirrorPass(GsMemoryOp::Kind kind, Target &t, const std::bitset<512> &pages)
    {
        ClassScope clsScope_(m_cls, NativeDeviceClasses::RenderSync); // R0d
        // The target's pixels on `pages` (as sync: pages 64 pixels wide, 32 or 64 tall, bw to a row from the base).
        const uint32_t pageHeight = is16(t.psm) ? 64u : 32u, base = t.block >> 5;
        uint32_t x0 = UINT32_MAX, y0 = UINT32_MAX, x1 = 0, y1 = 0;
        GsMemoryOp op;
        op.kind = kind;
        op.image = t.texture.get();
        GsMemoryConstants &k = op.constants;
        for (uint32_t page = 0; page < 512; ++page)
            if (pages[page])
            {
                const uint32_t rel = (page - base) & 511u, px = rel % t.bw * 64u, py = rel / t.bw * pageHeight;
                x0 = std::min(x0, px);
                y0 = std::min(y0, py);
                x1 = std::max(x1, std::min(px + 64u, t.width));
                y1 = std::max(y1, std::min(py + pageHeight, t.height));
                k.pages[page >> 5] |= 1u << (page & 31u);
            }
        if (x0 >= x1 || y0 >= y1)
            return true;
        k.block = t.block;
        k.bw = t.bw;
        k.psm = t.depth || is16(t.psm) ? t.psm : GS_PSM_CT32;
        k.flags = !t.depth && is16(t.psm) ? 1u : 0u;
        k.origin[0] = x0;
        k.origin[1] = y0;
        k.size[0] = x1 - x0;
        k.size[1] = y1 - y0;
        k.scale = m_scale;
        k.height = t.height;
        closeUnless(EndStore, &t);
        if (!m_device.gsMemoryOp(op))
        {
            m_error = m_device.error();
            return false;
        }
        return true;
    }

    bool GSRenderer::store(Target &t, const std::bitset<512> &wanted)
    {
        ClassScope clsScope_(m_cls, NativeDeviceClasses::RenderSync); // R0d
        const std::bitset<512> pages = t.dirty & wanted;
        if (pages.none())
            return true;
        closeUnless(EndStore, &t);
        // The pages it writes (in part: GS memory outside the target's pixels stays) hold GSMemory's newer copy first.
        const std::bitset<512> touched = spill(t, pages);
        if (!uploadMirror(touched))
            return false;
        if (m_debugLines)
        {
            --m_debugLines;
            std::fprintf(stderr, "[gs] native store: %s %x bw %u psm %x, %zu pages, field %llu: %s\n", t.depth ? "Z" : "frame", t.block >> 5, t.bw,
                         t.psm, pages.count(), static_cast<unsigned long long>(m_field), m_syncReason);
        }
        {
            Timer timer{m_stats.syncMicros};
            if (!mirrorPass(GsMemoryOp::Store, t, pages))
                return false;
        }
        t.dirty &= ~pages;
        // Written now (texture keys: GSMemory's page versions), in the GPU's copy only.
        m_memory.touch(touched);
        m_memory.gpuWrote(touched);
        m_cpuStale |= touched;
        for (uint32_t page = 0; page < 512; ++page)
            if (touched[page])
                m_mirrorVersion[page] = m_memory.pageVersion(page);
        m_gpuPages |= pages;
        t.used = m_field;
        ++m_stats.mirrorStores;
        return true;
    }

    bool GSRenderer::syncTargets(const std::bitset<512> &pages)
    {
        ClassScope clsScope_(m_cls, NativeDeviceClasses::RenderSync); // R0d
        flush(); // a pending draw's pages count
        for (auto &t : m_targets)
            if ((t->dirty & pages).any() && !sync(*t, pages))
                return false;
        return true;
    }

    void GSRenderer::syncPages(const std::bitset<512> &pages, FetchReason why, bool toCpu)
    {
        ClassScope clsScope_(m_cls, NativeDeviceClasses::RenderSync); // R0d
        if (syncTargets(pages) && m_mirror && toCpu)
            fetch(pages, why);
    }

    void GSRenderer::writePages(const std::bitset<512> &pages)
    {
        ClassScope clsScope_(m_cls, NativeDeviceClasses::RenderSync); // R0d
        flush(); // draws before the write land before it
        ++m_writeEpoch; // a texture made from a target before it may be out of date (setFeedbackRuns)
        for (auto &t : m_targets)
        {
            if ((t->pages & pages).none())
                continue;
            // Drawn pages the write may cover in part go back into GS memory first; then GS memory has the newer copy
            // (a target stays: dropping it made it again from GS memory at every transfer into it).
            m_syncReason = "a write through GS memory";
            if (!sync(*t, pages))
                return;
            t->stale |= pages & t->pages;
        }
        // GSMemory has every page it writes (in part) as the GPU's copy has it first (B5: GSMemory never writes a page
        // whose GPU copy is newer); with masked writes it records the bits it writes into those pages instead.
        if (m_mirror && m_maskedWrite)
            m_memory.captureWrites(pages & m_cpuStale);
        else if (m_mirror)
            fetch(pages, FetchWrite);
    }

    void GSRenderer::readMemory(const Target &t, uint32_t x0, uint32_t y0, uint32_t width, uint32_t height, std::vector<uint32_t> &out) const
    {
        // Exact mode keeps the GS's own values (frame buffer pixel, Z integer); otherwise RGBA8 and depth as Z / range.
        float zScale = 1.0f, zMax = 0.0f;
        if (t.depth)
            zRange(t.psm, zScale, zMax);
        const uint8_t psm = t.depth || is16(t.psm) ? t.psm : GS_PSM_CT32;
        out.resize(static_cast<size_t>(width) * height);
        for (uint32_t y = 0; y < height; ++y)
            for (uint32_t x = 0; x < width; ++x)
            {
                uint32_t v = m_memory.read(psm, t.block, t.bw, x0 + x, y0 + y);
                if (!t.depth && is16(t.psm))
                    v = widen16(v);
                else if (t.depth && !m_exact)
                {
                    const float normalized = static_cast<float>(v) * zScale;
                    std::memcpy(&v, &normalized, 4);
                }
                out[static_cast<size_t>(y) * width + x] = v;
            }
    }

    bool GSRenderer::refresh(Target &t)
    {
        ClassScope clsScope_(m_cls, NativeDeviceClasses::RenderSync); // R0d
        if (t.stale.none())
            return true;
        closeUnless(EndRefresh, &t);
        Timer timer{m_stats.createMicros};
        if (m_mirror)
        {
            // From the GPU's copy (GSMemory's newer pages put there first).
            if (!uploadMirror(spill(t, t.stale)) || !mirrorPass(GsMemoryOp::Load, t, t.stale))
                return false;
            t.stale.reset();
            ++t.version;
            return true;
        }
        // Runs of stale pages along each row of pages (pages are 64 pixels wide, bw to a row from the base).
        const uint32_t pageHeight = is16(t.psm) ? 64u : 32u, base = t.block >> 5, S = m_scale;
        std::vector<uint32_t> texels;
        for (uint32_t row = 0; row * pageHeight < t.height; ++row)
            for (uint32_t col = 0; col < t.bw;)
            {
                const auto stale = [&](uint32_t c) { return c < t.bw && t.stale[(base + row * t.bw + c) & 511u]; };
                if (!stale(col))
                {
                    ++col;
                    continue;
                }
                uint32_t end = col;
                while (stale(end))
                    ++end;
                const uint32_t x0 = col * 64u, x1 = std::min(end * 64u, t.width), y0 = row * pageHeight,
                               y1 = std::min(y0 + pageHeight, t.height);
                if (x0 < x1)
                {
                    readMemory(t, x0, y0, x1 - x0, y1 - y0, texels);
                    const Rect area{static_cast<int32_t>(x0 * S), static_cast<int32_t>(y0 * S), static_cast<int32_t>(x1 * S),
                                    static_cast<int32_t>(y1 * S)};
                    if (!m_device.writeTarget(*t.texture, area, S, texels.data()))
                    {
                        m_error = m_device.error();
                        return false;
                    }
                }
                col = end;
            }
        t.stale.reset();
        ++t.version;
        return true;
    }

    Texture *GSRenderer::scratchDepth(uint32_t width, uint32_t height)
    {
        auto &slot = m_scratch[{width, height}];
        if (!slot)
        {
            const std::vector<uint32_t> zero(static_cast<size_t>(width) * height, 0u);
            slot = m_device.createTarget(width, height, m_exact ? Format::R32U : Format::D32F, zero.data());
        }
        return slot.get();
    }

    bool GSRenderer::VertexSink::attach(size_t n)
    {
        m_tried = true;
        uint32_t capacity = 0;
        const uint32_t ask = static_cast<uint32_t>(std::max<size_t>(m_ask, n));
        GpuVertex *span = m_device->beginVertices(ask, capacity);
        if (!span || capacity < n)
        {
            if (span)
                m_device->endVertices(0);
            ++m_stats->spanMisses;
            return false;
        }
        m_span = span;
        m_size = 0;
        m_cap = capacity;
        ++m_stats->spanScopes;
        return true;
    }

    void GSRenderer::VertexSink::spill()
    {
        // Rare: the scope's vertices so far to host memory (read back once), the span given back unused. The device makes its
        // next buffers larger, and later spans ask for no more than before: when every span asked for twice what had not
        // fitted, no buffer had that much left after the first scope, so from one spill on every scope sent what was recorded
        // and waited for the GPU (the plaza of Grand Chokmah: 9 to 11 waits a field, for the rest of the session). A device
        // whose buffers do not grow (Direct3D 12) keeps being asked for twice as much.
        m_host.assign(m_span, m_span + m_size);
        m_device->endVertices(0);
        if (!m_device->growVertices())
            m_ask = static_cast<uint32_t>(std::min<size_t>(std::max<size_t>(size_t(m_ask) * 2u, m_size * 2u), size_t(1) << 20));
        m_span = nullptr;
        m_size = m_cap = 0;
        ++m_stats->spanSpills;
    }

    void GSRenderer::VertexSink::end(size_t count)
    {
        if (!m_span)
            return;
        m_device->endVertices(static_cast<uint32_t>(count));
        m_stats->spanVertices += count;
        m_span = nullptr;
        m_size = m_cap = 0;
    }

    bool GSRenderer::open()
    {
        ClassScope clsScope_(m_cls, NativeDeviceClasses::RenderScope); // R0d
        if (m_open)
            return true;
        if (!m_color)
            return false;
        Texture *depth = m_depth ? m_depth->texture.get() : scratchDepth(m_color->texture->width, m_color->texture->height);
        if (!depth || (!m_scopeDefer && !m_device.beginFrame(*m_color->texture, *depth)))
        {
            m_error = m_device.error();
            return false;
        }
        m_scopeColor = m_color->texture.get();
        m_scopeDepth = depth;
        m_open = true;
        ++m_stats.scopes;
        if (m_color->id == m_lastScopeTarget)
            ++m_stats.sameTargetScopes;
        m_lastScopeTarget = m_color->id;
        m_scopeDraws = m_stats.draws;
        m_bindIdle = false;
        return true;
    }

    void GSRenderer::close(ScopeEnd why)
    {
        ClassScope clsScope_(m_cls, NativeDeviceClasses::RenderScope); // R0d
        flush();
        if (m_shadowHold)
            shadowRelease(); // then this is a scope of draws recorded at once
        if (!m_open)
        {
            if (m_scopeDefer && m_pendingVertices.empty())
                m_pendingVertices.clear(); // n5-4 part 2: a span opened for a batch no scope took ends here
            return;
        }
        m_open = false;
        ++m_stats.scopeEnds[why];
        if (m_stats.draws == m_scopeDraws)
            ++m_stats.emptyScopes;
        if (m_scopeDefer)
        {
            // The kept draws as one rendering scope (none without a draw), after the ops that went in before them.
            if (!m_pending.empty())
            {
                static const bool traceCut = std::getenv("PS2X_SHADOW_TRACE") != nullptr;
                if (traceCut && m_shadowState != ShadowState::None)
                    std::fprintf(stderr, "[shadow-trace] scope ends in the middle: reason %d, state %d, presents waiting %u\n", static_cast<int>(why), static_cast<int>(m_shadowState), m_trimOwed);
                if (m_shadowState != ShadowState::None || !m_shadows.empty())
                    shadowPass();
                if (!m_device.beginFrame(*m_scopeColor, *m_scopeDepth))
                    m_error = m_device.error();
                else
                {
                    for (PendingDraw &p : m_pending)
                    {
                        if (p.draw.vertexCount && !p.draw.pipeline.vu1 && p.draw.pipeline.shadow == 0u)
                            p.draw.vertices = m_pendingVertices.data() + p.vertices;
                        if (p.draw.boxCount)
                            p.draw.boxes = m_pendingBoxes.data() + p.boxes;
                        m_device.draw(p.draw);
                    }
                    if (!m_device.endFrame())
                        m_error = m_device.error();
                }
            }
            m_pending.clear();
            m_pendingBoxes.clear();
            m_pendingVertices.clear();
            m_batchStart = 0; // flush() above issued the pending batch
            m_pendingTextures.clear();
            m_emitSource = nullptr;
            m_shadows.clear();
            m_shadowState = ShadowState::None;
            m_shadowReleaseDue = false;
        }
        else if (!m_device.endFrame())
            m_error = m_device.error();
        m_scopeColor = m_scopeDepth = nullptr;
        m_vuBuffers.clear(); // the frame's GPU work is finished
    }

    void GSRenderer::closeUnless(ScopeEnd why, const Target *a, const Target *b)
    {
        ClassScope clsScope_(m_cls, NativeDeviceClasses::RenderScope); // R0d
        flush(); // the pending primitive first (it may open the scope)
        if (!m_open)
            return;
        const auto touches = [this](const Target *t)
        { return t && (t->texture.get() == m_scopeColor || t->texture.get() == m_scopeDepth); };
        if (!m_scopeDefer || touches(a) || touches(b))
        {
            close(why);
            return;
        }
        shadowLiveEnd();
        // The draws kept so far read neither GS memory's GPU copy nor what the op writes: it goes in before them.
        if (!m_pending.empty())
            ++m_stats.hoisted;
    }

    Texture *GSRenderer::refillTexture(CachedTexture &slot, bool whole)
    {
        ClassScope clsScope_(m_cls, NativeDeviceClasses::RenderTexture); // R0d
        flush(); // the pending primitive reads the old texels
        Texture *texture = slot.texture.get();
        if (!m_open || !m_scopeDefer || !m_pendingTextures.count(texture))
        {
            closeUnless(EndRefill, nullptr);
            return texture;
        }
        if (whole && !(slot.spare && m_pendingTextures.count(slot.spare.get())))
        {
            shadowLiveEnd();
            // The kept draws go on reading the old texture; the new texels go into the other one.
            if (!slot.spare)
            {
                slot.spare = m_device.createTexture(texture->width, texture->height, nullptr, slot.storage);
                if (!slot.spare)
                {
                    m_error = m_device.error();
                    return nullptr;
                }
                m_textureBytes += slot.bytes;
                slot.bytes *= 2u;
            }
            std::swap(slot.texture, slot.spare);
            ++m_stats.renamed;
            return slot.texture.get();
        }
        ++m_stats.renameClosed;
        ++m_stats.renameWhy[whole ? 1 : 0];
        close(EndRefill); // in order: the draws before read the old texels
        return texture;
    }

    namespace
    {
        // PS2X_NATIVE_DRAW_TRACE state (file-local: the class layout stays as main's).
        struct DrawTraceState
        {
            bool on = false;
            uint64_t field = 0;
            uint32_t index = 0;
            std::map<const Texture *, std::vector<uint8_t>> shadow; // the last look at each colour target (RGBA bytes, whole target)
            // The texture of the draw being made (texture() fills it when the trace is on), printed with that draw's line.
            struct TexInfo
            {
                bool set = false, hit = false, scaled = false, gpuDecode = false, cpuDecode = false, storage = false, whole = false;
                uint32_t tbp0 = 0, tbw = 0, psm = 0, cpsm = 0, csm = 0, csa = 0, w = 0, h = 0, wms = 0, wmt = 0, ts = 1, bands = 0, parts = 0;
                uint32_t mode[4] = {}, block[4] = {}, tpsm[4] = {};
                uint64_t tid[4] = {};
                int32_t area[4][4] = {};
            } tex;
        } g_drawTrace;
    }

    namespace
    {
        // PS2X_NATIVE_DRAW_TRACE: what texture() made for this draw (TEX0, its target sources, decode path), kept for traceDraw.
        template <class State, class Parts>
        void traceTextureInfo(const State &st, const Parts &parts, uint32_t partCount, uint32_t wms, uint32_t wmt, uint32_t ts, bool hit, bool gpu, bool cpu,
                              uint32_t bands, bool storage, bool whole)
        {
            auto &x = g_drawTrace.tex;
            x = {};
            x.set = true;
            x.hit = hit;
            x.gpuDecode = gpu;
            x.cpuDecode = cpu;
            x.storage = storage;
            x.whole = whole;
            x.tbp0 = static_cast<uint32_t>(st.context.tex0.tbp0);
            x.tbw = static_cast<uint32_t>(st.context.tex0.tbw);
            x.psm = static_cast<uint32_t>(st.context.tex0.psm);
            x.cpsm = static_cast<uint32_t>(st.context.tex0.cpsm);
            x.csm = static_cast<uint32_t>(st.context.tex0.csm);
            x.csa = static_cast<uint32_t>(st.context.tex0.csa);
            x.w = st.textureWidth;
            x.h = st.textureHeight;
            x.wms = wms;
            x.wmt = wmt;
            x.ts = ts;
            x.scaled = ts > 1u;
            x.bands = bands;
            x.parts = std::min<uint32_t>(partCount, 4u);
            for (uint32_t i = 0; i < x.parts; ++i)
            {
                x.mode[i] = parts[i].how.mode;
                x.block[i] = parts[i].target->block;
                x.tpsm[i] = parts[i].target->psm;
                x.tid[i] = parts[i].target->id;
                x.area[i][0] = parts[i].area.x0;
                x.area[i][1] = parts[i].area.y0;
                x.area[i][2] = parts[i].area.x1;
                x.area[i][3] = parts[i].area.y1;
            }
        }
    }

    void GSRenderer::setDrawTrace(bool on, uint64_t field)
    {
        settleMask(MaskSettings);
        if (g_drawTrace.on && !on)
            std::fprintf(stderr, "[gs] draw-trace f%llu: end, %u draws\n", static_cast<unsigned long long>(g_drawTrace.field), g_drawTrace.index);
        if (on && !g_drawTrace.on)
            std::fprintf(stderr, "[gs] draw-trace f%llu: begin (scale %u, exact %d)\n", static_cast<unsigned long long>(field), m_scale, m_exact ? 1 : 0);
        g_drawTrace.on = on;
        g_drawTrace.field = field;
        if (on)
            g_drawTrace.index = 0;
    }

    void GSRenderer::traceMark(uint64_t tick)
    {
        settleMask(MaskSettings);
        if (g_drawTrace.on)
            std::fprintf(stderr, "[gs] draw-trace f%llu: boundary at vsync tick %llu after %u draws\n", static_cast<unsigned long long>(g_drawTrace.field),
                         static_cast<unsigned long long>(tick), g_drawTrace.index);
    }

    namespace
    {
        // PS2X_NATIVE_DRAW_TRACE: a CPU reference of a two-triangle sprite (6 vertices, colour flat, S/T/Q affine): what the pixel
        // shader should produce from the read-back texture, as the mean over the sprite's pixels, next to the device's own result
        // there, with the texture sampled (a) as gs_draw.hlsl's scaled path (texScale), (b) as the 1x path (texScale ignored).
        void traceReference(const Draw &d, const std::vector<uint8_t> &tex, uint32_t tw, uint32_t th, const std::vector<uint8_t> &now, const Rect &a, uint32_t scale)
        {
            const GpuVertex *v = d.vertices;
            const double det = (v[1].x - v[0].x) * (v[2].y - v[0].y) - (v[2].x - v[0].x) * (v[1].y - v[0].y);
            if (std::fabs(det) < 1.0e-6)
                return;
            const auto plane = [&](float a0, float a1, float a2, double &ax, double &ay) {
                ax = ((a1 - a0) * (v[2].y - v[0].y) - (a2 - a0) * (v[1].y - v[0].y)) / det;
                ay = ((a2 - a0) * (v[1].x - v[0].x) - (a1 - a0) * (v[2].x - v[0].x)) / det;
            };
            double sx, sy, tx, ty, qx, qy;
            plane(v[0].s, v[1].s, v[2].s, sx, sy);
            plane(v[0].t, v[1].t, v[2].t, tx, ty);
            plane(v[0].q, v[1].q, v[2].q, qx, qy);
            float xmin = v[0].x, xmax = v[0].x, ymin = v[0].y, ymax = v[0].y;
            for (int i = 1; i < 6; ++i)
            {
                xmin = std::min(xmin, v[i].x);
                xmax = std::max(xmax, v[i].x);
                ymin = std::min(ymin, v[i].y);
                ymax = std::max(ymax, v[i].y);
            }
            const int32_t tsz = static_cast<int32_t>(d.constants.texSize & 0xFFFFu), tsh = static_cast<int32_t>(d.constants.texSize >> 16);
            const uint32_t flags = d.constants.flags, ts = std::max(1u, d.constants.texScale);
            const uint32_t wms = (flags >> 6) & 3u, wmt = (flags >> 8) & 3u;
            const bool linear = (flags & (1u << 5)) != 0u;
            const auto wrap1 = [](int c, int size, uint32_t mode, uint32_t region) {
                const int lo = static_cast<int>(region & 0xFFFFu), hi = static_cast<int>(region >> 16);
                if (mode == 0u)
                    return c & (size - 1);
                if (mode == 1u)
                    return std::clamp(c, 0, size - 1);
                if (mode == 2u)
                    return std::clamp(c, lo, hi);
                return (c & lo) | hi;
            };
            const auto wrapS = [](int c, int size, uint32_t mode, uint32_t region, int s) {
                const int n = size * s;
                if (mode == 0u)
                    return ((c % n) + n) % n;
                if (mode == 1u)
                    return std::clamp(c, 0, n - 1);
                return std::clamp(c, static_cast<int>(region & 0xFFFFu) * s, static_cast<int>(region >> 16) * s + s - 1);
            };
            const auto texel = [&](int u, int vv, float out[4]) {
                u = std::clamp(u, 0, static_cast<int>(tw) - 1);
                vv = std::clamp(vv, 0, static_cast<int>(th) - 1);
                const uint8_t *p = tex.data() + (static_cast<size_t>(vv) * tw + u) * 4u;
                for (int k = 0; k < 4; ++k)
                    out[k] = static_cast<float>(p[k]);
            };
            const auto sample = [&](double u, double w, bool scaled, float out[4]) {
                const int S = scaled ? static_cast<int>(ts) : 1;
                const double pu = u * S, pv = w * S;
                const auto W = [&](int c, int size, uint32_t mode, uint32_t region) { return scaled ? wrapS(c, size, mode, region, S) : wrap1(c, size, mode, region); };
                if (!linear)
                {
                    texel(W(static_cast<int>(std::floor(pu)), tsz, wms, d.constants.clampU), W(static_cast<int>(std::floor(pv)), tsh, wmt, d.constants.clampV), out);
                    return;
                }
                const double qu = pu - 0.5, qv = pv - 0.5, iu = std::floor(qu), iv = std::floor(qv), fu = qu - iu, fv = qv - iv;
                const int u0 = W(static_cast<int>(iu), tsz, wms, d.constants.clampU), u1 = W(static_cast<int>(iu) + 1, tsz, wms, d.constants.clampU);
                const int v0 = W(static_cast<int>(iv), tsh, wmt, d.constants.clampV), v1 = W(static_cast<int>(iv) + 1, tsh, wmt, d.constants.clampV);
                float c00[4], c10[4], c01[4], c11[4];
                texel(u0, v0, c00);
                texel(u1, v0, c10);
                texel(u0, v1, c01);
                texel(u1, v1, c11);
                for (int k = 0; k < 4; ++k)
                {
                    const double top = c00[k] + (c10[k] - c00[k]) * fu, bottom = c01[k] + (c11[k] - c01[k]) * fu;
                    out[k] = static_cast<float>(std::floor(top + (bottom - top) * fv + 0.5));
                }
            };
            const int32_t aw = a.x1 - a.x0;
            double sumA[4] = {}, sumS[4] = {}, sumU[4] = {}, sumN[4] = {};
            uint64_t n = 0;
            for (int32_t py = a.y0; py < a.y1; ++py)
                for (int32_t px = a.x0; px < a.x1; ++px)
                {
                    const double gx = (px + 0.5) / scale, gy = (py + 0.5) / scale;
                    if (gx < xmin || gx >= xmax || gy < ymin || gy >= ymax)
                        continue;
                    const double dx = gx - v[0].x, dy = gy - v[0].y;
                    const double q = v[0].q + qx * dx + qy * dy;
                    const double u = (v[0].s + sx * dx + sy * dy) / (std::fabs(q) > 1.0e-8 ? q : 1.0) * tsz;
                    const double w = (v[0].t + tx * dx + ty * dy) / (std::fabs(q) > 1.0e-8 ? q : 1.0) * tsh;
                    float cs[4], cu[4];
                    sample(u, w, true, cs);
                    sample(u, w, false, cu);
                    const uint8_t *o = now.data() + (static_cast<size_t>(py - a.y0) * aw + (px - a.x0)) * 4u;
                    for (int k = 0; k < 4; ++k)
                    {
                        sumA[k] += o[k];
                        sumS[k] += std::min(255.0f, cs[k] * (k == 0 ? v[0].r : k == 1 ? v[0].g : k == 2 ? v[0].b : v[0].a) / 128.0f);
                        sumU[k] += std::min(255.0f, cu[k] * (k == 0 ? v[0].r : k == 1 ? v[0].g : k == 2 ? v[0].b : v[0].a) / 128.0f);
                        sumN[k] += cs[k];
                    }
                    ++n;
                }
            if (n == 0)
                return;
            const double m = static_cast<double>(n);
            std::fprintf(stderr, "; ref over %llu px: device %.1f %.1f %.1f %.1f; scaled-path %.1f %.1f %.1f %.1f (unmodulated %.1f %.1f %.1f %.1f); texScale-ignored %.1f %.1f %.1f %.1f",
                         static_cast<unsigned long long>(n), sumA[0] / m, sumA[1] / m, sumA[2] / m, sumA[3] / m, sumS[0] / m, sumS[1] / m, sumS[2] / m, sumS[3] / m,
                         sumN[0] / m, sumN[1] / m, sumN[2] / m, sumN[3] / m, sumU[0] / m, sumU[1] / m, sumU[2] / m, sumU[3] / m);
        }
    }

    void GSRenderer::traceDraw(const Draw &d)
    {
        if (!m_open || !m_scopeColor || !m_scopeDepth)
            return;
        Texture &c = *const_cast<Texture *>(m_scopeColor);
        const int32_t W = static_cast<int32_t>(c.width), H = static_cast<int32_t>(c.height);
        const Rect a{std::clamp(d.scissor.x0, 0, W), std::clamp(d.scissor.y0, 0, H), std::clamp(d.scissor.x1, 0, W), std::clamp(d.scissor.y1, 0, H)};
        if (g_drawTrace.index >= 20000u) // bounded: a window of many fields would read back for minutes
        {
            if (g_drawTrace.index++ == 20000u)
                std::fprintf(stderr, "[gs] draw-trace f%llu: limit of 20000 draws reached, the rest of the window is not traced\n", static_cast<unsigned long long>(g_drawTrace.field));
            return;
        }
        const uint32_t index = g_drawTrace.index++;
        std::vector<uint8_t> now;
        bool ok = false;
        if (!m_device.endFrame())
        {
            m_error = m_device.error();
            return;
        }
        if (a.x1 > a.x0 && a.y1 > a.y0)
            ok = m_device.readback(c, a, now);
        // The draw's texture (when the device can read it back: made from a target or on the GPU): means of the whole texture and
        // of its rows above/below the first target part's last row.
        std::vector<uint8_t> texBytes;
        bool texOk = false;
        uint32_t texW = 0, texH = 0;
        if (d.texture && g_drawTrace.tex.set && g_drawTrace.tex.storage)
        {
            Texture &tx = *const_cast<Texture *>(d.texture);
            texW = tx.width;
            texH = tx.height;
            if (static_cast<uint64_t>(texW) * texH <= (4u << 20u))
                texOk = m_device.readback(tx, Rect{0, 0, static_cast<int32_t>(texW), static_cast<int32_t>(texH)}, texBytes) &&
                        texBytes.size() == static_cast<size_t>(texW) * texH * 4u;
        }
        if (!m_device.beginFrame(c, *m_scopeDepth))
        {
            m_error = m_device.error();
            return;
        }
        const uint32_t aw = static_cast<uint32_t>(a.x1 - a.x0), ah = static_cast<uint32_t>(a.y1 - a.y0);
        if (!ok || aw * ah == 0 || now.size() != static_cast<size_t>(aw) * ah * 4u)
        {
            std::fprintf(stderr, "[gs] draw-trace f%llu d%u: no read-back (area %dx%d, %zu bytes)\n", static_cast<unsigned long long>(g_drawTrace.field), index,
                         a.x1 - a.x0, a.y1 - a.y0, now.size());
            return;
        }
        std::vector<uint8_t> &shadow = g_drawTrace.shadow[&c];
        const bool first = shadow.size() != static_cast<size_t>(W) * static_cast<size_t>(H) * 4u;
        if (first)
            shadow.assign(static_cast<size_t>(W) * static_cast<size_t>(H) * 4u, 0u);
        uint64_t changed = 0, sum[4] = {}, all[4] = {}, delta = 0, hash = 1469598103934665603ull;
        for (uint32_t y = 0; y < ah; ++y)
        {
            const uint8_t *row = now.data() + static_cast<size_t>(y) * aw * 4u;
            uint8_t *old = shadow.data() + (static_cast<size_t>(a.y0) + y) * static_cast<size_t>(W) * 4u + static_cast<size_t>(a.x0) * 4u;
            for (uint32_t x = 0; x < aw; ++x)
            {
                const uint8_t *p = row + 4u * x;
                uint8_t *o = old + 4u * x;
                bool diff = false;
                for (int k = 0; k < 4; ++k)
                {
                    all[k] += p[k];
                    hash = (hash ^ p[k]) * 1099511628211ull;
                    if (p[k] != o[k])
                    {
                        diff = true;
                        delta += p[k] > o[k] ? p[k] - o[k] : o[k] - p[k];
                    }
                }
                if (diff)
                {
                    ++changed;
                    for (int k = 0; k < 4; ++k)
                        sum[k] += p[k];
                    std::memcpy(o, p, 4);
                }
            }
        }
        const double n = static_cast<double>(aw) * ah, ch = static_cast<double>(std::max<uint64_t>(changed, 1));
        const PipelineKey &pk = d.pipeline;
        std::fprintf(stderr,
                     "[gs] draw-trace f%llu d%u: target %llu %dx%d area %d,%d-%d,%d changed %llu of %.0f%s; mean RGBA of changed %.1f %.1f %.1f %.1f, dmean %.2f; "
                     "area mean %.1f %.1f %.1f %.1f; hash %016llx; pipe %05x flags %06x alpha %x test %x fbmsk %08x tex %ux%u vtx %u\n",
                     static_cast<unsigned long long>(g_drawTrace.field), index, static_cast<unsigned long long>(m_color ? m_color->id : 0), W, H, a.x0, a.y0, a.x1, a.y1,
                     static_cast<unsigned long long>(changed), n, first ? " (first look)" : "", sum[0] / ch, sum[1] / ch, sum[2] / ch, sum[3] / ch,
                     static_cast<double>(delta) / ch, all[0] / n, all[1] / n, all[2] / n, all[3] / n, static_cast<unsigned long long>(hash), pk.packed(),
                     d.constants.flags, d.constants.alpha, d.constants.test, d.constants.fbmsk, d.texture ? d.constants.texSize & 0xFFFFu : 0u,
                     d.texture ? d.constants.texSize >> 16 : 0u, d.vertexCount);
        if (d.texture && g_drawTrace.tex.set)
        {
            const auto &x = g_drawTrace.tex;
            std::fprintf(stderr,
                         "[gs] draw-trace f%llu d%u tex: tbp0 %x tbw %u psm %x %ux%u cpsm %u csm %u csa %u clamp %u %u scale %u %s%s%s%s%s bands %u parts %u",
                         static_cast<unsigned long long>(g_drawTrace.field), index, x.tbp0, x.tbw, x.psm, x.w, x.h, x.cpsm, x.csm, x.csa, x.wms, x.wmt, x.ts,
                         x.hit ? "cached " : "", x.gpuDecode ? "gpu-decode " : "", x.cpuDecode ? "cpu-decode " : "", x.storage ? "storage " : "",
                         x.whole ? "whole " : "", x.bands, x.parts);
            for (uint32_t i = 0; i < x.parts; ++i)
                std::fprintf(stderr, "; part%u target %llu block %x psm %x how %u area %d,%d-%d,%d", i, static_cast<unsigned long long>(x.tid[i]), x.block[i],
                             x.tpsm[i], x.mode[i], x.area[i][0], x.area[i][1], x.area[i][2], x.area[i][3]);
            if (texOk)
            {
                const uint32_t split = x.parts ? std::min<uint32_t>(texH, static_cast<uint32_t>(std::max(0, x.area[0][3])) * x.ts) : texH;
                uint64_t top[4] = {}, low[4] = {}, hashTex = 1469598103934665603ull, hashTop = 1469598103934665603ull;
                for (uint32_t y = 0; y < texH; ++y)
                    for (uint32_t xx = 0; xx < texW; ++xx)
                        for (int k = 0; k < 4; ++k)
                        {
                            const uint8_t v = texBytes[(static_cast<size_t>(y) * texW + xx) * 4u + k];
                            (y < split ? top : low)[k] += v;
                            hashTex = (hashTex ^ v) * 1099511628211ull;
                            if (y < split)
                                hashTop = (hashTop ^ v) * 1099511628211ull;
                        }
                const double nt = std::max<double>(1.0, static_cast<double>(texW) * split), nl = std::max<double>(1.0, static_cast<double>(texW) * (texH - split));
                std::fprintf(stderr, "; texels %ux%u rows<%u mean %.1f %.1f %.1f %.1f; rest mean %.1f %.1f %.1f %.1f; hash %016llx; top hash %016llx", texW, texH, split, top[0] / nt, top[1] / nt,
                             top[2] / nt, top[3] / nt, low[0] / nl, low[1] / nl, low[2] / nl, low[3] / nl, static_cast<unsigned long long>(hashTex), static_cast<unsigned long long>(hashTop));
            }
            // The draw's own inputs: its constants (clamp regions, texSize, scale) and up to 6 vertices (position, colour, uv).
            std::fprintf(stderr, "; clampU %x clampV %x texScale %u exactFlags %x", d.constants.clampU, d.constants.clampV, d.constants.texScale, d.constants.exactFlags);
            if (d.vertices)
                for (uint32_t i = 0; i < d.vertexCount && i < 6u; ++i)
                {
                    const GpuVertex &v = d.vertices[i];
                    std::fprintf(stderr, "; v%u xyz %.1f %.1f %.1f rgba %.1f %.1f %.1f %.1f stq %.4f %.4f %.4f", i, v.x, v.y, v.z, v.r, v.g, v.b, v.a, v.s, v.t, v.q);
                }
            if (texOk && d.vertices && d.vertexCount == 6u && (d.constants.flags & (1u << 17)) == 0u && (d.pipeline.packed() & ~(1u << 22)) == 0x10000u && (d.constants.test & 1u) == 0u &&
                (d.constants.flags & 0xCu) == 0u && d.constants.fbmsk == 0u) // blend off, no alpha test, tfx 0, no frame mask: the draw is its texture's modulate
                traceReference(d, texBytes, texW, texH, now, a, m_scale);
            std::fputc('\n', stderr);
        }
    }

    void GSRenderer::emit(const Draw &d)
    {
        if (!m_scopeDefer)
        {
            m_device.draw(d);
            if (g_drawTrace.on)
                traceDraw(d);
            return;
        }
        PendingDraw p{d, 0};
        p.draw.vertices = nullptr;
        if (d.vertexCount && !d.pipeline.vu1 && d.vertices)
        {
            m_batchKept = true; // flush() keeps the tail of m_pendingVertices (setVertexDirect)
            if (m_vertexDirect && d.vertices == m_pendingVertices.data() + m_batchStart)
                p.vertices = m_batchStart; // n5-4: the batch is there already (both alpha test passes)
            else
            {
                if (d.vertices != m_emitSource || d.vertexCount != m_emitCount)
                {
                    m_emitSource = d.vertices;
                    m_emitCount = d.vertexCount;
                    m_emitOffset = m_pendingVertices.size();
                    m_pendingVertices.insert_end(d.vertices, d.vertices + d.vertexCount);
                    m_stats.copiedVertices += d.vertexCount;
                }
                p.vertices = m_emitOffset;
            }
        }
        if (d.boxCount)
        {
            p.boxes = m_pendingBoxes.size();
            m_pendingBoxes.insert(m_pendingBoxes.end(), d.boxes, d.boxes + d.boxCount);
        }
        if (d.texture)
            m_pendingTextures.insert(d.texture);
        m_pending.push_back(p);
        if (m_shadowState != ShadowState::None)
            shadowKept();
    }

    bool GSRenderer::bind(const GSDrawState &st, uint32_t rows)
    {
        ClassScope clsScope_(m_cls, NativeDeviceClasses::RenderBind); // R0d
        const GSContext &c = st.context;
        const uint32_t bw = std::max<uint32_t>(c.frame.fbw, 1u), colorBlock = c.frame.fbp << 5, zBlock = c.zbuf.zbp << 5;
        const uint8_t colorPsm = targetFormat(c.frame.psm);
        const bool z = usesDepth(c);
        rows = std::min(rows, rowLimit(colorBlock, bw, colorPsm, false));
        const uint32_t reach = std::min<uint32_t>(c.scissor.y1 + 1u, rowLimit(colorBlock, bw, colorPsm, false));
        // battle-hitch-1222: the draw only tests against a Z buffer that would have to be made on the pages of the picture shown (setDepthOnShown).
        // height: the colour target's, as the Z target would be made.
        const auto zOnShown = [&](uint32_t height)
        {
            constexpr uint64_t kShownFields = 8;
            if (!m_depthOnShown || !c.zbuf.zmask || find(zBlock, bw, c.zbuf.psm, true))
                return false;
            const std::bitset<512> pages = GSMemory::pagesOf(c.zbuf.psm, zBlock, bw, 0, 0, bw * 64u, std::min(std::max(height, 1u), rowLimit(zBlock, bw, c.zbuf.psm, true)));
            for (const auto &t : m_targets)
                if (!t->depth && t->shown != 0u && t->shown + kShownFields > m_field && (t->pages & pages).any())
                    return true;
            return false;
        };
        // Bound already (a draw without Z keeps whatever Z buffer is bound: it does not touch it), and no page written
        // through GS memory since. Bound without its Z buffer by the rule above: only for draws that do not write Z.
        if (m_color && m_bound.colorBlock == colorBlock && m_bound.bw == bw && m_bound.colorPsm == colorPsm &&
            m_color->height >= m_yOffset + rows && (!z || (m_bound.z && (!m_bound.zSkipped || c.zbuf.zmask) && m_bound.zBlock == zBlock && m_bound.zPsm == c.zbuf.psm)) &&
            m_color->stale.none() && (!m_depth || m_depth->stale.none()))
            return true;
        const bool sameColor = m_color && m_bound.colorBlock == colorBlock && m_bound.bw == bw && m_bound.colorPsm == colorPsm;
        if (m_open)
        {
            // n4-b b4: the first draw with Z on the bound colour target of a scope whose draws so far had none (no Z
            // write, no Z test that depends on the buffer) takes the Z buffer into the open scope: those draws read and
            // write the same texels with it attached as with the scratch buffer, and its pending device ops (refresh)
            // go in before the scope's draws as other ops do.
            if (m_zJoin && m_scopeDefer && sameColor && z && !m_bound.z && m_yOffset == 0 && m_color->height >= rows &&
                m_color->stale.none() && !zOnShown(m_color->height))
            {
                Target *const color = m_color;
                Target *depth = acquire(zBlock, bw, c.zbuf.psm, true, color->height, color);
                if (!depth && !m_error.empty())
                    return false;
                if (depth && m_open && m_color == color && depth->texture->width >= color->texture->width &&
                    depth->texture->height >= color->texture->height && !m_pendingTextures.count(depth->texture.get()))
                {
                    if (!refresh(*depth))
                        return false;
                    if (m_open && m_color == color && color->stale.none())
                    {
                        m_depth = depth;
                        shadowLiveEnd();
                        m_scopeDepth = depth->texture.get();
                        m_bound.z = true;
                        m_bound.zBlock = zBlock;
                        m_bound.zPsm = c.zbuf.psm;
                        zRange(depth->psm, m_depthScale, m_zMax);
                        ++m_stats.zJoined;
                        return true;
                    }
                }
            }
            if (m_open)
                ++m_stats.bindEnds[!sameColor                                                         ? 0
                                   : z && !m_bound.z                                                  ? 1
                                   : z && (m_bound.zBlock != zBlock || m_bound.zPsm != c.zbuf.psm) ? 2
                                   : m_color->height < m_yOffset + rows                               ? 3
                                                                                                      : 4];
        }
        close(EndTarget);
        if (m_bindIdle)
            ++m_stats.idleBinds;
        // A draw without Z may draw into a view inside a bigger target (findView); with Z, colour and Z share coordinates.
        uint32_t offset = 0;
        Target *color = acquire(colorBlock, bw, colorPsm, false, rows, nullptr, reach, z ? nullptr : &offset);
        if (!color)
            return false;
        Target *depth = nullptr;
        const bool zSkipped = z && zOnShown(color->height);
        if (zSkipped)
        {
            ++m_stats.inexact[DepthOnFrame];
            if (m_depthOnShownBinds++ == 0u)
                std::fprintf(stderr, "[gs] native depth on the shown picture: first draw without it at field %llu (frame %x, Z %x psm %x)\n",
                             static_cast<unsigned long long>(m_field), c.frame.fbp, c.zbuf.zbp, c.zbuf.psm);
        }
        else if (z)
        {
            depth = acquire(zBlock, bw, c.zbuf.psm, true, color->height, color);
            if (!depth && !m_error.empty())
                return false;
            if (depth && (depth->texture->width < color->texture->width || depth->texture->height < color->texture->height))
                depth = nullptr;
            if (!depth)
                ++m_stats.inexact[DepthOnFrame];
        }
        if (!refresh(*color) || (depth && !refresh(*depth)))
            return false;
        m_color = color;
        m_depth = depth;
        m_yOffset = offset;
        m_bound = {colorBlock, bw, zBlock, colorPsm, c.zbuf.psm, z, zSkipped};
        m_width = color->width;
        m_height = color->height;
        zRange(depth ? depth->psm : c.zbuf.psm, m_depthScale, m_zMax);
        m_bindIdle = true;
        return true;
    }

    void GSRenderer::prepareTexture(const GSDrawState &st)
    {
        ClassScope clsScope_(m_cls, NativeDeviceClasses::RenderTexture); // R0d
        chooseMode();
        m_feedback = false;
        m_feedbackColor = false;
        if (!st.prim.tme)
            return;
        // A texture on target pages reads what was drawn there: it goes back into GS memory first. When it is one of
        // the draw's own targets, every batch is its own draw (the GS reads its memory as it is then: a copy pass
        // drawn twice reads the first pass's result).
        const GSTex0Reg &t = st.context.tex0;
        const auto pages = GSMemory::pagesOf(t.psm, t.tbp0, t.tbw, 0, 0, st.textureWidth, st.textureHeight);
        // Only pages the draw can write (its scissor; Z only when written) make it read its own output: in a big target
        // (a view, a target grown to its scissor) the texture is often another part of it.
        const GSContext &c = st.context;
        const auto writable = [&](const Target &t)
        {
            if (c.scissor.x1 < c.scissor.x0 || c.scissor.y1 < c.scissor.y0)
                return std::bitset<512>{};
            return GSMemory::pagesOf(t.psm, t.block, t.bw, c.scissor.x0, c.scissor.y0 + m_yOffset, c.scissor.x1 - c.scissor.x0 + 1u,
                                     c.scissor.y1 - c.scissor.y0 + 1u) &
                   t.pages;
        };
        const bool writesZ = usesDepth(c) && !c.zbuf.zmask;
        const bool depthFeedback = m_depth && writesZ && (writable(*m_depth) & pages).any();
        m_feedback = (m_color && (writable(*m_color) & pages).any()) || depthFeedback;
        // Where it can, the GPU makes the texels from the target(s) drawn there (texture(): no read-back); the other
        // targets' drawn pages go back into GS memory for the decode.
        std::array<TexelSource, kTexelSources> parts{};
        // A draw that reads its own colour target takes that one when others have drawn pages there too (setFeedbackSource).
        Target *const ownColor = m_feedbackSource && m_texelSources && m_feedback && !depthFeedback ? m_color : nullptr;
        const uint32_t count = m_gpuTextures && m_exact ? texelSources(st, pages, m_texelSources && !m_feedback, ownColor, parts.data()) : 0u;
        m_source = count ? parts[0] : TexelSource{};
        m_moreCount = count ? count - 1u : 0u;
        for (uint32_t i = 0; i < m_moreCount; ++i)
            m_moreSources[i] = parts[i + 1u];
        m_feedbackColor = m_feedback && !depthFeedback && m_source.target && m_source.target == m_color;
        m_syncReason = m_source.target ? "a texture (and another target)" : "a texture";
        if (m_debugLines && !m_source.target)
        {
            const GSTex0Reg &tx = st.context.tex0;
            for (const auto &target : m_targets)
                if ((target->dirty & pages).any())
                    std::fprintf(stderr, "[gs] native texture psm %x at %x (block %x) bw %u, %ux%u reads drawn pages of %s %x bw %u psm %x\n", tx.psm,
                                 tx.tbp0 >> 5, tx.tbp0, tx.tbw, st.textureWidth, st.textureHeight, target->depth ? "Z" : "frame", target->block >> 5,
                                 target->bw, target->psm);
        }
        // A target the texture reads through GS memory goes back whole (all its drawn pages, one read-back): an effect
        // pass reads it a page at a time (garden: 56 PSMT8 textures over a Z16S buffer, a GPU round trip each).
        std::bitset<512> own;
        for (uint32_t i = 0; i < count; ++i)
            own |= parts[i].target->pages;
        std::bitset<512> wanted = pages & ~own;
        for (const auto &target : m_targets)
            if (std::none_of(parts.begin(), parts.begin() + count, [&](const TexelSource &part) { return part.target == target.get(); }) &&
                (target->dirty & wanted).any())
                wanted |= target->dirty & ~own;
        // A texture the GPU decodes (mirror mode) reads the GPU's copy of GS memory: no read-back.
        syncPages(wanted, FetchTexture, !gpuDecode(st));
    }

    uint32_t GSRenderer::texelSources(const GSDrawState &st, const std::bitset<512> &pages, bool several, Target *own, TexelSource *out) const
    {
        ClassScope clsScope_(m_cls, NativeDeviceClasses::RenderTexture); // R0d
        const GSTex0Reg &t = st.context.tex0;
        uint32_t mode;
        switch (t.psm)
        {
        case GS_PSM_CT32: mode = 0u; break;
        case GS_PSM_CT24: mode = 1u; break;
        case GS_PSM_CT16:
        case GS_PSM_CT16S: mode = 2u; break;
        default: return 0u;
        }
        // A target with drawn pages there that is a colour target on the texture's own layout (base on a page, the same
        // width; CT24 is read from a CT32 target's pixels), its texels for the texture; {} when it is not.
        const auto sourceOf = [&](Target *source) -> TexelSource
        {
            if (source->depth || source->bw != std::max<uint32_t>(t.tbw, 1u) || (t.tbp0 & 31u) != 0u ||
                source->psm != (mode == 2u ? t.psm : static_cast<uint8_t>(GS_PSM_CT32)))
                return {};
            // The texture's first page relative to the target's, in whole page rows (possibly above it) and pages across.
            const uint32_t pageHeight = is16(source->psm) ? 64u : 32u;
            int32_t pages0 = static_cast<int32_t>(t.tbp0 >> 5) - static_cast<int32_t>(source->block >> 5);
            if (pages0 > 255)
                pages0 -= 512; // GS memory wraps
            else if (pages0 < -256)
                pages0 += 512;
            const int32_t bw = static_cast<int32_t>(source->bw);
            const int32_t row = pages0 >= 0 ? pages0 / bw : -((-pages0 + bw - 1) / bw), col = pages0 - row * bw;
            const int32_t dx = col * 64, dy = row * static_cast<int32_t>(pageHeight);
            // Texels inside the target (a texel beyond the buffer's width is on another row of pages: not this mapping).
            const int32_t x0 = 0, y0 = std::max(0, -dy);
            const int32_t x1 = std::min(static_cast<int32_t>(st.textureWidth), static_cast<int32_t>(source->width) - dx);
            const int32_t y1 = std::min(static_cast<int32_t>(st.textureHeight), static_cast<int32_t>(source->height) - dy);
            if (x1 <= x0 || y1 <= y0)
                return {};
            TexelSource found;
            found.target = source;
            found.area = Rect{x0, y0, x1, y1};
            found.x = static_cast<uint32_t>(x0 + dx);
            found.y = static_cast<uint32_t>(y0 + dy);
            // Every drawn page it reads must be under those texels.
            const std::bitset<512> under = GSMemory::pagesOf(source->psm, source->block, source->bw, found.x, found.y,
                                                             static_cast<uint32_t>(x1 - x0), static_cast<uint32_t>(y1 - y0));
            if ((source->dirty & pages & ~under).any())
                return {};
            found.how.mode = mode;
            found.how.ta0 = st.texa.ta0;
            found.how.ta1 = st.texa.ta1;
            found.how.aem = st.texa.aem != 0;
            return found;
        };
        uint32_t count = 0;
        if (!several)
        {
            // Only when one target has drawn pages there; or the draw's own colour target among several, when the texture
            // starts in it and no other has drawn pages on any of its pages (the texture's are decoded outside its pages only:
            // prepareTexture's wanted).
            Target *source = nullptr;
            bool more = false;
            for (const auto &target : m_targets)
                if ((target->dirty & pages).any())
                {
                    more = source != nullptr;
                    if (more)
                        break;
                    source = target.get();
                }
            if (more)
            {
                if (!own || (own->dirty & pages).none() || !own->pages.test((t.tbp0 >> 5) & 511u))
                    return 0u;
                for (const auto &target : m_targets)
                    if (target.get() != own && (target->dirty & pages & own->pages).any())
                        return 0u;
                source = own;
            }
            if (source && (out[0] = sourceOf(source)).target)
                count = 1u;
            return count;
        }
        for (const auto &target : m_targets)
            if (count < kTexelSources && (target->dirty & pages).any() && (out[count] = sourceOf(target.get())).target)
                ++count;
        // In GS memory order: the texture's key and its slot list them so (texture()).
        std::sort(out, out + count, [](const TexelSource &a, const TexelSource &b) { return a.target->block < b.target->block; });
        return count;
    }

    // A line covers one GS pixel per step of its longer axis, from the first vertex's pixel to the second's, both drawn; a point is one pixel (as the
    // CPU GS draws them). Here: the line one pixel wide across the shorter axis, between the two pixels' middles, and half a pixel more at both ends
    // in the end's own colour. A GS pixel's middle is the integer position, its number the coordinate without its fraction: the fractions go at every
    // scale, so a line covers the console's own pixels, each as large as the scale makes it.
    void GSRenderer::submitLine(const GSPrimitiveBatch &batch)
    {
        const GSDrawState &st = batch.state;
        const bool point = batch.vertexCount == 1;
        ++(point ? m_pointsDrawn : m_linesDrawn);
        if (m_lineLog)
        {
            const GSContext &c = st.context;
            const std::array<uint64_t, 5> kind{uint64_t{st.prim.type} | uint64_t{st.prim.iip} << 8 | uint64_t{st.prim.tme} << 9 | uint64_t{st.prim.fge} << 10 | uint64_t{st.prim.aa1} << 11 |
                                                   uint64_t{st.prim.abe} << 12 | uint64_t{st.prim.fst} << 13 | uint64_t{c.zbuf.zmask} << 14 | uint64_t{c.fba & 1u} << 15 | uint64_t{st.pabe} << 16,
                                               c.alpha, c.test, c.frame.fbmsk, uint64_t{c.frame.psm} | uint64_t{st.prim.tme ? c.tex0.psm : uint8_t{0}} << 8 | uint64_t{st.prim.tme ? c.tex0.tfx : uint8_t{0}} << 16};
            if (m_lineKinds.size() < 64u && std::find(m_lineKinds.begin(), m_lineKinds.end(), kind) == m_lineKinds.end())
            {
                m_lineKinds.push_back(kind);
                std::fprintf(stderr, "[gs] native line kind: %s field %llu, frame %x psm %x fbmsk %08x, gouraud %d texture %d (psm %x tfx %d %s) fog %d AA1 %d, blend %d ALPHA %llx PABE %d FBA %d, TEST %llx "
                                     "Z %x ZMSK %d, from %.1f,%.1f to %.1f,%.1f, alpha %u to %u\n",
                             point ? "point" : "line", static_cast<unsigned long long>(m_field), c.frame.fbp, c.frame.psm, c.frame.fbmsk, st.prim.iip, st.prim.tme, c.tex0.psm, c.tex0.tfx, st.prim.fst ? "UV" : "ST",
                             st.prim.fge, st.prim.aa1, st.prim.abe, static_cast<unsigned long long>(c.alpha), st.pabe, static_cast<int>(c.fba & 1u), static_cast<unsigned long long>(c.test), c.zbuf.zbp, c.zbuf.zmask,
                             batch.vertices[0].x - c.xyoffset.ofx / 16.0f, batch.vertices[0].y - c.xyoffset.ofy / 16.0f, batch.vertices[point ? 0 : 1].x - c.xyoffset.ofx / 16.0f,
                             batch.vertices[point ? 0 : 1].y - c.xyoffset.ofy / 16.0f, batch.vertices[0].a, batch.vertices[point ? 0 : 1].a);
            }
        }
        GSVertex a = batch.vertices[0], b = batch.vertices[point ? 0 : 1];
        const float ox = st.context.xyoffset.ofx / 16.0f, oy = st.context.xyoffset.ofy / 16.0f;
        for (GSVertex *v : {&a, &b})
        {
            v->x = std::floor(v->x) - std::floor(ox) + ox;
            v->y = std::floor(v->y) - std::floor(oy) + oy;
        }
        if (!st.prim.iip) // flat: the last vertex's colour
        {
            a.r = b.r;
            a.g = b.g;
            a.b = b.b;
            a.a = b.a;
        }
        const float dx = b.x - a.x, dy = b.y - a.y, length = std::max(std::fabs(dx), std::fabs(dy));
        const bool alongX = std::fabs(dx) >= std::fabs(dy);
        const float ux = length > 0.0f ? 0.5f * dx / length : 0.5f, uy = length > 0.0f ? 0.5f * dy / length : 0.0f; // half a pixel along it
        const float nx = alongX ? 0.0f : 0.5f, ny = alongX ? 0.5f : 0.0f;                                         // and across
        GSPrimitiveBatch part = batch;
        part.state.prim.type = GS_PRIM_TRIANGLE;
        part.vertexCount = 3;
        const auto quad = [&](const GSVertex &from, float fx, float fy, const GSVertex &to, float tx, float ty)
        {
            GSVertex p[4] = {from, from, to, to};
            for (int i = 0; i < 4; ++i)
            {
                const float side = (i & 1) != 0 ? 1.0f : -1.0f;
                p[i].x = (i < 2 ? fx : tx) + side * nx;
                p[i].y = (i < 2 ? fy : ty) + side * ny;
            }
            part.vertices = {p[0], p[1], p[2]};
            submit(part);
            part.vertices = {p[2], p[1], p[3]};
            submit(part);
        };
        m_lineQuad = true;
        quad(a, a.x - ux, a.y - uy, a, a.x, a.y);
        if (length > 0.0f)
            quad(a, a.x, a.y, b, b.x, b.y);
        const GSVertex &end = length > 0.0f ? b : a; // inside one pixel: the first vertex's values, as the CPU GS
        quad(end, end.x, end.y, end, end.x + ux, end.y + uy);
        m_lineQuad = false;
    }

    // The primitive's texture is the frame buffer it draws into, and each sample's texel is the pixel it writes: nearest filter, the same address, width and format, and
    // u = x + 0.5, v = y + 0.5 all over it (flat Q). Then every scaled pixel reads itself too: the texel of (i + 0.5) / S is number i.
    bool GSRenderer::ownPixel(const GSPrimitiveBatch &batch) const
    {
        const GSDrawState &st = batch.state;
        const GSContext &c = st.context;
        if (!m_wantOwnPixel || !m_exact || !st.prim.tme || st.linearFilter || c.tex0.psm != GS_PSM_CT32 || c.frame.psm != GS_PSM_CT32 || c.tex0.tbp0 != c.frame.fbp << 5 ||
            c.tex0.tbw != std::max<uint32_t>(c.frame.fbw, 1u) || (c.clamp & 0xAu) != 0u || c.scissor.x1 >= st.textureWidth || c.scissor.y1 >= st.textureHeight || !m_device.ownPixelSupported())
            return false;
        for (uint32_t i = 0; i < batch.vertexCount; ++i)
        {
            const GSVertex &v = batch.vertices[i];
            if (!st.prim.fst && !(v.q > 0.0f && v.q == batch.vertices[0].q))
                return false;
            const float u = st.prim.fst ? v.u / 16.0f : v.s / v.q * st.textureWidth, w = st.prim.fst ? v.v / 16.0f : v.t / v.q * st.textureHeight;
            if (!(std::fabs(u - (v.x - c.xyoffset.ofx / 16.0f) - 0.5f) < 0.02f && std::fabs(w - (v.y - c.xyoffset.ofy / 16.0f) - 0.5f) < 0.02f))
                return false;
        }
        return true;
    }

    // Whether a plain sprite in this state leaves one value in every pixel it covers, whatever was there, and the bound targets can be cleared as a whole.
    bool GSRenderer::fillState(const GSDrawState &st) const
    {
        const GSContext &c = st.context;
        if (!m_wantFastClear || (m_scale > 1u && !m_spriteCover) || !m_exact || !m_color || !m_device.clearTargetSupported() || m_yOffset != 0u || st.prim.type != GS_PRIM_SPRITE || st.prim.tme || st.prim.abe || st.prim.fge || st.prim.aa1 ||
            c.frame.psm != GS_PSM_CT32 || c.frame.fbmsk != 0u || (c.test & 1u) != 0u || ((c.test >> 14) & 1u) != 0u || c.scissor.x0 != 0u || c.scissor.y0 != 0u ||
            c.scissor.x1 + 1u < m_color->width || c.scissor.y1 + 1u < m_color->height)
            return false;
        if (((c.test >> 16) & 1u) != 0u && ((c.test >> 17) & 3u) != 1u) // a Z test that depends on the buffer, or never passes
            return false;
        if (c.zbuf.zmask)
            return true; // the colour alone
        return m_depth && m_depth->width == m_color->width && m_depth->height == m_color->height;
    }

    void GSRenderer::fillStrip(const GSPrimitiveBatch &batch)
    {
        const GSVertex &a = batch.vertices[0], &b = batch.vertices[1]; // the second one's colour and Z
        const GSContext &c = batch.state.context;
        const float ox = c.xyoffset.ofx / 16.0f, oy = c.xyoffset.ofy / 16.0f;
        const uint32_t color = uint32_t{b.r} | uint32_t{b.g} << 8 | uint32_t{b.b} << 16 | (uint32_t{b.a} | ((c.fba & 1u) != 0u ? 0x80u : 0u)) << 24;
        const uint32_t z = c.zbuf.zmask ? 0u : static_cast<uint32_t>(std::min(std::floor(static_cast<float>(b.z) + 0.5f), static_cast<float>(m_zMax)));
        const float x0 = a.x - ox, x1 = b.x - ox;
        const bool first = m_fill.next == 0.0f;
        m_fill.on = x0 == m_fill.next && x1 > x0 && a.y - oy <= 0.0f && b.y - oy >= static_cast<float>(m_color->height) && (first || (color == m_fill.color && z == m_fill.z));
        m_fill.next = x1;
        m_fill.color = color;
        m_fill.z = z;
    }

    // The pending strips (their vertices are gone already) as clears, after what is drawn there so far.
    void GSRenderer::fillClear()
    {
        close(EndTarget);
        const auto clear = [&](Target &t, uint32_t value)
        {
            if (!m_device.clearTarget(*t.texture, value))
                m_error = m_device.error();
            t.dirty |= t.pages;
            t.used = m_field;
            ++t.version;
        };
        clear(*m_color, m_fill.color);
        if (!m_state.context.zbuf.zmask)
            clear(*m_depth, m_fill.z);
        if (!m_fillLogged)
            std::fprintf(stderr, "[gs] native fast clear: first at field %llu (frame %x, colour %08x, Z %x, PS2X_NATIVE_FAST_CLEAR)\n", static_cast<unsigned long long>(m_field),
                         m_state.context.frame.fbp, m_fill.color, m_fill.z);
        m_fillLogged = true;
        ++m_stats.draws;
        ++m_color->draws; // drawsIntoNow: the shown buffer is being drawn into again (a held flip must not show the cleared one)
    }

    // Whether the pass is on the way: `batch` is the next one on the list and held back (the whole mask drawn with the last one).
    bool GSRenderer::holdMask(const GSPrimitiveBatch &batch)
    {
        if (m_mask.holding())
        {
            if (m_mask.sprite(batch))
            {
                if (m_mask.done())
                    drawMask();
                return true;
            }
            releaseMask(MaskOtherDraw); // then `batch`, as ever
        }
        if (batch.state.context.frame.fbmsk != 0x00FFFFFFu || !DepthMaskList::startState(batch.state))
            return false;
        chooseMode();
        // The frame buffer on the depth buffer's pages: the pass would read what it writes.
        const uint32_t apart = (batch.state.context.zbuf.zbp - batch.state.context.frame.fbp) & 511u;
        if (!m_mirror || !m_device.depthMaskSupported() || onTextureDecoded || g_drawTrace.on || (m_scale > 1u && !m_spriteCover) || apart < DepthMaskList::kTiles || apart > 512u - DepthMaskList::kTiles / 2u)
        {
            if ((m_maskEndsLogged & 1u << MaskMode) == 0u)
                std::fprintf(stderr, "[gs] native depth mask: not with these settings (exact %d, GS memory on the GPU %d, its shader %d, edge rule %d, frame %x, Z %x)\n", m_exact ? 1 : 0, m_mirror ? 1 : 0, m_device.depthMaskSupported() ? 1 : 0,
                             m_spriteCover ? 1 : 0, batch.state.context.frame.fbp, batch.state.context.zbuf.zbp);
            m_maskEndsLogged |= 1u << MaskMode;
            return false;
        }
        return m_mask.sprite(batch);
    }

    void GSRenderer::drawMask()
    {
        const GSPrimitiveBatch whole = DepthMaskList::whole(m_mask.first());
        m_mask.drop();
        m_maskBusy = m_maskWhole = true;
        flush();
        m_haveState = false; // two masks in a row are two draws, each with its own texture
        submit(whole);
        flush();
        m_haveState = false;
        m_maskBusy = m_maskWhole = false;
        ++m_maskUsed;
        if (!m_maskLogged)
            std::fprintf(stderr, "[gs] native depth mask: first used at field %llu (frame %x, Z %x, PS2X_NATIVE_DEPTH_MASK)\n", static_cast<unsigned long long>(m_field),
                         whole.state.context.frame.fbp, whole.state.context.zbuf.zbp);
        m_maskLogged = true;
    }

    void GSRenderer::releaseMask(MaskEnd why)
    {
        static constexpr const char *kWhy[MaskEndCount] = {"another draw", "another palette", "another order", "a level B draw", "a transfer", "a read", "the end of the picture", "a reset or a loaded state",
                                                           "a settings change", "the mode"};
        const GSPrimitiveBatch first = m_mask.first();
        const uint32_t held = m_mask.held();
        m_mask.drop();
        ++m_maskFell;
        if ((m_maskEndsLogged & 1u << why) == 0u)
            std::fprintf(stderr, "[gs] native depth mask: %u calls drawn as they came at field %llu, after them: %s\n", held, static_cast<unsigned long long>(m_field), kWhy[why]);
        m_maskEndsLogged |= 1u << why;
        m_maskBusy = true;
        DepthMaskList::replay(
            first, held, [&](const GSPrimitiveBatch &b) { submit(b); }, [&] { textureFlush(); }, [&](const GSTex0Reg &tex0, const GSTexClutReg &texclut) { loadClut(tex0, texclut); });
        m_maskBusy = false;
    }

    void GSRenderer::submit(const GSPrimitiveBatch &batch)
    {
        if (m_wantDepthMask && !m_maskBusy && holdMask(batch))
            return;
        if (m_libraryField && titleBlur(batch.state))
            return;
        ++m_stats.batches;
        const GSDrawState &st = batch.state;
        const GSContext &c = st.context;
        const bool sprite = st.prim.type == GS_PRIM_SPRITE && batch.vertexCount == 2;
        const bool triangle = (st.prim.type == GS_PRIM_TRIANGLE || st.prim.type == GS_PRIM_TRISTRIP ||
                               st.prim.type == GS_PRIM_TRIFAN) && batch.vertexCount == 3;
        if (!sprite && !triangle)
        {
            const bool line = (st.prim.type == GS_PRIM_LINE || st.prim.type == GS_PRIM_LINESTRIP) && batch.vertexCount == 2;
            if (m_lines && (line || (st.prim.type == GS_PRIM_POINT && batch.vertexCount == 1)))
                submitLine(batch);
            else
                ++m_stats.unsupported;
            return;
        }
        if (m_haveMain && c.frame.fbp != m_mainFrame.fbp)
            ++m_stats.otherTarget;
        // The rows it reaches (within the scissor): the frame buffer's target must be that tall. The GS samples at
        // integer positions, so a primitive ending at y covers rows below ceil(y).
        float bottom = 0.0f;
        for (uint32_t i = 0; i < batch.vertexCount; ++i)
            bottom = std::max(bottom, batch.vertices[i].y - c.xyoffset.ofy / 16.0f);
        const uint32_t rows = std::min({std::max(static_cast<uint32_t>(std::min(std::ceil(bottom), 4096.0f)), 1u), c.scissor.y1 + 1u,
                                        rowLimit(c.frame.fbp << 5, std::max<uint32_t>(c.frame.fbw, 1u), targetFormat(c.frame.psm), false)});
        // A new draw when the state changes, or when the CLUT buffer changed under an indexed texture. Its texture is
        // resolved now: later CLUT loads (a TEX0 with CLD) must not reach batches submitted before them.
        const bool clutChanged = m_clutVersion != m_memory.clutVersion() && st.prim.tme && isIndexedPsm(c.tex0.psm);
        // The kept state's padding bytes are zero, and so are a batch's from the frontend: one memcmp decides. A batch with
        // other bytes there (a recording made before the frontend zeroed them, a copy made member by member) is compared
        // again with them zeroed (gs_state_padding.h).
        const auto sameAsKept = [&]
        {
            if (std::memcmp(&m_state, &st, sizeof(GSDrawState)) == 0)
                return true;
            GSDrawState key = st;
            gsZeroStatePadding(key);
            return std::memcmp(&m_state, &key, sizeof(GSDrawState)) == 0;
        };
        const bool same = m_haveState && m_color && !clutChanged && m_color->height >= m_yOffset + rows && sameAsKept();
        // bloom-native: the primitives of a bloom pass are told apart by their geometry too, so a draw holds one shape (the
        // state test runs once per state: m_bloomKey is the kept state's).
        const bool bloomKey = m_bloom1x && (same ? m_bloomKey : st.prim.tme && bloomPass(st));
        const uint32_t shape = bloomKey ? bloomShape(batch) : kBloomNone;
        // A draw that reads its own colour target (an effect pass, a primitive at a time) goes on in the same draw
        // while the texels this primitive reads are the texture's: inside its copied area, not drawn since, and nothing
        // written through GS memory since (n4-b; the GS reads its memory as it is: those texels are what it reads).
        const bool own = st.prim.tme && ownPixel(batch);
        // One draw takes its letters from one picture: a letter of another size, or one that is not ours, starts the next.
        const uint32_t fontWant = m_hdFont && (!same || m_font) ? fontWanted(batch) : 0u;
        const bool sameFont = !same || !m_font || (HdFont::has(*m_font, fontWant) == m_fontScale && (!HdFont::menu(*m_font) || m_fontPiece == m_fontKeptPiece));
        const bool keep = same && sameFont && shape == m_bloomShape && own == m_own &&
                          (!m_feedback || (m_feedbackRuns && m_feedbackColor && m_texture && m_writeEpoch == m_feedbackEpoch && feedbackClean(batch, sprite)));
        if (!keep)
        {
            // grow-keep: this primitive outgrows the bound target in the same state (the same frame buffer, no view offset,
            // no Z, no read of its own target): the pending batch goes again into the grown target below the old height.
            std::vector<GpuVertex> again;
            int32_t againBox[4] = {};
            bool againPerspective = false;
            const Texture *againUp = m_textureKeptUp; // the letters' picture may be another one for this primitive
            const uint16_t againUpWrap = m_textureKeptUpWrap;
            const uint64_t againPiece = m_fontKeptPiece;
            const uint32_t againRow = m_color ? m_color->height : 0u;
            if (m_growKeep && m_mirror && m_scale > 1u && m_haveState && m_color && !clutChanged && !bloomKey && !m_feedback &&
                m_yOffset == 0u && againRow < rows && m_box[3] >= static_cast<int32_t>(againRow) && !usesDepth(c) &&
                sameAsKept())
            {
                const bool direct = batchDirect();
                const GpuVertex *v = direct ? m_pendingVertices.data() + m_batchStart : m_vertices.data();
                again.assign(v, v + (direct ? m_pendingVertices.size() - m_batchStart : m_vertices.size()));
                std::memcpy(againBox, m_box, sizeof(m_box));
                againPerspective = m_perspective;
                m_grewBlock = UINT32_MAX;
            }
            flush();
            m_haveState = false;
            if (m_shadowWant > 0.0f || m_shadowState != ShadowState::None)
            {
                shadowNext(st);
                const GSVertex &v = batch.vertices[2];
                if (triangle && st.prim.tme && !st.prim.fst && ((c.test >> 16) & 7u) == 5u && v.q > 0.0f && v.z > 0.0 && v.z < 65535.0)
                    m_shadowLaw.learnScene({0.0, 0.0, static_cast<double>(v.z), v.q}); // solid things at every distance
            }
            if (!bind(st, rows))
                return;
            shadowArm(st);
            m_own = own;
            m_fill = {};
            m_fill.on = sprite && fillState(st);
            if (own)
            {
                // The pixel itself is the texel: nothing goes back into GS memory, no texture, no copy.
                m_feedback = m_feedbackColor = false;
                m_source = {};
                m_moreCount = 0;
                m_lastKey.clear(); // as texture() starts: nothing of the texture before stays
                m_textureScale = 1u;
                m_textureFromTarget = false;
                m_textureUp = nullptr;
                m_textureUpWrap = 0u;
                m_texturePlace = 0u;
                if (!m_ownLogged)
                    std::fprintf(stderr, "[gs] native own pixel: first draw at field %llu (frame %x, PS2X_NATIVE_OWN_PIXEL)\n", static_cast<unsigned long long>(m_field), c.frame.fbp);
                m_ownLogged = true;
            }
            else if (!m_maskWhole) // the mask's texture makes its own preparations
                prepareTexture(st);
            std::memcpy(&m_state, &st, sizeof(GSDrawState));
            gsZeroStatePadding(m_state); // for the comparison above
            m_haveState = true;
            m_clutVersion = m_memory.clutVersion();
            m_bloomKey = bloomKey;
            m_bloomShape = shape;
            m_fontWant = fontWant;
            m_font = nullptr;
            m_texture = st.prim.tme && !own ? (m_maskWhole ? depthMaskTexture(st) : texture(st)) : nullptr;
            if (m_font && (m_textureUpWrap & (kUpHdIcon | kUpFont)) == kUpHdIcon)
                m_font = nullptr; // a texture pack's font: whole
            m_fontKeptPiece = m_font && HdFont::menu(*m_font) ? m_fontPiece : 0u;
            notePicture(st, m_texture);
            m_textureKeptScale = m_textureScale;
            m_textureKeptFromTarget = m_textureFromTarget;
            m_textureKeptUp = m_textureUp;
            m_textureKeptUpWrap = m_textureUpWrap;
            m_textureKeptPlace = m_texturePlace;
            m_batchHost = m_vertexDirect && m_textureKeptPlace && magWanted(m_textureKeptPlace);
            if (m_vertexDirect && m_scopeDefer)
                m_batchStart = m_pendingVertices.size(); // nothing is pending here
            m_feedbackDrawn[0] = m_feedbackDrawn[1] = INT32_MAX;
            m_feedbackDrawn[2] = m_feedbackDrawn[3] = INT32_MIN;
            m_feedbackEpoch = m_writeEpoch;
            if (st.prim.tme && !m_texture && !own)
                return;
            if (!again.empty() && !m_feedback && m_grewBlock == m_color->block && m_grewHeight == againRow && m_color->height > againRow &&
                m_yOffset == 0u)
            {
                // Over row againRow only (the old target ended above it): what the batch drew there in a taller target.
                m_spillRow0 = againRow;
                m_spillRow1 = againRow + 1u;
                std::memcpy(m_box, againBox, sizeof(m_box));
                m_box[3] = std::max<int32_t>(m_box[3], static_cast<int32_t>(againRow) + 1);
                Draw d;
                d.vertices = again.data();
                d.vertexCount = static_cast<uint32_t>(again.size());
                const bool letters = ((againUpWrap | m_textureKeptUpWrap) & kUpFont) != 0u;
                const uint64_t piece = std::exchange(m_fontKeptPiece, againPiece);
                issue(m_state, m_texture, m_textureKeptScale, m_textureKeptFromTarget, againPerspective, d, letters ? againUp : m_textureKeptUp, letters ? againUpWrap : m_textureKeptUpWrap);
                m_fontKeptPiece = piece;
                m_spillRow0 = m_spillRow1 = 0u;
                m_box[0] = m_box[1] = INT32_MAX;
                m_box[2] = m_box[3] = INT32_MIN;
                m_emitSource = nullptr;
                if (m_vertexDirect && m_scopeDefer)
                    m_batchStart = m_pendingVertices.size(); // this primitive's batch starts after the copy
                ++m_growRedraws;
            }
        }
        else if (m_feedback)
            ++m_stats.feedbackKept;
        if (m_font && fontWant && HdFont::part(fontWant) == HdFont::BattleBox && HdFont::has(*m_font, fontWant))
            m_battleField = m_field;

        // Target pixels: the frame buffer's, m_yOffset rows down in a target it is a view of.
        const float ox = c.xyoffset.ofx / 16.0f, oy = c.xyoffset.ofy / 16.0f - static_cast<float>(m_yOffset);
        int32_t box[4] = {INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN}; // this primitive's
        for (uint32_t i = 0; i < batch.vertexCount; ++i)
        {
            const float x = std::clamp(batch.vertices[i].x - ox, -1.0f, 4096.0f), y = std::clamp(batch.vertices[i].y - oy, -1.0f, 4096.0f);
            box[0] = std::min(box[0], static_cast<int32_t>(std::floor(x)));
            box[1] = std::min(box[1], static_cast<int32_t>(std::floor(y)));
            box[2] = std::max(box[2], static_cast<int32_t>(std::ceil(x)));
            box[3] = std::max(box[3], static_cast<int32_t>(std::ceil(y)));
        }
        // gsload-1223: a sprite that goes on in the same draw and lies wholly outside the scissor, a pixel or more away from it, draws nothing:
        // no vertices, no cover pieces. The fountains of Grand Chokmah's plaza: 1936 of 3200 water sprites a picture (map 582).
        if (sprite && keep && m_skipOutside && !m_feedbackColor && !own && !m_fill.on &&
            (box[2] < static_cast<int32_t>(c.scissor.x0) || box[0] > static_cast<int32_t>(c.scissor.x1) + 1 ||
             box[3] < static_cast<int32_t>(c.scissor.y0 + m_yOffset) || box[1] > static_cast<int32_t>(c.scissor.y1 + m_yOffset) + 1))
        {
            ++m_outside;
            return;
        }
        if (m_picTex && m_texture == m_picTex && (sprite || triangle))
        {
            // esrgan: a sprite or a triangle of the picture-shaped texture (half of a quad spans the quad), as the GS got it.
            float r[4] = {batch.vertices[0].x - ox, batch.vertices[0].y - oy, r[0], r[1]};
            for (uint32_t i = 1; i < batch.vertexCount; ++i)
            {
                r[0] = std::min(r[0], batch.vertices[i].x - ox);
                r[1] = std::min(r[1], batch.vertices[i].y - oy);
                r[2] = std::max(r[2], batch.vertices[i].x - ox);
                r[3] = std::max(r[3], batch.vertices[i].y - oy);
            }
            markPicture(r[0], r[1], r[2], r[3]);
        }
        if (m_fill.on)
            fillStrip(batch);
        if (own && m_ownPrims.size() < 5u)
            m_ownPrims.push_back({batch.vertices[0], batch.vertices[1], batch.vertices[batch.vertexCount == 3u ? 2 : 1]});
        m_box[0] = std::min(m_box[0], box[0]);
        m_box[1] = std::min(m_box[1], box[1]);
        m_box[2] = std::max(m_box[2], box[2]);
        m_box[3] = std::max(m_box[3], box[3]);
        if (m_shadowState == ShadowState::Blot && triangle)
        {
            const auto corner = [&](const GSVertex &v) { return shadow::Corner{v.x - ox, v.y - oy, static_cast<double>(v.z), v.q}; };
            if (m_blotBatches == 0u)
            {
                for (int i = 0; i < 3; ++i)
                    m_blot[static_cast<size_t>(i)] = corner(batch.vertices[i]);
                m_blotColor = (batch.vertices[2].r | batch.vertices[2].g | batch.vertices[2].b) > 16u ? 0u : batch.vertices[2].a;
                m_blotFog = st.prim.fge ? batch.vertices[2].fog : 255u;
            }
            else if (m_blotBatches == 1u)
                m_blot[3] = corner(batch.vertices[2]);
            ++m_blotBatches;
            m_box[0] = m_box[1] = 0; // the shadow reaches further than the blot: the pages it may draw on count as drawn
            m_box[2] = static_cast<int32_t>(m_width);
            m_box[3] = static_cast<int32_t>(m_height);
        }
        else if (m_shadowState == ShadowState::Casters && triangle && !m_shadows.empty() && (m_casterSeen < 16u ? ++m_casterSeen != 0u : (m_casterSeen++ & 7u) == 0u))
        {
            const GSVertex &v = batch.vertices[2];
            for (const GSVertex &w : batch.vertices)
            {
                const uint32_t colour = w.r | w.g << 8 | w.b << 16;
                if (m_casterTested == 0u && &w == &batch.vertices[0])
                    m_casterColor = colour;
                m_casterFlat = m_casterFlat && colour == m_casterColor;
            }
            ++m_casterTested;
            m_casterNear += shadow::isNear(m_shadows.back().frame, v.x - ox, v.y - oy, static_cast<double>(v.z)) ? 1u : 0u;
        }
        if (m_anisotropy && triangle && !st.prim.fst)
            m_perspective = m_perspective || batch.vertices[0].q != batch.vertices[1].q || batch.vertices[0].q != batch.vertices[2].q;
        if (m_feedbackColor)
        {
            // A pixel of margin each way (the upscaled sample positions).
            m_feedbackDrawn[0] = std::min(m_feedbackDrawn[0], box[0] - 1);
            m_feedbackDrawn[1] = std::min(m_feedbackDrawn[1], box[1] - 1);
            m_feedbackDrawn[2] = std::max(m_feedbackDrawn[2], box[2] + 1);
            m_feedbackDrawn[3] = std::max(m_feedbackDrawn[3], box[3] + 1);
        }
        // n5-4 (setVertexDirect): the batch goes straight to the scope's vertices.
        const bool toScope = batchDirect();
        // Edge smoothing (noteUi): the bounds of what may be 2D, from the values before they are written. Most of the 3D goes out here: its Q differ.
        bool ui = !m_uiCells.empty() && c.frame.fbw >= 8u && !m_textureKeptFromTarget;
        if (ui && !sprite && !st.prim.fst)
            for (int i = 1; i < batch.vertexCount; ++i)
                ui = ui && std::fabs(batch.vertices[i].q - batch.vertices[0].q) <= std::fabs(batch.vertices[0].q) * 1e-4f;
        const auto add = [&](const GSVertex &v, const GSVertex &colorFrom, const float *cover = nullptr)
        {
            const GSVertex &cv = st.prim.iip ? v : colorFrom; // flat shading: the last vertex's colour
            GpuVertex o{};
            o.x = v.x - ox;
            o.y = v.y - oy;
            o.z = static_cast<float>(v.z);
            o.r = cv.r;
            o.g = cv.g;
            o.b = cv.b;
            o.a = cv.a;
            if (st.prim.fst)
            {
                o.s = v.u;
                o.t = v.v;
                o.q = 1.0f;
            }
            else
            {
                o.s = v.s;
                o.t = v.t;
                o.q = v.q;
            }
            o.fog = v.fog;
            if (cover) // sprite cover: this corner's x, s, y, t
            {
                o.x = cover[0];
                o.s = cover[1];
                o.y = cover[2];
                o.t = cover[3];
            }
            if (ui)
                uiVertex(o);
            if (toScope)
                m_pendingVertices.push_back(o);
            else
                m_vertices.push_back(o);
        };
        // HD icons (setHdIcons, the draws issue() gives the icon art): the art is drawn at the targets' scale, so between the
        // sprite's own edge and the GS's outermost sample it has detail no 1x texel shows. Their edge bands take S, T (U, V)
        // along the line up to the sprite's own edges and hold them only past those: the GS's pixel there shows the whole
        // texel its centre picks, and the art's part of that texel is inside the sprite. Held at the centre (the rule for
        // 1x textures below) the art's first 0.5 pixel x the texels per pixel was never drawn: a flat cut on the left of an
        // icon the game places half a pixel off (the camp menu's help bar draws its icons, two triangles each, at 1.2 texels per
        // pixel). Sprites and covered triangles alike.
        const bool hdIconArt = st.prim.tme && m_textureKeptUp && (m_textureKeptUpWrap & kUpHdIcon) != 0u && m_textureKeptScale <= 1u &&
                               (c.clamp & 3u) != 3u && ((c.clamp >> 2) & 3u) != 3u;
        // The wide view draws the game's 2D narrower (src/widescreen.h), so a stroke of a pixel or two (the spokes of the camp
        // menu's charts) can end between two pixel centres. The GS draws nothing there, and neither would the covered shape: its
        // left and right edge move to the same place. And where it holds one centre, the covered shape shows the one texel under it
        // over its whole width: of a stroke with notches at its side only the notches (a dotted line at 43:18). Such a stroke keeps
        // its own edges and shows at its own width: any that holds no centre, and a see-through picture less than 1.5 pixels wide.
        // Upright ones only (taller than a pixel), in the game's 512 pixel wide picture; without the wide view never.
        const auto thinStroke = [&](float a, float b)
        {
            return m_coverThin && c.frame.fbw == 8u && a != b && box[3] - box[1] > 1 &&
                   (std::ceil(a - ox) == std::ceil(b - ox) || (st.prim.tme && st.prim.abe && std::fabs(a - b) < 1.5f));
        };
        // Past 16:9 a letter is so narrow that a GS pixel is as wide as its strokes: moved to whole GS pixels, its edges cut off
        // an upright at the side or doubled it ("h" looked like "n"). Letters keep their own edges there. A letter: a piece of
        // at most 24 x 24 texels out of a sheet (T4 with alpha, clamped; the font's are 23 x 23, the numbers' 8 to 12 x 16).
        // The panels and frames of the menus are T4 too, but larger or repeating: they stay covered, or their seams would show.
        // The buttons and the direction pad (gs_hd_icons.h) at any width: their outline is the first texel of their cell, and moved to the next whole GS pixel it was cut off.
        const auto letter = [&]()
        {
            if (hdIconArt && (m_textureKeptUpWrap & kUpButton) != 0u)
                return st.prim.abe != 0u && c.tex0.tcc != 0u;
            if (!m_ownLetters || !st.prim.tme || (hdIconArt && (m_textureKeptUpWrap & kUpFont) == 0u) || c.frame.fbw != 8u || !c.tex0.tcc || (c.clamp & 15u) != 5u ||
                (c.tex0.psm != GS_PSM_T4 && c.tex0.psm != GS_PSM_T4HL && c.tex0.psm != GS_PSM_T4HH) ||
                !(st.prim.abe || ((c.test & 1u) != 0u && ((c.test >> 1) & 7u) != 1u)))
                return false;
            const float w = static_cast<float>(1u << c.tex0.tw), h = static_cast<float>(1u << c.tex0.th);
            float lo[2] = {1.0e9f, 1.0e9f}, hi[2] = {-1.0e9f, -1.0e9f};
            for (int i = 0; i < batch.vertexCount; ++i)
            {
                const GSVertex &v = batch.vertices[i];
                if (!st.prim.fst && v.q == 0.0f)
                    return false;
                const float at[2] = {st.prim.fst ? v.u / 16.0f : v.s / v.q * w, st.prim.fst ? v.v / 16.0f : v.t / v.q * h};
                for (int k = 0; k < 2; ++k)
                    lo[k] = std::min(lo[k], at[k]), hi[k] = std::max(hi[k], at[k]);
            }
            return hi[0] - lo[0] < 24.5f && hi[1] - lo[1] < 24.5f;
        };
        if (sprite)
        {
            // Two triangles; a sprite takes Z, colour and fog of its second vertex. Its texture coordinates go linearly
            // from one vertex's S/Q, T/Q to the other's (as the GS draws sprites): Q 1 at the corners, which mix them.
            GSVertex v0 = batch.vertices[0], v1 = batch.vertices[1];
            if (!st.prim.fst)
                for (GSVertex *v : {&v0, &v1})
                    if (v->q != 0.0f)
                    {
                        v->s /= v->q;
                        v->t /= v->q;
                        v->q = 1.0f;
                    }
            GSVertex v2 = v0, v3 = v1;
            v2.x = v1.x;
            v2.s = v1.s;
            v2.u = v1.u;
            v3.x = v0.x;
            v3.s = v0.s;
            v3.u = v0.u;
            v0.z = v2.z = v3.z = v1.z;
            v0.fog = v2.fog = v3.fog = v1.fog;
            const GSVertex &last = batch.vertices[1];
            float corner[4][4]; // sprite cover: x, s, y, t of v0, v2, v1, v3
            float band[2][6][2]; // sprite cover: per axis the pieces' edges (position, coordinate), low to high
            int bands[2] = {0, 0};
            bool covered = false;
            if (m_spriteCover && !thinStroke(v0.x, v1.x) && !letter())
            {
                if (!st.prim.fst && (v0.q == 0.0f || v1.q == 0.0f))
                    ++m_coverLeft; // S / Q, T / Q not known at the corners
                else
                {
                    // Per axis v0's edge a and v1's edge b, each to ceil(e) - 0.5, the coordinate (S, T; U, V with FST, as add()
                    // takes them) along the line through (a, ta) and (b, tb). An axis as wide as 0 stays as it is.
                    float e[2][2], c[2][2]; // [axis][v0, v1]
                    bool empty = false;
                    for (int axis = 0; axis < 2; ++axis)
                    {
                        const float a = axis ? v0.y - oy : v0.x - ox, b = axis ? v1.y - oy : v1.x - ox;
                        const float ta = st.prim.fst ? static_cast<float>(axis ? v0.v : v0.u) : (axis ? v0.t : v0.s);
                        const float tb = st.prim.fst ? static_cast<float>(axis ? v1.v : v1.u) : (axis ? v1.t : v1.s);
                        e[axis][0] = a;
                        e[axis][1] = b;
                        c[axis][0] = ta;
                        c[axis][1] = tb;
                        if (!(a != b))
                            continue;
                        const double na = std::ceil(static_cast<double>(a)) - 0.5, nb = std::ceil(static_cast<double>(b)) - 0.5;
                        const double k = (static_cast<double>(tb) - ta) / (static_cast<double>(b) - a);
                        e[axis][0] = static_cast<float>(na);
                        e[axis][1] = static_cast<float>(nb);
                        c[axis][0] = static_cast<float>(ta + k * (na - a));
                        c[axis][1] = static_cast<float>(ta + k * (nb - a));
                        empty = empty || na == nb;
                        // the edge bands: lo .. first and last .. hi keep the coordinate at the GS's outermost samples first and
                        // last (pixel centres; one pixel wide: first == last, two constant pieces)
                        const double lo = std::min(na, nb), hi = std::max(na, nb), first = lo + 0.5, lastc = hi - 0.5;
                        if (lo < hi)
                        {
                            // HD icon art: along the line up to the sprite's own edges el / eh (a point there when it lies in a band)
                            const double el = std::min(a, b), eh = std::max(a, b);
                            const double qlo = hdIconArt ? std::min(std::max(lo, el), first) : first;
                            const double qhi = hdIconArt ? std::max(std::min(hi, eh), lastc) : lastc;
                            const double p[6] = {lo, qlo, first, lastc, qhi, hi}, q[6] = {qlo, qlo, first, lastc, qhi, qhi};
                            int n = 0;
                            for (int j = 0; j < 6; ++j)
                            {
                                if (n && static_cast<float>(p[j]) == band[axis][n - 1][0])
                                    continue;
                                band[axis][n][0] = static_cast<float>(p[j]);
                                band[axis][n][1] = static_cast<float>(ta + k * (q[j] - a));
                                ++n;
                            }
                            bands[axis] = n;
                        }
                    }
                    // v2 takes v1's x and v0's y, v3 the other way
                    static constexpr int kx[4] = {0, 1, 1, 0}, ky[4] = {0, 0, 1, 1};
                    for (int i = 0; i < 4; ++i)
                    {
                        corner[i][0] = e[0][kx[i]];
                        corner[i][1] = c[0][kx[i]];
                        corner[i][2] = e[1][ky[i]];
                        corner[i][3] = c[1][ky[i]];
                    }
                    covered = true;
                    ++m_coverSprites;
                    if (empty)
                        ++m_coverEmpty;
                }
            }
            // the edge bands: a piece per pair of neighbouring band edges on each axis (one colour: v0's corners take
            // v0's with Gouraud, so only when v0 and v1 have the same one)
            const bool oneColour = !st.prim.iip || (v0.r == v1.r && v0.g == v1.g && v0.b == v1.b && v0.a == v1.a);
            // without a texture S and T are not read: one piece covers the same subpixels with the same colour, Z and fog
            if (covered && !st.prim.tme)
                ++m_coverPlain;
            // Nearest filter on a 1x texture: where the coordinates extended linearly to the moved edges (corner[]) pick, at every
            // subpixel centre of the two edge bands, the texel the bands pick (the one at the first / last pixel centre), one piece
            // reads the same texels as the pieces. Only at exactly 1 texel per 1x pixel: between the bands the one piece and the
            // pieces interpolate from different vertices, and with hi - lo a whole number the two bands' centres hold every
            // subpixel offset of the sprite, so every sample is then 0.05 texel or more from a texel edge (the GPU's
            // interpolation error is far below that); anything else keeps the bands.
            bool sameTexels = covered && st.prim.tme && !hdIconArt && !st.linearFilter && m_textureScale == 1u && bands[0] >= 2 && bands[1] >= 2 && oneColour;
            for (int axis = 0; axis < 2 && sameTexels; ++axis)
            {
                const double unit = st.prim.fst ? 1.0 / 16.0 : static_cast<double>(1u << (axis ? st.context.tex0.th : st.context.tex0.tw));
                const float *ca = corner[0], *cb = corner[axis ? 2 : 1]; // v0's and v1's end of this axis
                const double pa = ca[axis * 2], pb = cb[axis * 2], ta = ca[axis * 2 + 1], tb = cb[axis * 2 + 1];
                const double lo = std::min(pa, pb), hi = std::max(pa, pb), k = (tb - ta) / (pb - pa);
                const double held[2] = {static_cast<double>(band[axis][0][1]) * unit, static_cast<double>(band[axis][bands[axis] - 1][1]) * unit};
                const auto clear = [](double v) { const double f = v - std::floor(v); return f >= 0.05 && f <= 0.95; };
                sameTexels = std::fabs(std::fabs(k * unit) - 1.0) <= 1e-6 && clear(held[0]) && clear(held[1]);
                for (uint32_t j = 0; sameTexels && 2u * j + 1u < m_scale; ++j) // the centres less than half a pixel from an edge
                {
                    const double d = (static_cast<double>(j) + 0.5) / static_cast<double>(m_scale);
                    const double e0 = (ta + k * (lo + d - pa)) * unit, e1 = (ta + k * (hi - d - pa)) * unit;
                    sameTexels = clear(e0) && clear(e1) && std::floor(e0) == std::floor(held[0]) && std::floor(e1) == std::floor(held[1]);
                }
            }
            if (sameTexels)
                ++m_coverSame;
            // Spray and sparks: small filtered sprites whose light is added to the picture, behind what is nearer (Z tested, not
            // written). A fountain of Grand Chokmah has 3,200 of them a picture, 5 to 15 pixels wide: nine pieces each were 43 % of
            // the picture's vertices. In one piece they draw the same subpixels; the outermost ones read up to 8 texels further, past
            // the picture's rim (with REPEAT the opposite one): not seen where the rim is dark, so for tests only.
            const bool spark = m_coverSparks && covered && !sameTexels && bands[0] >= 2 && bands[1] >= 2 && oneColour && st.prim.tme && !st.prim.fst && st.linearFilter && !hdIconArt && !m_textureKeptFromTarget &&
                               st.prim.abe && (c.alpha & 0xFFu) == 0x48u && c.zbuf.zmask && ((c.test >> 16) & 1u) != 0u && ((c.test >> 17) & 3u) >= 2u &&
                               std::fabs(v0.x - v1.x) <= 16.0f && std::fabs(v0.y - v1.y) <= 16.0f;
            if (spark)
                ++m_coverSparkSprites;
            if (covered && st.prim.tme && !sameTexels && !spark && bands[0] >= 2 && bands[1] >= 2 && oneColour)
            {
                // Every corner is v0 with an x, s, y, t of its own: the rest of the vertex once, then the pieces in one go.
                const uint32_t pieces = static_cast<uint32_t>((bands[0] - 1) * (bands[1] - 1));
                const GSVertex &cv = st.prim.iip ? v0 : last;
                const float z = static_cast<float>(v0.z), r = cv.r, g = cv.g, b = cv.b, a = cv.a, q = st.prim.fst ? 1.0f : v0.q, fog = v0.fog;
                GpuVertex *o = nullptr;
                if (toScope)
                    o = m_pendingVertices.append(6u * pieces);
                else
                {
                    m_vertices.resize(m_vertices.size() + 6u * pieces);
                    o = m_vertices.data() + m_vertices.size() - 6u * pieces;
                }
                for (int i = 0; i + 1 < bands[0]; ++i)
                    for (int j = 0; j + 1 < bands[1]; ++j)
                    {
                        static constexpr uint8_t cx[6] = {0, 1, 1, 0, 1, 0}, cy[6] = {0, 0, 1, 0, 1, 1};
                        if (ui) // its two triangles have the same bounds
                            m_uiTris.push_back({band[0][i][0], band[1][j][0], band[0][i + 1][0], band[1][j + 1][0], z, q});
                        for (int k = 0; k < 6; ++k, ++o)
                        {
                            const float *px = band[0][i + cx[k]], *py = band[1][j + cy[k]];
                            *o = GpuVertex{px[0], py[0], z, r, g, b, a, px[1], py[1], q, fog};
                        }
                    }
                ++m_coverBands;
                m_coverPieces += pieces;
                m_stats.triangles += 2 * pieces;
            }
            else
            {
                add(v0, last, covered ? corner[0] : nullptr);
                add(v2, last, covered ? corner[1] : nullptr);
                add(v1, last, covered ? corner[2] : nullptr);
                add(v0, last, covered ? corner[0] : nullptr);
                add(v1, last, covered ? corner[2] : nullptr);
                add(v3, last, covered ? corner[3] : nullptr);
                m_stats.triangles += 2;
            }
            ++m_stats.sprites;
            ++m_stats.primitives;
        }
        else
        {
            float corner[3][4]; // sprite cover: x, s, y, t of the three vertices
            float piece[384][4]; // sprite cover with edge bands: x, s, y, t of the pieces' triangles (3 vertices each)
            int pieceVertices = 0;
            bool covered = false;
            if (m_spriteCover && !m_lineQuad)
            {
                // A triangle with its legs on the axes (its vertices on two x and two y values: half of a quad, as full-screen
                // passes draw them) and flat (Z, fog, Q and with Gouraud the colour the same at the three) goes like a sprite: each
                // vertex to ceil(e) - 0.5, S and T (U and V with FST) along the triangle's plane. The quad's two halves share
                // their corners, which move the same (no gap, no overlap); every other triangle stays as it is.
                const GSVertex &p0 = batch.vertices[0], &p1 = batch.vertices[1], &p2 = batch.vertices[2];
                const auto two = [](float a, float b, float c) { return (a == b) + (b == c) + (a == c) == 1; };
                const auto colour = [](const GSVertex &a, const GSVertex &b) { return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a; };
                if (two(p0.x, p1.x, p2.x) && two(p0.y, p1.y, p2.y) && p0.z == p1.z && p1.z == p2.z && p0.fog == p1.fog && p1.fog == p2.fog &&
                    (st.prim.fst || (p0.q == p1.q && p1.q == p2.q && p0.q != 0.0f)) && (!st.prim.iip || (colour(p0, p1) && colour(p1, p2))) &&
                    !thinStroke(p0.x, p0.x == p1.x ? p2.x : p1.x) && !letter())
                {
                    const GSVertex *p[3] = {&p0, &p1, &p2};
                    double x[3], y[3], s[3], t[3];
                    for (int i = 0; i < 3; ++i)
                    {
                        x[i] = static_cast<double>(p[i]->x - ox);
                        y[i] = static_cast<double>(p[i]->y - oy);
                        s[i] = st.prim.fst ? static_cast<double>(p[i]->u) : static_cast<double>(p[i]->s);
                        t[i] = st.prim.fst ? static_cast<double>(p[i]->v) : static_cast<double>(p[i]->t);
                    }
                    const double dx1 = x[1] - x[0], dy1 = y[1] - y[0], dx2 = x[2] - x[0], dy2 = y[2] - y[0], den = dx1 * dy2 - dx2 * dy1;
                    if (den != 0.0)
                    {
                        const double sa = ((s[1] - s[0]) * dy2 - (s[2] - s[0]) * dy1) / den, sb = (dx1 * (s[2] - s[0]) - dx2 * (s[1] - s[0])) / den;
                        const double ta = ((t[1] - t[0]) * dy2 - (t[2] - t[0]) * dy1) / den, tb = (dx1 * (t[2] - t[0]) - dx2 * (t[1] - t[0])) / den;
                        for (int i = 0; i < 3; ++i)
                        {
                            const double nx = std::ceil(x[i]) - 0.5, ny = std::ceil(y[i]) - 0.5;
                            corner[i][0] = static_cast<float>(nx);
                            corner[i][1] = static_cast<float>(s[i] + sa * (nx - x[i]) + sb * (ny - y[i]));
                            corner[i][2] = static_cast<float>(ny);
                            corner[i][3] = static_cast<float>(t[i] + ta * (nx - x[i]) + tb * (ny - y[i]));
                        }
                        covered = true;
                        ++m_coverTriangles;
                        // the edge bands: S and T at the position clamped into [first, last] pixel centre on each axis (the GS's
                        // outermost samples), the moved triangle cut at those centres into up to 3 x 3 cells
                        struct Pt
                        {
                            double x, y;
                        };
                        const Pt tri[3] = {{corner[0][0], corner[0][2]}, {corner[1][0], corner[1][2]}, {corner[2][0], corner[2][2]}};
                        const double xl = std::min({tri[0].x, tri[1].x, tri[2].x}), xh = std::max({tri[0].x, tri[1].x, tri[2].x});
                        const double yl = std::min({tri[0].y, tri[1].y, tri[2].y}), yh = std::max({tri[0].y, tri[1].y, tri[2].y});
                        const double area2 = (tri[1].x - tri[0].x) * (tri[2].y - tri[0].y) - (tri[2].x - tri[0].x) * (tri[1].y - tri[0].y);
                        if (!st.prim.tme)
                            ++m_coverPlain; // S and T are not read: the moved triangle in one piece
                        else if (xl < xh && yl < yh && area2 != 0.0)
                        {
                            // the coordinates' clamp range per axis: the outermost centres, for HD icon art the triangle's own extent
                            // within the bands (a cell edge there too)
                            const double xo0 = std::min({x[0], x[1], x[2]}), xo1 = std::max({x[0], x[1], x[2]});
                            const double yo0 = std::min({y[0], y[1], y[2]}), yo1 = std::max({y[0], y[1], y[2]});
                            const double cxl = hdIconArt ? std::min(std::max(xl, xo0), xl + 0.5) : xl + 0.5, cxh = hdIconArt ? std::max(std::min(xh, xo1), xh - 0.5) : xh - 0.5;
                            const double cyl = hdIconArt ? std::min(std::max(yl, yo0), yl + 0.5) : yl + 0.5, cyh = hdIconArt ? std::max(std::min(yh, yo1), yh - 0.5) : yh - 0.5;
                            double gx[6], gy[6];
                            int nx = 0, ny = 0;
                            for (double v : {xl, cxl, xl + 0.5, xh - 0.5, cxh, xh})
                                if (!nx || v > gx[nx - 1])
                                    gx[nx++] = v;
                            for (double v : {yl, cyl, yl + 0.5, yh - 0.5, cyh, yh})
                                if (!ny || v > gy[ny - 1])
                                    gy[ny++] = v;
                            const auto inside = [&](double px, double py) // on an edge counts
                            {
                                for (int e = 0; e < 3; ++e)
                                {
                                    const Pt &a = tri[e], &b = tri[(e + 1) % 3];
                                    if (((b.x - a.x) * (py - a.y) - (b.y - a.y) * (px - a.x)) * area2 < 0.0)
                                        return false;
                                }
                                return true;
                            };
                            const auto cut = [&](int e, int axis, double c, Pt &out)
                            {
                                Pt a = tri[e], b = tri[(e + 1) % 3];
                                if (b.x < a.x || (b.x == a.x && b.y < a.y))
                                    std::swap(a, b); // one order: the same point in every cell
                                const double pa = axis ? a.y : a.x, pb = axis ? b.y : b.x;
                                if (pa == pb || c < std::min(pa, pb) || c > std::max(pa, pb))
                                    return false;
                                const double u = (c - pa) / (pb - pa);
                                out = axis ? Pt{a.x + u * (b.x - a.x), c} : Pt{c, a.y + u * (b.y - a.y)};
                                return true;
                            };
                            bool full = false;
                            for (int i = 0; i + 1 < nx && !full; ++i)
                                for (int j = 0; j + 1 < ny && !full; ++j)
                                {
                                    const double X0 = gx[i], X1 = gx[i + 1], Y0 = gy[j], Y1 = gy[j + 1];
                                    Pt poly[16];
                                    int n = 0;
                                    const auto put = [&](const Pt &p)
                                    {
                                        if (p.x < X0 || p.x > X1 || p.y < Y0 || p.y > Y1)
                                            return;
                                        for (int k = 0; k < n; ++k)
                                            if (poly[k].x == p.x && poly[k].y == p.y)
                                                return;
                                        if (n < 16)
                                            poly[n++] = p;
                                    };
                                    for (const Pt &p : tri)
                                        put(p);
                                    for (const Pt &p : {Pt{X0, Y0}, Pt{X1, Y0}, Pt{X1, Y1}, Pt{X0, Y1}})
                                        if (inside(p.x, p.y))
                                            put(p);
                                    for (int e = 0; e < 3; ++e)
                                        for (int axis = 0; axis < 2; ++axis)
                                            for (double c : {axis ? Y0 : X0, axis ? Y1 : X1})
                                            {
                                                Pt p;
                                                if (cut(e, axis, c, p))
                                                    put(p);
                                            }
                                    if (n < 3)
                                        continue;
                                    double mx = 0.0, my = 0.0;
                                    for (int k = 0; k < n; ++k)
                                    {
                                        mx += poly[k].x;
                                        my += poly[k].y;
                                    }
                                    mx /= n;
                                    my /= n;
                                    // the order of atan2(y - my, x - mx) without the call: the half plane first ((-pi, 0) below the
                                    // centre, 0 right of it, (0, pi) above, pi left), then the cross product's sign
                                    std::sort(poly, poly + n, [&](const Pt &a, const Pt &b) {
                                        const double ax = a.x - mx, ay = a.y - my, bx = b.x - mx, by = b.y - my;
                                        const int ha = ay < 0.0 ? 0 : ay > 0.0 ? 2 : ax < 0.0 ? 3 : 1, hb = by < 0.0 ? 0 : by > 0.0 ? 2 : bx < 0.0 ? 3 : 1;
                                        if (ha != hb)
                                            return ha < hb;
                                        return (ha == 0 || ha == 2) && ax * by - ay * bx > 0.0;
                                    });
                                    for (int k = 1; k + 1 < n; ++k)
                                    {
                                        const Pt *f[3] = {&poly[0], &poly[k], &poly[k + 1]};
                                        if ((f[1]->x - f[0]->x) * (f[2]->y - f[0]->y) == (f[2]->x - f[0]->x) * (f[1]->y - f[0]->y))
                                            continue; // no area
                                        if (pieceVertices + 3 > 384)
                                        {
                                            full = true; // cannot happen (25 cells, 7 corners each); the triangle goes out as rev2's
                                            break;
                                        }
                                        for (const Pt *p : f)
                                        {
                                            const double px = std::clamp(p->x, cxl, cxh), py = std::clamp(p->y, cyl, cyh);
                                            float *o = piece[pieceVertices++];
                                            o[0] = static_cast<float>(p->x);
                                            o[1] = static_cast<float>(s[0] + sa * (px - x[0]) + sb * (py - y[0]));
                                            o[2] = static_cast<float>(p->y);
                                            o[3] = static_cast<float>(t[0] + ta * (px - x[0]) + tb * (py - y[0]));
                                        }
                                    }
                                }
                            if (full)
                                pieceVertices = 0;
                            else
                            {
                                ++m_coverBands;
                                m_coverPieces += static_cast<uint64_t>(pieceVertices / 3);
                            }
                        }
                    }
                }
            }
            if (float threads[6][4]; tagString(batch, ox, oy, threads))
            {
                for (const auto &at : threads)
                    add(batch.vertices[2], batch.vertices[2], at);
                m_box[0] = 0;
                m_stats.triangles += 2u;
            }
            float slanted[15][4], ofBar[3][4];
            bool clear[15];
            if (m_font && barPicture(batch, ox, oy, ofBar))
            {
                for (int k = 0; k < 3; ++k)
                    add(batch.vertices[k], batch.vertices[2], ofBar[k]);
                ++m_stats.triangles;
            }
            else if (const int corners = covered ? 0 : slantedPicture(batch, ox, oy, slanted, clear))
            {
                GSVertex v = batch.vertices[2], faded = v; // one colour: the last vertex's, as its three have
                faded.a = 0;
                for (int k = 0; k < corners; ++k)
                    add(clear[k] ? faded : v, clear[k] ? faded : v, slanted[k]);
                m_box[0] = std::min(m_box[0], box[0] - 1);
                m_box[1] = std::min(m_box[1], box[1] - 1);
                m_box[2] = std::max(m_box[2], box[2] + 1);
                m_box[3] = std::max(m_box[3], box[3] + 1);
                m_stats.triangles += static_cast<uint64_t>(corners / 3);
            }
            else if (pieceVertices)
            {
                for (int k = 0; k < pieceVertices; ++k)
                    add(batch.vertices[0], batch.vertices[2], piece[k]);
                m_stats.triangles += static_cast<uint64_t>(pieceVertices / 3);
            }
            else
            {
                if (m_addBox && !covered && triangle && (c.alpha & 0xFFu) == 0x48u && c.zbuf.zmask && !st.prim.fst)
                {
                    // addbox-1225: a large one of one colour and one Q is looked at when the batch is drawn.
                    const int32_t pw = std::min<int32_t>(box[2], c.scissor.x1 + 1) - std::max<int32_t>(box[0], c.scissor.x0);
                    const int32_t ph = std::min<int32_t>(box[3], static_cast<int32_t>(c.scissor.y1 + m_yOffset) + 1) - std::max<int32_t>(box[1], static_cast<int32_t>(c.scissor.y0 + m_yOffset));
                    const GSVertex &p0 = batch.vertices[0], &p1 = batch.vertices[1], &p2 = batch.vertices[2];
                    const auto colour = [](const GSVertex &a, const GSVertex &b) { return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a; };
                    if (pw > 0 && ph > 0 && int64_t(pw) * ph >= kAddBoxSaves && p0.q == p1.q && p0.q == p2.q && p0.q > 1e-8f && (!st.prim.iip || (colour(p0, p2) && colour(p1, p2))) && addsModulated(st))
                    {
                        const float most = std::ceil(std::max({static_cast<float>(p2.r), static_cast<float>(p2.g), static_cast<float>(p2.b)})), alpha = std::ceil(static_cast<float>(p2.a));
                        if (most >= 0.0f && most <= 256.0f && alpha >= 0.0f && alpha <= 256.0f)
                        {
                            AddTriangle v;
                            v.first = toScope ? m_pendingVertices.size() - m_batchStart : m_vertices.size();
                            for (int i = 0; i < 3; ++i)
                            {
                                const GSVertex &p = batch.vertices[i];
                                v.x[i] = p.x - ox;
                                v.y[i] = p.y - oy;
                                v.s[i] = p.s / p.q;
                                v.t[i] = p.t / p.q;
                            }
                            v.weight = static_cast<uint32_t>(most) * static_cast<uint32_t>(alpha);
                            v.pixels = pw * ph;
                            m_addTriangles.push_back(v);
                        }
                    }
                }
                add(batch.vertices[0], batch.vertices[2], covered ? corner[0] : nullptr);
                add(batch.vertices[1], batch.vertices[2], covered ? corner[1] : nullptr);
                add(batch.vertices[2], batch.vertices[2], covered ? corner[2] : nullptr);
                ++m_stats.triangles;
            }
            ++m_stats.primitives;
        }
    }

    // (Cs * As >> 7) + Cd, clamped, with the alpha and the Z buffer left as they are and no test of the frame's alpha: what such draws do to a pixel is
    // the same in any order (PipelineKey::add). In a CT24 frame the stored alpha stays anyway. The alpha test counts only where a failing pixel writes something else
    // than a passing one: with Z and alpha masked that is AFAIL 0 and 2 (no colour), not 1 and 3. A texture on the frame's own pages stays on ps_exact.
    bool GSRenderer::addsOnly(const GSDrawState &st) const
    {
        const GSContext &c = st.context;
        const bool ct24 = c.frame.psm == GS_PSM_CT24;
        return m_addBlend && !m_feedback && (ct24 || c.frame.psm == GS_PSM_CT32) && st.prim.abe && !st.pabe && (st.colclamp & 1u) && (c.alpha & 0xFFu) == 0x48u &&
               c.zbuf.zmask && (ct24 ? (c.frame.fbmsk & 0xFFFFFFu) == 0u : c.frame.fbmsk == 0xFF000000u) && (ct24 || ((c.test >> 14) & 1u) == 0u);
    }

    bool GSRenderer::addsModulated(const GSDrawState &st) const
    {
        const GSContext &c = st.context;
        return m_addEarly && st.prim.tme && c.tex0.tcc && c.tex0.tfx == 0u && !st.prim.fge && (c.clamp & 2u) == 0u && (c.clamp & 8u) == 0u && addsOnly(st);
    }

    namespace
    {
        uint32_t boundsShift(uint32_t n) // cells of 1 << shift texels: at most 64
        {
            uint32_t shift = 0;
            while (((n - 1u) >> shift) >= 64u)
                ++shift;
            return shift;
        }
    }

    // Texture::bounds of a `width` x `height` texture from the texels its draws read (scale: of the enlarged copy, scale x scale a texel).
    std::unique_ptr<Texture> GSRenderer::makeBounds(const uint32_t *texels, uint32_t width, uint32_t height, uint32_t scale)
    {
        constexpr uint32_t kReach = 2u; // gs_draw.hlsl's tooWeak
        const auto from = std::chrono::steady_clock::now();
        const size_t count = static_cast<size_t>(width) * height;
        std::vector<uint8_t> most[2] = {std::vector<uint8_t>(count), std::vector<uint8_t>(count)}; // the largest of r, g, b, and of alpha, a texel
        for (uint32_t y = 0; y < height * scale; ++y)
        {
            const uint32_t *row = texels + static_cast<size_t>(y) * width * scale;
            uint8_t *colour = most[0].data() + static_cast<size_t>(y / scale) * width, *alpha = most[1].data() + static_cast<size_t>(y / scale) * width;
            for (uint32_t x = 0; x < width; ++x)
                for (uint32_t k = 0; k < scale; ++k, ++row)
                {
                    const uint32_t t = *row;
                    colour[x] = static_cast<uint8_t>(std::max({static_cast<uint32_t>(colour[x]), t & 0xFFu, (t >> 8) & 0xFFu, (t >> 16) & 0xFFu}));
                    alpha[x] = static_cast<uint8_t>(std::max(static_cast<uint32_t>(alpha[x]), t >> 24));
                }
        }
        // The largest within kReach texels, over the edges too: right for REPEAT, never too small for CLAMP.
        std::vector<uint8_t> wide(count);
        const uint32_t back = kReach % width, up = kReach % height;
        for (std::vector<uint8_t> &m : most)
        {
            for (uint32_t y = 0; y < height; ++y)
                for (uint32_t x = 0; x < width; ++x)
                {
                    uint8_t v = 0;
                    for (uint32_t k = 0, at = (x + width - back) % width; k <= 2u * kReach; ++k, at = at + 1u == width ? 0u : at + 1u)
                        v = std::max(v, m[static_cast<size_t>(y) * width + at]);
                    wide[static_cast<size_t>(y) * width + x] = v;
                }
            std::fill(m.begin(), m.end(), uint8_t{0});
            for (uint32_t y = 0; y < height; ++y)
                for (uint32_t k = 0, at = (y + height - up) % height; k <= 2u * kReach; ++k, at = at + 1u == height ? 0u : at + 1u)
                    for (uint32_t x = 0; x < width; ++x)
                        m[static_cast<size_t>(y) * width + x] = std::max(m[static_cast<size_t>(y) * width + x], wide[static_cast<size_t>(at) * width + x]);
        }
        const uint32_t sx = boundsShift(width), sy = boundsShift(height), w = ((width - 1u) >> sx) + 1u, h = ((height - 1u) >> sy) + 1u;
        std::vector<uint32_t> cells(static_cast<size_t>(w) * h);
        for (uint32_t y = 0; y < height; ++y)
            for (uint32_t x = 0; x < width; ++x)
            {
                const size_t at = static_cast<size_t>(y) * width + x;
                uint32_t &cell = cells[static_cast<size_t>(y >> sy) * w + (x >> sx)];
                cell = std::max(cell, static_cast<uint32_t>(most[0][at]) * most[1][at]);
            }
        std::shared_ptr<AddTable> table;
        if (m_addBox)
        {
            table = std::make_shared<AddTable>();
            table->cellsX = w;
            table->cellsY = h;
            table->shiftX = sx;
            table->shiftY = sy;
            table->cells = cells;
        }
        for (uint32_t &cell : cells)
            cell = (cell >> 8) | ((cell & 0xFFu) << 8);
        std::unique_ptr<Texture> made = m_device.createTexture(w, h, cells.data(), false); // none: its draws read the texture as before
        if (made)
            made->table = std::move(table);
        const uint64_t us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - from).count());
        m_boundsUs += us;
        m_boundsMaxUs = std::max(m_boundsMaxUs, us);
        m_boundsMade[scale > 1u ? 1 : 0] += made ? 1u : 0u;
        return made;
    }

    // An additive draw reads this texture: its bounds from GS memory as the CPU has it, in a later field than its last fill (not for one filled every field).
    void GSRenderer::boundsHit(const GSDrawState &st, CachedTexture &slot, const std::bitset<512> &pages, uint32_t partCount)
    {
        slot.boundsWanted = true;
        if (slot.boundsDone || slot.boundsFill >= m_field || m_boundsField == m_field || slot.upscaled || (pages & m_cpuStale).any())
            return; // one table a field at most
        slot.boundsDone = true;
        const uint32_t w = st.textureWidth, h = st.textureHeight;
        if (partCount || slot.scale != 1u || !w || !h || w * h > kBoundsTexels)
            return;
        m_boundsField = m_field;
        std::vector<uint32_t> texels;
        if (m_memory.decodeTexture(st.context.tex0, st.texa, w, h, texels) && texels.size() == static_cast<size_t>(w) * h)
            slot.texture->bounds = makeBounds(texels.data(), w, h, 1u);
    }

    bool GSRenderer::feedbackClean(const GSPrimitiveBatch &batch, bool sprite) const
    {
        if (m_feedbackDrawn[0] > m_feedbackDrawn[2])
            return true; // nothing drawn since the texture was made
        const GSDrawState &st = batch.state;
        const GSContext &c = st.context;
        const int32_t w = static_cast<int32_t>(st.textureWidth), h = static_cast<int32_t>(st.textureHeight);
        // The texel coordinates (before the wrap) its pixels can sample, as gs_draw.hlsl's sampleTexture makes them:
        // U/V in 1/16 texels; S/T over Q (screen-linear S, T, Q: between the vertices' S/Q, T/Q while every Q has the same
        // sign; a sprite's S/Q, T/Q go linearly from one vertex's to the other's).
        float u0 = INFINITY, v0 = INFINITY, u1 = -INFINITY, v1 = -INFINITY;
        const bool positive = batch.vertices[0].q > 0.0f;
        for (uint32_t i = 0; i < batch.vertexCount; ++i)
        {
            const GSVertex &v = batch.vertices[i];
            float u, t;
            if (st.prim.fst)
            {
                u = v.u / 16.0f;
                t = v.v / 16.0f;
            }
            else
            {
                if (!(std::fabs(v.q) > 1.0e-6f) || (!sprite && (v.q > 0.0f) != positive))
                    return false;
                u = v.s / v.q * static_cast<float>(w);
                t = v.t / v.q * static_cast<float>(h);
            }
            if (!(std::fabs(u) < 65536.0f) || !(std::fabs(t) < 65536.0f))
                return false;
            u0 = std::min(u0, u);
            u1 = std::max(u1, u);
            v0 = std::min(v0, t);
            v1 = std::max(v1, t);
        }
        // Nearest takes int(uv), bilinear floor(uv - 0.5) and the texel after it: two texels of margin each way.
        int32_t r[4] = {static_cast<int32_t>(std::floor(u0)) - 2, static_cast<int32_t>(std::floor(v0)) - 2,
                        static_cast<int32_t>(std::floor(u1)) + 2, static_cast<int32_t>(std::floor(v1)) + 2};
        // Then the wrap mode (inclusive bounds; every mode keeps their order).
        const auto wrap = [](int32_t &lo, int32_t &hi, uint32_t mode, int32_t rmin, int32_t rmax, int32_t size)
        {
            switch (mode)
            {
            case 0u: // REPEAT
                if (lo < 0 || hi >= size)
                {
                    lo = 0;
                    hi = size - 1;
                }
                return true;
            case 1u: // CLAMP
                lo = std::clamp(lo, 0, size - 1);
                hi = std::clamp(hi, 0, size - 1);
                return true;
            case 2u: // REGION_CLAMP
                if (rmin > rmax)
                    return false;
                lo = std::clamp(lo, rmin, rmax);
                hi = std::clamp(hi, rmin, rmax);
                return true;
            default: // REGION_REPEAT: (c & MINU) | MAXU
                lo = rmax;
                hi = rmin | rmax;
                return true;
            }
        };
        if (!wrap(r[0], r[2], static_cast<uint32_t>(c.clamp & 3u), static_cast<int32_t>((c.clamp >> 4) & 0x3FFu),
                  static_cast<int32_t>((c.clamp >> 14) & 0x3FFu), w) ||
            !wrap(r[1], r[3], static_cast<uint32_t>((c.clamp >> 2) & 3u), static_cast<int32_t>((c.clamp >> 24) & 0x3FFu),
                  static_cast<int32_t>((c.clamp >> 34) & 0x3FFu), h))
            return false;
        // Only texels copied from the target (the others come from GS memory, where the draws do not go).
        const Rect &a = m_source.area;
        if (r[0] < a.x0 || r[1] < a.y0 || r[2] >= a.x1 || r[3] >= a.y1)
            return false;
        // In target pixels: they must miss everything drawn since the copy.
        const int32_t dx = static_cast<int32_t>(m_source.x) - a.x0, dy = static_cast<int32_t>(m_source.y) - a.y0;
        return r[2] + dx < m_feedbackDrawn[0] || r[0] + dx > m_feedbackDrawn[2] || r[3] + dy < m_feedbackDrawn[1] ||
               r[1] + dy > m_feedbackDrawn[3];
    }

    const Texture *GSRenderer::texture(const GSDrawState &st)
    {
        m_lastKey.clear(); // the bound texture's full key, set where a cached texture is hit (notePicture reads it)
        ClassScope clsScope_(m_cls, NativeDeviceClasses::RenderTexture); // R0d
        const GSTex0Reg &t = st.context.tex0;
        const uint32_t w = st.textureWidth, h = st.textureHeight;
        m_textureScale = 1u; // scale-native: the returned texture's CachedTexture::scale (1 on every other path)
        m_textureFromTarget = false;
        m_textureUp = nullptr;
        m_textureUpWrap = 0u;
        m_texturePlace = 0u;
        if (m_packWorker && (m_packWorker->ready() || (!m_packWaiting.empty() && !m_packCappedNow)))
        {
            const auto from = std::chrono::steady_clock::now();
            packTake();
            m_packFieldTakeUs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - from).count());
        }
        if (m_upscaler && (m_upscaler->ready() || !m_upWaiting.empty()))
            upscaleTake();
        knownEndField();
        if (m_hdFont)
        {
            std::vector<std::unique_ptr<Texture>> gone;
            m_hdFont->endField(m_field, gone);
            for (auto &t : gone)
                m_upRetired.push_back(std::move(t));
        }
        // prepareTexture's sources (n4-b b7: up to kTexelSources, in GS memory order).
        std::array<TexelSource, kTexelSources> parts{};
        uint32_t partCount = 0;
        if (m_source.target)
        {
            parts[partCount++] = m_source;
            for (uint32_t i = 0; i < m_moreCount; ++i)
                parts[partCount++] = m_moreSources[i];
        }
        std::bitset<512> own;
        for (uint32_t i = 0; i < partCount; ++i)
        {
            if (!refresh(*parts[i].target)) // pages written through GS memory since: into the target first
                return nullptr;
            own |= parts[i].target->pages;
        }
        Target *const source = partCount ? parts[0].target : nullptr;
        // The write count of its pages: a transfer or a target copied back may have changed the texels.
        static const int memoKnob = []
        {
            const char *v = std::getenv("PS2X_NATIVE_TEX_MEMO");
            const int k = v && *v ? std::atoi(v) : 1; // default on (bit-exact), =0 off, =2 self-check
            if (k)
                std::fprintf(stderr, "[gs] native tex memo: PS2X_NATIVE_TEX_MEMO=%d%s\n", k, k == 2 ? " (self-check)" : "");
            return k;
        }();
        const bool memoFits = t.tbp0 <= 0x3FFFu && t.tbw <= 0x3Fu && w <= 0x7FFu && h <= 0x7FFu; // the memo tag holds them whole
        const PagesMemo *memo = memoKnob && memoFits ? &pagesMemo(t.psm, t.tbp0, t.tbw, w, h) : nullptr; // gscost-1219 lever 2
        const std::bitset<512> pages = memo ? memo->pages : GSMemory::pagesOf(t.psm, t.tbp0, t.tbw, 0, 0, w, h);
        const uint64_t version = [&]
        {
            if (!memo || memo->count == 0xFFu)
                return m_memory.version(pages);
            uint64_t latest = 0;
            for (uint32_t i = 0; i < memo->count; ++i)
                latest = std::max(latest, m_memory.pageVersion(memo->list[i]));
            return latest;
        }();
        if (memoKnob == 2 && (pages != GSMemory::pagesOf(t.psm, t.tbp0, t.tbw, 0, 0, w, h) || version != m_memory.version(pages)))
        {
            std::fprintf(stderr, "[gs] native tex memo: DIFFERS (psm %x tbp0 %x tbw %u %ux%u)\n", t.psm, t.tbp0, t.tbw, w, h);
            std::fflush(stderr);
            std::abort();
        }
        struct Depth
        {
            uint32_t &d;
            explicit Depth(uint32_t &x) : d(x) { ++d; }
            ~Depth() { --d; }
        } depth(m_textureDepth);
        std::vector<uint64_t> keyOwn;
        std::vector<uint64_t> &key = memo && m_textureDepth == 1u ? m_keyKept : keyOwn; // a nested call keeps its own
        // The key leaves out that write count and the source target's version: a texture whose texels changed is
        // filled again in place, not made and freed again (a render-to-texture pass changes it every field).
        key.assign({t.tbp0, t.tbw, t.psm, w, h, t.cpsm, t.csm, t.csa, m_memory.paletteHash(t)});
        m_stats.paletteHashes = m_memory.paletteHashes();
        m_stats.paletteHits = m_memory.paletteHashHits();
        m_stats.clutHashHits = m_memory.clutHashHits();
        if (t.psm == GS_PSM_CT24 || t.psm == GS_PSM_CT16 || t.psm == GS_PSM_CT16S || isIndexedPsm(t.psm))
            key.push_back(st.texa.ta0 | (st.texa.ta1 << 8) | (st.texa.aem ? 0x10000u : 0u));
        if (TexDump *dump = texDump())
        {
            const uint64_t clamp = st.context.clamp & 0xFFFFFFFFFFFull;
            uint64_t h = 1469598103934665603ull;
            for (uint64_t v : {static_cast<uint64_t>(t.tbp0), static_cast<uint64_t>(t.tbw), static_cast<uint64_t>(t.psm), static_cast<uint64_t>(t.tw),
                               static_cast<uint64_t>(t.th), static_cast<uint64_t>(t.cpsm), static_cast<uint64_t>(t.csm), static_cast<uint64_t>(t.csa),
                               static_cast<uint64_t>(t.cbp), m_memory.clutVersion(),
                               static_cast<uint64_t>(st.texa.ta0 | (st.texa.ta1 << 8) | (st.texa.aem ? 0x10000u : 0u)), clamp, version,
                               static_cast<uint64_t>(partCount)})
                h = (h ^ v) * 1099511628211ull;
            if (dump->seen.insert(h).second)
            {
                ++dump->looked;
                bool fetched = false, written = false;
                if (!partCount && (pages & m_cpuStale).any() && texpack::cpuCurrent(m_memory.validWords(), pages & m_cpuStale, t, st.context.clamp))
                    written = true; // every hashed bit is CPU-written since the GPU's last store: named from the CPU copy
                else if (dump->fetchStale && !partCount && (pages & m_cpuStale).any())
                    fetched = fetch(pages, FetchTexture);
                if ((pages & m_cpuStale).any() && !written)
                {
                    ++dump->stale;
                    // once per place and format (render-to-texture pages are stale again every field)
                    if (dump->staleSeen.insert(static_cast<uint64_t>(t.tbp0) | static_cast<uint64_t>(t.psm) << 16 | static_cast<uint64_t>(t.tw) << 24 |
                                               static_cast<uint64_t>(t.th) << 28 | static_cast<uint64_t>(t.tbw) << 32).second)
                    std::fprintf(dump->file, "- stale %x %u %x %u %u %llx %llu\n", t.tbp0, t.tbw, t.psm, t.tw, t.th, static_cast<unsigned long long>(clamp),
                                 static_cast<unsigned long long>(m_field));
                }
                else
                {
                    bool gpu = false;
                    for (uint32_t page = 0; page < 512u && !gpu; ++page)
                        gpu = pages[page] && m_memory.pageBy(page) == GSMemory::ByGpu;
                    const texpack::Key k = texpack::makeKey(m_memory, t, st.texa, st.context.clamp, dump->temp);
                    if (k.valid)
                    {
                        const std::string name = texpack::dumpName(k);
                        if (dump->names.insert(name).second)
                        {
                            ++dump->written;
                            std::fprintf(dump->file, "%s %s%s%s %x %u %x %u %u %llx %llu\n", name.c_str(), partCount ? "target" : gpu ? "gpu" : "ok",
                                         k.expanded ? ",expanded" : "", fetched ? ",fetched" : written ? ",written" : "", t.tbp0, t.tbw, t.psm, t.tw, t.th, static_cast<unsigned long long>(clamp),
                                         static_cast<unsigned long long>(m_field));
                            std::fflush(dump->file);
                        }
                    }
                }
            }
        }
        if (partCount && !m_texelSources)
            key.push_back(source->id); // made from the target on the GPU
        else if (partCount)
        {
            // n4-b b7: by the targets' places, not their ids (a target made again each field keeps its textures).
            key.push_back(0x8000000000000000ull | partCount);
            for (uint32_t i = 0; i < partCount; ++i)
                key.push_back(parts[i].target->block);
        }
        // From GS memory, unless the targets cover all of it (their drawn pages are not in GS memory then) or only the
        // targets changed since the texture was filled from them and it. The rows no target covers across the texture
        // are decoded (bands; b7: on the GPU only those, the targets' texels copied over them after).
        std::array<Rect, kTexelSources + 1> bands{};
        uint32_t bandCount = 0;
        {
            std::array<std::pair<int32_t, int32_t>, kTexelSources> rows{};
            uint32_t full = 0;
            for (uint32_t i = 0; i < partCount; ++i)
                if (parts[i].area.x0 == 0 && parts[i].area.x1 == static_cast<int32_t>(w))
                    rows[full++] = {parts[i].area.y0, parts[i].area.y1};
            std::sort(rows.begin(), rows.begin() + full);
            int32_t y = 0;
            for (uint32_t i = 0; i < full; ++i)
            {
                if (rows[i].first > y)
                    bands[bandCount++] = Rect{0, y, static_cast<int32_t>(w), rows[i].first};
                y = std::max(y, rows[i].second);
            }
            if (y < static_cast<int32_t>(h))
                bands[bandCount++] = Rect{0, y, static_cast<int32_t>(w), static_cast<int32_t>(h)};
        }
        if (!m_texelSources && bandCount != 0) // off: all of it, as before b7
        {
            bands[0] = Rect{0, 0, static_cast<int32_t>(w), static_cast<int32_t>(h)};
            bandCount = 1;
        }
        // scale-native: made at the targets' scale (its own key: a draw that cannot read it scaled gets the 1x one).
        const uint32_t wms = static_cast<uint32_t>(st.context.clamp & 3u), wmt = static_cast<uint32_t>((st.context.clamp >> 2) & 3u);
        bool scaled = m_rtScale && partCount && !isIndexedPsm(t.psm) && wms != 3u && wmt != 3u;
        bool mean = false;
        if (scaled && m_bloomShape >= kBloomReduce && m_bloomShape <= kBloomHalfTexel) // bloom-native: the targets' centre samples
        {
            scaled = false;
            mean = m_bloomMean; // bloom-even: the mean of their 2x2 centre samples, its own key (another draw's 1x texture has the centre sample)
            ++m_bloomDraws;
        }
        if (mean)
            key.push_back(0x2000000000000000ull | m_scale);
        if (scaled)
            key.push_back(0x4000000000000000ull | m_scale);
        auto found = m_textures.find(key);
        if (scaled && found == m_textures.end())
        {
            size_t held = 0;
            for (const auto &[k, c] : m_textures)
                held += c.scale > 1u ? c.bytes : 0u;
            if (held + static_cast<size_t>(w) * h * 4u * m_scale * m_scale > kScaledBudget)
            {
                scaled = false; // past the budget: at 1x, as without the knob
                ++m_scaledFallback;
                key.pop_back();
                found = m_textures.find(key);
            }
        }
        const bool known = found != m_textures.end();
        const auto sameRect = [](const Rect &a, const Rect &b) { return a.x0 == b.x0 && a.y0 == b.y0 && a.x1 == b.x1 && a.y1 == b.y1; };
        bool sameArea = known && found->second.partCount == partCount;
        bool sameParts = sameArea;
        for (uint32_t i = 0; sameArea && i < partCount; ++i)
        {
            const CachedTexture::Part &had = found->second.parts[i];
            sameArea = sameRect(had.area, parts[i].area);
            sameParts = sameParts && had.id == parts[i].target->id && had.version == parts[i].target->version;
        }
        sameParts = sameParts && sameArea;
        // esrgan R5: the same bytes loaded again into the texture's pages are not new texels: the slot (and its copy, its place's
        // motion) stays, at the new version. Only pages the CPU copy holds (none drawn by the GS, none older than the GPU's).
        uint64_t upHash = 0;
        const bool upHashable = m_upscaler && (m_upscaler->mode() == TexUpscaleMode::Esrgan || knownCandidate(st)) && partCount == 0u && (pages & m_cpuStale).none() &&
                                [&] {
                                    for (uint32_t page = 0; page < 512u; ++page)
                                        if (pages[page] && m_memory.pageBy(page) == GSMemory::ByGpu)
                                            return false;
                                    return true;
                                }();
        // Not a slot decoded ahead for a load since (decodeAhead): its image holds that load's texels already, not the ones upHash is of.
        if (known && sameParts && found->second.version != version && upHashable && found->second.upHash != 0u && found->second.aheadVersion == 0u)
        {
            upHash = upPagesHash(m_memory.data(), pages);
            if (upHash == found->second.upHash)
            {
                found->second.version = version;
                ++m_upSameUploads;
            }
        }
        if (known && sameParts && found->second.version == version)
        {
            ++m_stats.textureHits;
            found->second.used = m_field;
            m_textureScale = m_rtScale ? found->second.scale : 1u;
            m_textureFromTarget = found->second.fromTarget;
            if (g_drawTrace.on)
                traceTextureInfo(st, parts, partCount, wms, wmt, found->second.scale, true, false, false, 0u, found->second.storage, false);
            m_lastKey = key;
            if (m_addEarly && addsModulated(st))
                boundsHit(st, found->second, pages, partCount);
            if (m_upscaler && !knownBind(st, found->second, key, pages, partCount))
                upscaleHit(st, found->second, key, pages, partCount);
            if (m_hdIcons)
                hdIconCheck(st, found->second, pages, partCount);
            if (m_hdFont)
                hdFontCheck(st, found->second, pages, partCount);
            if (m_pack)
                packCheck(st, found->second, pages, partCount);
            return found->second.texture.get();
        }
        // Stats::copyWhy: no texture yet / the source drew since / another area / GS memory newer.
        const uint32_t copyWhy = !known ? 0u : !sameArea ? 2u : found->second.version != version ? 3u : 1u;
        const uint32_t decodeWhy = !known ? 0u : found->second.version != version ? 1u : 2u; // Stats::decodeWhy
        uint32_t memoryBy = 0; // GS memory newer: what wrote its newest page (Stats::decodeMemoryBy)
        if (decodeWhy == 1u)
        {
            uint64_t newest = 0;
            for (uint32_t page = 0; page < 512u; ++page)
                if (pages[page] && m_memory.pageVersion(page) > newest)
                {
                    newest = m_memory.pageVersion(page);
                    memoryBy = m_memory.pageBy(page);
                }
        }
        uint64_t untimed = 0;
        Timer timer{m_mirror ? untimed : m_stats.decodeMicros}; // mirror mode: the CPU decode alone
        const bool whole = partCount && bandCount == 0;
        const bool decode = !whole && !(known && sameArea && found->second.decoded && found->second.version == version);
        // Mirror mode: decoded on the GPU from its copy of GS memory (into a texture made for it), else on the CPU.
        // scale-native: the rows no target covers are decoded at the scale too: on the GPU (each texel scale x scale) where
        // the 1x texture would be, else on the CPU and written at the scale (writeBands). A CPU decode in mirror mode
        // needs GS memory read back from the GPU (a full GPU wait per texture): the per-field cost of PC packet-scale-1118.
        const bool gpu = decode && gpuDecode(st) && (!known || found->second.storage);
        std::vector<uint32_t> texels;
        if (decode && !gpu)
        {
            // prepareTexture fetched the pages for a CPU decode; a cached texture the GPU cannot write needs them too.
            if (m_mirror && !fetch(pages & ~own, FetchTexture))
                return nullptr;
            Timer cpu{m_mirror ? m_stats.decodeMicros : untimed};
            if (!m_memory.decodeTexture(t, st.texa, w, h, texels))
                ++m_stats.inexact[TextureFormat];
            if (onTextureDecoded)
                onTextureDecoded(st, texels, w, h);
        }
        // 1x: the whole texture from the decode; scaled: each band (rows no target part covers) up to the scale, the
        // parts' copies below fill the rest.
        const auto writeBands = [&](Texture &into) {
            const int32_t S = scaled ? static_cast<int32_t>(m_scale) : 1;
            const uint32_t n = scaled ? bandCount : 1u;
            for (uint32_t i = 0; i < n; ++i)
            {
                const Rect band = scaled ? bands[i] : Rect{0, 0, static_cast<int32_t>(w), static_cast<int32_t>(h)};
                if (!m_device.writeTarget(into, Rect{0, band.y0 * S, static_cast<int32_t>(w) * S, band.y1 * S}, static_cast<uint32_t>(S),
                                          texels.data() + static_cast<size_t>(band.y0) * w))
                {
                    m_error = m_device.error();
                    return false;
                }
            }
            return true;
        };
        Texture *texture = nullptr;
        // setDecodeAhead: the texels of this version went in with an earlier texture's.
        const bool ahead = known && gpu && found->second.aheadVersion != 0u && found->second.aheadVersion == version;
        if (ahead)
        {
            texture = found->second.texture.get();
            found->second.aheadWaste = 0u;
            ++m_stats.aheadUsed;
        }
        else if (known)
        {
            // In order: the draws before read the old texels (or a spare takes the new ones while kept draws read them).
            texture = refillTexture(found->second, !texels.empty() || gpu || whole);
            if (!texture)
                return nullptr;
            if (!texels.empty() && !writeBands(*texture))
                return nullptr;
        }
        else
        {
            const bool storage = source != nullptr || m_mirror;
            const uint32_t ts = scaled ? m_scale : 1u;
            auto created = m_device.createTexture(w * ts, h * ts, texels.empty() || scaled ? nullptr : texels.data(), storage);
            if (!created)
            {
                m_error = m_device.error();
                return nullptr;
            }
            texture = created.get();
            CachedTexture &slot = m_textures[key];
            slot.texture = std::move(created);
            slot.bytes = static_cast<size_t>(w) * h * 4u * ts * ts;
            slot.storage = storage;
            slot.scale = ts;
            m_textureBytes += slot.bytes;
            found = m_textures.find(key);
            if (scaled && !texels.empty() && !writeBands(*texture))
                return nullptr;
            if (scaled)
            {
                ++m_scaledMade;
                size_t held = 0;
                for (const auto &[k, c] : m_textures)
                    held += c.scale > 1u ? c.bytes : 0u;
                m_scaledPeak = std::max(m_scaledPeak, held);
            }
        }
        if (gpu && !ahead)
        {
            closeUnless(EndDecode, nullptr); // not a texture the kept draws read (refillTexture)
            if (!uploadMirror(pages))
                return nullptr;
            Timer gpuTimer{m_stats.mirrorMicros};
            GsMemoryOp op;
            op.kind = GsMemoryOp::Decode;
            op.image = texture;
            GsMemoryConstants &k = op.constants;
            k.block = t.tbp0;
            k.bw = t.tbw;
            k.psm = t.psm;
            k.flags = static_cast<uint32_t>(st.texa.ta0) | static_cast<uint32_t>(st.texa.ta1) << 8 | (st.texa.aem ? 1u << 16 : 0u);
            k.height = h;
            k.scale = scaled ? m_scale : 1u;
            if (isIndexedPsm(t.psm))
            {
                // The CLUT entries (TEXA applied) as decodeTexture takes them.
                std::array<uint32_t, 256> palette{};
                const uint32_t entries = t.psm == GS_PSM_T8 || t.psm == GS_PSM_T8H ? 256u : 16u;
                for (uint32_t i = 0; i < entries; ++i)
                    palette[i] = m_memory.clutEntry(st.texa, i, t);
                const GsMemoryRange range{kGsMemoryPalette, entries * 4u, palette.data()};
                if (!m_device.gsMemoryWrite(&range, 1))
                {
                    m_error = m_device.error();
                    return nullptr;
                }
            }
            for (uint32_t i = 0; i < bandCount; ++i)
            {
                const Rect &band = bands[i];
                k.origin[0] = static_cast<uint32_t>(band.x0);
                k.origin[1] = static_cast<uint32_t>(band.y0);
                k.size[0] = static_cast<uint32_t>(band.x1 - band.x0);
                k.size[1] = static_cast<uint32_t>(band.y1 - band.y0);
                if (!m_device.gsMemoryOp(op))
                {
                    m_error = m_device.error();
                    return nullptr;
                }
                m_stats.decodeTexels += static_cast<uint64_t>(k.size[0]) * k.size[1];
            }
            ++m_stats.gpuDecodes;
            ++m_stats.decodeWhy[decodeWhy];
            if (decodeWhy == 1u)
                ++m_stats.decodeMemoryBy[memoryBy & 3u];
            if (m_decodeAhead && !m_scopeDefer && known && partCount == 0u && bandCount == 1u && decodeWhy == 1u &&
                memoryBy == GSMemory::ByGpu && isIndexedPsm(t.psm) && !decodeAhead(key, op))
                return nullptr;
        }
        if (partCount)
        {
            const int32_t S = static_cast<int32_t>(m_scale);
            for (uint32_t i = 0; i < partCount; ++i)
            {
                const TexelSource &part = parts[i];
                closeUnless(EndCopy, part.target); // after the draws into the target, before the draw that reads it
                // scale-native: every target pixel of the area (scale 1 over area * S), else its centre samples.
                const Rect area = scaled ? Rect{part.area.x0 * S, part.area.y0 * S, part.area.x1 * S, part.area.y1 * S} : part.area;
                TargetTexels how = part.how;
                how.mean = mean;
                if (!m_device.copyTargetToTexture(*texture, area, *part.target->texture, static_cast<int32_t>(part.x) * S,
                                                  static_cast<int32_t>(part.y) * S, scaled ? 1u : m_scale, how))
                {
                    m_error = m_device.error();
                    return nullptr;
                }
                part.target->used = m_field;
                m_stats.copyFeedback += part.target == m_color ? 1u : 0u;
                m_stats.copyTexels += static_cast<uint64_t>(part.area.x1 - part.area.x0) * static_cast<uint64_t>(part.area.y1 - part.area.y0);
            }
            ++m_stats.gpuTextures;
            ++m_stats.copyWhy[copyWhy];
            m_stats.copyWhole += whole ? 1u : 0u;
        }
        ++m_stats.textures;
        CachedTexture &slot = found->second;
        slot.used = m_field;
        slot.pages = pages;
        slot.version = version;
        slot.aheadVersion = 0u;
        slot.partCount = partCount;
        for (uint32_t i = 0; i < kTexelSources; ++i)
            slot.parts[i] = i < partCount ? CachedTexture::Part{parts[i].target->id, parts[i].target->version, parts[i].area} : CachedTexture::Part{};
        slot.decoded = !whole;
        slot.texture->bounds.reset(); // of the texels before
        slot.boundsDone = false;
        slot.boundsFill = m_field;
        slot.boundsWanted = slot.boundsWanted || addsModulated(st);
        m_textureScale = m_rtScale ? slot.scale : 1u;
        // anisotropy: made from targets, or decoded from pages a draw was the last to write.
        slot.fromTarget = partCount != 0;
        if (m_anisotropy)
            for (uint32_t page = 0; page < 512u && !slot.fromTarget; ++page)
                slot.fromTarget = pages[page] && m_memory.pageBy(page) == GSMemory::ByGpu;
        m_textureFromTarget = slot.fromTarget;
        slot.upHash = upHashable ? (upHash ? upHash : upPagesHash(m_memory.data(), pages)) : 0u;
        if (m_upscaler)
        {
            upscaleFilled(slot, known, key, t.cbp);
            entryFilled(st, slot, key);
            knownBind(st, slot, key, pages, partCount);
        }
        if (slot.hdIcon)
            m_upRetired.push_back(std::move(slot.hdIcon)); // kept draws may still read it
        if (m_pack)
        {
            if (slot.packState == 1u && m_packWorker)
                m_packWorker->cancel(slot.packTag); // its result would be for the old texels' lookup
            slot.packState = 0u; // new texels: looked up again; packTex stays (unbound) in case the name is the same
        }
        slot.hdState = 0u;
        if (m_hdIcons)
            hdIconCheck(st, slot, pages, partCount);
        slot.fontState = 0u;
        slot.font = nullptr;
        if (m_hdFont)
            hdFontCheck(st, slot, pages, partCount);
        if (m_pack)
            packCheck(st, slot, pages, partCount);
        if (g_drawTrace.on)
            traceTextureInfo(st, parts, partCount, wms, wmt, slot.scale, false, gpu, decode && !gpu, bandCount, slot.storage, whole);
        return texture;
    }

    // The mask (512 x 448, a texel per pixel) made on the GPU from its copy of GS memory, where texture() decodes the pass's tiles: each
    // pixel's own depth, its high byte through the palette.
    const Texture *GSRenderer::depthMaskTexture(const GSDrawState &st)
    {
        ClassScope clsScope_(m_cls, NativeDeviceClasses::RenderTexture); // R0d
        const GSTex0Reg &t = st.context.tex0;
        m_feedback = m_feedbackColor = false; // begun only with the depth buffer off the frame buffer's pages, and ZMSK on
        m_source = {};
        m_moreCount = 0;
        m_lastKey.clear(); // as texture() starts
        m_textureScale = 1u;
        m_textureFromTarget = true;
        m_textureUp = nullptr;
        m_textureUpWrap = 0u;
        m_texturePlace = 0u;
        // What was drawn on the depth buffer's pages goes into GS memory first, each target whole (prepareTexture).
        const std::bitset<512> pages = GSMemory::pagesOf(st.context.zbuf.psm, t.tbp0, DepthMaskList::kColumns, 0, 0, DepthMaskList::kWidth, DepthMaskList::kHeight);
        std::bitset<512> wanted = pages;
        for (const auto &target : m_targets)
            if ((target->dirty & pages).any())
                wanted |= target->dirty;
        m_syncReason = "the depth mask";
        syncPages(wanted, FetchTexture, false);
        Texture *texture = nullptr;
        if (!m_maskSlot.texture)
        {
            m_maskSlot.texture = m_device.createTexture(DepthMaskList::kWidth, DepthMaskList::kHeight, nullptr, true);
            m_maskSlot.storage = true;
            m_maskSlot.bytes = static_cast<size_t>(DepthMaskList::kWidth) * DepthMaskList::kHeight * 4u;
            m_textureBytes += m_maskSlot.bytes;
            texture = m_maskSlot.texture.get();
            if (!texture)
                m_error = m_device.error();
        }
        else
            texture = refillTexture(m_maskSlot, true);
        if (!texture)
            return nullptr;
        closeUnless(EndDecode, nullptr); // not a texture the kept draws read (refillTexture)
        if (!uploadMirror(pages))
            return nullptr;
        Timer gpuTimer{m_stats.mirrorMicros};
        std::array<uint32_t, 256> palette{};
        for (uint32_t i = 0; i < 256u; ++i)
            palette[i] = m_memory.clutEntry(st.texa, i, t);
        const GsMemoryRange range{kGsMemoryPalette, sizeof(palette), palette.data()};
        GsMemoryOp op;
        op.kind = GsMemoryOp::Decode;
        op.image = texture;
        GsMemoryConstants &k = op.constants;
        k.block = t.tbp0;
        k.bw = DepthMaskList::kColumns;
        k.psm = st.context.zbuf.psm;
        k.flags = kGsMemoryDepthMask;
        k.height = DepthMaskList::kHeight;
        k.size[0] = DepthMaskList::kWidth;
        k.size[1] = DepthMaskList::kHeight;
        if (!m_device.gsMemoryWrite(&range, 1) || !m_device.gsMemoryOp(op))
        {
            m_error = m_device.error();
            return nullptr;
        }
        ++m_stats.gpuDecodes;
        m_stats.decodeTexels += static_cast<uint64_t>(k.size[0]) * k.size[1];
        ++m_stats.textures;
        return texture;
    }

    const GSRenderer::PagesMemo &GSRenderer::pagesMemo(uint8_t psm, uint32_t tbp0, uint32_t tbw, uint32_t w, uint32_t h)
    {
        const uint64_t tag = static_cast<uint64_t>(psm) | static_cast<uint64_t>(tbp0 & 0x3FFFu) << 8 | static_cast<uint64_t>(tbw & 0x3Fu) << 22 |
                             static_cast<uint64_t>(w & 0x7FFu) << 28 | static_cast<uint64_t>(h & 0x7FFu) << 39;
        PagesMemo &m = m_pagesMemo[((tag * 0x9E3779B97F4A7C15ull) >> 58) & 63u];
        if (m.valid && m.tag == tag)
            return m;
        m.tag = tag;
        m.valid = true;
        m.pages = GSMemory::pagesOf(psm, tbp0, tbw, 0, 0, w, h);
        m.count = 0;
        for (uint32_t page = 0; page < 512u; ++page)
            if (m.pages[page])
            {
                if (m.count == PagesMemo::kMemoPages)
                {
                    m.count = 0xFFu;
                    break;
                }
                m.list[m.count++] = static_cast<uint16_t>(page);
            }
        return m;
    }

    bool GSRenderer::decodeAhead(const std::vector<uint64_t> &key, GsMemoryOp op)
    {
        // The scope is closed and the pending primitive recorded (the decode before this one): no draw still to be
        // recorded reads these textures' old texels.
        constexpr uint64_t kFresh = 8u;      // fields since a draw last read it
        constexpr uint8_t kWasteMax = 3u;    // decoded for nothing that often in a row: left to its draw from then on
        std::bitset<512> dirty;
        for (const auto &target : m_targets)
            dirty |= target->dirty;
        dirty |= m_memory.maskedPages();
        uint32_t count = 0;
        for (auto &[other, slot] : m_textures)
        {
            // The key is the place (tbp0), then everything the decode depends on: the size, the format, the palette.
            if (other.size() != key.size() || other[0] == key[0] || !std::equal(key.begin() + 1, key.end(), other.begin() + 1))
                continue;
            if (!slot.storage || slot.scale != 1u || slot.partCount != 0u || !slot.decoded || m_field - slot.used > kFresh || slot.aheadWaste >= kWasteMax)
                continue;
            const uint64_t version = m_memory.version(slot.pages);
            if (version == slot.version || version == slot.aheadVersion || (slot.pages & dirty).any())
                continue; // up to date, or a store or merge into its pages is still to come
            bool ready = true;
            for (uint32_t page = 0; page < 512u && ready; ++page)
                ready = !slot.pages[page] || m_mirrorVersion[page] == m_memory.pageVersion(page); // nothing to upload first
            if (!ready)
                continue;
            if (slot.aheadVersion != 0u)
                ++slot.aheadWaste;
            op.image = slot.texture.get();
            op.constants.block = static_cast<uint32_t>(other[0]);
            if (!m_device.gsMemoryOp(op))
            {
                m_error = m_device.error();
                return false;
            }
            slot.aheadVersion = version;
            ++m_stats.decodesAhead;
            ++count;
        }
        if (count > m_aheadMost)
        {
            m_aheadMost = count;
            std::fprintf(stderr, "[gs] native decode ahead: field %llu, %u textures decoded with one\n", static_cast<unsigned long long>(m_field), count);
        }
        return true;
    }

    void GSRenderer::textureFlush()
    {
        if (m_mask.holding() && !m_maskBusy)
        {
            if (m_mask.flush())
                return;
            releaseMask(MaskOtherOrder);
        }
        flush();
        m_haveState = false;
        m_feedback = false;
    }

    void GSRenderer::clear(const GSContext &context, uint32_t rgba)
    {
        settleMask(MaskOtherDraw);
        GSPrimitiveBatch b{};
        b.state.context = context;
        b.state.context.zbuf.zmask = true;
        b.state.context.test = 1ull << 16 | 1ull << 17; // ZTE, ZTST always
        b.state.context.frame.fbmsk = context.frame.fbmsk;
        b.state.prim.type = GS_PRIM_SPRITE;
        b.state.colclamp = 1;
        b.vertexCount = 2;
        const float ox = context.xyoffset.ofx / 16.0f, oy = context.xyoffset.ofy / 16.0f;
        b.vertices[0].x = context.scissor.x0 + ox;
        b.vertices[0].y = context.scissor.y0 + oy;
        b.vertices[1].x = context.scissor.x1 + 1.0f + ox;
        b.vertices[1].y = context.scissor.y1 + 1.0f + oy;
        for (GSVertex &v : b.vertices)
        {
            v.r = rgba & 0xFFu;
            v.g = (rgba >> 8) & 0xFFu;
            v.b = (rgba >> 16) & 0xFFu;
            v.a = rgba >> 24;
        }
        submit(b);
    }

    void GSRenderer::loadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
    {
        ClassScope clsScope_(m_cls, NativeDeviceClasses::RenderTexture); // R0d
        if (m_mask.holding() && !m_maskBusy)
        {
            if (m_mask.clut(tex0, texclut))
                return; // the same palette from the same memory again
            releaseMask(MaskOtherPalette);
        }
        if (tex0.cld != 0 && isIndexedPsm(tex0.psm))
        {
            // The CLUT's source in GS memory: 16 x 16 (or 8 x 2) entries at CBP, or one CSM2 row at (COU * 16, COV).
            std::bitset<512> pages;
            if (tex0.csm == 0)
            {
                m_syncReason = "a CLUT load";
                pages = GSMemory::pagesOf(tex0.cpsm, tex0.cbp, 1, 0, 0, 16, 16);
            }
            else
            {
                m_syncReason = "a CLUT load (CSM2)";
                pages = GSMemory::pagesOf(GS_PSM_CT16, tex0.cbp, texclut.cbw, texclut.cou * 16u, texclut.cov, 256, 1);
            }
            if (syncTargets(pages) && m_mirror)
            {
                // n4-2: with masked writes a CLUT upload into a page the GPU drew leaves the page stale; the load
                // right after it read the whole page back (a wait for the GPU) for texels the CPU had just written.
                const std::bitset<512> stale = pages & m_cpuStale;
                GSMemory::ClutSource source = GSMemory::ClutSource::Stale;
                if (m_maskedWrite && m_clutFromCpu && stale.any())
                    source = m_memory.clutSource(tex0, texclut, stale);
                if (source == GSMemory::ClutSource::Stale)
                    fetch(pages, FetchTexture);
                else
                {
                    ++(source == GSMemory::ClutSource::Written ? m_stats.clutCpuLoads : m_stats.clutNoLoads);
                    if (m_clutVerify && source == GSMemory::ClutSource::Written && !clutMatchesGpu(tex0, texclut, stale))
                        ++m_stats.clutCpuMismatches;
                }
            }
        }
        m_memory.loadClut(tex0, texclut);
        m_stats.clutLoads = m_memory.clutLoads();
        m_stats.clutSame = m_memory.clutLoadsSame();
        m_stats.clutReplays = m_memory.clutReplays();
    }

    void GSRenderer::beginTransfer(const GSTransferCommand &command)
    {
        settleMask(MaskTransfer);
        const GSBitBltBuf &b = command.bitbltbuf;
        const GSTrxPos &p = command.trxpos;
        const GSTrxReg &r = command.trxreg;
        m_transferPages.reset();
        if (command.direction == 2u)
        {
            m_syncReason = "a transfer's source";
            syncPages(GSMemory::pagesOf(b.spsm, b.sbp, b.sbw, p.ssax, p.ssay, r.rrw, r.rrh));
        }
        if (command.direction == 0u || command.direction == 2u)
        {
            m_transferPages = GSMemory::pagesOf(b.dpsm, b.dbp, b.dbw, p.dsax, p.dsay, r.rrw, r.rrh);
            writePages(m_transferPages);
        }
        m_memory.beginTransfer(command);
        if (command.direction == 2u)
            m_transferPages.reset(); // copied at once
    }

    void GSRenderer::upload(const uint8_t *data, size_t bytes)
    {
        settleMask(MaskTransfer);
        // Draws between the pieces of a transfer may have drawn there again (and refreshed the pages).
        if (m_transferPages.any())
            writePages(m_transferPages);
        m_memory.upload(data, bytes);
        m_stats.memoryWrites = m_memory.writes();
        m_stats.unchangedWrites = m_memory.unchangedWrites();
        m_stats.fastPixels = m_memory.fastUploadPixels();
        m_stats.spanGroups = m_memory.uploadSpanGroups();
    }

    void GSRenderer::writeVram(uint8_t psm, uint32_t block, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
    {
        settleMask(MaskTransfer);
        writePages(GSMemory::pagesOf(psm, block, bw, x, y, 1, 1));
        m_memory.write(psm, block, bw, x, y, value);
        m_stats.memoryWrites = m_memory.writes();
        m_stats.unchangedWrites = m_memory.unchangedWrites();
    }

    bool GSRenderer::localToHost(const GSTransferCommand &command, std::vector<uint8_t> &out)
    {
        settleMask(MaskRead);
        out.clear();
        const GSBitBltBuf &b = command.bitbltbuf;
        const GSTrxPos &p = command.trxpos;
        const uint32_t rrw = command.trxreg.rrw, rrh = command.trxreg.rrh, sbw = std::max<uint32_t>(b.sbw, 1u);
        if (rrw == 0u || rrh == 0u)
            return m_error.empty();
        m_syncReason = "a local-to-host transfer";
        syncPages(GSMemory::pagesOf(b.spsm, b.sbp, sbw, p.ssax, p.ssay, rrw, rrh));
        if (!m_error.empty())
            return false;
        uint32_t bpp = 32;
        switch (b.spsm)
        {
        case GS_PSM_CT24:
        case GS_PSM_Z24:
            bpp = 24;
            break;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            bpp = 16;
            break;
        case GS_PSM_T8:
        case GS_PSM_T8H:
            bpp = 8;
            break;
        case GS_PSM_T4:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
            bpp = 4;
            break;
        default:
            break;
        }
        const uint32_t total = rrw * rrh;
        out.reserve((static_cast<size_t>(total) * bpp + 7u) / 8u);
        const auto at = [&](uint32_t pixel) { return m_memory.read(b.spsm, b.sbp, sbw, pixel % rrw + p.ssax, pixel / rrw + p.ssay); };
        for (uint32_t pixel = 0; pixel < total; ++pixel)
        {
            const uint32_t v = at(pixel);
            if (bpp == 4u)
            {
                if ((pixel & 1u) == 0u)
                    out.push_back(static_cast<uint8_t>((v & 0x0Fu) | (pixel + 1u < total ? (at(pixel + 1u) & 0x0Fu) << 4u : 0u)));
                continue;
            }
            for (uint32_t i = 0; i < bpp / 8u; ++i)
                out.push_back(static_cast<uint8_t>(v >> (8u * i)));
        }
        return true;
    }

    bool GSRenderer::readVram(uint8_t psm, uint32_t block, uint32_t bw, uint32_t x, uint32_t y, uint32_t &value)
    {
        settleMask(MaskRead);
        m_syncReason = "a VRAM read";
        syncPages(GSMemory::pagesOf(psm, block, bw, x, y, 1, 1));
        value = m_memory.read(psm, block, bw, x, y);
        return m_error.empty();
    }

    std::vector<GSRenderer::TargetInfo> GSRenderer::targetInfo() const
    {
        std::vector<TargetInfo> out;
        for (const auto &t : m_targets)
            out.push_back(TargetInfo{t->block, t->bw, t->width, t->height, t->psm, t->depth});
        return out;
    }

    bool GSRenderer::syncAll()
    {
        settleMask(MaskRead);
        m_syncReason = "a read of all of GS memory";
        syncPages(std::bitset<512>{}.set());
        return m_error.empty();
    }

    bool GSRenderer::rescue()
    {
        settleMask(MaskReset);
        if (!m_device.error().empty())
            return false;
        const std::string why = std::move(m_error);
        m_error.clear();
        m_syncReason = "the CPU GS taking over";
        syncPages(std::bitset<512>{}.set());
        const bool ok = m_error.empty();
        m_error = why;
        return ok;
    }

    void GSRenderer::reset(bool fetchFirst)
    {
        settleMask(MaskReset);
        close(EndFrame);
        // GSMemory has all of GS memory again first (its new contents usually follow: GSMemory::load makes every page
        // newer than the GPU's copy). Not when the caller loads all of GSMemory next: that read-back is wasted.
        if (fetchFirst && m_mirror && m_error.empty())
        {
            m_syncReason = "a reset";
            fetch(m_cpuStale, FetchRead);
        }
        m_cpuStale.reset();
        m_memory.releaseWrites(std::bitset<512>().set());
        m_gpuPages.reset();
        m_color = m_depth = nullptr;
        m_yOffset = 0;
        m_source = {};
        m_moreCount = 0;
        m_targets.clear();
        m_heights.clear();
        m_textures.clear();
        m_share.clear();
        m_entryLater.clear();
        m_maskSlot = {};
        m_packGpu.clear(); // the replacements go with their slots
        m_packNoRoom.clear();
        m_packBytesNow = 0;
        m_textureBytes = 0;
        m_upBytes = 0;
        m_upWaiting.clear(); // results for slots that are gone
        m_upMotion.clear();
        m_upNotes.fill({});
        if (m_upscaler)
            m_upscaler->cancelAll();
        m_textureUp = m_textureKeptUp = nullptr;
        m_haveState = false;
        m_texture = nullptr;
        m_feedback = false;
        m_feedbackColor = false;
        m_transferPages.reset();
    }

    bool GSRenderer::end()
    {
        settleMask(MaskPictureEnd);
        ClassScope clsScope_(m_cls, NativeDeviceClasses::RenderScope); // R0d
        close(EndFrame);
        m_haveState = false;
        return m_error.empty();
    }

    bool GSRenderer::readFrame(uint32_t block, uint32_t bw, uint8_t psm, uint32_t rows, std::vector<uint32_t> &pixels, uint32_t &width,
                               uint32_t &height)
    {
        settleMask(MaskPictureEnd);
        bw = std::max<uint32_t>(bw, 1u);
        uint32_t offset = 0;
        Target *t = findView(block, bw, targetFormat(psm), false, offset);
        // Other targets on the frame buffer's pages (below this one, another format): their contents into GSMemory.
        std::bitset<512> pages = GSMemory::pagesOf(psm, block, bw, 0, 0, bw * 64u, std::max(rows, 1u));
        if (t)
            pages &= ~t->pages;
        m_syncReason = "a frame shown";
        {
            Timer timer{m_stats.frameSyncMicros};
            syncPages(pages);
        }
        const bool reloaded = t && t->stale.any();
        if (!t || !refresh(*t))
            return false;
        close(EndFrame);
        if (m_debugLines != 0)
        {
            --m_debugLines;
            std::fprintf(stderr, "[gs] native frame shown: frame %x bw %u psm %x, target %llu version %llu%s, field %llu (read back)\n", block >> 5,
                         bw, psm, static_cast<unsigned long long>(t->id), static_cast<unsigned long long>(t->version),
                         reloaded ? ", pages reloaded from GS memory" : "", static_cast<unsigned long long>(m_field));
        }
        // From the frame buffer's first row (a view inside the target: `offset` rows down).
        const int32_t S = static_cast<int32_t>(m_scale);
        const uint64_t waited = m_device.counters().waitMicros;
        bool ok;
        {
            Timer timer{m_stats.frameReadMicros};
            ok = m_device.readback(*t->texture,
                                   Rect{0, static_cast<int32_t>(offset) * S, static_cast<int32_t>(t->width) * S, static_cast<int32_t>(t->height) * S},
                                   m_frameBytes);
        }
        m_stats.frameWaitMicros += m_device.counters().waitMicros - waited;
        if (!ok)
        {
            m_error = m_device.error();
            return false;
        }
        t->used = m_field;
        t->shown = m_field + 1u;
        width = t->width;
        height = t->height - offset;
        pixels.resize(m_frameBytes.size() / 4);
        std::memcpy(pixels.data(), m_frameBytes.data(), pixels.size() * 4);
        return true;
    }

    bool GSRenderer::frameTarget(uint32_t block, uint32_t bw, uint8_t psm, uint32_t rows, Texture *&texture, uint32_t &originRows,
                                 uint32_t &width, uint32_t &height)
    {
        settleMask(MaskPictureEnd);
        bw = std::max<uint32_t>(bw, 1u);
        uint32_t offset = 0;
        m_frameMiss = "no view";
        Target *t = findView(block, bw, targetFormat(psm), false, offset);
        if (!t)
            return false;
        std::bitset<512> pages = GSMemory::pagesOf(psm, block, bw, 0, 0, bw * 64u, std::max(rows, 1u)) & ~t->pages;
        m_syncReason = "a frame shown";
        {
            Timer timer{m_stats.frameSyncMicros};
            syncPages(pages, FetchRead, false); // the CPU does not read the frame: no copy to it
        }
        const bool reloaded = t->stale.any();
        m_frameMiss = "error";
        if (!m_error.empty())
            return false;
        m_frameMiss = "refresh";
        if (!refresh(*t))
            return false;
        m_frameMiss = "";
        // In the middle of a character whose draws are kept for its shadow, and another picture is shown: the kept draws can wait, they do not touch it.
        if (!(m_shadowState != ShadowState::None && m_scopeDefer && m_open && m_trimOwed < 6u && t->texture.get() != m_scopeColor && t->texture.get() != m_scopeDepth))
            close(EndFrame);
        else
            shadowLiveEnd(); // the present is not a draw
        if (m_debugLines != 0)
        {
            --m_debugLines;
            std::fprintf(stderr, "[gs] native frame shown: frame %x bw %u psm %x, target %llu version %llu%s, field %llu\n", block >> 5, bw, psm,
                         static_cast<unsigned long long>(t->id), static_cast<unsigned long long>(t->version),
                         reloaded ? ", pages reloaded from GS memory" : "", static_cast<unsigned long long>(m_field));
        }
        t->used = m_field;
        t->shown = m_field + 1u;
        texture = t->texture.get();
        originRows = offset * m_scale;
        width = t->width;
        height = t->height - offset;
        return true;
    }

    void GSRenderer::changeScopeDefer(bool on)
    {
        if (on == m_scopeDefer || m_open || !m_pending.empty() || !m_vertices.empty())
            return; // not between two fields: the next call does it
        m_pendingVertices.clear(); // the kept draws' list is empty; an open device span ends here
        m_batchStart = 0;
        m_emitSource = nullptr;
        m_haveState = false; // the next draw starts its batch in the list of the new way
        m_scopeDefer = on;
    }

    void GSRenderer::trim()
    {
        settleMask(MaskPictureEnd);
        if (m_shadowState != ShadowState::None && m_trimOwed < 6u && m_open)
        {
            // A present between the draws of one character: this waits for the character's last draw (shadowNext), so its shadow is whole. Six times at
            // most (above 60 the pictures in between are presents too).
            ++m_trimOwed;
            ++m_shadowLate;
            return;
        }
        m_trimOwed = 0u;
        ClassScope clsScope_(m_cls, NativeDeviceClasses::RenderScope); // R0d
        ++m_field;
        close(EndOther);
        m_haveState = false; // its texture may go
        shadowGuard();
        shadowLog();
        m_texture = nullptr;
        m_textureKeptUp = nullptr;
        m_upRetired.clear(); // the scope is closed: no kept draw reads them
        m_packRetired.clear();
        m_upFieldBytes = m_upFieldPages = 0;
        entryEndField();
        m_packMaxFieldBytes = std::max(m_packMaxFieldBytes, m_packFieldBytes);
        m_packFieldBytes = 0;
        if (m_pack)
        {
            // Per-field maxima (CPU on the GS thread: hash, packTake; bytes uploaded).
            m_packMaxHashUs = std::max(m_packMaxHashUs, m_packFieldHashUs);
            m_packMaxTakeUs = std::max(m_packMaxTakeUs, m_packFieldTakeUs);
            m_packTakeMicros += m_packFieldTakeUs;
            m_packFieldHashUs = m_packFieldTakeUs = 0;
        }
        if (m_vramLog && m_field % 30u == 0u)
        {
            const uint64_t mb = m_device.localMemoryUsedMB();
            m_vramPeakMB = std::max(m_vramPeakMB, mb);
            if (m_field % 300u == 0u)
                std::fprintf(stderr, "[gs] native vram: field %llu, device-local use %llu MB now, peak %llu MB (sampled every 30 fields)\n",
                             static_cast<unsigned long long>(m_field), static_cast<unsigned long long>(mb), static_cast<unsigned long long>(m_vramPeakMB));
        }
        m_packCappedNow = false;
        if (m_field % 300u == 0u && (m_maskUsed != m_maskUsedSaid || m_maskFell != m_maskFellSaid))
        {
            std::fprintf(stderr, "[gs] native depth mask: field %llu, in the last 300 fields %llu drawn as one sprite, %llu drawn as they came\n", static_cast<unsigned long long>(m_field),
                         static_cast<unsigned long long>(m_maskUsed - m_maskUsedSaid), static_cast<unsigned long long>(m_maskFell - m_maskFellSaid));
            m_maskUsedSaid = m_maskUsed;
            m_maskFellSaid = m_maskFell;
        }
        if (m_lineLog && m_field % 300u == 0u)
            std::fprintf(stderr, "[gs] native lines: field %llu, %llu lines and %llu points so far\n", static_cast<unsigned long long>(m_field),
                         static_cast<unsigned long long>(m_linesDrawn), static_cast<unsigned long long>(m_pointsDrawn));
        if (m_pack && m_field % 300u == 0u) // the game is often killed, not closed: a cumulative line every 300 fields
            packLine(false);
        // Places not filled for kUpMotionFields fields are forgotten (an animated one is marked again if it changes again).
        if (m_field % kUpAnimatedFields == 0u)
        {
            m_upNotes.fill({});
            for (auto it = m_upMotion.begin(); it != m_upMotion.end();)
                it = it->second.seen + kUpMotionFields < m_field ? m_upMotion.erase(it) : std::next(it);
        }
        // Textures changed in place keep their key (texture()); unused ones go after kTextureFields fields, and one made
        // from a target that went at once (its key can never be found again).
        for (auto it = m_textures.begin(); it != m_textures.end();)
        {
            const CachedTexture &c = it->second;
            const bool sourceGone = !m_texelSources && c.partCount != 0 && // b7 keys by the targets' places instead
                                    std::none_of(m_targets.begin(), m_targets.end(), [&](const auto &t) { return t->id == c.parts[0].id; });
            if (c.used + kTextureFields < m_field || sourceGone)
            {
                m_textureBytes -= c.bytes;
                if (c.upCopy)
                    upDrop(it->second);
                else
                    m_upBytes -= c.upBytes; // its replacement (if any) stays in m_packGpu
                if (c.packState == 1u && m_packWorker)
                    m_packWorker->cancel(c.packTag);
                if (c.upState == 1u)
                    m_upscaler->cancel(c.tag);
                it = m_textures.erase(it);
            }
            else
                ++it;
        }
        if (m_textureBytes > kTextureBudget)
        {
            std::vector<std::pair<uint64_t, std::map<std::vector<uint64_t>, CachedTexture>::iterator>> byUse;
            byUse.reserve(m_textures.size());
            for (auto it = m_textures.begin(); it != m_textures.end(); ++it)
                byUse.emplace_back(it->second.used, it);
            std::sort(byUse.begin(), byUse.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
            for (const auto &[used, it] : byUse)
            {
                if (m_textureBytes <= kTextureBudget / 4u * 3u)
                    break;
                m_textureBytes -= it->second.bytes;
                if (it->second.upCopy)
                    upDrop(it->second);
                else
                    m_upBytes -= it->second.upBytes;
                if (it->second.upState == 1u)
                    m_upscaler->cancel(it->second.tag);
                if (it->second.packState == 1u && m_packWorker)
                    m_packWorker->cancel(it->second.packTag);
                m_textures.erase(it);
            }
        }
        for (size_t i = 0; i < m_targets.size();)
        {
            Target *t = m_targets[i].get();
            if (t->used + kTargetFields < m_field && !isMain(t->block, t->bw, t->psm, t->depth))
            {
                m_syncReason = "unused";
                if (!sync(*t, t->pages))
                    return;
                drop(t, "unused");
                continue;
            }
            ++i;
        }
    }

    void GSRenderer::flush()
    {
        ClassScope clsScope_(m_cls, NativeDeviceClasses::RenderFlush); // R0d
        const bool direct = batchDirect();
        const size_t count = direct ? m_pendingVertices.size() - m_batchStart : m_vertices.size();
        if (count == 0)
            return;
        if (m_fill.on && m_fill.next >= static_cast<float>(m_color->width))
        {
            // Dropped first: ending the scope comes back here.
            m_fill.on = false;
            if (direct)
                m_pendingVertices.shrink(m_batchStart);
            else
                m_vertices.clear();
            m_uiTris.clear();
            m_addTriangles.clear();
            m_perspective = false;
            m_box[0] = m_box[1] = INT32_MAX;
            m_box[2] = m_box[3] = INT32_MIN;
            fillClear();
            return;
        }
        m_fill.on = false;
        Draw d;
        d.vertices = direct ? m_pendingVertices.data() + m_batchStart : m_vertices.data();
        d.vertexCount = static_cast<uint32_t>(count);
        m_batchKept = false;
        m_ownIssue = m_own;
        if (m_own)
        {
            // The same rectangle twice in a row (one sprite or its two triangles): once, and the shader goes over the pixel twice.
            const size_t half = m_ownPrims.size() / 2u;
            const auto same = [&](size_t i)
            {
                for (int k = 0; k < 3; ++k)
                {
                    const GSVertex &a = m_ownPrims[i][k], &b = m_ownPrims[half + i][k];
                    if (a.x != b.x || a.y != b.y || a.z != b.z || a.r != b.r || a.g != b.g || a.b != b.b || a.a != b.a || a.fog != b.fog) // the texel is the pixel: S, T, Q do not matter
                        return false;
                }
                return true;
            };
            // A triangle's corner between its legs on the axes; -1: none.
            const auto corner = [&](const std::array<GSVertex, 3> &t)
            {
                for (int i = 0; i < 3; ++i)
                {
                    const GSVertex &a = t[i], &b = t[(i + 1) % 3], &e = t[(i + 2) % 3];
                    if ((a.x == b.x && a.y == e.y) || (a.y == b.y && a.x == e.x))
                        return i;
                }
                return -1;
            };
            bool twice = false;
            if (m_state.prim.type == GS_PRIM_SPRITE)
                twice = m_ownPrims.size() == 2u && same(0);
            else if (m_ownPrims.size() == 4u && same(0) && same(1))
            {
                const std::array<GSVertex, 3> &s = m_ownPrims[0], &t = m_ownPrims[1];
                const int i = corner(s), j = corner(t);
                // Two halves of one rectangle: the corners lie opposite each other, and each is where the other triangle's legs end.
                if (i >= 0 && j >= 0 && s[i].x != t[j].x && s[i].y != t[j].y)
                {
                    const auto box = [](const std::array<GSVertex, 3> &v)
                    { return std::array<float, 4>{std::min({v[0].x, v[1].x, v[2].x}), std::min({v[0].y, v[1].y, v[2].y}), std::max({v[0].x, v[1].x, v[2].x}), std::max({v[0].y, v[1].y, v[2].y})}; };
                    twice = box(s) == box(t);
                }
            }
            if (twice && count % 2u == 0u)
            {
                d.vertexCount = static_cast<uint32_t>(count / 2u);
                d.constants.exactFlags = 1u << 8;
                // One colour, Z and fog: the rectangle itself. As two triangles in pieces (sprite cover) a few pixels on the diagonal come twice above 1x and got too bright.
                const GSVertex &v = m_ownPrims[0][0];
                bool plain = true;
                for (size_t i = 0; i < half; ++i)
                    for (const GSVertex &w : m_ownPrims[i])
                        plain = plain && w.r == v.r && w.g == v.g && w.b == v.b && w.a == v.a && w.z == v.z && w.fog == v.fog;
                if (plain)
                {
                    const GSContext &c = m_state.context;
                    float x0 = v.x, y0 = v.y, x1 = v.x, y1 = v.y;
                    for (const GSVertex &w : m_ownPrims[0])
                    {
                        x0 = std::min(x0, w.x);
                        y0 = std::min(y0, w.y);
                        x1 = std::max(x1, w.x);
                        y1 = std::max(y1, w.y);
                    }
                    const float ox = c.xyoffset.ofx / 16.0f, oy = c.xyoffset.ofy / 16.0f - static_cast<float>(m_yOffset);
                    // Sprite cover: whole GS pixels, those whose sample (the integer position) lies in it.
                    const auto edge = [&](float e) { return m_spriteCover ? std::ceil(e) - 0.5f : e; };
                    const float x[2] = {edge(x0 - ox), edge(x1 - ox)}, y[2] = {edge(y0 - oy), edge(y1 - oy)};
                    for (int i = 0; i < 6; ++i)
                    {
                        static const uint8_t corners[6] = {0, 1, 2, 2, 1, 3};
                        GpuVertex &o = m_ownRect[static_cast<size_t>(i)];
                        o = GpuVertex{};
                        o.x = x[corners[i] & 1u];
                        o.y = y[corners[i] >> 1u];
                        o.z = static_cast<float>(v.z);
                        o.r = v.r;
                        o.g = v.g;
                        o.b = v.b;
                        o.a = v.a;
                        o.q = 1.0f;
                        o.fog = v.fog;
                    }
                    d.vertices = m_ownRect.data();
                    if (!m_uiCells.empty()) // drawn in one piece: its bounds, not those of the pieces
                        m_uiTris.assign(1, {std::min(x[0], x[1]), std::min(y[0], y[1]), std::max(x[0], x[1]), std::max(y[0], y[1]), static_cast<float>(v.z), 1.0f});
                    d.vertexCount = 6u;
                }
            }
            m_ownPrims.clear();
        }
        if (m_entry && count)
        {
            m_entryDrawn = true;
            if (!m_state.prim.tme && m_box[2] - m_box[0] >= 480 && m_box[3] - m_box[1] >= 400)
            {
                const GpuVertex &v = direct ? m_pendingVertices.data()[m_batchStart] : m_vertices[0];
                if (v.r + v.g + v.b < 6.0f && (!m_state.prim.abe || v.a >= 96.0f))
                    m_entryBlack = 4u;
            }
        }
        issue(m_state, m_texture, m_textureKeptScale, m_textureKeptFromTarget, m_perspective, d, m_textureKeptUp, m_textureKeptUpWrap, m_textureKeptPlace);
        m_ownIssue = false;
        m_uiTris.clear();
        m_addTriangles.clear();
        m_perspective = false;
        if (direct)
        {
            // A batch issue() dropped (no scope, no texture) leaves the scope's vertices; a kept one stays where it is.
            if (!m_batchKept)
                m_pendingVertices.shrink(m_batchStart);
            else if (m_pendingVertices.size() == m_batchStart + count)
                m_stats.directVertices += count;
            m_batchStart = m_pendingVertices.size();
        }
        else
        {
            m_vertices.clear();
            if (m_vertexDirect && m_scopeDefer)
                m_batchStart = m_pendingVertices.size();
        }
        m_box[0] = m_box[1] = INT32_MAX;
        m_box[2] = m_box[3] = INT32_MIN;
        m_casterSeen = m_casterTested = m_casterNear = 0u;
        m_casterFlat = true;
    }

    bool GSRenderer::shadowBlotState(const GSDrawState &st) const
    {
        // The dark square under a character: a triangle strip with a 64 x 64 texture of 256 colours, blended by its alpha, tested against Z and not
        // written to it, on the scene's buffer.
        const GSContext &c = st.context;
        return st.prim.type == GS_PRIM_TRISTRIP && st.prim.tme && !st.prim.fst && st.prim.abe && c.zbuf.zmask && c.frame.fbmsk == 0u && (c.alpha & 0xFFu) == 0x44u && c.tex0.psm == GS_PSM_T8 &&
               c.tex0.tw == 6u && c.tex0.th == 6u && ((c.test >> 16) & 7u) == 5u;
    }

    void GSRenderer::shadowNext(const GSDrawState &st)
    {
        if (m_shadowState == ShadowState::Blot)
            shadowBlotDone();
        if (m_shadowReleaseDue)
            shadowRelease(); // draws were kept for the shadows only
        if (m_trimOwed && m_shadowState == ShadowState::Casters && shadowBlotState(st))
            m_shadowState = ShadowState::None; // the next one's blot: this character is whole
        if (m_trimOwed && m_shadowState != ShadowState::Casters)
            trim(); // the present that came in the middle of a character; nothing is bound for the new state yet
    }

    void GSRenderer::shadowArm(const GSDrawState &st)
    {
        // After bind(): what it closes for a new target no longer ends the hold that starts here.
        if (!(m_shadowWant > 0.0f && m_exact && m_shadowMask && !g_drawTrace.on && shadowBlotState(st)))
            return;
        if (m_shadowHold && !m_shadows.empty() && m_device.chunkIdle())
        {
            // The next character, and the card has nothing to do: the one before goes to it now (a busy card gets several at once, in one mask pass). Holding all of them back left the card without work for as long as they took to record
            // (2.5 to 3.5 ms at 144 in towns).
            m_shadowState = ShadowState::None;
            shadowRelease();
        }
        if (!m_scopeDefer)
        {
            m_shadowLive = m_open; // a blot that comes to nothing (off the screen) then costs no new scope
            m_scopeDefer = m_shadowHold = true;
            m_holdFrom = std::chrono::steady_clock::now();
            m_device.chunkPoint();
        }
        ++m_shadowWhy[0];
        m_shadowState = ShadowState::Blot;
        m_shadowReleaseDue = false;
        m_blotBatches = 0u;
        m_blotPending = m_pending.size();
        if (m_shadows.size() >= shadow::kCells)
            m_shadowState = ShadowState::None;
    }

    void GSRenderer::shadowBlotDone()
    {
        m_shadowState = ShadowState::None;
        m_shadowReleaseDue = m_shadowHold;
        if (m_blotBatches != 2u || m_blotColor == 0u || !m_open || m_pending.size() <= m_blotPending)
        {
            ++m_shadowWhy[m_blotBatches != 2u ? 2 : m_blotColor == 0u ? 3 : 4];
            return;
        }
        Shadow s;
        s.blot0 = m_blotPending;
        s.blot1 = m_pending.size();
        static const double wide = [] { const char *v = std::getenv("PS2X_WIDESCREEN"); return 1.0 / ps2_widescreen::widening(v ? v : ""); }();
        const shadow::Light light = shadow::lightOf(shadowMapNumber().load(std::memory_order_relaxed));
        const double cx = 256.0, cy = 224.0 + m_yOffset;
        if (!m_shadowLaw.learn(m_blot))
        {
            ++m_shadowWhy[6];
            return;
        }
        if (!shadow::makeFrame(m_blot, m_shadowLaw, light, wide, cx, cy, static_cast<int32_t>(m_width), static_cast<int32_t>(m_height), s.frame))
        {
            ++m_shadowWhy[5];
            return;
        }
        ++m_shadowWhy[1];
        bool shaped = false; // a character that had its shape a moment ago keeps it a little further out
        for (const Seen &p : m_shadowSeen)
            shaped = shaped || (p.vertices && p.field + 24u >= m_field && std::abs(p.depth - s.frame.depth) < 0.06 * s.frame.depth);
        if (s.frame.depth > (shaped ? shadow::kFar : shadow::kFar * 0.93))
        {
            ++m_shadowFar;
            return;
        }
        s.dark = static_cast<float>(m_blotColor) / 128.0f * m_shadowWant;
        const uint32_t clear = 255u - std::min(m_blotFog, 255u);
        const Draw &blot = m_pending[s.blot0].draw;
        for (int i = 0; i < 3; ++i)
            s.fog |= static_cast<uint32_t>(blot.constants.fogColor[i]) * clear / 255u << (8 * i);
        s.draw = blot;
        m_shadows.push_back(std::move(s));
        m_shadowState = ShadowState::Casters;
        m_casterPassed = 0u;
        m_shadowReleaseDue = false;
    }

    void GSRenderer::shadowKept()
    {
        if (m_shadowHold)
            m_device.chunkPoint(); // the card ran dry during the hold: what was recorded before it goes now
        if (m_shadowState != ShadowState::Casters)
            return;
        // The character: skinned runs of level B, or draws of one flat colour, near the square, blended as solid things are. Another draw near it (a part drawn
        // in another way) is passed over, three at most; the first draw elsewhere ends it.
        const Draw &d = m_pending.back().draw;
        const bool beside = m_casterTested != 0u && m_casterNear * 2u >= m_casterTested;
        const bool solid = (d.constants.exactFlags & ExactFlag::Zmsk) == 0u && d.constants.fbmsk == 0u && ((d.constants.exactFlags & ExactFlag::Abe) == 0u || (d.constants.alpha & 0xFFu) == 0x44u);
        if (beside && solid && (m_casterKind >= 0 ? m_casterKind == 1 : m_casterFlat))
        {
            m_shadows.back().casters.push_back({m_pending.size() - 1u, m_casterStrip.top, m_casterStrip.info, m_casterStrip.vertices});
            return;
        }
        if (beside && m_casterPassed++ < 3u)
            return;
        m_shadowState = ShadowState::None;
        m_shadowReleaseDue = m_shadowHold;
    }

    void GSRenderer::shadowLiveEnd()
    {
        if (!m_shadowLive)
            return;
        m_shadowLive = false;
        if (!m_device.endFrame())
            m_error = m_device.error();
    }

    void GSRenderer::shadowRelease()
    {
        // As close() does for kept draws, but the scope goes on: what follows is recorded into it at once.
        if (!m_pending.empty() && m_open)
        {
            if (m_shadowState != ShadowState::None || !m_shadows.empty())
                shadowPass(); // ends the device's scope when there is a mask to draw
            if (!m_shadowLive)
            {
                m_shadowLive = m_device.beginFrame(*m_scopeColor, *m_scopeDepth);
                if (!m_shadowLive)
                    m_error = m_device.error();
            }
            if (m_shadowLive)
                for (PendingDraw &p : m_pending)
                {
                    if (p.draw.vertexCount && !p.draw.pipeline.vu1 && p.draw.pipeline.shadow == 0u)
                        p.draw.vertices = m_pendingVertices.data() + p.vertices;
                    if (p.draw.boxCount)
                        p.draw.boxes = m_pendingBoxes.data() + p.boxes;
                    m_device.draw(p.draw);
                }
        }
        m_pending.clear();
        m_pendingBoxes.clear();
        m_pendingVertices.clear();
        m_batchStart = 0;
        m_pendingTextures.clear();
        m_emitSource = nullptr;
        m_shadows.clear();
        m_shadowState = ShadowState::None;
        m_shadowReleaseDue = m_shadowHold = m_scopeDefer = false;
        if (!m_shadowLive && m_open)
        {
            m_open = false; // the device's scope ended in between and nothing was kept for another one
            m_scopeColor = m_scopeDepth = nullptr;
        }
        m_shadowLive = false;
        m_device.chunkPoint();
        const double held = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - m_holdFrom).count();
        m_holdMs += held;
        m_holdMost = std::max(m_holdMost, held);
        ++m_holds;
    }

    void GSRenderer::shadowPass()
    {
        if (m_shadowState == ShadowState::Blot)
            shadowBlotDone(); // nothing of its character came: the blot stays
        // How much of each character came, against the last time one stood there: when the scope ends in the middle of a character (a present between its
        // draws) and a good part is missing, the blot stays for this picture. Never the shadow of half a body.
        for (size_t i = 0; i < m_shadows.size(); ++i)
        {
            Shadow &s = m_shadows[i];
            uint64_t vertices = 0;
            for (const Shadow::Caster &c : s.casters)
            {
                const Draw &d = m_pending[c.draw].draw;
                const uint32_t info = c.vertices ? c.info : d.constants.vuInfo;
                vertices += static_cast<uint64_t>(c.vertices ? c.vertices : d.vertexCount) * (d.pipeline.vu1 ? ((info & 0x400u) ? info >> 16 : 1u) * 3u : 1u);
            }
            const int32_t x = (s.frame.box[0] + s.frame.box[2]) / 2, y = (s.frame.box[1] + s.frame.box[3]) / 2;
            const bool cut = m_shadowState == ShadowState::Casters && i + 1u == m_shadows.size();
            if (cut)
                ++m_shadowCut;
            if (s.casters.empty())
                continue;
            Seen *before = nullptr;
            for (Seen &p : m_shadowSeen)
                if (p.vertices && p.field != m_field && p.field + 24u >= m_field && std::abs(p.x - x) < 24 && std::abs(p.y - y) < 24 && std::abs(p.depth - s.frame.depth) < 0.06 * s.frame.depth &&
                    (!before || p.field > before->field))
                    before = &p;
            if (cut && before && vertices * 10u < before->vertices * 8u && before->refused < 30u)
            {
                s.casters.clear();
                ++m_shadowHalf;
                before->field = m_field; // still standing there; after 30 pictures in a row with so little it is taken as it is
                ++before->refused;
                before->x = x;
                before->y = y;
                continue;
            }
            m_shadowSeen[m_shadowSeenAt++ % m_shadowSeen.size()] = {m_field, x, y, s.frame.depth, vertices, 0u};
        }
        using namespace shadow;
        size_t count = 0;
        for (const Shadow &s : m_shadows)
        {
            count += s.casters.empty() ? 0u : 1u;
            m_shadowNoCaster += s.casters.empty() ? 1u : 0u;
        }
        if (!count)
            return;
        constexpr uint32_t width = kCols * kCell;
        shadowLiveEnd();
        if (!m_device.beginFrame(*m_shadowMask, *m_shadowDepth))
        {
            m_error = m_device.error();
            m_shadowWant = 0.0f;
            return;
        }
        const auto put = [](DrawConstants &k, const Frame &f, uint32_t cell, double ox, double oy)
        {
            // Rows for places given with (ox, oy) still to be taken off.
            const auto last = [&](const double *r) { return static_cast<float>(r[2] - r[0] * ox - r[1] * oy); };
            const auto bits = [](float v) { uint32_t u; std::memcpy(&u, &v, 4); return u; };
            k.fogColor[0] = static_cast<float>(f.u[0]);
            k.fogColor[1] = static_cast<float>(f.u[1]);
            k.fogColor[2] = last(f.u);
            k.depthScale = static_cast<float>(f.u[3]);
            k.flags = bits(static_cast<float>(f.v[0]));
            k.texSize = bits(static_cast<float>(f.v[1]));
            k.clampU = bits(last(f.v));
            k.clampV = bits(static_cast<float>(f.v[3]));
            k.alphaRef = bits(static_cast<float>(f.h[0]));
            k.blendFix = static_cast<float>(f.h[1]);
            k.zMax = last(f.h);
            k.alpha = bits(static_cast<float>(f.h[3]));
            k.test = bits(static_cast<float>(f.b));
            k.fbmsk = cell % kCols | (cell / kCols) << 8;
        };
        static constexpr float kFull[6][2] = {{-1.0f, -1.0f}, {1.0f, -1.0f}, {-1.0f, 1.0f}, {-1.0f, 1.0f}, {1.0f, -1.0f}, {1.0f, 1.0f}};
        static const std::array<GpuVertex, 6> full = [] {
            std::array<GpuVertex, 6> v{};
            for (size_t i = 0; i < 6; ++i)
            {
                v[i].x = kFull[i][0];
                v[i].y = kFull[i][1];
                v[i].z = 1.0f;
            }
            return v;
        }();
        uint32_t rows = 0u; // of the atlas, drawn into by this pass
        for (Shadow &s : m_shadows)
        {
            if (s.casters.empty())
                continue;
            const uint32_t cell = static_cast<uint32_t>(m_shadowCell++ % kCells);
            rows |= 1u << cell / kCols;
            const int32_t x = static_cast<int32_t>(cell % kCols * kCell), y = static_cast<int32_t>(cell / kCols * kCell);
            {
                // The cell as it was left by an earlier shadow: empty again (u = x, v = y, one unit in front of the eye).
                Frame plain{};
                plain.u[0] = plain.v[1] = 1.0;
                Draw d;
                d.pipeline.exact = true;
                d.pipeline.shadow = 1u;
                d.scissor = {x, y, x + static_cast<int32_t>(kCell), y + static_cast<int32_t>(kCell)};
                d.vertices = full.data();
                d.vertexCount = 6u;
                put(d.constants, plain, cell, 0.0, 0.0);
                d.constants.exactFlags = 1u;
                m_device.draw(d);
            }
            for (const Shadow::Caster &caster : s.casters)
            {
                const PendingDraw &p = m_pending[caster.draw];
                Draw d = p.draw;
                if (d.vertexCount && !d.pipeline.vu1)
                    d.vertices = m_pendingVertices.data() + p.vertices;
                if (caster.vertices) // seen from the light nothing is behind the eye: the strip as it is, not cut
                {
                    d.vertexCount = caster.vertices;
                    d.constants.vuTop = caster.top;
                    d.constants.vuInfo = caster.info;
                }
                d.pipeline = {};
                d.pipeline.exact = true;
                d.pipeline.shadow = 1u;
                d.pipeline.vu1 = p.draw.pipeline.vu1;
                d.texture = nullptr;
                d.scissor = {x, y, x + static_cast<int32_t>(kCell), y + static_cast<int32_t>(kCell)};
                d.constants.ndcScale[0] = d.constants.ndcScale[1] = 1.0f; // vs_vu1's place comes out as the GS pixel
                d.constants.ndcOffset[0] = d.constants.ndcOffset[1] = 0.0f;
                put(d.constants, s.frame, cell, 0.0, 0.0);
                d.constants.exactFlags = 0u;
                m_device.draw(d);
            }
            // The ground: the area it can reach, in the blot's place and inside its scissor.
            const float x0 = static_cast<float>(s.frame.box[0]), y0 = static_cast<float>(s.frame.box[1]), x1 = static_cast<float>(s.frame.box[2]), y1 = static_cast<float>(s.frame.box[3]);
            const float at[6][2] = {{x0, y0}, {x1, y0}, {x0, y1}, {x0, y1}, {x1, y0}, {x1, y1}};
            for (size_t k = 0; k < 6; ++k)
            {
                GpuVertex v{};
                v.x = v.s = at[k][0];
                v.y = v.t = at[k][1];
                v.q = 1.0f;
                s.rect[k] = v;
            }
            Draw &d = s.draw;
            d.pipeline = {};
            d.pipeline.exact = true;
            d.pipeline.shadow = 2u;
            d.vu = nullptr;
            d.texture = m_shadowTexture.get();
            d.vertices = s.rect.data();
            d.vertexCount = 6u;
            put(d.constants, s.frame, cell, 0.0, 0.0);
            d.constants.exactFlags = static_cast<uint32_t>(std::clamp(s.dark, 0.0f, 1.0f) * 32768.0f);
            d.constants.texScale = s.fog;
            m_pending[s.blot0].draw = d;
            for (size_t k = s.blot0 + 1u; k < s.blot1; ++k)
                m_pending[k].draw.vertexCount = 0u;
            ++m_shadowDrawn;
        }
        TargetTexels how;
        how.mean = m_device.texelsMeanSupported();
        bool made = m_device.endFrame();
        if (count == 1u) // above 60: one character at a time, its cell alone
        {
            const uint32_t cell = static_cast<uint32_t>((m_shadowCell + kCells - 1u) % kCells);
            const int32_t half = static_cast<int32_t>(kCell / 2u), x = static_cast<int32_t>(cell % kCols), y = static_cast<int32_t>(cell / kCols);
            made = made && m_device.copyTargetToTexture(*m_shadowTexture, {x * half, y * half, (x + 1) * half, (y + 1) * half}, *m_shadowMask, x * half * 2, y * half * 2, 2u, how);
        }
        else
            for (uint32_t row = 0; row < kRows; ++row)
                if (rows & 1u << row)
                {
                    const int32_t half = static_cast<int32_t>(kCell / 2u), y = static_cast<int32_t>(row);
                    made = made && m_device.copyTargetToTexture(*m_shadowTexture, {0, y * half, static_cast<int32_t>(width / 2u), (y + 1) * half}, *m_shadowMask, 0, y * half * 2, 2u, how);
                }
        if (!made)
            m_error = m_device.error();
        ++m_shadowPasses;
    }

    void GSRenderer::shadowGuard()
    {
        // Shadows go by themselves when the card has no room: 90 % and more of the time busy with pictures in two
        // windows of a second in a row. Tried again after a minute with room for them; after the third time they stay off.
        const float strength = shadow::kStrength;
        const auto now = std::chrono::steady_clock::now();
        NativeGpuTiming &g = nativeGpuTiming();
        if (!m_shadowMask)
            return; // not asked for: nothing of this runs
        g.wantShadows.store(strength > 0.0f, std::memory_order_relaxed);
        static const bool guarded = [] { const char *v = std::getenv("PS2X_SHADOW_GUARD"); return !v || *v != '0'; }(); // tests: =0 on a software card
        if (strength <= 0.0f || !guarded || g.state.load(std::memory_order_relaxed) != 1)
        {
            m_shadowWant = strength;
            m_shadowGuardAt = {};
            return;
        }
        const uint64_t all = g.ns.load(std::memory_order_relaxed), shows = g.presentNs.load(std::memory_order_relaxed), timed = g.timed.load(std::memory_order_relaxed);
        const double window = std::chrono::duration<double>(now - m_shadowGuardAt).count();
        if (m_shadowGuardAt.time_since_epoch().count() == 0 || window > 5.0)
        {
            m_shadowGuardAt = now;
            m_shadowGuardAll = all;
            m_shadowGuardShows = shows;
            m_shadowGuardTimed = timed;
            m_shadowBusy = 0;
        }
        else if (window >= 1.0)
        {
            // The game's pictures alone, and with what is shown between them (its limit is higher: in-betweens may fill the card, they are the first to go).
            const bool known = timed > m_shadowGuardTimed + 5u;
            const double whole = static_cast<double>(all - m_shadowGuardAll) * 1e-9 / window, load = whole - static_cast<double>(shows - m_shadowGuardShows) * 1e-9 / window;
            m_shadowGuardAt = now;
            m_shadowGuardAll = all;
            m_shadowGuardShows = shows;
            m_shadowGuardTimed = timed;
            m_shadowBusy = known && (load >= 0.90 || whole >= 0.97) ? m_shadowBusy + 1 : 0;
            const bool off = m_shadowOffAt.time_since_epoch().count() != 0;
            if (!off && m_shadowBusy >= 2 && m_shadowWant > 0.0f)
            {
                m_shadowOffAt = now;
                ++m_shadowOffs;
                std::fprintf(stderr, "[gs] native shadows: off by themselves, the card is busy %.0f %% of the time (time %d of 3, field %llu)\n", load * 100.0, m_shadowOffs, static_cast<unsigned long long>(m_field));
            }
            else if (off && known && m_shadowOffs < 3 && load < 0.80 && whole < 0.90 && now - m_shadowOffAt > std::chrono::seconds(60))
            {
                m_shadowOffAt = {};
                std::fprintf(stderr, "[gs] native shadows: on again, the card is busy %.0f %% of the time (field %llu)\n", load * 100.0, static_cast<unsigned long long>(m_field));
            }
        }
        m_shadowWant = m_shadowOffAt.time_since_epoch().count() != 0 ? 0.0f : strength;
    }

    void GSRenderer::shadowLog()
    {
        static const bool trace = std::getenv("PS2X_SHADOW_TRACE") != nullptr; // tests: a line for every picture
        if (trace)
            std::fprintf(stderr, "[shadow-trace] field %llu want %.1f mask %d exact %d defer %d: blots %u, taken %u (batches %u, colour %u, no scope %u, off the screen %u, no law %u), law %.0f %.1f, drawn %llu passes %llu cut %llu none %llu half %llu far %llu\n",
                         static_cast<unsigned long long>(m_field), m_shadowWant, m_shadowMask ? 1 : 0, m_exact ? 1 : 0, m_scopeDefer ? 1 : 0, m_shadowWhy[0], m_shadowWhy[1], m_shadowWhy[2], m_shadowWhy[3], m_shadowWhy[4], m_shadowWhy[5], m_shadowWhy[6],
                         m_shadowLaw.a, m_shadowLaw.b, static_cast<unsigned long long>(m_shadowDrawn), static_cast<unsigned long long>(m_shadowPasses), static_cast<unsigned long long>(m_shadowCut), static_cast<unsigned long long>(m_shadowNoCaster),
                         static_cast<unsigned long long>(m_shadowHalf), static_cast<unsigned long long>(m_shadowFar));
        m_shadowWhy = {};
        if (m_field < m_shadowLogField + (m_shadowLogField ? 600u : 200u) || !(m_shadowDrawn + m_shadowNoCaster + m_shadowFar))
            return;
        m_shadowLogField = m_field;
        std::fprintf(stderr, "[gs] native shadows: %llu drawn in %llu passes, %llu ended with their scope; the game's blot kept: %llu without a character, %llu half there, %llu far away; %llu presents waited for a character; held back %.3f ms each, %.3f at most, %llu times (field %llu)\n",
                     static_cast<unsigned long long>(m_shadowDrawn), static_cast<unsigned long long>(m_shadowPasses), static_cast<unsigned long long>(m_shadowCut),
                     static_cast<unsigned long long>(m_shadowNoCaster - m_shadowHalf), static_cast<unsigned long long>(m_shadowHalf), static_cast<unsigned long long>(m_shadowFar), static_cast<unsigned long long>(m_shadowLate), m_holds ? m_holdMs / static_cast<double>(m_holds) : 0.0, m_holdMost, static_cast<unsigned long long>(m_holds), static_cast<unsigned long long>(m_field));
        m_holdMs = m_holdMost = 0.0;
        m_holds = 0;
        m_shadowDrawn = m_shadowPasses = m_shadowCut = m_shadowNoCaster = m_shadowHalf = m_shadowFar = m_shadowLate = 0;
    }

    void GSRenderer::issue(const GSDrawState &st, const Texture *texture, uint32_t texScale, bool fromTarget, bool perspective, Draw &d,
                           const Texture *up, uint16_t upWrap, uint64_t place)
    {
        const GSContext &c = st.context;
        const bool own = m_ownIssue;
        if ((st.prim.tme && !texture && !own) || !open())
            return;
        if (place && st.prim.tme)
            noteMag(st, d, place); // esrgan R1
        if (!m_uiCells.empty())
            noteUi(st, d.vertices != nullptr, fromTarget, perspective); // edge smoothing: where text, HUD and menus are
        m_emitSource = nullptr; // m_vertices is filled again for each primitive
        // The targets' GPU copies of the pages it draws on are now the newer ones (Z only when written). The scissor in
        // target rows (m_yOffset: a view inside the target).
        int32_t sy0 = static_cast<int32_t>(c.scissor.y0 + m_yOffset), sy1 = static_cast<int32_t>(c.scissor.y1 + m_yOffset) + 1;
        if (m_spillRow1 > m_spillRow0) // grow-keep: a batch drawn again over these rows only
        {
            sy0 = std::max(sy0, static_cast<int32_t>(m_spillRow0));
            sy1 = std::min(sy1, static_cast<int32_t>(m_spillRow1));
        }
        const int32_t bx0 = std::max(m_box[0], static_cast<int32_t>(c.scissor.x0)), by0 = std::max(m_box[1], sy0);
        const int32_t bx1 = std::min({m_box[2], static_cast<int32_t>(c.scissor.x1) + 1, static_cast<int32_t>(m_width)});
        const int32_t by1 = std::min({m_box[3], sy1, static_cast<int32_t>(m_height)});
        if (bx0 < bx1 && by0 < by1)
        {
            const auto mark = [&](Target &t)
            {
                t.dirty |= GSMemory::pagesOf(t.psm, t.block, t.bw, bx0, by0, bx1 - bx0, by1 - by0) & t.pages;
                t.used = m_field;
                ++t.version;
            };
            mark(*m_color);
            if (m_depth && !c.zbuf.zmask)
                mark(*m_depth);
        }
        DrawConstants &k = d.constants;
        k.ndcScale[0] = 2.0f / m_width;
        k.ndcScale[1] = -2.0f / m_height;
        // GS pixels sample at integer positions, GPU pixels at +0.5.
        k.ndcOffset[0] = 1.0f / m_width - 1.0f;
        k.ndcOffset[1] = 1.0f - 1.0f / m_height;
        k.fogColor[0] = st.fogR;
        k.fogColor[1] = st.fogG;
        k.fogColor[2] = st.fogB;
        k.depthScale = m_depthScale;
        k.zMax = m_zMax;
        // SwRounding copies the CPU GS's float Gouraud interpolation, which lands just below an integer colour. A sprite and a
        // flat-shaded primitive take the vertex colour as it is there (no interpolation), so the colour must stay exact:
        // a constant alpha of 128 truncated to 127 turned FBA's 0x80 into 0xFD where the CPU GS has 0xFF (fight-231 fade).
        const bool flatColour = st.prim.type == GS_PRIM_SPRITE || !st.prim.iip;
        uint32_t flags = (m_swRounding && !flatColour) ? DrawFlag::SwRounding : 0u;
        if (st.prim.fge)
            flags |= DrawFlag::Fge;
        bool upDrawn = false;
        // PS2X_NATIVE_SOFT_PLANTS: leaves, grass and stones cut out of a picture the game draws without a filter: every texel is a square above 1x.
        // Triangles with perspective, alpha test "from this alpha up" or the normal blend, no other blend, no REGION wrap (sheet cells), a texture
        // from GS memory. The xBRZ copy has the transparent texels' black in its rim, so they read the game's own texels; a texture pack's picture,
        // our own art and the network's copy stay as they are.
        const uint32_t cutTest = (c.test >> 1) & 7u; // ATST: 5 GEQUAL, 6 GREATER
        const bool cutBlend = st.prim.abe && (c.alpha & 0xFFu) == 0x44u;
        const bool softPlant = m_softPlants && m_scale > 1u && !own && st.prim.tme && !st.linearFilter && !st.prim.fst && perspective && !fromTarget && texScale <= 1u &&
                               c.tex0.tcc && c.tex0.tfx == 0u && (c.clamp & 0xAu) == 0u && (((c.test & 1u) != 0u && (cutTest == 5u || cutTest == 6u)) || cutBlend) &&
                               (!st.prim.abe || cutBlend) && !(up && (upWrap & (kUpAi | kUpHdIcon)) != 0u) &&
                               (st.prim.type == GS_PRIM_TRIANGLE || st.prim.type == GS_PRIM_TRISTRIP || st.prim.type == GS_PRIM_TRIFAN);
        const uint32_t plantFlags = !softPlant ? 0u : c.zbuf.zmask ? ExactFlag::Plant : ExactFlag::Plant | ExactFlag::PlantHard;
        m_softPlantDraws += softPlant ? 1u : 0u;
        bool afCopyDraw = false; // PS2X_NATIVE_AF_COPY: the copy's levels take the anisotropic taps
        bool packLevels = false; // a pack replacement's own mips: the nearest level only (one set of taps)
        // The draws the HD text block below flags (before its target / scaled / REGION checks), for tex-upscale's 1x choice.
        const auto hdTextDraw = [&]() {
            const bool tested = (c.test & 1u) != 0u && ((c.test >> 1) & 7u) != 1u;
            const bool flat = st.prim.type == GS_PRIM_SPRITE || st.prim.type == GS_PRIM_TRIANGLE || st.prim.type == GS_PRIM_TRISTRIP || st.prim.type == GS_PRIM_TRIFAN;
            const uint32_t psm = c.tex0.psm;
            const bool indexed = psm == GS_PSM_T4 || psm == GS_PSM_T8 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH || psm == GS_PSM_T8H;
            return m_hdText && m_scale > 1u && flat && (st.prim.fst || !perspective) && c.tex0.tcc && (tested || st.prim.abe) && indexed;
        };
        // The anisotropic filter's draws that keep the 1x texture (3D bilinear triangles with perspective, a texture from GS memory).
        const auto afKeeps1x = [&](bool triangle) {
            return m_anisotropy > 1u && !st.prim.fst && st.linearFilter && triangle && perspective && !fromTarget;
        };
        if (place && st.prim.tme && (!up || (upWrap & kUpStandIn)) && texScale <= 1u && !fromTarget && m_upLazy)
        {
            // esrgan's lazy ask: would this draw take a copy (the checks below, the wrap left to the copy's padding)?
            const uint32_t wms = static_cast<uint32_t>(c.clamp & 3u), wmt = static_cast<uint32_t>((c.clamp >> 2) & 3u);
            const bool triangle = st.prim.type == GS_PRIM_TRIANGLE || st.prim.type == GS_PRIM_TRISTRIP || st.prim.type == GS_PRIM_TRIFAN;
            if (wms < 2u && wmt < 2u && !(g_upNotes && upNote(place).wanted) && !hdTextDraw() && (m_afCopyOn || !afKeeps1x(triangle)))
                if (const auto it = m_upMotion.find(place); it != m_upMotion.end())
                {
                    m_upLazyWanted += it->second.wanted ? 0u : 1u;
                    it->second.wanted = true;
                    upNote(place).wanted = true;
                }
        }
        if (st.prim.tme && up && (upWrap & kUpHdIcon) != 0u && texScale <= 1u)
        {
            // HD icons: our art at the targets' scale in place of the texture (and of its upscaled copy, and before HD text),
            // through the scaled sampler; REGION_REPEAT (no wrapScaled rule) keeps the 1x texture.
            const uint64_t px = bx0 < bx1 && by0 < by1 ? static_cast<uint64_t>(bx1 - bx0) * static_cast<uint64_t>(by1 - by0) : 0u;
            if ((c.clamp & 3u) == 3u || ((c.clamp >> 2) & 3u) == 3u)
                ++m_hdIconRepeat;
            else
            {
                texture = up;
                texScale = (upWrap >> 2u) & 15u;
                upDrawn = true;
                ++((upWrap & kUpFont) != 0u ? m_fontDraws : m_hdIconDraws);
                m_fontKinds[m_fontKind] += (upWrap & kUpFont) != 0u;
                m_hdIconPx += (upWrap & kUpFont) != 0u ? 0u : px;
                // A pack replacement with mip levels: a 3D draw under anisotropic filtering reads them (the AF copy path),
                // not level 0 texel by texel (HD icons have one level: unchanged). Default one read at the footprint's level;
                // PACK_AF=taps: the nearest level's taps (two levels blended doubled them: Mac 1208f GPU p99 50 ms in grand).
                if (up->levels > 1u && m_afCopy != 0u && m_anisotropy > 1u) // 1: AF off (HD text / cubic only use GS_ANISO)
                    afCopyDraw = packLevels = true;
            }
        }
        else if (st.prim.tme && up && texScale <= 1u && !softPlant)
        {
            // tex-upscale: the 2x copy through the scaled sampler, unless the draw needs the 1x texture: REGION_CLAMP /
            // REGION_REPEAT (atlas cells; wrapScaled has no REGION_REPEAT), a wrap the copy was not padded for, or
            // anisotropic filtering above 1x (it filters 1x textures only; limit 1 is HD text / cubic's GS_ANISO shaders,
            // no AF taps). HD text's draws keep it too (PS2X_NATIVE_HD_TEXT wins over the copy; cubic does not), except
            // the copy of a texture marked as the item picture (kUpPicture: the mark proves a picture, not text).
            const uint32_t wms = static_cast<uint32_t>(c.clamp & 3u), wmt = static_cast<uint32_t>((c.clamp >> 2) & 3u);
            const uint64_t px = bx0 < bx1 && by0 < by1 ? static_cast<uint64_t>(bx1 - bx0) * static_cast<uint64_t>(by1 - by0) : 0u;
            const bool triangle = st.prim.type == GS_PRIM_TRIANGLE || st.prim.type == GS_PRIM_TRISTRIP || st.prim.type == GS_PRIM_TRIFAN;
            if (wms >= 2u || wmt >= 2u)
            {
                ++m_upRegionDraws;
                m_upRegionPx += px;
            }
            else if ((wms == 0u) != ((upWrap & kTexUpscaleWrapU) != 0u) || (wmt == 0u) != ((upWrap & kTexUpscaleWrapV) != 0u))
            {
                ++m_upWrapDraws;
                m_upWrapPx += px;
            }
            else if (!fromTarget && (upWrap & kUpPicture) == 0u && hdTextDraw())
            {
                ++m_upHdTextDraws;
                m_upHdTextPx += px;
            }
            else if (afKeeps1x(triangle) && !(m_afCopy != 0u && up->levels > 1u))
            {
                ++m_upAfDraws;
                m_upAfPx += px;
            }
            else
            {
                if (afKeeps1x(triangle))
                {
                    afCopyDraw = true;
                    ++m_upAfCopyDraws;
                    m_upAfCopyPx += px;
                }
                texture = up;
                texScale = (upWrap >> 2u) & 15u ? (upWrap >> 2u) & 15u : 2u;
                upDrawn = true;
                ++m_upDraws;
                m_upPx += px;
                if ((upWrap & kUpPicture) != 0u)
                {
                    const bool ai = (upWrap & kUpAi) != 0u;
                    (ai ? m_upAiDraws : m_upPicXbrzDraws) += 1u;
                    (ai ? m_upAiPx : m_upPicXbrzPx) += px;
                }
                else if ((upWrap & kUpAi) != 0u)
                {
                    ++m_upClassAiDraws;
                    m_upClassAiPx += px;
                }
            }
        }
        if (own)
            flags |= DrawFlag::Tme | (c.tex0.tcc ? DrawFlag::Tcc : 0u) | (static_cast<uint32_t>(c.tex0.tfx & 3u) << DrawFlag::TfxShift);
        else if (st.prim.tme)
        {
            d.texture = texture;
            if (!d.texture)
                return;
            flags |= DrawFlag::Tme | (c.tex0.tcc ? DrawFlag::Tcc : 0u) | (static_cast<uint32_t>(c.tex0.tfx & 3u) << DrawFlag::TfxShift);
            if (st.linearFilter)
                flags |= DrawFlag::Linear;
            if (st.prim.fst)
                flags |= DrawFlag::Fst;
            flags |= static_cast<uint32_t>(c.clamp & 3u) << DrawFlag::WmsShift;
            flags |= static_cast<uint32_t>((c.clamp >> 2) & 3u) << DrawFlag::WmtShift;
            if (upDrawn && (upWrap & kUpFont) != 0u) // a menu piece's own edge (HdFont::kClampU): repeat (0) becomes clamp (1)
                flags |= ((c.clamp & 3u) == 0u && (upWrap & kTexUpscaleWrapU) != 0u ? 1u << DrawFlag::WmsShift : 0u) |
                         (((c.clamp >> 2) & 3u) == 0u && (upWrap & kTexUpscaleWrapV) != 0u ? 1u << DrawFlag::WmtShift : 0u);
            k.texSize = st.textureWidth | (static_cast<uint32_t>(st.textureHeight) << 16);
            // scale-native: the scale texture() made it at (its slot's, 1 with the knob off), never guessed from its width.
            k.texScale = texScale;
            m_scaledDraws += k.texScale > 1u && !upDrawn ? 1u : 0u;
            // Anisotropic filtering: the bilinear triangles of 3D geometry (S, T, Q; not a sprite) with a texture from GS
            // memory, by state alone. A texture the GS drew (a target, a copy of one) keeps its filter, and so does one at
            // the targets' scale. The taps count by their alpha where it decides what is seen (alpha test, source alpha).
            if (m_anisotropy && !st.prim.fst && st.linearFilter && (texScale <= 1u || afCopyDraw) &&
                (st.prim.type == GS_PRIM_TRIANGLE || st.prim.type == GS_PRIM_TRISTRIP || st.prim.type == GS_PRIM_TRIFAN))
            {
                const bool tested = (c.test & 1u) != 0u && ((c.test >> 1) & 7u) != 1u;
                const bool blended = st.prim.abe && ((c.alpha >> 4) & 3u) == 0u; // C = As
                if (fromTarget)
                    ++m_anisoTarget;
                else if (!perspective)
                    ++m_anisoFlat;
                else
                {
                    // A pack replacement at k x: at most AF / k taps (2 at least). The same screen footprint spans k x the
                    // texels of the game's texture, so the full limit would take up to k x the taps of the 1x draw (Mac 1208f).
                    const uint32_t taps = !packLevels ? m_anisotropy : m_packAfMips ? 1u : std::max(2u, m_anisotropy / std::max(texScale, 1u));
                    flags |= (taps << DrawFlag::AnisoShift) | (c.tex0.tcc && (tested || blended) ? DrawFlag::AnisoAlpha : 0u);
                    if (afCopyDraw)
                    {
                        flags |= DrawFlag::AnisoCopy | (m_afCopy == 2u || packLevels ? DrawFlag::AnisoNearest : 0u);
                        if (m_afCopy == 3u && !packLevels)
                        {
                            // Where the alpha decides what is seen and is not the same everywhere (cut-outs), the hand-made taps are weighted by it. The
                            // sampler's are not: the colour under a transparent texel counts at a far edge, as on the GS itself. Network copies have the
                            // neighbours' colours there (esrganFill), xBRZ copies the game's own. The shader reads the alpha at the pixel's centre, by a read of its own.
                            const uint64_t px = bx0 < bx1 && by0 < by1 ? static_cast<uint64_t>(bx1 - bx0) * static_cast<uint64_t>(by1 - by0) : 0u;
                            if ((upWrap & kUpFlatAlpha) != 0u)
                                flags &= ~static_cast<uint32_t>(DrawFlag::AnisoAlpha);
                            if ((flags & DrawFlag::AnisoAlpha) != 0u)
                            {
                                ++m_upSampAlphaDraws;
                                m_upSampAlphaPx += px;
                            }
                            flags |= DrawFlag::AnisoSampler;
                            ++m_upSampDraws;
                            m_upSampPx += px;
                        }
                    }
                    m_packAfDraws += packLevels ? 1u : 0u;
                    ++m_anisoDraws;
                }
            }
            // PS2X_NATIVE_SOFT_LIGHT: a soft picture that a 3D draw only adds as light, without a filter (the shafts in the night forest: 64x64
            // texels over most of the screen), shows its texels as squares above 1x: it is filtered like every other light.
            const bool softLight = m_softLight && m_scale > 1u && !st.linearFilter && !fromTarget && !st.prim.fst && perspective && st.prim.abe && (c.alpha & 0xFFu) == 0x48u &&
                                   c.tex0.tcc && c.tex0.tfx == 0u && c.tex0.tw <= 6u && c.tex0.th <= 6u && (c.clamp & 2u) == 0u && (c.clamp & 8u) == 0u &&
                                   (st.prim.type == GS_PRIM_TRIANGLE || st.prim.type == GS_PRIM_TRISTRIP || st.prim.type == GS_PRIM_TRIFAN);
            if (softLight)
            {
                flags |= DrawFlag::Linear;
                ++m_softLightDraws;
            }
            // HD text / cubic: a texture from GS memory at 1x, not REGION, at a scale above 1 (Scale 1: never flagged).
            if ((m_hdText || m_cubic) && m_scale > 1u)
            {
                const bool tested = (c.test & 1u) != 0u && ((c.test >> 1) & 7u) != 1u;
                // 2D: U/V, or S/T with one Q over the batch (the game's text and HUD are S/T triangles with one Q); a CLUT
                // texture (the fonts are T4): a 2D draw of another format is counted, not flagged.
                const bool flat = st.prim.type == GS_PRIM_SPRITE || st.prim.type == GS_PRIM_TRIANGLE || st.prim.type == GS_PRIM_TRISTRIP || st.prim.type == GS_PRIM_TRIFAN;
                const bool candidate = m_hdText && flat && (st.prim.fst || !perspective) && c.tex0.tcc && (tested || st.prim.abe);
                const uint32_t psm = c.tex0.psm;
                const bool indexed = psm == GS_PSM_T4 || psm == GS_PSM_T8 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH || psm == GS_PSM_T8H;
                const bool text = candidate && indexed;
                m_hdTextOther += candidate && !indexed ? 1u : 0u;
                if (fromTarget || texScale > 1u || (c.clamp & 2u) != 0u || (c.clamp & 8u) != 0u)
                    m_filtersLeftOut += text || (m_cubic && st.linearFilter) ? 1u : 0u;
                else if (text)
                {
                    flags |= DrawFlag::HdText;
                    ++m_hdTextDraws;
                    m_hdTextNearest += st.linearFilter ? 0u : 1u;
                }
                else if (m_cubic && (st.linearFilter || softLight))
                {
                    flags |= DrawFlag::MagCubic;
                    ++m_cubicDraws;
                }
            }
            k.clampU = static_cast<uint32_t>((c.clamp >> 4) & 0x3FFu) | (static_cast<uint32_t>((c.clamp >> 14) & 0x3FFu) << 16);
            k.clampV = static_cast<uint32_t>((c.clamp >> 24) & 0x3FFu) | (static_cast<uint32_t>((c.clamp >> 34) & 0x3FFu) << 16);
            if (upDrawn && (upWrap & kUpFont) != 0u && m_fontKeptPiece) // a menu piece reads only its own part of the picture: REGION_CLAMP (2)
            {
                const auto part = [&](uint32_t bits, uint32_t shift, uint32_t &region) {
                    if (!bits)
                        return;
                    region = ((bits & 0xFFFFu) - 1u) | (((bits >> 16) - 1u) << 16);
                    flags = (flags & ~(3u << shift)) | 2u << shift;
                };
                part(static_cast<uint32_t>(m_fontKeptPiece), DrawFlag::WmsShift, k.clampU);
                part(static_cast<uint32_t>(m_fontKeptPiece >> 32), DrawFlag::WmtShift, k.clampV);
            }
        }
        if ((c.fba & 1u) && c.frame.psm != GS_PSM_CT24)
            flags |= DrawFlag::Fba;
        const int32_t S = static_cast<int32_t>(m_scale), W = static_cast<int32_t>(m_width) * S, H = static_cast<int32_t>(m_height) * S;
        d.scissor = {std::clamp<int32_t>(c.scissor.x0 * S, 0, W), std::clamp<int32_t>(sy0 * S, 0, H),
                     std::clamp<int32_t>((c.scissor.x1 + 1) * S, 0, W), std::clamp<int32_t>(sy1 * S, 0, H)};
        if (st.dthe & 1u)
            ++m_stats.inexact[Dither];
        if (c.frame.psm != GS_PSM_CT32 && c.frame.psm != GS_PSM_CT24)
            ++m_stats.inexact[FrameFormat];

        if (m_exact)
        {
            // The shader does the alpha test, DATE, the Z test and write, blending, FBA and FBMSK per pixel.
            d.pipeline.exact = true;
            d.pipeline.own = own;
            k.flags = flags;
            k.alpha = static_cast<uint32_t>(c.alpha & 0xFFu) | (static_cast<uint32_t>((c.alpha >> 32) & 0xFFu) << 8);
            k.test = static_cast<uint32_t>(c.test & 0x7FFFFu);
            k.fbmsk = c.frame.fbmsk;
            k.exactFlags = (own ? k.exactFlags & 0x300u : 0u) | (st.prim.abe ? ExactFlag::Abe : 0u) | (st.pabe ? ExactFlag::Pabe : 0u) |
                           ((st.colclamp & 1u) ? ExactFlag::ColClamp : 0u) | (c.zbuf.zmask ? ExactFlag::Zmsk : 0u) |
                           (c.frame.psm == GS_PSM_CT24 ? ExactFlag::Ct24 : 0u) | plantFlags;
            d.pipeline.add = !own && addsOnly(st);
            if (d.pipeline.add && m_addEarly)
            {
                k.exactFlags |= ExactFlag::Early;
                ++m_earlyDraws;
                if (addsModulated(st))
                {
                    k.exactFlags |= ExactFlag::Weak;
                    if (texture && texture->bounds)
                    {
                        k.exactFlags |= ExactFlag::Bounds | (boundsShift(st.textureWidth) << 10) | (boundsShift(st.textureHeight) << 14);
                        ++m_earlyBounds[upDrawn ? 1 : 0];
                        if (AddTable *table = texture->bounds->table.get(); table && !m_addTriangles.empty() && d.vertices)
                        {
                            const auto from = std::chrono::steady_clock::now();
                            const uint64_t hulls = table->made;
                            if (m_addRuns.make(*table, m_addTriangles, d.vertexCount, st.textureWidth, st.textureHeight, m_scale, d.scissor))
                            {
                                d.boxes = m_addRuns.runs.data();
                                d.boxCount = static_cast<uint32_t>(m_addRuns.runs.size());
                                ++m_boxDraws;
                                m_boxRuns += d.boxCount;
                                m_boxSaved += m_addRuns.saved;
                            }
                            m_boxLooked += m_addTriangles.size();
                            m_boxHulls += table->made - hulls;
                            const uint64_t ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count());
                            m_boxNs += ns;
                            m_boxMaxNs = std::max(m_boxMaxNs, ns);
                        }
                    }
                }
            }
            emit(d);
            ++m_stats.draws;
            if (m_color)
                ++m_color->draws;
            return;
        }

        k.exactFlags |= plantFlags; // the plain shaders read it too
        PipelineKey &p = d.pipeline;
        // Z: ZTE 0 means no test; ZTST never, always, greater-equal, greater.
        static const CompareOp tests[4] = {CompareOp::Never, CompareOp::Always, CompareOp::GreaterEqual, CompareOp::Greater};
        p.depthTest = ((c.test >> 16) & 1u) ? tests[(c.test >> 17) & 3u] : CompareOp::Always;
        p.depthWrite = !c.zbuf.zmask;
        // Frame buffer write mask: whole channels.
        p.colorMask = 0;
        for (uint32_t ch = 0; ch < 4; ++ch)
        {
            const uint32_t bits = (c.frame.fbmsk >> (8 * ch)) & 0xFFu;
            if (bits != 0xFFu)
                p.colorMask |= 1u << ch;
            if (bits != 0u && bits != 0xFFu)
                ++m_stats.inexact[PartialFbMask];
        }
        if (c.frame.psm == GS_PSM_CT24)
            p.colorMask &= 7u;

        // Blending: ((A - B) * C >> 7) + D, A, B, D in {Cs, Cd, 0}, C in {As, Ad, FIX}.
        if (st.prim.abe)
        {
            const uint32_t A = c.alpha & 3u, B = (c.alpha >> 2) & 3u, C = (c.alpha >> 4) & 3u, D = (c.alpha >> 6) & 3u;
            const Coefficient cs{D == 0 ? 1 : 0, (A == 0 ? 1 : 0) - (B == 0 ? 1 : 0)};
            const Coefficient cd{D == 1 ? 1 : 0, (A == 1 ? 1 : 0) - (B == 1 ? 1 : 0)};
            const bool destAlpha = C == 1;
            if (destAlpha)
                ++m_stats.inexact[BlendDestAlpha];
            if (C == 2)
            {
                flags |= DrawFlag::BlendFix;
                k.blendFix = static_cast<float>((c.alpha >> 32) & 0xFFu) / 128.0f;
            }
            const BlendFactor F = destAlpha ? BlendFactor::DstAlpha : BlendFactor::Src1Alpha;
            const BlendFactor invF = destAlpha ? BlendFactor::InvDstAlpha : BlendFactor::InvSrc1Alpha;
            bool negative = false;
            const auto factor = [&](const Coefficient &k2)
            {
                if (k2.f == 0)
                    return k2.one ? BlendFactor::One : BlendFactor::Zero;
                if (k2.f > 0)
                {
                    if (k2.one)
                        ++m_stats.inexact[BlendOverOne];
                    return k2.one ? BlendFactor::One : F;
                }
                if (k2.one)
                    return invF; // 1 - factor
                negative = true;
                return F;
            };
            p.blend = true;
            p.src = factor(cs);
            const bool srcNegative = negative;
            negative = false;
            p.dst = factor(cd);
            p.op = srcNegative ? BlendOp::ReverseSubtract : negative ? BlendOp::Subtract : BlendOp::Add;
            // Floor emulation (gs_draw.hlsl) for the additive forms; a subtracted source would need the other sign.
            if (p.op == BlendOp::Add && m_blendFloor)
                flags |= (p.src == F ? 1u : p.src == BlendFactor::One ? 2u : p.src == invF ? 3u : 0u) << DrawFlag::BiasShift;
            if ((st.colclamp & 1u) == 0u)
                ++m_stats.inexact[ColClampOff];
        }
        if ((c.test >> 14) & 1u)
            ++m_stats.inexact[DestAlphaTest];
        if (st.pabe)
            ++m_stats.inexact[Pabe];


        // Alpha test: pixels that fail it may still write some of colour, alpha and Z (AFAIL). A second pass draws
        // them with the inverted test and the writes AFAIL leaves.
        const bool ate = (c.test & 1u) != 0u;
        const uint32_t atst = (c.test >> 1) & 7u, afail = (c.test >> 12) & 3u;
        k.alphaRef = (c.test >> 4) & 0xFFu;
        if (!ate || atst == 1u)
        {
            k.flags = flags;
            emit(d);
            ++m_stats.draws;
            if (m_color)
                ++m_color->draws;
        }
        else
        {
            if (atst != 0u)
            {
                k.flags = flags | DrawFlag::Ate | (atst << DrawFlag::AtstShift);
                emit(d);
                ++m_stats.draws;
                if (m_color)
                    ++m_color->draws;
            }
            if (afail != 0u)
            {
                ++m_stats.inexact[AlphaTestTwoPass];
                Draw second = d;
                second.constants.flags = flags | DrawFlag::Ate | DrawFlag::AteInvert | (atst << DrawFlag::AtstShift);
                if (afail == 1u) // FB_ONLY
                    second.pipeline.depthWrite = false;
                else if (afail == 2u) // ZB_ONLY
                    second.pipeline.colorMask = 0;
                else // RGB_ONLY (with a 32-bit frame buffer; else as FB_ONLY)
                {
                    second.pipeline.depthWrite = false;
                    if (c.frame.psm == GS_PSM_CT32)
                        second.pipeline.colorMask &= 7u;
                }
                emit(second);
                ++m_stats.draws;
                if (m_color)
                    ++m_color->draws;
            }
        }
    }

    void GSRenderer::submitVu1(const uint8_t *vuMemory, uint32_t top, uint32_t itop, uint32_t kind, const GSPrimitiveBatch &batch,
                               bool secondPass)
    {
        settleMask(MaskLevelB);
        const GSDrawState &st = batch.state;
        const GSContext &c = st.context;
        if (m_haveMain && c.frame.fbp != m_mainFrame.fbp)
            ++m_stats.otherTarget;
        flush(); // the level A draw before it, in order
        m_haveState = false;
        m_bloomKey = false; // bloom-native: not a bloom pass
        m_bloomShape = kBloomNone;
        if (!bind(st, c.scissor.y1 + 1u))
            return;
        prepareTexture(st);
        m_feedback = false;
        m_feedbackColor = false;
        m_fontWant = 0u; // no letters here
        const Texture *texture = st.prim.tme ? this->texture(st) : nullptr;
        notePicture(st, texture);
        if (st.prim.tme && !texture)
            return;
        auto vu = m_device.createBuffer(vuMemory, 0x4000);
        if (!vu)
        {
            m_error = m_device.error();
            return;
        }
        Draw d;
        d.pipeline.vu1 = true;
        d.pipeline.cull = toa_lbgpu::cullOf(kind, vuMemory);
        d.vu = vu.get();
        d.vertexCount = itop;
        d.constants.vuTop = top;
        d.constants.vuInfo = (kind & 15u) | ((kind == 1u ? 5u : 4u) << 4) | (secondPass ? 0x200u : 0u);
        d.constants.gsOffset[0] = c.xyoffset.ofx / 16.0f;
        d.constants.gsOffset[1] = c.xyoffset.ofy / 16.0f - static_cast<float>(m_yOffset);
        m_vuBuffers.push_back(std::move(vu));
        m_box[0] = c.scissor.x0;
        m_box[1] = static_cast<int32_t>(c.scissor.y0 + m_yOffset);
        m_box[2] = c.scissor.x1 + 1;
        m_box[3] = static_cast<int32_t>(c.scissor.y1 + m_yOffset) + 1;
        ++m_stats.vu1Runs;
        m_stats.vu1Triangles += itop >= 2 ? itop - 2 : 0;
        issue(st, texture, m_textureScale, m_textureFromTarget, true, d, m_textureUp, m_textureUpWrap, m_texturePlace); // the program's Q is 1 / w
        m_box[0] = m_box[1] = INT32_MAX;
        m_box[2] = m_box[3] = INT32_MIN;
    }

    // Level B: lbgpuWrite / lbgpuFlush in vk_device.cpp.
    void lbgpuWrite(Buffer &buffer, uint32_t offset, const void *data, uint32_t bytes);
    void lbgpuFlush(Buffer &buffer, uint32_t offset, uint32_t bytes);

    namespace
    {
        // The frame's GPU ring: chunks of 256 windows of 1024 qwords (4 MB, one VU buffer each, kept in m_vuBuffers so
        // it goes with the frame's other level B buffers once the GPU is done with them).
        constexpr uint32_t kLbWindows = 256u, kLbGroup = 128u;
        static_assert(kLbWindows * 0x4000u == toa_lbgpu::kBufferBytes, "the buffers made ahead of level B's use");
        struct LbRing
        {
            const void *owner = nullptr;
            const Buffer *chunk = nullptr;
            size_t index = 0;
            uint32_t used = 0;
        };
        LbRing g_lbRing;
        constexpr uint32_t kLbCutParts = toa_lbgpu::kCutVertices / 3u, kLbWords = 4096u; // of a window
        std::vector<uint32_t> g_lbCutWords; // the draw's, GS thread
    }

    // The triangles vs_vu1_cut draws for a cut run, one word each (its comment): those surely inside the program's clip box whole, those surely
    // past one of its planes not at all, the others in as many parts as the planes they may cross can leave (7 with the near plane, whose new corners may leave the box again).
    void lbCutList(const uint8_t *mem, uint32_t kind, uint32_t top, uint32_t itop, uint32_t window, std::vector<uint32_t> &list)
    {
        const auto word = [&](uint32_t t, uint32_t part, bool whole) { list.push_back((top & 0x3FFu) | t << 10 | part << 18 | (whole ? 1u << 21 : 0u) | window << 24); };
        itop = std::min(itop, 256u);
        float rows[4][4], scale[4], clipX[4], clipY[4];
        std::memcpy(rows, mem + 0x3F0u * 16u, sizeof rows);
        std::memcpy(scale, mem + 0x3F7u * 16u, 16);
        std::memcpy(clipX, mem + 0x3FDu * 16u, 16);
        std::memcpy(clipY, mem + 0x3FEu * 16u, 16);
        for (auto &row : rows)
        {
            row[0] = (row[0] - row[3] * 0.5f) * scale[0] * clipX[1];
            row[1] = (row[1] - row[3] * 0.5f) * scale[1] * clipY[1];
        }
        uint8_t out[256], maybe[256]; // bits: +x, -x, +y, -y, far, near; surely outside, and not surely inside
        for (uint32_t k = 0; k < itop; ++k)
        {
            out[k] = 0u, maybe[k] = 63u;
            if (kind == 1u)
                continue; // skinned: its bones are not looked at here
            float p[4], v[4], size[4];
            std::memcpy(p, mem + ((top + 4u * k) & 0x3FFu) * 16u, 16);
            for (uint32_t c = 0; c < 4u; ++c)
            {
                v[c] = rows[3][c], size[c] = std::fabs(rows[3][c]);
                for (uint32_t i = 0; i < 3u; ++i)
                    v[c] += p[i] * rows[i][c], size[c] += std::fabs(p[i] * rows[i][c]);
            }
            const float w = std::fabs(v[3]), z = clipX[2] + clipY[2] * v[3];
            const float sz = std::fabs(clipX[2]) + (std::fabs(clipY[2]) + 1.0f) * size[3];
            const float over[6] = {v[0] - w, -v[0] - w, v[1] - w, -v[1] - w, z - w, -z - w};
            const float margin[3] = {4e-6f * (size[0] + size[3]), 4e-6f * (size[1] + size[3]), 4e-6f * sz}; // far above the rounding of either side
            maybe[k] = 0u;
            for (uint32_t i = 0; i < 6u; ++i)
            {
                out[k] |= over[i] > margin[i / 2u] ? 1u << i : 0u;
                maybe[k] |= over[i] < -margin[i / 2u] ? 0u : 1u << i;
            }
            if (!(v[3] > 0.0f))
                maybe[k] = 63u;
        }
        for (uint32_t t = 0; t + 2u < itop; ++t)
        {
            if (out[t] & out[t + 1u] & out[t + 2u])
                continue;
            const uint32_t may = maybe[t] | maybe[t + 1u] | maybe[t + 2u];
            if (!may)
                word(t, 0u, true);
            else
                for (uint32_t part = 0, parts = (may & 32u) ? kLbCutParts : 1u + static_cast<uint32_t>(std::popcount(may)); part < parts; ++part)
                    word(t, part, false);
        }
    }

    void GSRenderer::shadowBlotRun(const toa_lbgpu::Run &r, const GSDrawState &st)
    {
        // The square as a level B run (four vertices of the field program): its corners as vs_vu1 has them, in plain numbers.
        const auto f = [&](uint32_t qword, uint32_t c) { float v; std::memcpy(&v, r.mem + (qword & 0x3FFu) * 16u + c * 4u, 4); return static_cast<double>(v); };
        const auto n = [&](uint32_t qword, uint32_t c) { int32_t v; std::memcpy(&v, r.mem + (qword & 0x3FFu) * 16u + c * 4u, 4); return v; };
        const GSContext &c = st.context;
        for (uint32_t i = 0; i < 4u; ++i)
        {
            const uint32_t base = r.top + i * 4u;
            double clip[3] = {};
            for (uint32_t k = 0; k < 4u; ++k)
            {
                const double of = k == 3u ? 1.0 : f(base, k), w = f(0x3F0u + k, 3u);
                for (uint32_t a = 0; a < 2u; ++a)
                    clip[a] += (f(0x3F0u + k, a) - 0.5 * w) * f(0x3F7u, a) * of;
                clip[2] += w * of;
            }
            if (!(clip[2] > 1.0) || !std::isfinite(clip[0] + clip[1] + clip[2] + f(0x3FBu, 3u) + f(0x3F6u, 2u) + f(0x3F6u, 3u)))
                return;
            const double q = 1.0 / clip[2];
            m_blot[i] = {f(0x3F8u, 0u) + f(0x3F9u, 0u) + clip[0] * q - c.xyoffset.ofx / 16.0, f(0x3F8u, 1u) + f(0x3F9u, 1u) + clip[1] * q - c.xyoffset.ofy / 16.0 + m_yOffset,
                         std::floor(f(0x3F8u, 2u) + f(0x3F7u, 2u) * q), q};
            if (i == 3u)
                m_blotFog = st.prim.fge ? static_cast<uint32_t>(std::clamp(clip[2] * f(0x3F6u, 2u) - f(0x3F6u, 3u) * f(0x3F6u, 2u), 0.0, 255.0)) : 255u;
        }
        m_blotColor = (n(r.top + 2u, 0u) | n(r.top + 2u, 1u) | n(r.top + 2u, 2u)) > 16 ? 0u : static_cast<uint32_t>(std::clamp(n(r.top + 2u, 3u) * f(0x3FBu, 3u), 0.0, 255.0));
        m_shadowLaw.set(f(0x3F7u, 2u), f(0x3F8u, 2u));
        m_blotBatches = 2u;
    }

    void GSRenderer::shadowRunNear(const toa_lbgpu::Run &r, uint32_t kind, const GSDrawState &st)
    {
        // Three vertices of a level B run where vs_vu1 puts them, in plain numbers: bones, then the camera's rows.
        const auto f = [&](uint32_t qword, uint32_t c) { float v; std::memcpy(&v, r.mem + (qword & 0x3FFu) * 16u + c * 4u, 4); return static_cast<double>(v); };
        const GSContext &c = st.context;
        for (uint32_t s = 0; s < 3u && r.itop; ++s)
        {
            const uint32_t base = r.top + (r.itop - 1u) * s / 2u * (kind == 1u ? 5u : 4u);
            double p[3] = {f(base, 0u), f(base, 1u), f(base, 2u)};
            if (kind == 1u)
            {
                double q[3] = {};
                for (uint32_t j = 0; j < 4u; ++j)
                {
                    const double w = f(base + 4u, j);
                    uint32_t bits;
                    std::memcpy(&bits, r.mem + ((base + 4u) & 0x3FFu) * 16u + j * 4u, 4);
                    if (bits == 0u)
                        continue;
                    const uint32_t bone = 0x2B8u + (bits & 0xFFu);
                    for (uint32_t k = 0; k < 3u; ++k)
                        q[k] += w * (f(bone, k) * p[0] + f(bone + 1u, k) * p[1] + f(bone + 2u, k) * p[2] + f(bone + 3u, k));
                }
                std::memcpy(p, q, sizeof(p));
            }
            double clip[3] = {};
            for (uint32_t k = 0; k < 4u; ++k)
            {
                const double of = k == 3u ? 1.0 : p[k], w = f(0x3F0u + k, 3u);
                for (uint32_t a = 0; a < 2u; ++a)
                    clip[a] += (f(0x3F0u + k, a) - 0.5 * w) * f(0x3F7u, a) * of;
                clip[2] += w * of;
            }
            ++m_casterTested;
            if (!(clip[2] > 1.0))
                continue;
            const double q = 1.0 / clip[2];
            m_casterNear += shadow::isNear(m_shadows.back().frame, f(0x3F8u, 0u) + f(0x3F9u, 0u) + clip[0] * q - c.xyoffset.ofx / 16.0, f(0x3F8u, 1u) + f(0x3F9u, 1u) + clip[1] * q - c.xyoffset.ofy / 16.0 + m_yOffset,
                                           f(0x3F8u, 2u) + f(0x3F7u, 2u) * q) ? 1u : 0u;
        }
    }

    uint32_t GSRenderer::lbgpuDraw(const uint32_t *seqs, uint32_t count, uint32_t kind, const GSPrimitiveBatch &batch, bool secondPass)
    {
        settleMask(MaskLevelB);
        using namespace toa_lbgpu;
        count = std::min(count, kLbGroup);
        if (count == 0u || !g_runs)
            return 0u;
        const GSDrawState &st = batch.state;
        const GSContext &c = st.context;
        if (m_haveMain && c.frame.fbp != m_mainFrame.fbp)
            ++m_stats.otherTarget;
        flush(); // the level A draw before it, in order
        m_haveState = false;
        if (m_shadowWant > 0.0f || m_shadowState != ShadowState::None)
            shadowNext(st);
        m_bloomKey = false;
        m_bloomShape = kBloomNone;
        if (!bind(st, c.scissor.y1 + 1u))
            return 0u;
        shadowArm(st);
        prepareTexture(st);
        m_feedback = false;
        m_feedbackColor = false;
        m_fontWant = 0u; // no letters here
        const Texture *texture = st.prim.tme ? this->texture(st) : nullptr;
        notePicture(st, texture);
        if (st.prim.tme && !texture)
            return 0u;
        // The windows (after bind / texture, which may have closed the frame): the frame's chunk, or a new one.
        LbRing &ring = g_lbRing;
        uint32_t need = count + (count > 1u ? 1u : 0u), cutMost = 0u;
        for (uint32_t i = 0; i < count; ++i)
            if (const Run &r = g_runs[seqs[i] % kRuns]; r.cut)
                cutMost += kLbCutParts * std::min<uint32_t>(r.itop, 256u);
        if (cutMost)
            need += (cutMost + (m_shadowState == ShadowState::Casters ? 4u * count + 3u : 0u) + kLbWords - 1u) / kLbWords; // a cut draw's list of triangles (and the strips' table for the shadow)
        const bool valid = ring.owner == this && ring.index < m_vuBuffers.size() && m_vuBuffers[ring.index].get() == ring.chunk;
        if (!valid || ring.used + need > kLbWindows)
        {
            auto chunk = m_device.createBuffer(nullptr, kLbWindows * 0x4000u);
            if (!chunk)
            {
                m_error = m_device.error();
                return 0u;
            }
            ring.owner = this;
            ring.chunk = chunk.get();
            ring.index = m_vuBuffers.size();
            ring.used = 0u;
            m_vuBuffers.push_back(std::move(chunk));
            ++g_gs.chunks;
        }
        Buffer &buffer = *m_vuBuffers[ring.index];
        uint32_t table[kLbGroup][4];
        uint32_t drawn = 0u, maxItop = 0u;
        std::vector<uint32_t> &words = g_lbCutWords;
        words.clear();
        uint8_t cull = 0u; // kind 4 is never merged: one run, one side
        bool cut = false;  // a group is all cut or all not
        for (uint32_t i = 0; i < count; ++i)
        {
            const Run &r = g_runs[seqs[i] % kRuns];
            if (r.seq.load(std::memory_order_acquire) != seqs[i])
            {
                ++g_gs.overrun;
                continue;
            }
            const uint32_t window = ring.used + drawn;
            const uint32_t top = r.top, itop = r.itop, ranges = std::min<uint32_t>(r.ranges, kMaxRanges);
            const uint8_t cullNow = cullOf(kind, r.mem);
            const bool cutNow = r.cut;
            uint32_t lo = 0x400u, hi = 0u;
            for (uint32_t k = 0; k < ranges; ++k)
            {
                const uint32_t a = std::min<uint32_t>(r.lo[k], 0x400u), b = std::min<uint32_t>(r.hi[k], 0x400u);
                if (a >= b)
                    continue;
                lbgpuWrite(buffer, window * 0x4000u + a * 16u, r.mem + a * 16u, (b - a) * 16u);
                lo = std::min(lo, a);
                hi = std::max(hi, b);
                g_gs.uploadBytes += (b - a) * 16u;
            }
            const size_t before = words.size();
            if (cutNow)
                lbCutList(r.mem, kind, top, itop, window, words);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (r.seq.load(std::memory_order_relaxed) != seqs[i] || itop == 0u || words.size() > cutMost)
            {
                words.resize(before);
                ++g_gs.overrun; // written again while copied: left out (its window is used by the next run)
                continue;
            }
            if (lo < hi)
                lbgpuFlush(buffer, window * 0x4000u + lo * 16u, (hi - lo) * 16u);
            cull = cullNow;
            cut = cutNow;
            table[drawn][0] = (top & 0x3FFu) | (window << 10);
            table[drawn][1] = itop;
            table[drawn][2] = table[drawn][3] = 0u;
            maxItop = std::max(maxItop, itop);
            ++drawn;
        }
        if (drawn == 0u)
            return 0u;
        Draw d;
        d.pipeline.vu1 = true;
        d.pipeline.cull = cull;
        d.pipeline.cut = cut;
        d.vu = &buffer;
        d.constants.vuInfo = (kind & 15u) | ((kind == 1u ? 5u : 4u) << 4) | (secondPass ? 0x200u : 0u);
        if (cut)
        {
            const uint32_t listed = static_cast<uint32_t>(words.size()), listWindow = ring.used + drawn;
            if (listed && kind == 1u && m_shadowState == ShadowState::Casters)
            {
                // The same runs as whole strips: a table behind the list, as an instanced draw has it.
                words.resize((words.size() + 3u) & ~size_t{3});
                m_casterStrip = {0u, table[0][0], d.constants.vuInfo, maxItop};
                if (drawn > 1u)
                {
                    m_casterStrip.top = listWindow * 1024u + static_cast<uint32_t>(words.size() / 4u);
                    m_casterStrip.info |= 0x400u | (drawn << 16);
                    words.insert(words.end(), &table[0][0], &table[0][0] + drawn * 4u);
                }
            }
            const uint32_t bytes = static_cast<uint32_t>(words.size()) * 4u;
            ring.used = listWindow + (bytes + 0x3FFFu) / 0x4000u;
            if (!bytes)
                return drawn; // nothing of them is left
            lbgpuWrite(buffer, listWindow * 0x4000u, words.data(), bytes);
            lbgpuFlush(buffer, listWindow * 0x4000u, bytes);
            g_gs.uploadBytes += bytes;
            d.vertexCount = listed * 3u;
            d.constants.vuTop = listWindow * 1024u;
        }
        else if (drawn == 1u)
        {
            d.vertexCount = table[0][1];
            d.constants.vuTop = table[0][0];
            ring.used += 1u;
        }
        else
        {
            const uint32_t tableWindow = ring.used + drawn;
            lbgpuWrite(buffer, tableWindow * 0x4000u, table, drawn * 16u);
            lbgpuFlush(buffer, tableWindow * 0x4000u, drawn * 16u);
            d.vertexCount = maxItop;
            d.constants.vuTop = tableWindow * 1024u;
            d.constants.vuInfo |= 0x400u | (drawn << 16);
            ring.used += drawn + 1u;
        }
        d.constants.gsOffset[0] = c.xyoffset.ofx / 16.0f;
        d.constants.gsOffset[1] = c.xyoffset.ofy / 16.0f - static_cast<float>(m_yOffset);
        m_box[0] = c.scissor.x0;
        m_box[1] = static_cast<int32_t>(c.scissor.y0 + m_yOffset);
        m_box[2] = c.scissor.x1 + 1;
        m_box[3] = static_cast<int32_t>(c.scissor.y1 + m_yOffset) + 1;
        m_stats.vu1Runs += drawn;
        for (uint32_t i = 0; i < drawn; ++i)
            m_stats.vu1Triangles += table[i][1] >= 2u ? table[i][1] - 2u : 0u;
        if (m_shadowState == ShadowState::Blot && drawn == 1u && count == 1u && table[0][1] == 4u && kind == 0u && g_runs[seqs[0] % kRuns].seq.load(std::memory_order_acquire) == seqs[0])
            shadowBlotRun(g_runs[seqs[0] % kRuns], st);
        m_casterKind = static_cast<int>(secondPass ? 0u : kind);
        if (m_shadowState == ShadowState::Casters && !m_shadows.empty())
            for (const uint32_t seq : {seqs[0], seqs[count - 1u]})
                if (g_runs[seq % kRuns].seq.load(std::memory_order_acquire) == seq)
                    shadowRunNear(g_runs[seq % kRuns], kind, st);
        issue(st, texture, m_textureScale, m_textureFromTarget, true, d, m_textureUp, m_textureUpWrap, m_texturePlace);
        m_casterKind = -1;
        m_casterStrip = {};
        m_casterTested = m_casterNear = 0u;
        m_box[0] = m_box[1] = INT32_MAX;
        m_box[2] = m_box[3] = INT32_MIN;
        return drawn;
    }

    bool GSRenderer::readColor(std::vector<uint32_t> &rgba)
    {
        const uint32_t bw = std::max<uint32_t>(m_mainFrame.fbw, 1u);
        close(EndFrame);
        Target *t = m_haveMain ? acquire(m_mainFrame.fbp << 5, bw, targetFormat(m_mainFrame.psm), false, m_mainHeight, nullptr) : nullptr;
        std::vector<uint8_t> bytes;
        if (!t || !refresh(*t) || !m_device.readback(*t->texture, bytes))
        {
            m_error = m_device.error();
            return false;
        }
        rgba.resize(bytes.size() / 4);
        std::memcpy(rgba.data(), bytes.data(), rgba.size() * 4);
        return true;
    }

    bool GSRenderer::readDepth(std::vector<float> &z)
    {
        const uint32_t bw = std::max<uint32_t>(m_mainFrame.fbw, 1u);
        Target *color = m_haveMain ? find(m_mainFrame.fbp << 5, bw, targetFormat(m_mainFrame.psm), false) : nullptr;
        close(EndFrame);
        Target *t = m_haveMain ? acquire(m_mainZbuf.zbp << 5, bw, m_mainZbuf.psm, true, m_mainHeight, color) : nullptr;
        std::vector<uint8_t> bytes;
        if (!t || !refresh(*t) || !m_device.readback(*t->texture, bytes))
        {
            m_error = m_device.error();
            return false;
        }
        z.resize(bytes.size() / 4);
        if (m_exact)
        {
            for (size_t i = 0; i < z.size(); ++i)
            {
                uint32_t v;
                std::memcpy(&v, bytes.data() + i * 4, 4);
                z[i] = static_cast<float>(v);
            }
            return true;
        }
        float scale, max;
        zRange(m_mainZbuf.psm, scale, max);
        std::memcpy(z.data(), bytes.data(), z.size() * 4);
        for (float &v : z)
            v /= scale;
        return true;
    }
}
