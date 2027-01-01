// Draws GS primitives the way the GS does (finding 011, level A). One source for Vulkan and Direct3D 12, compiled by
// DXC at build time (src/render/CMakeLists.txt): -spirv -fvk-invert-y for Vulkan, DXIL for Direct3D 12.
//
// Integer GS arithmetic is kept where it changes pixels: Gouraud colours truncated, texture function, fog and the
// texture filter as the port's GS computes them (its bilinear filter rounds each channel), Z rounded to the Z buffer's
// integer format. Textures are read with Load and filtered here, so REGION_CLAMP/REGION_REPEAT and the GS's texel
// rounding are exact. ps blends with fixed-function dual-source blending (the factor in the second output's alpha);
// ps_exact (exact mode) does all of the GS's pixel operations itself - alpha test with AFAIL, DATE, Z test and write,
// ((A - B) * C >> 7) + D blending, COLCLAMP, FBA, FBMSK - on 32-bit integer targets, ordered per pixel by fragment
// shader interlock (Vulkan, SPV_EXT_fragment_shader_interlock from the rasterizer-ordered views) or ROVs (Direct3D 12).
// -D GS_ROUNDING (Vulkan, PS2X_NATIVE_GS_ROUNDING=1): the rounding of PCSX2's software GS instead - a 4 bit filter
// fraction truncated at each step, Gouraud colour in 1/128 for MODULATE, one floor for fog. Without it the bytes do
// not change.
// -D GS_ANISO (Vulkan, PS2X_NATIVE_ANISOTROPY=2, 4, 8 or 16; with or without GS_ROUNDING): the bilinear filter of a 3D
// draw's 1x texture takes more taps along the long axis of the pixel's footprint. Without it the bytes do not change.
// With DrawFlag::AnisoCopy (PS2X_NATIVE_AF_COPY) the same taps read an upscaled copy's mip levels instead, with
// DrawFlag::AnisoSampler (the default) the card's own sampler does.

struct DrawConstants
{
    float2 ndcScale;
    float2 ndcOffset;
    float3 fogColor;
    float depthScale;
    uint flags;
    uint texSize;
    uint clampU;
    uint clampV;
    uint alphaRef;
    float blendFix;
    float zMax;
    uint alpha;
    uint test;
    uint fbmsk;
    uint exactFlags;
    uint vuTop;      // level B: the batch's first qword in VU memory
    uint vuInfo;     // level B: kind (0 field, 1 skinned, 2 two-pass, 3 scrolled S, T) | qwords a vertex << 4 |
                     // 1 << 9 second pass (S, T from the ST qword's z, w) | 1 << 10 instanced (vs_vu1)
    uint texScale;  // scale-native: texels per GS texel (0 or 1: a 1x texture)
    float2 gsOffset; // level B: XYOFFSET / 16 (8-byte aligned in both the DX and the Vulkan layout)
};

// Vulkan: the interlock orders the critical sections but does not make one's stores visible to the next one's loads;
// Coherent does (without it NVIDIA's GPUs read stale cache lines: blocks of wrong pixels). Direct3D 12's ROVs are
// coherent by themselves.
#if defined(__spirv__)
#define TARGET_COHERENT globallycoherent
#else
#define TARGET_COHERENT
#endif

[[vk::push_constant]] ConstantBuffer<DrawConstants> pc : register(b0);
[[vk::binding(0, 0)]] Texture2D<float4> tex : register(t0);
#ifdef GS_ANISO
#ifdef PLANTS
[[vk::binding(1, 0)]] SamplerState copySampler[5] : register(s0); // the four below and 4: bilinear, clamped, not anisotropic
#else
[[vk::binding(1, 0)]] SamplerState copySampler[4] : register(s0); // afsamp-1222: S, T: 0 repeat, 1 clamp S, 2 clamp T, 3 both (immutable: trilinear, anisotropic)
#endif
#endif
[[vk::binding(0, 1)]] TARGET_COHERENT RasterizerOrderedTexture2D<uint> frameColor : register(u1);
#ifdef ADD_BLEND
[[vk::binding(1, 1)]] RWTexture2D<uint> frameDepth : register(u2); // ps_add only reads it, and no draw of its scope writes it
#else
[[vk::binding(1, 1)]] TARGET_COHERENT RasterizerOrderedTexture2D<uint> frameDepth : register(u2);
#endif
[[vk::binding(0, 2)]] StructuredBuffer<float4> vu : register(t1);
#ifdef ADD_BLEND
[[vk::binding(0, 3)]] Texture2D<float4> texBounds : register(t2); // addearly-1225: Texture::bounds
#endif

static const uint kTme = 1u << 0;
static const uint kTcc = 1u << 1;
static const uint kFge = 1u << 4;
static const uint kLinear = 1u << 5;
static const uint kAte = 1u << 10;
static const uint kAteInvert = 1u << 14;
static const uint kFba = 1u << 15;
static const uint kBlendFix = 1u << 16;
static const uint kFst = 1u << 17;
static const uint kSwRounding = 1u << 20;
static const uint kAnisoAlpha = 1u << 29;
static const uint kHdText = 1u << 21;   // DrawFlag::HdText (PS2X_NATIVE_HD_TEXT; the GS_ANISO shaders only)
static const uint kMagCubic = 1u << 22; // DrawFlag::MagCubic (PS2X_NATIVE_TEX_FILTER=cubic; the GS_ANISO shaders only)
static const uint kAnisoCopy = 1u << 23;    // DrawFlag::AnisoCopy (PS2X_NATIVE_AF_COPY; the GS_ANISO shaders only)
static const uint kAnisoNearest = 1u << 30; // DrawFlag::AnisoNearest: the nearest level's taps only
static const uint kAnisoSampler = 1u << 31; // DrawFlag::AnisoSampler: an upscaled copy through the card's sampler
static const uint kXAbe = 1u << 0;
static const uint kXPabe = 1u << 1;
static const uint kXColClamp = 1u << 2;
static const uint kXZmsk = 1u << 3;
static const uint kXCt24 = 1u << 4;
static const uint kXPlantHard = 1u << 21; // ExactFlag::PlantHard (PS2X_NATIVE_SOFT_PLANTS; the PLANTS shaders only)
#ifdef ADD_BLEND
static const uint kXEarly = 1u << 5;  // ExactFlag::Early (ps_add only, PS2X_NATIVE_ADD_EARLY)
static const uint kXWeak = 1u << 6;   // ExactFlag::Weak
static const uint kXBounds = 1u << 7; // ExactFlag::Bounds
#endif
#ifdef ADD_LEAN
// addlean-1225 (-D ADD_LEAN with ADD_BLEND, GS_ROUNDING and GS_ANISO): ps_add for the draws leanDraw() (vk/vk_device.cpp) lets in, the haze and most glows. What they have in common
// is a constant here, so the compiled shader is a fifth as long: S/T textured with its alpha, MODULATE, bilinear, repeating both ways, no fog, a 1x texture, Early and Weak set.
// The same pixels. A change here or there needs the other one too.
DrawConstants leanConstants()
{
    DrawConstants k = pc;
    k.flags = (k.flags & ~0x009203FFu) | kTme | kTcc | kLinear;
    k.exactFlags |= kXEarly | kXWeak;
    k.texScale = 1u;
    return k;
}
static DrawConstants leanPc;
#define pc leanPc
#endif

struct VSIn
{
    [[vk::location(0)]] float3 pos : POSITION;
    [[vk::location(1)]] float4 color : COLOR;
    [[vk::location(2)]] float3 stq : TEXCOORD0;
    [[vk::location(3)]] float fog : TEXCOORD1;
};

struct PSIn
{
    float4 pos : SV_Position;
    [[vk::location(0)]] noperspective float4 color : COLOR;
    [[vk::location(1)]] noperspective float3 stq : TEXCOORD0;
    [[vk::location(2)]] noperspective float2 zfog : TEXCOORD1;
};

PSIn vs(VSIn v)
{
    PSIn o;
    // Depth comes from the pixel shader (SV_Depth), so z here only has to stay inside the clip volume.
    o.pos = float4(v.pos.xy * pc.ndcScale + pc.ndcOffset, 0.0, 1.0);
    o.color = v.color;
    o.stq = v.stq;
    o.zfog = float2(v.pos.z, v.fog);
    return o;
}

// Level B (finding 011 section 1.3): a VU1 run's batch drawn from its VU memory, the vertex computed the way the field
// renderer (2ced) or the skinned renderer (7c83) computes it - four-bone skinning, the camera matrix at 0x3F0-0x3F3
// shifted by half of w and scaled by 0x3F7, Q = 1/w, Z, fog, ST * Q, prelit colour with ambient light - drawn as a
// triangle strip of ITOP vertices. X, Y, Z, Q and fog are the VU's own bits (vu1_position.hlsli), at every scale: a mesh's
// neighbours are drawn from the CPU's vertices, which are on the 1/16 pixel grid, and with float positions here the seams
// between the two showed as rows of single dark pixels (seam-1222).
#define VP_LOAD(address) asuint(vu[address])
#include "vu1/vu1_clip.hlsli"

