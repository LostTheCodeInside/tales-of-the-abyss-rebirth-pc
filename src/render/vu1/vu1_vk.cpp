// Vulkan back end of the VU1 shader's test tool: the loader opened at run time (no import library), device-local
// buffers filled through one staging buffer, the dispatches split into submissions of runsPerDispatch runs.
#include "vu1_compute.h"

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include "vu1_exec_spirv.h"
#include "vu1_skin_spirv.h"

#include <chrono>
#include <cstring>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace vu1gpu
{
    namespace
    {
#define VU1_VK_GLOBAL(X) X(vkCreateInstance) X(vkEnumerateInstanceVersion)
#define VU1_VK_INSTANCE(X)                                                                                                 \
    X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties)                                      \
    X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkGetPhysicalDeviceMemoryProperties) X(vkCreateDevice)                     \
    X(vkGetDeviceProcAddr)
#define VU1_VK_DEVICE(X)                                                                                                   \
    X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements)            \
    X(vkAllocateMemory) X(vkFreeMemory) X(vkBindBufferMemory) X(vkMapMemory) X(vkUnmapMemory) X(vkCreateShaderModule)      \
    X(vkDestroyShaderModule) X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) X(vkCreatePipelineLayout)      \
    X(vkDestroyPipelineLayout) X(vkCreateComputePipelines) X(vkDestroyPipeline) X(vkCreateDescriptorPool)                  \
    X(vkDestroyDescriptorPool) X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkCreateCommandPool)                \
    X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) X(vkResetCommandBuffer) X(vkBeginCommandBuffer)                    \
    X(vkEndCommandBuffer) X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdPushConstants) X(vkCmdDispatch)           \
    X(vkCmdCopyBuffer) X(vkCmdFillBuffer) X(vkCmdPipelineBarrier) X(vkQueueSubmit) X(vkCreateFence) X(vkDestroyFence)      \
    X(vkWaitForFences) X(vkResetFences) X(vkCreateQueryPool) X(vkDestroyQueryPool) X(vkCmdResetQueryPool)                 \
    X(vkCmdWriteTimestamp) X(vkGetQueryPoolResults)

        struct Fn
        {
            PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
#define VU1_VK_MEMBER(name) PFN_##name name = nullptr;
            VU1_VK_GLOBAL(VU1_VK_MEMBER)
            VU1_VK_INSTANCE(VU1_VK_MEMBER)
            VU1_VK_DEVICE(VU1_VK_MEMBER)
#undef VU1_VK_MEMBER
        };

        struct Buffer
        {
            VkBuffer buffer = VK_NULL_HANDLE;
            VkDeviceMemory memory = VK_NULL_HANDLE;
            VkDeviceSize size = 0;
        };

        std::string vkError(const char *what, VkResult result)
        {
            return std::string(what) + " failed (VkResult " + std::to_string(static_cast<int>(result)) + ")";
        }

        class VulkanCompute final : public Compute
        {
        public:
            ~VulkanCompute() override
            {
                if (m_device)
                {
                    releaseBuffers();
                    if (m_fence)
                        vk.vkDestroyFence(m_device, m_fence, nullptr);
                    if (m_queries)
                        vk.vkDestroyQueryPool(m_device, m_queries, nullptr);
                    if (m_commandPool)
                        vk.vkDestroyCommandPool(m_device, m_commandPool, nullptr);
                    if (m_descriptorPool)
                        vk.vkDestroyDescriptorPool(m_device, m_descriptorPool, nullptr);
                    if (m_pipeline)
                        vk.vkDestroyPipeline(m_device, m_pipeline, nullptr);
                    if (m_skinPipeline)
                        vk.vkDestroyPipeline(m_device, m_skinPipeline, nullptr);
                    for (VkPipeline image : m_images)
                        vk.vkDestroyPipeline(m_device, image, nullptr);
                    if (m_pipelineLayout)
                        vk.vkDestroyPipelineLayout(m_device, m_pipelineLayout, nullptr);
                    if (m_setLayout)
                        vk.vkDestroyDescriptorSetLayout(m_device, m_setLayout, nullptr);
                    vk.vkDestroyDevice(m_device, nullptr);
                }
                if (m_instance)
                    vk.vkDestroyInstance(m_instance, nullptr);
#ifdef _WIN32
                if (m_library)
                    FreeLibrary(static_cast<HMODULE>(m_library));
#else
                if (m_library)
                    dlclose(m_library);
#endif
            }

            bool init(const std::string &gpu, std::string &error)
            {
#ifdef _WIN32
                m_library = LoadLibraryA("vulkan-1.dll");
                if (m_library)
                    vk.vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
                        reinterpret_cast<void *>(GetProcAddress(static_cast<HMODULE>(m_library), "vkGetInstanceProcAddr")));
#else
                m_library = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
                if (!m_library)
                    m_library = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
                if (m_library)
                    vk.vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(m_library, "vkGetInstanceProcAddr"));
