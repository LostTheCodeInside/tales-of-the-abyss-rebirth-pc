// The last step of the native renderer's present on Direct3D 12 (n3 S4c, render_device.h PresentFrame / PresentMerge):
// the picture (present's upload or gs_present.hlsl's merge) drawn with linear filtering into the fit rectangle of the
// swapchain's back buffer (the viewport), as Vulkan's vkCmdBlitImage does there. One triangle covers the viewport.
// Compiled by DXC to DXIL only (root signature: the picture's view t0 in a table, a static linear sampler s0),
// src/render/CMakeLists.txt.

Texture2D<float4> picture : register(t0);
SamplerState linearClamp : register(s0);

struct BlitOut
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

BlitOut vs_blit(uint id : SV_VertexID)
{
    BlitOut o;
    o.uv = float2(float((id << 1) & 2u), float(id & 2u)); // (0, 0), (2, 0), (0, 2)
    o.position = float4(o.uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

float4 ps_blit(BlitOut i) : SV_Target
{
    return float4(picture.SampleLevel(linearClamp, i.uv, 0.0).rgb, 1.0);
}
