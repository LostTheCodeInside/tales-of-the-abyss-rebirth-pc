// PS2X_MOVIE_UPSCALE (anime4k-build-1219): Anime4K mode A for the Sofdec movies on the Vulkan device (movie_upscale.h,
// anime4k/gs_anime4k.hlsl). Included by vk_device.cpp inside its namespace, after the VulkanDevice members it uses.
//
// Movies only. The back end asks movieUpscaleReady() only while a movie plays on the movie-view path; the first ask starts a
// worker thread that makes the shader module and the 21 pipelines (the present keeps the plain picture meanwhile: no hitch),
// a later ask makes the images for that picture size. Nothing exists, and nothing runs, before the first movie frame; the
// images go when the movie ends. Per present (PresentMerge::movieUpscale): the merge writes the movie at the renderer's scale
// into `merged`, pass 0 takes it down to 1x and compares it with the last picture, pass 1 writes the network's indirect
// dispatch (none when nothing changed), passes 2-19 run through it, pass 20 writes the 2x picture into the present's image.
// Failures (no CPU device without force, a pipeline that cannot be made, images that cannot be made, the network over its
// GPU budget 3 movie frames in a row) turn it off for the session with one line: the plain picture, never a stall.

#ifndef TOA_RENDER_NO_A4K_SPIRV
#include "gs_anime4k_cs_spirv.h"
#endif

namespace
{
    constexpr uint32_t kA4kControlWords = 64; // gs_anime4k.hlsl: 0 changed, 1 runs, 2-4 indirect args, 8 + slot ran
    static_assert(8u + MovieUpscaleState::kSlots <= kA4kControlWords, "a ran flag per timing slot (the shader masks the slot with 31)");
}

void VulkanDevice::a4kOff(const std::string &why)
{
    MovieUpscaleState &a = *m_a4k;
    if (a.off)
        return;
    a.off = true;
    ++a.fallbacks;
    std::fprintf(stderr, "[movie-upscale] off for this session: %s; movies are shown as before (bilinear)\n", why.c_str());
}

void VulkanDevice::a4kBuild()
{
    MovieUpscaleState &a = *m_a4k;
#ifdef TOA_RENDER_NO_A4K_SPIRV
    a.buildError = "the shader is not built in (a prebuilt shader dir without gs_anime4k_cs_spirv.h)";
    a.build.store(3, std::memory_order_release);
#else
    const auto t0 = std::chrono::steady_clock::now();
    auto failed = [&](const char *call, VkResult r)
    {
        a.buildError = std::string(call) + " failed (" + resultName(r) + ")";
        a.build.store(3, std::memory_order_release);
    };
    std::vector<uint32_t> words((sizeof(kGsAnime4kCsSpirv) + 3) / 4);
    std::memcpy(words.data(), kGsAnime4kCsSpirv, sizeof(kGsAnime4kCsSpirv));
    VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize = sizeof(kGsAnime4kCsSpirv);
    smi.pCode = words.data();
    VkResult r = vk.vkCreateShaderModule(m_device, &smi, nullptr, &a.module);
    if (r != VK_SUCCESS)
        return a.module = VK_NULL_HANDLE, failed("vkCreateShaderModule", r);
    VkDescriptorSetLayoutBinding b[15]{};
    for (uint32_t i = 0; i < 15; ++i)
    {
        b[i].binding = i;
        b[i].descriptorType = i == 14 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    b[13].binding = 13; // not used by the shader (the target is set 1); kept so the numbers match the HLSL
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = 15;
    li.pBindings = b;
    if ((r = vk.vkCreateDescriptorSetLayout(m_device, &li, nullptr, &a.setLayout)) != VK_SUCCESS)
        return a.setLayout = VK_NULL_HANDLE, failed("vkCreateDescriptorSetLayout", r);
    VkDescriptorSetLayoutBinding tb{};
    tb.binding = 0;
    tb.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    tb.descriptorCount = 1;
    tb.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    li.bindingCount = 1;
    li.pBindings = &tb;
    if ((r = vk.vkCreateDescriptorSetLayout(m_device, &li, nullptr, &a.targetLayout)) != VK_SUCCESS)
        return a.targetLayout = VK_NULL_HANDLE, failed("vkCreateDescriptorSetLayout (target)", r);
    const VkDescriptorSetLayout layouts[2] = {a.setLayout, a.targetLayout};
    VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 32};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 2;
    pli.pSetLayouts = layouts;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &pr;
    if ((r = vk.vkCreatePipelineLayout(m_device, &pli, nullptr, &a.layout)) != VK_SUCCESS)
        return a.layout = VK_NULL_HANDLE, failed("vkCreatePipelineLayout", r);
    for (uint32_t pass = 0; pass < MovieUpscaleState::kPasses; ++pass)
    {
        const VkSpecializationMapEntry entry{0, 0, sizeof(uint32_t)};
        VkSpecializationInfo si{1, &entry, sizeof(uint32_t), &pass};
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = a.module;
        ci.stage.pName = "cs_anime4k";
        ci.stage.pSpecializationInfo = &si;
        ci.layout = a.layout;
        // the pipeline cache is internally synchronized (made without the externally synchronized flag)
        if ((r = vk.vkCreateComputePipelines(m_device, m_pipeCache, 1, &ci, nullptr, &a.pipes[pass])) != VK_SUCCESS)
            return a.pipes[pass] = VK_NULL_HANDLE, failed("vkCreateComputePipelines", r);
        a.pipelines.fetch_add(1, std::memory_order_relaxed);
    }
    a.buildMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    a.build.store(2, std::memory_order_release);
#endif
}

