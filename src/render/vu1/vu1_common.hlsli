// The common subset of HLSL and C++ the VU1 core is written in (docs/findings/016-vu1-gpu.md): the same source is
// the compute shader (vu1_exec.hlsl, compiled by DXC to SPIR-V and DXIL) and a C++ build of it (vu1_gpu.cpp) that
// checks the shader's logic on the CPU. Only 32-bit integers: every float is handled as its bits.
#ifndef VU1_COMMON_HLSLI
#define VU1_COMMON_HLSLI

#ifdef __cplusplus
#include <bit>
#include <cstdint>
typedef uint32_t uint;
#define INOUT(T) T &
#define OUT(T) T &
#define VU1_FN inline
#define VU1_LOOP
static inline uint firstbithigh(uint value)
{
    return value != 0u ? 31u - static_cast<uint>(std::countl_zero(value)) : 0xFFFFFFFFu;
}
static inline uint firstbitlow(uint value)
{
    return value != 0u ? static_cast<uint>(std::countr_zero(value)) : 0xFFFFFFFFu;
}
static inline uint countbits(uint value)
{
    return static_cast<uint>(std::popcount(value));
}
// HLSL's uint4, as far as the kernels use it.
struct uint4
{
    uint v[4];
    uint4() : v{0u, 0u, 0u, 0u} {}
    uint4(uint x, uint y, uint z, uint w) : v{x, y, z, w} {}
    uint &operator[](uint i) { return v[i]; }
    uint operator[](uint i) const { return v[i]; }
};
// A workgroup's shared memory is a member of the struct that runs the group's threads one phase at a time.
#define VU1_GROUPSHARED
#define VU1_ATOMIC_OR(dest, value) ((dest) |= (value))
#define VU1_UNROLL
#else
#define INOUT(T) inout T
#define OUT(T) out T
#define VU1_FN
#define VU1_LOOP [loop]
#define VU1_GROUPSHARED groupshared
#define VU1_ATOMIC_OR(dest, value) InterlockedOr(dest, value)
#define VU1_UNROLL [unroll]
#endif

// VU cycles a pair took (stalls included), for the CPU build's profile (vu1gpu::setProfile); nothing in the shader.
#ifndef VU1_PROFILE_PAIR
#define VU1_PROFILE_PAIR(pc, cycles)
#endif

VU1_FN uint umin2(uint a, uint b)
{
    return a < b ? a : b;
}

VU1_FN uint umax2(uint a, uint b)
{
    return a > b ? a : b;
}

// Sign-extends the low 16 bits (the VU's integer registers are 16 bits wide).
VU1_FN uint sext16(uint value)
{
    return (value & 0x8000u) != 0u ? (value | 0xFFFF0000u) : (value & 0xFFFFu);
}

#endif