PSIn vs_vu1(uint vid : SV_VertexID, uint inst : SV_InstanceID)
{
    const uint kind = pc.vuInfo & 15u;
    // Level B: VU memory windows of 1024 qwords in one buffer, vuTop = top | window << 10
    // (window 0: main's layout); vuInfo bit 10: an instanced draw, instance i's {top | window << 10, ITOP} at qword
    // vuTop + i, the strip of a shorter batch ending in repeats of its last vertex (no area).
    uint top = pc.vuTop & 0x3FFu, win = (pc.vuTop >> 10) * 1024u;
    if ((pc.vuInfo & 0x400u) != 0u)
    {
        const uint4 e = asuint(vu[pc.vuTop + inst]);
        top = e.x & 0x3FFu;
        win = (e.x >> 10) * 1024u;
        vid = min(vid, max(e.y, 1u) - 1u);
    }
    const uint base = win + top + vid * ((pc.vuInfo >> 4) & 15u);
    const VpVertex v = vp_vertex(win, base, kind == 1u);
    const float q = asfloat(v.q);
    // Level B takes only batches whose vertices are all in front of the program's near plane (the planner; the
    // program's clipper recomputes fog, Z and colour at its new vertices, which the GPU cannot copy), so positions
    // are divided here and the GPU only cuts at the scissor: clipping homogeneous positions would make the GPU
    // (lavapipe at least) interpolate the noperspective inputs differently at its new vertices. Depth for clipping
    // only, the program's far plane: -w <= 0x3FE.z * w + 0x3FD.z <= w (the strip pre-pass's CLIP) as 0 <= z <= 1.
    const float2 screen = float2(int2(v.x, v.y)) / 16.0 - pc.gsOffset;
    const float clipZ = 0.5 * ((vu[win + 0x3FE].z + 1.0) + vu[win + 0x3FD].z * q);
    const float4 position = float4(screen * pc.ndcScale + pc.ndcOffset, clipZ, 1.0);
    const float4 stPair = vu[base + 1u];
    float2 st = (pc.vuInfo & 0x200u) != 0u ? stPair.zw : stPair.xy;
    if (kind == 3u)
        st += vu[win + 0x3BE].xy; // dfcc: scrolling S, T
    const int4 prelit = asint(vu[base + 2u]);
    const float4 light = vu[win + 0x3D4], scale = vu[win + 0x3FB], extra = vu[win + 0x3FC];
    float4 color;
    if (kind <= 1u || kind == 4u)
    {
        // Level B: the field (2ced, 52d6) and skinned (7c83) programs' light list with one ambient entry
        // (the planner takes no other list): prelit + 0x3D4.rgb * 0x3FC.x, capped at 255, times 0x3FB.
        color = floor(min(float4(float3(prelit.rgb) + light.rgb * extra.x, float(prelit.a)), 255.0) * scale);
    }
    else
    {
        color.rgb = floor(min(float3(prelit.rgb) + extra.rgb, 255.0) * light.rgb * scale.rgb);
        color.a = floor(float(prelit.a) * scale.a);
    }
    // Screen-linear GS values (noperspective), as the GS interpolates them.
    PSIn o;
    o.pos = position;
    o.color = color;
    o.stq = float3(st.x * q, st.y * q, q);
    o.zfog = float2(float(v.z), float(v.fog));
    return o;
}

// The colour the program gives a vertex, before it is cut to a whole number.
float4 vuLight(uint kind, uint win, uint base)
{
    const int4 prelit = asint(vu[base + 2u]);
    const float4 light = vu[win + 0x3D4], scale = vu[win + 0x3FB], extra = vu[win + 0x3FC];
    // Level B: the field (2ced, 52d6) and skinned (7c83) programs' light list with one ambient entry
    // (the planner takes no other list): prelit + 0x3D4.rgb * 0x3FC.x, capped at 255, times 0x3FB.
    if (kind <= 1u || kind == 4u)
        return min(float4(float3(prelit.rgb) + light.rgb * extra.x, float(prelit.a)), 255.0) * scale;
    return float4(min(float3(prelit.rgb) + extra.rgb, 255.0) * light.rgb * scale.rgb, float(prelit.a) * scale.a);
}

float2 vuTexture(uint kind, uint win, uint base)
{
    const float4 stPair = vu[base + 1u];
    const float2 st = (pc.vuInfo & 0x200u) != 0u ? stPair.zw : stPair.xy;
    return kind == 3u ? st + vu[win + 0x3BE].xy : st; // dfcc: scrolling S, T
}

// Level B, batches with a vertex behind the camera or outside the clip box: as vs_vu1, but a triangle list, cut the way the program's own clipper
// cuts (vu1_clip.hlsli). Each triangle has a word in the list at pc.vuTop (gs_renderer.cpp lbCutList): TOP, the triangle of the strip, the part
// of the cut one, whether it lies in the box as a whole, and the window. Only triangles that leave the box pay for the clipper.
PSIn vs_vu1_cut(uint vid : SV_VertexID)
{
    const uint kind = pc.vuInfo & 15u, stride = (pc.vuInfo >> 4) & 15u;
    const uint word = asuint(vu[pc.vuTop + vid / 12u])[(vid / 3u) & 3u];
    const uint top = word & 0x3FFu, t = (word >> 10) & 0xFFu, part = (word >> 18) & 7u, win = (word >> 24) * 1024u;
    PSIn o;
    o.pos = float4(0.0, 0.0, 0.0, 1.0); // a triangle that is not there: three times this
    o.color = 0.0;
    o.stq = float3(0.0, 0.0, 1.0);
    o.zfog = 0.0;
    const uint first = win + top;
    VpCorner c;
    if (((word >> 21) & 1u) != 0u)
    {
        const uint corner = vid % 3u; // as the strip has it: every second triangle turns the other way
        c.none = false;
        c.whole = true;
        c.vertex = t + ((t & 1u) != 0u && corner != 0u ? 3u - corner : corner);
        c.p = vp_clipSpace(win, first + c.vertex * stride, kind == 1u).p;
        c.b[0] = c.b[1] = c.b[2] = 0u;
    }
    else
        c = vp_corner(win, first, stride, kind == 1u, t, part * 3u + vid % 3u);
    if (c.none)
        return o;
    const VpVertex v = vp_screen(win, c.p[0], c.p[1], c.p[2]);
    float2 st;
    if (c.whole)
    {
        const uint base = first + c.vertex * stride;
        st = vuTexture(kind, win, base);
        o.color = floor(vuLight(kind, win, base));
    }
    else
    {
        const uint b0 = first + t * stride, b1 = b0 + stride, b2 = b1 + stride;
        const uint2 s0 = asuint(vuTexture(kind, win, b0)), s1 = asuint(vuTexture(kind, win, b1)), s2 = asuint(vuTexture(kind, win, b2));
        st = float2(asfloat(vp_blend(c, s0.x, s1.x, s2.x)), asfloat(vp_blend(c, s0.y, s1.y, s2.y)));
        const uint4 c0 = asuint(vuLight(kind, win, b0)), c1 = asuint(vuLight(kind, win, b1)), c2 = asuint(vuLight(kind, win, b2));
        for (uint i = 0u; i < 4u; ++i)
            o.color[i] = float(vp_ftoi4(vp_blend(c, c0[i], c1[i], c2[i])) >> 4);
    }
    const float q = asfloat(v.q);
    const float2 screen = float2(int2(v.x, v.y)) / 16.0 - pc.gsOffset;
    o.pos = float4(screen * pc.ndcScale + pc.ndcOffset, 0.5 * ((vu[win + 0x3FE].z + 1.0) + vu[win + 0x3FD].z * q), 1.0);
    if (!c.whole)
        o.pos.z = saturate(o.pos.z); // a corner on the near plane itself: not cut once more by the card for a rounding
    o.stq = float3(st.x * q, st.y * q, q);
    o.zfog = float2(float(v.z), float(v.fog));
    return o;
}

int wrapCoord(int c, int size, uint mode, uint region)
{
    const int lo = int(region & 0xFFFFu);
    const int hi = int(region >> 16);
    if (mode == 0u)
        return c & (size - 1);         // REPEAT
    if (mode == 1u)
        return clamp(c, 0, size - 1);  // CLAMP
    if (mode == 2u)
        return clamp(c, lo, hi);       // REGION_CLAMP
    return (c & lo) | hi;              // REGION_REPEAT
}

float4 texel(int u, int v)
{
    return round(tex.Load(int3(u, v, 0)) * 255.0);
}

// REPEAT over n texels, n not a power of two (3 texels per GS texel): c mod n, never below 0. In unsigned numbers on
// purpose: a signed % is OpSRem, whose result Vulkan leaves undefined for a negative operand. Taken as unsigned, every
// coordinate below 0 is a third of the texture off (2^32 mod 768 = 256): a wall shows another motif of its sheet.
int wrapRepeat(int c, int n)
{
    const int r = int(uint(c < 0 ? ~c : c) % uint(n)); // ~c = -c - 1
    return c < 0 ? n - 1 - r : r;
}

