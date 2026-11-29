// VU1 programs on the GPU (docs/findings/016-vu1-gpu.md): the CPU side of vu1_exec.hlsl. An image (the 16 KB of VU1
// micro memory a run uses) is decoded once into the shader's pair table; each run is a record of kRunRecordWords words
// (vu1_layout.hlsli) plus its 16 KB of VU memory and an area for the packets it kicks.
#pragma once

#include <cstdint>
#include <string>

namespace vu1gpu
{
    constexpr uint32_t kImageBytes = 0x4000u;
    constexpr uint32_t kImagePairs = kImageBytes / 8u;
    constexpr uint32_t kDecodedPairWords = 8u; // kPairWords of vu1_layout.hlsli
    constexpr uint32_t kRunRecordWords = 512u; // kRunWords
    constexpr uint32_t kDataBytes = 0x4000u;

    // Fills table (kImagePairs * kDecodedPairWords words) from the image with the runtime's own decoder. False (and
    // why) when a pair decodes in a way the shader does not model; a reserved instruction is not a failure (the shader
    // stops a run that reaches it, as the runtime does).
    bool decodeImage(const uint8_t *code, uint32_t *table, std::string *why);

    // The buffers the shader reads and writes, as one dispatch sees them (byte offsets in the run records).
    struct Buffers
    {
        const uint32_t *prog = nullptr;
        uint32_t *runs = nullptr;
        uint32_t *mem = nullptr;
        uint32_t *out = nullptr;
    };

    // vu1_exec.hlsl's code compiled for the CPU: runs record `run` exactly as one shader invocation does (kernels:
    // stopping before a loop a kernel takes, PARAM_KERNELS).
    void runCpu(const Buffers &buffers, uint32_t run, bool kernels = false);

    // vu1_skin.hlsl's code compiled for the CPU: one workgroup, for record `run`.
    void runCpuSkin(const Buffers &buffers, uint32_t run);

    // The HLSL of an image compiled ahead (docs/findings/016-vu1-gpu.md, approach B): vu1_exec.hlsl whose step is a switch
    // over the image's pcs, each pair's decoded words constants, so that the compiler folds the decoding and keeps the
    // registers out of indexed memory. The text holds the game's code: like generated/, it is never published.
    bool imageHlsl(const uint8_t *code, uint64_t hash, std::string &text, std::string *why);

    // The loop entry an image's runs stop at for a kernel (RS_KERNEL_PC), 0 for none.
    uint32_t kernelPcFor(const uint8_t *code);

    // VU cycles (stalls included) and executions per pair of the runs runCpu makes on this thread, while set.
    struct PairProfile
    {
        uint64_t cycles[kImagePairs]{};
        uint64_t count[kImagePairs]{};
    };
    void setProfile(PairProfile *profile);
}
