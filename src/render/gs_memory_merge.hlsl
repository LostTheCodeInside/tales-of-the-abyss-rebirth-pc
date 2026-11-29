// Masked writes into the GPU's copy of GS memory (s4g, PS2X_NATIVE_MASKED_WRITE; gs_memory.hlsl has the other passes):
//   cs_merge: CPU writes into pages whose GPU copy is newer, under their bit masks (GSMemory::captureWrites).
// The merge slots follow the CLUT entries in the same buffer (render_device.h kGsMemoryMerge): slot s is a page of
// words (8 KB) then its mask (8 KB); it goes to page (pages[s >> 1] >> (s & 1) * 16) & 511, as a 16-bit half of the
// uint32 array the C++ side fills. size = {2048 words, slots}. Each word becomes (word & ~mask) | (slot word & mask).
// Same root signature and descriptor set as gs_memory.hlsl; binding 1 (the image) is not used.

struct Constants
{
    uint block, bw, psm, flags;
    uint2 origin;
    uint2 size;
    uint scale, palette, height, pad;
    uint4 pages[4];
};

[[vk::push_constant]] ConstantBuffer<Constants> pc : register(b0);
[[vk::binding(0, 0)]] RWByteAddressBuffer mem : register(u0);

static const uint kMerge = (4u << 20u) + 4096u, kMergeSlot = 16384u, kMergeSlots = 32u;

[numthreads(8, 8, 1)]
void cs_merge(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= 2048u || id.y >= pc.size.y || id.y >= kMergeSlots)
        return;
    const uint packed = pc.pages[id.y >> 3u][(id.y >> 1u) & 3u];
    const uint page = (packed >> ((id.y & 1u) * 16u)) & 511u;
    const uint src = kMerge + id.y * kMergeSlot + id.x * 4u;
    const uint mask = mem.Load(src + 8192u);
    if (mask == 0u)
        return;
    const uint a = page * 8192u + id.x * 4u;
    mem.Store(a, (mem.Load(a) & ~mask) | (mem.Load(src) & mask));
}