void VulkanDevice::a4kFreeImages(bool movieEnd)
{
    MovieUpscaleState &a = *m_a4k;
    if (a.set)
        defer([this, pool = a.pool, set = a.set] { vk.vkFreeDescriptorSets(m_device, pool, 1, &set); });
    a.set = VK_NULL_HANDLE;
    // VkTexture's release waits for the submission being recorded (defer)
    a.merged.reset(), a.source.reset(), a.restored.reset(), a.last.reset(), a.statsH.reset(), a.stats.reset();
    for (auto &f : a.feat)
        f.reset();
    if (a.control.buffer)
    {
        // when the last submission that used it is done (after its timing reads, deferred earlier): its run count, then the
        // movie's line
        a.retiring.push_back(a.control);
        defer([this, buffer = a.control, movieEnd]() mutable
              {
                  vmaInvalidateAllocation(m_allocator, buffer.allocation, 0, VK_WHOLE_SIZE);
                  m_a4k->dispatchesBase += static_cast<const uint32_t *>(buffer.mapped)[1];
                  auto &r = m_a4k->retiring;
                  r.erase(std::remove_if(r.begin(), r.end(), [&](const GpuBuffer &b) { return b.buffer == buffer.buffer; }), r.end());
                  freeBuffer(buffer);
                  if (movieEnd)
                      a4kSummary("movie end");
              });
    }
    else if (movieEnd)
        a4kSummary("movie end");
    a.control = GpuBuffer{};
    a.w1 = a.h1 = a.scale = 0;
}