#endif
                if (!vk.vkGetInstanceProcAddr)
                {
                    error = "no Vulkan loader";
                    return false;
                }
#define VU1_VK_LOAD_GLOBAL(name) vk.name = reinterpret_cast<PFN_##name>(vk.vkGetInstanceProcAddr(nullptr, #name));
                VU1_VK_GLOBAL(VU1_VK_LOAD_GLOBAL)
#undef VU1_VK_LOAD_GLOBAL
                VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
                app.pApplicationName = "vu1_gpu";
                app.apiVersion = VK_API_VERSION_1_1;
                VkInstanceCreateInfo instanceInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
                instanceInfo.pApplicationInfo = &app;
                VkResult result = vk.vkCreateInstance(&instanceInfo, nullptr, &m_instance);
                if (result != VK_SUCCESS)
                {
                    error = vkError("vkCreateInstance", result);
                    return false;
                }
#define VU1_VK_LOAD_INSTANCE(name) vk.name = reinterpret_cast<PFN_##name>(vk.vkGetInstanceProcAddr(m_instance, #name));
                VU1_VK_INSTANCE(VU1_VK_LOAD_INSTANCE)
#undef VU1_VK_LOAD_INSTANCE
                uint32_t count = 0;
                vk.vkEnumeratePhysicalDevices(m_instance, &count, nullptr);
                std::vector<VkPhysicalDevice> devices(count);
                vk.vkEnumeratePhysicalDevices(m_instance, &count, devices.data());
                int best = -1;
                int bestScore = -1;
                for (uint32_t i = 0; i < count; ++i)
                {
                    VkPhysicalDeviceProperties properties{};
                    vk.vkGetPhysicalDeviceProperties(devices[i], &properties);
                    int score = 0;
                    if (!gpu.empty())
                        score = std::string(properties.deviceName).find(gpu) != std::string::npos ? 10 : -1;
                    else if (properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
                        score = 4;
                    else if (properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU)
                        score = 3;
                    else if (properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU)
                        score = 2;
                    else
                        score = 1;
                    if (score > bestScore)
                    {
                        bestScore = score;
                        best = static_cast<int>(i);
                    }
                }
                if (best < 0 || bestScore < 0)
                {
                    error = gpu.empty() ? "no Vulkan device" : "no Vulkan device named like " + gpu;
                    return false;
                }
                m_physical = devices[static_cast<size_t>(best)];
                VkPhysicalDeviceProperties properties{};
                vk.vkGetPhysicalDeviceProperties(m_physical, &properties);
                m_name = properties.deviceName;
                m_timestampPeriod = properties.limits.timestampPeriod;
                vk.vkGetPhysicalDeviceMemoryProperties(m_physical, &m_memory);
                uint32_t families = 0;
                vk.vkGetPhysicalDeviceQueueFamilyProperties(m_physical, &families, nullptr);
                std::vector<VkQueueFamilyProperties> familyProps(families);
                vk.vkGetPhysicalDeviceQueueFamilyProperties(m_physical, &families, familyProps.data());
                m_family = ~0u;
                for (uint32_t i = 0; i < families; ++i)
                    if (familyProps[i].queueFlags & VK_QUEUE_COMPUTE_BIT)
                    {
                        m_family = i;
                        m_timestampBits = familyProps[i].timestampValidBits;
                        break;
                    }
                if (m_family == ~0u)
                {
                    error = "no compute queue";
                    return false;
                }
                const float priority = 1.0f;
                VkDeviceQueueCreateInfo queueInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
                queueInfo.queueFamilyIndex = m_family;
                queueInfo.queueCount = 1;
                queueInfo.pQueuePriorities = &priority;
                VkDeviceCreateInfo deviceInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
                deviceInfo.queueCreateInfoCount = 1;
                deviceInfo.pQueueCreateInfos = &queueInfo;
                result = vk.vkCreateDevice(m_physical, &deviceInfo, nullptr, &m_device);
                if (result != VK_SUCCESS)
                {
                    error = vkError("vkCreateDevice", result);
                    return false;
                }
#define VU1_VK_LOAD_DEVICE(name) vk.name = reinterpret_cast<PFN_##name>(vk.vkGetDeviceProcAddr(m_device, #name));
                VU1_VK_DEVICE(VU1_VK_LOAD_DEVICE)
#undef VU1_VK_LOAD_DEVICE
                vk.vkGetDeviceQueue(m_device, m_family, 0, &m_queue);

                VkDescriptorSetLayoutBinding bindings[4]{};
                for (uint32_t i = 0; i < 4; ++i)
                {
                    bindings[i].binding = i;
                    bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                    bindings[i].descriptorCount = 1;
                    bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
                }
                VkDescriptorSetLayoutCreateInfo setInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
                setInfo.bindingCount = 4;
                setInfo.pBindings = bindings;
                if ((result = vk.vkCreateDescriptorSetLayout(m_device, &setInfo, nullptr, &m_setLayout)) != VK_SUCCESS)
                {
                    error = vkError("vkCreateDescriptorSetLayout", result);
                    return false;
                }
                VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
                VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
                layoutInfo.setLayoutCount = 1;
                layoutInfo.pSetLayouts = &m_setLayout;
                layoutInfo.pushConstantRangeCount = 1;
                layoutInfo.pPushConstantRanges = &push;
                if ((result = vk.vkCreatePipelineLayout(m_device, &layoutInfo, nullptr, &m_pipelineLayout)) != VK_SUCCESS)
                {
                    error = vkError("vkCreatePipelineLayout", result);
                    return false;
                }
                const auto t0 = std::chrono::steady_clock::now();
                if (!createPipeline(kVu1ExecSpirv, sizeof(kVu1ExecSpirv), m_pipeline, error) ||
                    !createPipeline(kVu1SkinSpirv, sizeof(kVu1SkinSpirv), m_skinPipeline, error))
                    return false;
                m_pipelineMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4};
                VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
                poolInfo.maxSets = 1;
                poolInfo.poolSizeCount = 1;
                poolInfo.pPoolSizes = &poolSize;
                if ((result = vk.vkCreateDescriptorPool(m_device, &poolInfo, nullptr, &m_descriptorPool)) != VK_SUCCESS)
                {
                    error = vkError("vkCreateDescriptorPool", result);
                    return false;
                }
                VkDescriptorSetAllocateInfo allocInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                allocInfo.descriptorPool = m_descriptorPool;
                allocInfo.descriptorSetCount = 1;
                allocInfo.pSetLayouts = &m_setLayout;
                if ((result = vk.vkAllocateDescriptorSets(m_device, &allocInfo, &m_set)) != VK_SUCCESS)
                {
                    error = vkError("vkAllocateDescriptorSets", result);
                    return false;
                }
                VkCommandPoolCreateInfo commandPoolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
                commandPoolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
                commandPoolInfo.queueFamilyIndex = m_family;
                if ((result = vk.vkCreateCommandPool(m_device, &commandPoolInfo, nullptr, &m_commandPool)) != VK_SUCCESS)
                {
                    error = vkError("vkCreateCommandPool", result);
                    return false;
                }
                VkCommandBufferAllocateInfo commandInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
                commandInfo.commandPool = m_commandPool;
                commandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                commandInfo.commandBufferCount = 1;
                if ((result = vk.vkAllocateCommandBuffers(m_device, &commandInfo, &m_commands)) != VK_SUCCESS)
                {
                    error = vkError("vkAllocateCommandBuffers", result);
                    return false;
                }
                VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
                if ((result = vk.vkCreateFence(m_device, &fenceInfo, nullptr, &m_fence)) != VK_SUCCESS)
                {
                    error = vkError("vkCreateFence", result);
                    return false;
                }
                if (m_timestampBits != 0u)
                {
                    VkQueryPoolCreateInfo queryInfo{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
                    queryInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
                    queryInfo.queryCount = 2;
                    if (vk.vkCreateQueryPool(m_device, &queryInfo, nullptr, &m_queries) != VK_SUCCESS)
                        m_queries = VK_NULL_HANDLE;
                }
                return true;
            }

            std::string name() const override
            {
                char pipeline[64];
                std::snprintf(pipeline, sizeof(pipeline), " (Vulkan, pipeline made in %.0f ms)", m_pipelineMs);
                return m_name + pipeline;
            }

            bool dispatch(const std::vector<uint32_t> &prog, std::vector<uint32_t> &runs, std::vector<uint32_t> &mem,
                          std::vector<uint32_t> &out, uint32_t runCount, uint32_t runsPerDispatch, uint32_t kernelRounds,
                          ComputeTiming &timing, std::string &error, const std::vector<RunGroup> *groups) override
            {
                const auto start = std::chrono::steady_clock::now();
                const VkDeviceSize sizes[4] = {bytes(prog), bytes(runs), bytes(mem), bytes(out)};
                VkDeviceSize total = 0;
                VkDeviceSize offsets[4];
                for (int i = 0; i < 4; ++i)
                {
                    offsets[i] = total;
                    total += sizes[i];
                }
                if (!ensureBuffers(sizes, total, error))
                    return false;
                uint8_t *staging = static_cast<uint8_t *>(m_stagingMap);
                std::memcpy(staging + offsets[0], prog.data(), sizes[0]);
                std::memcpy(staging + offsets[1], runs.data(), sizes[1]);
                std::memcpy(staging + offsets[2], mem.data(), sizes[2]);

                if (runsPerDispatch == 0u)
                    runsPerDispatch = std::max(runCount, 1u);
                const std::vector<RunGroup> chunks = splitGroups(groups, runCount, runsPerDispatch);
                double gpuMs = 0.0;
                bool haveTimestamps = m_queries != VK_NULL_HANDLE;
                for (size_t chunk = 0; chunk < chunks.size(); ++chunk)
                {
                    const uint32_t first = chunks[chunk].first;
                    const uint32_t count = chunks[chunk].count;
                    const VkPipeline image = chunks[chunk].pipeline ? m_images[chunks[chunk].pipeline - 1u] : VK_NULL_HANDLE;
                    const uint32_t rounds = image ? 0u : kernelRounds;
                    const bool upload = chunk == 0u;
                    const bool readback = chunk + 1u == chunks.size();
                    vk.vkResetCommandBuffer(m_commands, 0);
                    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                    vk.vkBeginCommandBuffer(m_commands, &begin);
                    if (upload)
                    {
                        for (int i = 0; i < 3; ++i)
                        {
                            VkBufferCopy copy{offsets[i], 0, sizes[i]};
                            vk.vkCmdCopyBuffer(m_commands, m_staging.buffer, m_buffers[i].buffer, 1, &copy);
                        }
                        vk.vkCmdFillBuffer(m_commands, m_buffers[3].buffer, 0, sizes[3], 0u);
                        barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
                    }
                    if (haveTimestamps)
                    {
                        vk.vkCmdResetQueryPool(m_commands, m_queries, 0, 2);
                        vk.vkCmdWriteTimestamp(m_commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, m_queries, 0);
                    }
                    vk.vkCmdBindDescriptorSets(m_commands, VK_PIPELINE_BIND_POINT_COMPUTE, m_pipelineLayout, 0, 1, &m_set, 0,
                                               nullptr);
                    // The interpreter; with loop kernels, rounds of kernel and interpreter after it, the last one
                    // running what still stops before a loop in the interpreter.
                    for (uint32_t round = 0; round <= rounds && count != 0u; ++round)
                    {
                        if (round != 0u)
                        {
                            computeBarrier();
                            vk.vkCmdBindPipeline(m_commands, VK_PIPELINE_BIND_POINT_COMPUTE, m_skinPipeline);
                            const uint32_t params[4] = {count, first, 0u, 0u};
                            vk.vkCmdPushConstants(m_commands, m_pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params),
                                                  params);
                            vk.vkCmdDispatch(m_commands, count, 1, 1);
                            computeBarrier();
                        }
                        vk.vkCmdBindPipeline(m_commands, VK_PIPELINE_BIND_POINT_COMPUTE, image ? image : m_pipeline);
                        const uint32_t params[4] = {count, first, round < rounds ? kParamKernels : 0u, 0u};
                        vk.vkCmdPushConstants(m_commands, m_pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params), params);
                        vk.vkCmdDispatch(m_commands, (count + 31u) / 32u, 1, 1);
                    }
                    if (haveTimestamps)
                        vk.vkCmdWriteTimestamp(m_commands, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, m_queries, 1);
                    if (readback)
                    {
                        barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                VK_ACCESS_TRANSFER_READ_BIT);
                        for (int i = 1; i < 4; ++i)
                        {
                            VkBufferCopy copy{0, offsets[i], sizes[i]};
                            vk.vkCmdCopyBuffer(m_commands, m_buffers[i].buffer, m_staging.buffer, 1, &copy);
                        }
                        barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                                VK_ACCESS_HOST_READ_BIT);
                    }
                    else
                        barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
                    vk.vkEndCommandBuffer(m_commands);
                    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
                    submit.commandBufferCount = 1;
                    submit.pCommandBuffers = &m_commands;
                    VkResult result = vk.vkQueueSubmit(m_queue, 1, &submit, m_fence);
                    if (result != VK_SUCCESS)
                    {
                        error = vkError("vkQueueSubmit", result);
                        return false;
                    }
                    result = vk.vkWaitForFences(m_device, 1, &m_fence, VK_TRUE, ~0ull);
                    vk.vkResetFences(m_device, 1, &m_fence);
                    if (result != VK_SUCCESS)
                    {
                        error = vkError("vkWaitForFences", result);
                        return false;
                    }
                    if (haveTimestamps)
                    {
                        uint64_t stamps[2] = {};
                        if (vk.vkGetQueryPoolResults(m_device, m_queries, 0, 2, sizeof(stamps), stamps, sizeof(uint64_t),
                                                     VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS)
                        {
                            const uint64_t mask = m_timestampBits >= 64u ? ~0ull : ((1ull << m_timestampBits) - 1ull);
                            gpuMs += static_cast<double>((stamps[1] - stamps[0]) & mask) * m_timestampPeriod / 1.0e6;
                        }
                        else
                            haveTimestamps = false;
                    }
                }
                std::memcpy(runs.data(), staging + offsets[1], sizes[1]);
                std::memcpy(mem.data(), staging + offsets[2], sizes[2]);
                std::memcpy(out.data(), staging + offsets[3], sizes[3]);
                timing.gpuMs = haveTimestamps ? gpuMs : -1.0;
                timing.wallMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
                return true;
            }

        private:
            static VkDeviceSize bytes(const std::vector<uint32_t> &v)
            {
                return static_cast<VkDeviceSize>(v.size()) * 4u;
            }

            uint32_t addPipeline(const void *code, size_t size, std::string &error) override
            {
                VkPipeline pipeline = VK_NULL_HANDLE;
                if (!createPipeline(static_cast<const unsigned char *>(code), size, pipeline, error))
                    return 0u;
                m_images.push_back(pipeline);
                return static_cast<uint32_t>(m_images.size());
            }

            void computeBarrier()
            {
                barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
            }

            bool createPipeline(const unsigned char *code, size_t size, VkPipeline &pipeline, std::string &error)
            {
                VkShaderModuleCreateInfo moduleInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
                moduleInfo.codeSize = size;
                moduleInfo.pCode = reinterpret_cast<const uint32_t *>(code);
                VkShaderModule module = VK_NULL_HANDLE;
                VkResult result = vk.vkCreateShaderModule(m_device, &moduleInfo, nullptr, &module);
                if (result != VK_SUCCESS)
                {
                    error = vkError("vkCreateShaderModule", result);
                    return false;
                }
                VkComputePipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
                pipelineInfo.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                pipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
                pipelineInfo.stage.module = module;
                pipelineInfo.stage.pName = "main";
                pipelineInfo.layout = m_pipelineLayout;
                result = vk.vkCreateComputePipelines(m_device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &pipeline);
                vk.vkDestroyShaderModule(m_device, module, nullptr);
                if (result != VK_SUCCESS)
                {
                    error = vkError("vkCreateComputePipelines", result);
                    return false;
                }
                return true;
            }

            void barrier(VkPipelineStageFlags srcStage, VkAccessFlags srcAccess, VkPipelineStageFlags dstStage,
                         VkAccessFlags dstAccess)
            {
                VkMemoryBarrier memoryBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                memoryBarrier.srcAccessMask = srcAccess;
                memoryBarrier.dstAccessMask = dstAccess;
                vk.vkCmdPipelineBarrier(m_commands, srcStage, dstStage, 0, 1, &memoryBarrier, 0, nullptr, 0, nullptr);
            }

            bool memoryType(uint32_t typeBits, VkMemoryPropertyFlags want, uint32_t &index) const
            {
                for (uint32_t i = 0; i < m_memory.memoryTypeCount; ++i)
                    if ((typeBits & (1u << i)) && (m_memory.memoryTypes[i].propertyFlags & want) == want)
                    {
                        index = i;
                        return true;
                    }
                return false;
            }

            bool makeBuffer(Buffer &buffer, VkDeviceSize size, VkBufferUsageFlags usage, bool host, std::string &error)
            {
                VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
                info.size = size < 16u ? 16u : size;
                info.usage = usage;
                VkResult result = vk.vkCreateBuffer(m_device, &info, nullptr, &buffer.buffer);
                if (result != VK_SUCCESS)
                {
                    error = vkError("vkCreateBuffer", result);
                    return false;
                }
                VkMemoryRequirements req{};
                vk.vkGetBufferMemoryRequirements(m_device, buffer.buffer, &req);
                uint32_t type = 0;
                const VkMemoryPropertyFlags want = host ? (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
                                                        : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
                if (!memoryType(req.memoryTypeBits, want, type) && !memoryType(req.memoryTypeBits, 0u, type))
                {
                    error = "no memory type";
                    return false;
                }
                VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                alloc.allocationSize = req.size;
                alloc.memoryTypeIndex = type;
                if ((result = vk.vkAllocateMemory(m_device, &alloc, nullptr, &buffer.memory)) != VK_SUCCESS)
                {
                    error = vkError("vkAllocateMemory", result);
                    return false;
                }
                vk.vkBindBufferMemory(m_device, buffer.buffer, buffer.memory, 0);
                buffer.size = size;
                return true;
            }

            void freeBuffer(Buffer &buffer)
            {
                if (buffer.buffer)
                    vk.vkDestroyBuffer(m_device, buffer.buffer, nullptr);
                if (buffer.memory)
                    vk.vkFreeMemory(m_device, buffer.memory, nullptr);
                buffer = {};
            }

            void releaseBuffers()
            {
                if (m_stagingMap)
                    vk.vkUnmapMemory(m_device, m_staging.memory);
                m_stagingMap = nullptr;
                freeBuffer(m_staging);
                for (Buffer &buffer : m_buffers)
                    freeBuffer(buffer);
            }

            bool ensureBuffers(const VkDeviceSize sizes[4], VkDeviceSize total, std::string &error)
            {
                bool same = m_staging.size == total;
                for (int i = 0; i < 4; ++i)
                    same = same && m_buffers[i].size == sizes[i];
                if (same)
                    return true;
                releaseBuffers();
                const VkBufferUsageFlags deviceUsage =
                    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                for (int i = 0; i < 4; ++i)
                    if (!makeBuffer(m_buffers[i], sizes[i], deviceUsage, false, error))
                        return false;
                if (!makeBuffer(m_staging, total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, error))
                    return false;
                VkResult result = vk.vkMapMemory(m_device, m_staging.memory, 0, VK_WHOLE_SIZE, 0, &m_stagingMap);
                if (result != VK_SUCCESS)
                {
                    error = vkError("vkMapMemory", result);
                    return false;
                }
                VkDescriptorBufferInfo infos[4];
                VkWriteDescriptorSet writes[4];
                for (int i = 0; i < 4; ++i)
                {
                    infos[i] = {m_buffers[i].buffer, 0, VK_WHOLE_SIZE};
                    writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                    writes[i].dstSet = m_set;
                    writes[i].dstBinding = static_cast<uint32_t>(i);
                    writes[i].descriptorCount = 1;
                    writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                    writes[i].pBufferInfo = &infos[i];
                }
                vk.vkUpdateDescriptorSets(m_device, 4, writes, 0, nullptr);
                return true;
            }

            Fn vk;
            void *m_library = nullptr;
            VkInstance m_instance = VK_NULL_HANDLE;
            VkPhysicalDevice m_physical = VK_NULL_HANDLE;
            VkPhysicalDeviceMemoryProperties m_memory{};
            VkDevice m_device = VK_NULL_HANDLE;
            VkQueue m_queue = VK_NULL_HANDLE;
            uint32_t m_family = 0;
            uint32_t m_timestampBits = 0;
            float m_timestampPeriod = 1.0f;
            std::string m_name;
            double m_pipelineMs = 0.0;
            VkDescriptorSetLayout m_setLayout = VK_NULL_HANDLE;
            VkPipelineLayout m_pipelineLayout = VK_NULL_HANDLE;
            VkPipeline m_pipeline = VK_NULL_HANDLE;
            VkPipeline m_skinPipeline = VK_NULL_HANDLE;
            std::vector<VkPipeline> m_images; // addPipeline
            VkDescriptorPool m_descriptorPool = VK_NULL_HANDLE;
            VkDescriptorSet m_set = VK_NULL_HANDLE;
            VkCommandPool m_commandPool = VK_NULL_HANDLE;
            VkCommandBuffer m_commands = VK_NULL_HANDLE;
            VkFence m_fence = VK_NULL_HANDLE;
            VkQueryPool m_queries = VK_NULL_HANDLE;
            Buffer m_buffers[4];
            Buffer m_staging;
            void *m_stagingMap = nullptr;
        };
    }

    std::unique_ptr<Compute> createVulkanCompute(const std::string &gpu, std::string &error)
    {
        auto compute = std::make_unique<VulkanCompute>();
        if (!compute->init(gpu, error))
            return nullptr;
        return compute;
    }
}
