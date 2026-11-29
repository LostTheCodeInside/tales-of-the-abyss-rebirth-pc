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
    uint vuInfo;     // level B: kind (0 field, 1 skinned, 2 two-pass, 3 scrolled S, T) | qwords a vertex << 4 | 1 << 8 snap to
                     // 1/16 pixel | 1 << 9 second pass (S, T from the ST qword's z, w)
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
[[vk::binding(0, 1)]] TARGET_COHERENT RasterizerOrderedTexture2D<uint> frameColor : register(u1);
[[vk::binding(1, 1)]] TARGET_COHERENT RasterizerOrderedTexture2D<uint> frameDepth : register(u2);
[[vk::binding(0, 2)]] StructuredBuffer<float4> vu : register(t1);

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
static const uint kXAbe = 1u << 0;
static const uint kXPabe = 1u << 1;
static const uint kXColClamp = 1u << 2;
static const uint kXZmsk = 1u << 3;
static const uint kXCt24 = 1u << 4;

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
// triangle strip of ITOP vertices. Snapping to 1/16 pixel matches the GS at 1x; without it positions keep their float
// precision (upscaling).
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
    float3 p = vu[base].xyz;
    if (kind == 1u)
    {
        const float4 w = vu[base + 4u];
        const uint4 bone = asuint(w);
        float3 sum = float3(0.0, 0.0, 0.0);
        for (uint j = 0u; j < 4u; ++j)
        {
            if (bone[j] == 0u)
                continue;
            const uint m = win + 0x2B8u + (bone[j] & 0xFFu);
            sum += w[j] * (vu[m].xyz * p.x + vu[m + 1u].xyz * p.y + vu[m + 2u].xyz * p.z + vu[m + 3u].xyz);
        }
        p = sum;
    }
    const float4 c0 = vu[win + 0x3F0], c1 = vu[win + 0x3F1], c2 = vu[win + 0x3F2], c3 = vu[win + 0x3F3];
    const float x = p.x * c0.x + p.y * c1.x + p.z * c2.x + c3.x;
    const float y = p.x * c0.y + p.y * c1.y + p.z * c2.y + c3.y;
    const float w = p.x * c0.w + p.y * c1.w + p.z * c2.w + c3.w;
    const float q = 1.0 / w;
    const float4 k6 = vu[win + 0x3F6], k7 = vu[win + 0x3F7], k8 = vu[win + 0x3F8], k9 = vu[win + 0x3F9];
    // Level B takes only batches whose vertices are all in front of the program's near plane (the planner; the
    // program's clipper recomputes fog, Z and colour at its new vertices, which the GPU cannot copy), so positions
    // are divided here and the GPU only cuts at the scissor: clipping homogeneous positions would make the GPU
    // (lavapipe at least) interpolate the noperspective inputs differently at its new vertices. Depth for clipping
    // only, the program's far plane: -w <= 0x3FE.z * w + 0x3FD.z <= w (the strip pre-pass's CLIP) as 0 <= z <= 1.
    float2 screen = k7.xy * (float2(x, y) - w * 0.5) * q + k9.xy - pc.gsOffset;
    if ((pc.vuInfo & 0x100u) != 0u)
        screen = floor((screen + pc.gsOffset) * 16.0) / 16.0 - pc.gsOffset; // FTOI4, as the GS gets the vertex
    const float clipZ = 0.5 * ((vu[win + 0x3FE].z + 1.0) + vu[win + 0x3FD].z * q);
    const float4 position = float4(screen * pc.ndcScale + pc.ndcOffset, clipZ, 1.0);
    const float4 stPair = vu[base + 1u];
    float2 st = (pc.vuInfo & 0x200u) != 0u ? stPair.zw : stPair.xy;
    if (kind == 3u)
        st += vu[win + 0x3BE].xy; // dfcc: scrolling S, T
    const int4 prelit = asint(vu[base + 2u]);
    const float4 light = vu[win + 0x3D4], scale = vu[win + 0x3FB], extra = vu[win + 0x3FC];
    float4 color;
    if (kind <= 1u)
    {
        // Level B: the field (2ced) and skinned (7c83) programs' light list with one ambient entry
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
    o.zfog = float2(floor(k7.z * q + k8.z), floor(clamp(k6.z * (w - k6.w), 0.0, 255.0)));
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

// scale-native: a coordinate of a texture made at s texels per GS texel (PS2X_NATIVE_RT_SCALE): the wrap modes in
// that texture's texels (REPEAT over size * s, CLAMP and REGION_CLAMP to the bounds' outer texels). REGION_REPEAT
// textures stay 1x (GSRenderer::texture).
int wrapScaled(int c, int size, uint mode, uint region, int s)
{
    const int n = size * s;
    if (mode == 0u)
        return ((c % n) + n) % n;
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
float4 sampleAniso(float3 stq, float2 uv, int2 size, uint wms, uint wmt, uint limit)
{
    const float3 dx = ddx(stq), dy = ddy(stq);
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
#endif

// RGBA 0-255 of the texture at the pixel's S/T/Q (or U/V), as the port's GS samples it.
float4 sampleTexture(float3 stq)
{
    const int2 size = int2(pc.texSize & 0xFFFFu, pc.texSize >> 16);
    const uint wms = (pc.flags >> 6) & 3u;
    const uint wmt = (pc.flags >> 8) & 3u;
    float2 uv;
    if (pc.flags & kFst)
        uv = floor(stq.xy) / 16.0;  // U/V: 1/16 texel, interpolated and truncated like the GS's
    else
    {
        const float q = abs(stq.z) > 1.0e-8 ? stq.z : 1.0;
        uv = stq.xy * (1.0 / q) * float2(size);
    }
    if (pc.texScale > 1u)
        return sampleScaled(uv, size, wms, wmt, int(pc.texScale));
    if ((pc.flags & kLinear) == 0u)
        return texel(wrapCoord(int(uv.x), size.x, wms, pc.clampU), wrapCoord(int(uv.y), size.y, wmt, pc.clampV));
#ifdef GS_ANISO
    const uint limit = (pc.flags >> 24) & 31u; // DrawFlag::AnisoShift: 0 on a draw that is not filtered
    if (limit > 1u)
        return sampleAniso(stq, uv, size, wms, wmt, limit);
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
float4 shade(PSIn i)
{
    // Gouraud: truncated like the GS's. The port's software GS sums barycentric weights in float, so a colour or fog
    // value that is an integer at every vertex often lands just below it and truncates one lower; kSwRounding does the
    // same, for comparisons with it (the GS itself interpolates in fixed point).
    const float sw = (pc.flags & kSwRounding) != 0u ? 1.0 / 512.0 : 0.0;
    float4 c = floor(max(i.color - sw, 0.0));
    if (pc.flags & kTme)
    {
        const float4 t = sampleTexture(i.stq);
        const uint tfx = (pc.flags >> 2) & 3u;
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

int3 blendInput(uint sel, int3 cs, int3 cd)
{
    return sel == 0u ? cs : (sel == 1u ? cd : int3(0, 0, 0));
}

// Exact mode: the port's GS pixel pipeline (gs_cpu_raster_inline.h ShadePixel) on the frame buffer pixel and Z value of
// this sample, inside the interlock's critical section. No early return: DXC begins the interlock before the first
// access to a rasterizer-ordered view and ends it after the last, and a return before them got "end, begin" (an
// unbalanced interlock: undefined, wrong pixels or a hang on a GPU). So one path: each target read once, then written
// once (its own value again where the GS writes nothing), the interlock begun and ended once in every invocation.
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
