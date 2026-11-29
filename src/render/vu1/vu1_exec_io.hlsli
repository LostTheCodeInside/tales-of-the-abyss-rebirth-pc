// The bindings, parameters and I/O of the VU1 interpreter's shaders (vu1_exec.hlsl, the images compiled ahead in
// vu1_image.hlsli, docs/findings/016-vu1-gpu.md).
#ifndef VU1_EXEC_IO_HLSLI
#define VU1_EXEC_IO_HLSLI

struct Vu1Params
{
    uint runCount;
    uint firstRun;
    uint flags; // PARAM_*
    uint pad;
};

[[vk::push_constant]] ConstantBuffer<Vu1Params> params : register(b0);
[[vk::binding(0, 0)]] ByteAddressBuffer g_prog : register(t0);
[[vk::binding(1, 0)]] RWByteAddressBuffer g_runs : register(u0);
[[vk::binding(2, 0)]] RWByteAddressBuffer g_mem : register(u1);
[[vk::binding(3, 0)]] RWByteAddressBuffer g_out : register(u2);

uint vu_io_prog_ld(uint address)
{
    return g_prog.Load(address);
}

uint vu_io_run_ld(uint address)
{
    return g_runs.Load(address);
}

void vu_io_run_st(uint address, uint value)
{
    g_runs.Store(address, value);
}

uint vu_io_mem_ld(uint address)
{
    return g_mem.Load(address);
}

void vu_io_mem_st(uint address, uint value)
{
    g_mem.Store(address, value);
}

void vu_io_out_st(uint address, uint value)
{
    g_out.Store(address, value);
}

#endif
