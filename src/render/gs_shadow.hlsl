// A character's shadow in its own shape (gs_shadow.h). Two kinds of draws beside gs_draw.hlsl's, with the same constants block, vertices and
// targets: vs_mask / vs_mask_vu1 + ps_mask put the character, seen from the light, into a cell of the mask atlas; vs + ps_shadow darken the ground where the
// game had its round blot, by the mask, through the depth of each pixel. The constants not named here keep their meaning (ndcScale, ndcOffset, vuTop, vuInfo).
#define GS_ANISO // for copySampler, always in the layout
#include "gs_draw.hlsl"

static const float kReach = 110.0, kAbove = 30.0, kBelow = 50.0; // gs_shadow.h
static const float kFeet = 0.0, kFlat = 13.0;
static const float kCols = 8.0, kRows = 4.0, kCellTexels = 128.0; // the atlas as read: half the size it was drawn at

float4 rowU() { return float4(pc.fogColor, pc.depthScale); }
float4 rowV() { return float4(asfloat(pc.flags), asfloat(pc.texSize), asfloat(pc.clampU), asfloat(pc.clampV)); }
float4 rowH() { return float4(asfloat(pc.alphaRef), pc.blendFix, pc.zMax, asfloat(pc.alpha)); }
float zBase() { return asfloat(pc.test); }
float2 cell() { return float2(pc.fbmsk & 0xFFu, (pc.fbmsk >> 8) & 0xFFu); }

struct MaskOut
{
    float4 pos : SV_Position;
    [[vk::location(0)]] noperspective float height : TEXCOORD0; // linear over the cell, as u and v
};

// The place in the cell as a homogeneous position, so nothing is divided before the clipper: the scissor cuts at the cell.
MaskOut maskAtPlace(float3 p, float d)
{
    const float u = dot(rowU().xyz, p) + rowU().w * d, v = dot(rowV().xyz, p) + rowV().w * d;
    const float2 c = cell() + 0.5;
    MaskOut o;
    o.pos = float4((2.0 * c.x / kCols - 1.0) * d + u / kCols, (1.0 - 2.0 * c.y / kRows) * d - v / kRows, 0.5 * d, d);
    o.height = d > 0.0 ? dot(rowH().xyz, p) / d + rowH().w : 0.0;
    return o;
}

MaskOut maskPlace(float2 s, float z)
{
    return maskAtPlace(float3(s, 1.0), z - zBase());
}

MaskOut vs_mask(VSIn v)
{
    return maskPlace(v.pos.xy, v.pos.z);
}

// Level B: vs_vu1's place in plain floating point. A shadow does not need the VU's own last bits, and their integer arithmetic made the second drawing of a
// character as dear as the first.
MaskOut vs_mask_vu1(uint vid : SV_VertexID, uint inst : SV_InstanceID)
{
    uint top = pc.vuTop & 0x3FFu, win = (pc.vuTop >> 10) * 1024u;
    if ((pc.vuInfo & 0x400u) != 0u) // an instanced draw: vs_vu1
    {
        const uint4 e = asuint(vu[pc.vuTop + inst]);
        top = e.x & 0x3FFu;
        win = (e.x >> 10) * 1024u;
        vid = min(vid, max(e.y, 1u) - 1u);
    }
    const uint base = win + top + vid * ((pc.vuInfo >> 4) & 15u);
    float3 p = vu[base].xyz;
    if ((pc.vuInfo & 15u) == 1u) // skinned: four bones by weight, a weight's low byte names its bone's rows
    {
        const float4 weights = vu[base + 4u];
        const uint4 names = asuint(weights);
        float3 r0 = 0.0, r1 = 0.0, r2 = 0.0, r3 = 0.0;
        [unroll] for (uint j = 0u; j < 4u; ++j)
            if (names[j] != 0u)
            {
                const uint bone = win + 0x2B8u + (names[j] & 0xFFu);
                r0 += vu[bone].xyz * weights[j];
                r1 += vu[bone + 1u].xyz * weights[j];
                r2 += vu[bone + 2u].xyz * weights[j];
                r3 += vu[bone + 3u].xyz * weights[j];
            }
        p = r3 + r0 * p.x + r1 * p.y + r2 * p.z;
    }
    const float4 c = vu[win + 0x3F3u] + vu[win + 0x3F0u] * p.x + vu[win + 0x3F1u] * p.y + vu[win + 0x3F2u] * p.z;
    const float4 scale = vu[win + 0x3F7u], shift = vu[win + 0x3F8u], centre = vu[win + 0x3F9u];
    // All of maskPlace times w, never divided by it: seen from the light a vertex beside or behind the eye is as good as any other.
    return maskAtPlace(float3((c.xy - 0.5 * c.w) * scale.xy + (shift.xy + centre.xy - pc.gsOffset) * c.w, c.w), (shift.z - zBase()) * c.w + scale.z);
}

