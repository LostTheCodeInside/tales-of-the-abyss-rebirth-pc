// The warp in-between (nft-warp, PS2X_FRAME_RATE_WARP=1): an image between two real frames built from the two finished,
// merged pictures (RGBA8, output size) instead of drawing the scene again. One flow estimate per new real frame, one cheap
// pass per in-between image.
//   cs_luma     F1's picture -> luma on the flow grid (GW x GH = 320 x 224, whatever the output scale)
//   cs_fade     is the whole picture getting darker or brighter (a fade)? Then the flow's matches weigh F0 at F1's brightness;
//               gain 1, offset 0 otherwise, which leaves every match as it was
//   cs_flow1    coarse block flow F1 -> F0 on the half grid (160 x 112): one vector per 8 px block, +-8 px search, 7x7 SAD window
//   cs_flow2    refined on the grid (+-2 px around the coarse vector), one vector per 8 px block; zero where the windows agree
//   cs_flowfilt 3x3 median of the block vectors
//   cs_warp     the in-between at t: both pictures sampled along the flow, blended; plain blend where the two samples
//               agree less than the unwarped pictures do (occlusion, wrong flow). -D WARP_NEAR: the variant of
//               PS2X_FRAME_RATE_WARP_REAL (the nearer real picture on moving pixels the flow does not carry)
// Compiled by DXC to SPIR-V (Vulkan), src/render/CMakeLists.txt. Direct3D 12 does not have it (frozen).

struct Constants
{
    int4 size;    // output width, height, flow grid width, height
    float4 p;     // t, still threshold, match cost limit, slack
};
[[vk::push_constant]] ConstantBuffer<Constants> pc : register(b0);

[[vk::binding(0, 0)]] [[vk::image_format("rgba8")]] RWTexture2D<unorm float4> frame0 : register(u0); // F0 (the older picture)
[[vk::binding(1, 0)]] [[vk::image_format("rgba8")]] RWTexture2D<unorm float4> frame1 : register(u1); // F1
[[vk::binding(2, 0)]] [[vk::image_format("rgba8")]] RWTexture2D<unorm float4> outimg : register(u2);
[[vk::binding(3, 0)]] [[vk::image_format("r32f")]] RWTexture2D<float> luma0 : register(u3);
[[vk::binding(4, 0)]] [[vk::image_format("r32f")]] RWTexture2D<float> luma1 : register(u4);
[[vk::binding(5, 0)]] [[vk::image_format("rgba32i")]] RWTexture2D<int4> coarse : register(u5);     // 20 x 14 block vectors (half grid px): x, y; row 14 = cs_fade's result
[[vk::binding(6, 0)]] [[vk::image_format("rgba32f")]] RWTexture2D<float4> fine : register(u6);     // 40 x 28: x, y, cost, -
[[vk::binding(7, 0)]] [[vk::image_format("rgba32f")]] RWTexture2D<float4> fineMed : register(u7);  // filtered

static const int kWin = 3;       // 7x7 SAD window: -3..3
static const int kBlock = 8;     // block stride on both levels
static const int kRad1 = 8;      // coarse search radius (half grid px)
static const int kRad2 = 2;      // refine radius (grid px)

float rgbLuma(float3 c)
{
    return c.r * 0.299f + c.g * 0.587f + c.b * 0.114f;
}

[numthreads(8, 8, 1)]
void cs_luma(uint3 id : SV_DispatchThreadID)
{
    const int gw = pc.size.z, gh = pc.size.w;
    if ((int)id.x >= gw || (int)id.y >= gh)
        return;
    const int w = pc.size.x, h = pc.size.y;
    const int x0 = ((int)id.x * w) / gw, x1 = max(x0 + 1, (((int)id.x + 1) * w) / gw);
    const int y0 = ((int)id.y * h) / gh, y1 = max(y0 + 1, (((int)id.y + 1) * h) / gh);
    float sum = 0.0f;
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x)
            sum += rgbLuma(frame1[int2(min(x, w - 1), min(y, h - 1))].rgb * 255.0f);
    luma1[int2(id.xy)] = sum / (float)((x1 - x0) * (y1 - y0));
}

