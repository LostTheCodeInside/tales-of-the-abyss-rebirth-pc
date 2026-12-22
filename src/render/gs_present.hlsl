// The CRTC merge of the native renderer's present on the GPU (n3 S4b, render_device.h PresentMerge): the two read
// circuits' frame buffers, taken from their exact-mode targets (R32U raw GS values at the output scale), merged into
// one RGBA8 picture with the same integer arithmetic as the native back end's compose() on the CPU (PMODE MMOD / ALP /
// SLBG, BGCOLOR, CT24 and CT16 display formats, DISPLAY's offsets and MAGH / MAGV): no read-back. The picture is then
// drawn into the window like any present. Compiled by DXC to SPIR-V (Vulkan) and DXIL (Direct3D 12: root constants
// b0, the three views u0 to u2 in one table), src/render/CMakeLists.txt.

struct Constants
{
    int4 rect1;   // circuit 1: DISPLAY DX, DY, DW, DH (CRTC units)
    uint4 div1;   // MAGH | MAGV << 16 (as divisors), DBX | DBY << 16, the frame buffer's first row in the target, mode
    int4 rect2;   // circuit 2
    uint4 div2;
    int4 origin;  // x0, y0, hstep, vstep: the displayed area
    uint4 size;   // width, height (output pixels), scale, MMOD | SLBG << 1 | ALP << 8 | roomMargin << 16
    uint bgcolor; // RGB
};
// mode: bit 0 the circuit is on, bits 1-2 its format (0 CT32, 1 CT24, 2 CT16 or CT16S).

[[vk::push_constant]] ConstantBuffer<Constants> pc : register(b0);
[[vk::binding(0, 0)]] RWTexture2D<uint> source1 : register(u0);
[[vk::binding(1, 0)]] RWTexture2D<uint> source2 : register(u1);
[[vk::binding(2, 0)]] [[vk::image_format("rgba8")]] RWTexture2D<unorm float4> image : register(u2);

// GSRenderer::packCt16: a 16-bit frame buffer pixel from its widened form in a target.
uint packCt16(uint v)
{
    return ((v >> 3) & 0x1Fu) | (((v >> 11) & 0x1Fu) << 5) | (((v >> 19) & 0x1Fu) << 10) | ((v >> 31) != 0u ? 0x8000u : 0u);
}

// displayPixel: the CRTC's view of the frame buffer formats, as RGBA8.
uint displayPixel(uint format, uint raw)
{
    if (format == 1u)
        return (raw & 0x00FFFFFFu) | 0x80000000u;
    if (format == 2u)
    {
        const uint r = raw & 31u, g = (raw >> 5) & 31u, b = (raw >> 10) & 31u;
        return ((r << 3) | (r >> 2)) | (((g << 3) | (g >> 2)) << 8) | (((b << 3) | (b >> 2)) << 16) |
               ((raw & 0x8000u) != 0u ? 0x80000000u : 0u);
    }
    return raw;
}

// blendChannel: dst + (src - dst) * factor / 255, C division (toward zero), in compose's division-free form.
uint blendChannel(uint src, uint dst, uint factor)
{
    const int x = (int(src) - int(dst)) * int(factor);
    const uint a = uint(x < 0 ? -x : x);
    const int q = int((a + 1u + (a >> 8)) >> 8);
    return uint(int(dst) + (x < 0 ? -q : q));
}

// Whether the circuit covers output pixel `o`, and its displayed colour there.
bool circuitColor(int4 rect, uint4 div, RWTexture2D<uint> source, uint2 o, out uint color)
{
    color = 0u;
    const uint S = pc.size.z;
    const int rx = pc.origin.x + int(o.x / S) * pc.origin.z + pc.origin.z / 2;
    const int ry = pc.origin.y + int(o.y / S) * pc.origin.w + pc.origin.w / 2;
    if ((div.w & 1u) == 0u || rx < rect.x || rx >= rect.x + rect.z || ry < rect.y || ry >= rect.y + rect.w)
        return false;
    const int hdiv = int(div.x & 0xFFFFu), vdiv = int(div.x >> 16);
    const uint bx = (uint((rx - rect.x) / hdiv) + (div.y & 0xFFFFu)) & 0x7FFu;
    const uint by = (uint((ry - rect.y) / vdiv) + (div.y >> 16)) & 0x7FFu;
    const uint format = (div.w >> 1) & 3u;
    uint raw = source[uint2(bx * S + o.x % S, div.z + by * S + o.y % S)];
    if (format == 2u)
        raw = packCt16(raw);
    color = displayPixel(format, raw);
    return true;
}

uint3 mergedColor(uint2 pos)
{
    uint color1, color2;
    const bool m1 = circuitColor(pc.rect1, pc.div1, source1, pos, color1);
    const bool m2 = circuitColor(pc.rect2, pc.div2, source2, pos, color2);
    const bool mmod = (pc.size.w & 1u) != 0u, slbg = (pc.size.w & 2u) != 0u;
    const uint alp = (pc.size.w >> 8) & 0xFFu;
    // Circuit 2 (or BGCOLOR with SLBG, or BGCOLOR where only circuit 1 covers) under circuit 1 blended in by its
    // factor; nothing covering leaves black. Alpha is always 0xFF.
    const uint under = m2 && !slbg ? color2 : (pc.bgcolor & 0x00FFFFFFu);
    const uint base = m1 || m2 ? under : 0u;
    const uint factor = m1 ? (mmod ? alp : min(255u, (color1 >> 24) * 2u)) : 0u;
    const uint r = blendChannel(color1 & 0xFFu, base & 0xFFu, factor);
    const uint g = blendChannel((color1 >> 8) & 0xFFu, (base >> 8) & 0xFFu, factor);
    const uint b = blendChannel((color1 >> 16) & 0xFFu, (base >> 16) & 0xFFu, factor);
    return uint3(r, g, b);
}

// Only Luke's room. Start at the 4:3 boundary and look outwards for a wide
// black wall before this pixel. Leave connected scenery and the entire original
// picture alone. The interval is in original-screen units for all wide ratios.
bool outsideWall(uint2 pos, uint margin)
{
    const uint edge = min(pos.x, pc.size.x - 1u - pos.x);
    const uint stepX = max(1u, (pc.size.x - 2u * margin) / 24u);
    uint dark = 0u;
    [loop]
    for (uint x = margin; x > edge; x -= min(stepX, x))
    {
        const uint probe = pos.x == edge ? x - 1u : pc.size.x - x;
        dark = all(mergedColor(uint2(probe, pos.y)) <= 14u) ? dark + 1u : 0u;
        if (dark >= 3u)
            return true;
    }
    return false;
}

[numthreads(8, 8, 1)]
void cs_merge(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= pc.size.x || id.y >= pc.size.y)
        return;
    const uint margin = pc.size.w >> 16;
    uint3 color = mergedColor(id.xy);
    [branch]
    if (margin && (id.x < margin || id.x >= pc.size.x - margin))
        if (outsideWall(id.xy, margin))
            color = 0u;
    image[id.xy] = float4(color, 255u) / 255.0;
}