// scale-native: a coordinate of a texture made at s texels per GS texel (PS2X_NATIVE_RT_SCALE): the wrap modes in
// that texture's texels (REPEAT over size * s, CLAMP and REGION_CLAMP to the bounds' outer texels). REGION_REPEAT
// textures stay 1x (GSRenderer::texture).
int wrapScaled(int c, int size, uint mode, uint region, int s)
{
    const int n = size * s;
    if (mode == 0u)
        return wrapRepeat(c, n);
    if (mode == 1u)
        return clamp(c, 0, n - 1);
    return clamp(c, int(region & 0xFFFFu) * s, int(region >> 16) * s + s - 1);
}

// The texture at uv (GS texels) when it holds s texels per GS texel: nearest takes the texel under uv * s, bilinear
// filters between the scaled texels (the upscaled image, not its 1x centre samples).
float4 sampleScaled(float2 uv, int2 size, uint wms, uint wmt, int s)
{
    const float2 p = uv * float(s);
    if ((pc.flags & kLinear) == 0u)
        return texel(wrapScaled(int(floor(p.x)), size.x, wms, pc.clampU, s), wrapScaled(int(floor(p.y)), size.y, wmt, pc.clampV, s));
    const float2 q = p - 0.5;
    const float2 i0 = floor(q);
    const float2 f = q - i0;
    const int u0 = wrapScaled(int(i0.x), size.x, wms, pc.clampU, s);
    const int u1 = wrapScaled(int(i0.x) + 1, size.x, wms, pc.clampU, s);
    const int v0 = wrapScaled(int(i0.y), size.y, wmt, pc.clampV, s);
    const int v1 = wrapScaled(int(i0.y) + 1, size.y, wmt, pc.clampV, s);
    const float4 c00 = texel(u0, v0), c10 = texel(u1, v0), c01 = texel(u0, v1), c11 = texel(u1, v1);
#ifdef GS_ROUNDING
    const float2 g = floor(f * 16.0) / 16.0;
    const float4 top = floor(c00 + (c10 - c00) * g.x);
    const float4 bottom = floor(c01 + (c11 - c01) * g.x);
    return floor(top + (bottom - top) * g.y);
#else
    const float4 top = c00 + (c10 - c00) * f.x;
    const float4 bottom = c01 + (c11 - c01) * f.x;
    return floor(top + (bottom - top) * f.y + 0.5);
#endif
}

#ifdef GS_ANISO
// One tap: sampleTexture()'s bilinear filter of a 1x texture at uv (GS texels), with its rounding and wrap modes.
float4 bilinear1x(float2 uv, int2 size, uint wms, uint wmt)
{
    uv -= 0.5;
    const float2 i0 = floor(uv);
    const float2 f = uv - i0;
    const int u0 = wrapCoord(int(i0.x), size.x, wms, pc.clampU);
    const int u1 = wrapCoord(int(i0.x) + 1, size.x, wms, pc.clampU);
    const int v0 = wrapCoord(int(i0.y), size.y, wmt, pc.clampV);
    const int v1 = wrapCoord(int(i0.y) + 1, size.y, wmt, pc.clampV);
    const float4 c00 = texel(u0, v0), c10 = texel(u1, v0), c01 = texel(u0, v1), c11 = texel(u1, v1);
#ifdef GS_ROUNDING
    const float2 g = floor(f * 16.0) / 16.0;
    const float4 top = floor(c00 + (c10 - c00) * g.x);
    const float4 bottom = floor(c01 + (c11 - c01) * g.x);
    return floor(top + (bottom - top) * g.y);
#else
    const float4 top = c00 + (c10 - c00) * f.x;
    const float4 bottom = c01 + (c11 - c01) * f.x;
    return floor(top + (bottom - top) * f.y + 0.5);
#endif
}

// The footprint's axes must differ by this much for more than one tap (1 = round, or a texel and less: magnified).
static const float kAnisoMinRatio = 1.0625;

// The mean of bilinear taps along the long axis of the pixel's footprint in the texture, `limit` taps long at most (the
// ratio of the axes; the short one counts as a texel at least). S, T and Q are linear on the screen (noperspective), so
// their derivatives are exact over the triangle and, with the pixel's own Q, give the footprint exactly, also in a quad
// that reaches past the edge. Q without a change on the screen is a 2D triangle (text, HUD, a screen copy): one tap.
// The taps are a texel (or the short axis) apart; the outermost pair is weighted, so the length is the ratio and the
// result has no step where a tap is added. The alpha is the centre tap's: alpha test, blending and coverage stay.
float4 sampleAniso(float3 stq, float2 uv, int2 size, uint wms, uint wmt, uint limit, float3 dx, float3 dy)
{
    float4 centre = bilinear1x(uv, size, wms, wmt);
    const float q = abs(stq.z) > 1.0e-8 ? stq.z : 1.0;
    if (!(abs(dx.z) + abs(dy.z) > 1.0e-5 * abs(q)))
        return centre;
    const float2 st = stq.xy / q;
    const float2 jx = (dx.xy - st * dx.z) / q * float2(size), jy = (dy.xy - st * dy.z) / q * float2(size); // texels a pixel
    // The ellipse those two columns make: J J^T = (a b, b c), its eigenvalues h + e and h - e are the squared half axes.
    const float a = jx.x * jx.x + jy.x * jy.x, b = jx.x * jx.y + jy.x * jy.y, c = jx.y * jx.y + jy.y * jy.y;
    const float h = 0.5 * (a + c), d = 0.5 * (a - c), e = sqrt(d * d + b * b);
    const float minor2 = max(h - e, 1.0);
    const float ratio = sqrt((h + e) / minor2);
    if (!(ratio > kAnisoMinRatio && ratio < 1.0e6)) // not a number at a vertex behind the eye: one tap
        return centre;
    const float2 axis = normalize(d >= 0.0 ? float2(d + e, b) : float2(b, e - d)) * sqrt(minor2); // a tap's step in texels
    const float reach = 0.5 * (min(ratio, float(limit)) - 1.0); // steps on either side of the centre
    const int count = int(ceil(reach));
    const float edge = reach - float(count - 1); // the outermost pair's weight
    const bool byAlpha = (pc.flags & kAnisoAlpha) != 0u; // a transparent texel's colour does not count
    float total = byAlpha ? centre.a : 1.0;
    float3 sum = centre.rgb * total;
    for (int i = 1; i <= count; ++i)
    {
        const float4 ahead = bilinear1x(uv + axis * float(i), size, wms, wmt), behind = bilinear1x(uv - axis * float(i), size, wms, wmt);
        const float weight = i == count ? edge : 1.0;
        const float wa = byAlpha ? weight * ahead.a : weight, wb = byAlpha ? weight * behind.a : weight;
        sum += ahead.rgb * wa + behind.rgb * wb;
        total += wa + wb;
    }
    if (total > 0.0)
        centre.rgb = floor(sum / total + 0.5);
    return centre;
}

// PS2X_NATIVE_AF_COPY: the anisotropic filter of an upscaled copy (s texels per GS texel) through its mip levels, which
// the worker made by a 2x2 box from level 0 while a level holds at least one texel per GS texel: level l holds s / 2^l
// (4, 2, 1 / 3, 1.5 / 2, 1), floor(size * s / 2^l) texels across.

float4 texelLevel(int u, int v, int l)
{
    return round(tex.Load(int3(u, v, l)) * 255.0);
}

// wrapScaled() in level l, sl = s / 2^l texels per GS texel (level 0: the same coordinates).
int wrapLevel(int c, int size, uint mode, uint region, float sl)
{
    const int n = max(int(float(size) * sl), 1);
    if (mode == 0u)
        return wrapRepeat(c, n);
    if (mode == 1u)
        return clamp(c, 0, n - 1);
    return clamp(c, int(float(region & 0xFFFFu) * sl), int(ceil(float((region >> 16) + 1u) * sl)) - 1);
}

// One tap: sampleScaled()'s bilinear filter and rounding in level l (level 0: sampleScaled's result).
float4 bilinearLevel(float2 uv, int2 size, uint wms, uint wmt, float sl, int l)
{
    const float2 q = uv * sl - 0.5;
    const float2 i0 = floor(q);
    const float2 f = q - i0;
    const int u0 = wrapLevel(int(i0.x), size.x, wms, pc.clampU, sl);
    const int u1 = wrapLevel(int(i0.x) + 1, size.x, wms, pc.clampU, sl);
    const int v0 = wrapLevel(int(i0.y), size.y, wmt, pc.clampV, sl);
    const int v1 = wrapLevel(int(i0.y) + 1, size.y, wmt, pc.clampV, sl);
    const float4 c00 = texelLevel(u0, v0, l), c10 = texelLevel(u1, v0, l), c01 = texelLevel(u0, v1, l), c11 = texelLevel(u1, v1, l);
#ifdef GS_ROUNDING
    const float2 g = floor(f * 16.0) / 16.0;
    const float4 top = floor(c00 + (c10 - c00) * g.x);
    const float4 bottom = floor(c01 + (c11 - c01) * g.x);
    return floor(top + (bottom - top) * g.y);
#else
    const float4 top = c00 + (c10 - c00) * f.x;
    const float4 bottom = c01 + (c11 - c01) * f.x;
    return floor(top + (bottom - top) * f.y + 0.5);
#endif
}