// A fade changes every pixel's brightness between the two pictures, so a window's best match by brightness lies somewhere else and
// the flow is false all over a still picture (GitHub issue 45). F1's cell means are fitted as gain * F0's + offset (fades to and
// from any grey); cells of 32 x 32 grid px hardly feel motion. Used only where it explains the change; the scale keeps a dark
// picture that brightens from being matched on its amplified 8 bit steps. x: 1 = a fade, y z w: gain, offset, scale (float bits).
static const int kCell = 32;     // cs_fade: 10 x 7 cells of the grid
groupshared float2 g_cell[70];

[numthreads(10, 7, 1)]
void cs_fade(uint3 tid : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    float2 sum = float2(0.0f, 0.0f);
    for (int y = 0; y < kCell; y += 2)
        for (int x = 0; x < kCell; x += 2)
        {
            const int2 a = int2(tid.xy) * kCell + int2(x, y);
            sum += float2(luma0[a], luma1[a]);
        }
    g_cell[gi] = sum / (float)(kCell * kCell / 4);
    GroupMemoryBarrierWithGroupSync();
    if (gi != 0)
        return;
    int i;
    float2 mean = float2(0.0f, 0.0f);
    for (i = 0; i < 70; ++i)
        mean += g_cell[i] / 70.0f;
    float var = 0.0f, cov = 0.0f;
    for (i = 0; i < 70; ++i)
    {
        const float2 c = g_cell[i] - mean;
        var += c.x * c.x;
        cov += c.x * c.y;
    }
    const float gain = var > 70.0f ? clamp(cov / var, 0.0f, 16.0f) : 1.0f;
    const float offset = mean.y - gain * mean.x;
    const float scale = 1.0f / max(gain, 1.0f);
    float before = 0.0f, after = 0.0f;
    for (i = 0; i < 70; ++i)
    {
        before += abs(g_cell[i].y - g_cell[i].x) / 70.0f;
        after += abs(g_cell[i].y - (gain * g_cell[i].x + offset)) / 70.0f;
    }
    const bool fade = abs(mean.y - mean.x) > 1.0f && after < 0.5f * before;
    coarse[int2(0, 14)] = fade ? int4(1, asint(gain), asint(offset), asint(scale)) : int4(0, asint(1.0f), asint(0.0f), asint(1.0f));
}

// Coarse level: luma0 / luma1 sampled at every 2nd grid pixel. Block (bx, by) is centred on half grid pixel (4 + 8 bx, 4 + 8 by).
groupshared float g_cost[17 * 17];

[numthreads(17, 17, 1)]
void cs_flow1(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    const int hw = pc.size.z / 2, hh = pc.size.w / 2;
    const int2 centre = int2(kBlock / 2 + (int)gid.x * kBlock, kBlock / 2 + (int)gid.y * kBlock);
    const int2 d = int2((int)tid.x - kRad1, (int)tid.y - kRad1); // dy outer, dx inner in the scan order below
    const float3 fade = asfloat(coarse[int2(0, 14)].yzw);
    float cost = 0.0f;
    for (int y = -kWin; y <= kWin; ++y)
        for (int x = -kWin; x <= kWin; ++x)
        {
            const int2 a = clamp(centre + int2(x, y), int2(0, 0), int2(hw - 1, hh - 1));
            const int2 b = clamp(centre + int2(x, y) + d, int2(0, 0), int2(hw - 1, hh - 1));
            cost += abs(luma1[a * 2] - (luma0[b * 2] * fade.x + fade.y)) * fade.z;
        }
    g_cost[gi] = cost / 49.0f;
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0)
    {
        float best = 1e30f;
        int2 bd = int2(0, 0);
        for (int dy = -kRad1; dy <= kRad1; ++dy)
            for (int dx = -kRad1; dx <= kRad1; ++dx)
            {
                const float c = g_cost[(dy + kRad1) * 17 + (dx + kRad1)];
                if (c < best)
                {
                    best = c;
                    bd = int2(dx, dy);
                }
            }
        coarse[int2(gid.xy)] = int4(bd, 0, 0);
    }
}

