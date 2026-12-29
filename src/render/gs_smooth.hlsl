// The title screen without its colour steps (PS2X_NATIVE_TITLE_SMOOTH, on by default, Vulkan only; GitHub issue 43): the finished picture in, the smoothed picture out.
// The library's wall is drawn with 4 to 11 of the 255 levels and then brightened twice by the game, so one level becomes a step of 2 to 4 that shows. Every dark pixel takes the mean of
// the pixels around it that differ from it by a few levels only: a step goes away, an edge, a star or a letter stays. The mean lies between two levels, so a fixed pattern of less than one
// level (it does not move) rounds it. Pixels with a channel of kDark or more are copied as they are.
// Compiled by DXC to SPIR-V, src/render/CMakeLists.txt. The bindings and the layout are gs_present.hlsl's.

struct Constants
{
    int4 size; // width, height (output pixels), z: the reach in output pixels
};
[[vk::push_constant]] ConstantBuffer<Constants> pc : register(b0);
[[vk::binding(0, 0)]] [[vk::image_format("rgba8")]] RWTexture2D<unorm float4> picture : register(u0);
[[vk::binding(2, 0)]] [[vk::image_format("rgba8")]] RWTexture2D<unorm float4> outimg : register(u2);

static const int kTaps = 16;
static const float kLike = 5.0f;  // levels: a neighbour this near counts in full, one level more not at all
static const float kDark = 96.0f; // levels: the brightest channel; full effect up to kDark - kFade
static const float kFade = 32.0f;

float noise(float2 p) // interleaved gradient noise, 0 to 1
{
    return frac(52.9829189f * frac(dot(p, float2(0.06711056f, 0.00583715f))));
}

float largest(float3 v)
{
    return max(v.r, max(v.g, v.b));
}

[numthreads(8, 8, 1)]
void cs_smooth(uint3 id : SV_DispatchThreadID)
{
    const int2 p = int2(id.xy);
    if (p.x >= pc.size.x || p.y >= pc.size.y)
        return;
    const float4 whole = picture[p];
    const float3 c = whole.rgb * 255.0f;
    const float share = saturate((kDark - largest(c)) / kFade);
    if (share <= 0.0f)
    {
        outimg[p] = whole;
        return;
    }
    const float n = noise(float2(p));
    float3 sum = c;
    float weight = 1.0f;
    for (int i = 0; i < kTaps; ++i)
    {
        const float r = (float)pc.size.z * sqrt(((float)i + n) / (float)kTaps), t = (float)i * 2.39996323f + n * 6.2831853f;
        const int2 q = clamp(p + int2(round(r * float2(cos(t), sin(t)))), int2(0, 0), pc.size.xy - 1);
        const float3 s = picture[q].rgb * 255.0f;
        const float k = saturate(kLike + 1.0f - largest(abs(s - c)));
        sum += s * k;
        weight += k;
    }
    const float3 grain = float3(n, noise(float2(p) + float2(17.0f, 59.0f)), noise(float2(p) + float2(34.0f, 118.0f))) - 0.5f;
    const float3 mean = c + (sum / weight - c + grain) * share;
    outimg[p] = float4(saturate(mean / 255.0f), whole.a);
}
