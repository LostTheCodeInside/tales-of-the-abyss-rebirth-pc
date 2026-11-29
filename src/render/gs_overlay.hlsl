// The host UI's overlay on the native renderer's present (n3 S5c, render_device.h OverlayList): Dear ImGui's
// triangles, drawn after the picture into the swapchain image with straight alpha blending. Positions are in display
// units; scale / translate take them to normalised device coordinates (y up, D3D's; the Vulkan vertex shader is
// compiled with -fvk-invert-y). Colours are RGBA8 unorm (OverlayVertex::color, R in the low byte).
// Compiled by DXC to SPIR-V and DXIL (src/render/CMakeLists.txt). Vulkan: push constants, set 0 = the texture
// (binding 0) and an immutable linear clamp sampler (binding 1). Direct3D 12: root constants b0, the texture's view
// t0 in a table, a static linear clamp sampler s0.

struct OverlayConstants
{
    float2 scale;
    float2 translate;
};

[[vk::push_constant]] ConstantBuffer<OverlayConstants> pc : register(b0);
[[vk::binding(0, 0)]] Texture2D<float4> overlayTexture : register(t0);
[[vk::binding(1, 0)]] SamplerState linearClamp : register(s0);

struct OverlayIn
{
    [[vk::location(0)]] float2 position : POSITION;
    [[vk::location(1)]] float2 uv : TEXCOORD0;
    [[vk::location(2)]] float4 color : COLOR;
};

struct OverlayOut
{
    float4 position : SV_Position;
    [[vk::location(0)]] float4 color : COLOR;
    [[vk::location(1)]] float2 uv : TEXCOORD0;
};

OverlayOut vs_overlay(OverlayIn i)
{
    OverlayOut o;
    o.position = float4(i.position * pc.scale + pc.translate, 0.0, 1.0);
    o.color = i.color;
    o.uv = i.uv;
    return o;
}

float4 ps_overlay(OverlayOut i) : SV_Target
{
    return i.color * overlayTexture.Sample(linearClamp, i.uv);
}