float lumaSad(int2 centre, int2 d, int gw, int gh, float3 fade)
{
    float cost = 0.0f;
    for (int y = -kWin; y <= kWin; ++y)
        for (int x = -kWin; x <= kWin; ++x)
        {
            const int2 a = clamp(centre + int2(x, y), int2(0, 0), int2(gw - 1, gh - 1));
            const int2 b = clamp(centre + int2(x, y) + d, int2(0, 0), int2(gw - 1, gh - 1));
            cost += abs(luma1[a] - (luma0[b] * fade.x + fade.y)) * fade.z;
        }
    return cost / 49.0f;
}

groupshared float g_cost2[25];

[numthreads(5, 5, 1)]
void cs_flow2(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    const int gw = pc.size.z, gh = pc.size.w;
    const int2 centre = int2(kBlock / 2 + (int)gid.x * kBlock, kBlock / 2 + (int)gid.y * kBlock);
    // The coarse vector at this block: bilinear between the coarse blocks around it (coarse block centres at 4 + 8 i half px = 8 + 16 i grid px).
    const float2 cf = (float2(centre) * 0.5f - (float)(kBlock / 2)) / (float)kBlock;
    const int2 c0 = int2(floor(cf));
    const float2 fr = cf - float2(c0);
    const int2 cmax = int2(gw / (2 * kBlock) - 1, gh / (2 * kBlock) - 1);
    const float2 v00 = float2(coarse[clamp(c0, int2(0, 0), cmax)].xy);
    const float2 v10 = float2(coarse[clamp(c0 + int2(1, 0), int2(0, 0), cmax)].xy);
    const float2 v01 = float2(coarse[clamp(c0 + int2(0, 1), int2(0, 0), cmax)].xy);
    const float2 v11 = float2(coarse[clamp(c0 + int2(1, 1), int2(0, 0), cmax)].xy);
    const float2 vc = lerp(lerp(v00, v10, fr.x), lerp(v01, v11, fr.x), fr.y);
    const int2 init = int2(round(vc)) * 2;
    const int2 d = init + int2((int)tid.x - kRad2, (int)tid.y - kRad2);
    const int4 fc = coarse[int2(0, 14)];
    const float3 fade = asfloat(fc.yzw);
    g_cost2[gi] = lumaSad(centre, d, gw, gh, fade);
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0)
    {
        float best = 1e30f;
        int2 bd = init;
        for (int dy = -kRad2; dy <= kRad2; ++dy)
            for (int dx = -kRad2; dx <= kRad2; ++dx)
            {
                const float c = g_cost2[(dy + kRad2) * 5 + (dx + kRad2)];
                if (c < best)
                {
                    best = c;
                    bd = init + int2(dx, dy);
                }
            }
        float zero = lumaSad(centre, int2(0, 0), gw, gh, fade);
        if (fc.x != 0) // text and signs drawn over the fade keep their brightness: still by the plain match
            zero = min(zero, lumaSad(centre, int2(0, 0), gw, gh, float3(1.0f, 0.0f, 1.0f)));
        if (zero <= pc.p.y)
        {
            bd = int2(0, 0);
            best = zero;
        }
        fine[int2(gid.xy)] = float4((float)bd.x, (float)bd.y, best, 0.0f);
    }
}

float medianOf9(float v[9])
{
    for (int i = 0; i < 5; ++i)
        for (int j = i + 1; j < 9; ++j)
            if (v[j] < v[i])
            {
                const float t = v[i];
                v[i] = v[j];
                v[j] = t;
            }
    return v[4];
}