// sampleAniso()'s taps in level l. h, e: the footprint ellipse in level-0 texels (half axes squared h + e, h - e), dir its
// unit long axis; the short axis counts as one texel of the level at least. Alpha: the level's centre tap.
float4 anisoLevel(float2 uv, int2 size, uint wms, uint wmt, float s, int l, float h, float e, float2 dir, uint limit)
{
    const float sl = s / exp2(float(l));
    float4 centre = bilinearLevel(uv, size, wms, wmt, sl, l);
    const float minor2 = max(h - e, exp2(2.0 * float(l)));
    const float ratio = sqrt((h + e) / minor2);
    if (!(ratio > kAnisoMinRatio && ratio < 1.0e6))
        return centre;
    const float2 axis = dir * (sqrt(minor2) / s); // a tap's step in GS texels
    const float reach = 0.5 * (min(ratio, float(limit)) - 1.0);
    const int count = int(ceil(reach));
    const float edge = reach - float(count - 1);
    const bool byAlpha = (pc.flags & kAnisoAlpha) != 0u;
    float total = byAlpha ? centre.a : 1.0;
    float3 sum = centre.rgb * total;
    for (int i = 1; i <= count; ++i)
    {
        const float4 ahead = bilinearLevel(uv + axis * float(i), size, wms, wmt, sl, l), behind = bilinearLevel(uv - axis * float(i), size, wms, wmt, sl, l);
        const float weight = i == count ? edge : 1.0;
        const float wa = byAlpha ? weight * ahead.a : weight, wb = byAlpha ? weight * behind.a : weight;
        sum += ahead.rgb * wa + behind.rgb * wb;
        total += wa + wb;
    }
    if (total > 0.0)
        centre.rgb = floor(sum / total + 0.5);
    return centre;
}

// afsamp-1222 (PS2X_NATIVE_AF_COPY=sampler): the card's own trilinear, anisotropic read of the copy. uvn, gx, gy: 0..1 over the copy, its change a pixel.
// The four samplers differ in their wrap modes only; the mode is the draw's, so one branch runs per draw.
float4 sampleCopy(float2 uvn, float2 gx, float2 gy, uint wms, uint wmt)
{
    float4 c;
    if (wms == 0u && wmt == 0u)
        c = tex.SampleGrad(copySampler[0], uvn, gx, gy);
    else if (wmt == 0u)
        c = tex.SampleGrad(copySampler[1], uvn, gx, gy);
    else if (wms == 0u)
        c = tex.SampleGrad(copySampler[2], uvn, gx, gy);
    else
        c = tex.SampleGrad(copySampler[3], uvn, gx, gy);
    return floor(c * 255.0 + 0.5);
}

// The same samplers at one level: trilinear, no footprint.
float4 sampleCopyAt(float2 uvn, float level, uint wms, uint wmt)
{
    float4 c;
    if (wms == 0u && wmt == 0u)
        c = tex.SampleLevel(copySampler[0], uvn, level);
    else if (wmt == 0u)
        c = tex.SampleLevel(copySampler[1], uvn, level);
    else if (wms == 0u)
        c = tex.SampleLevel(copySampler[2], uvn, level);
    else
        c = tex.SampleLevel(copySampler[3], uvn, level);
    return floor(c * 255.0 + 0.5);
}

// reads-1222: a pixel no larger than a texel of the copy (magnified) reads level 0 through the card too, one read for the four by hand. The card
// blends in steps of 1/256 texel without truncating; sampleScaled() with the GS's own rounding (the default) blends in steps of 1/16 and truncates,
// so a colour comes out up to about 1 of 255 brighter here, more on hard texel edges.
float4 sampleCopyHw(float3 stq, float2 uv, int2 size, uint wms, uint wmt, int si)
{
    const float3 dx = ddx(stq), dy = ddy(stq);
    const float q = abs(stq.z) > 1.0e-8 ? stq.z : 1.0;
    if (!(abs(dx.z) + abs(dy.z) > 1.0e-5 * abs(q)))
        return sampleScaled(uv, size, wms, wmt, si);
    const float2 st = stq.xy / q;
    const float2 gx = (dx.xy - st * dx.z) / q, gy = (dy.xy - st * dy.z) / q; // S, T a pixel: 1 = the whole texture
    const float2 texels = float2(size) * float(si);
    const float2 jx = gx * texels, jy = gy * texels;
    const float a = jx.x * jx.x + jy.x * jy.x, b = jx.x * jx.y + jy.x * jy.y, c = jx.y * jx.y + jy.y * jy.y;
    const float h = 0.5 * (a + c), d = 0.5 * (a - c), e = sqrt(d * d + b * b); // the footprint's half axes squared: h + e, h - e
    if (h + e <= kAnisoMinRatio * kAnisoMinRatio)
        return sampleCopyAt(uv / float2(size), 0.0, wms, wmt);
    if (!(h + e < 1.0e12)) // also no number
        return sampleScaled(uv, size, wms, wmt, si);
    float4 r = sampleCopy(uv / float2(size), gx, gy, wms, wmt);
    // The alpha decides what is seen and is not the same everywhere: the centre's, of the two levels around the footprint's short axis, never averaged
    // along the footprint (as sampleAnisoScaled() takes it). Alpha test and blending keep their edges.
    if ((pc.flags & kAnisoAlpha) != 0u)
        r.a = sampleCopyAt(uv / float2(size), 0.5 * log2(max(h - e, 1.0)), wms, wmt).a;
    return r;
}

// The level is log2 of the footprint's short axis in level-0 texels (clamped to the levels there are): the taps stay
// about a texel of their level apart, so a far floor reads the smaller levels instead of skipping texels of level 0.
// Default: the two levels around it blended; AnisoNearest: the nearest one. A magnified pixel is sampleScaled's tap.
float4 sampleAnisoScaled(float3 stq, float2 uv, int2 size, uint wms, uint wmt, int si, uint limit)
{
    const float3 dx = ddx(stq), dy = ddy(stq);
    const float q = abs(stq.z) > 1.0e-8 ? stq.z : 1.0;
    if (!(abs(dx.z) + abs(dy.z) > 1.0e-5 * abs(q)))
        return sampleScaled(uv, size, wms, wmt, si);
    const float s = float(si);
    const float2 st = stq.xy / q;
    const float2 texels = float2(size) * s;
    const float2 jx = (dx.xy - st * dx.z) / q * texels, jy = (dy.xy - st * dy.z) / q * texels; // level-0 texels a pixel
    const float a = jx.x * jx.x + jy.x * jy.x, b = jx.x * jx.y + jy.x * jy.y, c = jx.y * jx.y + jy.y * jy.y;
    const float h = 0.5 * (a + c), d = 0.5 * (a - c), e = sqrt(d * d + b * b);
    const float2 dir = normalize(d >= 0.0 ? float2(d + e, b) : float2(b, e - d)); // used only when the axes differ (e > 0)
    uint w0, h0, levels;
    tex.GetDimensions(0, w0, h0, levels);
    const float last = float(max(levels, 1u) - 1u);
    // Limit 1: no taps along the long axis, so the level follows it (as a plain trilinear read: no aliasing on a far floor).
    const float lambda = clamp(0.5 * log2(max(limit == 1u ? h + e : h - e, 1.0)), 0.0, last);
    if ((pc.flags & kAnisoNearest) != 0u)
        return anisoLevel(uv, size, wms, wmt, s, int(lambda + 0.5), h, e, dir, limit);
    const int l = int(lambda);
    const float t = lambda - float(l);
    const float4 lo = anisoLevel(uv, size, wms, wmt, s, l, h, e, dir, limit);
    if (!(t > 0.0) || float(l) >= last)
        return lo;
    const float4 hi = anisoLevel(uv, size, wms, wmt, s, l + 1, h, e, dir, limit);
    return floor(lerp(lo, hi, t) + 0.5);
}
#endif

