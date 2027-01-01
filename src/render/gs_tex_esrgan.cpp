// PS2X_NATIVE_TEX_UPSCALE=esrgan (gs_tex_esrgan.h): the network on a Vulkan compute device of its own.
#include "gs_tex_esrgan.h"
#if !defined(__APPLE__) // macOS: no network (the mode scales as xbrz2 there)
#define TOA_ESRGAN_VULKAN 1
#include "gs_esrgan_conv_cs_spirv.h"
#include "gs_esrgan_shuffle_cs_spirv.h"

#include <vulkan/vulkan.h>
#include "vk/vk_queue_request.h" // nvcrash-1227
#endif

#include <algorithm>
#include <chrono>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace toa::render
{
    const char *const kEsrganWeightsSha256 = "8a6190da4d58f57b5f280d05d98d9ab4976a96ade9acdfb371fe12a4484da0dc";

#if TOA_ESRGAN_VULKAN
    namespace
    {
        // SHA-256 (FIPS 180-4) of the weights blob.
        std::string sha256Hex(const std::vector<uint8_t> &data)
        {
            static const uint32_t K[64] = {
                0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
                0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
                0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
                0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
                0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
                0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
                0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
            uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
            std::vector<uint8_t> m(data);
            const uint64_t bits = static_cast<uint64_t>(data.size()) * 8u;
            m.push_back(0x80u);
            while (m.size() % 64u != 56u)
                m.push_back(0u);
            for (int i = 7; i >= 0; --i)
                m.push_back(static_cast<uint8_t>(bits >> (8 * i)));
            const auto rotr = [](uint32_t x, int n) { return (x >> n) | (x << (32 - n)); };
            for (size_t at = 0; at < m.size(); at += 64u)
            {
                uint32_t w[64];
                for (int i = 0; i < 16; ++i)
                    w[i] = (uint32_t{m[at + 4 * i]} << 24) | (uint32_t{m[at + 4 * i + 1]} << 16) | (uint32_t{m[at + 4 * i + 2]} << 8) |
                           m[at + 4 * i + 3];
                for (int i = 16; i < 64; ++i)
                {
                    const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
                    const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
                    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
                }
                uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
                for (int i = 0; i < 64; ++i)
                {
                    const uint32_t t1 = hh + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
                    const uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
                    hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
                }
                h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
            }
            char out[65];
            for (int i = 0; i < 8; ++i)
                std::snprintf(out + 8 * i, 9, "%08x", h[i]);
            return std::string(out, 64);
        }

        // The blob's layout (gs_esrgan.hlsl's EsrganConstants per layer): conv0 3->64 + PReLU, 16 x (64->64 + PReLU), conv 64->48.
        struct Layer
        {
            uint32_t weights, bias, prelu, inC, outC;
        };
        std::array<Layer, 18> layers()
        {
            std::array<Layer, 18> l{};
            uint32_t at = 0;
            for (uint32_t i = 0; i < 18u; ++i)
            {
                const uint32_t in = i == 0u ? 3u : 64u, out = i == 17u ? 48u : 64u;
                l[i].weights = at;
                at += out * in * 9u;
                l[i].bias = at;
                at += out;
                l[i].prelu = i == 17u ? 0xffffffffu : at;
                at += i == 17u ? 0u : out;
                l[i].inC = in;
                l[i].outC = out;
            }
            return l; // at == kEsrganFloats
        }

        struct Constants
        {
            uint32_t weights, bias, prelu, inC, outC, width, height, row0;
        };

#define TOA_ESR_GLOBAL(X) X(vkCreateInstance)
#define TOA_ESR_INSTANCE(X) \
    X(vkDestroyInstance) \
    X(vkEnumeratePhysicalDevices) \
    X(vkGetPhysicalDeviceProperties) \
    X(vkGetPhysicalDeviceQueueFamilyProperties) \
    X(vkGetPhysicalDeviceMemoryProperties) \
    X(vkCreateDevice) \
    X(vkGetDeviceProcAddr)
#define TOA_ESR_DEVICE(X) \
    X(vkDestroyDevice) \
    X(vkGetDeviceQueue) \
    X(vkCreateBuffer) \
    X(vkDestroyBuffer) \
    X(vkGetBufferMemoryRequirements) \
    X(vkAllocateMemory) \
    X(vkFreeMemory) \
    X(vkBindBufferMemory) \
    X(vkMapMemory) \
    X(vkCreateShaderModule) \
    X(vkDestroyShaderModule) \
    X(vkCreateDescriptorSetLayout) \
    X(vkDestroyDescriptorSetLayout) \
    X(vkCreatePipelineLayout) \
    X(vkDestroyPipelineLayout) \
    X(vkCreateComputePipelines) \
    X(vkDestroyPipeline) \
    X(vkCreateDescriptorPool) \
    X(vkDestroyDescriptorPool) \
    X(vkAllocateDescriptorSets) \
    X(vkUpdateDescriptorSets) \
    X(vkCreateCommandPool) \
    X(vkDestroyCommandPool) \
    X(vkAllocateCommandBuffers) \
    X(vkBeginCommandBuffer) \
    X(vkEndCommandBuffer) \
    X(vkResetCommandBuffer) \
    X(vkCmdBindPipeline) \
    X(vkCmdBindDescriptorSets) \
    X(vkCmdPushConstants) \
    X(vkCmdDispatch) \
    X(vkCmdPipelineBarrier) \
    X(vkCmdCopyBuffer) \
    X(vkCreateFence) \
    X(vkDestroyFence) \
    X(vkResetFences) \
    X(vkWaitForFences) \
    X(vkQueueSubmit) \
    X(vkDeviceWaitIdle)
    }

    struct EsrganNet::Impl
    {
        void *library = nullptr;
        PFN_vkGetInstanceProcAddr getInstanceProcAddr = nullptr;
#define TOA_ESR_MEMBER(name) PFN_##name name = nullptr;
        TOA_ESR_GLOBAL(TOA_ESR_MEMBER)
        TOA_ESR_INSTANCE(TOA_ESR_MEMBER)
        TOA_ESR_DEVICE(TOA_ESR_MEMBER)
#undef TOA_ESR_MEMBER
        VkInstance instance = VK_NULL_HANDLE;
        VkPhysicalDevice physical = VK_NULL_HANDLE;
        VkDevice device = VK_NULL_HANDLE;
        VkQueue queue = VK_NULL_HANDLE;
        uint32_t family = 0;
        VkPhysicalDeviceMemoryProperties memory{};
        struct Buf
        {
            VkBuffer buffer = VK_NULL_HANDLE;
            VkDeviceMemory memory = VK_NULL_HANDLE;
            VkDeviceSize size = 0;
            void *mapped = nullptr;
        };
        Buf weights, actA, actB, input, output, staging;
        VkShaderModule convModule = VK_NULL_HANDLE, shuffleModule = VK_NULL_HANDLE;
        VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
        VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
        VkPipeline conv = VK_NULL_HANDLE, shuffle = VK_NULL_HANDLE;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        VkDescriptorSet sets[4] = {}; // input -> A, A -> B, B -> A, B -> output
        VkCommandPool commandPool = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        std::string name, error;
        bool broken = false;
        bool shared = false; // the device is the kept one (openDevice)
        VkQueueRequest request;
        bool paceStopped = false;     // the last run stopped at its pace's word
        double msPerUnit = 1.0e-7;    // paced runner: GPU ms per (row x column x in x out channel) of a convolution, mean
        bool hung = false; // a fence wait timed out: the work may still run, so nothing of the device is touched again

        ~Impl()
        {
            if (shared && (hung || broken))
                giveUp();
            if (hung)
                return; // leak the device, instance and loader rather than hang the exit in vkDeviceWaitIdle
            if (device)
            {
                std::unique_lock<std::mutex> lk(keeper().queueMu);
                vkDeviceWaitIdle(device);
                lk.unlock();
                if (fence) vkDestroyFence(device, fence, nullptr);
                if (commandPool) vkDestroyCommandPool(device, commandPool, nullptr);
                if (pool) vkDestroyDescriptorPool(device, pool, nullptr);
                if (conv) vkDestroyPipeline(device, conv, nullptr);
                if (shuffle) vkDestroyPipeline(device, shuffle, nullptr);
                if (pipelineLayout) vkDestroyPipelineLayout(device, pipelineLayout, nullptr);
                if (setLayout) vkDestroyDescriptorSetLayout(device, setLayout, nullptr);
                if (convModule) vkDestroyShaderModule(device, convModule, nullptr);
                if (shuffleModule) vkDestroyShaderModule(device, shuffleModule, nullptr);
                for (Buf *b : {&weights, &actA, &actB, &input, &output, &staging})
                {
                    if (b->buffer) vkDestroyBuffer(device, b->buffer, nullptr);
                    if (b->memory) vkFreeMemory(device, b->memory, nullptr);
                }
                if (!shared)
                    vkDestroyDevice(device, nullptr);
            }
            if (shared)
                return; // the device, the instance and the loader stay
            if (instance)
                vkDestroyInstance(instance, nullptr);
#ifdef _WIN32
            if (library) FreeLibrary(static_cast<HMODULE>(library));
#else
            if (library) dlclose(library);
#endif
        }

        bool fail(const char *what, VkResult r = VK_SUCCESS)
        {
            char text[160];
            if (r != VK_SUCCESS)
                std::snprintf(text, sizeof text, "%s (VkResult %d)", what, static_cast<int>(r));
            else
                std::snprintf(text, sizeof text, "%s", what);
            error = text;
            return false;
        }

        bool load()
        {
#ifdef _WIN32
            library = LoadLibraryA("vulkan-1.dll");
            if (library)
                getInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
                    reinterpret_cast<void *>(GetProcAddress(static_cast<HMODULE>(library), "vkGetInstanceProcAddr")));
#elif defined(__APPLE__)
            return fail("not on macOS");
#else
            library = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
            if (!library)
                library = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
            if (library)
                getInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(library, "vkGetInstanceProcAddr"));
#endif
            if (!getInstanceProcAddr)
                return fail("no Vulkan loader");
#define TOA_ESR_LOAD(name) name = reinterpret_cast<PFN_##name>(getInstanceProcAddr(nullptr, #name));
            TOA_ESR_GLOBAL(TOA_ESR_LOAD)
#undef TOA_ESR_LOAD
            return vkCreateInstance != nullptr || fail("the loader has no vkCreateInstance");
        }

        uint32_t memoryType(uint32_t bits, VkMemoryPropertyFlags want) const
        {
            for (uint32_t i = 0; i < memory.memoryTypeCount; ++i)
                if ((bits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & want) == want)
                    return i;
            return ~0u;
        }

        bool makeBuffer(Buf &b, VkDeviceSize size, bool host)
        {
            VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bi.size = size;
            bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            VkResult r = vkCreateBuffer(device, &bi, nullptr, &b.buffer);
            if (r != VK_SUCCESS)
                return fail("vkCreateBuffer", r);
            VkMemoryRequirements req{};
            vkGetBufferMemoryRequirements(device, b.buffer, &req);
            uint32_t type = host ? memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
                                 : memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            if (type == ~0u && !host)
                type = memoryType(req.memoryTypeBits, 0u);
            if (type == ~0u)
                return fail("no memory type for a buffer");
            VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            ai.allocationSize = req.size;
            ai.memoryTypeIndex = type;
            if ((r = vkAllocateMemory(device, &ai, nullptr, &b.memory)) != VK_SUCCESS)
                return fail("vkAllocateMemory", r);
            if ((r = vkBindBufferMemory(device, b.buffer, b.memory, 0)) != VK_SUCCESS)
                return fail("vkBindBufferMemory", r);
            if (host && (r = vkMapMemory(device, b.memory, 0, VK_WHOLE_SIZE, 0, &b.mapped)) != VK_SUCCESS)
                return fail("vkMapMemory", r);
            b.size = size;
            return true;
        }

        // The kept device: `kept` holds nothing but the loader, the instance and the device.
        struct Keeper
        {
            std::mutex mu;
            std::mutex queueMu; // the kept device has one queue: submits and idle waits of two networks (a renderer made again) take turns
            Impl *kept = nullptr;
            bool tried = false;
            std::string why;
        };
        static Keeper &keeper()
        {
            static Keeper *const k = new Keeper; // never freed, as the device
            return *k;
        }

        // The renderer asks in front of its own device; without a renderer (the texture bake tool, other systems) the first network does.
        static void openKept(bool wanted, bool renderer)
        {
            Keeper &k = keeper();
            std::lock_guard<std::mutex> lk(k.mu);
            if (k.tried)
                return;
            k.tried = true;
            if (!wanted)
            {
                k.why = "AI textures were off at the start: on from the next start of the game";
                return;
            }
            const auto from = std::chrono::steady_clock::now();
            Impl *const made = new Impl; // not freed when it fails either: its queue request may be in an overlay's hands
            if (made->makeDevice())
                k.kept = made;
            else
                k.why = made->error;
            if (renderer)
                std::fprintf(stderr, "[tex-upscale] network device before the renderer's: %s, %.0f ms\n", k.kept ? made->name.c_str() : k.why.c_str(),
                             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count());
        }

        void giveUp() // the GPU work of this device failed or hangs: no network any more in this run, as no second device is made
        {
            Keeper &k = keeper();
            std::lock_guard<std::mutex> lk(k.mu);
            k.kept = nullptr;
            k.why = "the network's device failed before in this run";
        }

        bool takeKept()
        {
            openKept(true, false);
            Keeper &k = keeper();
            std::lock_guard<std::mutex> lk(k.mu);
            if (!k.kept)
                return fail(k.why.c_str());
            const Impl &from = *k.kept;
            library = from.library;
            getInstanceProcAddr = from.getInstanceProcAddr;
#define TOA_ESR_COPY(name) name = from.name;
            TOA_ESR_GLOBAL(TOA_ESR_COPY)
            TOA_ESR_INSTANCE(TOA_ESR_COPY)
            TOA_ESR_DEVICE(TOA_ESR_COPY)
#undef TOA_ESR_COPY
            instance = from.instance;
            physical = from.physical;
            device = from.device;
            queue = from.queue;
            family = from.family;
            memory = from.memory;
            name = from.name;
            shared = true;
            return true;
        }

        bool makeDevice()
        {
            if (!load())
                return false;
            VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
            app.pApplicationName = "toa-tex-upscale";
            app.apiVersion = VK_API_VERSION_1_1;
            VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
            ici.pApplicationInfo = &app;
            VkResult r = vkCreateInstance(&ici, nullptr, &instance);
            if (r != VK_SUCCESS)
                return fail("vkCreateInstance", r);
#define TOA_ESR_LOAD(name) name = reinterpret_cast<PFN_##name>(getInstanceProcAddr(instance, #name));
            TOA_ESR_INSTANCE(TOA_ESR_LOAD)
#undef TOA_ESR_LOAD
            uint32_t count = 0;
            vkEnumeratePhysicalDevices(instance, &count, nullptr);
            std::vector<VkPhysicalDevice> all(count);
            if (!count || vkEnumeratePhysicalDevices(instance, &count, all.data()) < 0)
                return fail("no Vulkan device");
            // The first discrete GPU, else integrated, else virtual, else any (a CPU driver).
            int best = -1, bestRank = 99;
            for (uint32_t i = 0; i < count; ++i)
            {
                VkPhysicalDeviceProperties p{};
                vkGetPhysicalDeviceProperties(all[i], &p);
                if (p.apiVersion < VK_API_VERSION_1_1)
                    continue; // the shaders are SPIR-V 1.3 (Vulkan 1.1)
                const int rank = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 0
                                 : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 1
                                 : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU ? 2 : 3;
                uint32_t families = 0;
                vkGetPhysicalDeviceQueueFamilyProperties(all[i], &families, nullptr);
                std::vector<VkQueueFamilyProperties> fp(families);
                vkGetPhysicalDeviceQueueFamilyProperties(all[i], &families, fp.data());
                for (uint32_t f = 0; f < families; ++f)
                    if ((fp[f].queueFlags & VK_QUEUE_COMPUTE_BIT) && rank < bestRank)
                    {
                        best = static_cast<int>(i);
                        bestRank = rank;
                        family = f;
                        name = p.deviceName;
                        break;
                    }
            }
            if (best < 0)
                return fail("no Vulkan device with a compute queue");
            physical = all[static_cast<size_t>(best)];
            vkGetPhysicalDeviceMemoryProperties(physical, &memory);
            VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
            dci.queueCreateInfoCount = 1;
            dci.pQueueCreateInfos = request.set(family, 1, 0.0f);
            if ((r = vkCreateDevice(physical, &dci, nullptr, &device)) != VK_SUCCESS)
                return fail("vkCreateDevice", r);
#define TOA_ESR_LOAD(name) name = reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(device, #name));
            TOA_ESR_DEVICE(TOA_ESR_LOAD)
#undef TOA_ESR_LOAD
            vkGetDeviceQueue(device, family, 0, &queue);
            return true;
        }

        bool init()
        {
            VkResult r = VK_SUCCESS;
            if (!takeKept())
                return false;

            const VkDeviceSize side2 = VkDeviceSize{side} * side * sizeof(float);
            if (!makeBuffer(weights, VkDeviceSize{kEsrganFloats} * sizeof(float), false) || !makeBuffer(actA, 64u * side2, false) ||
                !makeBuffer(actB, 64u * side2, false) || !makeBuffer(input, 3u * side2, false) || !makeBuffer(output, 48u * side2, false) ||
                !makeBuffer(staging, std::max<VkDeviceSize>(VkDeviceSize{kEsrganFloats} * sizeof(float), 48u * side2), true))
                return false;

            VkShaderModuleCreateInfo si{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            si.codeSize = sizeof(kGsEsrganConvCsSpirv);
            si.pCode = reinterpret_cast<const uint32_t *>(kGsEsrganConvCsSpirv);
            if ((r = vkCreateShaderModule(device, &si, nullptr, &convModule)) != VK_SUCCESS)
                return fail("vkCreateShaderModule", r);
            si.codeSize = sizeof(kGsEsrganShuffleCsSpirv);
            si.pCode = reinterpret_cast<const uint32_t *>(kGsEsrganShuffleCsSpirv);
            if ((r = vkCreateShaderModule(device, &si, nullptr, &shuffleModule)) != VK_SUCCESS)
                return fail("vkCreateShaderModule", r);
            VkDescriptorSetLayoutBinding bind[4]{};
            for (uint32_t i = 0; i < 4u; ++i)
            {
                bind[i].binding = i;
                bind[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                bind[i].descriptorCount = 1;
                bind[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            }
            VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            li.bindingCount = 4;
            li.pBindings = bind;
            if ((r = vkCreateDescriptorSetLayout(device, &li, nullptr, &setLayout)) != VK_SUCCESS)
                return fail("vkCreateDescriptorSetLayout", r);
            VkPushConstantRange pc{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Constants)};
            VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
            pli.setLayoutCount = 1;
            pli.pSetLayouts = &setLayout;
            pli.pushConstantRangeCount = 1;
            pli.pPushConstantRanges = &pc;
            if ((r = vkCreatePipelineLayout(device, &pli, nullptr, &pipelineLayout)) != VK_SUCCESS)
                return fail("vkCreatePipelineLayout", r);
            VkComputePipelineCreateInfo ci[2]{};
            for (int i = 0; i < 2; ++i)
            {
                ci[i].sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
                ci[i].stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                ci[i].stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
                ci[i].stage.module = i == 0 ? convModule : shuffleModule;
                ci[i].stage.pName = i == 0 ? "cs_conv" : "cs_shuffle";
                ci[i].layout = pipelineLayout;
            }
            VkPipeline pipes[2] = {};
            if ((r = vkCreateComputePipelines(device, VK_NULL_HANDLE, 2, ci, nullptr, pipes)) != VK_SUCCESS)
                return fail("vkCreateComputePipelines", r);
            conv = pipes[0];
            shuffle = pipes[1];
            VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 16};
            VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            dpi.maxSets = 4;
            dpi.poolSizeCount = 1;
            dpi.pPoolSizes = &ps;
            if ((r = vkCreateDescriptorPool(device, &dpi, nullptr, &pool)) != VK_SUCCESS)
                return fail("vkCreateDescriptorPool", r);
            VkDescriptorSetLayout layoutsFor[4] = {setLayout, setLayout, setLayout, setLayout};
            VkDescriptorSetAllocateInfo dsa{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            dsa.descriptorPool = pool;
            dsa.descriptorSetCount = 4;
            dsa.pSetLayouts = layoutsFor;
            if ((r = vkAllocateDescriptorSets(device, &dsa, sets)) != VK_SUCCESS)
                return fail("vkAllocateDescriptorSets", r);
            const Buf *wiring[4][2] = {{&input, &actA}, {&actA, &actB}, {&actB, &actA}, {&actB, &output}};
            for (int s = 0; s < 4; ++s)
            {
                VkDescriptorBufferInfo info[4] = {{weights.buffer, 0, VK_WHOLE_SIZE},
                                                  {wiring[s][0]->buffer, 0, VK_WHOLE_SIZE},
                                                  {wiring[s][1]->buffer, 0, VK_WHOLE_SIZE},
                                                  {input.buffer, 0, VK_WHOLE_SIZE}};
                VkWriteDescriptorSet wr[4]{};
                for (uint32_t i = 0; i < 4u; ++i)
                {
                    wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                    wr[i].dstSet = sets[s];
                    wr[i].dstBinding = i;
                    wr[i].descriptorCount = 1;
                    wr[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                    wr[i].pBufferInfo = &info[i];
                }
                vkUpdateDescriptorSets(device, 4, wr, 0, nullptr);
            }
            VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            cpi.queueFamilyIndex = family;
            if ((r = vkCreateCommandPool(device, &cpi, nullptr, &commandPool)) != VK_SUCCESS)
                return fail("vkCreateCommandPool", r);
            VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            cai.commandPool = commandPool;
            cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cai.commandBufferCount = 1;
            if ((r = vkAllocateCommandBuffers(device, &cai, &cmd)) != VK_SUCCESS)
                return fail("vkAllocateCommandBuffers", r);
            VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            if ((r = vkCreateFence(device, &fi, nullptr, &fence)) != VK_SUCCESS)
                return fail("vkCreateFence", r);
            return true;
        }

        void barrier(VkAccessFlags src, VkPipelineStageFlags srcStage, VkAccessFlags dst, VkPipelineStageFlags dstStage)
        {
            VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            mb.srcAccessMask = src;
            mb.dstAccessMask = dst;
            vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 1, &mb, 0, nullptr, 0, nullptr);
        }

        uint32_t side = kEsrganTile; // the largest run the buffers hold
        uint64_t waitNs = 10'000'000'000ull; // submitWait's limit: 10 s, more for a large run (run())

        // Records `body` into the command buffer, submits it and waits for this device's fence (worker thread only).
        template <typename F>
        bool submitWait(F &&body)
        {
            vkResetCommandBuffer(cmd, 0);
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            VkResult r = vkBeginCommandBuffer(cmd, &bi);
            if (r != VK_SUCCESS)
                return fail("vkBeginCommandBuffer", r);
            body();
            if ((r = vkEndCommandBuffer(cmd)) != VK_SUCCESS)
                return fail("vkEndCommandBuffer", r);
            VkSubmitInfo sub{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            sub.commandBufferCount = 1;
            sub.pCommandBuffers = &cmd;
            {
                std::lock_guard<std::mutex> lk(keeper().queueMu);
                r = vkQueueSubmit(queue, 1, &sub, fence);
            }
            if (r != VK_SUCCESS)
                return fail("vkQueueSubmit", r);
            r = vkWaitForFences(device, 1, &fence, VK_TRUE, waitNs); // a hung device stops the mode
            if (r == VK_TIMEOUT)
            {
                hung = true; // the fence is still pending: never reset it (or wait for the device) again
                return fail("vkWaitForFences", r);
            }
            vkResetFences(device, 1, &fence);
            return r == VK_SUCCESS || fail("vkWaitForFences", r);
        }

        bool upload(const std::vector<float> &w)
        {
            std::memcpy(staging.mapped, w.data(), w.size() * sizeof(float));
            return submitWait([&] {
                VkBufferCopy c{0, 0, w.size() * sizeof(float)};
                vkCmdCopyBuffer(cmd, staging.buffer, weights.buffer, 1, &c);
            });
        }

        // planar RGB (3 x h x w, 0..1) through the network: 3 x 4h x 4w in `out`; with `pace`, in slices.
        bool run(const std::vector<float> &rgb, uint32_t w, uint32_t h, std::vector<float> &out, const EsrganPace *pace = nullptr)
        {
            static const std::array<Layer, 18> L = layers();
            if (pace && pace->slice)
                return runSliced(L, rgb, w, h, out, *pace);
            const VkDeviceSize inBytes = rgb.size() * sizeof(float), outBytes = VkDeviceSize{3u} * 16u * w * h * sizeof(float);
            std::memcpy(staging.mapped, rgb.data(), inBytes);
            // 10 s plus 2 ms a texel (a software device runs a 32x32 picture in about 0.7 s; a GPU in a few ms).
            waitNs = 10'000'000'000ull + 2'000'000ull * w * h;
            const auto groups = [](uint32_t n) { return (n + 7u) / 8u; };
            const bool ok = submitWait([&] {
                VkBufferCopy c{0, 0, inBytes};
                vkCmdCopyBuffer(cmd, staging.buffer, input.buffer, 1, &c);
                barrier(VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, conv);
                for (uint32_t i = 0; i < 18u; ++i)
                {
                    const uint32_t set = i == 0u ? 0u : i == 17u ? 1u : (i % 2u == 1u ? 1u : 2u);
                    // conv0: input -> A; odd body convs A -> B, even B -> A (the 16th ends in A); conv17: A -> B.
                    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 0, 1, &sets[set], 0, nullptr);
                    const Constants k{L[i].weights, L[i].bias, L[i].prelu, L[i].inC, L[i].outC, w, h, 0u};
                    vkCmdPushConstants(cmd, pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof k, &k);
                    vkCmdDispatch(cmd, groups(w), groups(h), L[i].outC);
                    barrier(VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                }
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, shuffle);
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 0, 1, &sets[3], 0, nullptr);
                const Constants k{0u, 0u, 0xffffffffu, 48u, 3u, w, h, 0u};
                vkCmdPushConstants(cmd, pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof k, &k);
                vkCmdDispatch(cmd, groups(4u * w), groups(4u * h), 3u);
                barrier(VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                VkBufferCopy back{0, 0, outBytes};
                vkCmdCopyBuffer(cmd, output.buffer, staging.buffer, 1, &back);
                barrier(VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_HOST_READ_BIT, VK_PIPELINE_STAGE_HOST_BIT);
            });
            if (!ok)
                return false;
            out.resize(static_cast<size_t>(outBytes / sizeof(float)));
            std::memcpy(out.data(), staging.mapped, outBytes);
            return true;
        }

        // The same run as slices: the input copy goes with the first, each convolution in bands of kEsrganBand rows (a
        // band reads the layer before, written whole by earlier slices; a barrier opens every slice), then the shuffle and
        // the copy back. Same dispatches per texel as one run: the result is the same bytes.
        bool runSliced(const std::array<Layer, 18> &L, const std::vector<float> &rgb, uint32_t w, uint32_t h, std::vector<float> &out,
                       const EsrganPace &pace)
        {
            const VkDeviceSize inBytes = rgb.size() * sizeof(float), outBytes = VkDeviceSize{3u} * 16u * w * h * sizeof(float);
            std::memcpy(staging.mapped, rgb.data(), inBytes);
            waitNs = 10'000'000'000ull + 2'000'000ull * w * h;
            const auto groups = [](uint32_t n) { return (n + 7u) / 8u; };
            bool first = true;
            const auto slice = [&](double units, const auto &body) {
                if (!pace.slice(units * msPerUnit))
                {
                    paceStopped = true;
                    return false;
                }
                const auto t0 = std::chrono::steady_clock::now();
                const bool ok = submitWait([&] {
                    if (first)
                    {
                        VkBufferCopy c{0, 0, inBytes};
                        vkCmdCopyBuffer(cmd, staging.buffer, input.buffer, 1, &c);
                        barrier(VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                    }
                    barrier(VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                    body();
                });
                if (!ok)
                    return false;
                first = false;
                const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                if (units > 0.0)
                    msPerUnit = msPerUnit * 0.8 + 0.2 * (ms / units);
                if (pace.spent)
                    pace.spent(ms);
                return true;
            };
            const uint32_t band = w > kEsrganTile ? kEsrganBand / 2u : kEsrganBand; // a wide run (EsrganBorder): no slice gets longer
            for (uint32_t i = 0; i < 18u; ++i)
            {
                const uint32_t set = i == 0u ? 0u : i == 17u ? 1u : (i % 2u == 1u ? 1u : 2u);
                for (uint32_t y0 = 0; y0 < h; y0 += band)
                {
                    const uint32_t rows = std::min(band, h - y0);
                    if (!slice(static_cast<double>(w) * rows * L[i].inC * L[i].outC, [&] {
                            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, conv);
                            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 0, 1, &sets[set], 0, nullptr);
                            const Constants k{L[i].weights, L[i].bias, L[i].prelu, L[i].inC, L[i].outC, w, h, y0};
                            vkCmdPushConstants(cmd, pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof k, &k);
                            vkCmdDispatch(cmd, groups(w), groups(rows), L[i].outC);
                        }))
                        return false;
                }
            }
            if (!slice(static_cast<double>(w) * h * 48.0, [&] {
                    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, shuffle);
                    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 0, 1, &sets[3], 0, nullptr);
                    const Constants k{0u, 0u, 0xffffffffu, 48u, 3u, w, h, 0u};
                    vkCmdPushConstants(cmd, pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof k, &k);
                    vkCmdDispatch(cmd, groups(4u * w), groups(4u * h), 3u);
                    barrier(VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                    VkBufferCopy back{0, 0, outBytes};
                    vkCmdCopyBuffer(cmd, output.buffer, staging.buffer, 1, &back);
                    barrier(VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_HOST_READ_BIT, VK_PIPELINE_STAGE_HOST_BIT);
                }))
                return false;
            out.resize(static_cast<size_t>(outBytes / sizeof(float)));
            std::memcpy(out.data(), staging.mapped, outBytes);
            return true;
        }
    };

#else
    struct EsrganNet::Impl
    {
        std::string name;
    };
#endif

    void esrganFill(const uint32_t *texels, uint32_t width, uint32_t height, std::vector<float> &rgb)
    {
        // As the offline reference: four rounds, each transparent texel with an opaque (or filled) 8-neighbour takes the
        // mean of those; then truncated to 8 bits and scaled to 0..1, planar.
        const size_t n = static_cast<size_t>(width) * height;
        std::vector<float> c(3u * n);
        std::vector<uint8_t> known(n);
        for (size_t i = 0; i < n; ++i)
        {
            for (uint32_t k = 0; k < 3u; ++k)
                c[3u * i + k] = static_cast<float>((texels[i] >> (8u * k)) & 0xffu);
            known[i] = (texels[i] >> 24) != 0u;
        }
        for (int round = 0; round < 4; ++round)
        {
            std::vector<float> next(c);
            std::vector<uint8_t> nextKnown(known);
            for (uint32_t y = 0; y < height; ++y)
                for (uint32_t x = 0; x < width; ++x)
                {
                    const size_t i = static_cast<size_t>(y) * width + x;
                    if (known[i])
                        continue;
                    float acc[3] = {0, 0, 0};
                    int count = 0;
                    for (int dy = -1; dy <= 1; ++dy)
                        for (int dx = -1; dx <= 1; ++dx)
                        {
                            const int sx = static_cast<int>(x) + dx, sy = static_cast<int>(y) + dy;
                            if (sx < 0 || sy < 0 || sx >= static_cast<int>(width) || sy >= static_cast<int>(height))
                                continue;
                            const size_t j = static_cast<size_t>(sy) * width + static_cast<size_t>(sx);
                            if (!known[j])
                                continue;
                            for (uint32_t k = 0; k < 3u; ++k)
                                acc[k] += c[3u * j + k];
                            ++count;
                        }
                    if (count)
                    {
                        for (uint32_t k = 0; k < 3u; ++k)
                            next[3u * i + k] = acc[k] / static_cast<float>(count);
                        nextKnown[i] = 1u;
                    }
                }
            c.swap(next);
            known.swap(nextKnown);
        }
        rgb.resize(3u * n);
        for (size_t i = 0; i < n; ++i)
            for (uint32_t k = 0; k < 3u; ++k)
                rgb[k * n + i] = std::floor(c[3u * i + k]) / 255.0f;
    }

    EsrganNet::EsrganNet(std::unique_ptr<Impl> impl) : m_impl(std::move(impl)) {}
    EsrganNet::~EsrganNet() = default;
    const std::string &EsrganNet::device() const { return m_impl->name; }

    void EsrganNet::openDevice(bool wanted)
    {
        (void)wanted;
#if TOA_ESRGAN_VULKAN
        Impl::openKept(wanted, true);
#endif
    }

    std::unique_ptr<EsrganNet> EsrganNet::create(const std::string &path, std::string &why, uint32_t tile)
    {
#if !TOA_ESRGAN_VULKAN
        (void)path, (void)tile;
        why = "not on this platform";
        return nullptr;
#else
        std::ifstream file(path, std::ios::binary);
        if (!file)
        {
            why = "no weights file " + path;
            return nullptr;
        }
        constexpr size_t kBlobBytes = 12u + size_t{kEsrganFloats} * 4u;
        file.seekg(0, std::ios::end); // the size first: a wrong file is never read into memory
        if (!file || static_cast<uint64_t>(file.tellg()) != kBlobBytes)
        {
            why = "weights file " + path + " is not the expected blob";
            return nullptr;
        }
        file.seekg(0, std::ios::beg);
        std::vector<uint8_t> blob(kBlobBytes);
        if (!file.read(reinterpret_cast<char *>(blob.data()), static_cast<std::streamsize>(kBlobBytes)) ||
            std::memcmp(blob.data(), "TOAESRG1", 8) != 0)
        {
            why = "weights file " + path + " is not the expected blob";
            return nullptr;
        }
        if (sha256Hex(blob) != kEsrganWeightsSha256)
        {
            why = "weights file " + path + " has the wrong SHA-256";
            return nullptr;
        }
        std::vector<float> w(kEsrganFloats);
        std::memcpy(w.data(), blob.data() + 12, w.size() * sizeof(float)); // little-endian float32, as every target here
        for (uint32_t side = std::clamp(tile, kEsrganTile, kEsrganBorderTile);; side = kEsrganTile)
        {
            auto impl = std::make_unique<Impl>();
            impl->side = side;
            if (impl->init() && impl->upload(w))
                return std::unique_ptr<EsrganNet>(new EsrganNet(std::move(impl)));
            why = "Vulkan: " + impl->error;
            if (side == kEsrganTile)
                return nullptr;
        }
#endif
    }

    bool EsrganNet::paceStopped() const
    {
#if !TOA_ESRGAN_VULKAN
        return false;
#else
        return m_impl->paceStopped;
#endif
    }

    bool EsrganNet::scale4x(const uint32_t *texels, uint32_t width, uint32_t height, std::vector<uint32_t> &out,
                            const std::function<void()> &between, const EsrganPace *pace, const EsrganBorder *border)
    {
#if !TOA_ESRGAN_VULKAN
        (void)texels, (void)width, (void)height, (void)out, (void)between, (void)pace, (void)border;
        return false;
#else
        Impl &m = *m_impl;
        m.paceStopped = false;
        if (m.broken || width == 0u || height == 0u || width > kEsrganMaxSide || height > kEsrganMaxSide)
            return false;
        // EsrganBorder: the picture the network sees is W x H, the texture with its other side around it (padU / padV texels each side).
        const uint32_t padU = border && (border->wrap & 1u) ? kEsrganHalo : 0u, padV = border && (border->wrap & 2u) ? kEsrganHalo : 0u;
        const uint32_t W = width + 2u * padU, H = height + 2u * padV;
        std::vector<uint32_t> around;
        if (padU || padV)
        {
            around.resize(static_cast<size_t>(W) * H);
            for (uint32_t y = 0; y < H; ++y)
                for (uint32_t x = 0; x < W; ++x)
                    around[static_cast<size_t>(y) * W + x] =
                        texels[static_cast<size_t>((y + height * kEsrganHalo - padV) % height) * width + (x + width * kEsrganHalo - padU) % width];
        }
        const uint32_t *seen = around.empty() ? texels : around.data();
        const size_t n = static_cast<size_t>(W) * H, N = 16u * static_cast<size_t>(width) * height;
        std::vector<float> rgb, alphaIn(3u * n), rgbOut, alphaOut;
        esrganFill(seen, W, H, rgb);
        for (size_t i = 0; i < n; ++i)
        {
            const uint32_t a = std::min(255u, (seen[i] >> 24) * 2u); // GS alpha (0x80 opaque) to 0..255
            alphaIn[i] = alphaIn[n + i] = alphaIn[2u * n + i] = static_cast<float>(a) / 255.0f;
        }
        const uint32_t alpha0 = texels[0] >> 24;
        const bool oneAlpha = border && std::all_of(texels, texels + static_cast<size_t>(width) * height, [alpha0](uint32_t c) { return c >> 24 == alpha0; });
        // PS2X_NATIVE_ESRGAN_TILE (tests): a smaller largest run, 40..kEsrganTile, so a small texture goes in tiles.
        static const uint32_t tileAsked = [] {
            const char *v = std::getenv("PS2X_NATIVE_ESRGAN_TILE");
            const long t = v && *v ? std::strtol(v, nullptr, 10) : 0;
            return t >= 40 && t <= static_cast<long>(kEsrganTile) ? static_cast<uint32_t>(t) : kEsrganTile;
        }();
        const uint32_t tile = border && tileAsked == kEsrganTile ? m.side : tileAsked;
        const auto pass = [&](const std::vector<float> &in, std::vector<float> &planes) {
            if (W <= tile && H <= tile)
            {
                std::vector<float> whole;
                const bool ok = m.run(in, W, H, around.empty() ? planes : whole, pace);
                if (ok && !around.empty()) // the border goes
                {
                    planes.resize(3u * N);
                    for (uint32_t c = 0; c < 3u; ++c)
                        for (uint32_t y = 0; y < 4u * height; ++y)
                            std::memcpy(planes.data() + c * N + static_cast<size_t>(y) * 4u * width,
                                        whole.data() + c * 16u * n + static_cast<size_t>(y + 4u * padV) * 4u * W + 4u * padU, 4u * width * sizeof(float));
                }
                if (ok && between)
                    between();
                return ok;
            }
            planes.assign(3u * N, 0.0f);
            const uint32_t core = tile - 2u * kEsrganHalo;
            std::vector<float> crop, res;
            for (uint32_t y0 = 0; y0 < height; y0 += core)
                for (uint32_t x0 = 0; x0 < width; x0 += core)
                {
                    const uint32_t x1 = std::min(width, x0 + core), y1 = std::min(height, y0 + core);
                    // x0.. are the texture's, wx0.. the seen picture's.
                    const uint32_t sx0 = x0 + padU, sy0 = y0 + padV;
                    const uint32_t wx0 = sx0 > kEsrganHalo ? sx0 - kEsrganHalo : 0u, wy0 = sy0 > kEsrganHalo ? sy0 - kEsrganHalo : 0u;
                    const uint32_t wx1 = std::min(W, x1 + padU + kEsrganHalo), wy1 = std::min(H, y1 + padV + kEsrganHalo);
                    const uint32_t ww = wx1 - wx0, wh = wy1 - wy0;
                    const size_t wn = static_cast<size_t>(ww) * wh;
                    crop.resize(3u * wn);
                    for (uint32_t c = 0; c < 3u; ++c)
                        for (uint32_t y = wy0; y < wy1; ++y)
                            std::memcpy(crop.data() + c * wn + static_cast<size_t>(y - wy0) * ww, in.data() + c * n + static_cast<size_t>(y) * W + wx0,
                                        ww * sizeof(float));
                    if (!m.run(crop, ww, wh, res, pace))
                        return false;
                    for (uint32_t c = 0; c < 3u; ++c)
                        for (uint32_t y = 4u * y0; y < 4u * y1; ++y)
                            std::memcpy(planes.data() + c * N + static_cast<size_t>(y) * 4u * width + 4u * x0,
                                        res.data() + c * 16u * wn + static_cast<size_t>(y + 4u * padV - 4u * wy0) * 4u * ww + 4u * (sx0 - wx0),
                                        4u * (x1 - x0) * sizeof(float));
                    if (between)
                        between();
                }
            return true;
        };
        if (!pass(rgb, rgbOut) || (!oneAlpha && !pass(alphaIn, alphaOut)))
        {
            m.broken = !m.paceStopped; // one failure (device lost, timeout) ends the network for this run: xbrz2 from here on
            return false;
        }
        const auto byte = [](float v) { return static_cast<uint32_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
        out.resize(N);
        for (size_t i = 0; i < N; ++i)
        {
            const uint32_t a = oneAlpha ? alpha0 : (byte(alphaOut[i]) + 1u) >> 1; // back to the GS's 0..0x80
            out[i] = byte(rgbOut[i]) | (byte(rgbOut[N + i]) << 8) | (byte(rgbOut[2u * N + i]) << 16) | (a << 24);
        }
        return true;
#endif
    }
}
