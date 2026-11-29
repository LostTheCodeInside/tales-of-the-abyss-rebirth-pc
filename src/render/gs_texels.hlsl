// A render-to-texture read made on the GPU (finding 011, section 3.16, stage A): a target's raw GS values (exact mode,
// R32U at the output scale) into a texture's RGBA8 texels without a read-back, the centre sample of each scale x scale
// block (the sample GSRenderer::sync copies back), converted the way GSMemory::decodeTexture converts that format
// (TEXA for CT24 and CT16). Compiled by DXC to SPIR-V (Vulkan) and DXIL (Direct3D 12: root constants b0, the two
// views u0 and u1 in one table), src/render/CMakeLists.txt. -D TEXELS_MEAN (SPIR-V only, gs_texels_mean_cs_spirv.h):
// the mean of the 2x2 centre samples instead (TargetTexels::mean, PS2X_NATIVE_BLOOM_1X at an even scale).

struct Constants
{
    int2 origin; // the area's first target pixel (output scale)
    uint2 size;  // texels
    int2 dest;   // the area's first texel
    uint scale;
    uint mode;   // 0 CT32, 1 CT24, 2 CT16 or CT16S (the target holds widened 16-bit pixels)
    uint texa;   // TA0 | TA1 << 8 | AEM << 16
};

[[vk::push_constant]] ConstantBuffer<Constants> pc : register(b0);
[[vk::binding(0, 0)]] RWTexture2D<uint> target : register(u0);
[[vk::binding(1, 0)]] [[vk::image_format("rgba8")]] RWTexture2D<unorm float4> texels : register(u1);

#ifdef TEXELS_MEAN
// At an even scale no sample lies on the GS pixel's centre: that is the corner the four central samples of its block share,
// so the texel is their mean, each converted first, rounded to nearest per channel.
uint4 meanTexel(uint raw)
{
    const bool rgbZero = (raw & 0x00FFFFFFu) == 0u;
    const uint ta0 = pc.texa & 0xFFu, ta1 = (pc.texa >> 8) & 0xFFu;
    const bool aem = ((pc.texa >> 16) & 1u) != 0u;
    uint c = raw;
    if (pc.mode == 1u)
        c = (raw & 0x00FFFFFFu) | ((aem && rgbZero ? 0u : ta0) << 24);
    else if (pc.mode == 2u)
        c = (raw & 0x00FFFFFFu) | (((raw & 0x80000000u) != 0u ? ta1 : (aem && rgbZero ? 0u : ta0)) << 24);
    return uint4(c & 0xFFu, (c >> 8) & 0xFFu, (c >> 16) & 0xFFu, c >> 24);
}
#endif

[numthreads(8, 8, 1)]
void cs_texels(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= pc.size.x || id.y >= pc.size.y)
        return;
#ifdef TEXELS_MEAN
    const int2 at = pc.origin + int2(id.xy * pc.scale + pc.scale / 2u);
    const uint4 sum = meanTexel(target[uint2(at - int2(1, 1))]) + meanTexel(target[uint2(at - int2(0, 1))]) +
                      meanTexel(target[uint2(at - int2(1, 0))]) + meanTexel(target[uint2(at)]);
    texels[uint2(pc.dest + int2(id.xy))] = float4((sum + 2u) >> 2) / 255.0;
#else
    const uint raw = target[uint2(pc.origin + int2(id.xy * pc.scale + pc.scale / 2u))];
    const bool rgbZero = (raw & 0x00FFFFFFu) == 0u;
    const uint ta0 = pc.texa & 0xFFu, ta1 = (pc.texa >> 8) & 0xFFu;
    const bool aem = ((pc.texa >> 16) & 1u) != 0u;
    uint c = raw;
    if (pc.mode == 1u)
        c = (raw & 0x00FFFFFFu) | ((aem && rgbZero ? 0u : ta0) << 24);
    else if (pc.mode == 2u)
        c = (raw & 0x00FFFFFFu) | (((raw & 0x80000000u) != 0u ? ta1 : (aem && rgbZero ? 0u : ta0)) << 24);
    texels[uint2(pc.dest + int2(id.xy))] = float4(c & 0xFFu, (c >> 8) & 0xFFu, (c >> 16) & 0xFFu, c >> 24) / 255.0;
#endif
}