#ifdef GS_ANISO
// HD text: a 2D alpha-edged draw magnified at a scale above 1. The alpha is re-thresholded at half the 4 taps' largest
// alpha over one output pixel (the bilinear alpha as a distance), so the glyph's contour is sharp at every scale; the
// colour on the edge is the taps' alpha-weighted mean (a transparent texel's colour does not show). Flat footprints, soft
// ramps (the 4 taps within half their largest alpha) and faint ones (below a quarter of 128) keep the draw's own sample. dx, dy: uv per output pixel.
float4 sampleHdText(float2 uv, int2 size, uint wms, uint wmt, float2 dx, float2 dy)
{
    const float2 q = uv - 0.5;
    const float2 i0 = floor(q);
    const float2 f = q - i0;
    const int u0 = wrapCoord(int(i0.x), size.x, wms, pc.clampU);
    const int u1 = wrapCoord(int(i0.x) + 1, size.x, wms, pc.clampU);
    const int v0 = wrapCoord(int(i0.y), size.y, wmt, pc.clampV);
    const int v1 = wrapCoord(int(i0.y) + 1, size.y, wmt, pc.clampV);
    const float4 c00 = texel(u0, v0), c10 = texel(u1, v0), c01 = texel(u0, v1), c11 = texel(u1, v1);
    const float hi = max(max(c00.a, c10.a), max(c01.a, c11.a));
    const float lo = min(min(c00.a, c10.a), min(c01.a, c11.a));
    if (hi - lo < 0.5 * hi || hi < 32.0) // no edge, a soft ramp (smoke, glow: left as it is) or faint
#ifdef ADD_LEAN // bilinear1x() of the four texels above
    {
        const float2 g = floor(f * 16.0) / 16.0;
        const float4 top = floor(c00 + (c10 - c00) * g.x);
        const float4 bottom = floor(c01 + (c11 - c01) * g.x);
        return floor(top + (bottom - top) * g.y);
    }
#else
        return (pc.flags & kLinear) != 0u ? bilinear1x(uv, size, wms, wmt)
                                          : texel(wrapCoord(int(uv.x), size.x, wms, pc.clampU), wrapCoord(int(uv.y), size.y, wmt, pc.clampV));
#endif
    const float w00 = (1.0 - f.x) * (1.0 - f.y), w10 = f.x * (1.0 - f.y), w01 = (1.0 - f.x) * f.y, w11 = f.x * f.y;
    const float a = c00.a * w00 + c10.a * w10 + c01.a * w01 + c11.a * w11;
    // the bilinear alpha's gradient in texels, times the pixel's footprint: its change over one output pixel (fwidth)
    const float2 g = float2((c10.a - c00.a) * (1.0 - f.y) + (c11.a - c01.a) * f.y, (c01.a - c00.a) * (1.0 - f.x) + (c11.a - c10.a) * f.x);
    const float w = max(0.5 * (abs(dot(g, dx)) + abs(dot(g, dy))), 1.0);
    const float t = 0.5 * hi;
    float4 r;
    r.a = hi * smoothstep(t - w, t + w, a);
    r.rgb = a > 0.0 ? (c00.rgb * (c00.a * w00) + c10.rgb * (c10.a * w10) + c01.rgb * (c01.a * w01) + c11.rgb * (c11.a * w11)) / a : c00.rgb;
    return floor(r + 0.5);
}

float4 catmullRom(float t)
{
    return float4(t * (-0.5 + t * (1.0 - 0.5 * t)), 1.0 + t * t * (-2.5 + 1.5 * t), t * (0.5 + t * (2.0 - 1.5 * t)), t * t * (-0.5 + 0.5 * t));
}

// Magnified texture: Catmull-Rom over 4x4 texels, clamped to the 4 centre texels' range (no ringing, alpha in range).
float4 sampleCubic(float2 uv, int2 size, uint wms, uint wmt)
{
    const float2 q = uv - 0.5;
    const float2 i0 = floor(q);
    const float2 f = q - i0;
    const float4 wx = catmullRom(f.x), wy = catmullRom(f.y);
    int us[4], vs[4];
    [unroll] for (int k = 0; k < 4; ++k)
    {
        us[k] = wrapCoord(int(i0.x) + k - 1, size.x, wms, pc.clampU);
        vs[k] = wrapCoord(int(i0.y) + k - 1, size.y, wmt, pc.clampV);
    }
    float4 sum = 0.0, lo = 1.0e9, hi = -1.0e9;
    [unroll] for (int j = 0; j < 4; ++j)
        [unroll] for (int i = 0; i < 4; ++i)
        {
            const float4 c = texel(us[i], vs[j]);
            sum += c * (wx[i] * wy[j]);
            if (i == 1 || i == 2)
                if (j == 1 || j == 2)
                {
                    lo = min(lo, c);
                    hi = max(hi, c);
                }
        }
    return floor(clamp(sum, lo, hi) + 0.5);
}
#endif

#ifdef PLANTS // with GS_ANISO, shaders of their own: compiled into the shared ones it made every other draw dearer
// PS2X_NATIVE_SOFT_PLANTS: a cut-out picture (leaves, grass, stones: alpha 0 or opaque) the game draws without a filter. The contour is where the
// filtered alpha passes half: Catmull-Rom, and where the edge has a direction a filter long along it and narrow across it, so stalks are straight
// and keep their width. The colour is the mean of the opaque texels only. Partly transparent texels keep their filtered alpha.
float4 samplePlant(float2 uv, int2 size, uint wms, uint wmt)
{
    const float d = max(length(ddx(uv)), length(ddy(uv))); // texels per output pixel
    const int2 at = int2(wrapCoord(int(floor(uv.x)), size.x, wms, pc.clampU), wrapCoord(int(floor(uv.y)), size.y, wmt, pc.clampV));
    [branch] if (d >= 1.0)
        return texel(at.x, at.y);
    const float2 i0 = floor(uv - 0.5);
    const float2 f = uv - 0.5 - i0;
    const int2 tile = int2(floor(uv / float2(size))) * size; // never past the picture's own border: no texel of its other end
    // The 6x6 texels round the point. Most lie in one piece in the texture: their alpha comes four at a time. x, y: -2..3 from i0.
    int us[6], vs[6];
    [unroll] for (int k = 0; k < 6; ++k)
    {
        us[k] = wrapCoord(clamp(int(i0.x) + k - 2, tile.x, tile.x + size.x - 1), size.x, wms, pc.clampU);
        vs[k] = wrapCoord(clamp(int(i0.y) + k - 2, tile.y, tile.y + size.y - 1), size.y, wmt, pc.clampV);
    }
    const bool whole = us[5] - us[0] == 5 && vs[5] - vs[0] == 5 && wms != 3u && wmt != 3u; // REGION_REPEAT can skip inside
    float2 inv;
    tex.GetDimensions(inv.x, inv.y);
    inv = 1.0 / inv;
    const float2 base = float2(us[0], vs[0]) + 1.0; // the corner between the first four texels
    float A[36];
#define PLANT_FOUR(X, Y) { const float4 q = round(tex.GatherAlpha(copySampler[4], (base + float2(X, Y)) * inv) * 255.0); \
        A[(Y) * 6 + (X)] = q.w; A[(Y) * 6 + (X) + 1] = q.z; A[(Y) * 6 + (X) + 6] = q.x; A[(Y) * 6 + (X) + 7] = q.y; }
    [branch] if (whole)
    {
        PLANT_FOUR(1, 1) PLANT_FOUR(3, 1) PLANT_FOUR(1, 3) PLANT_FOUR(3, 3)
    }
    else
    {
        [unroll] for (int y = 1; y < 5; ++y)
            [unroll] for (int x = 1; x < 5; ++x)
                A[y * 6 + x] = texel(us[x], vs[y]).a;
    }
    float lo = A[7], hi = A[7];
    [unroll] for (int m = 1; m < 16; ++m)
    {
        lo = min(lo, A[7 + (m >> 2) * 6 + (m & 3)]);
        hi = max(hi, A[7 + (m >> 2) * 6 + (m & 3)]);
    }
    [branch] if (hi == 0.0) // clear all round: a third of the pixels
        return float4(texel(at.x, at.y).rgb, 0.0);
    const float4 wx = catmullRom(f.x), wy = catmullRom(f.y);
    const float4 bx = float4(0.0, 1.0 - f.x, f.x, 0.0), by = float4(0.0, 1.0 - f.y, f.y, 0.0);
    const float full = hi > 140.0 ? hi : 128.0; // opaque
    float a = 0.0, partly = 0.0, weight = 0.0;
    [unroll] for (int y0 = 0; y0 < 4; ++y0)
        [unroll] for (int x0 = 0; x0 < 4; ++x0)
        {
            const float w = wx[x0] * wy[y0], c = A[y0 * 6 + x0 + 7];
            a += c * w;
            partly += c > 0.5 && c < 116.0 ? abs(w) : 0.0;
        }
    float cut = a;
    float3 rgb = 0.0;
    [branch] if (lo == hi && whole) // one alpha all round, mostly opaque: another third. The sum of the 16 below from 4 reads and 4 filtered ones
    {
        [unroll] for (int k0 = 0; k0 < 4; ++k0)
        {
            const int kx = k0 & 1, ky = k0 >> 1;
            rgb += texel(us[2 + kx], vs[2 + ky]).rgb * (bx[1 + kx] * by[1 + ky]);
            rgb += tex.SampleLevel(copySampler[4], (base + float2(1 + 2 * kx, 1 + 2 * ky)) * inv, 0.0).rgb * (255.0 * 4.0 * 0.002);
        }
        weight = 1.0 + 16.0 * 0.002;
    }
    else
    {
        [unroll] for (int y = 0; y < 4; ++y)
            [unroll] for (int x = 0; x < 4; ++x)
            {
                const float b = (bx[x] * by[y] + 0.002) * A[y * 6 + x + 7];
                rgb += texel(us[x + 1], vs[y + 1]).rgb * b;
                weight += b;
            }
    }
    [branch] if (lo != hi)
    {
        [branch] if (whole)
        {
            PLANT_FOUR(0, 0) PLANT_FOUR(2, 0) PLANT_FOUR(4, 0) PLANT_FOUR(0, 2) PLANT_FOUR(4, 2) PLANT_FOUR(0, 4) PLANT_FOUR(2, 4) PLANT_FOUR(4, 4)
        }
        else
        {
            [unroll] for (int y = 0; y < 6; ++y)
                [unroll] for (int x = 0; x < 6; ++x)
                    if (x == 0 || x == 5 || y == 0 || y == 5)
                        A[y * 6 + x] = texel(us[x], vs[y]).a;
        }
        float ex[6], ey[6], gx1[6], gy1[6]; // both round weights are products of a column's and a row's
        [unroll] for (int k1 = 0; k1 < 6; ++k1)
        {
            const float2 o = float(k1 - 2) - f, oo = o * o;
            ex[k1] = exp(-0.4 * oo.x); ey[k1] = exp(-0.4 * oo.y);
            gx1[k1] = exp(-0.35 * oo.x); gy1[k1] = exp(-0.35 * oo.y);
        }
        float3 J = 0.0; // the edge's direction: the structure of the alpha round the point
        [unroll] for (int y1 = 1; y1 < 5; ++y1)
            [unroll] for (int x1 = 1; x1 < 5; ++x1)
            {
                const float gx = (A[y1 * 6 + x1 + 1] - A[y1 * 6 + x1 - 1]) / full, gy = (A[y1 * 6 + 6 + x1] - A[y1 * 6 - 6 + x1]) / full;
                J += (ex[x1] * ey[y1]) * float3(gx * gx, gx * gy, gy * gy);
            }
        const float2 dj = float2(J.x - J.z, 2.0 * J.y);
        const float len = length(dj), along = len / max(J.x + J.z, 1.0e-3); // 1: one direction, 0: none
        [branch] if (along > 0.25)
        {
            const float2 cs = len > 1.0e-4 ? dj / len : float2(1.0, 0.0);          // twice the angle of the normal
            const float2 n = normalize(float2(1.0 + cs.x, cs.y) + float2(1.0e-4, cs.x < -0.999 ? 1.0 : 0.0));
            float da = 0.0, dw = 0.0, near = 0.0, nw = 0.0;
            // exp(-across^2 / 0.3 - down^2 / 4.5) = exp(-(p x^2 + 2 q x y + r y^2)): a product of a column's, a row's and (x y)'s part
            const float p = n.x * n.x / 0.3 + n.y * n.y / 4.5, r = n.y * n.y / 0.3 + n.x * n.x / 4.5, q = n.x * n.y * (1.0 / 0.3 - 1.0 / 4.5);
            [unroll] for (int y2 = 0; y2 < 6; ++y2)
                [unroll] for (int x2 = 0; x2 < 6; ++x2)
                {
                    const float2 o = float2(x2 - 2, y2 - 2) - f;
                    const float w = exp(-(p * o.x * o.x + 2.0 * q * o.x * o.y + r * o.y * o.y)), g = gx1[x2] * gy1[y2];
                    da += A[y2 * 6 + x2] * w;
                    dw += w;
                    near += A[y2 * 6 + x2] * g;
                    nw += g;
                }
            // A stalk one texel wide on a slant fills less than half of the filter: it passes earlier, so it does not break up.
            const float thin = 1.0 - smoothstep(0.24, 0.46, near / (nw * full));
            cut = lerp(a, da / dw + 0.156 * full * thin, smoothstep(0.25, 0.6, along));
        }
    }
    // A draw that writes Z hides what comes later behind a half covered pixel (a dark rim): whole pixels only there.
    const float edge = (cut - 0.5 * full) / (max(d, 0.02) * full); // the alpha rises over about one texel
    const float far = saturate((d - 0.75) * 4.0), part = saturate(partly * 4.0); // far: back to the plain texel where the picture gets smaller
    float4 plain = 0.0;
    [branch] if (far > 0.0)
        plain = texel(at.x, at.y);
    float shape = lerp(saturate(edge + 0.5) * full, plain.a, far);
    if ((pc.exactFlags & kXPlantHard) != 0u)
        shape = lerp(edge >= 0.0 ? 1.0 : 0.0, plain.a >= 0.5 * full ? 1.0 : 0.0, far) >= 0.5 ? full : 0.0;
    float4 r;
    r.a = floor(lerp(shape, lerp(clamp(a, lo, hi), plain.a, far), part) + 0.5);
    r.rgb = rgb / weight;
    r.rgb = floor(lerp(r.rgb, plain.a > 0.0 ? plain.rgb : r.rgb, far) + 0.5); // a clear texel's colour (black) stays out
    return r;
}
#undef PLANT_FOUR
#endif