bool VulkanDevice::a4kResources(uint32_t w1, uint32_t h1, uint32_t scale)
{
    MovieUpscaleState &a = *m_a4k;
    if (a.set && a.w1 == w1 && a.h1 == h1 && a.scale == scale)
        return true;
    a4kFreeImages();
    if (!a.pool)
    {
        const VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 14u * 4u + MovieUpscaleState::kTargetSets},
                                               {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4u}};
        VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pi.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        pi.maxSets = 4u + MovieUpscaleState::kTargetSets;
        pi.poolSizeCount = 2;
        pi.pPoolSizes = sizes;
        if (vk.vkCreateDescriptorPool(m_device, &pi, nullptr, &a.pool) != VK_SUCCESS)
        {
            a.pool = VK_NULL_HANDLE;
            return false;
        }
    }
    if (!a.queries && !a.timing)
    {
        VkPhysicalDeviceProperties p;
        vk.vkGetPhysicalDeviceProperties(m_physical, &p);
        uint32_t qcount = 0;
        vk.vkGetPhysicalDeviceQueueFamilyProperties(m_physical, &qcount, nullptr);
        std::vector<VkQueueFamilyProperties> families(qcount);
        vk.vkGetPhysicalDeviceQueueFamilyProperties(m_physical, &qcount, families.data());
        const uint32_t bits = m_queueFamily < qcount ? families[m_queueFamily].timestampValidBits : 0u;
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qi.queryCount = 2u * MovieUpscaleState::kSlots;
        if (bits && p.limits.timestampPeriod > 0.0f && vk.vkCreateQueryPool(m_device, &qi, nullptr, &a.queries) == VK_SUCCESS)
        {
            a.timing = true;
            a.tickNs = p.limits.timestampPeriod;
            a.tickMask = bits >= 64u ? ~0ull : ((1ull << bits) - 1ull);
        }
        else
        {
            a.queries = VK_NULL_HANDLE;
            a.timing = true; // asked once: no timestamps, so no GPU budget either (said once)
            std::fprintf(stderr, "[movie-upscale] the queue has no timestamps: no GPU time, no budget check\n");
        }
    }
    const VkImageUsageFlags storage = VK_IMAGE_USAGE_STORAGE_BIT;
    const VkImageAspectFlags color = VK_IMAGE_ASPECT_COLOR_BIT;
    a.merged = createImage(w1 * scale, h1 * scale, VK_FORMAT_R8G8B8A8_UNORM, storage, color);
    a.source = createImage(w1, h1, VK_FORMAT_R8G8B8A8_UNORM, storage, color);
    a.restored = createImage(w1, h1, VK_FORMAT_R16G16B16A16_SFLOAT, storage, color);
    for (auto &f : a.feat)
        f = createImage(w1, h1, VK_FORMAT_R16G16B16A16_SFLOAT, storage, color);
    a.last = createImage(w1, h1, VK_FORMAT_R16G16B16A16_SFLOAT, storage, color);
    a.statsH = createImage(w1, h1, VK_FORMAT_R16G16B16A16_SFLOAT, storage, color);
    a.stats = createImage(w1, h1, VK_FORMAT_R16G16B16A16_SFLOAT, storage, color);
    bool ok = a.merged && a.source && a.restored && a.last && a.statsH && a.stats;
    for (auto &f : a.feat)
        ok = ok && f;
    if (ok && !allocBuffer(kA4kControlWords * 4u, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, true, a.control))
        ok = false;
    if (!ok)
    {
        if (!m_error.empty())
            std::fprintf(stderr, "[movie-upscale] %s\n", m_error.c_str());
        m_error.clear(); // the renderer itself goes on
        a4kFreeImages();
        return false;
    }
    std::memset(a.control.mapped, 0, kA4kControlWords * 4u);
    vmaFlushAllocation(m_allocator, a.control.allocation, 0, VK_WHOLE_SIZE);
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = a.pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &a.setLayout;
    if (vk.vkAllocateDescriptorSets(m_device, &ai, &a.set) != VK_SUCCESS)
    {
        a.set = VK_NULL_HANDLE;
        a4kFreeImages();
        return false;
    }
    VkTexture *const images[14] = {a.merged.get(), a.source.get(), a.restored.get(), a.feat[0].get(), a.feat[1].get(), a.feat[2].get(),
                                   a.feat[3].get(), a.feat[4].get(), a.feat[5].get(), a.feat[6].get(), a.last.get(), a.statsH.get(),
                                   a.stats.get(), a.source.get() /* 13: unused */};
    VkDescriptorImageInfo infos[14];
    for (uint32_t i = 0; i < 14; ++i)
        infos[i] = {VK_NULL_HANDLE, images[i]->view, VK_IMAGE_LAYOUT_GENERAL};
    const VkDescriptorBufferInfo bi{a.control.buffer, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet wr[2]{{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
    wr[0].dstSet = a.set;
    wr[0].descriptorCount = 14;
    wr[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    wr[0].pImageInfo = infos;
    wr[1].dstSet = a.set;
    wr[1].dstBinding = 14;
    wr[1].descriptorCount = 1;
    wr[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    wr[1].pBufferInfo = &bi;
    vk.vkUpdateDescriptorSets(m_device, 2, wr, 0, nullptr);
    a.w1 = w1;
    a.h1 = h1;
    a.scale = scale;
    a.force = true;
    std::fprintf(stderr, "[movie-upscale] images for %ux%u at scale %u (out %ux%u)\n", w1, h1, scale, 2u * w1, 2u * h1);
    return true;
}

bool VulkanDevice::movieUpscaleReady(uint32_t w1, uint32_t h1, uint32_t scale)
{
    if (movie_upscale::mode() == movie_upscale::Mode::Off || !w1 || !h1 || w1 > 1024u || h1 > 1024u || !scale || scale > 8u)
        return false;
    if (!m_a4k)
        m_a4k = std::make_unique<MovieUpscaleState>();
    MovieUpscaleState &a = *m_a4k;
    if (a.off)
        return false;
    if (!a.deviceChecked)
    {
        a.deviceChecked = true;
        VkPhysicalDeviceProperties p;
        vk.vkGetPhysicalDeviceProperties(m_physical, &p);
        if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU && movie_upscale::mode() != movie_upscale::Mode::Force)
        {
            a4kOff(std::string("the Vulkan device is a CPU (") + p.deviceName + ")");
            return false;
        }
        if (p.limits.maxPerStageDescriptorStorageImages < 15u || p.limits.maxDescriptorSetStorageImages < 15u ||
            p.limits.maxPerStageResources < 16u || p.limits.maxComputeWorkGroupInvocations < 64u)
        {
            a4kOff("the device allows too few storage images per shader (needs 15)");
            return false;
        }
    }
    const int state = a.build.load(std::memory_order_acquire);
    if (state == 0)
    {
        a.build.store(1, std::memory_order_relaxed);
        try
        {
            a.worker = std::thread([this] { a4kBuild(); });
        }
        catch (const std::exception &e)
        {
            a.build.store(3, std::memory_order_relaxed);
            a4kOff(std::string("no worker thread (") + e.what() + ")");
        }
        return false;
    }
    if (state == 1)
        return false;
    if (state == 3)
    {
        if (a.worker.joinable())
            a.worker.join();
        a4kOff(a.buildError);
        return false;
    }
    if (a.worker.joinable())
    {
        a.worker.join();
        std::fprintf(stderr, "[movie-upscale] Anime4K mode A ready: %u pipelines in %.1f ms (made beside the present)\n", a.pipelines.load(), a.buildMs);
    }
    if (!a4kResources(w1, h1, scale))
    {
        a4kOff("the images could not be made");
        return false;
    }
    return true;
}

void VulkanDevice::movieUpscaleBegin()
{
    if (movie_upscale::mode() == movie_upscale::Mode::Off)
        return;
    if (!m_a4k)
        m_a4k = std::make_unique<MovieUpscaleState>();
    MovieUpscaleState &a = *m_a4k;
    ++a.movies;
    a.inMovie = true;
    a.slow = 0;
    a.timedThisMovie = 0;
    a.force = true;
}

// Deferred by a4kRecord: runs when that submission is done (its fence), so the timestamps and the run flag (host barrier at its
// end) are in, in submission order.
void VulkanDevice::a4kReadSlot(uint32_t q, const GpuBuffer &control, uint64_t movie, uint64_t fails)
{
    MovieUpscaleState &a = *m_a4k;
    if (fails != m_a4kSubmitFails)
    {
        ++a.untimed; // a submission failed since this run was recorded: its slot may hold an older run's results
        a.slow = 0;  // the run of slow frames is broken by the sample not read
        return;
    }
    uint64_t t[2] = {};
    if (!a.queries || vk.vkGetQueryPoolResults(m_device, a.queries, 2u * q, 2u, sizeof t, t, sizeof t[0], VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
    {
        ++a.untimed;
        a.slow = 0; // the run of slow frames is broken by the sample not read
        return;
    }
    vmaInvalidateAllocation(m_allocator, control.allocation, 0, VK_WHOLE_SIZE);
    const uint32_t ran = static_cast<const uint32_t *>(control.mapped)[8u + q];
    if (!ran)
        return; // the picture stood still: no network run in this slot
    const double ms = static_cast<double>((t[1] - t[0]) & a.tickMask) * a.tickNs / 1e6;
    if (a.ms.size() < MovieUpscaleState::kMsCap)
        a.ms.push_back(static_cast<float>(ms));
    if (movie != a.movies)
        return; // an earlier movie's last runs, retired after the next one began: counted, not judged
    const double budget = movie_upscale::budgetMs();
    if (a.timedThisMovie++ == 0 || budget <= 0.0) // the movie's first run warms caches: not judged
        return;
    a.slow = ms > budget ? a.slow + 1u : 0u;
    if (a.slow >= 3u)
    {
        char why[128];
        std::snprintf(why, sizeof why, "GPU too slow (%.1f ms per movie frame, budget %.1f ms, 3 in a row)", ms, budget);
        a4kOff(why); // the images go at the movie's end (this may run while the present is being recorded)
    }
}

void VulkanDevice::a4kSummary(const char *what, bool idle)
{
    MovieUpscaleState &a = *m_a4k;
    uint64_t runs = a.dispatchesBase; // the control buffers already done with (a movie's is added when its last submission is)
    if (idle)
    {
        // the device is idle: the counts still in buffers are final (each is added to the base when its buffer goes)
        auto add = [&](const GpuBuffer &b)
        {
            vmaInvalidateAllocation(m_allocator, b.allocation, 0, VK_WHOLE_SIZE);
            runs += static_cast<const uint32_t *>(b.mapped)[1];
        };
        if (a.control.buffer)
            add(a.control);
        for (const GpuBuffer &b : a.retiring)
            add(b);
    }
    std::vector<float> s = a.ms;
    std::sort(s.begin(), s.end());
    const auto pct = [&](double q) { return s.empty() ? 0.0 : static_cast<double>(s[std::min(s.size() - 1, static_cast<size_t>(q * static_cast<double>(s.size())))]); };
    std::fprintf(stderr, "[movie-upscale] %s: movies %llu, frames %llu, dispatches %llu, pipelines %u, ms p50 %.2f p99 %.2f (n %zu, untimed %llu), fallbacks %llu\n",
                 what, static_cast<unsigned long long>(a.movies), static_cast<unsigned long long>(a.frames), static_cast<unsigned long long>(runs),
                 a.pipelines.load(std::memory_order_relaxed), pct(0.5), pct(0.99), s.size(), static_cast<unsigned long long>(a.untimed), static_cast<unsigned long long>(a.fallbacks));
}

void VulkanDevice::movieUpscaleEnd()
{
    if (!m_a4k || !m_a4k->inMovie)
        return;
    MovieUpscaleState &a = *m_a4k;
    a.inMovie = false;
    a4kFreeImages(true); // never waits: the movie's line comes when its last submission is done
}

bool VulkanDevice::a4kTargetSet(VkTexture &target, VkDescriptorSet &set)
{
    MovieUpscaleState &a = *m_a4k;
    set = VK_NULL_HANDLE;
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = a.pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &a.targetLayout;
    if (!a.pool || vk.vkAllocateDescriptorSets(m_device, &ai, &set) != VK_SUCCESS)
    {
        set = VK_NULL_HANDLE;
        a4kOff("no descriptor set for the present's picture");
        a4kFreeImages();
        return false;
    }
    const VkDescriptorImageInfo info{VK_NULL_HANDLE, target.view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    wr.dstSet = set;
    wr.descriptorCount = 1;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    wr.pImageInfo = &info;
    vk.vkUpdateDescriptorSets(m_device, 1, &wr, 0, nullptr);
    defer([this, pool = a.pool, set] { vk.vkFreeDescriptorSets(m_device, pool, 1, &set); }); // after this submission is done
    return true;
}

// In m_cmd, right after the merge wrote `merged` (GENERAL); `target` is the present's picture (GENERAL, 2*w1 x 2*h1).
void VulkanDevice::a4kRecord(VkDescriptorSet targetSet)
{
    MovieUpscaleState &a = *m_a4k;
    auto memoryBarrier = [&](bool toHost)
    {
        VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        mb.dstStageMask = toHost ? VK_PIPELINE_STAGE_2_HOST_BIT : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        mb.dstAccessMask = toHost ? VK_ACCESS_2_HOST_READ_BIT : (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.memoryBarrierCount = 1;
        di.pMemoryBarriers = &mb;
        vk.vkCmdPipelineBarrier2(m_cmd, &di);
    };
    for (VkTexture *t : {a.source.get(), a.restored.get(), a.last.get(), a.statsH.get(), a.stats.get(), a.feat[0].get(), a.feat[1].get(),
                         a.feat[2].get(), a.feat[3].get(), a.feat[4].get(), a.feat[5].get(), a.feat[6].get()})
        if (t->layout != VK_IMAGE_LAYOUT_GENERAL)
            barrier(m_cmd, *t, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    memoryBarrier(false); // the merge's write before pass 0
    const uint32_t q = a.seq++ % MovieUpscaleState::kSlots; // read back (deferred) long before the slot comes round again
    const bool timed = a.queries != VK_NULL_HANDLE;
    if (timed)
    {
        vk.vkCmdResetQueryPool(m_cmd, a.queries, 2u * q, 2u);
        vk.vkCmdWriteTimestamp2(m_cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, a.queries, 2u * q);
    }
    const int32_t pc[8] = {static_cast<int32_t>(a.w1), static_cast<int32_t>(a.h1), static_cast<int32_t>(a.scale), a.force ? 1 : 0,
                           static_cast<int32_t>(q), 0, 0, 0};
    const VkDescriptorSet sets[2] = {a.set, targetSet};
    vk.vkCmdBindDescriptorSets(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, a.layout, 0, 2, sets, 0, nullptr);
    vk.vkCmdPushConstants(m_cmd, a.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
    const uint32_t gx = (a.w1 + 7u) / 8u, gy = (a.h1 + 7u) / 8u;
    vk.vkCmdBindPipeline(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, a.pipes[0]);
    vk.vkCmdDispatch(m_cmd, gx, gy, 1);
    memoryBarrier(false);
    vk.vkCmdBindPipeline(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, a.pipes[1]);
    vk.vkCmdDispatch(m_cmd, 1, 1, 1);
    for (uint32_t pass = 2; pass < 20; ++pass)
    {
        memoryBarrier(false); // also the indirect arguments' read
        vk.vkCmdBindPipeline(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, a.pipes[pass]);
        vk.vkCmdDispatchIndirect(m_cmd, a.control.buffer, 8u);
    }
    memoryBarrier(false);
    if (timed)
    {
        vk.vkCmdWriteTimestamp2(m_cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, a.queries, 2u * q + 1u);
        defer([this, q, control = a.control, movie = a.movies, fails = m_a4kSubmitFails] { a4kReadSlot(q, control, movie, fails); });
    }
    vk.vkCmdBindPipeline(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, a.pipes[20]);
    vk.vkCmdDispatch(m_cmd, (2u * a.w1 + 7u) / 8u, (2u * a.h1 + 7u) / 8u, 1);
    memoryBarrier(true); // the run flags and the count for the host
    a.force = false;
    ++a.frames;
}

// The summary at a window detach (the game's end; the process may not destroy the device) and at teardown; idle: the device
// is idle (the counts still in buffers are final), else the counts already retired only.
void VulkanDevice::a4kExitLine(const char *what, bool idle)
{
    if (!m_a4kWindow || movie_upscale::mode() == movie_upscale::Mode::Off)
        return;
    if (!m_a4k)
        std::fprintf(stderr, "[movie-upscale] %s: movies 0, frames 0, dispatches 0, pipelines 0, fallbacks 0 (never asked)\n", what);
    else
        a4kSummary(what, idle);
}

void VulkanDevice::a4kTeardown()
{
    // the device is idle (the destructor waited); nothing of this exists unless a movie asked for it
    if (!m_a4k)
    {
        a4kExitLine("exit");
        return;
    }
    MovieUpscaleState &a = *m_a4k;
    if (a.worker.joinable())
        a.worker.join();
    a4kFreeImages(false); // the device is idle and deferred work runs at once: its run count is added
    a4kExitLine("exit");
    for (VkPipeline &p : a.pipes)
        if (p)
            vk.vkDestroyPipeline(m_device, p, nullptr), p = VK_NULL_HANDLE;
    if (a.queries)
        vk.vkDestroyQueryPool(m_device, a.queries, nullptr);
    if (a.pool)
        vk.vkDestroyDescriptorPool(m_device, a.pool, nullptr);
    if (a.layout)
        vk.vkDestroyPipelineLayout(m_device, a.layout, nullptr);
    if (a.setLayout)
        vk.vkDestroyDescriptorSetLayout(m_device, a.setLayout, nullptr);
    if (a.targetLayout)
        vk.vkDestroyDescriptorSetLayout(m_device, a.targetLayout, nullptr);
    if (a.module)
        vk.vkDestroyShaderModule(m_device, a.module, nullptr);
    a.queries = VK_NULL_HANDLE, a.pool = VK_NULL_HANDLE, a.layout = VK_NULL_HANDLE, a.setLayout = a.targetLayout = VK_NULL_HANDLE, a.module = VK_NULL_HANDLE;
}
