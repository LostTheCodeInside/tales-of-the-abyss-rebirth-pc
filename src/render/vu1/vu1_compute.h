// Minimal compute back ends for the VU1 shader's test tool (docs/findings/016-vu1-gpu.md): upload the decoded program,
// the run records and the VU memories, dispatch vu1_exec once per run, read everything back. Vulkan everywhere (Mesa
// lavapipe on the server), Direct3D 12 on Windows. Kept apart from src/render's device layer until the game's back end
// takes the shader over.
#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace vu1gpu
{
    constexpr uint32_t kParamKernels = 1u; // PARAM_KERNELS of vu1_layout.hlsli

    struct ComputeTiming
    {
        double gpuMs = -1.0; // GPU timestamps around the dispatches, -1 where the queue has none
        double wallMs = 0.0; // submit to readback, uploads included
    };

    struct RunGroup
    {
        uint32_t pipeline = 0;
        uint32_t first = 0;
        uint32_t count = 0;
    };

    class Compute
    {
    public:
        virtual ~Compute() = default;
        virtual std::string name() const = 0;
        // prog: decoded images; runs, mem: in and out; out: packet areas (out.size() words, zeroed first).
        // runsPerDispatch: the runs one submission carries (a long one on a desktop GPU can trip the driver's watchdog).
        // kernelRounds: 0 runs everything in the interpreter (vu1_exec); otherwise runs stop before the loops a kernel
        // takes (RS_KERNEL_PC), and that many rounds of kernel (vu1_skin) and interpreter follow, the last one with no
        // stops.
        // groups (optional): which pipeline runs which runs (0: the interpreter, else addPipeline's index), in order;
        // kernelRounds applies to the interpreter's groups.
        virtual bool dispatch(const std::vector<uint32_t> &prog, std::vector<uint32_t> &runs, std::vector<uint32_t> &mem,
                              std::vector<uint32_t> &out, uint32_t runCount, uint32_t runsPerDispatch,
                              uint32_t kernelRounds, ComputeTiming &timing, std::string &error,
                              const std::vector<RunGroup> *groups = nullptr) = 0;
        // An image compiled ahead (vu1_image.hlsli: SPIR-V for Vulkan, DXIL for Direct3D 12), with the interpreter's
        // bindings; its index for RunGroup, 0 on failure.
        virtual uint32_t addPipeline(const void *code, size_t size, std::string &error) = 0;
    };

    // The submissions of a dispatch: the groups (or every run on the interpreter) cut into at most runsPerDispatch runs;
    // at least one, which uploads and reads back.
    inline std::vector<RunGroup> splitGroups(const std::vector<RunGroup> *groups, uint32_t runCount, uint32_t runsPerDispatch)
    {
        std::vector<RunGroup> all;
        if (groups && !groups->empty())
            all = *groups;
        else
            all.push_back({0u, 0u, runCount});
        std::vector<RunGroup> chunks;
        for (const RunGroup &group : all)
            for (uint32_t done = 0; done < group.count; done += runsPerDispatch)
                chunks.push_back({group.pipeline, group.first + done, std::min(runsPerDispatch, group.count - done)});
        if (chunks.empty())
            chunks.push_back({0u, 0u, 0u});
        return chunks;
    }

    // gpu: a substring of the device's name, or empty (the first discrete GPU, else any; lavapipe last).
    std::unique_ptr<Compute> createVulkanCompute(const std::string &gpu, std::string &error);
#ifdef _WIN32
    std::unique_ptr<Compute> createD3D12Compute(const std::string &gpu, std::string &error);
#endif
}