// RGBA 0-255 of the texture at the pixel's S/T/Q (or U/V), as the port's GS samples it.
float4 sampleTexture(float3 stq)
{
    const int2 size = int2(pc.texSize & 0xFFFFu, pc.texSize >> 16);
#ifdef ADD_LEAN
    const uint wms = 0u, wmt = 0u;
#else
    const uint wms = (pc.flags >> 6) & 3u;
    const uint wmt = (pc.flags >> 8) & 3u;
#endif
    float2 uv;
    if (pc.flags & kFst)
        uv = floor(stq.xy) / 16.0;  // U/V: 1/16 texel, interpolated and truncated like the GS's
    else
    {
        const float q = abs(stq.z) > 1.0e-8 ? stq.z : 1.0;
        uv = stq.xy * (1.0 / q) * float2(size);
    }
#ifdef PLANTS // the device takes this shader for the draws with ExactFlag::Plant only
    return samplePlant(uv, size, wms, wmt);
#else
    if (pc.texScale > 1u)
    {
#ifdef GS_ANISO
        // PS2X_NATIVE_AF_COPY: a bilinear 3D draw's anisotropic taps in the copy's levels (per draw: uniform control flow).
        // Limit 1 (pack replacements, the default): no taps, one bilinear read at the footprint's level.
        const uint copyLimit = (pc.flags >> 24) & 31u;
        if ((pc.flags & (kAnisoCopy | kLinear)) == (kAnisoCopy | kLinear) && copyLimit != 0u)
        {
            if ((pc.flags & kAnisoSampler) != 0u)
                return sampleCopyHw(stq, uv, size, wms, wmt, int(pc.texScale));
            return sampleAnisoScaled(stq, uv, size, wms, wmt, int(pc.texScale), copyLimit);
        }
#endif
        return sampleScaled(uv, size, wms, wmt, int(pc.texScale));
    }
#ifdef GS_ANISO
    const uint limit = (pc.flags >> 24) & 31u; // DrawFlag::AnisoShift: 0 on a draw that is not filtered
    // sampleAniso's gradients: taken here, before the magnified pixels of a 2x2 block leave through the cubic filter below.
    float3 stqDx = 0.0, stqDy = 0.0;
    if (limit > 1u)
    {
        stqDx = ddx(stq);
        stqDy = ddy(stq);
    }
    if (pc.flags & (kHdText | kMagCubic)) // per draw: the derivatives below are taken in uniform control flow
    {
        const float2 dx = ddx(uv), dy = ddy(uv);
        const float d = max(length(dx), length(dy)); // texels per output pixel
        if ((pc.flags & kHdText) != 0u && d < 0.75)
            return sampleHdText(uv, size, wms, wmt, dx, dy);
        if ((pc.flags & kMagCubic) != 0u && d < 1.0)
        {
            const float4 cubic = sampleCubic(uv, size, wms, wmt);
            return d <= 0.75 ? cubic : floor(lerp(cubic, bilinear1x(uv, size, wms, wmt), (d - 0.75) * 4.0) + 0.5);
        }
    }
#endif
    if ((pc.flags & kLinear) == 0u)
        return texel(wrapCoord(int(uv.x), size.x, wms, pc.clampU), wrapCoord(int(uv.y), size.y, wmt, pc.clampV));
#ifdef GS_ANISO
    if (limit > 1u)
        return sampleAniso(stq, uv, size, wms, wmt, limit, stqDx, stqDy);
#endif
    uv -= 0.5;
    const float2 i0 = floor(uv);
    const float2 f = uv - i0;
    const int u0 = wrapCoord(int(i0.x), size.x, wms, pc.clampU);
    const int u1 = wrapCoord(int(i0.x) + 1, size.x, wms, pc.clampU);
    const int v0 = wrapCoord(int(i0.y), size.y, wmt, pc.clampV);
    const int v1 = wrapCoord(int(i0.y) + 1, size.y, wmt, pc.clampV);
    const float4 c00 = texel(u0, v0), c10 = texel(u1, v0), c01 = texel(u0, v1), c11 = texel(u1, v1);
#ifdef GS_ROUNDING
    const float2 g = floor(f * 16.0) / 16.0;
    const float4 top = floor(c00 + (c10 - c00) * g.x);
    const float4 bottom = floor(c01 + (c11 - c01) * g.x);
    return floor(top + (bottom - top) * g.y);
#else
    const float4 top = c00 + (c10 - c00) * f.x;
    const float4 bottom = c01 + (c11 - c01) * f.x;
    return floor(top + (bottom - top) * f.y + 0.5);
#endif
#endif // PLANTS
}