void ps_mask(MaskOut i)
{
    // Only what stands on the square's ground: someone on a floor below or above has the same place seen from the light.
    const uint2 p = uint2(i.pos.xy);
    const uint old = frameColor[p];
    frameColor[p] = (pc.exactFlags & 1u) != 0u ? 0u : i.height > -40.0 && i.height < 270.0 ? 0xFFFFFFFFu : old; // 1: the cell is emptied first
}

// Two by two texels by the card's filter, held inside the cell.
float maskAt(float2 p, float2 lo, float2 hi)
{
    return tex.SampleLevel(copySampler[3], clamp(p, lo, hi) / (float2(kCols, kRows) * kCellTexels), 0.0).r;
}

float2 spiral(uint k)
{
    const float r = sqrt(-2.0 * log(1.0 - (float(k) + 0.5) / 16.0)), a = float(k) * 2.39996;
    return r * float2(cos(a), sin(a));
}

// One path with one read and one write of each target, as ps_exact (the interlock).
void ps_shadow(PSIn i)
{
    const uint2 p = uint2(i.pos.xy);
    const uint stored = frameDepth[p];
    const uint dst = frameColor[p];
    uint pixel = dst;
    const float d = float(stored) - zBase();
    if (d > 1.0)
    {
        // The floor one sees lies up to about ten units lower than the floor the character stands on (11 at the plaza of Grand Chokmah), and from a low camera the
        // shadow then falls well in front of the feet. The game hides it: its blot is drawn at the feet's height. So ground within kFlat of the feet counts as
        // the feet's own height, on the same line from the eye; steps and banks beyond that keep what they have more.
        const float3 p3 = float3(i.stq.xy, 1.0);
        const float hs = dot(rowH().xyz, p3), ground = hs / d + rowH().w;
        const float off = ground - kFeet, flat = kFeet + sign(off) * max(abs(off) - kFlat, 0.0);
        const float along = (flat - rowH().w) / (abs(hs) > 1.0e-6 ? hs : 1.0e-6); // 1 / d of that place
        const float3 s = p3 * (clamp(along * d, 0.6, 1.6) / d); // from very low the correction stops growing, it never jumps
        const float2 uv = float2(dot(rowU().xyz, s) + rowU().w, dot(rowV().xyz, s) + rowV().w);
        const float h = ground;
        const float edge = max(abs(uv.x), abs(uv.y));
        if (edge < 1.0 && h < kAbove && h > -kBelow)
        {
            // Sharper at the feet, softer away from them: a Gaussian of 16 looks on a spiral.
            const float away = saturate(length(uv) * kReach / 80.0);
            const float sigma = lerp(1.5, 4.2, away);
            const float2 lo = cell() * kCellTexels + 0.5, hi = lo + kCellTexels - 1.0;
            const float2 at = (cell() + 0.5 + 0.5 * uv) * kCellTexels;
            float sum = 0.0;
            [unroll] for (uint k = 1u; k < 16u; k += 2u)
                sum += maskAt(at + sigma * spiral(k), lo, hi);
            if (sum > 0.0) // most of the cell is empty ground: half of the looks are enough to know
                [unroll] for (uint n = 0u; n < 16u; n += 2u)
                    sum += maskAt(at + sigma * spiral(n), lo, hi);
            const float fade = saturate((1.0 - edge) / 0.12) * saturate((kAbove - h) / 18.0) * saturate((h + kBelow) / 24.0);
            const float dark = saturate(sum / 16.0 * fade * float(pc.exactFlags & 0xFFFFu) / 32768.0);
            const float3 fog = float3(pc.texScale & 0xFFu, (pc.texScale >> 8) & 0xFFu, (pc.texScale >> 16) & 0xFFu); // the black of the blot, in the fog
            const float3 old = float3(dst & 0xFFu, (dst >> 8) & 0xFFu, (dst >> 16) & 0xFFu);
            const uint3 c = uint3(clamp(old + (fog - old) * dark + 0.5, 0.0, 255.0));
            pixel = c.r | (c.g << 8) | (c.b << 16) | (dst & 0xFF000000u);
        }
    }
    frameColor[p] = pixel;
    frameDepth[p] = stored;
}
