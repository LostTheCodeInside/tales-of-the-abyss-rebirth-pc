// PS2X_NATIVE_TEX_UPSCALE=esrgan: the SRVGGNetCompact x4 network (Real-ESRGAN's realesr-animevideov3 weights, BSD-3, see
// licenses/) as Vulkan compute, run on the texture upscaler's worker (gs_tex_esrgan.cpp), never inside a frame.
// Activations are planar float (channel, row, column). The weights buffer holds the port's blob in network order.
//   cs_conv: one 3x3 convolution with zero padding, plus bias, then PReLU when prelu != ~0: out[oc] at (x, y).
//   cs_shuffle: the last convolution's 48 channels to a 4x picture (pixel shuffle) plus the input repeated 4x, in 0..1.

struct EsrganConstants
{
    uint weights; // first float of this layer's weights [outC][inC][3][3]
    uint bias;    // first float of its bias [outC]
    uint prelu;   // first float of its PReLU slopes [outC], ~0: none
    uint inC;
    uint outC;
    uint width;
    uint height;
    uint row0;    // the first row of this dispatch (the paced runner's row bands; 0: the whole picture)
};

[[vk::push_constant]] EsrganConstants k;

[[vk::binding(0, 0)]] StructuredBuffer<float> weights : register(t0);
[[vk::binding(1, 0)]] StructuredBuffer<float> source : register(t1);
[[vk::binding(2, 0)]] RWStructuredBuffer<float> target : register(u0);
[[vk::binding(3, 0)]] StructuredBuffer<float> base : register(t2);

[numthreads(8, 8, 1)]
void cs_conv(uint3 id : SV_DispatchThreadID)
{
    const uint x = id.x, y = id.y + k.row0, oc = id.z;
    if (x >= k.width || y >= k.height || oc >= k.outC)
        return;
    const uint plane = k.width * k.height;
    float sum = weights[k.bias + oc];
    uint w = k.weights + oc * k.inC * 9u;
    for (uint ic = 0; ic < k.inC; ++ic, w += 9u)
    {
        const uint at = ic * plane;
        [unroll] for (int dy = -1; dy <= 1; ++dy)
        {
            const int sy = int(y) + dy;
            if (sy < 0 || sy >= int(k.height))
                continue;
            [unroll] for (int dx = -1; dx <= 1; ++dx)
            {
                const int sx = int(x) + dx;
                if (sx < 0 || sx >= int(k.width))
                    continue;
                sum += weights[w + uint((dy + 1) * 3 + dx + 1)] * source[at + uint(sy) * k.width + uint(sx)];
            }
        }
    }
    if (k.prelu != 0xffffffffu && sum < 0.0)
        sum *= weights[k.prelu + oc];
    target[oc * plane + y * k.width + x] = sum;
}

[numthreads(8, 8, 1)]
void cs_shuffle(uint3 id : SV_DispatchThreadID)
{
    // width / height: the 1x size; id: the 4x pixel, z: the colour channel.
    const uint X = id.x, Y = id.y, c = id.z;
    if (X >= k.width * 4u || Y >= k.height * 4u || c >= 3u)
        return;
    const uint x = X >> 2, y = Y >> 2, i = Y & 3u, j = X & 3u;
    const uint plane = k.width * k.height;
    const float v = source[(c * 16u + i * 4u + j) * plane + y * k.width + x] + base[c * plane + y * k.width + x];
    target[c * plane * 16u + Y * k.width * 4u + X] = saturate(v);
}