bool alphaPasses(float a)
{
    const uint atst = (pc.flags >> 11) & 7u;
    const float aref = float(pc.alphaRef);
    switch (atst)
    {
    case 0u: return false;
    case 1u: return true;
    case 2u: return a < aref;
    case 3u: return a <= aref;
    case 4u: return a == aref;
    case 5u: return a >= aref;
    case 6u: return a > aref;
    default: return a != aref;
    }
}

struct PSOut
{
    [[vk::location(0), vk::index(0)]] float4 color : SV_Target0;
    [[vk::location(0), vk::index(1)]] float4 blend : SV_Target1;
    float depth : SV_Depth;
};

// The pixel's colour before the alpha test: Gouraud colour, texture function and fog (0-255 integers in floats).
#ifdef OWN_PIXEL
float4 shade(PSIn i, float4 own) // own: the frame buffer's pixel, which is the texel (GSRenderer::ownPixel)
#else
float4 shade(PSIn i)
#endif
{
    // Gouraud: truncated like the GS's. The port's software GS sums barycentric weights in float, so a colour or fog
    // value that is an integer at every vertex often lands just below it and truncates one lower; kSwRounding does the
    // same, for comparisons with it (the GS itself interpolates in fixed point).
    const float sw = (pc.flags & kSwRounding) != 0u ? 1.0 / 512.0 : 0.0;
    float4 c = floor(max(i.color - sw, 0.0));
    if (pc.flags & kTme)
    {
#ifdef OWN_PIXEL
        const float4 t = own;
#else
        const float4 t = sampleTexture(i.stq);
#endif
#ifdef ADD_LEAN
        const uint tfx = 0u;
#else
        const uint tfx = (pc.flags >> 2) & 3u;
#endif
        const bool tcc = (pc.flags & kTcc) != 0u;
        if (tfx == 0u)      // MODULATE
        {
#ifdef GS_ROUNDING
            const float4 cf = floor(max(i.color, 0.0) * 128.0) / 128.0;
            c.rgb = min(floor(t.rgb * cf.rgb / 128.0), 255.0);
            c.a = tcc ? min(floor(t.a * cf.a / 128.0), 255.0) : c.a;
#else
            c.rgb = min(floor(t.rgb * c.rgb / 128.0), 255.0);
            c.a = tcc ? min(floor(t.a * c.a / 128.0), 255.0) : c.a;
#endif
        }
        else if (tfx == 1u) // DECAL
        {
            c.rgb = t.rgb;
            c.a = tcc ? t.a : c.a;
        }
        else                // HIGHLIGHT, HIGHLIGHT2
        {
            c.rgb = min(floor(t.rgb * c.rgb / 128.0) + c.a, 255.0);
            c.a = tcc ? (tfx == 2u ? min(t.a + c.a, 255.0) : t.a) : c.a;
        }
    }
    if (pc.flags & kFge)
    {
        const float f = clamp(floor(max(i.zfog.y - sw, 0.0)), 0.0, 255.0);
#ifdef GS_ROUNDING
        c.rgb = pc.fogColor + floor((c.rgb - pc.fogColor) * f / 256.0);
#else
        c.rgb = floor(f * c.rgb / 256.0) + floor((255.0 - f) * pc.fogColor / 256.0);
#endif
    }
    return c;
}

#ifndef OWN_PIXEL
PSOut ps(PSIn i)
{
    const float4 c = shade(i);
    if (pc.flags & kAte)
    {
        bool pass = alphaPasses(c.a);
        if (pc.flags & kAteInvert)
            pass = !pass;
        if (!pass)
            discard;
    }
    // The GS floors ((A - B) * C >> 7) + D, fixed-function blending rounds to nearest: the source term is lowered by
    // just under half a step, so the rounded result is the floored one (exact while the result stays in 0-255 and
    // the blend unit keeps more than 8 bits).
    const float factor = (pc.flags & kBlendFix) ? pc.blendFix : c.a / 128.0;
    const uint bias = (pc.flags >> 18) & 3u;
    float3 rgb = c.rgb;
    if (bias == 1u && factor > 0.0)
        rgb -= 0.49 / factor;
    else if (bias == 2u)
        rgb -= 0.49;
    else if (bias == 3u && factor < 1.0)
        rgb -= 0.49 / (1.0 - factor);
    PSOut o;
    const float stored = (pc.flags & kFba) != 0u && c.a < 128.0 ? c.a + 128.0 : c.a; // FBA sets bit 7
    o.color = float4(rgb, stored) / 255.0;
    o.blend = float4(0.0, 0.0, 0.0, factor);
    o.depth = min(floor(i.zfog.x + 0.5), pc.zMax) * pc.depthScale;
    return o;
}
#endif

bool alphaTest(uint a, uint test)
{
    if ((test & 1u) == 0u)
        return true;
    const uint aref = (test >> 4) & 0xFFu;
    switch ((test >> 1) & 7u)
    {
    case 0u: return false;
    case 1u: return true;
    case 2u: return a < aref;
    case 3u: return a <= aref;
    case 4u: return a == aref;
    case 5u: return a >= aref;
    case 6u: return a > aref;
    default: return a != aref;
    }
}

#ifdef ADD_BLEND
// ps_exact for draws that only add (Cs * As >> 7) + Cd, clamped, to the colour and write neither alpha nor Z (GSRenderer::addsOnly): the order of such
// draws does not matter and the card's own blending gives the same integers (n / 255 + m / 255 on 8 bits, clamped at 1), so there is no interlock.
// A pixel that adds nothing ends here.
bool hiddenByDepth(PSIn i)
{
    const uint test = pc.test;
    if (((test >> 16) & 1u) == 0u)
        return false;
    const uint ztst = (test >> 17) & 3u;
    const uint z = uint(min(floor(i.zfog.x + 0.5), pc.zMax));
    const uint stored = frameDepth[uint2(i.pos.xy)];
    return ztst == 0u || (ztst >= 2u && (ztst == 2u ? z < stored : z <= stored));
}

// addearly-1225: true only where (Cs * As) >> 7 is 0 for certain, without reading the texture. MODULATE: Cs <= Ct * Cv / 128, As <= At * Av / 128, so
// Ct * At * Cv * Av < 2^21 is enough. Ct * At: the largest colour times the largest alpha (each on its own: a filter mixes texels) of the texels this
// pixel can read. Every filter gives a mean of the texels it reads or stays within their range, and below 0.75 texels a pixel none of them reads farther
// than 2 texels from the pixel's own; Texture::bounds has the product within 2 texels of each of its cells. Without it (or minified): 255 * 255.
bool tooWeak(PSIn i)
{
    const float2 c = ceil(float2(max(i.color.r, max(i.color.g, i.color.b)), i.color.a));
    const uint2 v = uint2(min(c, 256.0));
    uint most = 255u * 255u;
    if ((pc.exactFlags & kXBounds) != 0u)
    {
        const int2 size = int2(pc.texSize & 0xFFFFu, pc.texSize >> 16);
        const float2 uv = (pc.flags & kFst) != 0u ? floor(i.stq.xy) / 16.0 : i.stq.xy * (1.0 / (abs(i.stq.z) > 1.0e-8 ? i.stq.z : 1.0)) * float2(size); // as sampleTexture
        const float2 step = abs(ddx(uv)) + abs(ddy(uv));
        const float turn = (pc.flags & kFst) != 0u ? 0.0 : abs(ddx(i.stq.z)) + abs(ddy(i.stq.z)); // the filters take the gradients at the pixel's own Q
        const int2 at = int2(floor(uv));
        const int2 t = int2(wrapCoord(at.x, size.x, (pc.flags >> 6) & 3u, pc.clampU), wrapCoord(at.y, size.y, (pc.flags >> 8) & 3u, pc.clampV));
        const float2 b = texBounds.Load(int3(t.x >> ((pc.exactFlags >> 10) & 15u), t.y >> ((pc.exactFlags >> 14) & 15u), 0)).rg;
        if (step.x <= 0.75 && step.y <= 0.75 && turn * 4.0 <= abs(i.stq.z) + ((pc.flags & kFst) != 0u ? 1.0 : 0.0)) // false for NaN
            most = uint(b.x * 255.0 + 0.5) * 256u + uint(b.y * 255.0 + 0.5);
    }
    return c.x <= 256.0 && c.y <= 256.0 && v.x * v.y * most < (1u << 21); // a VU light above 255 is not cut before the texture
}

