// Edge smoothing of the finished picture (PS2X_NATIVE_FXAA=1, Vulkan only): the merged picture (gs_present.hlsl) in, the smoothed
// picture out, before the window's blit and before the warp keeps it. One pass. An edge of a surface is a stair of one-pixel steps
// at the output scale; the pass finds the stair a pixel lies on, takes the straight line the stair stands for and gives the pixel the
// other surface's colour by the part of it beyond that line. Everything else is copied as it is:
//   - no neighbour differs by the threshold or more (flat areas, shading, the 8-level steps of 16-bit frame buffers);
//   - a ramp of three steps or more (a filtered texture, soft text): an edge with one pixel between its two colours is still an edge;
//   - a straight edge, and steps of more than one pixel (the blocks of an unfiltered texture or of a font at 2x and up).
// Compiled by DXC to SPIR-V, src/render/CMakeLists.txt. The bindings and the layout are gs_present.hlsl's.

struct Constants
{
    int4 size; // width, height (output pixels), z: 1 = the cells below are kept as they are
    uint4 ui[7]; // 28 rows of 32 cells over the whole picture: text, HUD and menus (GSRenderer::noteUi)
};
[[vk::push_constant]] ConstantBuffer<Constants> pc : register(b0);
[[vk::binding(0, 0)]] [[vk::image_format("rgba8")]] RWTexture2D<unorm float4> picture : register(u0);
[[vk::binding(2, 0)]] [[vk::image_format("rgba8")]] RWTexture2D<unorm float4> outimg : register(u2);

static const int kReach = 12;                // pixels walked along a boundary, each way
static const float kFloor = 16.0f / 255.0f;  // a boundary's contrast (largest channel difference): at least this
static const float kShare = 0.08f;           // and at least this share of the brightest channel around
static const float kFull = 1.6f;             // full weight from this multiple of the threshold
static const float kLike2 = 0.4f * 0.4f;   // like P: within this part (squared) of the boundary's colour distance
static const float kStep = 0.1f;

float3 at(int2 p)
{
    return picture[clamp(p, int2(0, 0), pc.size.xy - 1)].rgb;
}

float largest(float3 v)
{
    return max(v.r, max(v.g, v.b));
}

bool like(float3 c, float3 to, float limit)
{
    const float3 e = c - to;
    return dot(e, e) <= limit;
}

// How far the boundary goes on from p in direction t (0 to kReach pixels), and how far its end comes into p's row: 1 = the other
// surface, Q, takes the row (a step of one pixel: P goes on one row behind), a part of it where the pixel there is a blend of both.
int walk(int2 p, float3 P, float3 Q, float limit, int2 d, int2 t, out float step)
{
    step = 0.0f;
    for (int i = 1; i <= kReach; ++i)
    {
        const int2 e = p + t * i;
        const float3 a = at(e);
        if (like(a, P, limit))
        {
            if (like(at(e + d), Q, limit))
                continue;
        }
        else if (like(at(e - d), P, limit))
        {
            const float3 axis = P - Q;
            const float share = saturate(dot(a - Q, axis) / dot(axis, axis)); // 1 = P, 0 = Q
            if (like(a, Q + axis * share, limit))
                step = 1.0f - share;
        }
        return i - 1;
    }
    return kReach;
}

// Whether the boundary is one of three steps or more that follow each other in the same direction (each at least kStep of this one).
bool ramp(int2 p, float3 P, float3 Q, int2 d)
{
    const float3 axis = P - Q;
    const float least = kStep * dot(axis, axis);
    const float3 behind = at(p - d), beyond1 = at(p + d * 2);
    const bool back = dot(behind - P, axis) >= least, on = dot(Q - beyond1, axis) >= least;
    if (back && on)
        return true;
    if (back)
        return dot(at(p - d * 2) - behind, axis) >= least;
    return on && dot(beyond1 - at(p + d * 3), axis) >= least;
}

// The part of the pixel beyond the line, from an end at distance `from` (pixels between the end and this pixel) of a run of n pixels
// whose line is half a pixel inside at the end and on the boundary in the middle.
float beyond(float from, float n)
{
    const float x0 = min(from, 0.5f * n), x1 = min(from + 1.0f, 0.5f * n);
    return 0.5f * ((x1 - x1 * x1 / n) - (x0 - x0 * x0 / n));
}

// The weight of q's colour in p for the boundary between them (d: the step from p to q).
float weight(int2 p, float3 P, float3 Q, int2 d, float threshold)
{
    const float contrast = largest(abs(P - Q));
    if (contrast < threshold)
        return 0.0f;
    if (ramp(p, P, Q, d))
        return 0.0f;
    const float3 axis = P - Q;
    const float limit = kLike2 * dot(axis, axis);
    const int2 t = int2(d.y, d.x);
    float step0, step1;
    const int n0 = walk(p, P, Q, limit, d, -t, step0);
    const int n1 = walk(p, P, Q, limit, d, t, step1);
    const float n = (float)(n0 + n1 + 1);
    const float w = step0 * beyond((float)n0, n) + step1 * beyond((float)n1, n);
    return w * smoothstep(threshold, threshold * kFull, contrast);
}

[numthreads(8, 8, 1)]
void cs_fxaa(uint3 id : SV_DispatchThreadID)
{
    const int2 p = int2(id.xy);
    if (p.x >= pc.size.x || p.y >= pc.size.y)
        return;
    const float4 whole = picture[p];
    if (pc.size.z != 0)
    {
        const uint2 cell = uint2(p) * uint2(32u, 28u) / uint2(pc.size.xy);
        // cell differs between the lanes of a group: the push constant array takes constant indices only, then a pick (as targetPixel).
        const uint r = cell.y >> 2u, w = cell.y & 3u;
        const uint4 row = select(r == 0u, pc.ui[0], select(r == 1u, pc.ui[1], select(r == 2u, pc.ui[2], select(r == 3u, pc.ui[3], select(r == 4u, pc.ui[4], select(r == 5u, pc.ui[5], pc.ui[6]))))));
        const uint bits = select(w == 0u, row.x, select(w == 1u, row.y, select(w == 2u, row.z, row.w)));
        if (((bits >> cell.x) & 1u) != 0u)
        {
            outimg[p] = whole;
            return;
        }
    }
    const float3 P = whole.rgb;
    const float3 N = at(p + int2(0, -1)), S = at(p + int2(0, 1)), W = at(p + int2(-1, 0)), E = at(p + int2(1, 0));
    const float brightest = max(largest(P), max(max(largest(N), largest(S)), max(largest(W), largest(E))));
    const float threshold = max(kFloor, kShare * brightest);
    float3 c = P;
    const float most = max(max(largest(abs(P - N)), largest(abs(P - S))), max(largest(abs(P - W)), largest(abs(P - E))));
    if (most >= threshold)
    {
        const float wn = weight(p, P, N, int2(0, -1), threshold), ws = weight(p, P, S, int2(0, 1), threshold);
        const float ww = weight(p, P, W, int2(-1, 0), threshold), we = weight(p, P, E, int2(1, 0), threshold);
        if (wn + ws >= ww + we)
            c = P + (N - P) * wn + (S - P) * ws;
        else
            c = P + (W - P) * ww + (E - P) * we;
    }
    outimg[p] = float4(c, whole.a);
}
