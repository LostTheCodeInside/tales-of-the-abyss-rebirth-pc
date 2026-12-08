// Sharp downscale of the window present (PS2X_NATIVE_PRESENT_SHARP=1, Vulkan only): the finished picture (the slot's image or an
// in-between) in, the picture at the window's fit rectangle out, before a 1:1 blit into the swapchain image. On an axis the picture
// is larger than the rectangle on, each output pixel is a Lanczos-3 resample of the picture: the windowed sinc stretched by the
// scale, so its support covers 3 output pixels each side (sharp-1127: the blit's one linear tap, and an exact area mean too, are as
// soft as each other at 1.07 / 1.24; Lanczos-3 keeps about 110 % of the edge energy). On an axis that is magnified the pixel is
// the linear tap the blit takes; on a 1:1 axis it is the pixel itself. The pass runs once per axis that changes (separable: the
// first pass's output is the second's input), values are filtered as stored (UNORM, as the blit does) and clamped to 0..1.
// Picture edges repeat the edge pixel. Compiled by DXC to SPIR-V, src/render/CMakeLists.txt. The bindings and the layout are
// gs_present.hlsl's.

struct Constants
{
    int4 size; // input width, height; output width, height
};
[[vk::push_constant]] ConstantBuffer<Constants> pc : register(b0);
[[vk::binding(0, 0)]] [[vk::image_format("rgba8")]] RWTexture2D<unorm float4> picture : register(u0);
#ifdef SHARP_F16
// -DSHARP_F16=1 (PS2X_NATIVE_PRESENT_SHARP_FAST): the pass of a picture shrunk on one axis and magnified on the other writes an
// unclamped float16 picture; the present's linear blit then magnifies it and clamps, so the overshoot is clamped after the linear
// step, as in the two-pass order.
[[vk::binding(2, 0)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> outimg : register(u2);
#define SHARP_STORE(v) (v)
#else
[[vk::binding(2, 0)]] [[vk::image_format("rgba8")]] RWTexture2D<unorm float4> outimg : register(u2);
#define SHARP_STORE(v) saturate(v)
#endif

static const int kMaxTaps = 36;      // per axis: Lanczos-3 up to 6x smaller (2 * 3 * 6 taps); a smaller window cuts the outer lobes
static const float kPi = 3.14159265f;

// Output pixel o of n along an axis of s input pixels: the first input pixel it reads, how many, the tap centre (input pixel
// centres are at whole numbers) and the kind of filter.
struct Axis
{
    int first, count;
    float centre, scale;
    int kind; // 0: 1:1, 1: linear (magnified), 2: Lanczos-3 (minified)
};

Axis axis(int o, int s, int n)
{
    Axis a;
    a.scale = float(s) / float(n);
    a.centre = (float(o) + 0.5f) * a.scale - 0.5f;
    if (s == n)
    {
        a.kind = 0;
        a.first = o;
        a.count = 1;
    }
    else if (s < n)
    {
        a.kind = 1;
        a.first = int(floor(a.centre));
        a.count = 2;
    }
    else
    {
        a.kind = 2;
        const float support = 3.0f * a.scale;
        a.first = int(ceil(a.centre - support));
        a.count = int(floor(a.centre + support)) - a.first + 1;
        if (a.count > kMaxTaps)
        {
            a.first += (a.count - kMaxTaps) / 2;
            a.count = kMaxTaps;
        }
    }
    return a;
}

float lanczos3(float t)
{
    t = abs(t);
    if (t < 1e-4f)
        return 1.0f;
    if (t >= 3.0f)
        return 0.0f;
    const float p = kPi * t;
    return 3.0f * sin(p) * sin(p / 3.0f) / (p * p);
}

float weight(Axis a, int i)
{
    if (a.kind == 0)
        return 1.0f;
    if (a.kind == 1)
    {
        const float f = a.centre - float(a.first);
        return i == 0 ? 1.0f - f : f;
    }
    return lanczos3((float(a.first + i) - a.centre) / a.scale);
}

[numthreads(8, 8, 1)] void cs_sharp(uint3 id : SV_DispatchThreadID)
{
    if (any(int2(id.xy) >= pc.size.zw))
        return;
    const Axis ax = axis(int(id.x), pc.size.x, pc.size.z);
    const Axis ay = axis(int(id.y), pc.size.y, pc.size.w);
    float4 sum = 0.0f;
    float total = 0.0f;
    for (int j = 0; j < ay.count; ++j)
    {
        const float wy = weight(ay, j);
        if (wy == 0.0f)
            continue;
        const int y = clamp(ay.first + j, 0, pc.size.y - 1);
        for (int i = 0; i < ax.count; ++i)
        {
            const float w = wy * weight(ax, i);
            if (w == 0.0f)
                continue;
            sum += w * picture[int2(clamp(ax.first + i, 0, pc.size.x - 1), y)];
            total += w;
        }
    }
    outimg[int2(id.xy)] = SHARP_STORE(sum / max(total, 1e-6f));
}