float4 ps_add(PSIn i) : SV_Target0
{
#ifdef ADD_LEAN
    leanPc = leanConstants();
    const bool early = true;
    const bool hidden = hiddenByDepth(i); // Z is read once
#define HIDDEN hidden
#else
    const bool early = (pc.exactFlags & kXEarly) != 0u;
#define HIDDEN hiddenByDepth(i)
#endif
    if (early)
    {
        // Only where all four pixels of the 2x2 block end: the others' texture gradients are taken from it.
        bool ends = HIDDEN;
        if ((pc.exactFlags & kXWeak) != 0u) // the same for the whole draw: tooWeak takes gradients
        {
            const bool weak = tooWeak(i);
            ends = ends || weak;
        }
        float left = ends ? 0.0 : 1.0;
        left += abs(ddx_fine(left));
        left += abs(ddy_fine(left));
        [branch] if (left == 0.0)
        {
            discard;
            return float4(0.0, 0.0, 0.0, 0.0);
        }
    }
    const uint4 c = uint4(shade(i));
    const uint test = pc.test;
    const uint3 add = min((c.rgb * c.a) >> 7, 255u);
    bool pass = (add.r | add.g | add.b) != 0u && (((test >> 12) & 1u) != 0u || alphaTest(c.a, test)); // AFAIL 1 and 3: a failing pixel writes the same colour, and Z and alpha are masked
    if (pass && HIDDEN)
        pass = false;
    if (!pass)
        discard;
    return float4(float3(add) / 255.0, 0.0);
}
#else
int3 blendInput(uint sel, int3 cs, int3 cd)
{
    return sel == 0u ? cs : (sel == 1u ? cd : int3(0, 0, 0));
}

// Exact mode: the port's GS pixel pipeline (gs_cpu_raster_inline.h ShadePixel) on the frame buffer pixel and Z value of
// this sample, inside the interlock's critical section. No early return: DXC begins the interlock before the first
// access to a rasterizer-ordered view and ends it after the last, and a return before them got "end, begin" (an
// unbalanced interlock: undefined, wrong pixels or a hang on a GPU). So one path: each target read once, then written
// once (its own value again where the GS writes nothing), the interlock begun and ended once in every invocation.
#ifdef OWN_PIXEL
// ps_exact for a draw whose texture is the frame buffer itself, read at the very pixel it writes: the texel is that pixel, so nothing is copied and draws of this
// kind go on one after the other in one scope (the interlock orders them). Bits 8-9 of exactFlags: how often more the same primitives come (all in this one draw).
void ps_exact(PSIn i)
{
    const uint test = pc.test;
    const uint xf = pc.exactFlags;
    const uint2 p = uint2(i.pos.xy);
    const uint z = uint(min(floor(i.zfog.x + 0.5), pc.zMax));
    uint dst = frameColor[p];
    uint stored = frameDepth[p];
    const uint more = (xf >> 8) & 3u;
    [loop] for (uint n = 0u; n <= more; ++n)
    {
        const uint4 c = uint4(shade(i, float4(dst & 0xFFu, (dst >> 8) & 0xFFu, (dst >> 16) & 0xFFu, dst >> 24)));
        // AFAIL: what a pixel that fails the alpha test still writes.
        bool writeRgb = true, writeAlpha = true, writeZ = true;
        if (!alphaTest(c.a, test))
        {
            const uint afail = (test >> 12) & 3u;
            if (afail == 0u)
                writeRgb = writeAlpha = writeZ = false;    // KEEP
            else if (afail == 1u)
                writeZ = false;                            // FB_ONLY
            else if (afail == 2u)
                writeRgb = writeAlpha = false;             // ZB_ONLY
            else
            {
                writeZ = false;                            // RGB_ONLY: alpha too unless the frame buffer is 32-bit
                writeAlpha = (xf & kXCt24) != 0u;
            }
        }
        bool pass = true;
        // DATE: the destination's alpha bit must equal DATM (32-bit frame buffers).
        if (((test >> 14) & 1u) != 0u && (xf & kXCt24) == 0u && ((dst >> 31) & 1u) != ((test >> 15) & 1u))
            pass = false;
        // Z: ZTE 0 passes; ZTST never, always, greater-equal, greater against the stored integer.
        if (((test >> 16) & 1u) != 0u)
        {
            const uint ztst = (test >> 17) & 3u;
            if (ztst == 0u || (ztst >= 2u && (ztst == 2u ? z < stored : z <= stored)))
                pass = false;
        }
        uint pixel = dst;
        if (pass && (writeRgb || writeAlpha))
        {
            int3 rgb = int3(c.rgb);
            uint a = c.a;
            if ((xf & kXAbe) != 0u && !((xf & kXPabe) != 0u && a < 0x80u))
            {
                const int3 cd = int3(dst & 0xFFu, (dst >> 8) & 0xFFu, (dst >> 16) & 0xFFu);
                const uint ad = (xf & kXCt24) != 0u ? 0x80u : dst >> 24;
                const uint sel = pc.alpha;
                const uint csel = (sel >> 4) & 3u;
                const int factor = int(csel == 0u ? a : (csel == 1u ? ad : (sel >> 8) & 0xFFu));
                rgb = ((blendInput(sel & 3u, rgb, cd) - blendInput((sel >> 2) & 3u, rgb, cd)) * factor >> 7) +
                      blendInput((sel >> 6) & 3u, rgb, cd);
                rgb = (xf & kXColClamp) != 0u ? clamp(rgb, 0, 255) : (rgb & 0xFF);
            }
            if (writeAlpha && (pc.flags & kFba) != 0u)
                a |= 0x80u;
            pixel = uint(rgb.r) | (uint(rgb.g) << 8) | (uint(rgb.b) << 16) | (a << 24);
            pixel = (pixel & ~pc.fbmsk) | (dst & pc.fbmsk);
            if ((writeRgb && !writeAlpha) || (xf & kXCt24) != 0u)
                pixel = (pixel & 0x00FFFFFFu) | (dst & 0xFF000000u);
        }
        dst = pixel;
        stored = pass && writeZ && (xf & kXZmsk) == 0u ? z : stored;
    }
    frameColor[p] = dst;
    frameDepth[p] = stored;
}
#else
void ps_exact(PSIn i)
{
    const uint4 c = uint4(shade(i));
    const uint test = pc.test;
    const uint xf = pc.exactFlags;
    // AFAIL: what a pixel that fails the alpha test still writes.
    bool writeRgb = true, writeAlpha = true, writeZ = true;
    if (!alphaTest(c.a, test))
    {
        const uint afail = (test >> 12) & 3u;
        if (afail == 0u)
            writeRgb = writeAlpha = writeZ = false;    // KEEP
        else if (afail == 1u)
            writeZ = false;                            // FB_ONLY
        else if (afail == 2u)
            writeRgb = writeAlpha = false;             // ZB_ONLY
        else
        {
            writeZ = false;                            // RGB_ONLY: alpha too unless the frame buffer is 32-bit
            writeAlpha = (xf & kXCt24) != 0u;
        }
    }
    const uint2 p = uint2(i.pos.xy);
    const uint z = uint(min(floor(i.zfog.x + 0.5), pc.zMax));
    const uint dst = frameColor[p];
    const uint stored = frameDepth[p];
    bool pass = true;
    // DATE: the destination's alpha bit must equal DATM (32-bit frame buffers).
    if (((test >> 14) & 1u) != 0u && (xf & kXCt24) == 0u && ((dst >> 31) & 1u) != ((test >> 15) & 1u))
        pass = false;
    // Z: ZTE 0 passes; ZTST never, always, greater-equal, greater against the stored integer.
    if (((test >> 16) & 1u) != 0u)
    {
        const uint ztst = (test >> 17) & 3u;
        if (ztst == 0u || (ztst >= 2u && (ztst == 2u ? z < stored : z <= stored)))
            pass = false;
    }
    uint pixel = dst;
    if (pass && (writeRgb || writeAlpha))
    {
        int3 rgb = int3(c.rgb);
        uint a = c.a;
        if ((xf & kXAbe) != 0u && !((xf & kXPabe) != 0u && a < 0x80u))
        {
            const int3 cd = int3(dst & 0xFFu, (dst >> 8) & 0xFFu, (dst >> 16) & 0xFFu);
            const uint ad = (xf & kXCt24) != 0u ? 0x80u : dst >> 24;
            const uint sel = pc.alpha;
            const uint csel = (sel >> 4) & 3u;
            const int factor = int(csel == 0u ? a : (csel == 1u ? ad : (sel >> 8) & 0xFFu));
            rgb = ((blendInput(sel & 3u, rgb, cd) - blendInput((sel >> 2) & 3u, rgb, cd)) * factor >> 7) +
                  blendInput((sel >> 6) & 3u, rgb, cd);
            rgb = (xf & kXColClamp) != 0u ? clamp(rgb, 0, 255) : (rgb & 0xFF);
        }
        if (writeAlpha && (pc.flags & kFba) != 0u)
            a |= 0x80u;
        pixel = uint(rgb.r) | (uint(rgb.g) << 8) | (uint(rgb.b) << 16) | (a << 24);
        pixel = (pixel & ~pc.fbmsk) | (dst & pc.fbmsk);
        if ((writeRgb && !writeAlpha) || (xf & kXCt24) != 0u)
            pixel = (pixel & 0x00FFFFFFu) | (dst & 0xFF000000u);
    }
    frameColor[p] = pixel;
    frameDepth[p] = pass && writeZ && (xf & kXZmsk) == 0u ? z : stored;
}
#endif
#endif // ADD_BLEND
