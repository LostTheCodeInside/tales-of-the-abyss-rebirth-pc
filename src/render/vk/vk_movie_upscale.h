// PS2X_MOVIE_UPSCALE (anime4k-build-1219): the Vulkan device's state for the movie pass (vk_movie_upscale.inc). Included by
// vk_device.cpp inside its namespace, after VkTexture and GpuBuffer. Nothing here is made before the first movie frame.
#pragma once

struct MovieUpscaleState
{
    static constexpr uint32_t kPasses = 21; // gs_anime4k.hlsl kPass 0..20
    static constexpr uint32_t kSlots = 32;  // timing slots (gs_anime4k.hlsl masks with 31) (two timestamps each), far more than submissions in flight
    static constexpr uint32_t kTargetSets = 256;
    // 0 not started, 1 building (worker thread), 2 ready, 3 failed (said once)
    std::atomic<int> build{0};
    std::thread worker;
    std::string buildError; // written by the worker before build = 3
    double buildMs = 0.0;
    VkShaderModule module = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE, targetLayout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipes[kPasses] = {};
    std::atomic<uint32_t> pipelines{0}; // made so far by the worker (the exit line)
    VkDescriptorPool pool = VK_NULL_HANDLE; // the images' set (one at a time) and the per-present target sets, freed when done
    VkDescriptorSet set = VK_NULL_HANDLE;
    std::unique_ptr<VkTexture> merged, source, restored, feat[7], last, statsH, stats;
    GpuBuffer control{};
    std::vector<GpuBuffer> retiring; // control buffers of ended movies until their last submission is done (summary while idle)
    VkQueryPool queries = VK_NULL_HANDLE;
    double tickNs = 0.0;
    uint64_t tickMask = 0;
    bool timing = false;
    uint32_t seq = 0;
    uint32_t w1 = 0, h1 = 0, scale = 0; // the images' size
    bool force = true;                  // the next record runs the network whatever the compare says
    bool off = false;                   // turned off for the session (said once)
    bool deviceChecked = false;
    // the exit line
    uint64_t movies = 0, frames = 0, records = 0, fallbacks = 0, untimed = 0;
    uint32_t slow = 0, timedThisMovie = 0;
    std::vector<float> ms; // the network's GPU ms per run, capped at kMsCap (oldest kept: the p50/p99 of the first ones)
    static constexpr size_t kMsCap = 1u << 16;
    uint64_t dispatchesBase = 0; // network runs counted by control buffers already freed
    bool inMovie = false;
};