[numthreads(8, 8, 1)]
void cs_flowfilt(uint3 id : SV_DispatchThreadID)
{
    const int bw = pc.size.z / kBlock, bh = pc.size.w / kBlock;
    if ((int)id.x >= bw || (int)id.y >= bh)
        return;
    float vx[9], vy[9];
    for (int i = 0; i < 9; ++i)
    {
        const int2 q = clamp(int2(id.xy) + int2(i % 3 - 1, i / 3 - 1), int2(0, 0), int2(bw - 1, bh - 1));
        const float4 f = fine[q];
        vx[i] = f.x;
        vy[i] = f.y;
    }
    fineMed[int2(id.xy)] = float4(medianOf9(vx), medianOf9(vy), fine[int2(id.xy)].z, 0.0f);
}

float3 loadBilinear(RWTexture2D<unorm float4> img, float2 pos, int2 size)
{
    const float2 p = clamp(pos - 0.5f, float2(0.0f, 0.0f), float2(size - 1));
    const int2 i0 = int2(floor(p));
    const float2 f = p - float2(i0);
    const int2 i1 = min(i0 + 1, size - 1);
    const float3 a = lerp(img[i0].rgb, img[int2(i1.x, i0.y)].rgb, f.x);
    const float3 b = lerp(img[int2(i0.x, i1.y)].rgb, img[i1].rgb, f.x);
    return lerp(a, b, f.y);
}

[numthreads(8, 8, 1)]
void cs_warp(uint3 id : SV_DispatchThreadID)
{
    const int w = pc.size.x, h = pc.size.y;
    if ((int)id.x >= w || (int)id.y >= h)
        return;
    const int gw = pc.size.z, gh = pc.size.w;
    const float t = pc.p.x;
    const int2 size = int2(w, h);
    const float2 pos = float2(id.xy) + 0.5f;
    const float3 c0 = frame0[int2(id.xy)].rgb, c1 = frame1[int2(id.xy)].rgb;
    const float3 plain = lerp(c0, c1, t);
    // The flow here: bilinear between the block vectors around the pixel (block centres at 4 + 8 i grid px).
    const float2 g = pos * float2(gw, gh) / float2(w, h);
    const float2 bf = (g - (float)(kBlock / 2)) / (float)kBlock;
    const int2 b0 = int2(floor(bf));
    const float2 fr = bf - float2(b0);
    const int2 bmax = int2(gw / kBlock - 1, gh / kBlock - 1);
    const float4 q00 = fineMed[clamp(b0, int2(0, 0), bmax)];
    const float4 q10 = fineMed[clamp(b0 + int2(1, 0), int2(0, 0), bmax)];
    const float4 q01 = fineMed[clamp(b0 + int2(0, 1), int2(0, 0), bmax)];
    const float4 q11 = fineMed[clamp(b0 + int2(1, 1), int2(0, 0), bmax)];
    const float4 q = lerp(lerp(q00, q10, fr.x), lerp(q01, q11, fr.x), fr.y);
    const float2 v = q.xy * float2(w, h) / float2(gw, gh); // output pixels: F1 pixel x is F0's x + v
    const float3 s0 = loadBilinear(frame0, pos + t * v, size);
    const float3 s1 = loadBilinear(frame1, pos - (1.0f - t) * v, size);
    const float dw = max(abs(s0.r - s1.r), max(abs(s0.g - s1.g), abs(s0.b - s1.b))) * 255.0f;
    const float dp = max(abs(c0.r - c1.r), max(abs(c0.g - c1.g), abs(c0.b - c1.b))) * 255.0f;
    const bool bad = dw > dp + pc.p.w || q.z > pc.p.z;
#ifdef WARP_NEAR
    // PS2X_FRAME_RATE_WARP_REAL=1 / 2 (battle-smooth-1128; the variant gs_warp_near_spirv.h): a moving pixel (the two real pictures
    // differ by more than 8 levels here) that the flow does not carry - the fallback, or a vector under half an output pixel - gets
    // the nearer real picture instead of the cross-fade (the double image of a 60-frame character). The rest as below.
    if (dp > 8.0f && (bad || dot(v, v) < 0.25f))
    {
        outimg[int2(id.xy)] = float4(t < 0.5f ? c0 : c1, 1.0f);
        return;
    }
#endif
    outimg[int2(id.xy)] = float4(bad ? plain : lerp(s0, s1, t), 1.0f);
}
