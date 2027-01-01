// Vulkan backend of render_device.h (finding 011): Vulkan 1.3 (dynamic rendering, synchronization2) plus
// dual-source blending; headless unless DeviceOptions::present (then a surface and a swapchain on the host window, n3
// S4: attachPresent / present / detachPresent at the end of this file). Loads the Vulkan loader at run time (vulkan-1.dll, libvulkan.so.1), in
// the style of PCSX2's VKLoader, and allocates through the vendored Vulkan Memory Allocator.
#include "../render_device.h"
#include "../thread_cpu.h"
#include "../native_frame_timing.h"
#include "../gs_native_frame_rate.h"
#include "../warp_show_link.h"
#include "../gs_tex_upscale.h" // texUpscalePresentedShow: the show thread feeds the texture network's frame budget
#include "../live_knobs.h" // overlay-1212: PS2X_NATIVE_PRESENT_SHARP switched while the game runs
#include "../movie_upscale.h" // PS2X_MOVIE_UPSCALE (anime4k-build-1219)
#include "runtime/ps2_display_options.h" // fps-cap-1214 D3: noteSelfPresent from the show thread
#include "ps2_host_backend.h"                // fps-cap-1214: hostDisplayRefreshHz (present interval lines)
#include "show_presenter.h"
#include "vk_queue_request.h" // nvcrash-1227
#include "../gs_tex_esrgan.h"
#include "runtime/gs/gs_levelb.h" // level B (PS2X_LEVELB): flight GPU times

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#define VMA_IMPLEMENTATION
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#endif
#include "vk_mem_alloc.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#include "gs_draw_ps_exact_spirv.h"
#include "gs_draw_ps_spirv.h"
#include "gs_draw_vs_spirv.h"
#include "gs_draw_vs_vu1_cut_spirv.h"
#include "gs_draw_vs_vu1_spirv.h"
#ifndef TOA_RENDER_NO_SHADOW_SPIRV // a macOS prebuilt shader dir without the four: PS2X_NATIVE_SHADOWS is compiled out
#include "gs_shadow_ps_mask_spirv.h"
#include "gs_shadow_ps_spirv.h"
#include "gs_shadow_vs_mask_spirv.h"
#include "gs_shadow_vs_mask_vu1_spirv.h"
#endif
#ifndef TOA_RENDER_NO_GSROUND_SPIRV // a macOS prebuilt shader dir without the two variants: PS2X_NATIVE_GS_ROUNDING is compiled out
#include "gs_draw_ps_exact_gsround_spirv.h"
#include "gs_draw_ps_gsround_spirv.h"
#endif
#ifndef TOA_RENDER_NO_OWN_SPIRV // a macOS prebuilt shader dir without the two variants: PS2X_NATIVE_OWN_PIXEL is compiled out
#include "gs_draw_ps_exact_own_gsround_spirv.h"
#include "gs_draw_ps_exact_own_spirv.h"
#endif
#ifndef TOA_RENDER_NO_ADD_SPIRV // a macOS prebuilt shader dir without the four variants: PS2X_NATIVE_ADD_BLEND is compiled out
#include "gs_draw_ps_add_aniso_spirv.h"
#include "gs_draw_ps_add_gsround_aniso_spirv.h"
#include "gs_draw_ps_add_gsround_spirv.h"
#include "gs_draw_ps_add_spirv.h"
#endif
#ifndef TOA_RENDER_NO_ADD_LEAN_SPIRV // the same without this one: PS2X_NATIVE_ADD_LEAN is compiled out
#include "gs_draw_ps_add_lean_spirv.h"
#endif
#ifndef TOA_RENDER_NO_ANISO_SPIRV // a macOS prebuilt shader dir without the four variants: PS2X_NATIVE_ANISOTROPY is compiled out
#include "gs_draw_ps_aniso_spirv.h"
#include "gs_draw_ps_exact_aniso_spirv.h"
#include "gs_draw_ps_exact_gsround_aniso_spirv.h"
#include "gs_draw_ps_gsround_aniso_spirv.h"
#endif
#ifndef TOA_RENDER_NO_PLANTS_SPIRV // a macOS prebuilt shader dir without the four variants: PS2X_NATIVE_SOFT_PLANTS is compiled out
#include "gs_draw_ps_exact_gsround_plants_spirv.h"
#include "gs_draw_ps_exact_plants_spirv.h"
#include "gs_draw_ps_gsround_plants_spirv.h"
#include "gs_draw_ps_plants_spirv.h"
#endif
#include "gs_memory_decode_spirv.h"
#include "gs_memory_load_spirv.h"
#include "gs_memory_merge_spirv.h"
#include "gs_memory_store_spirv.h"
#include "gs_overlay_ps_spirv.h"
#include "gs_overlay_vs_spirv.h"
#include "gs_present_cs_spirv.h"
#ifndef TOA_RENDER_NO_DEPTH_MASK_SPIRV // a macOS prebuilt shader dir without it: PS2X_NATIVE_DEPTH_MASK is compiled out
#include "gs_memory_mask_spirv.h"
#endif
#ifndef TOA_RENDER_NO_MERGE_DIRECT_SPIRV // a macOS prebuilt shader dir without it: PS2X_NATIVE_MERGE_DIRECT is compiled out
#include "gs_present_direct_cs_spirv.h"
#endif
#include "../gs_present_direct.h"
#ifndef TOA_RENDER_NO_WARP_SPIRV // a macOS prebuilt shader dir without the warp headers: the warp is compiled out
#include "gs_warp_luma_spirv.h"
#include "gs_warp_fade_spirv.h"
#include "gs_warp_flow1_spirv.h"
#include "gs_warp_flow2_spirv.h"
#include "gs_warp_flowfilt_spirv.h"
#include "gs_warp_warp_spirv.h"
#ifndef TOA_RENDER_NO_WARP_NEAR_SPIRV // a macOS prebuilt shader dir without it: PS2X_FRAME_RATE_WARP_REAL's pixel part is left out
#include "gs_warp_near_spirv.h"
#endif
#endif
#include "gs_texels_cs_spirv.h"
#ifndef TOA_RENDER_NO_TEXELS_MEAN_SPIRV // a macOS prebuilt shader dir without it: PS2X_NATIVE_BLOOM_1X stays off at even scales
#include "gs_texels_mean_cs_spirv.h"
#endif
#ifndef TOA_RENDER_NO_FXAA_SPIRV // a macOS prebuilt shader dir without it: PS2X_NATIVE_FXAA is compiled out
#include "gs_fxaa_cs_spirv.h"
#endif
#ifndef TOA_RENDER_NO_SMOOTH_SPIRV // a macOS prebuilt shader dir without it: PS2X_NATIVE_TITLE_SMOOTH is compiled out
#include "gs_smooth_cs_spirv.h"
#endif
#ifndef TOA_RENDER_NO_SHARP_SPIRV // a macOS prebuilt shader dir without it: PS2X_NATIVE_PRESENT_SHARP is compiled out
#include "gs_sharp_cs_spirv.h"
// PS2X_NATIVE_PRESENT_SHARP_FAST's shader (gs_sharp.hlsl with -DSHARP_F16): a prebuilt shader dir without it (macOS) leaves the
// float16 path out (today's passes)
#if __has_include("gs_sharp_f16_cs_spirv.h")
#include "gs_sharp_f16_cs_spirv.h"
#define TOA_RENDER_SHARP_FAST 1
#endif
#endif
#include "../present_sharp_path.h"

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
#include "vk_pipeline_cache.h" // pipecache-1208: PS2X_NATIVE_PIPELINE_CACHE
#if defined(__APPLE__)
#include <mach-o/dyld.h> // _NSGetExecutablePath (the pipeline cache's default folder)
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace toa::render
{
    namespace
    {
        VmaAllocator g_lbAllocator = nullptr; // level B: for lbgpuFlush (set by createBuffer(nullptr, ..))
#define TOA_VK_GLOBAL(X) \
    X(vkCreateInstance) \
    X(vkEnumerateInstanceVersion) \
    X(vkEnumerateInstanceLayerProperties) \
    X(vkEnumerateInstanceExtensionProperties)

#define TOA_VK_INSTANCE(X) \
    X(vkDestroyInstance) \
    X(vkEnumeratePhysicalDevices) \
    X(vkGetPhysicalDeviceProperties) \
    X(vkGetPhysicalDeviceFeatures) \
    X(vkGetPhysicalDeviceFeatures2) \
    X(vkGetPhysicalDeviceQueueFamilyProperties) \
    X(vkGetPhysicalDeviceFormatProperties) \
    X(vkCreateDevice) \
    X(vkEnumerateDeviceExtensionProperties) \
    X(vkGetDeviceProcAddr)

#define TOA_VK_DEVICE(X) \
    X(vkDestroyDevice) \
    X(vkGetDeviceQueue) \
    X(vkCreateCommandPool) \
    X(vkDestroyCommandPool) \
    X(vkAllocateCommandBuffers) \
    X(vkFreeCommandBuffers) \
    X(vkBeginCommandBuffer) \
    X(vkEndCommandBuffer) \
    X(vkQueueSubmit) \
    X(vkQueueWaitIdle) \
    X(vkDeviceWaitIdle) \
    X(vkCreateFence) \
    X(vkDestroyFence) \
    X(vkWaitForFences) \
    X(vkGetFenceStatus) \
    X(vkResetFences) \
    X(vkCreateImageView) \
    X(vkDestroyImageView) \
    X(vkCreateShaderModule) \
    X(vkDestroyShaderModule) \
    X(vkCreatePipelineLayout) \
    X(vkDestroyPipelineLayout) \
    X(vkCreateGraphicsPipelines) \
    X(vkCreateComputePipelines) \
    X(vkDestroyPipeline) \
    X(vkCreatePipelineCache) \
    X(vkDestroyPipelineCache) \
    X(vkGetPipelineCacheData) \
    X(vkCreateDescriptorSetLayout) \
    X(vkDestroyDescriptorSetLayout) \
    X(vkCreateDescriptorPool) \
    X(vkDestroyDescriptorPool) \
    X(vkAllocateDescriptorSets) \
    X(vkUpdateDescriptorSets) \
    X(vkCmdBeginRendering) \
    X(vkCmdEndRendering) \
    X(vkCmdPipelineBarrier2) \
    X(vkCmdCopyBufferToImage) \
    X(vkCmdCopyBuffer) \
    X(vkCmdFillBuffer) \
    X(vkCmdCopyImageToBuffer) \
    X(vkCmdBlitImage) \
    X(vkCmdCopyImage) \
    X(vkCmdClearColorImage) \
    X(vkCmdBindPipeline) \
    X(vkCmdBindDescriptorSets) \
    X(vkCmdBindVertexBuffers) \
    X(vkCmdPushConstants) \
    X(vkCmdSetViewport) \
    X(vkCmdSetScissor) \
    X(vkCmdDraw) \
    X(vkCmdBindIndexBuffer) \
    X(vkCmdDrawIndexed) \
    X(vkCreateSampler) \
    X(vkDestroySampler) \
    X(vkFreeDescriptorSets) \
    X(vkCmdDispatch) \
    X(vkCmdDispatchIndirect) \
    X(vkResetDescriptorPool) \
    X(vkCreateQueryPool) \
    X(vkDestroyQueryPool) \
    X(vkCmdResetQueryPool) \
    X(vkCmdWriteTimestamp2) \
    X(vkGetQueryPoolResults)

// Presenting (DeviceOptions::present only): loaded once the surface and swapchain extensions are enabled.
#define TOA_VK_SURFACE(X) \
    X(vkDestroySurfaceKHR) \
    X(vkGetPhysicalDeviceSurfaceSupportKHR) \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) \
    X(vkGetPhysicalDeviceSurfaceFormatsKHR) \
    X(vkGetPhysicalDeviceSurfacePresentModesKHR)

#define TOA_VK_SWAPCHAIN(X) \
    X(vkCreateSwapchainKHR) \
    X(vkDestroySwapchainKHR) \
    X(vkGetSwapchainImagesKHR) \
    X(vkAcquireNextImageKHR) \
    X(vkQueuePresentKHR) \
    X(vkCreateSemaphore) \
    X(vkDestroySemaphore)

#define TOA_VK_DECLARE(name) PFN_##name name = nullptr;
        struct Functions
        {
            PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
            TOA_VK_GLOBAL(TOA_VK_DECLARE)
            TOA_VK_INSTANCE(TOA_VK_DECLARE)
            TOA_VK_DEVICE(TOA_VK_DECLARE)
            TOA_VK_SURFACE(TOA_VK_DECLARE)
            TOA_VK_SWAPCHAIN(TOA_VK_DECLARE)
        };
#undef TOA_VK_DECLARE

        // The window-system surface create infos, laid out as vulkan_xlib.h / vulkan_win32.h have them (those headers
        // need Xlib.h / windows.h types; the handles travel as integers here).
        struct XlibSurfaceCreateInfo
        {
            VkStructureType sType;
            const void *pNext;
            VkFlags flags;
            void *dpy;            // Display *
            unsigned long window; // Window
        };
        using PFN_CreateXlibSurface = VkResult(VKAPI_PTR *)(VkInstance, const XlibSurfaceCreateInfo *, const VkAllocationCallbacks *,
                                                           VkSurfaceKHR *);
        struct Win32SurfaceCreateInfo
        {
            VkStructureType sType;
            const void *pNext;
            VkFlags flags;
            void *hinstance; // HINSTANCE
            void *hwnd;      // HWND
        };
        using PFN_CreateWin32Surface = VkResult(VKAPI_PTR *)(VkInstance, const Win32SurfaceCreateInfo *, const VkAllocationCallbacks *,
                                                            VkSurfaceKHR *);
#ifdef __APPLE__
        // VK_EXT_metal_surface (macOS, MoltenVK): the layer of the window's Metal view.
        struct MetalSurfaceCreateInfo
        {
            VkStructureType sType;
            const void *pNext;
            VkFlags flags;
            const void *pLayer; // const CAMetalLayer *
        };
        using PFN_CreateMetalSurface = VkResult(VKAPI_PTR *)(VkInstance, const MetalSurfaceCreateInfo *, const VkAllocationCallbacks *,
                                                            VkSurfaceKHR *);
        constexpr VkStructureType kMetalSurfaceCreateInfo = static_cast<VkStructureType>(1000217000); // ..._METAL_SURFACE_CREATE_INFO_EXT
#endif
#ifdef _WIN32
        constexpr const char *kPlatformSurfaceExtension = "VK_KHR_win32_surface";
#elif defined(__APPLE__)
        constexpr const char *kPlatformSurfaceExtension = "VK_EXT_metal_surface";
#else
        constexpr const char *kPlatformSurfaceExtension = "VK_KHR_xlib_surface";
#endif
        constexpr uint64_t kAcquireTimeout = 1000ull * 1000 * 1000; // 1 s: then the field is not shown

        const char *presentModeName(VkPresentModeKHR mode)
        {
            switch (mode)
            {
            case VK_PRESENT_MODE_IMMEDIATE_KHR: return "immediate";
            case VK_PRESENT_MODE_MAILBOX_KHR: return "mailbox";
            case VK_PRESENT_MODE_FIFO_KHR: return "fifo";
            case VK_PRESENT_MODE_FIFO_RELAXED_KHR: return "fifo-relaxed";
            default: return "other";
            }
        }

        const char *resultName(VkResult r)
        {
            switch (r)
            {
            case VK_SUCCESS: return "VK_SUCCESS";
            case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
            case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
            case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
            case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
            case VK_ERROR_LAYER_NOT_PRESENT: return "VK_ERROR_LAYER_NOT_PRESENT";
            case VK_ERROR_EXTENSION_NOT_PRESENT: return "VK_ERROR_EXTENSION_NOT_PRESENT";
            case VK_ERROR_FEATURE_NOT_PRESENT: return "VK_ERROR_FEATURE_NOT_PRESENT";
            case VK_ERROR_INCOMPATIBLE_DRIVER: return "VK_ERROR_INCOMPATIBLE_DRIVER";
            case VK_ERROR_FORMAT_NOT_SUPPORTED: return "VK_ERROR_FORMAT_NOT_SUPPORTED";
            case VK_ERROR_OUT_OF_POOL_MEMORY: return "VK_ERROR_OUT_OF_POOL_MEMORY";
            case VK_TIMEOUT: return "VK_TIMEOUT";
            default: return "VkResult";
            }
        }

        // n4-b b3 (PS2X_NATIVE_BARRIERS, default on; 0 = as before: a barrier before every op on the frame command
        // buffer and layout changes around it): a pipeline barrier only where an op reads what was written since the
        // last one, or writes what was read or written since then; images the ops write stay in GENERAL.
        static bool trackBarriers()
        {
            static const bool on = []
            {
                const char *v = std::getenv("PS2X_NATIVE_BARRIERS");
                return !(v && *v == '0');
            }();
            return on;
        }

        // n4-b b3b (PS2X_NATIVE_DECODE_BATCH, default on with trackBarriers; =0 off): GPU decodes and the GS memory copies
        // before them wait (VulkanDevice::flushPending) for the next other op, then go in as the copies, one barrier and
        // the decodes, instead of a barrier between each copy and its decode.
        static bool batchDecodes()
        {
            static const bool on = []
            {
                const char *v = std::getenv("PS2X_NATIVE_DECODE_BATCH");
                return trackBarriers() && !(v && *v == '0');
            }();
            return on;
        }

        // n5-5 (PS2X_NATIVE_SWAP_KEEP=1, default off): a window size change (F11, a resize) or a remade suboptimal
        // swapchain neither waits for the GPU to go idle nor destroys the old swapchain first. The new one is made with
        // the old one handed over (oldSwapchain); the old one, its overlay views and its present semaphores are
        // destroyed once the present slots have waited twice each since (retireSwapchains): nothing recorded before
        // the change uses them by then. A new surface format still waits (the overlay pipeline is remade).
        static bool keepSwapchain()
        {
            static const bool on = []
            {
                const char *v = std::getenv("PS2X_NATIVE_SWAP_KEEP");
                return v && *v == '1';
            }();
            return on;
        }

        // n6-4 (PS2X_NATIVE_KEEP_SETS=1, default off): a GS memory op (Store, Load, Decode) binds one descriptor set per
        // image, made and written on the image's first op and kept until the image goes (then used again by another
        // image), and Merge one set for the device, instead of a set from the per-submission pool for every op
        // (allocated and written per op, the submission drained when kGsMemorySets of them are used). The GS memory
        // buffer and an image's view never change, so a kept set is never written while a submission may use it.
        static bool keepGsMemorySets()
        {
            static const bool on = []
            {
                const char *v = std::getenv("PS2X_NATIVE_KEEP_SETS");
                return v && *v == '1';
            }();
            return on;
        }

        // n4-b b8 (PS2X_NATIVE_GS_SPANS, default on with trackBarriers; =0 off): an op on GS memory is ordered only
        // against the earlier ops whose parts of the buffer (VulkanDevice::GsSpan) meet its own, not against every op on
        // the buffer since the last barrier (a store into a target's pages and the copy of a transfer into the merge
        // slots after it need none between them).
        static bool gsSpans()
        {
            static const bool on = []
            {
                const char *v = std::getenv("PS2X_NATIVE_GS_SPANS");
                return trackBarriers() && !(v && *v == '0');
            }();
            return on;
        }

        struct VkTexture final : Texture
        {
            VkImage image = VK_NULL_HANDLE;
            VmaAllocation allocation = nullptr;
            VkImageView view = VK_NULL_HANDLE;
            VkImageView blendView = VK_NULL_HANDLE; // an exact colour target as RGBA8, for the card's own blending (PipelineKey::add)
            VkDescriptorSet set = VK_NULL_HANDLE;
            VkDescriptorSet gsMemorySet = VK_NULL_HANDLE; // n6-4 (keepGsMemorySets): made on its first GS memory op
            VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
            // b3: the layout expected by what does not go through VulkanDevice::access (descriptors, render
            // attachments), and the barrier interval (VulkanDevice::m_epoch) of its last read and write on the frame command buffer.
            VkImageLayout home = VK_IMAGE_LAYOUT_GENERAL;
            mutable uint64_t readEpoch = 0, writeEpoch = 0;
            std::function<void(VkTexture &)> release;
            ~VkTexture() override
            {
                if (release)
                    release(*this);
            }
        };

        struct GpuBuffer
        {
            VkBuffer buffer = VK_NULL_HANDLE;
            VmaAllocation allocation = nullptr;
            void *mapped = nullptr;
            VkDeviceSize size = 0;
        };

        struct VkVuBuffer final : Buffer
        {
            GpuBuffer gpu;
            VkDescriptorSet set = VK_NULL_HANDLE;
            std::function<void(VkVuBuffer &)> release;
            ~VkVuBuffer() override
            {
                if (release)
                    release(*this);
            }
        };

        constexpr uint64_t kFenceTimeout = 10ull * 1000 * 1000 * 1000; // 10 s per wait round (waitFence): a log line, not an error
        // Submissions the GPU may still be working on while the CPU records the next one (s4c: no CPU wait inside a field).
        constexpr uint32_t kFlights = 3;
        constexpr uint32_t kMaxSlots = 6; // present slots (PS2X_NATIVE_PRESENT_SLOTS=2..6)
        constexpr uint8_t kWarpKindBase = 32; // nft-warp: stamp kinds of the warp keep's stages (merge, luma, flow 1, flow 2, flow filter)
        constexpr uint32_t kStampMax = 1024; // R0e (PS2X_NATIVE_FRAME_TIMING=5): op-start timestamps per flight
        constexpr VkDeviceSize kRingSize = 32u << 20u;
        constexpr VkDeviceSize kSpanSize = 16u << 20u; // n5-4 part 2: a vertex span buffer (more if a span asks for it)
        constexpr VkDeviceSize kSpanFull = 32u << 20u; // a picture that fills a buffer: the next ones twice as large, up to this (past it one more submission a picture)
        constexpr VkDeviceSize kSpanMost = 64u << 20u; // a single scope that does not fit (growVertices): up to this
        constexpr VkDeviceSize kStagingLimit = 64u << 20u; // staging memory waiting for a submission
        // n4-4 upload arenas: each flight stages its uploads in persistently mapped chunks, made once and used again once
        // the flight's fence is signalled. A full chunk takes the next one (made while every arena together stays under
        // the cap) instead of a drain; an upload larger than a chunk gets a chunk of its own, freed with its flight.
        constexpr VkDeviceSize kArenaChunk = 16u << 20u;
        constexpr VkDeviceSize kArenaCap = 256u << 20u; // all flights' chunks together
        constexpr size_t kArenaKeep = 4u;               // chunks a flight keeps after its fence (64 MB)
        constexpr VkDeviceSize kArenaAlign = 256u;      // a copy's buffer offset: past texel size and the 4-byte rule
        constexpr uint32_t kScratchSize = 2048u;           // writeTarget's 1x copy: a target is at most 2048 x 2048 at 1x
        constexpr uint32_t kTexelsSets = 1024u;            // copyTargetToTexture's sets in one submission
        constexpr uint32_t kGsMemorySets = 1024u;          // gsMemoryOp's sets in one submission
        // b3b: the CLUT entries of each batched decode get a slot of their own in a ring after the shared regions (Vulkan
        // only: render_device.h's layout is unchanged; a batch holds at most kPaletteSlots of them).
        constexpr uint32_t kPaletteSlots = 256u;
        constexpr uint32_t kPaletteRing = kGsMemoryBufferBytes;
        constexpr VkDeviceSize kGsMemoryBytes = VkDeviceSize{kGsMemoryBufferBytes} + VkDeviceSize{kPaletteSlots} * kGsMemoryPaletteBytes;

        // b8 (gsSpans): parts of the GS memory buffer in 8 KB chunks, one bit each: a GS page below 4 MB (bit p = page
        // p), then the CLUT entries, the merge slots and the CLUT ring.
        struct GsSpan
        {
            static constexpr uint32_t kShift = 13u, kWords = 10u;
            uint64_t w[kWords] = {};

            static GsSpan whole()
            {
                GsSpan s;
                for (uint64_t &x : s.w)
                    x = ~uint64_t{0};
                return s;
            }
            void bytes(uint64_t offset, uint64_t size)
            {
                if (size == 0)
                    return;
                const uint64_t last = std::min<uint64_t>((offset + size - 1u) >> kShift, kWords * 64u - 1u);
                for (uint64_t c = offset >> kShift; c <= last; ++c)
                    w[c >> 6] |= uint64_t{1} << (c & 63u);
            }
            void page(uint32_t p) { w[(p & 511u) >> 6] |= uint64_t{1} << (p & 63u); }
            void pages(const uint32_t (&m)[16]) // GsMemoryConstants::pages: page p is bit p & 31 of m[p >> 5]
            {
                for (uint32_t i = 0; i < 8u; ++i)
                    w[i] |= uint64_t{m[2u * i]} | uint64_t{m[2u * i + 1u]} << 32;
            }
            bool meets(const GsSpan &o) const
            {
                uint64_t a = 0;
                for (uint32_t i = 0; i < kWords; ++i)
                    a |= w[i] & o.w[i];
                return a != 0;
            }
            void add(const GsSpan &o)
            {
                for (uint32_t i = 0; i < kWords; ++i)
                    w[i] |= o.w[i];
            }
        };
        static_assert(kGsMemoryBytes <= (VkDeviceSize{GsSpan::kWords} * 64u << GsSpan::kShift), "GsSpan must cover the GS memory buffer");
        static_assert((kGsMemoryPalette >> GsSpan::kShift) == 512u, "GS pages must be GsSpan's first 512 chunks");

        // gs_texels.hlsl's push constants.
        struct TexelsConstants
        {
            int32_t origin[2];
            uint32_t size[2];
            int32_t dest[2];
            uint32_t scale, mode, texa;
        };

        // gs_present.hlsl's push constants (its Constants, 100 bytes).
        struct MergeConstants
        {
            int32_t rect1[4];  // circuit 1: DX, DY, DW, DH
            uint32_t div1[4];  // MAGH | MAGV << 16 (divisors), DBX | DBY << 16, the first row in the target, mode
            int32_t rect2[4];  // circuit 2
            uint32_t div2[4];
            int32_t origin[4]; // x0, y0, hstep, vstep
            uint32_t size[4];  // width, height, scale, MMOD | SLBG << 1 | ALP << 8
            uint32_t bgcolor;
        };
        static_assert(sizeof(MergeConstants) == 100, "gs_present.hlsl's Constants");

#include "vk_movie_upscale.h" // PS2X_MOVIE_UPSCALE's state (anime4k-build-1219)

        class VulkanDevice final : public Device
        {
        public:
            ~VulkanDevice() override;
            bool init(const DeviceOptions &options);

            std::string description() const override { return m_description; }
            std::unique_ptr<Texture> createTexture(uint32_t width, uint32_t height, const void *rgba, bool gpuWritten) override;
            std::unique_ptr<Texture> createTextureLevels(uint32_t width, uint32_t height, uint32_t count, const void *const *levels) override;
            std::unique_ptr<Texture> beginTextureLevels(uint32_t width, uint32_t height, uint32_t count) override;
            bool uploadRows(Texture &texture, uint32_t level, uint32_t y, uint32_t rows, const void *texels) override;
            bool textureLevelsSupported() const override { return true; }
            uint32_t copySamplerTaps() const override { return m_copyTaps; }
            std::unique_ptr<Texture> createTarget(uint32_t width, uint32_t height, Format format, const void *initial) override;
            bool exactSupported() const override { return m_exactSupported; }
            std::unique_ptr<Buffer> createBuffer(const void *data, uint32_t bytes) override;
            bool warmVuBuffer(uint32_t bytes) override;
            bool warmVuPipeline() override;
            bool beginFrame(Texture &color, Texture &depth) override;
            void setSubmitChunks(bool on) override
            {
                if (on == m_chunksOn)
                    return;
                m_chunksOn = on;
                m_chunkStart = m_chunkProbe = {};
                m_chunkBusyNoted = false;
            }
            bool warmVertexBuffers(uint32_t bytes) override;
            void draw(const Draw &draw) override;
            bool endFrame() override;
            GpuVertex *beginVertices(uint32_t minCount, uint32_t &capacity) override;
            void endVertices(uint32_t count) override;
            bool growVertices() override;
            bool readback(Texture &target, const Rect &area, std::vector<uint8_t> &out) override;
            bool writeTarget(Texture &target, const Rect &area, uint32_t scale, const void *pixels) override;
            bool copyTargetToTexture(Texture &texture, const Rect &area, Texture &target, int32_t x, int32_t y, uint32_t scale,
                                     const TargetTexels &how) override;
            bool texelsMeanSupported() const override { return m_texelsMeanPipeline != VK_NULL_HANDLE; }
            bool clearTarget(Texture &target, uint32_t value) override;
            bool clearTargetSupported() const override { return true; }
            bool ownPixelSupported() const override { return m_psExactOwn != VK_NULL_HANDLE; }
            bool shadowSupported() const override;
            bool warmShadow(uint32_t width, uint32_t height, std::unique_ptr<Texture> &mask, std::unique_ptr<Texture> &depth, std::unique_ptr<Texture> &texture) override;
            void chunkPoint() override;
            bool chunkIdle() override;
            bool m_chunkDrawn = false; // a draw was recorded since the last submission
            bool addBlendSupported() const override { return m_psAdd != VK_NULL_HANDLE; }
            bool copyTarget(Texture &to, Texture &from, const Rect *areas, uint32_t count) override;
            bool targetCopySupported() const override { return m_exactSupported; }
            bool gsMemorySupported() const override { return m_gsMemoryPipelines[0] != VK_NULL_HANDLE; }
            bool depthMaskSupported() const override { return m_gsMaskPipeline != VK_NULL_HANDLE; }
            bool gsMemoryWrite(const GsMemoryRange *ranges, size_t count) override;
            bool gsMemoryRead(const GsMemoryRange *ranges, size_t count) override;
            bool gsMemoryOp(const GsMemoryOp &op) override;
            const std::string &error() const override { return m_error; }
            DeviceCounters counters() const override { return m_counters; }
            // PS2X_NATIVE_MEMORY_LOG=1 (measurement, default off; tat302-1222): once a second every heap's use by this process and its budget
            // (VK_EXT_memory_budget), and where level B's buffers were put. A move by the system shows as a use that drops in one heap.
            void memoryLine()
            {
                static const bool on = [] { const char *v = std::getenv("PS2X_NATIVE_MEMORY_LOG"); return v && *v == '1'; }();
                if (!on)
                    return;
                const auto now = std::chrono::steady_clock::now();
                if (m_memoryAt.time_since_epoch().count() && now - m_memoryAt < std::chrono::seconds(1))
                    return;
                const bool first = m_memoryAt.time_since_epoch().count() == 0;
                m_memoryAt = now;
                if (!m_getMemoryProperties2)
                {
                    if (first)
                        std::fprintf(stderr, "[gs] native memory: the driver does not offer VK_EXT_memory_budget\n");
                    return;
                }
                VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
                VkPhysicalDeviceMemoryProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
                props.pNext = &budget;
                m_getMemoryProperties2(m_physical, &props);
                char line[480];
                int n = std::snprintf(line, sizeof line, "[gs] native memory: ");
                const uint32_t heaps = std::min<uint32_t>(props.memoryProperties.memoryHeapCount, 6u);
                for (uint32_t i = 0; i < heaps; ++i)
                    n += std::snprintf(line + n, sizeof line - static_cast<size_t>(n), "heap %u (%s, %llu MB) %llu of %llu MB, level B's %u MB; ", i,
                                       props.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ? "card" : "RAM",
                                       static_cast<unsigned long long>(props.memoryProperties.memoryHeaps[i].size >> 20),
                                       static_cast<unsigned long long>(budget.heapUsage[i] >> 20), static_cast<unsigned long long>(budget.heapBudget[i] >> 20), m_lbHeapMB[i]);
                std::fprintf(stderr, "%sread in %.2f ms\n", line, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - now).count());
            }
            std::chrono::steady_clock::time_point m_memoryAt{};
            uint32_t m_lbHeapMB[VK_MAX_MEMORY_HEAPS] = {}; // level B's buffers by heap
            uint64_t localMemoryUsedMB() const override
            {
                // VK_EXT_memory_budget (a physical-device query: supported is enough): heapUsage of the device-local heaps is
                // this process's use there.
                if (!m_getMemoryProperties2)
                    return 0u;
                VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
                VkPhysicalDeviceMemoryProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
                props.pNext = &budget;
                m_getMemoryProperties2(m_physical, &props);
                uint64_t bytes = 0u;
                const uint32_t heaps = std::min<uint32_t>(props.memoryProperties.memoryHeapCount, VK_MAX_MEMORY_HEAPS);
                for (uint32_t i = 0; i < heaps; ++i)
                    if (props.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                        bytes += budget.heapUsage[i];
                return (bytes + (1u << 19)) >> 20;
            }
            WaitSiteCounters waitSites() const override
            {
                WaitSiteCounters w = m_sites;
                if (m_showLogged)
                {
                    const ShowThreadStats &t = m_show.stats;
                    auto &d = w.show;
                    d.active = 1;
                    d.secondQueue = m_showSecondQueue ? 1u : 0u;
                    d.depth = m_showDepth;
                    d.images = static_cast<uint32_t>(m_swapImages.size());
                    d.minImages = m_minImages;
                    d.posted = t.posted.load();
                    d.presents = t.presents.load();
                    d.wallMicros = t.wallMicros.load();
                    d.cpuMicros = t.cpuMicros.load();
                    d.maxWallMicros = t.maxWallMicros.load();
                    d.paceMicros = t.paceMicros.load();
                    d.lateMicros = t.lateMicros.load();
                    d.acquires = t.acquires.load();
                    d.acquireLater = t.acquireLater.load();
                    d.outOfDate = t.outOfDate.load();
                    d.suboptimal = t.suboptimal.load();
                    d.failures = t.failures.load();
                    d.depthMax = t.depthMax.load();
                    d.readyWaits = t.readyWaits.load();
                    d.readyWaitMicros = t.readyWaitMicros.load();
                    d.dropped = m_showCounters.dropped;
                    d.queueLockWaits = m_showCounters.queueLockWaits;
                    d.queueLockMicros = m_showCounters.queueLockMicros;
                    d.submitCalls = m_showCounters.submitCalls;
                    d.submitMicros = m_showCounters.submitMicros;
                    d.submitMaxMicros = m_showCounters.submitMaxMicros;
                    d.stops = m_showCounters.stops;
                    d.fallbacks = m_showCounters.fallbacks;
                }
                return w;
            }
            bool presentSupported() const override { return m_presentEnabled; }
            bool attachPresent(const PresentWindow &window) override;
            void detachPresent() override;
            PresentResult present(const PresentFrame &frame) override;
            bool mergeSupported() const override { return m_presentEnabled && m_mergePipeline != VK_NULL_HANDLE; }
            bool warpSupported() const override { return m_presentEnabled && m_mergePipeline != VK_NULL_HANDLE; }
            PresentResult presentMerged(const PresentMerge &merge) override;
            PresentPhases presentPhases() const override { return m_phases; }

        private:
            // img-fix1: a submission's fence wait. A timeout is not an end: what the submission recorded (command
            // buffers, staging, arena, descriptor sets, garbage) stays in use until the fence signals, and freeing it
            // after a timeout crashed lavapipe (skit-chat, minigame-arcade, minigame-poker: SIGSEGV after a 10 s
            // readback). So the wait goes on, with a line per 10 s; only a real failure (VK_ERROR_DEVICE_LOST and the
            // like, after which the device runs nothing and freeing is valid) ends it.
            VkResult waitFence(VkFence fence)
            {
                for (uint64_t rounds = 1;; ++rounds)
                {
                    const VkResult r = vk.vkWaitForFences(m_device, 1, &fence, VK_TRUE, kFenceTimeout);
                    if (r != VK_TIMEOUT)
                        return r;
                    std::fprintf(stderr, "[gs] native: GPU work still running after %llu s, waiting on\n",
                                 static_cast<unsigned long long>(rounds * (kFenceTimeout / 1000000000ull)));
                }
            }
            bool fail(const char *what, VkResult r)
            {
                char text[256];
                std::snprintf(text, sizeof(text), "Vulkan: %s failed (%s, %d)", what, resultName(r), static_cast<int>(r));
                m_error = text;
                return false;
            }
            bool loadLoader();
            bool pickDevice(const DeviceOptions &options);
            bool createObjects();
            VkPipeline pipeline(const PipelineKey &key);
            bool allocBuffer(VkDeviceSize size, VkBufferUsageFlags usage, bool readback, GpuBuffer &out, bool inRam = false);
            bool gsMemoryBuffer(); // m_gsMemory, made (zeros) on first use
            bool gsMemoryMerge(const GsMemoryConstants &k); // GsMemoryOp::Merge (no image: binding 1 stays unwritten)
            void freeBuffer(GpuBuffer &b);
            std::unique_ptr<VkTexture> createImage(uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage,
                                                   VkImageAspectFlags aspect, uint32_t levels = 1u, VkImageCreateFlags flags = 0u);
            bool upload(VkTexture &t, VkImageAspectFlags aspect, const void *data, size_t bytes, VkImageLayout finalLayout);
            // RGBA8 texels of every level of `t` (level i at levels[i]), one staging span and one copy per level.
            bool uploadLevels(VkTexture &t, const void *const *levels, VkImageLayout finalLayout);
            // The sampled-image descriptor of a texture createTexture / createTextureLevels made.
            bool describeSampled(VkTexture &t);
            void barrier(VkCommandBuffer cmd, VkTexture &t, VkImageAspectFlags aspect, VkImageLayout to);
            // m_cmd begun (a barrier after what it holds already, unless trackBarriers), then a rendering scope on the
            // frame's targets.
            bool commands();
            bool startRecording();
            // b3: an image an op on m_cmd reads, writes or both (kRead | kWrite); GS memory is one buffer (gs).
            static constexpr uint32_t kRead = 1u, kWrite = 2u;
            struct Use
            {
                VkTexture *t;
                VkImageAspectFlags aspect;
                uint32_t how;
            };
            // commands(), then with trackBarriers one barrier (a global memory barrier, the images to GENERAL) when the
            // op needs it, and its accesses marked; without, the caller makes the old layout changes.
            bool access(std::initializer_list<Use> images, uint32_t gs); // gs: the whole GS memory buffer
            // b8: the parts of GS memory read and written (null: none); without gsSpans each is the whole buffer.
            bool access(std::initializer_list<Use> images, const GsSpan *read, const GsSpan *write);
            // After an op, trackBarriers: the images not in their home layout go back to it (a barrier).
            void settle(std::initializer_list<Use> images);
            void order(std::initializer_list<Use> images, bool home); // one barrier; m_epoch moves on
            // b3b: records the pending copies (after what they conflict with), one barrier, the pending decodes.
            bool flushPending();
            uint64_t m_epoch = 1;          // barriers recorded on m_cmd + 1: an access at m_epoch is not yet ordered
            uint64_t m_imageWriteEpoch = 0; // the last image write (draws may read any texture)
            // b8: the parts of GS memory read and written at m_spanEpoch (cleared when m_epoch moves on).
            GsSpan m_gsRead, m_gsWritten;
            uint64_t m_spanEpoch = 0;
            // What is recorded (uploads first, then m_cmd) submitted, not waited for: recording goes on in the next
            // flight (the oldest one, waited for only if the GPU is kFlights submissions behind). wait: every
            // submission is done on return (a CPU read of GPU data, the end of the device).
            bool submit(bool wait = false);
            bool submitFrame(bool wait); // submit's work (submit adds its CPU time with PS2X_NATIVE_FRAME_TIMING=1)
            // What is recorded so far submitted; a frame under way goes on (a full ring, staging limit or pool).
            bool drain();
            // n4-4: an upload arena chunk: a mapped buffer and the bytes the open submission took from it.
            struct ArenaChunk
            {
                GpuBuffer buffer;
                VkDeviceSize used = 0;
                bool large = false; // one upload larger than kArenaChunk; freed when its flight retires
            };
            // Upload space in the submission being recorded: `bytes` at `offset` of `buffer`, CPU address `mapped`.
            struct StageSpan
            {
                VkBuffer buffer = VK_NULL_HANDLE;
                VmaAllocation allocation = nullptr;
                VkDeviceSize offset = 0;
                uint8_t *mapped = nullptr;
            };
            // Upload space for `bytes` (n4-4: from the flight's arena; PS2X_NATIVE_UPLOAD_ARENA=0: a buffer per upload,
            // drained at kStagingLimit). It may submit (site `site`), so it is taken right before the copy is recorded.
            bool stage(VkDeviceSize bytes, WaitSite site, StageSpan &out);
            void flushStage(const StageSpan &span, VkDeviceSize bytes);
            // The flight's arena used again: large chunks and those past kArenaKeep freed, the rest empty.
            void resetArena(std::vector<ArenaChunk> &arena);
            // A submission in flight: what it was recorded into and with, and what was released while it was recorded.
            struct Flight
            {
                VkCommandBuffer cmd = VK_NULL_HANDLE, uploadCmd = VK_NULL_HANDLE;
                VkFence fence = VK_NULL_HANDLE;
                bool pending = false;
                GpuBuffer ring;
                GpuBuffer span; // n5-4 part 2: the vertex span buffer it drew from (none when a span was open)
                std::vector<GpuBuffer> staging;
                std::vector<ArenaChunk> arena; // n4-4: the flight's upload chunks (the large ones last)
                VkDescriptorPool texelsPool = VK_NULL_HANDLE, gsMemoryPool = VK_NULL_HANDLE;
                bool texelsUsed = false, gsMemoryUsed = false;
                std::vector<std::function<void()>> garbage;
            };
            // The flight's submission done (waited for if it is not), its staging buffers freed, pools reset, garbage run.
            bool retire(Flight &f);
            // A released resource's end: once the submission being recorded is done (earlier ones are done before it).
            void defer(std::function<void()> fn);
            bool makeTexelsPool(VkDescriptorPool &pool);
            bool makeGsMemoryPool(VkDescriptorPool &pool);
            VkDescriptorSet keptGsMemorySet(VkTexture *image); // n6-4: the image's kept set (nullptr: Merge's)
            VkDescriptorSet allocateSet();
            VkDescriptorSet frameSet(VkTexture &color, VkTexture &depth);
            void forgetFrameSets(const VkTexture &target);
            // Presenting: 1 made, 0 the surface has no area now (minimized), -1 failed (m_error).
            int createSwapchain(uint32_t areaWidth, uint32_t areaHeight, uint32_t vsync);
            bool presentObjects();
            void destroySwapchain();

            Functions vk;
#ifdef _WIN32
            HMODULE m_library = nullptr;
#else
            void *m_library = nullptr;
#endif
            VkInstance m_instance = VK_NULL_HANDLE;
            VkPhysicalDevice m_physical = VK_NULL_HANDLE;
            PFN_vkGetPhysicalDeviceMemoryProperties2 m_getMemoryProperties2 = nullptr; // set when VK_EXT_memory_budget is there
            VkDevice m_device = VK_NULL_HANDLE;
            VkQueue m_queue = VK_NULL_HANDLE;
            VkQueue m_presentQueue = VK_NULL_HANDLE; // PS2X_FRAME_RATE_WARP_SHOWTHREAD: the presenter's own queue (a second one of the family), else m_queue
            uint32_t m_queueFamily = 0;
            VmaAllocator m_allocator = nullptr;
            VkCommandPool m_pool = VK_NULL_HANDLE;
            // One submission at a time, recorded until the CPU needs its results: frames and read-back copies in
            // m_cmd, uploads into new images in m_uploadCmd (submitted first: nothing in m_cmd used those images yet).
            VkCommandBuffer m_cmd = VK_NULL_HANDLE, m_uploadCmd = VK_NULL_HANDLE;
            bool m_cmdOpen = false, m_uploadOpen = false;
            std::vector<GpuBuffer> m_staging;
            VkDeviceSize m_stagingBytes = 0;
            std::vector<ArenaChunk> m_arena; // n4-4: the recording flight's upload chunks
            size_t m_arenaCursor = 0;        // the chunk the next upload tries first
            DeviceCounters m_counters;
            ClassClock *m_cls = nullptr;       // R0c: PS2X_NATIVE_FRAME_TIMING >= 2, the shared class clock; null when off (the scopes do nothing)
            WaitSiteCounters m_sites;          // n4-6: m_counters per call site
            WaitSite m_site = WaitSite::Other; // the site of the next submission (set before it, reset by submit)
            VkFence m_fence = VK_NULL_HANDLE;
            // The flight being recorded is m_cmd, m_uploadCmd, m_fence, m_ring, m_staging, m_texelsPool, m_gsMemoryPool
            // and m_garbage; m_flights[m_flight] is its (empty) seat, the others are in flight or free.
            Flight m_flights[kFlights];
            uint32_t m_flight = 0;
            std::vector<std::function<void()>> m_garbage;
            bool m_immediate = false; // the device is going: nothing in flight, releases end at once
            VkSampler m_copySamplers[5] = {}; // afsamp-1222: gs_draw.hlsl copySampler, immutable in m_setLayout; 4: clamped, not anisotropic (the plants)
            uint32_t m_copyTaps = 0; // their anisotropy (0: the card has none)
            VkDescriptorSetLayout m_setLayout = VK_NULL_HANDLE, m_frameSetLayout = VK_NULL_HANDLE, m_vuSetLayout = VK_NULL_HANDLE;
            std::vector<VkDescriptorPool> m_descriptorPools, m_vuPools;
            VkDescriptorPool m_framePool = VK_NULL_HANDLE;
            // Exact mode's sets by target pair (colour, depth). Sets of textures, targets and VU buffers that went are
            // used again: a game makes and drops them all the time.
            std::map<std::pair<const void *, const void *>, VkDescriptorSet> m_frameSets;
            std::vector<VkDescriptorSet> m_freeSets, m_freeFrameSets, m_freeVuSets;
            // Level B: the empty VU buffers (createBuffer(nullptr, ..), level B's 4 MB chunks) go back here
            // once no submission uses them (the deferred release) and are handed out again: a persistent ring, no buffer
            // created or destroyed per field after warm-up. Destroyed with the device.
            struct LbPooled { GpuBuffer gpu; VkDescriptorSet set; };
            std::vector<LbPooled> m_lbPool;
            bool m_lbNew = false; // warmVuBuffer: a new buffer, not one of the pool
            VkDescriptorSet m_frameSet = VK_NULL_HANDLE;
            VkPipelineLayout m_pipelineLayout = VK_NULL_HANDLE;
            VkPipelineLayout m_addLayout = VK_NULL_HANDLE; // ps_add: the same, and set 3 = Texture::bounds
            VkShaderModule m_shadowModules[4] = {}; // gs_shadow.hlsl: vs_mask, vs_mask_vu1, ps_mask, ps_shadow; made by warmShadow
            VkShaderModule m_vs = VK_NULL_HANDLE, m_ps = VK_NULL_HANDLE, m_psExact = VK_NULL_HANDLE, m_psPlants = VK_NULL_HANDLE, m_psExactPlants = VK_NULL_HANDLE, m_psExactOwn = VK_NULL_HANDLE, m_psAdd = VK_NULL_HANDLE, m_psAddLean = VK_NULL_HANDLE, m_vsVu1 = VK_NULL_HANDLE,
                           m_vsVu1Cut = VK_NULL_HANDLE;
            // copyTargetToTexture (exact mode): cs_texels, its sets from a pool reset at every submission.
            VkShaderModule m_texelsModule = VK_NULL_HANDLE;
            VkDescriptorSetLayout m_texelsSetLayout = VK_NULL_HANDLE;
            VkPipelineLayout m_texelsLayout = VK_NULL_HANDLE;
            VkPipeline m_texelsPipeline = VK_NULL_HANDLE;
            // TargetTexels::mean: cs_texels -D TEXELS_MEAN, the same layout and sets (null: not supported).
            VkShaderModule m_texelsMeanModule = VK_NULL_HANDLE;
            VkPipeline m_texelsMeanPipeline = VK_NULL_HANDLE;
            VkDescriptorPool m_texelsPool = VK_NULL_HANDLE;
            uint32_t m_texelsSets = 0;
            // presentMerged (exact mode): cs_merge, its sets from the texels pool (each counted as two there).
            VkShaderModule m_mergeModule = VK_NULL_HANDLE;
            VkDescriptorSetLayout m_mergeSetLayout = VK_NULL_HANDLE;
            VkPipelineLayout m_mergeLayout = VK_NULL_HANDLE;
            VkPipeline m_mergePipeline = VK_NULL_HANDLE;
            VkPipeline m_mergeDirectPipeline = VK_NULL_HANDLE; // PS2X_NATIVE_MERGE_DIRECT (gs_present_direct.h)
            VkShaderModule m_mergeDirectModule = VK_NULL_HANDLE;
            bool m_mergeDirectSaid = false;
            VkPipeline mergePipelineFor(MergeConstants &k);
            // PresentMerge::fxaa (PS2X_NATIVE_FXAA=1, gs_fxaa.hlsl): the merge writes `scratch`, the pass the picture itself (the slot's
            // image, the warp's ring). Made on the first use; layout and pool are the merge's.
            struct FxaaState
            {
                bool tried = false;
                VkShaderModule module = VK_NULL_HANDLE;
                VkPipeline pipe = VK_NULL_HANDLE;
                std::unique_ptr<VkTexture> scratch;
                uint64_t pictures = 0, kept = 0; // smoothed, and of these with the text / HUD cells known (one line at the end)
            };
            FxaaState m_fxaa;
            // PresentMerge::smooth (PS2X_NATIVE_TITLE_SMOOTH, gs_smooth.hlsl), made on the first title screen. Alone: the merge writes fxaa's scratch, the pass the picture. With the
            // edges too: the merge writes the picture, this pass the scratch, the edges the picture again.
            struct SmoothState
            {
                bool tried = false;
                VkShaderModule module = VK_NULL_HANDLE;
                VkPipeline pipe = VK_NULL_HANDLE;
                uint64_t pictures = 0;
            };
            SmoothState m_smooth;
            bool smoothReady();
            bool passScratch(uint32_t width, uint32_t height, VkTexture *&scratch);
            void smoothPass(VkDescriptorSet set, VkTexture &from, const PresentMerge &merge);
            // PS2X_MOVIE_UPSCALE (anime4k-build-1219, vk_movie_upscale.inc): made at the first movie frame, never before
            std::unique_ptr<MovieUpscaleState> m_a4k;
            bool m_a4kWindow = false;
            bool m_a4kReattach = false;
            uint64_t m_a4kSubmitFails = 0; // submissions that failed (their deferred timing reads would see old results)
        public:
            bool movieUpscaleReady(uint32_t w1, uint32_t h1, uint32_t scale) override;
            void movieUpscaleBegin() override;
            void movieUpscaleEnd() override;
        private:
            void a4kOff(const std::string &why);
            void a4kBuild();               // the worker thread: module, layouts, pipelines
            bool a4kResources(uint32_t w1, uint32_t h1, uint32_t scale);
            void a4kFreeImages(bool movieEnd = false);
            void a4kReadSlot(uint32_t q, const GpuBuffer &control, uint64_t movie, uint64_t fails); // deferred: a done submission's timing
            void a4kSummary(const char *what, bool idle = false);
            bool a4kTargetSet(VkTexture &target, VkDescriptorSet &set); // before recording
            void a4kRecord(VkDescriptorSet targetSet);                  // in m_cmd, after the merge into m_a4k->merged
            void a4kTeardown();
            void a4kExitLine(const char *what, bool idle = true);
            bool fxaaScratch(uint32_t width, uint32_t height, VkTexture *&scratch); // scratch null: not built in (the plain merge)
            void fxaaBind(VkDescriptorSet set, VkTexture &scratch, VkTexture &image);
            void fxaaPass(VkDescriptorSet set, VkTexture &scratch, const PresentMerge &merge); // in m_cmd, after the merge
            // PS2X_NATIVE_PRESENT_SHARP=1 (gs_sharp.hlsl; on by default with the native renderer, main.cpp): a window present that
            // shrinks the picture on an axis resamples
            // it with Lanczos-3 (cs_sharp, one pass per axis that changes, into the slot's `sharp` image at the fit rectangle's size,
            // then a 1:1 blit) instead of the blit's one linear tap. Made on the first use; the layout is the merge's, two sets per
            // present slot (a pass each).
            struct SharpState
            {
                std::once_flag once;
                VkShaderModule module = VK_NULL_HANDLE;
                VkPipeline pipe = VK_NULL_HANDLE;
                // PS2X_NATIVE_PRESENT_SHARP_FAST: gs_sharp.hlsl with -DSHARP_F16 (the float16 picture at the shrunk size for the blit
                // to magnify); half: the float16 path is ready; fusedTest: PS2X_NATIVE_TEST_SHARP_FUSED=1
                VkShaderModule moduleHalf = VK_NULL_HANDLE;
                VkPipeline pipeHalf = VK_NULL_HANDLE;
                bool half = false, fusedTest = false;
                VkDescriptorPool pool = VK_NULL_HANDLE;
                VkDescriptorSet sets[2 * kMaxSlots] = {};
            };
            SharpState m_sharp;
            bool sharpReady(); // false: the knob off, not built in or not made (the plain blit)
            // nft-warp (PS2X_FRAME_RATE_WARP=1, gs_warp.hlsl): the ring of the last two merged pictures, their luma grids and the
            // flow between them; made on the first PresentMerge::warp request. Sets: one per flight for the keep, one per present slot.
            struct WarpState
            {
                bool tried = false, ok = false;
                VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
                VkPipelineLayout layout = VK_NULL_HANDLE;
                VkShaderModule modules[7] = {};
                VkPipeline pipes[7] = {}; // luma, flow1, flow2, flowfilt, warp, fade, warp with WARP_NEAR (made with PS2X_FRAME_RATE_WARP_REAL=1 / 2 only)
                int showPipe = 4;         // the pipeline of an in-between show: 4, or 6 with that knob
                VkDescriptorPool pool = VK_NULL_HANDLE;
                VkDescriptorSet keepSets[kFlights] = {};
                VkDescriptorSet showSets[kMaxSlots] = {};
                std::unique_ptr<VkTexture> ring[2], luma[2], coarse, fine, fineMed;
                uint32_t width = 0, height = 0;
                int latest = -1;    // the newest picture's index in `ring`
                uint32_t count = 0; // pictures kept (0..2)
                uint32_t holdSeq = 0; // PS2X_WARP_HOLDOUT (tests)
            };
            WarpState m_warp;
            int m_warpMode = 0;     // showSlot: 2 = the in-between from the ring (set by presentMerged)
            bool m_warpCopy = false; // the newest picture itself (t = 1, or only one kept): blitted from the ring
            float m_warpT = 0.0f;
            VkDescriptorSet m_warpSet = VK_NULL_HANDLE;
            bool warpInit();
            bool warpImages(uint32_t width, uint32_t height);
            void warpBind(VkDescriptorSet set, VkTexture &f0, VkTexture &f1, VkTexture &out, int a, int b);
            void warpMemoryBarrier(VkCommandBuffer cmd);
            PresentResult warpKeep(const PresentMerge &merge);
            PresentResult warpShow(const PresentMerge &merge);
            // GS memory on the GPU (exact mode): device-local storage buffer, gs_memory.hlsl's three passes (Decode,
            // Store, Load), their sets (the buffer and the image) from a pool reset at every submission.
            GpuBuffer m_gsMemory;
            VkShaderModule m_gsMemoryModules[4] = {};
            VkPipeline m_gsMemoryPipelines[4] = {};
            VkPipeline m_gsMaskPipeline = VK_NULL_HANDLE; // PS2X_NATIVE_DEPTH_MASK: a Decode with kGsMemoryDepthMask
            VkShaderModule m_gsMaskModule = VK_NULL_HANDLE;
            VkPipeline gsMemoryPipeline(uint32_t kind, uint32_t flags) const
            {
                return kind == GsMemoryOp::Decode && (flags & kGsMemoryDepthMask) != 0u && m_gsMaskPipeline ? m_gsMaskPipeline : m_gsMemoryPipelines[kind];
            }
            VkDescriptorSetLayout m_gsMemorySetLayout = VK_NULL_HANDLE;
            VkPipelineLayout m_gsMemoryLayout = VK_NULL_HANDLE;
            VkDescriptorPool m_gsMemoryPool = VK_NULL_HANDLE;
            uint32_t m_gsMemorySets = 0;
            // n6-4 (keepGsMemorySets): pools of the kept sets (grown, never reset), the sets of images that went (used
            // again once the submission recorded at their release is done), Merge's set, counters.
            std::vector<VkDescriptorPool> m_keptGsPools;
            std::vector<VkDescriptorSet> m_freeKeptGsSets;
            VkDescriptorSet m_keptMergeSet = VK_NULL_HANDLE;
            uint64_t m_keptGsMade = 0, m_keptGsReused = 0, m_keptGsBinds = 0;
            // b3b (batchDecodes): copies into GS memory and decodes not recorded yet, in their order of arrival; no copy
            // writes what a pending decode before it reads (a copy into GS memory proper waits for no pending decode, a
            // ring slot is not used twice in a batch), so the copies go first.
            struct PendingCopy
            {
                VkBuffer src;
                VkBufferCopy region;
            };
            struct PendingDecode
            {
                VkTexture *image;
                VkDescriptorSet set;
                GsMemoryConstants k;
            };
            std::vector<PendingCopy> m_pendingCopies;
            std::vector<PendingDecode> m_pendingDecodes;
            std::vector<VkBufferCopy> m_flushRegions;
            uint32_t m_paletteNext = 0, m_paletteUsed = 0; // the ring's next slot; the slots the pending batch holds
            uint32_t m_paletteAt = kGsMemoryPalette;       // where the last CLUT entries went
            bool m_flushing = false;
            uint8_t m_op = DeviceCounters::OpOther; // b8: the op recording now (DeviceCounters::barriersBy, opsBy)
            bool m_exactSupported = false, m_exactFrame = false;
            bool m_gsRounding = false; // DeviceOptions::gsRounding
            bool m_anisotropy = false; // DeviceOptions::anisotropy
            uint32_t m_addBlend = 0;   // DeviceOptions::addBlend
            bool m_addScope = false;   // the open rendering scope has the colour target as a blended attachment (PipelineKey::add)
            uint64_t m_addDraws = 0, m_addScopes = 0, m_addLeanDraws = 0;
            void beginRendering();     // the frame's rendering scope, m_addScope says which
            void endRendering();       // ends it; a blended one is ordered before what follows
            bool useAdd(const Draw &d); // changes the scope where it is worth it
            std::unordered_map<uint32_t, VkPipeline> m_pipelines;
            // pipecache-1208 (PS2X_NATIVE_PIPELINE_CACHE, on by default): the cache every vkCreate*Pipelines gets (null when off),
            // its file, and the draw pipelines' creation stats (the knob set to 0 or 1: one line at the end).
            VkPipelineCache m_pipeCache = VK_NULL_HANDLE;
            std::unique_ptr<vkpc::Store> m_pipeStore;
            bool m_pipeStats = false, m_pipeSaltOn = false;
            uint32_t m_pipeSalt = 0; // PS2X_NATIVE_TEST_PIPE_SALT (test only): a specialization entry no shader reads
            std::chrono::steady_clock::time_point m_pipeEpoch{};
            double m_pipeInitMs = 0.0; // ms from the cache open to the device objects made (the start's compute pipelines)
            uint64_t m_pipeMade = 0, m_pipeNs = 0, m_pipeMaxNs = 0, m_pipeFirstMs = 0, m_pipeLateMade = 0, m_pipeLateNs = 0;
            void openPipelineCache();
            void closePipelineCache(); // device idle
            bool pipelineCacheData(std::vector<uint8_t> &out);
            std::unique_ptr<VkTexture> m_dummy;
            // writeTarget's 1x copy, blitted up to the target's scale (by format: R32U, RGBA8), made on first use.
            std::unique_ptr<VkTexture> m_scratchR32, m_scratchRgba8;
            bool m_blitR32 = false, m_blitRgba8 = false;
            GpuBuffer m_ring;
            GpuBuffer m_readback; // readback's host buffer, kept (every read-back waits for its copy)
            VkDeviceSize m_ringUsed = 0;
            // n5-4 part 2 (PS2X_NATIVE_VERTEX_SPAN): the vertex span buffer recording goes on with (made on first use; a
            // submission made while no span is open takes it and the next flight's comes back), its bytes in use, the
            // open span (first byte, room), whether it was written since its last flush, and a buffer a submission made
            // while a span was open had no use for.
            GpuBuffer m_span, m_spanSpare;
            VkDeviceSize m_spanUsed = 0, m_spanBegin = 0, m_spanRoom = 0;
            VkDeviceSize m_spanWant = kSpanSize; // the size of the next span buffer made; a smaller one goes when it comes back
            bool m_spanWarm = false;             // warmVertexBuffers: made at the start, larger ones in RAM as well
            uint32_t m_spanLate = 0;             // of those, made in play
            VkDeviceSize m_spanPeak = 0;         // the most one of them held
            bool m_spanFixed = false;            // no memory for a larger one: the size stays
            void wantSpan(VkDeviceSize size, VkDeviceSize most)
            {
                if (!m_spanFixed)
                    m_spanWant = std::max(m_spanWant, std::min(size, most));
            }
            bool m_spanOpen = false, m_spanWritten = false;
            // What the rendering scope has bound already (draw binds only what changes).
            VkPipeline m_boundPipeline = VK_NULL_HANDLE;
            VkDescriptorSet m_boundSets[3] = {};
            bool m_ringBound = false, m_spanBound = false;
            VkRect2D m_boundScissor{};
            bool m_scissorBound = false;
            VkTexture *m_frameColor = nullptr, *m_frameDepth = nullptr;
            bool m_recording = false;
            std::string m_description, m_error;

            // Presenting (DeviceOptions::present): two frame slots (each a command buffer, a fence, an acquire semaphore,
            // a host staging buffer and the frame's RGBA8 image), a render-done semaphore per swapchain image (kept
            // across swapchain changes, made when there are more images).
            struct PresentSlot
            {
                VkCommandBuffer cmd = VK_NULL_HANDLE;
                VkFence fence = VK_NULL_HANDLE;
                VkSemaphore acquired = VK_NULL_HANDLE;
                GpuBuffer staging;
                std::unique_ptr<VkTexture> image;
                bool submitted = false;
                // Show thread: this show's image came from the presenter (acquired ahead) with acquire semaphore m_acqSems[acqSem],
                // which goes back to the pool once this slot's fence is done.
                bool viaThread = false;
                uint32_t acqSem = ~0u;
                // n3 S5c: the overlay's vertices, indices and texture uploads of this slot's submission, and the
                // overlay textures dropped while it was recorded (freed once a wait for this slot's fence is done:
                // that covers every earlier submission too).
                GpuBuffer overlayVertices, overlayIndices, overlayStaging;
                std::vector<std::unique_ptr<VkTexture>> overlayGarbage;
                // PS2X_NATIVE_PRESENT_REDUCE=1: the halving chain of the present's downscale (made when the picture is more than 2x the window).
                std::unique_ptr<VkTexture> reduce[3];
                // PS2X_NATIVE_PRESENT_SHARP=1: the picture at the fit rectangle's size (cs_sharp), blitted 1:1; sharpRow: after the
                // first pass when both axes change (the rectangle's width, the picture's height); sharpHalf: PS2X_NATIVE_PRESENT_SHARP_FAST's
                // float16 picture (shrunk on one axis, the other left for the blit to magnify).
                std::unique_ptr<VkTexture> sharp, sharpRow, sharpHalf;
            };
            bool m_presentEnabled = false;
#ifdef _WIN32
            PFN_CreateWin32Surface m_createWin32Surface = nullptr;
#elif defined(__APPLE__)
            PFN_CreateMetalSurface m_createMetalSurface = nullptr;
#else
            PFN_CreateXlibSurface m_createXlibSurface = nullptr;
#endif
            VkSurfaceKHR m_surface = VK_NULL_HANDLE;
            VkSwapchainKHR m_swapchain = VK_NULL_HANDLE;
            VkFormat m_swapFormat = VK_FORMAT_UNDEFINED;
            VkExtent2D m_swapExtent{};
            VkPresentModeKHR m_swapMode = VK_PRESENT_MODE_FIFO_KHR;
            uint32_t m_swapAreaWidth = 0, m_swapAreaHeight = 0, m_swapVsync = ~0u;
            bool m_swapDirty = false, m_linearBlit = true;
            // Windows: VK_EXT_full_screen_exclusive is there, so the swapchain asks for windowed presents only.
            [[maybe_unused]] bool m_surfaceCaps2 = false; // used on Win32 only
            bool m_noExclusive = false;
            // A suboptimal swapchain is made again at most once a second (see suboptimal()).
            std::chrono::steady_clock::time_point m_swapMadeAt{};
            // Present statistics, one line at detachPresent: what was shown, what was skipped and why.
            struct PresentStats
            {
                uint64_t shown = 0, noExtent = 0, acquireOutOfDate = 0, acquireTimeout = 0, presentOutOfDate = 0;
                uint64_t suboptimal = 0, swapchains = 0;
                // createSwapchain's time (µs): all of it, its longest, the GPU idle wait, the create calls (with the
                // images and semaphores), the old swapchain's destroy; swapchains retired for later (keepSwapchain).
                uint64_t makeMicros = 0, makeMaxMicros = 0, idleMicros = 0, createMicros = 0, destroyMicros = 0, retired = 0;
            } m_presentStats;
            // keepSwapchain: a swapchain replaced by a new one, destroyed once m_slotWaits reaches until.
            struct RetiredSwapchain
            {
                VkSwapchainKHR swapchain = VK_NULL_HANDLE;
                std::vector<VkImageView> views;
                std::vector<VkSemaphore> renderDone;
                uint64_t until = 0;
            };
            std::vector<RetiredSwapchain> m_swapRetired;
            uint64_t m_slotWaits = 0; // present slot fences waited for (slotReady)
            void retireSwapchain();
            void retireSwapchains(bool all);
            void suboptimal();
            std::vector<VkImage> m_swapImages;
            std::vector<VkSemaphore> m_renderDone;
            VkCommandPool m_presentPool = VK_NULL_HANDLE;
            // nft-warp (PS2X_NATIVE_PRESENT_SLOTS=2..6, default 2 = as before): how many presents (the real picture and the warp shows)
            // can be in flight before the GS thread waits for a slot's fence (slotReady). The shows queue behind the real flight on
            // the single queue, so with 2 slots the GS thread waited about 6 ms per field in plaza (nftwarp6).
            PresentSlot m_slots[kMaxSlots];
            uint32_t m_slotCount = 2;
            PresentPhases m_phases;
            // PS2X_NATIVE_FRAME_TIMING=1 (native-hfps R0): a timestamp pair per flight and per present slot, written by
            // two command buffers recorded once (reset + start stamp, end stamp) around each submission; read once the
            // owner's fence is done. Both stamps at ALL_COMMANDS: the start one waits for the work submitted before, so
            // end - start is this submission's own GPU time (queue idle time not counted).
            static constexpr uint32_t kTimingPairs = kFlights + kMaxSlots;
            VkQueryPool m_timingPool = VK_NULL_HANDLE;
            VkCommandBuffer m_timingBegin[kTimingPairs] = {}, m_timingEnd[kTimingPairs] = {};
            bool m_timingPending[kTimingPairs] = {};
            double m_timingPeriod = 0; // ns per tick
            // R0e (=5): a timestamp where each op kind (m_op) starts recording into the flight's command buffer, in the query pool after
            // the pairs' queries; read with the flight's pair: the time from one stamp to the next belongs to the kind of the first.
            bool m_stamps = false;
            uint32_t m_stampN[kFlights] = {};
            uint8_t m_stampKind[kFlights][kStampMax] = {};
            int m_stampLast = -1;
            static uint32_t stampBase(uint32_t flight) { return 2u * (kFlights + kMaxSlots) + flight * kStampMax; }
            void markGpu(uint8_t kind);
            uint64_t m_timingMask = 0;
            bool m_timingBar = false; // the timestamps are on for the FPS bar's GPU field (while it shows) and the texture network's budget (while it runs)
            bool timingNow() const { return m_timingPool && (!m_timingBar || ps2_host_display::fpsBarVisible() || texUpscaleWantsGpuTime() || nativeGpuTiming().wantShadows.load(std::memory_order_relaxed)); }
            void initTiming();
            void readTiming(uint32_t pair);
            // L1 (PS2X_NATIVE_SUBMIT_CHUNK_MS=<ms>, default 0 = one submission per field, as before): a draw recorded <ms> or more after the
            // open submission's first draw first submits what is recorded (drain(): the same commands in the same order, split between two
            // draws, with the barrier and the binds a new submission needs), so the GPU works on the field while the GS thread records it.
            // Only when every other seat is done on the GPU: the GS thread never waits for a seat, at the chunk or the flush. The measure (the knob, or
            // PS2X_WARP_STAMPS=1; VK_EXT_calibrated_timestamps): the field's flush from its vkQueueSubmit (the GPU clock then) to its end stamp.
            double m_chunkMs = 0.0;
            bool m_chunksOn = true; // setSubmitChunks
            bool m_chunkNow = false, m_flushNow = false, m_chunkBusyNoted = false, m_calibratedWanted = false;
            std::chrono::steady_clock::time_point m_chunkStart{}, m_chunkProbe{}, m_lastChunkAt{};
            PFN_vkGetCalibratedTimestampsEXT m_calibrated = nullptr;
            uint64_t m_gpuAtSubmit[kFlights] = {};
            uint8_t m_pairKind[kFlights] = {}; // the flight's submission: 0 other, 1 a chunk, 2 a flush with m_gpuAtSubmit
            bool chunkDue();
            double m_retireMs = 0; // submit's wait for the oldest flight, read by presentMerged
            uint32_t m_slot = 0;
            std::string m_presentLogged;

            // ---- nft-warp-1 show thread (PS2X_FRAME_RATE_WARP_SHOWTHREAD=1, default off) ----
            // A presenter thread owns vkAcquireNextImageKHR / vkQueuePresentKHR (the swapchain's external sync) and the pacing of the shows;
            // the GS thread records and submits everything as before and takes images that were acquired ahead (show_presenter.h).
            // Presents go to a second VkQueue of the family when the device has one (PS2X_FRAME_RATE_WARP_SHOWTHREAD_QUEUE=shared forces the
            // shared queue), else to the shared queue behind m_queueMu, which the GS thread's submits then also take (counted).
            bool m_showWanted = false, m_showFailed = false, m_showSecondQueue = false, m_showQueueLock = false, m_showNoWait = false;
            bool m_showLogged = false, m_showStampSet = false;
            std::mutex m_queueMu;
            ShowPresenter m_show;
            WarpBetweenPace m_betweenPace; // pace-b-1220: GS thread
            // pace-lite-1220 probe (log only, with the GPU timestamps on): 4 stamps per present slot inside slot.cmd (start, after the
            // warp, before the final blit (the swapchain clear and the sharp pass between), end); read when the slot is recorded again. Sums by in-between / real show.
            struct LiteStamps
            {
                VkQueryPool pool = VK_NULL_HANDLE;
                bool tried = false;
                bool pending[kMaxSlots] = {}, warp[kMaxSlots] = {};
                double warpMs[2] = {}, sharpMs[2] = {}, restMs[2] = {}, allMs[2] = {}; // [0] real (copy), [1] in-between (warp)
                uint64_t n[2] = {}, clearsSkipped = 0, clears = 0;
            } m_lite;
            std::vector<VkSemaphore> m_acqSems, m_acqGarbage; // acquire semaphores by id; signalled by an acquire and never waited (freed with the device idle)
            std::vector<uint32_t> m_acqFree;
            std::mutex m_acqMu;
            uint32_t m_minImages = 0, m_showDepth = 0;
            double m_showMinGapMs = 5.2;
            std::atomic<int> m_showResult{0};       // the worker's last failing VkResult
            std::atomic<bool> m_showSubopt{false};  // an acquire answered suboptimal
            struct ShowCounters // the GS thread's own numbers (read by waitSites on the GS thread)
            {
                uint64_t dropped = 0, queueLockWaits = 0, queueLockMicros = 0, submitCalls = 0, submitMicros = 0, submitMaxMicros = 0, stops = 0, fallbacks = 0;
            } m_showCounters;
            std::atomic<uint64_t> m_gridPostMoved{0}, m_gridPostUntargeted{0};
            std::atomic<uint64_t> m_untargetedBy[5] = {}; // fps-cap-1214 g (log only): untargeted posts per warpShowSource() // fps-cap-1214 N1 (GS thread writes, exit line reads)
            std::atomic<uint64_t> m_showLastWall{0}, m_showLastCpu{0};
            std::unique_lock<std::mutex> lockQueue();
            void noteSubmit(std::chrono::steady_clock::time_point from);
            int acquireViaThread(PresentSlot &slot, uint32_t areaWidth, uint32_t areaHeight, uint32_t vsync, uint32_t &index);
            bool startShowThread();
            void stopShowThread();
            void taintAcqSem(uint32_t id);
            void releaseAcqSem(uint32_t id);
            void destroyAcqSems();
            void freeAcqGarbage();
            void showEntryLost(PresentSlot &slot);
            // present / presentMerged: the slot's last submission done and its image at the frame's size; the next
            // swapchain image; the slot's commands (the frame's upload when `rgba` is given, else the image as it is)
            // blitting the image into it, submitted and presented.
            bool slotReady(PresentSlot &slot, uint32_t width, uint32_t height);
            PresentResult acquireImage(PresentSlot &slot, uint32_t areaWidth, uint32_t areaHeight, uint32_t vsync, uint32_t &index);
            PresentResult acquireImageInline(PresentSlot &slot, uint32_t areaWidth, uint32_t areaHeight, uint32_t vsync, uint32_t &index);
            PresentResult showSlot(PresentSlot &slot, uint32_t index, uint32_t width, uint32_t height, uint32_t areaWidth,
                                   uint32_t areaHeight, const Rect &dst, const void *rgba, const OverlayList *overlay);

            // n3 S5c: the host UI's overlay (render_device.h OverlayList), drawn into the swapchain image after the
            // blit with gs_overlay.hlsl. Nothing of it exists until the first overlay with something to draw: then the
            // swapchain is made again as a colour attachment too (once), and the objects below are made. Without an
            // overlay a present records exactly what it did before. A failure turns the overlay off (said once); the
            // present goes on without it.
            struct OverlayGpuTexture
            {
                uint64_t version = 0;
                std::unique_ptr<VkTexture> image; // its own view and set; no release (freeOverlayTexture ends it)
            };
            std::unordered_map<uint64_t, OverlayGpuTexture> m_overlayTextures; // by OverlayTexture::id
            std::vector<VkImageView> m_swapViews; // per swapchain image, made when an overlay is first drawn into it
            VkImageUsageFlags m_swapUsage = 0;
            bool m_overlayWanted = false, m_overlayOff = false;
            VkDescriptorSetLayout m_overlaySetLayout = VK_NULL_HANDLE;
            VkPipelineLayout m_overlayLayout = VK_NULL_HANDLE;
            VkSampler m_overlaySampler = VK_NULL_HANDLE;
            VkShaderModule m_overlayVs = VK_NULL_HANDLE, m_overlayPs = VK_NULL_HANDLE;
            VkDescriptorPool m_overlayPool = VK_NULL_HANDLE;
            VkPipeline m_overlayPipeline = VK_NULL_HANDLE;
            VkFormat m_overlayPipelineFormat = VK_FORMAT_UNDEFINED;
            // An overlay to draw: the next swapchain is made as a colour attachment too.
            void overlayWant(const OverlayList *overlay)
            {
                if (overlay && !overlay->commands.empty() && !m_overlayWanted && !m_overlayOff)
                {
                    m_overlayWanted = true;
                    if (m_swapchain)
                        m_swapDirty = true;
                }
            }
            void overlayFail(const char *what, const std::string &keepError);
            bool overlayObjects(uint32_t index); // the pipeline for m_swapFormat and the image's view
            bool overlayUpload(PresentSlot &slot, const OverlayList &list); // textures synced, uploads recorded
            void overlayDraw(PresentSlot &slot, uint32_t index, const OverlayList &list);
            void freeOverlayTexture(std::unique_ptr<VkTexture> &t);
            void unsubmittedGarbage(PresentSlot &slot); // a failed present's dropped overlay textures
            void destroyOverlay(); // device idle
        };

        VulkanDevice::~VulkanDevice()
        {
            if (m_device)
            {
                stopShowThread();
                if (m_a4k && m_a4k->worker.joinable())
                    m_a4k->worker.join(); // PS2X_MOVIE_UPSCALE: its pipelines use the pipeline cache closed below
                if (m_recording)
                {
                    endRendering();
                    m_recording = false;
                }
                m_site = WaitSite::Immediate;
                submit(true);
                vk.vkDeviceWaitIdle(m_device);
                m_immediate = true;
                detachPresent();
                closePipelineCache();
            }
            m_dummy.reset();
            m_scratchR32.reset();
            m_scratchRgba8.reset();
            if (m_device)
            {
                for (auto &[key, p] : m_pipelines)
                    vk.vkDestroyPipeline(m_device, p, nullptr);
                freeBuffer(m_ring);
                if (m_spanWarm)
                    std::fprintf(stderr, "[gs] native submit adapt: vertex buffers: %u made in play, at most %.1f of %.0f MB used in one\n", m_spanLate,
                                 double(m_spanPeak) / 1048576.0, double(m_spanWant) / 1048576.0);
                freeBuffer(m_span);
                freeBuffer(m_spanSpare);
                for (ArenaChunk &c : m_arena)
                    freeBuffer(c.buffer);
                m_arena.clear();
                for (Flight &f : m_flights)
                {
                    freeBuffer(f.ring);
                    freeBuffer(f.span);
                    for (ArenaChunk &c : f.arena)
                        freeBuffer(c.buffer);
                    f.arena.clear();
                    if (f.fence && f.fence != m_fence)
                        vk.vkDestroyFence(m_device, f.fence, nullptr);
                    if (f.texelsPool && f.texelsPool != m_texelsPool)
                        vk.vkDestroyDescriptorPool(m_device, f.texelsPool, nullptr);
                    if (f.gsMemoryPool && f.gsMemoryPool != m_gsMemoryPool)
                        vk.vkDestroyDescriptorPool(m_device, f.gsMemoryPool, nullptr);
                }
                freeBuffer(m_readback);
                for (VkDescriptorPool pool : m_descriptorPools)
                    vk.vkDestroyDescriptorPool(m_device, pool, nullptr);
                if (m_keptGsBinds)
                    std::fprintf(stderr, "[gs] native: PS2X_NATIVE_KEEP_SETS: %llu GS memory ops on kept sets, %llu sets made, %llu used again\n",
                                 static_cast<unsigned long long>(m_keptGsBinds), static_cast<unsigned long long>(m_keptGsMade),
                                 static_cast<unsigned long long>(m_keptGsReused));
                if (m_chunkMs > 0.0)
                {
                    const NativeGpuTiming &tg = nativeGpuTiming();
                    const uint64_t lc = tg.leadCount.load(std::memory_order_relaxed), sc = tg.flushSpanCount.load(std::memory_order_relaxed),
                                   pc = tg.postCount.load(std::memory_order_relaxed);
                    std::fprintf(stderr, "[gs] native submit chunks: %llu chunk submissions, %llu chunk points passed at a busy seat; tail: flush to end "
                                         "mean %.3f ms, the flush's own GPU %.3f ms, last chunk %.3f ms before the flush (%llu flushes with a chunk, %llu without)\n",
                                 static_cast<unsigned long long>(tg.chunkSubmits.load(std::memory_order_relaxed)),
                                 static_cast<unsigned long long>(tg.chunkBusy.load(std::memory_order_relaxed)),
                                 pc ? static_cast<double>(tg.postNs.load(std::memory_order_relaxed)) * 1e-6 / static_cast<double>(pc) : 0.0,
                                 sc ? static_cast<double>(tg.flushSpanNs.load(std::memory_order_relaxed)) * 1e-6 / static_cast<double>(sc) : 0.0,
                                 lc ? static_cast<double>(tg.leadNs.load(std::memory_order_relaxed)) * 1e-6 / static_cast<double>(lc) : 0.0,
                                 static_cast<unsigned long long>(lc), static_cast<unsigned long long>(tg.flushNoChunk.load(std::memory_order_relaxed)));
                }
                for (VkDescriptorPool pool : m_keptGsPools)
                    vk.vkDestroyDescriptorPool(m_device, pool, nullptr);
                if (m_vs)
                    vk.vkDestroyShaderModule(m_device, m_vs, nullptr);
                if (m_ps)
                    vk.vkDestroyShaderModule(m_device, m_ps, nullptr);
                if (m_psPlants)
                    vk.vkDestroyShaderModule(m_device, m_psPlants, nullptr);
                if (m_psExactPlants)
                    vk.vkDestroyShaderModule(m_device, m_psExactPlants, nullptr);
                if (m_psExactOwn)
                    vk.vkDestroyShaderModule(m_device, m_psExactOwn, nullptr);
                if (m_psAdd)
                    vk.vkDestroyShaderModule(m_device, m_psAdd, nullptr);
                if (m_psAddLean)
                    vk.vkDestroyShaderModule(m_device, m_psAddLean, nullptr);
                if (m_addDraws)
                    std::fprintf(stderr, "[gs] native add blend: %llu draws in %llu scopes (PS2X_NATIVE_ADD_BLEND)\n",
                                 static_cast<unsigned long long>(m_addDraws), static_cast<unsigned long long>(m_addScopes));
                if (m_addLeanDraws)
                    std::fprintf(stderr, "[gs] native add lean: %llu of these draws (PS2X_NATIVE_ADD_LEAN)\n", static_cast<unsigned long long>(m_addLeanDraws));
                if (m_psExact)
                    vk.vkDestroyShaderModule(m_device, m_psExact, nullptr);
                for (VkShaderModule m : m_shadowModules)
                    if (m)
                        vk.vkDestroyShaderModule(m_device, m, nullptr);
                if (m_vsVu1)
                    vk.vkDestroyShaderModule(m_device, m_vsVu1, nullptr);
                if (m_vsVu1Cut)
                    vk.vkDestroyShaderModule(m_device, m_vsVu1Cut, nullptr);
                for (VkDescriptorPool pool : m_vuPools)
                    vk.vkDestroyDescriptorPool(m_device, pool, nullptr);
                if (m_vuSetLayout)
                    vk.vkDestroyDescriptorSetLayout(m_device, m_vuSetLayout, nullptr);
                if (m_texelsPipeline)
                    vk.vkDestroyPipeline(m_device, m_texelsPipeline, nullptr);
                if (m_texelsMeanPipeline)
                    vk.vkDestroyPipeline(m_device, m_texelsMeanPipeline, nullptr);
                if (m_texelsMeanModule)
                    vk.vkDestroyShaderModule(m_device, m_texelsMeanModule, nullptr);
                if (m_texelsLayout)
                    vk.vkDestroyPipelineLayout(m_device, m_texelsLayout, nullptr);
                if (m_texelsSetLayout)
                    vk.vkDestroyDescriptorSetLayout(m_device, m_texelsSetLayout, nullptr);
                if (m_texelsPool)
                    vk.vkDestroyDescriptorPool(m_device, m_texelsPool, nullptr);
                if (m_texelsModule)
                    vk.vkDestroyShaderModule(m_device, m_texelsModule, nullptr);
                for (VkPipeline &pl : m_warp.pipes)
                    if (pl)
                        vk.vkDestroyPipeline(m_device, pl, nullptr);
                for (VkShaderModule &sm : m_warp.modules)
                    if (sm)
                        vk.vkDestroyShaderModule(m_device, sm, nullptr);
                if (m_warp.pool)
                    vk.vkDestroyDescriptorPool(m_device, m_warp.pool, nullptr);
                if (m_warp.layout)
                    vk.vkDestroyPipelineLayout(m_device, m_warp.layout, nullptr);
                if (m_warp.setLayout)
                    vk.vkDestroyDescriptorSetLayout(m_device, m_warp.setLayout, nullptr);
                m_warp.ring[0].reset(), m_warp.ring[1].reset(), m_warp.luma[0].reset(), m_warp.luma[1].reset(), m_warp.coarse.reset(),
                    m_warp.fine.reset(), m_warp.fineMed.reset();
                a4kTeardown();
                m_fxaa.scratch.reset();
                if (m_smooth.pipe)
                    vk.vkDestroyPipeline(m_device, m_smooth.pipe, nullptr);
                if (m_smooth.module)
                    vk.vkDestroyShaderModule(m_device, m_smooth.module, nullptr);
                if (m_fxaa.pipe)
                    vk.vkDestroyPipeline(m_device, m_fxaa.pipe, nullptr);
                if (m_fxaa.module)
                    vk.vkDestroyShaderModule(m_device, m_fxaa.module, nullptr);
                if (m_sharp.pipe)
                    vk.vkDestroyPipeline(m_device, m_sharp.pipe, nullptr);
                if (m_sharp.module)
                    vk.vkDestroyShaderModule(m_device, m_sharp.module, nullptr);
                if (m_sharp.pipeHalf)
                    vk.vkDestroyPipeline(m_device, m_sharp.pipeHalf, nullptr);
                if (m_sharp.moduleHalf)
                    vk.vkDestroyShaderModule(m_device, m_sharp.moduleHalf, nullptr);
                if (m_sharp.pool)
                    vk.vkDestroyDescriptorPool(m_device, m_sharp.pool, nullptr);
                if (m_mergeDirectPipeline)
                    vk.vkDestroyPipeline(m_device, m_mergeDirectPipeline, nullptr);
                if (m_mergeDirectModule)
                    vk.vkDestroyShaderModule(m_device, m_mergeDirectModule, nullptr);
                if (m_mergePipeline)
                    vk.vkDestroyPipeline(m_device, m_mergePipeline, nullptr);
                if (m_mergeLayout)
                    vk.vkDestroyPipelineLayout(m_device, m_mergeLayout, nullptr);
                if (m_mergeSetLayout)
                    vk.vkDestroyDescriptorSetLayout(m_device, m_mergeSetLayout, nullptr);
                if (m_mergeModule)
                    vk.vkDestroyShaderModule(m_device, m_mergeModule, nullptr);
                if (m_gsMemory.buffer)
                    vmaDestroyBuffer(m_allocator, m_gsMemory.buffer, m_gsMemory.allocation);
                for (uint32_t i = 0; i < 4; ++i)
                {
                    if (m_gsMemoryPipelines[i])
                        vk.vkDestroyPipeline(m_device, m_gsMemoryPipelines[i], nullptr);
                    if (m_gsMemoryModules[i])
                        vk.vkDestroyShaderModule(m_device, m_gsMemoryModules[i], nullptr);
                }
                if (m_gsMaskPipeline)
                    vk.vkDestroyPipeline(m_device, m_gsMaskPipeline, nullptr);
                if (m_gsMaskModule)
                    vk.vkDestroyShaderModule(m_device, m_gsMaskModule, nullptr);
                if (m_gsMemoryLayout)
                    vk.vkDestroyPipelineLayout(m_device, m_gsMemoryLayout, nullptr);
                if (m_gsMemorySetLayout)
                    vk.vkDestroyDescriptorSetLayout(m_device, m_gsMemorySetLayout, nullptr);
                if (m_gsMemoryPool)
                    vk.vkDestroyDescriptorPool(m_device, m_gsMemoryPool, nullptr);
                if (m_framePool)
                    vk.vkDestroyDescriptorPool(m_device, m_framePool, nullptr);
                if (m_frameSetLayout)
                    vk.vkDestroyDescriptorSetLayout(m_device, m_frameSetLayout, nullptr);
                if (m_addLayout)
                    vk.vkDestroyPipelineLayout(m_device, m_addLayout, nullptr);
                if (m_pipelineLayout)
                    vk.vkDestroyPipelineLayout(m_device, m_pipelineLayout, nullptr);
                if (m_setLayout)
                    vk.vkDestroyDescriptorSetLayout(m_device, m_setLayout, nullptr);
                for (VkSampler s : m_copySamplers)
                    if (s)
                        vk.vkDestroySampler(m_device, s, nullptr);
                if (m_fence)
                    vk.vkDestroyFence(m_device, m_fence, nullptr);
                if (m_timingPool)
                    vk.vkDestroyQueryPool(m_device, m_timingPool, nullptr);
                if (m_lite.pool)
                    vk.vkDestroyQueryPool(m_device, m_lite.pool, nullptr);
                m_lite.pool = VK_NULL_HANDLE;
                if (m_pool)
                    vk.vkDestroyCommandPool(m_device, m_pool, nullptr);
                for (const LbPooled &e : m_lbPool) // level B
                    vmaDestroyBuffer(m_allocator, e.gpu.buffer, e.gpu.allocation);
                m_lbPool.clear();
                if (m_allocator)
                    vmaDestroyAllocator(m_allocator);
                vk.vkDestroyDevice(m_device, nullptr);
            }
            if (m_instance)
                vk.vkDestroyInstance(m_instance, nullptr);
#ifdef _WIN32
            if (m_library)
                FreeLibrary(m_library);
#else
            if (m_library)
                dlclose(m_library);
#endif
        }

        bool VulkanDevice::loadLoader()
        {
#ifdef _WIN32
            m_library = LoadLibraryA("vulkan-1.dll");
            if (m_library)
                vk.vkGetInstanceProcAddr =
                    reinterpret_cast<PFN_vkGetInstanceProcAddr>(reinterpret_cast<void *>(GetProcAddress(m_library, "vkGetInstanceProcAddr")));
#else
#ifdef __APPLE__
            // macOS: PS2X_VULKAN_LIBRARY, then the MoltenVK the release ships next to toa, then the Vulkan loader, then
            // MoltenVK itself (an ICD that exports vkGetInstanceProcAddr: no loader needed). Homebrew: brew install molten-vk.
            const char *names[] = {std::getenv("PS2X_VULKAN_LIBRARY"), "@executable_path/libMoltenVK.dylib", "libvulkan.1.dylib",
                                   "libMoltenVK.dylib",
                                   "/opt/homebrew/lib/libMoltenVK.dylib", "/usr/local/lib/libMoltenVK.dylib"};
#else
            const char *names[] = {std::getenv("PS2X_VULKAN_LIBRARY"), "libvulkan.so.1", "libvulkan.so"};
#endif
            for (const char *name : names)
                if (!m_library && name && *name)
                    m_library = dlopen(name, RTLD_NOW | RTLD_LOCAL);
            if (m_library)
                vk.vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(m_library, "vkGetInstanceProcAddr"));
#endif
            if (!vk.vkGetInstanceProcAddr)
            {
                m_error = "Vulkan: no Vulkan loader (vulkan-1.dll / libvulkan.so.1 / libMoltenVK.dylib, or PS2X_VULKAN_LIBRARY): "
                          "install a Vulkan driver";
                return false;
            }
#define TOA_VK_LOAD(name) vk.name = reinterpret_cast<PFN_##name>(vk.vkGetInstanceProcAddr(nullptr, #name));
            TOA_VK_GLOBAL(TOA_VK_LOAD)
#undef TOA_VK_LOAD
            if (!vk.vkCreateInstance)
            {
                m_error = "Vulkan: the loader has no vkCreateInstance";
                return false;
            }
            return true;
        }

        bool VulkanDevice::init(const DeviceOptions &options)
        {
            m_gsRounding = options.gsRounding;
            m_anisotropy = options.anisotropy;
            m_addBlend = options.addBlend;
            if (!loadLoader())
                return false;
            uint32_t version = VK_API_VERSION_1_0;
            if (vk.vkEnumerateInstanceVersion)
                vk.vkEnumerateInstanceVersion(&version);
            if (version < VK_API_VERSION_1_3)
            {
                m_error = "Vulkan: the loader supports only Vulkan " + std::to_string(VK_API_VERSION_MAJOR(version)) + "." +
                          std::to_string(VK_API_VERSION_MINOR(version)) + "; 1.3 is needed";
                return false;
            }
            VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
            app.pApplicationName = "toa native renderer";
            app.apiVersion = VK_API_VERSION_1_3;
            VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
            ici.pApplicationInfo = &app;
            const char *validation = "VK_LAYER_KHRONOS_validation";
            if (options.debug)
            {
                uint32_t count = 0;
                vk.vkEnumerateInstanceLayerProperties(&count, nullptr);
                std::vector<VkLayerProperties> layers(count);
                vk.vkEnumerateInstanceLayerProperties(&count, layers.data());
                const bool found = std::any_of(layers.begin(), layers.end(),
                                               [&](const VkLayerProperties &l) { return std::strcmp(l.layerName, validation) == 0; });
                if (found)
                {
                    ici.enabledLayerCount = 1;
                    ici.ppEnabledLayerNames = &validation;
                }
                else
                    std::fprintf(stderr, "Vulkan: %s not installed, running without it\n", validation);
            }
            std::vector<const char *> instanceExtensions;
            bool surfaceExtensions = false;
            {
                uint32_t count = 0;
                if (vk.vkEnumerateInstanceExtensionProperties)
                    vk.vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr);
                std::vector<VkExtensionProperties> available(count);
                if (count)
                    vk.vkEnumerateInstanceExtensionProperties(nullptr, &count, available.data());
                available.resize(count);
                auto has = [&](const char *name)
                { return std::any_of(available.begin(), available.end(), [&](const VkExtensionProperties &e) { return std::strcmp(e.extensionName, name) == 0; }); };
                if (options.present)
                {
                    if (has(VK_KHR_SURFACE_EXTENSION_NAME) && has(kPlatformSurfaceExtension))
                    {
                        instanceExtensions.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
                        instanceExtensions.push_back(kPlatformSurfaceExtension);
                        surfaceExtensions = true;
#ifdef _WIN32
                        if (has("VK_KHR_get_surface_capabilities2")) // VK_EXT_full_screen_exclusive needs it
                        {
                            instanceExtensions.push_back("VK_KHR_get_surface_capabilities2");
                            m_surfaceCaps2 = true;
                        }
#endif
                    }
                    else
                        std::fprintf(stderr, "[gs] native: the Vulkan driver has no %s / %s, so it cannot present on a window\n",
                                     VK_KHR_SURFACE_EXTENSION_NAME, kPlatformSurfaceExtension);
                }
#ifdef __APPLE__
                // Portability drivers (MoltenVK behind the loader) are listed only with VK_KHR_portability_enumeration. macOS
                // only: elsewhere it would also list layered drivers (Dozen on Windows) that can tie with the GPU in pickDevice.
                if (has(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME))
                {
                    ici.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
                    instanceExtensions.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
                }
#endif
                ici.enabledExtensionCount = static_cast<uint32_t>(instanceExtensions.size());
                ici.ppEnabledExtensionNames = instanceExtensions.empty() ? nullptr : instanceExtensions.data();
            }
            VkResult r = vk.vkCreateInstance(&ici, nullptr, &m_instance);
            if (r != VK_SUCCESS)
                return fail("vkCreateInstance", r);
#define TOA_VK_LOAD(name) vk.name = reinterpret_cast<PFN_##name>(vk.vkGetInstanceProcAddr(m_instance, #name));
            TOA_VK_INSTANCE(TOA_VK_LOAD)
            bool surfaceFunctions = surfaceExtensions;
            if (surfaceFunctions)
            {
                TOA_VK_SURFACE(TOA_VK_LOAD)
#define TOA_VK_CHECK(name) surfaceFunctions = surfaceFunctions && vk.name != nullptr;
                TOA_VK_SURFACE(TOA_VK_CHECK)
#undef TOA_VK_CHECK
#ifdef _WIN32
                m_createWin32Surface = reinterpret_cast<PFN_CreateWin32Surface>(vk.vkGetInstanceProcAddr(m_instance, "vkCreateWin32SurfaceKHR"));
                surfaceFunctions = surfaceFunctions && m_createWin32Surface;
#elif defined(__APPLE__)
                m_createMetalSurface = reinterpret_cast<PFN_CreateMetalSurface>(vk.vkGetInstanceProcAddr(m_instance, "vkCreateMetalSurfaceEXT"));
                surfaceFunctions = surfaceFunctions && m_createMetalSurface;
#else
                m_createXlibSurface = reinterpret_cast<PFN_CreateXlibSurface>(vk.vkGetInstanceProcAddr(m_instance, "vkCreateXlibSurfaceKHR"));
                surfaceFunctions = surfaceFunctions && m_createXlibSurface;
#endif
            }
#undef TOA_VK_LOAD
            if (!pickDevice(options))
                return false;

            const float priority[2] = {1.0f, 1.0f};
            VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
            qci.queueFamilyIndex = m_queueFamily;
            qci.queueCount = 1;
            qci.pQueuePriorities = priority;
            // PS2X_FRAME_RATE_WARP_SHOWTHREAD=1 (default off): a second queue of the family for the presenter thread when the device has one
            // (PS2X_FRAME_RATE_WARP_SHOWTHREAD_QUEUE=shared: never). Knob off: one queue, as before.
            {
                const char *st = std::getenv("PS2X_FRAME_RATE_WARP_SHOWTHREAD");
                m_showWanted = st && *st == '1';
                if (m_showWanted)
                {
                    const char *sq = std::getenv("PS2X_FRAME_RATE_WARP_SHOWTHREAD_QUEUE");
                    uint32_t qcount = 0;
                    vk.vkGetPhysicalDeviceQueueFamilyProperties(m_physical, &qcount, nullptr);
                    std::vector<VkQueueFamilyProperties> fams(qcount);
                    vk.vkGetPhysicalDeviceQueueFamilyProperties(m_physical, &qcount, fams.data());
                    if (!(sq && std::strcmp(sq, "shared") == 0) && m_queueFamily < qcount && fams[m_queueFamily].queueCount >= 2)
                        qci.queueCount = 2;
                    if (const char *sm = std::getenv("PS2X_FRAME_RATE_WARP_SHOWGAP_MS"); sm && *sm)
                        m_showMinGapMs = std::max(0.0, std::atof(sm));
                }
            }
            // Exact mode: fragment shader interlock (pixel, ordered) and stores from fragment shaders, when the GPU has them.
            uint32_t extensionCount = 0;
            vk.vkEnumerateDeviceExtensionProperties(m_physical, nullptr, &extensionCount, nullptr);
            std::vector<VkExtensionProperties> extensions(extensionCount);
            vk.vkEnumerateDeviceExtensionProperties(m_physical, nullptr, &extensionCount, extensions.data());
            const char *interlockName = VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME;
            const bool hasInterlockExtension = std::any_of(extensions.begin(), extensions.end(), [&](const VkExtensionProperties &e)
                                                           { return std::strcmp(e.extensionName, interlockName) == 0; });
            VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT interlock{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT};
            VkPhysicalDeviceFeatures2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            query.pNext = hasInterlockExtension ? &interlock : nullptr;
            vk.vkGetPhysicalDeviceFeatures2(m_physical, &query);
            m_exactSupported = hasInterlockExtension && interlock.fragmentShaderPixelInterlock && query.features.fragmentStoresAndAtomics;
            // PS2X_NATIVE_TEST_NO_INTERLOCK=1 (test only): the device acts as one without fragment shader interlock, so a GPU
            // that has it can prove the start-up fallback (gs_native_backend.cpp vulkanDeviceUsable).
            if (const char *noInterlock = std::getenv("PS2X_NATIVE_TEST_NO_INTERLOCK"); noInterlock && *noInterlock == '1')
                m_exactSupported = false;
            // The FPS bar's VRAM field (localMemoryUsedMB): only with VK_EXT_memory_budget; nothing is enabled for it.
            if (std::any_of(extensions.begin(), extensions.end(), [](const VkExtensionProperties &e)
                            { return std::strcmp(e.extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME) == 0; }))
                m_getMemoryProperties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties2>(
                    vk.vkGetInstanceProcAddr(m_instance, "vkGetPhysicalDeviceMemoryProperties2"));

            VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT enableInterlock{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT};
            enableInterlock.fragmentShaderPixelInterlock = VK_TRUE;
            VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
            f13.dynamicRendering = VK_TRUE;
            f13.synchronization2 = VK_TRUE;
            f13.shaderDemoteToHelperInvocation = VK_TRUE; // ps's discard (DXC, vulkan1.3); every 1.3 device has it
            f13.pNext = m_exactSupported ? &enableInterlock : nullptr;
            VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            f2.pNext = &f13;
            f2.features.dualSrcBlend = VK_TRUE;
            f2.features.samplerAnisotropy = query.features.samplerAnisotropy; // afsamp-1222
            m_copyTaps = query.features.samplerAnisotropy ? 1u : 0u;          // the limit below, with the samplers
            f2.features.fragmentStoresAndAtomics = m_exactSupported ? VK_TRUE : VK_FALSE;
            VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
            dci.pNext = &f2;
            dci.queueCreateInfoCount = 1;
            static VkQueueRequest *const request = new VkQueueRequest; // nvcrash-1227: never freed (vk_queue_request.h)
            dci.pQueueCreateInfos = request->set(m_queueFamily, qci.queueCount, priority[0]);
            // A portability driver (MoltenVK) requires VK_KHR_portability_subset enabled when it advertises it. The renderer
            // uses none of the features it can take away (triangle fans, point polygons, sampler LOD bias).
            const char *portabilitySubset = "VK_KHR_portability_subset";
            std::vector<const char *> deviceExtensions;
            if (m_exactSupported)
                deviceExtensions.push_back(interlockName);
            if (std::any_of(extensions.begin(), extensions.end(), [&](const VkExtensionProperties &e)
                            { return std::strcmp(e.extensionName, portabilitySubset) == 0; }))
                deviceExtensions.push_back(portabilitySubset);
            bool swapchain = false;
            if (surfaceFunctions)
            {
                swapchain = std::any_of(extensions.begin(), extensions.end(), [&](const VkExtensionProperties &e)
                                        { return std::strcmp(e.extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0; });
                if (swapchain)
                    deviceExtensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
                else
                    std::fprintf(stderr, "[gs] native: the Vulkan device has no %s, so it cannot present on a window\n",
                                 VK_KHR_SWAPCHAIN_EXTENSION_NAME);
#ifdef _WIN32
                const char *exclusiveName = "VK_EXT_full_screen_exclusive";
                if (swapchain && m_surfaceCaps2 && std::any_of(extensions.begin(), extensions.end(), [&](const VkExtensionProperties &e)
                                                               { return std::strcmp(e.extensionName, exclusiveName) == 0; }))
                {
                    deviceExtensions.push_back(exclusiveName);
                    m_noExclusive = true;
                }
#endif
            }
            {
                // L1: the knob; the flush-to-end measure reads the GPU clock at a submission (the knob or PS2X_WARP_STAMPS=1 only, else as before).
                const char *ck = std::getenv("PS2X_NATIVE_SUBMIT_CHUNK_MS");
                const char *ws = std::getenv("PS2X_WARP_STAMPS");
                const double ms = ck && *ck ? std::atof(ck) : 0.0;
                m_chunkMs = ms > 0.0 ? std::min(ms, 1000.0) : 0.0;
                const char *calibratedName = "VK_EXT_calibrated_timestamps";
                if ((m_chunkMs > 0.0 || (ws && *ws == '1')) && std::any_of(extensions.begin(), extensions.end(), [&](const VkExtensionProperties &e)
                                                                             { return std::strcmp(e.extensionName, calibratedName) == 0; }))
                {
                    deviceExtensions.push_back(calibratedName);
                    m_calibratedWanted = true;
                }
                if (m_chunkMs > 0.0)
                    std::fprintf(stderr, "[gs] native submit chunks: on, a submission every %.2f ms of recording (PS2X_NATIVE_SUBMIT_CHUNK_MS)\n", m_chunkMs);
            }
            dci.enabledExtensionCount = static_cast<uint32_t>(deviceExtensions.size());
            dci.ppEnabledExtensionNames = deviceExtensions.empty() ? nullptr : deviceExtensions.data();
#ifdef _WIN32
            { // nvcrash-1227: the texture network's device first (vk_queue_request.h); AI textures off at the start = none in this run
                bool known = false;
                EsrganNet::openDevice(parseTexUpscaleMode(std::getenv("PS2X_NATIVE_TEX_UPSCALE"), known) == TexUpscaleMode::Esrgan);
            }
#endif
            r = vk.vkCreateDevice(m_physical, &dci, nullptr, &m_device);
            if (r != VK_SUCCESS)
                return fail("vkCreateDevice", r);
#define TOA_VK_LOAD(name) vk.name = reinterpret_cast<PFN_##name>(vk.vkGetDeviceProcAddr(m_device, #name));
            TOA_VK_DEVICE(TOA_VK_LOAD)
            if (swapchain)
            {
                TOA_VK_SWAPCHAIN(TOA_VK_LOAD)
                m_presentEnabled = true;
#define TOA_VK_CHECK(name) m_presentEnabled = m_presentEnabled && vk.name != nullptr;
                TOA_VK_SWAPCHAIN(TOA_VK_CHECK)
#undef TOA_VK_CHECK
            }
#undef TOA_VK_LOAD
            vk.vkGetDeviceQueue(m_device, m_queueFamily, 0, &m_queue);
            m_presentQueue = m_queue;
            if (qci.queueCount >= 2)
            {
                vk.vkGetDeviceQueue(m_device, m_queueFamily, 1, &m_presentQueue);
                m_showSecondQueue = m_presentQueue != VK_NULL_HANDLE;
                if (!m_showSecondQueue)
                    m_presentQueue = m_queue;
            }

            VmaVulkanFunctions functions{};
            functions.vkGetInstanceProcAddr = vk.vkGetInstanceProcAddr;
            functions.vkGetDeviceProcAddr = vk.vkGetDeviceProcAddr;
            VmaAllocatorCreateInfo aci{};
            aci.vulkanApiVersion = VK_API_VERSION_1_3;
            aci.physicalDevice = m_physical;
            aci.device = m_device;
            aci.instance = m_instance;
            aci.pVulkanFunctions = &functions;
            r = vmaCreateAllocator(&aci, &m_allocator);
            if (r != VK_SUCCESS)
                return fail("vmaCreateAllocator", r);
            openPipelineCache();
            const bool made = createObjects();
            m_pipeInitMs = double(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - m_pipeEpoch).count()) / 1e3;
            return made;
        }

        // pipecache-1208: the build id = every SPIR-V module this exe can hand the driver (and the file format).
        static uint64_t pipelineCacheBuildId()
        {
#define TOA_PC_BLOB(a) {static_cast<const void *>(a), sizeof(a)}
            return vkpc::buildId({
                TOA_PC_BLOB(kGsDrawPsExactSpirv), TOA_PC_BLOB(kGsDrawPsSpirv), TOA_PC_BLOB(kGsDrawVsSpirv), TOA_PC_BLOB(kGsDrawVsVu1Spirv),
#ifndef TOA_RENDER_NO_GSROUND_SPIRV
                TOA_PC_BLOB(kGsDrawPsExactGsRoundSpirv), TOA_PC_BLOB(kGsDrawPsGsRoundSpirv),
#endif
#ifndef TOA_RENDER_NO_MERGE_DIRECT_SPIRV
                TOA_PC_BLOB(kGsPresentDirectCsSpirv),
#endif
#ifndef TOA_RENDER_NO_SHADOW_SPIRV
                TOA_PC_BLOB(kGsShadowVsMaskSpirv), TOA_PC_BLOB(kGsShadowVsMaskVu1Spirv), TOA_PC_BLOB(kGsShadowPsMaskSpirv), TOA_PC_BLOB(kGsShadowPsSpirv),
#endif
#ifndef TOA_RENDER_NO_OWN_SPIRV
                TOA_PC_BLOB(kGsDrawPsExactOwnSpirv), TOA_PC_BLOB(kGsDrawPsExactOwnGsRoundSpirv),
#endif
#ifndef TOA_RENDER_NO_ADD_SPIRV
                TOA_PC_BLOB(kGsDrawPsAddSpirv), TOA_PC_BLOB(kGsDrawPsAddGsRoundSpirv), TOA_PC_BLOB(kGsDrawPsAddAnisoSpirv), TOA_PC_BLOB(kGsDrawPsAddGsRoundAnisoSpirv),
#endif
#ifndef TOA_RENDER_NO_ADD_LEAN_SPIRV
                TOA_PC_BLOB(kGsDrawPsAddLeanSpirv),
#endif
#ifndef TOA_RENDER_NO_ANISO_SPIRV
                TOA_PC_BLOB(kGsDrawPsAnisoSpirv), TOA_PC_BLOB(kGsDrawPsExactAnisoSpirv), TOA_PC_BLOB(kGsDrawPsExactGsRoundAnisoSpirv),
                TOA_PC_BLOB(kGsDrawPsGsRoundAnisoSpirv),
#endif
#ifndef TOA_RENDER_NO_PLANTS_SPIRV
                TOA_PC_BLOB(kGsDrawPsPlantsSpirv), TOA_PC_BLOB(kGsDrawPsExactPlantsSpirv), TOA_PC_BLOB(kGsDrawPsGsRoundPlantsSpirv), TOA_PC_BLOB(kGsDrawPsExactGsRoundPlantsSpirv),
#endif
                TOA_PC_BLOB(kGsMemoryDecodeSpirv), TOA_PC_BLOB(kGsMemoryLoadSpirv), TOA_PC_BLOB(kGsMemoryMergeSpirv),
                TOA_PC_BLOB(kGsMemoryStoreSpirv), TOA_PC_BLOB(kGsOverlayPsSpirv), TOA_PC_BLOB(kGsOverlayVsSpirv), TOA_PC_BLOB(kGsPresentCsSpirv),
#ifndef TOA_RENDER_NO_WARP_SPIRV
                TOA_PC_BLOB(kGsWarpLumaSpirv), TOA_PC_BLOB(kGsWarpFadeSpirv), TOA_PC_BLOB(kGsWarpFlow1Spirv), TOA_PC_BLOB(kGsWarpFlow2Spirv), TOA_PC_BLOB(kGsWarpFlowfiltSpirv),
                TOA_PC_BLOB(kGsWarpWarpSpirv),
#ifndef TOA_RENDER_NO_WARP_NEAR_SPIRV
                TOA_PC_BLOB(kGsWarpNearSpirv),
#endif
#endif
                TOA_PC_BLOB(kGsTexelsCsSpirv),
#ifndef TOA_RENDER_NO_TEXELS_MEAN_SPIRV
                TOA_PC_BLOB(kGsTexelsMeanCsSpirv),
#endif
#ifndef TOA_RENDER_NO_FXAA_SPIRV
                TOA_PC_BLOB(kGsFxaaCsSpirv),
#endif
#ifndef TOA_RENDER_NO_SMOOTH_SPIRV
                TOA_PC_BLOB(kGsSmoothCsSpirv),
#endif
#ifndef TOA_RENDER_NO_SHARP_SPIRV
                TOA_PC_BLOB(kGsSharpCsSpirv),
#ifdef TOA_RENDER_SHARP_FAST
                TOA_PC_BLOB(kGsSharpF16CsSpirv),
#endif
#endif
            });
#undef TOA_PC_BLOB
        }

        // The player's data folder: PS2X_DATA_DIR, else the executable's folder (as the PCSX2 GS shader cache and texcache).
        static std::filesystem::path pipelineCacheDataDir()
        {
            if (const char *d = std::getenv("PS2X_DATA_DIR"); d && *d)
                return std::filesystem::path(d);
            std::error_code ec;
#if defined(_WIN32)
            std::wstring path(32768, L'\0');
            const DWORD n = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
            if (n && n < path.size())
                return std::filesystem::path(path.substr(0, n)).parent_path();
#elif defined(__APPLE__)
            uint32_t size = 0;
            _NSGetExecutablePath(nullptr, &size);
            std::string path(size, '\0');
            if (size && _NSGetExecutablePath(path.data(), &size) == 0)
                return std::filesystem::weakly_canonical(std::filesystem::path(path.c_str()), ec).parent_path();
#else
            const std::filesystem::path self = std::filesystem::read_symlink("/proc/self/exe", ec);
            if (!ec)
                return self.parent_path();
#endif
            return std::filesystem::current_path(ec);
        }

        void VulkanDevice::openPipelineCache()
        {
            // PS2X_NATIVE_PIPELINE_CACHE: on by default (unset or 1); =0 off (no cache handle: every pipeline is made as before
            // pipecache-1208). Set at all (0 or 1): the stats line at the end.
            const char *knob = std::getenv("PS2X_NATIVE_PIPELINE_CACHE");
            m_pipeStats = knob && *knob;
            m_pipeEpoch = std::chrono::steady_clock::now();
            if (const char *salt = std::getenv("PS2X_NATIVE_TEST_PIPE_SALT"); salt && *salt)
            {
                m_pipeSaltOn = true;
                m_pipeSalt = uint32_t(std::strtoul(salt, nullptr, 10));
                std::fprintf(stderr, "[gs] native pipeline cache: test salt %u on every draw pipeline\n", m_pipeSalt);
            }
            if (knob && knob[0] == '0' && knob[1] == '\0')
                return;
            VkPhysicalDeviceProperties props;
            vk.vkGetPhysicalDeviceProperties(m_physical, &props);
            vkpc::Identity id;
            id.vendorID = props.vendorID;
            id.deviceID = props.deviceID;
            std::memcpy(id.uuid.data(), props.pipelineCacheUUID, VK_UUID_SIZE);
            id.buildId = pipelineCacheBuildId();
            // PS2X_NATIVE_PIPELINE_CACHE_FILE (test only): another file, so a test keeps the player's data folder as it is
            const char *file = std::getenv("PS2X_NATIVE_PIPELINE_CACHE_FILE");
            m_pipeStore = std::make_unique<vkpc::Store>(
                file && *file ? std::filesystem::path(file) : pipelineCacheDataDir() / "shadercache" / "native-vk.bin", id);
            const std::vector<uint8_t> data = m_pipeStore->load();
            VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
            ci.initialDataSize = data.size();
            ci.pInitialData = data.empty() ? nullptr : data.data();
            VkResult r = vk.vkCreatePipelineCache(m_device, &ci, nullptr, &m_pipeCache);
            if (r != VK_SUCCESS && !data.empty())
            {
                std::fprintf(stderr, "[gs] native pipeline cache: the driver refused the file (%d): starting empty\n", int(r));
                ci.initialDataSize = 0;
                ci.pInitialData = nullptr;
                r = vk.vkCreatePipelineCache(m_device, &ci, nullptr, &m_pipeCache);
            }
            if (r != VK_SUCCESS)
            {
                std::fprintf(stderr, "[gs] native pipeline cache: vkCreatePipelineCache failed (%d): off\n", int(r));
                m_pipeCache = VK_NULL_HANDLE;
                m_pipeStore.reset();
                return;
            }
            std::fprintf(stderr, "[gs] native pipeline cache: on (build %016llx; PS2X_NATIVE_PIPELINE_CACHE=0 turns it off)\n",
                         static_cast<unsigned long long>(id.buildId));
        }

        bool VulkanDevice::pipelineCacheData(std::vector<uint8_t> &out)
        {
            for (int tries = 0; tries < 4; ++tries) // the cache grows between the two calls (another thread made a pipeline)
            {
                size_t size = 0;
                if (vk.vkGetPipelineCacheData(m_device, m_pipeCache, &size, nullptr) != VK_SUCCESS)
                    return false;
                out.resize(size + 65536u);
                size = out.size();
                const VkResult r = vk.vkGetPipelineCacheData(m_device, m_pipeCache, &size, out.data());
                if (r == VK_SUCCESS)
                {
                    out.resize(size);
                    return true;
                }
                if (r != VK_INCOMPLETE)
                    return false;
            }
            return false;
        }

        void VulkanDevice::closePipelineCache()
        {
            if (m_pipeStore && m_pipeCache)
                m_pipeStore->finish([this](std::vector<uint8_t> &out) { return pipelineCacheData(out); });
            if (m_pipeStats)
                std::fprintf(stderr,
                             "[gs] native pipeline cache stats: cache=%s load=%s loaded=%llu saved=%llu saves=%u draw_pipelines=%llu "
                             "make_ms=%.3f max_ms=%.3f first_at_ms=%llu late=%llu late_ms=%.3f init_ms=%.3f salt=%s\n",
                             m_pipeStore ? "on" : "off", m_pipeStore ? vkpc::loadText(m_pipeStore->loadResult()) : "-",
                             static_cast<unsigned long long>(m_pipeStore ? m_pipeStore->loadedBytes() : 0u),
                             static_cast<unsigned long long>(m_pipeStore ? m_pipeStore->savedBytes() : 0u),
                             m_pipeStore ? m_pipeStore->saves() : 0u, static_cast<unsigned long long>(m_pipeMade), double(m_pipeNs) / 1e6,
                             double(m_pipeMaxNs) / 1e6, static_cast<unsigned long long>(m_pipeFirstMs),
                             static_cast<unsigned long long>(m_pipeLateMade), double(m_pipeLateNs) / 1e6, m_pipeInitMs, m_pipeSaltOn ? "on" : "off");
            m_pipeStats = false;
            if (m_pipeCache)
                vk.vkDestroyPipelineCache(m_device, m_pipeCache, nullptr);
            m_pipeCache = VK_NULL_HANDLE;
            m_pipeStore.reset();
        }

        bool VulkanDevice::pickDevice(const DeviceOptions &options)
        {
            uint32_t count = 0;
            vk.vkEnumeratePhysicalDevices(m_instance, &count, nullptr);
            std::vector<VkPhysicalDevice> devices(count);
            vk.vkEnumeratePhysicalDevices(m_instance, &count, devices.data());
            int best = -1, bestRank = -1;
            std::string rejected;
            for (uint32_t i = 0; i < count; ++i)
            {
                VkPhysicalDeviceProperties p;
                vk.vkGetPhysicalDeviceProperties(devices[i], &p);
                VkPhysicalDeviceFeatures f;
                vk.vkGetPhysicalDeviceFeatures(devices[i], &f);
                VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
                VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
                f2.pNext = &f13;
                if (p.apiVersion >= VK_API_VERSION_1_3)
                    vk.vkGetPhysicalDeviceFeatures2(devices[i], &f2);
                uint32_t qcount = 0;
                vk.vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &qcount, nullptr);
                std::vector<VkQueueFamilyProperties> families(qcount);
                vk.vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &qcount, families.data());
                int family = -1;
                for (uint32_t q = 0; q < qcount && family < 0; ++q)
                    if (families[q].queueFlags & VK_QUEUE_GRAPHICS_BIT)
                        family = static_cast<int>(q);
                const bool usable = p.apiVersion >= VK_API_VERSION_1_3 && f.dualSrcBlend && f13.dynamicRendering &&
                                    f13.synchronization2 && family >= 0;
                if (!usable)
                {
                    rejected += std::string(rejected.empty() ? "" : ", ") + p.deviceName;
                    continue;
                }
                int rank;
                if (!options.adapter.empty())
                {
                    const bool byIndex = std::all_of(options.adapter.begin(), options.adapter.end(), [](char ch) { return ch >= '0' && ch <= '9'; });
                    rank = byIndex ? (std::stoul(options.adapter) == i ? 10 : -1)
                                   : (std::string(p.deviceName).find(options.adapter) != std::string::npos ? 10 : -1);
                }
                else
                    rank = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 4 : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 3
                         : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU ? 2 : 1;
                if (rank > bestRank)
                {
                    bestRank = rank;
                    best = static_cast<int>(i);
                    m_queueFamily = static_cast<uint32_t>(family);
                    m_description = "Vulkan " + std::to_string(VK_API_VERSION_MAJOR(p.apiVersion)) + "." +
                                    std::to_string(VK_API_VERSION_MINOR(p.apiVersion)) + ": " + p.deviceName;
                }
            }
            if (best < 0)
            {
                m_error = "Vulkan: no GPU with Vulkan 1.3, dynamic rendering and dual-source blending" +
                          (rejected.empty() ? std::string() : " (not usable: " + rejected + ")") +
                          (options.adapter.empty() ? std::string() : " matching \"" + options.adapter + "\"");
                return false;
            }
            m_physical = devices[static_cast<size_t>(best)];
            return true;
        }

        bool VulkanDevice::createObjects()
        {
            const auto blits = [&](VkFormat format)
            {
                VkFormatProperties fp{};
                vk.vkGetPhysicalDeviceFormatProperties(m_physical, format, &fp);
                const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT |
                                                  VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
                return (fp.optimalTilingFeatures & need) == need;
            };
            // PS2X_NATIVE_NO_BLIT=1 (debugging): writeTarget scales up on the CPU.
            const char *noBlit = std::getenv("PS2X_NATIVE_NO_BLIT");
            const bool blit = !noBlit || *noBlit == '0';
            m_blitR32 = blit && blits(VK_FORMAT_R32_UINT);
            m_blitRgba8 = blit && blits(VK_FORMAT_R8G8B8A8_UNORM);
            // texpack-native: with PS2X_NATIVE_TEXTURE_PACK set, the device's BC1 / BC3 / BC7 support (sampled + linear filter,
            // optimal tiling) and the textureCompressionBC feature, as a log line (the pack decodes BCn on the CPU either way).
            if (const char *pack = std::getenv("PS2X_NATIVE_TEXTURE_PACK"); pack && *pack && std::strcmp(pack, "0") != 0)
            {
                const auto bc = [&](VkFormat format)
                {
                    VkFormatProperties fp{};
                    vk.vkGetPhysicalDeviceFormatProperties(m_physical, format, &fp);
                    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
                    return (fp.optimalTilingFeatures & need) == need ? "yes" : "no";
                };
                VkPhysicalDeviceFeatures features{};
                vk.vkGetPhysicalDeviceFeatures(m_physical, &features);
                std::fprintf(stderr, "[gs] native texture pack: device BC formats (sampled, linear filter): BC1 %s, BC3 %s, BC7 %s; "
                                     "textureCompressionBC %s (the pack decodes BCn to RGBA8 on its worker either way)\n",
                             bc(VK_FORMAT_BC1_RGBA_UNORM_BLOCK), bc(VK_FORMAT_BC3_UNORM_BLOCK), bc(VK_FORMAT_BC7_UNORM_BLOCK),
                             features.textureCompressionBC ? "yes" : "no");
            }
            VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            pci.queueFamilyIndex = m_queueFamily;
            VkResult r = vk.vkCreateCommandPool(m_device, &pci, nullptr, &m_pool);
            if (r != VK_SUCCESS)
                return fail("vkCreateCommandPool", r);
            VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            cai.commandPool = m_pool;
            cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cai.commandBufferCount = 1;
            if ((r = vk.vkAllocateCommandBuffers(m_device, &cai, &m_cmd)) != VK_SUCCESS ||
                (r = vk.vkAllocateCommandBuffers(m_device, &cai, &m_uploadCmd)) != VK_SUCCESS)
                return fail("vkAllocateCommandBuffers", r);
            VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            if ((r = vk.vkCreateFence(m_device, &fci, nullptr, &m_fence)) != VK_SUCCESS)
                return fail("vkCreateFence", r);
            for (uint32_t i = 1; i < kFlights; ++i)
            {
                Flight &f = m_flights[i];
                if ((r = vk.vkAllocateCommandBuffers(m_device, &cai, &f.cmd)) != VK_SUCCESS ||
                    (r = vk.vkAllocateCommandBuffers(m_device, &cai, &f.uploadCmd)) != VK_SUCCESS)
                    return fail("vkAllocateCommandBuffers", r);
                if ((r = vk.vkCreateFence(m_device, &fci, nullptr, &f.fence)) != VK_SUCCESS)
                    return fail("vkCreateFence", r);
            }
            initTiming();
            m_cls = nativeClassClock();

            // afsamp-1222: the upscaled copies' samplers, one per wrap mode of S and T (bit 0: S clamps, bit 1: T clamps).
            {
                VkPhysicalDeviceProperties p{};
                vk.vkGetPhysicalDeviceProperties(m_physical, &p);
                const char *set = std::getenv("PS2X_NATIVE_ANISOTROPY");
                const long taps = std::clamp(set && *set ? std::strtol(set, nullptr, 10) : 16l, 1l, 16l);
                const float most = m_copyTaps ? std::min(p.limits.maxSamplerAnisotropy, static_cast<float>(taps)) : 1.0f;
                m_copyTaps = m_copyTaps ? static_cast<uint32_t>(most) : 0u;
                for (uint32_t i = 0; i < 5u; ++i) // 4: lavapipe answers a gather through an anisotropic sampler wrongly
                {
                    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
                    sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
                    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
                    sci.addressModeU = (i & 1u) || i == 4u ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT;
                    sci.addressModeV = (i & 2u) || i == 4u ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT;
                    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                    sci.anisotropyEnable = i < 4u && m_copyTaps > 1u ? VK_TRUE : VK_FALSE;
                    sci.maxAnisotropy = most;
                    sci.maxLod = VK_LOD_CLAMP_NONE;
                    if ((r = vk.vkCreateSampler(m_device, &sci, nullptr, &m_copySamplers[i])) != VK_SUCCESS)
                        return fail("vkCreateSampler (copies)", r);
                }
            }
            VkDescriptorSetLayoutBinding binding[2]{};
            binding[0].binding = 0;
            binding[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            binding[0].descriptorCount = 1;
            binding[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
            binding[1].binding = 1;
            binding[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
            binding[1].descriptorCount = 5;
            binding[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
            binding[1].pImmutableSamplers = m_copySamplers;
            VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            dli.bindingCount = 2;
            dli.pBindings = binding;
            if ((r = vk.vkCreateDescriptorSetLayout(m_device, &dli, nullptr, &m_setLayout)) != VK_SUCCESS)
                return fail("vkCreateDescriptorSetLayout", r);
            // Set 1: the exact frame's two targets as storage images.
            VkDescriptorSetLayoutBinding targets[2]{};
            for (uint32_t b = 0; b < 2; ++b)
            {
                targets[b].binding = b;
                targets[b].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                targets[b].descriptorCount = 1;
                targets[b].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
            }
            dli.bindingCount = 2;
            dli.pBindings = targets;
            if ((r = vk.vkCreateDescriptorSetLayout(m_device, &dli, nullptr, &m_frameSetLayout)) != VK_SUCCESS)
                return fail("vkCreateDescriptorSetLayout", r);
            // Set 2: level B's VU memory, read by the vertex shader.
            VkDescriptorSetLayoutBinding vuBinding{};
            vuBinding.binding = 0;
            vuBinding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            vuBinding.descriptorCount = 1;
            vuBinding.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
            dli.bindingCount = 1;
            dli.pBindings = &vuBinding;
            if ((r = vk.vkCreateDescriptorSetLayout(m_device, &dli, nullptr, &m_vuSetLayout)) != VK_SUCCESS)
                return fail("vkCreateDescriptorSetLayout", r);
            const VkDescriptorSetLayout setLayouts[3] = {m_setLayout, m_frameSetLayout, m_vuSetLayout};
            VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(DrawConstants)};
            VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
            pli.setLayoutCount = 3;
            pli.pSetLayouts = setLayouts;
            pli.pushConstantRangeCount = 1;
            pli.pPushConstantRanges = &range;
            if ((r = vk.vkCreatePipelineLayout(m_device, &pli, nullptr, &m_pipelineLayout)) != VK_SUCCESS)
                return fail("vkCreatePipelineLayout", r);

            const auto module = [&](const unsigned char *code, size_t size, VkShaderModule &out)
            {
                std::vector<uint32_t> words((size + 3) / 4);
                std::memcpy(words.data(), code, size);
                VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
                smi.codeSize = size;
                smi.pCode = words.data();
                return vk.vkCreateShaderModule(m_device, &smi, nullptr, &out);
            };
            const unsigned char *ps = kGsDrawPsSpirv, *psExact = kGsDrawPsExactSpirv;
            size_t psSize = sizeof(kGsDrawPsSpirv), psExactSize = sizeof(kGsDrawPsExactSpirv);
            const unsigned char *plants = nullptr, *plantsExact = nullptr; // PS2X_NATIVE_SOFT_PLANTS: only with the GS_ANISO shaders
            size_t plantsSize = 0, plantsExactSize = 0;
            if (m_gsRounding) // PS2X_NATIVE_GS_ROUNDING=1
            {
#ifdef TOA_RENDER_NO_GSROUND_SPIRV
                std::fprintf(stderr, "[gs] native: PS2X_NATIVE_GS_ROUNDING: not built in, ignored\n");
#else
                ps = kGsDrawPsGsRoundSpirv;
                psSize = sizeof(kGsDrawPsGsRoundSpirv);
                psExact = kGsDrawPsExactGsRoundSpirv;
                psExactSize = sizeof(kGsDrawPsExactGsRoundSpirv);
                std::fprintf(stderr, "[gs] native: PS2X_NATIVE_GS_ROUNDING=1: the GS's own rounding (4 bit filter fraction, 1/128 MODULATE, one fog floor)\n");
#endif
            }
#ifndef TOA_RENDER_NO_ANISO_SPIRV // the backend turns the knob off otherwise
            if (m_anisotropy) // PS2X_NATIVE_ANISOTROPY: the variant of the shaders chosen above
            {
                if (ps == kGsDrawPsSpirv)
                {
                    ps = kGsDrawPsAnisoSpirv;
                    psSize = sizeof(kGsDrawPsAnisoSpirv);
                    psExact = kGsDrawPsExactAnisoSpirv;
                    psExactSize = sizeof(kGsDrawPsExactAnisoSpirv);
#ifndef TOA_RENDER_NO_PLANTS_SPIRV
                    plants = kGsDrawPsPlantsSpirv;
                    plantsSize = sizeof(kGsDrawPsPlantsSpirv);
                    plantsExact = kGsDrawPsExactPlantsSpirv;
                    plantsExactSize = sizeof(kGsDrawPsExactPlantsSpirv);
#endif
                }
                else
                {
                    ps = kGsDrawPsGsRoundAnisoSpirv;
                    psSize = sizeof(kGsDrawPsGsRoundAnisoSpirv);
                    psExact = kGsDrawPsExactGsRoundAnisoSpirv;
                    psExactSize = sizeof(kGsDrawPsExactGsRoundAnisoSpirv);
#ifndef TOA_RENDER_NO_PLANTS_SPIRV
                    plants = kGsDrawPsGsRoundPlantsSpirv;
                    plantsSize = sizeof(kGsDrawPsGsRoundPlantsSpirv);
                    plantsExact = kGsDrawPsExactGsRoundPlantsSpirv;
                    plantsExactSize = sizeof(kGsDrawPsExactGsRoundPlantsSpirv);
#endif
                }
            }
#endif
            if ((r = module(kGsDrawVsSpirv, sizeof(kGsDrawVsSpirv), m_vs)) != VK_SUCCESS || (r = module(ps, psSize, m_ps)) != VK_SUCCESS ||
                (r = module(kGsDrawVsVu1Spirv, sizeof(kGsDrawVsVu1Spirv), m_vsVu1)) != VK_SUCCESS)
                return fail("vkCreateShaderModule", r);
            toa_lbgpu::g_cutReady.store(toa_lbgpu::nearCut() && module(kGsDrawVsVu1CutSpirv, sizeof(kGsDrawVsVu1CutSpirv), m_vsVu1Cut) == VK_SUCCESS,
                                        std::memory_order_relaxed); // false: those runs stay on the CPU
            if (m_exactSupported && (r = module(psExact, psExactSize, m_psExact)) != VK_SUCCESS)
                return fail("vkCreateShaderModule (exact)", r);
            if (plants && ((r = module(plants, plantsSize, m_psPlants)) != VK_SUCCESS || (m_exactSupported && (r = module(plantsExact, plantsExactSize, m_psExactPlants)) != VK_SUCCESS)))
                return fail("vkCreateShaderModule (plants)", r);
#ifndef TOA_RENDER_NO_OWN_SPIRV
            if (m_exactSupported && (r = m_gsRounding ? module(kGsDrawPsExactOwnGsRoundSpirv, sizeof(kGsDrawPsExactOwnGsRoundSpirv), m_psExactOwn)
                                                      : module(kGsDrawPsExactOwnSpirv, sizeof(kGsDrawPsExactOwnSpirv), m_psExactOwn)) != VK_SUCCESS)
                return fail("vkCreateShaderModule (own pixel)", r);
#endif
#ifndef TOA_RENDER_NO_ADD_SPIRV
            const VkDescriptorSetLayout addSets[4] = {m_setLayout, m_frameSetLayout, m_vuSetLayout, m_setLayout};
            pli.setLayoutCount = 4;
            pli.pSetLayouts = addSets;
            if (m_exactSupported && m_addBlend && vk.vkCreatePipelineLayout(m_device, &pli, nullptr, &m_addLayout) == VK_SUCCESS)
            {
                const bool aniso = m_anisotropy; // the backend asks for it only where the variants are built in
                r = m_gsRounding ? (aniso ? module(kGsDrawPsAddGsRoundAnisoSpirv, sizeof(kGsDrawPsAddGsRoundAnisoSpirv), m_psAdd)
                                          : module(kGsDrawPsAddGsRoundSpirv, sizeof(kGsDrawPsAddGsRoundSpirv), m_psAdd))
                                 : (aniso ? module(kGsDrawPsAddAnisoSpirv, sizeof(kGsDrawPsAddAnisoSpirv), m_psAdd)
                                          : module(kGsDrawPsAddSpirv, sizeof(kGsDrawPsAddSpirv), m_psAdd));
                if (r != VK_SUCCESS)
                    m_psAdd = VK_NULL_HANDLE; // the exact shader draws everything, as before
            }
#endif
            std::fprintf(stderr, "[gs] native add blend: %s\n", m_psAdd ? ("on, draws of " + std::to_string(m_addBlend) + " vertices and more").c_str() : "off");
#ifndef TOA_RENDER_NO_ADD_LEAN_SPIRV
            if (const char *v = std::getenv("PS2X_NATIVE_ADD_LEAN"); m_psAdd && m_gsRounding && m_anisotropy && (!v || *v != '0')) // addlean-1225; 0 = as before
                if (module(kGsDrawPsAddLeanSpirv, sizeof(kGsDrawPsAddLeanSpirv), m_psAddLean) != VK_SUCCESS)
                    m_psAddLean = VK_NULL_HANDLE; // ps_add draws them all
#endif
            std::fprintf(stderr, "[gs] native add lean: %s (PS2X_NATIVE_ADD_LEAN)\n", m_psAddLean ? "on" : "off");
            if (m_exactSupported)
            {
                // copyTargetToTexture: the target (R32U) and the texture (RGBA8) as storage images, the area in push constants.
                VkDescriptorSetLayoutBinding images[2]{};
                for (uint32_t b = 0; b < 2; ++b)
                {
                    images[b].binding = b;
                    images[b].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                    images[b].descriptorCount = 1;
                    images[b].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
                }
                VkDescriptorSetLayoutCreateInfo tli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
                tli.bindingCount = 2;
                tli.pBindings = images;
                if ((r = vk.vkCreateDescriptorSetLayout(m_device, &tli, nullptr, &m_texelsSetLayout)) != VK_SUCCESS)
                    return fail("vkCreateDescriptorSetLayout (texels)", r);
                VkPushConstantRange texelsRange{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(TexelsConstants)};
                VkPipelineLayoutCreateInfo tpi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
                tpi.setLayoutCount = 1;
                tpi.pSetLayouts = &m_texelsSetLayout;
                tpi.pushConstantRangeCount = 1;
                tpi.pPushConstantRanges = &texelsRange;
                if ((r = vk.vkCreatePipelineLayout(m_device, &tpi, nullptr, &m_texelsLayout)) != VK_SUCCESS)
                    return fail("vkCreatePipelineLayout (texels)", r);
                if ((r = module(kGsTexelsCsSpirv, sizeof(kGsTexelsCsSpirv), m_texelsModule)) != VK_SUCCESS)
                    return fail("vkCreateShaderModule (texels)", r);
                VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
                cpi.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
                cpi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
                cpi.stage.module = m_texelsModule;
                cpi.stage.pName = "cs_texels";
                cpi.layout = m_texelsLayout;
                if ((r = vk.vkCreateComputePipelines(m_device, m_pipeCache, 1, &cpi, nullptr, &m_texelsPipeline)) != VK_SUCCESS)
                    return fail("vkCreateComputePipelines (texels)", r);
#ifndef TOA_RENDER_NO_TEXELS_MEAN_SPIRV
                // TargetTexels::mean: one that cannot be made leaves it unsupported (PS2X_NATIVE_BLOOM_1X stays off at even scales).
                if ((r = module(kGsTexelsMeanCsSpirv, sizeof(kGsTexelsMeanCsSpirv), m_texelsMeanModule)) == VK_SUCCESS)
                {
                    cpi.stage.module = m_texelsMeanModule;
                    if ((r = vk.vkCreateComputePipelines(m_device, m_pipeCache, 1, &cpi, nullptr, &m_texelsMeanPipeline)) != VK_SUCCESS)
                        m_texelsMeanPipeline = VK_NULL_HANDLE;
                }
                else
                    m_texelsMeanModule = VK_NULL_HANDLE;
                if (r != VK_SUCCESS)
                    std::fprintf(stderr, "[gs] native: the 2x2 mean texel copy: %s failed, PS2X_NATIVE_BLOOM_1X stays off at even scales\n",
                                 resultName(r));
#endif
                if (!makeTexelsPool(m_texelsPool))
                    return false;
                for (uint32_t i = 1; i < kFlights; ++i)
                    if (!makeTexelsPool(m_flights[i].texelsPool))
                        return false;

                // presentMerged: the two circuits' targets (R32U) and the slot's image (RGBA8) as storage images.
                VkDescriptorSetLayoutBinding merge[3]{};
                for (uint32_t b = 0; b < 3; ++b)
                {
                    merge[b].binding = b;
                    merge[b].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                    merge[b].descriptorCount = 1;
                    merge[b].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
                }
                VkDescriptorSetLayoutCreateInfo mli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
                mli.bindingCount = 3;
                mli.pBindings = merge;
                if ((r = vk.vkCreateDescriptorSetLayout(m_device, &mli, nullptr, &m_mergeSetLayout)) != VK_SUCCESS)
                    return fail("vkCreateDescriptorSetLayout (merge)", r);
                VkPushConstantRange mergeRange{VK_SHADER_STAGE_COMPUTE_BIT, 0, std::max<uint32_t>(sizeof(MergeConstants), 128u)}; // 128: fxaaPass (every device has it)
                VkPipelineLayoutCreateInfo mpi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
                mpi.setLayoutCount = 1;
                mpi.pSetLayouts = &m_mergeSetLayout;
                mpi.pushConstantRangeCount = 1;
                mpi.pPushConstantRanges = &mergeRange;
                if ((r = vk.vkCreatePipelineLayout(m_device, &mpi, nullptr, &m_mergeLayout)) != VK_SUCCESS)
                    return fail("vkCreatePipelineLayout (merge)", r);
                if ((r = module(kGsPresentCsSpirv, sizeof(kGsPresentCsSpirv), m_mergeModule)) != VK_SUCCESS)
                    return fail("vkCreateShaderModule (merge)", r);
                VkComputePipelineCreateInfo mci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
                mci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
                mci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
                mci.stage.module = m_mergeModule;
                mci.stage.pName = "cs_merge";
                mci.layout = m_mergeLayout;
                if ((r = vk.vkCreateComputePipelines(m_device, m_pipeCache, 1, &mci, nullptr, &m_mergePipeline)) != VK_SUCCESS)
                    return fail("vkCreateComputePipelines (merge)", r);
#ifndef TOA_RENDER_NO_MERGE_DIRECT_SPIRV
                if (const char *direct = std::getenv("PS2X_NATIVE_MERGE_DIRECT"); !direct || *direct != '0') // 0 = the general merge always, as before
                {
                    if ((r = module(kGsPresentDirectCsSpirv, sizeof(kGsPresentDirectCsSpirv), m_mergeDirectModule)) != VK_SUCCESS)
                        return fail("vkCreateShaderModule (direct merge)", r);
                    mci.stage.module = m_mergeDirectModule;
                    if ((r = vk.vkCreateComputePipelines(m_device, m_pipeCache, 1, &mci, nullptr, &m_mergeDirectPipeline)) != VK_SUCCESS)
                        return fail("vkCreateComputePipelines (direct merge)", r);
                }
#endif

                // gsMemoryOp: GS memory (storage buffer, binding 0) and the image (storage image, binding 1). Without
                // them GSRenderer keeps GS memory on the CPU: not an error.
                VkDescriptorSetLayoutBinding gm[2]{};
                gm[0] = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
                gm[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
                VkDescriptorSetLayoutCreateInfo gli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
                gli.bindingCount = 2;
                gli.pBindings = gm;
                if ((r = vk.vkCreateDescriptorSetLayout(m_device, &gli, nullptr, &m_gsMemorySetLayout)) != VK_SUCCESS)
                    return fail("vkCreateDescriptorSetLayout (GS memory)", r);
                VkPushConstantRange gmRange{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(GsMemoryConstants)};
                VkPipelineLayoutCreateInfo gpi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
                gpi.setLayoutCount = 1;
                gpi.pSetLayouts = &m_gsMemorySetLayout;
                gpi.pushConstantRangeCount = 1;
                gpi.pPushConstantRanges = &gmRange;
                if ((r = vk.vkCreatePipelineLayout(m_device, &gpi, nullptr, &m_gsMemoryLayout)) != VK_SUCCESS)
                    return fail("vkCreatePipelineLayout (GS memory)", r);
                const struct
                {
                    const unsigned char *code;
                    size_t bytes;
                    const char *entry;
                } passes[4] = {{kGsMemoryDecodeSpirv, sizeof(kGsMemoryDecodeSpirv), "cs_decode"},
                               {kGsMemoryStoreSpirv, sizeof(kGsMemoryStoreSpirv), "cs_store"},
                               {kGsMemoryLoadSpirv, sizeof(kGsMemoryLoadSpirv), "cs_load"},
                               {kGsMemoryMergeSpirv, sizeof(kGsMemoryMergeSpirv), "cs_merge"}};
                for (uint32_t i = 0; i < 4; ++i)
                {
                    if ((r = module(passes[i].code, passes[i].bytes, m_gsMemoryModules[i])) != VK_SUCCESS)
                        return fail("vkCreateShaderModule (GS memory)", r);
                    VkComputePipelineCreateInfo gci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
                    gci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
                    gci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
                    gci.stage.module = m_gsMemoryModules[i];
                    gci.stage.pName = passes[i].entry;
                    gci.layout = m_gsMemoryLayout;
                    if ((r = vk.vkCreateComputePipelines(m_device, m_pipeCache, 1, &gci, nullptr, &m_gsMemoryPipelines[i])) != VK_SUCCESS)
                        return fail("vkCreateComputePipelines (GS memory)", r);
                }
#ifndef TOA_RENDER_NO_DEPTH_MASK_SPIRV
                if (const char *mask = std::getenv("PS2X_NATIVE_DEPTH_MASK"); !mask || *mask != '0')
                {
                    if ((r = module(kGsMemoryMaskSpirv, sizeof(kGsMemoryMaskSpirv), m_gsMaskModule)) != VK_SUCCESS)
                        return fail("vkCreateShaderModule (depth mask)", r);
                    VkComputePipelineCreateInfo gci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
                    gci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
                    gci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
                    gci.stage.module = m_gsMaskModule;
                    gci.stage.pName = "cs_decode";
                    gci.layout = m_gsMemoryLayout;
                    if ((r = vk.vkCreateComputePipelines(m_device, m_pipeCache, 1, &gci, nullptr, &m_gsMaskPipeline)) != VK_SUCCESS)
                        return fail("vkCreateComputePipelines (depth mask)", r);
                }
#endif
                if (!makeGsMemoryPool(m_gsMemoryPool))
                    return false;
                for (uint32_t i = 1; i < kFlights; ++i)
                    if (!makeGsMemoryPool(m_flights[i].gsMemoryPool))
                        return false;
            }

            if (!allocBuffer(kRingSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, false, m_ring))
                return false;
            const uint32_t white = 0xFFFFFFFFu;
            auto dummy = createTexture(1, 1, &white, false);
            if (!dummy)
                return false;
            m_dummy.reset(static_cast<VkTexture *>(dummy.release()));
            return true;
        }

        bool VulkanDevice::allocBuffer(VkDeviceSize size, VkBufferUsageFlags usage, bool readback, GpuBuffer &out, bool inRam)
        {
            VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bci.size = size;
            bci.usage = usage;
            VmaAllocationCreateInfo aci{};
            aci.usage = inRam ? VMA_MEMORY_USAGE_AUTO_PREFER_HOST : VMA_MEMORY_USAGE_AUTO;
            aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | (readback ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT
                                                                     : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT);
            if (inRam)
                aci.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT; // 4 MB each: the allocator's blocks grow to 128 MB, and one field would pay for one
            VmaAllocationInfo info{};
            const VkResult r = vmaCreateBuffer(m_allocator, &bci, &aci, &out.buffer, &out.allocation, &info);
            if (r != VK_SUCCESS)
                return fail("vmaCreateBuffer", r);
            out.mapped = info.pMappedData;
            out.size = size;
            return true;
        }

        void VulkanDevice::freeBuffer(GpuBuffer &b)
        {
            if (b.buffer)
                vmaDestroyBuffer(m_allocator, b.buffer, b.allocation);
            b = GpuBuffer{};
        }

        std::unique_ptr<VkTexture> VulkanDevice::createImage(uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage,
                                                             VkImageAspectFlags aspect, uint32_t levels, VkImageCreateFlags flags)
        {
            auto t = std::make_unique<VkTexture>();
            t->width = width;
            t->height = height;
            t->levels = std::max(levels, 1u);
            VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            ici.flags = flags;
            ici.imageType = VK_IMAGE_TYPE_2D;
            ici.format = format;
            ici.extent = {width, height, 1};
            ici.mipLevels = t->levels;
            ici.arrayLayers = 1;
            ici.samples = VK_SAMPLE_COUNT_1_BIT;
            ici.tiling = VK_IMAGE_TILING_OPTIMAL;
            ici.usage = usage;
            ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            const VkFormat views[2] = {format, VK_FORMAT_R8G8B8A8_UNORM}; // a target's own and blendView's, no others: the driver may keep its compression
            VkImageFormatListCreateInfo list{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
            list.viewFormatCount = 2;
            list.pViewFormats = views;
            if (flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT)
                ici.pNext = &list;
            VmaAllocationCreateInfo aci{};
            aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
            VkResult r = vmaCreateImage(m_allocator, &ici, &aci, &t->image, &t->allocation, nullptr);
            if (r != VK_SUCCESS)
            {
                fail("vmaCreateImage", r);
                return nullptr;
            }
            t->release = [this](VkTexture &self)
            {
                for (const PendingDecode &d : m_pendingDecodes)
                    if (d.image == &self)
                    {
                        flushPending(); // b3b: its decode recorded before it goes (an error stays in m_error)
                        break;
                    }
                if (self.gsMemorySet) // n6-4: used again once what is recorded so far is done
                    defer([this, set = self.gsMemorySet]
                          { m_freeKeptGsSets.push_back(set); });
                if (&self == m_frameColor || &self == m_frameDepth)
                {
                    m_error = "Vulkan: a frame's target went inside the frame";
                    m_site = WaitSite::TargetInFrame;
                    drain(); // ends the frame's rendering scope on it
                }
                // Recorded or in-flight commands may still use it: it ends when the submission being recorded is done.
                defer([this, view = self.view, image = self.image, allocation = self.allocation]
                      {
                          if (view)
                              vk.vkDestroyImageView(m_device, view, nullptr);
                          vmaDestroyImage(m_allocator, image, allocation);
                      });
            };
            const VkImageUsageFlags viewed = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                             VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
            if ((usage & viewed) == 0)
                return t; // copies only (writeTarget's scratch image): no view
            VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vci.image = t->image;
            vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vci.format = format;
            vci.subresourceRange = {aspect, 0, t->levels, 0, 1};
            if ((r = vk.vkCreateImageView(m_device, &vci, nullptr, &t->view)) != VK_SUCCESS)
            {
                fail("vkCreateImageView", r);
                return nullptr;
            }
            return t;
        }

        bool VulkanDevice::makeTexelsPool(VkDescriptorPool &pool)
        {
            VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2u * kTexelsSets};
            VkDescriptorPoolCreateInfo ppi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            ppi.maxSets = kTexelsSets;
            ppi.poolSizeCount = 1;
            ppi.pPoolSizes = &size;
            const VkResult r = vk.vkCreateDescriptorPool(m_device, &ppi, nullptr, &pool);
            return r == VK_SUCCESS || fail("vkCreateDescriptorPool (texels)", r);
        }

        bool VulkanDevice::makeGsMemoryPool(VkDescriptorPool &pool)
        {
            const VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kGsMemorySets},
                                                   {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kGsMemorySets}};
            VkDescriptorPoolCreateInfo ppi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            ppi.maxSets = kGsMemorySets;
            ppi.poolSizeCount = 2;
            ppi.pPoolSizes = sizes;
            const VkResult r = vk.vkCreateDescriptorPool(m_device, &ppi, nullptr, &pool);
            return r == VK_SUCCESS || fail("vkCreateDescriptorPool (GS memory)", r);
        }

        VkDescriptorSet VulkanDevice::keptGsMemorySet(VkTexture *image)
        {
            VkDescriptorSet &kept = image ? image->gsMemorySet : m_keptMergeSet;
            ++m_keptGsBinds;
            // The game is stopped without the device's destructor: the counts also go to the log on the first op and
            // at every power of two from 4096 ops on.
            const bool report = m_keptGsBinds == 1 || (m_keptGsBinds >= 4096 && !(m_keptGsBinds & (m_keptGsBinds - 1)));
            const auto counts = [this]
            {
                std::fprintf(stderr, "[gs] native: PS2X_NATIVE_KEEP_SETS: %llu GS memory ops on kept sets, %llu sets made, %llu used again\n",
                             static_cast<unsigned long long>(m_keptGsBinds), static_cast<unsigned long long>(m_keptGsMade),
                             static_cast<unsigned long long>(m_keptGsReused));
            };
            if (kept)
            {
                if (report)
                    counts();
                return kept;
            }
            VkDescriptorSet set = VK_NULL_HANDLE;
            if (image && !m_freeKeptGsSets.empty()) // Merge's is always a new one: its binding 1 stays unwritten
            {
                set = m_freeKeptGsSets.back();
                m_freeKeptGsSets.pop_back();
                ++m_keptGsReused;
            }
            else
            {
                VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                ai.descriptorSetCount = 1;
                ai.pSetLayouts = &m_gsMemorySetLayout;
                VkResult r = VK_ERROR_OUT_OF_POOL_MEMORY;
                if (!m_keptGsPools.empty())
                {
                    ai.descriptorPool = m_keptGsPools.back();
                    r = vk.vkAllocateDescriptorSets(m_device, &ai, &set);
                }
                if (r != VK_SUCCESS) // full (or none yet): another pool
                {
                    set = VK_NULL_HANDLE;
                    VkDescriptorPool pool = VK_NULL_HANDLE;
                    if (!makeGsMemoryPool(pool))
                        return VK_NULL_HANDLE;
                    m_keptGsPools.push_back(pool);
                    ai.descriptorPool = pool;
                    if ((r = vk.vkAllocateDescriptorSets(m_device, &ai, &set)) != VK_SUCCESS)
                    {
                        fail("vkAllocateDescriptorSets (kept GS memory)", r);
                        return VK_NULL_HANDLE;
                    }
                }
                ++m_keptGsMade;
            }
            // Written once (no submission uses it yet): the buffer and, for Store / Load / Decode, the image's view.
            const VkDescriptorBufferInfo bi{m_gsMemory.buffer, 0, VK_WHOLE_SIZE};
            const VkDescriptorImageInfo ii{VK_NULL_HANDLE, image ? image->view : VK_NULL_HANDLE, VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet wr[2]{{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
            wr[0].dstSet = set;
            wr[0].dstBinding = 0;
            wr[0].descriptorCount = 1;
            wr[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            wr[0].pBufferInfo = &bi;
            wr[1].dstSet = set;
            wr[1].dstBinding = 1;
            wr[1].descriptorCount = 1;
            wr[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            wr[1].pImageInfo = &ii;
            vk.vkUpdateDescriptorSets(m_device, image ? 2u : 1u, wr, 0, nullptr);
            kept = set;
            if (report)
                counts();
            return set;
        }

        void VulkanDevice::defer(std::function<void()> fn)
        {
            if (m_immediate)
                fn();
            else
                m_garbage.push_back(std::move(fn));
        }

        bool VulkanDevice::retire(Flight &f)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::Retire); // R0c
            VkResult r = VK_SUCCESS;
            if (f.pending)
            {
                ClassScope waitScope_(m_cls, NativeDeviceClasses::FenceWait); // R0c
                if (vk.vkGetFenceStatus(m_device, f.fence) != VK_SUCCESS)
                {
                    const auto started = std::chrono::steady_clock::now();
                    r = waitFence(f.fence);
                    m_counters.waitMicros += static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count());
                    ++m_counters.waits;
                }
                f.pending = false;
            }
            if (m_timingPool)
            {
                ClassScope timestampScope_(m_cls, NativeDeviceClasses::Timestamps); // R0c
                readTiming(static_cast<uint32_t>(&f - m_flights));
            }
            ClassScope recycleScope_(m_cls, NativeDeviceClasses::Recycle); // R0c
            for (GpuBuffer &b : f.staging)
                freeBuffer(b);
            f.staging.clear();
            resetArena(f.arena);
            if (f.texelsUsed)
                vk.vkResetDescriptorPool(m_device, f.texelsPool, 0);
            if (f.gsMemoryUsed)
                vk.vkResetDescriptorPool(m_device, f.gsMemoryPool, 0);
            f.texelsUsed = f.gsMemoryUsed = false;
            std::vector<std::function<void()>> garbage = std::move(f.garbage);
            f.garbage.clear();
            ClassScope garbageScope_(m_cls, NativeDeviceClasses::Garbage); // R0c
            for (auto &fn : garbage)
                fn();
            return r == VK_SUCCESS || fail("vkWaitForFences", r);
        }

        bool VulkanDevice::submit(bool wait)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::Submit); // R0c
            if (!m_timingPool)
                return submitFrame(wait);
            const int64_t from = threadCpuNow();
            const bool ok = submitFrame(wait);
            const double ms = threadCpuMs(from, threadCpuNow());
            if (ms >= 0.0)
                nativeGpuTiming().submitCpuNs += static_cast<uint64_t>(ms * 1e6);
            return ok;
        }

        bool VulkanDevice::submitFrame(bool wait)
        {
            // PS2X_NATIVE_SYNC_SUBMITS=1: every submission waits for the GPU, as before the flights (A/B, diagnosis).
            static const bool syncSubmits = [] {
                const char *v = std::getenv("PS2X_NATIVE_SYNC_SUBMITS");
                return v && *v == '1';
            }();
            wait = wait || syncSubmits;
            const bool chunk = m_chunkNow, flush = m_flushNow; // L1: this submission's tags (taken first: a submission inside is not it)
            m_chunkNow = m_flushNow = false;
            m_chunkDrawn = false;
            if (!flushPending())
                return false;
            const WaitSite site = m_site;
            m_site = WaitSite::Other;
            bool ok = true;
            if (m_cmdOpen || m_uploadOpen)
            {
                VkCommandBuffer buffers[4];
                uint32_t count = 0;
                const uint32_t pair = m_flight; // the flight this submission goes to (retired before it was recorded on)
                const bool timing = timingNow();
                if (timing)
                    buffers[count++] = m_timingBegin[pair];
                if (m_uploadOpen)
                {
                    vk.vkEndCommandBuffer(m_uploadCmd);
                    buffers[count++] = m_uploadCmd;
                }
                if (m_cmdOpen)
                {
                    vk.vkEndCommandBuffer(m_cmd);
                    buffers[count++] = m_cmd;
                }
                if (timing)
                    buffers[count++] = m_timingEnd[pair];
                m_cmdOpen = m_uploadOpen = false;
                if (m_ringUsed)
                    vmaFlushAllocation(m_allocator, m_ring.allocation, 0, VK_WHOLE_SIZE);
                if (m_spanWritten && m_span.buffer)
                {
                    vmaFlushAllocation(m_allocator, m_span.allocation, 0, VK_WHOLE_SIZE);
                    m_spanWritten = m_spanOpen; // an open span is written on after this submission
                }
                VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
                si.commandBufferCount = count;
                si.pCommandBuffers = buffers;
                // L1: what this submission is to the measure; a flush reads the GPU clock now (its queue wait and the chunks' queued work count).
                if (timing)
                {
                    m_pairKind[pair] = chunk ? 1 : 0;
                    if (flush && m_calibrated)
                    {
                        VkCalibratedTimestampInfoEXT ci{VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT};
                        ci.timeDomain = VK_TIME_DOMAIN_DEVICE_EXT;
                        uint64_t deviation = 0;
                        if (m_calibrated(m_device, 1, &ci, &m_gpuAtSubmit[pair], &deviation) == VK_SUCCESS)
                            m_pairKind[pair] = 2;
                    }
                }
                VkResult r = vk.vkResetFences(m_device, 1, &m_fence);
                if (r == VK_SUCCESS)
                {
                    const auto submitFrom = m_showWanted ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                    {
                        std::unique_lock<std::mutex> qlk = lockQueue();
                        r = vk.vkQueueSubmit(m_queue, 1, &si, m_fence);
                    }
                    if (m_showWanted)
                        noteSubmit(submitFrom);
                }
                if (r == VK_SUCCESS)
                {
                    ++m_counters.submits;
                    ++m_sites.sites[static_cast<size_t>(site)].submits;
                    if (chunk)
                        ++nativeGpuTiming().chunkSubmits; // L1
                    if (timing && (chunk || flush))
                    {
                        // L1, the tail: where the field's last chunk went to the GPU, before its flush (the measure on only).
                        const auto at = std::chrono::steady_clock::now();
                        NativeGpuTiming &tg = nativeGpuTiming();
                        if (chunk)
                            m_lastChunkAt = at;
                        else if (m_lastChunkAt != std::chrono::steady_clock::time_point{})
                        {
                            tg.leadNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(at - m_lastChunkAt).count());
                            ++tg.leadCount;
                            m_lastChunkAt = {};
                        }
                        else
                            ++tg.flushNoChunk;
                    }
                    if (m_chunkMs > 0.0)
                    {
                        m_chunkStart = m_chunkProbe = {};
                        m_chunkBusyNoted = false;
                    }
                    if (timing)
                    {
                        m_timingPending[pair] = true;
                        ++nativeGpuTiming().submits;
                    }
                }
                else
                    ok = fail("submit", r), ++m_a4kSubmitFails; // PS2X_MOVIE_UPSCALE: its timing reads are not trusted
                m_stampLast = -1;
                // This flight goes to its seat; recording goes on in the oldest one, once its submission is done.
                Flight &done = m_flights[m_flight];
                done.cmd = m_cmd;
                done.uploadCmd = m_uploadCmd;
                done.fence = m_fence;
                done.pending = r == VK_SUCCESS;
                done.ring = m_ring;
                m_spanPeak = std::max(m_spanPeak, m_spanUsed);
                done.span = m_spanOpen ? GpuBuffer{} : m_span; // an open span's buffer stays with the recording
                if (!m_spanOpen)
                    m_span = {};
                done.staging = std::move(m_staging);
                done.arena = std::move(m_arena);
                done.texelsPool = m_texelsPool;
                done.gsMemoryPool = m_gsMemoryPool;
                done.texelsUsed = m_texelsSets != 0;
                done.gsMemoryUsed = m_gsMemorySets != 0;
                done.garbage = std::move(m_garbage);
                m_flight = (m_flight + 1u) % kFlights;
                Flight &next = m_flights[m_flight];
                const auto retireFrom = std::chrono::steady_clock::now();
                const uint64_t waits = m_counters.waits, micros = m_counters.waitMicros;
                ok = retire(next) && ok;
                m_sites.sites[static_cast<size_t>(site)].wrapWaits += m_counters.waits - waits;
                m_sites.sites[static_cast<size_t>(site)].wrapMicros += m_counters.waitMicros - micros;
                m_retireMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - retireFrom).count();
                m_cmd = next.cmd;
                m_uploadCmd = next.uploadCmd;
                m_fence = next.fence;
                m_ring = next.ring;
                next.ring = {};
                if (m_spanOpen)
                {
                    // n5-4 part 2: the open span's vertices are drawn after this submission, so its buffer stays; the
                    // next flight's (done now) is kept spare.
                    ++m_counters.spanKeeps;
                    if (!m_spanSpare.buffer)
                        m_spanSpare = next.span;
                    else
                        done.span = next.span; // that one went without: freed here, it would be made again in play (22 MB, up to 27 ms)
                }
                else
                {
                    m_span = next.span;
                    m_spanUsed = 0;
                }
                next.span = {};
                m_texelsPool = next.texelsPool;
                m_gsMemoryPool = next.gsMemoryPool;
                m_staging.clear();
                m_arena = std::move(next.arena);
                next.arena.clear();
                m_arenaCursor = 0;
                m_garbage.clear();
                m_stagingBytes = 0;
                m_ringUsed = 0;
                m_texelsSets = m_gsMemorySets = 0;
                if (!m_ring.buffer && !allocBuffer(kRingSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, false, m_ring))
                    ok = false;
            }
            if (wait)
            {
                const uint64_t waits = m_counters.waits, micros = m_counters.waitMicros;
                for (uint32_t i = 1; i < kFlights; ++i) // oldest first
                    ok = retire(m_flights[(m_flight + i) % kFlights]) && ok;
                m_sites.sites[static_cast<size_t>(site)].syncWaits += m_counters.waits - waits;
                m_sites.sites[static_cast<size_t>(site)].syncMicros += m_counters.waitMicros - micros;
                // Nothing is recorded and nothing is in flight: what was released since ends now.
                std::vector<std::function<void()>> garbage = std::move(m_garbage);
                m_garbage.clear();
                ClassScope garbageScope_(m_cls, NativeDeviceClasses::Garbage); // R0c
            for (auto &fn : garbage)
                    fn();
            }
            return ok;
        }

        // L1: a chunk point (PS2X_NATIVE_SUBMIT_CHUNK_MS): the open submission's first draw is the knob's ms old and every other seat is
        // done on the GPU: the chunk never waits for the seat it moves to, nor does the field's flush after it, and a submission made
        // meanwhile (a show's work) is queued behind one chunk at most. A busy seat is passed (probed again 50 us later, at a draw).
        bool VulkanDevice::chunkDue()
        {
            if (!m_cmdOpen || m_spanOpen) // held draws being recorded: their vertex buffer stays with the recording, so the submission waits for the span's end
                return false;
            const auto now = std::chrono::steady_clock::now();
            if (m_chunkStart == std::chrono::steady_clock::time_point{})
            {
                m_chunkStart = now;
                return false;
            }
            if (std::chrono::duration<double, std::milli>(now - m_chunkStart).count() < m_chunkMs)
                return false;
            if (m_chunkProbe != std::chrono::steady_clock::time_point{} && now - m_chunkProbe < std::chrono::microseconds(50))
                return false;
            for (uint32_t k = 1; k < kFlights; ++k)
            {
                const Flight &f = m_flights[(m_flight + k) % kFlights];
                if (f.pending && vk.vkGetFenceStatus(m_device, f.fence) != VK_SUCCESS)
                {
                    if (!m_chunkBusyNoted)
                        ++nativeGpuTiming().chunkBusy;
                    m_chunkBusyNoted = true;
                    m_chunkProbe = now;
                    return false;
                }
            }
            return true;
        }

        bool VulkanDevice::drain()
        {
            if (!flushPending())
                return false;
            if (!m_cmdOpen && !m_uploadOpen)
            {
                m_site = WaitSite::Other; // nothing to submit: the site set for it must not tag the next submission
                return true;
            }
            const bool inFrame = m_recording;
            if (inFrame)
            {
                endRendering();
                m_recording = false;
            }
            if (!submit() || !inFrame)
                return m_error.empty();
            if (!m_error.empty())
            {
                m_frameColor = m_frameDepth = nullptr; // its own target went: the frame ends here
                return false;
            }
            return startRecording();
        }

        bool VulkanDevice::commands()
        {
            if (!m_flushing)
            {
                ++m_counters.deviceOps;
                ++m_counters.opsBy[m_op];
                if (!flushPending()) // b3b: the batched ops first, in their order
                    return false;
            }
            if (m_cmdOpen)
            {
                if (trackBarriers())
                {
                    markGpu(m_op);
                    return true; // access() orders the op after what it conflicts with
                }
                ++m_counters.barriers;
                ++m_counters.barriersBy[m_op];
                // After frames or copies already recorded: they are done before what follows starts.
                VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
                mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
                mb.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                mb.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
                VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                di.memoryBarrierCount = 1;
                di.pMemoryBarriers = &mb;
                vk.vkCmdPipelineBarrier2(m_cmd, &di);
                markGpu(m_op);
                return true;
            }
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            const VkResult r = vk.vkBeginCommandBuffer(m_cmd, &bi);
            if (r != VK_SUCCESS)
                return fail("vkBeginCommandBuffer", r);
            m_cmdOpen = true;
            markGpu(m_op);
            return true;
        }

        // R0e: a stamp where an op of a new kind starts recording (consecutive ops of one kind share the first's stamp).
        void VulkanDevice::markGpu(uint8_t kind)
        {
            if (!m_stamps || !m_timingPool || !m_cmdOpen || (m_stampLast == kind && m_stampN[m_flight] > 0))
                return;
            uint32_t &n = m_stampN[m_flight];
            if (n >= kStampMax)
            {
                ++nativeGpuTiming().stampOverflow;
                return;
            }
            vk.vkCmdWriteTimestamp2(m_cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, m_timingPool, stampBase(m_flight) + n);
            m_stampKind[m_flight][n++] = kind;
            m_stampLast = kind;
        }

        void VulkanDevice::barrier(VkCommandBuffer cmd, VkTexture &t, VkImageAspectFlags aspect, VkImageLayout to)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::Barrier); // R0c
            VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
            b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            b.oldLayout = t.layout;
            b.newLayout = to;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = t.image;
            b.subresourceRange = {aspect, 0, t.levels, 0, 1};
            VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            di.imageMemoryBarrierCount = 1;
            di.pImageMemoryBarriers = &b;
            vk.vkCmdPipelineBarrier2(cmd, &di);
            t.layout = to;
            if (cmd == m_cmd)
            {
                ++m_counters.barriers;
                ++m_counters.barrierImages;
                ++m_counters.barriersBy[m_op];
            }
        }

        void VulkanDevice::order(std::initializer_list<Use> images, bool home)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::Barrier); // R0c
            VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
            mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
            mb.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            mb.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            VkImageMemoryBarrier2 ib[4];
            uint32_t n = 0;
            for (const Use &u : images)
            {
                VkTexture &t = *u.t;
                const VkImageLayout to = home ? t.home : VK_IMAGE_LAYOUT_GENERAL;
                if (t.layout == to || n == 4) // the same image twice: changed by the first
                    continue;
                VkImageMemoryBarrier2 &b = ib[n++];
                b = VkImageMemoryBarrier2{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
                b.srcStageMask = mb.srcStageMask;
                b.srcAccessMask = mb.srcAccessMask;
                b.dstStageMask = mb.dstStageMask;
                b.dstAccessMask = mb.dstAccessMask;
                b.oldLayout = t.layout;
                b.newLayout = to;
                b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.image = t.image;
                b.subresourceRange = {u.aspect, 0, t.levels, 0, 1};
                t.layout = to;
            }
            VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            di.memoryBarrierCount = 1;
            di.pMemoryBarriers = &mb;
            di.imageMemoryBarrierCount = n;
            di.pImageMemoryBarriers = n ? ib : nullptr;
            vk.vkCmdPipelineBarrier2(m_cmd, &di);
            ++m_epoch; // what was recorded before is ordered before what follows
            ++m_counters.barriers;
            ++m_counters.barriersBy[home ? DeviceCounters::OpSettle : m_op];
            m_counters.barrierImages += n;
        }

        bool VulkanDevice::access(std::initializer_list<Use> images, uint32_t gs)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::Access); // R0c
            static const GsSpan whole = GsSpan::whole();
            return access(images, (gs & kRead) ? &whole : nullptr, (gs & kWrite) ? &whole : nullptr);
        }

        bool VulkanDevice::access(std::initializer_list<Use> images, const GsSpan *read, const GsSpan *write)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::Access); // R0c
            if (!commands())
                return false;
            if (!trackBarriers())
                return true;
            static const GsSpan whole = GsSpan::whole();
            if (!gsSpans())
            {
                read = read ? &whole : nullptr;
                write = write ? &whole : nullptr;
            }
            if (m_spanEpoch != m_epoch) // a barrier since: what was read or written before is ordered
            {
                m_gsRead = GsSpan{};
                m_gsWritten = GsSpan{};
                m_spanEpoch = m_epoch;
            }
            // An access at m_epoch is not ordered yet against later commands; one before it is (a barrier between).
            bool need = false;
            for (const Use &u : images)
            {
                const VkTexture &t = *u.t;
                need = need || t.layout != VK_IMAGE_LAYOUT_GENERAL || t.writeEpoch == m_epoch || // read or write after a write
                       ((u.how & kWrite) && t.readEpoch == m_epoch);                             // write after a read
            }
            need = need || (read && read->meets(m_gsWritten)) || (write && (write->meets(m_gsWritten) || write->meets(m_gsRead)));
            if (need)
            {
                order(images, false);
                m_gsRead = GsSpan{};
                m_gsWritten = GsSpan{};
                m_spanEpoch = m_epoch;
            }
            for (const Use &u : images)
            {
                if (u.how & kRead)
                    u.t->readEpoch = m_epoch;
                if (u.how & kWrite)
                    u.t->writeEpoch = m_imageWriteEpoch = m_epoch;
            }
            if (read)
                m_gsRead.add(*read);
            if (write)
                m_gsWritten.add(*write);
            return true;
        }

        bool VulkanDevice::flushPending()
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::Flush); // R0c
            if (m_flushing || (m_pendingCopies.empty() && m_pendingDecodes.empty()))
                return true;
            m_flushing = true; // access's commands() neither counts these nor comes back here
            bool ok = true;
            const uint8_t op = m_op;
            m_op = DeviceCounters::OpBatchCopies;
            if (!m_pendingCopies.empty())
            {
                GsSpan span; // b8: after what read or wrote the copies' parts of GS memory since the last barrier
                for (const PendingCopy &c : m_pendingCopies)
                    span.bytes(c.region.dstOffset, c.region.size);
                ok = access({}, nullptr, &span);
                for (size_t i = 0; ok && i < m_pendingCopies.size();)
                {
                    const VkBuffer src = m_pendingCopies[i].src;
                    m_flushRegions.clear();
                    for (; i < m_pendingCopies.size() && m_pendingCopies[i].src == src; ++i)
                        m_flushRegions.push_back(m_pendingCopies[i].region);
                    vk.vkCmdCopyBuffer(m_cmd, src, m_gsMemory.buffer, static_cast<uint32_t>(m_flushRegions.size()), m_flushRegions.data());
                }
            }
            if (ok && !m_pendingDecodes.empty())
            {
                VkPipeline bound = VK_NULL_HANDLE;
                m_op = DeviceCounters::OpBatchDecodes;
                for (const PendingDecode &d : m_pendingDecodes)
                {
                    // The first after the copies (one barrier); one into an image written before in the batch after that.
                    if (!(ok = access({{d.image, VK_IMAGE_ASPECT_COLOR_BIT, kWrite}}, kRead)))
                        break;
                    if (const VkPipeline pipeline = gsMemoryPipeline(GsMemoryOp::Decode, d.k.flags); pipeline != bound)
                    {
                        vk.vkCmdBindPipeline(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
                        bound = pipeline;
                    }
                    vk.vkCmdBindDescriptorSets(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_gsMemoryLayout, 0, 1, &d.set, 0, nullptr);
                    vk.vkCmdPushConstants(m_cmd, m_gsMemoryLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(d.k), &d.k);
                    vk.vkCmdDispatch(m_cmd, (d.k.size[0] + 7u) / 8u, (d.k.size[1] + 7u) / 8u, 1);
                    settle({{d.image, VK_IMAGE_ASPECT_COLOR_BIT, kWrite}});
                }
                ++m_counters.decodeBatches;
            }
            m_pendingCopies.clear();
            m_pendingDecodes.clear();
            m_paletteUsed = 0;
            m_flushing = false;
            m_op = op;
            return ok;
        }

        void VulkanDevice::settle(std::initializer_list<Use> images)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::Barrier); // R0c
            for (const Use &u : images)
                if (u.t->layout != u.t->home)
                {
                    order(images, true);
                    return;
                }
        }

        bool VulkanDevice::stage(VkDeviceSize bytes, WaitSite site, StageSpan &out)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::Upload); // R0c
            static const bool arenas = [] {
                const char *v = std::getenv("PS2X_NATIVE_UPLOAD_ARENA");
                return !(v && *v == '0');
            }();
            if (!arenas)
            {
                // Before n4-4: a buffer per upload, freed with its flight; a drain once kStagingLimit waits.
                if (m_stagingBytes + bytes > kStagingLimit && (m_site = site, !drain()))
                    return false;
                GpuBuffer b;
                if (!allocBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, false, b))
                    return false;
                m_staging.push_back(b);
                m_stagingBytes += bytes;
                out = {b.buffer, b.allocation, 0, static_cast<uint8_t *>(b.mapped)};
                return true;
            }
            const bool large = bytes > kArenaChunk;
            for (bool drained = false;; drained = true)
            {
                if (!large)
                    for (; m_arenaCursor < m_arena.size(); ++m_arenaCursor)
                    {
                        ArenaChunk &c = m_arena[m_arenaCursor];
                        const VkDeviceSize at = (c.used + kArenaAlign - 1) & ~(kArenaAlign - 1);
                        if (!c.large && at + bytes <= c.buffer.size)
                        {
                            c.used = at + bytes;
                            out = {c.buffer.buffer, c.buffer.allocation, at, static_cast<uint8_t *>(c.buffer.mapped) + at};
                            return true;
                        }
                    }
                const VkDeviceSize size = large ? bytes : kArenaChunk;
                // Over the cap: submit what waits (once), which hands this flight an arena whose fence is signalled.
                if (!drained && m_counters.arenaBytes + size > kArenaCap && (m_cmdOpen || m_uploadOpen))
                {
                    ++m_counters.arenaCapDrains;
                    m_site = site;
                    if (!drain())
                        return false;
                    continue;
                }
                ArenaChunk c;
                c.large = large;
                if (!allocBuffer(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, false, c.buffer))
                    return false;
                c.used = bytes;
                ++m_counters.arenaChunks;
                m_counters.arenaLarge += large ? 1u : 0u;
                m_counters.arenaBytes += size;
                m_counters.arenaPeakBytes = std::max(m_counters.arenaPeakBytes, m_counters.arenaBytes);
                out = {c.buffer.buffer, c.buffer.allocation, 0, static_cast<uint8_t *>(c.buffer.mapped)};
                if (large)
                    m_arena.push_back(c); // after every small chunk: the cursor never stops on it
                else
                {
                    // Before the large chunks, at the cursor: the next uploads fill it.
                    size_t small = 0;
                    while (small < m_arena.size() && !m_arena[small].large)
                        ++small;
                    m_arena.insert(m_arena.begin() + static_cast<std::ptrdiff_t>(small), c);
                    m_arenaCursor = small;
                }
                return true;
            }
        }

        void VulkanDevice::flushStage(const StageSpan &span, VkDeviceSize bytes)
        {
            vmaFlushAllocation(m_allocator, span.allocation, span.offset, bytes); // no-op on coherent memory
        }

        void VulkanDevice::resetArena(std::vector<ArenaChunk> &arena)
        {
            size_t kept = 0;
            for (ArenaChunk &c : arena)
            {
                if (c.large || kept == kArenaKeep)
                {
                    m_counters.arenaBytes -= c.buffer.size;
                    freeBuffer(c.buffer);
                    continue;
                }
                c.used = 0;
                arena[kept++] = c;
            }
            arena.resize(kept);
        }

        // Into a new image only (createTexture, createTarget): recorded into m_uploadCmd, which runs before m_cmd.
        bool VulkanDevice::upload(VkTexture &t, VkImageAspectFlags aspect, const void *data, size_t bytes, VkImageLayout finalLayout)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::Upload); // R0c
            // Staging memory waiting for a submission stays bounded (stage: the arena cap, or kStagingLimit).
            StageSpan staging;
            if (data && !stage(bytes, WaitSite::StagingUpload, staging))
                return false;
            if (!m_uploadOpen)
            {
                VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                const VkResult r = vk.vkBeginCommandBuffer(m_uploadCmd, &bi);
                if (r != VK_SUCCESS)
                    return fail("vkBeginCommandBuffer (uploads)", r); // the span stays with the flight
                m_uploadOpen = true;
            }
            if (data)
            {
                std::memcpy(staging.mapped, data, bytes);
                flushStage(staging, bytes);
                barrier(m_uploadCmd, t, aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                VkBufferImageCopy copy{};
                copy.bufferOffset = staging.offset;
                copy.imageSubresource = {aspect, 0, 0, 1};
                copy.imageExtent = {t.width, t.height, 1};
                vk.vkCmdCopyBufferToImage(m_uploadCmd, staging.buffer, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
            }
            barrier(m_uploadCmd, t, aspect, finalLayout);
            return true;
        }

        bool VulkanDevice::uploadLevels(VkTexture &t, const void *const *levels, VkImageLayout finalLayout)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::Upload); // R0c
            size_t bytes = 0;
            for (uint32_t i = 0; i < t.levels; ++i)
                bytes += static_cast<size_t>(std::max(t.width >> i, 1u)) * std::max(t.height >> i, 1u) * 4u;
            StageSpan staging;
            if (!stage(bytes, WaitSite::StagingUpload, staging))
                return false;
            if (!m_uploadOpen)
            {
                VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                const VkResult r = vk.vkBeginCommandBuffer(m_uploadCmd, &bi);
                if (r != VK_SUCCESS)
                    return fail("vkBeginCommandBuffer (uploads)", r); // the span stays with the flight
                m_uploadOpen = true;
            }
            VkBufferImageCopy copies[16];
            const uint32_t count = std::min(t.levels, 16u);
            size_t at = 0;
            for (uint32_t i = 0; i < count; ++i)
            {
                const uint32_t w = std::max(t.width >> i, 1u), h = std::max(t.height >> i, 1u);
                const size_t size = static_cast<size_t>(w) * h * 4u;
                std::memcpy(static_cast<uint8_t *>(staging.mapped) + at, levels[i], size);
                copies[i] = VkBufferImageCopy{};
                copies[i].bufferOffset = staging.offset + at;
                copies[i].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i, 0, 1};
                copies[i].imageExtent = {w, h, 1};
                at += size;
            }
            flushStage(staging, bytes);
            barrier(m_uploadCmd, t, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            vk.vkCmdCopyBufferToImage(m_uploadCmd, staging.buffer, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, count, copies);
            barrier(m_uploadCmd, t, VK_IMAGE_ASPECT_COLOR_BIT, finalLayout);
            return true;
        }

        VkDescriptorSet VulkanDevice::allocateSet()
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::DescriptorSet); // R0c
            for (int attempt = 0; attempt < 2; ++attempt)
            {
                if (!m_descriptorPools.empty())
                {
                    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                    ai.descriptorPool = m_descriptorPools.back();
                    ai.descriptorSetCount = 1;
                    ai.pSetLayouts = &m_setLayout;
                    VkDescriptorSet set = VK_NULL_HANDLE;
                    if (vk.vkAllocateDescriptorSets(m_device, &ai, &set) == VK_SUCCESS)
                        return set;
                }
                // Full (or none yet): another pool. Sets live as long as the device; a released texture's set
                // is used again (m_freeSets).
                const VkDescriptorPoolSize size[2] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 4096}, {VK_DESCRIPTOR_TYPE_SAMPLER, 5u * 4096u}};
                VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
                pci.maxSets = 4096;
                pci.poolSizeCount = 2;
                pci.pPoolSizes = size;
                VkDescriptorPool pool = VK_NULL_HANDLE;
                const VkResult r = vk.vkCreateDescriptorPool(m_device, &pci, nullptr, &pool);
                if (r != VK_SUCCESS)
                {
                    fail("vkCreateDescriptorPool", r);
                    return VK_NULL_HANDLE;
                }
                m_descriptorPools.push_back(pool);
            }
            m_error = "Vulkan: vkAllocateDescriptorSets failed on a new pool";
            return VK_NULL_HANDLE;
        }

        bool VulkanDevice::warmVuBuffer(uint32_t bytes)
        {
            if (!m_error.empty())
                return false;
            m_lbNew = true;
            const std::unique_ptr<Buffer> b = createBuffer(nullptr, bytes);
            m_lbNew = false;
            if (!b)
            {
                m_error.clear(); // the picture does not need it
                return false;
            }
            std::memset(static_cast<VkVuBuffer &>(*b).gpu.mapped, 0, bytes);
            return true; // into the pool with its release
        }

        bool VulkanDevice::warmVertexBuffers(uint32_t bytes)
        {
            if (!m_error.empty() || m_spanWarm || m_span.buffer || m_spanSpare.buffer)
                return false;
            // One for each flight: the submissions pass them round. In RAM of their own, and every page touched now: made in the middle of play, the
            // allocator takes a block of 128 MB for the first one, which holds the GS thread for 0.15 s.
            GpuBuffer made[kFlights];
            for (GpuBuffer &b : made)
                if (!allocBuffer(bytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, false, b, true))
                {
                    for (GpuBuffer &back : made)
                        freeBuffer(back);
                    m_error.clear(); // the pictures do not need them
                    return false;
                }
            for (uint32_t i = 0; i < kFlights; ++i)
            {
                std::memset(made[i].mapped, 0, bytes);
                (i == m_flight ? m_span : m_flights[i].span) = made[i];
            }
            m_spanUsed = 0;
            m_spanWant = bytes;
            m_spanWarm = true;
            return true;
        }

        bool VulkanDevice::warmVuPipeline()
        {
            if (!m_error.empty() || !m_exactSupported)
                return false;
            PipelineKey key;
            key.exact = true;
            key.vu1 = true;
            bool made = pipeline(key) != VK_NULL_HANDLE;
            for (key.cull = 1; made && key.cull <= 2u && toa_lbgpu::fieldTwice(); ++key.cull)
                made = pipeline(key) != VK_NULL_HANDLE;
            key.cut = true;
            for (key.cull = 0; made && key.cull <= 2u && m_vsVu1Cut; ++key.cull)
                made = pipeline(key) != VK_NULL_HANDLE;
            key.plant = true;
            for (uint32_t k = 0; made && m_psExactPlants && k < 6u; ++k)
            {
                key.cut = k >= 3u;
                key.cull = k % 3u;
                if (key.cut ? m_vsVu1Cut != VK_NULL_HANDLE : (!key.cull || toa_lbgpu::fieldTwice()))
                    made = pipeline(key) != VK_NULL_HANDLE;
            }
            key.plant = false;
            key.add = true;
            for (uint32_t k = 0; made && m_psAdd && k < (m_psAddLean ? 12u : 6u); ++k)
            {
                key.lean = k >= 6u;
                key.cut = k % 6u >= 3u;
                key.cull = k % 3u;
                if ((!key.cut || m_vsVu1Cut) && (key.cut || !key.cull || toa_lbgpu::fieldTwice()))
                    made = pipeline(key) != VK_NULL_HANDLE;
            }
            if (made)
                return true;
            m_error.clear(); // the picture does not need it
            return false;
        }

        bool VulkanDevice::chunkIdle()
        {
            for (uint32_t k = 1; m_chunkMs > 0.0 && k < kFlights; ++k)
            {
                const Flight &f = m_flights[(m_flight + k) % kFlights];
                if (f.pending && vk.vkGetFenceStatus(m_device, f.fence) != VK_SUCCESS)
                    return false;
            }
            return true;
        }

        void VulkanDevice::chunkPoint()
        {
            const auto now = std::chrono::steady_clock::now();
            if (m_chunkMs <= 0.0 || !m_error.empty() || !m_cmdOpen || !m_chunkDrawn || m_chunkStart == std::chrono::steady_clock::time_point{} ||
                std::chrono::duration<double, std::milli>(now - m_chunkStart).count() < 0.25 * m_chunkMs || now - m_chunkProbe < std::chrono::microseconds(50))
                return;
            if (!chunkIdle())
            {
                m_chunkProbe = now;
                return;
            }
            m_chunkNow = true;
            drain();
        }

        bool VulkanDevice::shadowSupported() const
        {
#ifndef TOA_RENDER_NO_SHADOW_SPIRV
            return m_exactSupported;
#else
            return false;
#endif
        }

        bool VulkanDevice::warmShadow(uint32_t width, uint32_t height, std::unique_ptr<Texture> &mask, std::unique_ptr<Texture> &depth, std::unique_ptr<Texture> &texture)
        {
            if (!m_error.empty() || !shadowSupported())
                return false;
            bool made = true;
#ifndef TOA_RENDER_NO_SHADOW_SPIRV
            const std::pair<const void *, size_t> codes[4] = {{kGsShadowVsMaskSpirv, sizeof(kGsShadowVsMaskSpirv)}, {kGsShadowVsMaskVu1Spirv, sizeof(kGsShadowVsMaskVu1Spirv)},
                                                              {kGsShadowPsMaskSpirv, sizeof(kGsShadowPsMaskSpirv)}, {kGsShadowPsSpirv, sizeof(kGsShadowPsSpirv)}};
            for (size_t i = 0; made && i < 4u; ++i)
            {
                VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
                info.codeSize = codes[i].second;
                info.pCode = static_cast<const uint32_t *>(codes[i].first);
                made = m_shadowModules[i] || vk.vkCreateShaderModule(m_device, &info, nullptr, &m_shadowModules[i]) == VK_SUCCESS;
            }
#endif
            PipelineKey key;
            key.exact = true;
            for (const auto &[shadow, vu1] : {std::pair<uint8_t, bool>{1u, false}, {1u, true}, {2u, false}})
            {
                key.shadow = shadow;
                key.vu1 = vu1;
                made = made && pipeline(key) != VK_NULL_HANDLE;
            }
            const std::vector<uint32_t> zero(static_cast<size_t>(width) * height, 0u);
            made = made && (mask = createTarget(width, height, Format::R32U, zero.data())) != nullptr;
            made = made && (depth = createTarget(width, height, Format::R32U, zero.data())) != nullptr;
            made = made && (texture = createTexture(width / 2u, height / 2u, nullptr, true)) != nullptr;
            if (made)
                return true;
            std::fprintf(stderr, "[gs] native shadows: not available (%s)\n", m_error.c_str());
            mask.reset();
            depth.reset();
            texture.reset();
            m_error.clear(); // the picture does not need them
            return false;
        }

        std::unique_ptr<Buffer> VulkanDevice::createBuffer(const void *data, uint32_t bytes)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::CreateBuffer); // R0c
            auto b = std::make_unique<VkVuBuffer>();
            b->size = bytes;
            if (!data && !m_lbNew) // level B: from the pool when one of this size is free (its set already points at it)
            {
                for (size_t i = m_lbPool.size(); i-- > 0;)
                    if (m_lbPool[i].gpu.size == bytes && m_lbPool[i].set)
                    {
                        b->gpu = m_lbPool[i].gpu;
                        b->set = m_lbPool[i].set;
                        m_lbPool.erase(m_lbPool.begin() + static_cast<std::ptrdiff_t>(i));
                        b->release = [this](VkVuBuffer &self) { defer([this, e = LbPooled{self.gpu, self.set}] { m_lbPool.push_back(e); }); };
                        ++toa_lbgpu::g_gs.bufReused;
                        g_lbAllocator = m_allocator;
                        return b;
                    }
            }
            if (!allocBuffer(bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false, b->gpu, !data && toa_lbgpu::buffersInRam()))
                return nullptr;
            VmaAllocator allocator = m_allocator;
            if (!data)
            {
                ++toa_lbgpu::g_gs.bufCreated;
                {
                    VmaAllocationInfo where{};
                    vmaGetAllocationInfo(m_allocator, b->gpu.allocation, &where);
                    const VkPhysicalDeviceMemoryProperties *memory = nullptr;
                    vmaGetMemoryProperties(m_allocator, &memory);
                    m_lbHeapMB[memory->memoryTypes[where.memoryType].heapIndex] += bytes >> 20;
                }
                b->gpu.size = bytes; // the pool's key
                b->release = [this](VkVuBuffer &self) { defer([this, e = LbPooled{self.gpu, self.set}] { m_lbPool.push_back(e); }); };
            }
            else
            b->release = [this, allocator](VkVuBuffer &self)
            {
                defer([this, allocator, set = self.set, buffer = self.gpu.buffer, allocation = self.gpu.allocation]
                      {
                          if (set)
                              m_freeVuSets.push_back(set); // written again only once no submission uses it
                          vmaDestroyBuffer(allocator, buffer, allocation);
                      });
            };
            if (!m_freeVuSets.empty())
            {
                b->set = m_freeVuSets.back();
                m_freeVuSets.pop_back();
            }
            if (data) // level B: null = an empty buffer, written through lbgpuWrite
            {
                std::memcpy(b->gpu.mapped, data, bytes);
                vmaFlushAllocation(m_allocator, b->gpu.allocation, 0, VK_WHOLE_SIZE);
            }
            else
                g_lbAllocator = m_allocator;
            for (int attempt = 0; attempt < 2 && !b->set; ++attempt)
            {
                if (!m_vuPools.empty())
                {
                    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                    ai.descriptorPool = m_vuPools.back();
                    ai.descriptorSetCount = 1;
                    ai.pSetLayouts = &m_vuSetLayout;
                    if (vk.vkAllocateDescriptorSets(m_device, &ai, &b->set) == VK_SUCCESS)
                        break;
                    b->set = VK_NULL_HANDLE;
                }
                VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4096};
                VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
                pci.maxSets = 4096;
                pci.poolSizeCount = 1;
                pci.pPoolSizes = &size;
                VkDescriptorPool pool = VK_NULL_HANDLE;
                const VkResult r = vk.vkCreateDescriptorPool(m_device, &pci, nullptr, &pool);
                if (r != VK_SUCCESS)
                {
                    fail("vkCreateDescriptorPool (VU memory)", r);
                    return nullptr;
                }
                m_vuPools.push_back(pool);
            }
            if (!b->set)
            {
                m_error = "Vulkan: vkAllocateDescriptorSets failed for VU memory";
                return nullptr;
            }
            VkDescriptorBufferInfo bi{b->gpu.buffer, 0, bytes};
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = b->set;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            w.pBufferInfo = &bi;
            vk.vkUpdateDescriptorSets(m_device, 1, &w, 0, nullptr);
            return b;
        }

        VkDescriptorSet VulkanDevice::frameSet(VkTexture &color, VkTexture &depth)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::DescriptorSet); // R0c
            auto found = m_frameSets.find({&color, &depth});
            if (found != m_frameSets.end())
                return found->second;
            VkDescriptorSet set = VK_NULL_HANDLE;
            if (!m_freeFrameSets.empty())
            {
                set = m_freeFrameSets.back();
                m_freeFrameSets.pop_back();
            }
            else if (!m_framePool)
            {
                VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 512};
                VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
                pci.maxSets = 256;
                pci.poolSizeCount = 1;
                pci.pPoolSizes = &size;
                const VkResult r = vk.vkCreateDescriptorPool(m_device, &pci, nullptr, &m_framePool);
                if (r != VK_SUCCESS)
                {
                    fail("vkCreateDescriptorPool (frame)", r);
                    return VK_NULL_HANDLE;
                }
            }
            if (!set)
            {
                VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                ai.descriptorPool = m_framePool;
                ai.descriptorSetCount = 1;
                ai.pSetLayouts = &m_frameSetLayout;
                const VkResult r = vk.vkAllocateDescriptorSets(m_device, &ai, &set);
                if (r != VK_SUCCESS)
                {
                    fail("vkAllocateDescriptorSets (frame)", r);
                    return VK_NULL_HANDLE;
                }
            }
            VkDescriptorImageInfo images[2] = {{VK_NULL_HANDLE, color.view, VK_IMAGE_LAYOUT_GENERAL},
                                               {VK_NULL_HANDLE, depth.view, VK_IMAGE_LAYOUT_GENERAL}};
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = set;
            w.descriptorCount = 2;
            w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            w.pImageInfo = images;
            vk.vkUpdateDescriptorSets(m_device, 1, &w, 0, nullptr);
            m_frameSets.emplace(std::make_pair(&color, &depth), set);
            return set;
        }

        void VulkanDevice::forgetFrameSets(const VkTexture &target)
        {
            for (auto it = m_frameSets.begin(); it != m_frameSets.end();)
                if (it->first.first == &target || it->first.second == &target)
                {
                    defer([this, set = it->second]
                          { m_freeFrameSets.push_back(set); });
                    it = m_frameSets.erase(it);
                }
                else
                    ++it;
        }

        std::unique_ptr<Texture> VulkanDevice::createTexture(uint32_t width, uint32_t height, const void *rgba, bool gpuWritten)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::CreateTexture); // R0c
            auto t = createImage(width, height, VK_FORMAT_R8G8B8A8_UNORM,
                                 VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | (gpuWritten ? VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0u),
                                 VK_IMAGE_ASPECT_COLOR_BIT);
            if (!t)
                return nullptr;
            // b3: what the GPU writes (copyTargetToTexture, Decode) stays in GENERAL, sampled there too.
            t->home = gpuWritten && trackBarriers() ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            if (!upload(*t, VK_IMAGE_ASPECT_COLOR_BIT, rgba, static_cast<size_t>(width) * height * 4, t->home))
                return nullptr;
            if (!describeSampled(*t))
                return nullptr;
            return t;
        }

        std::unique_ptr<Texture> VulkanDevice::createTextureLevels(uint32_t width, uint32_t height, uint32_t count, const void *const *levels)
        {
            if (count <= 1u)
                return createTexture(width, height, levels[0], false);
            ClassScope clsScope_(m_cls, NativeDeviceClasses::CreateTexture); // R0c
            uint32_t most = 1u; // a level of at least 1 x 1
            while ((std::max(width, height) >> most) != 0u)
                ++most;
            auto t = createImage(width, height, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                 VK_IMAGE_ASPECT_COLOR_BIT, std::min(count, most));
            if (!t)
                return nullptr;
            t->home = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            if (!uploadLevels(*t, levels, t->home) || !describeSampled(*t))
                return nullptr;
            return t;
        }

        std::unique_ptr<Texture> VulkanDevice::beginTextureLevels(uint32_t width, uint32_t height, uint32_t count)
        {
            uint32_t most = 1u;
            while ((std::max(width, height) >> most) != 0u)
                ++most;
            auto t = createImage(width, height, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                 VK_IMAGE_ASPECT_COLOR_BIT, std::clamp(count, 1u, most));
            if (!t)
                return nullptr;
            t->home = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            if (!describeSampled(*t))
                return nullptr;
            return t;
        }

        bool VulkanDevice::uploadRows(Texture &texture, uint32_t level, uint32_t y, uint32_t rows, const void *texels)
        {
            VkTexture &t = static_cast<VkTexture &>(texture);
            const uint32_t w = std::max(t.width >> level, 1u);
            const size_t bytes = static_cast<size_t>(w) * rows * 4u;
            StageSpan staging;
            if (!rows || !stage(bytes, WaitSite::StagingUpload, staging))
                return false;
            if (!m_uploadOpen)
            {
                VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                if (const VkResult r = vk.vkBeginCommandBuffer(m_uploadCmd, &bi); r != VK_SUCCESS)
                    return fail("vkBeginCommandBuffer (uploads)", r);
                m_uploadOpen = true;
            }
            std::memcpy(staging.mapped, texels, bytes);
            VkBufferImageCopy copy{};
            copy.bufferOffset = staging.offset;
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1};
            copy.imageOffset = {0, static_cast<int32_t>(y), 0};
            copy.imageExtent = {w, rows, 1};
            flushStage(staging, bytes);
            barrier(m_uploadCmd, t, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            vk.vkCmdCopyBufferToImage(m_uploadCmd, staging.buffer, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
            barrier(m_uploadCmd, t, VK_IMAGE_ASPECT_COLOR_BIT, t.home);
            return true;
        }

        bool VulkanDevice::describeSampled(VkTexture &t)
        {
            if (!m_freeSets.empty())
            {
                t.set = m_freeSets.back();
                m_freeSets.pop_back();
            }
            else
                t.set = allocateSet();
            if (!t.set)
                return false;
            t.release = [this, base = std::move(t.release)](VkTexture &self)
            {
                defer([this, set = self.set]
                      { m_freeSets.push_back(set); });
                base(self);
            };
            VkDescriptorImageInfo ii{VK_NULL_HANDLE, t.view, t.home};
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = t.set;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            w.pImageInfo = &ii;
            vk.vkUpdateDescriptorSets(m_device, 1, &w, 0, nullptr);
            return true;
        }

        std::unique_ptr<Texture> VulkanDevice::createTarget(uint32_t width, uint32_t height, Format format, const void *initial)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::CreateTarget); // R0c
            if (format == Format::R32U)
            {
                if (!m_exactSupported)
                {
                    m_error = "Vulkan: exact mode needs VK_EXT_fragment_shader_interlock (pixel interlock)";
                    return nullptr;
                }
                auto t = createImage(width, height, VK_FORMAT_R32_UINT,
                                     VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                         (m_psAdd ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0u),
                                     VK_IMAGE_ASPECT_COLOR_BIT, 1, m_psAdd ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0u);
                if (!t)
                    return nullptr;
                t->format = format;
                t->release = [this, base = std::move(t->release)](VkTexture &self)
                {
                    if (self.blendView)
                        defer([this, view = self.blendView]
                              { vk.vkDestroyImageView(m_device, view, nullptr); });
                    forgetFrameSets(self);
                    base(self);
                };
                if (!upload(*t, VK_IMAGE_ASPECT_COLOR_BIT, initial, static_cast<size_t>(width) * height * 4, VK_IMAGE_LAYOUT_GENERAL))
                    return nullptr;
                return t;
            }
            const bool depth = format == Format::D32F;
            const VkImageAspectFlags aspect = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
            auto t = createImage(width, height, depth ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM,
                                 (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) |
                                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                 aspect);
            if (!t)
                return nullptr;
            t->format = format;
            t->home = depth ? VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; // as beginFrame renders
            if (!upload(*t, aspect, initial, static_cast<size_t>(width) * height * 4, t->home))
                return nullptr;
            return t;
        }

        VkPipeline VulkanDevice::pipeline(const PipelineKey &key)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::Pipeline); // R0c
            const uint32_t packed = key.packed();
            auto found = m_pipelines.find(packed);
            if (found != m_pipelines.end())
                return found->second;

            VkPipelineShaderStageCreateInfo stages[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                                         {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
            stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
            stages[0].module = key.vu1 ? (key.cut ? m_vsVu1Cut : m_vsVu1) : m_vs;
            stages[0].pName = key.vu1 ? (key.cut ? "vs_vu1_cut" : "vs_vu1") : "vs";
            stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            stages[1].module = key.exact ? (key.add ? (key.lean ? m_psAddLean : m_psAdd) : key.own ? m_psExactOwn : key.plant ? m_psExactPlants : m_psExact) : key.plant ? m_psPlants : m_ps;
            stages[1].pName = key.exact ? (key.add ? "ps_add" : "ps_exact") : "ps";
            if (key.shadow == 1u)
            {
                stages[0].module = m_shadowModules[key.vu1 ? 1 : 0];
                stages[0].pName = key.vu1 ? "vs_mask_vu1" : "vs_mask";
                stages[1].module = m_shadowModules[2];
                stages[1].pName = "ps_mask";
            }
            else if (key.shadow == 2u)
            {
                stages[1].module = m_shadowModules[3];
                stages[1].pName = "ps_shadow";
            }
            const VkVertexInputBindingDescription vb{0, sizeof(GpuVertex), VK_VERTEX_INPUT_RATE_VERTEX};
            const VkVertexInputAttributeDescription attributes[4] = {
                {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(GpuVertex, x)},
                {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(GpuVertex, r)},
                {2, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(GpuVertex, s)},
                {3, 0, VK_FORMAT_R32_SFLOAT, offsetof(GpuVertex, fog)}};
            VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
            if (!key.vu1) // level B pulls its vertices from VU memory
            {
                vi.vertexBindingDescriptionCount = 1;
                vi.pVertexBindingDescriptions = &vb;
                vi.vertexAttributeDescriptionCount = 4;
                vi.pVertexAttributeDescriptions = attributes;
            }
            VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
            ia.topology = key.vu1 && !key.cut ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
            vp.viewportCount = 1;
            vp.scissorCount = 1;
            VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
            rs.polygonMode = VK_POLYGON_MODE_FILL;
            // frontFace is counter-clockwise on the screen: the back is what turns clockwise
            rs.cullMode = key.cull == 1u ? VK_CULL_MODE_FRONT_BIT : key.cull == 2u ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
            rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            rs.lineWidth = 1.0f;
            VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
            ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
            static const VkCompareOp compare[4] = {VK_COMPARE_OP_NEVER, VK_COMPARE_OP_ALWAYS, VK_COMPARE_OP_GREATER_OR_EQUAL,
                                                   VK_COMPARE_OP_GREATER};
            VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
            ds.depthTestEnable = key.exact ? VK_FALSE : VK_TRUE; // "always" when the GS does not test: Vulkan writes depth only with the test on
            ds.depthWriteEnable = key.depthWrite ? VK_TRUE : VK_FALSE;
            ds.depthCompareOp = compare[static_cast<int>(key.depthTest)];
            static const VkBlendFactor factors[6] = {VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC1_ALPHA,
                                                     VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA, VK_BLEND_FACTOR_DST_ALPHA,
                                                     VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA};
            static const VkBlendOp ops[3] = {VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_REVERSE_SUBTRACT};
            VkPipelineColorBlendAttachmentState att{};
            att.blendEnable = key.blend ? VK_TRUE : VK_FALSE;
            att.srcColorBlendFactor = factors[static_cast<int>(key.src)];
            att.dstColorBlendFactor = factors[static_cast<int>(key.dst)];
            att.colorBlendOp = ops[static_cast<int>(key.op)];
            // The stored alpha is the source's (the GS blends colour only).
            att.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            att.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
            att.alphaBlendOp = VK_BLEND_OP_ADD;
            att.colorWriteMask = key.colorMask;
            VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
            if (key.exact && key.add)
            {
                att = VkPipelineColorBlendAttachmentState{VK_TRUE, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_ADD, VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE,
                                                          VK_BLEND_OP_ADD, VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT};
            }
            cb.attachmentCount = key.exact && !key.add ? 0 : 1; // exact: no attachments, the shader writes the targets
            cb.pAttachments = &att;
            const VkDynamicState dynamics[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
            VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
            dy.dynamicStateCount = 2;
            dy.pDynamicStates = dynamics;
            const VkFormat colorFormat = VK_FORMAT_R8G8B8A8_UNORM;
            VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
            ri.colorAttachmentCount = key.exact && !key.add ? 0 : 1;
            ri.pColorAttachmentFormats = &colorFormat;
            ri.depthAttachmentFormat = key.exact ? VK_FORMAT_UNDEFINED : VK_FORMAT_D32_SFLOAT;
            VkGraphicsPipelineCreateInfo gpi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
            gpi.pNext = &ri;
            gpi.stageCount = 2;
            gpi.pStages = stages;
            gpi.pVertexInputState = &vi;
            gpi.pInputAssemblyState = &ia;
            gpi.pViewportState = &vp;
            gpi.pRasterizationState = &rs;
            gpi.pMultisampleState = &ms;
            gpi.pDepthStencilState = &ds;
            gpi.pColorBlendState = &cb;
            gpi.pDynamicState = &dy;
            gpi.layout = key.exact && key.add ? m_addLayout : m_pipelineLayout;
            VkPipeline p = VK_NULL_HANDLE;
            VkResult r;
            const VkSpecializationMapEntry saltEntry{0x7A17u, 0u, sizeof(uint32_t)}; // pipecache-1208 test salt: no shader has id 0x7A17
            const VkSpecializationInfo salt{1u, &saltEntry, sizeof(uint32_t), &m_pipeSalt};
            if (m_pipeSaltOn)
                stages[0].pSpecializationInfo = stages[1].pSpecializationInfo = &salt;
            const auto made0 = std::chrono::steady_clock::now();
            {
                ClassScope makeScope_(m_cls, NativeDeviceClasses::PipelineMake); // R0c
                r = vk.vkCreateGraphicsPipelines(m_device, m_pipeCache, 1, &gpi, nullptr, &p);
            }
            if (r != VK_SUCCESS)
            {
                fail("vkCreateGraphicsPipelines", r);
                return VK_NULL_HANDLE;
            }
            m_pipelines.emplace(packed, p);
            if (key.vu1)
            {
                const uint32_t us = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - made0).count());
                toa_lbgpu::g_pipes.fetch_add(1u, std::memory_order_relaxed);
                toa_lbgpu::g_pipesUs.fetch_add(us, std::memory_order_relaxed);
                if (us > toa_lbgpu::g_pipeMaxUs.load(std::memory_order_relaxed)) // one writer
                    toa_lbgpu::g_pipeMaxUs.store(us, std::memory_order_relaxed);
            }
            if (m_pipeStats)
            {
                const auto made1 = std::chrono::steady_clock::now();
                const uint64_t ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(made1 - made0).count());
                const uint64_t at = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(made0 - m_pipeEpoch).count());
                if (m_pipeMade++ == 0)
                    m_pipeFirstMs = at;
                m_pipeNs += ns;
                m_pipeMaxNs = std::max(m_pipeMaxNs, ns);
                if (at > m_pipeFirstMs + 5000u) // made over 5 s after the first: a pipeline made mid-play
                    ++m_pipeLateMade, m_pipeLateNs += ns;
            }
            if (m_pipeStore)
                m_pipeStore->noteNew([this](std::vector<uint8_t> &out) { return pipelineCacheData(out); });
            return p;
        }

        bool VulkanDevice::startRecording()
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::Scope); // R0c
            m_op = DeviceCounters::OpScope;
            if (!commands())
                return false;
            if (trackBarriers())
            {
                // The draws read any texture and read and write the frame's targets: after every image write and
                // after reads of the targets.
                if (m_imageWriteEpoch == m_epoch || m_frameColor->readEpoch == m_epoch || m_frameDepth->readEpoch == m_epoch)
                    order({}, false);
                m_frameColor->readEpoch = m_frameColor->writeEpoch = m_epoch;
                m_frameDepth->readEpoch = m_frameDepth->writeEpoch = m_epoch;
                m_imageWriteEpoch = m_epoch;
            }
            m_addScope = false;
            beginRendering();
            const VkViewport viewport{0.0f, 0.0f, static_cast<float>(m_frameColor->width), static_cast<float>(m_frameColor->height), 0.0f, 1.0f};
            vk.vkCmdSetViewport(m_cmd, 0, 1, &viewport);
            m_boundPipeline = VK_NULL_HANDLE;
            m_boundSets[0] = m_boundSets[1] = m_boundSets[2] = VK_NULL_HANDLE;
            m_ringBound = m_spanBound = m_scissorBound = false;
            m_recording = true;
            return true;
        }

        void VulkanDevice::beginRendering()
        {
            VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            color.imageView = m_frameColor->view;
            color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingAttachmentInfo depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            depth.imageView = m_frameDepth->view;
            depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
            depth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
            ri.renderArea = {{0, 0}, {m_frameColor->width, m_frameColor->height}};
            ri.layerCount = 1;
            if (!m_exactFrame)
            {
                ri.colorAttachmentCount = 1;
                ri.pColorAttachments = &color;
                ri.pDepthAttachment = &depth;
            }
            else if (m_addScope)
            {
                color.imageView = m_frameColor->blendView;
                color.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                ri.colorAttachmentCount = 1;
                ri.pColorAttachments = &color;
            }
            vk.vkCmdBeginRendering(m_cmd, &ri);
        }

        void VulkanDevice::endRendering()
        {
            vk.vkCmdEndRendering(m_cmd);
            if (!m_addScope)
                return;
            m_addScope = false;
            m_op = DeviceCounters::OpScope;
            order({}, false); // its blending before whatever comes: the rest of the device knows the targets' writes as the exact shader's
        }

        // The draws gs_draw.hlsl's ADD_LEAN shader is made for: exactly what leanConstants() there takes as given. HdText or MagCubic: a 1x texture on a scale above 1.
        static bool leanDraw(const DrawConstants &k)
        {
            constexpr uint32_t repeatBoth = 0x3C0u; // both wrap modes' bits clear
            constexpr uint32_t given = DrawFlag::Tme | DrawFlag::Tcc | 0xCu | DrawFlag::Fge | DrawFlag::Linear | repeatBoth | DrawFlag::Fst | DrawFlag::SwRounding | DrawFlag::AnisoCopy;
            static_assert(given == 0x009203FFu && (DrawFlag::Tme | DrawFlag::Tcc | DrawFlag::Linear) == 0x23u);
            return (k.flags & given) == (DrawFlag::Tme | DrawFlag::Tcc | DrawFlag::Linear) && (k.flags & (DrawFlag::HdText | DrawFlag::MagCubic)) != 0u && k.texScale <= 1u &&
                   (k.exactFlags & (ExactFlag::Early | ExactFlag::Weak)) == (ExactFlag::Early | ExactFlag::Weak);
        }

        // The scope goes on as before from the draw's side: viewport, scissor, pipeline and sets stay bound in the command buffer.
        bool VulkanDevice::useAdd(const Draw &d)
        {
            const bool may = m_exactFrame && d.pipeline.add && m_psAdd && m_addBlend;
            const uint32_t instances = d.pipeline.vu1 && (d.constants.vuInfo & 0x400u) ? d.constants.vuInfo >> 16 : 1u;
            const bool add = may && (m_addScope || static_cast<uint64_t>(d.vertexCount) * instances >= m_addBlend);
            if (add == m_addScope)
                return add;
            if (add && !m_frameColor->blendView)
            {
                VkImageViewUsageCreateInfo usage{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
                usage.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
                VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
                vci.pNext = &usage;
                vci.image = m_frameColor->image;
                vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
                vci.format = VK_FORMAT_R8G8B8A8_UNORM; // the GS's CT32 bytes: red lowest
                vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                if (vk.vkCreateImageView(m_device, &vci, nullptr, &m_frameColor->blendView) != VK_SUCCESS)
                {
                    m_frameColor->blendView = VK_NULL_HANDLE;
                    m_addBlend = 0; // the exact shader draws it, as before
                    return false;
                }
            }
            if (m_addScope)
                endRendering();
            else
            {
                vk.vkCmdEndRendering(m_cmd);
                m_op = DeviceCounters::OpScope;
                order({}, false);
            }
            m_addScope = add;
            m_addScopes += add ? 1u : 0u;
            m_frameColor->readEpoch = m_frameColor->writeEpoch = m_epoch;
            m_frameDepth->readEpoch = m_frameDepth->writeEpoch = m_epoch;
            m_imageWriteEpoch = m_epoch;
            beginRendering();
            return add;
        }

        bool VulkanDevice::beginFrame(Texture &color, Texture &depth)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::Scope); // R0c
            if (m_recording)
            {
                m_error = "Vulkan: beginFrame inside a frame";
                return false;
            }
            m_frameColor = static_cast<VkTexture *>(&color);
            m_frameDepth = static_cast<VkTexture *>(&depth);
            m_exactFrame = color.format == Format::R32U && depth.format == Format::R32U;
            if (m_exactFrame && !(m_frameSet = frameSet(*m_frameColor, *m_frameDepth)))
                return false;
            return startRecording();
        }

        void VulkanDevice::draw(const Draw &d)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::Draw); // R0c
            if (!m_recording || d.vertexCount == 0 || (d.pipeline.vu1 && !d.vu))
                return;
            if (m_chunkMs > 0.0 && m_chunksOn && chunkDue())
            {
                m_chunkNow = true; // L1: what is recorded goes to the GPU now; this draw starts the next submission
                if (!drain() || !m_recording)
                    return;
            }
            // Level B pulls its vertices from VU memory: nothing goes through the ring.
            const VkDeviceSize bytes = d.pipeline.vu1 ? 0 : static_cast<VkDeviceSize>(d.vertexCount) * sizeof(GpuVertex);
            // n5-4 part 2: vertices inside the open span are drawn where they are (no ring room, no copy).
            const uintptr_t from = reinterpret_cast<uintptr_t>(d.vertices);
            const uintptr_t spanAt = reinterpret_cast<uintptr_t>(m_span.mapped) + m_spanBegin;
            const bool inSpan = bytes && m_spanOpen && from >= spanAt && from + bytes <= spanAt + m_spanRoom;
            if (!inSpan && bytes > m_ring.size)
            {
                // Larger than the whole ring: submit what is recorded, then a ring that holds it (the ring recording
                // goes on with after a submit is a flight's whose submission is done).
                endRendering();
                m_recording = false;
                m_site = WaitSite::VertexHuge;
                if (!submit())
                    return;
                freeBuffer(m_ring);
                if (!allocBuffer(bytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, false, m_ring) || !startRecording())
                    return;
            }
            else if (!inSpan && m_ringUsed + bytes > m_ring.size && (m_site = WaitSite::VertexRing, !drain()))
                return;
            PipelineKey key = d.pipeline;
            key.add = useAdd(d);
            m_addDraws += key.add ? 1u : 0u;
            key.lean = key.add && m_psAddLean && leanDraw(d.constants);
            key.plant = m_psPlants && (d.constants.exactFlags & ExactFlag::Plant) != 0u;
            VkPipeline p = pipeline(key);
            if (!p && key.lean)
            {
                m_error.clear();
                vk.vkDestroyShaderModule(m_device, m_psAddLean, nullptr);
                m_psAddLean = VK_NULL_HANDLE; // from here on ps_add draws them all
                key.lean = false;
                p = pipeline(key);
            }
            m_addLeanDraws += key.lean ? 1u : 0u;
            if (!p && key.add)
            {
                m_error.clear();
                m_addBlend = 0; // from here on the exact shader draws it, as before
                key.add = useAdd(d);
                --m_addDraws;
                p = pipeline(key);
            }
            if (!p)
                return;
            m_chunkDrawn = true;
            if (bytes && !inSpan)
                std::memcpy(static_cast<uint8_t *>(m_ring.mapped) + m_ringUsed, d.vertices, bytes);
            // Only what changed since the last draw of the rendering scope (a game field has thousands of draws).
            if (p != m_boundPipeline)
            {
                vk.vkCmdBindPipeline(m_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
                m_boundPipeline = p;
            }
            const auto bindSet = [&](uint32_t index, VkDescriptorSet set)
            {
                if (m_boundSets[index] == set)
                    return;
                vk.vkCmdBindDescriptorSets(m_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelineLayout, index, 1, &set, 0, nullptr);
                m_boundSets[index] = set;
            };
            const VkTexture *t = d.texture ? static_cast<const VkTexture *>(d.texture) : m_dummy.get();
            t->readEpoch = m_epoch; // b3: a later write of it orders after this draw
            bindSet(0, t->set);
            if (m_exactFrame)
                bindSet(1, m_frameSet);
            if (key.add)
            {
                if (d.pipeline.vu1)
                    bindSet(2, static_cast<const VkVuBuffer *>(d.vu)->set); // before set 3: a new set 2 of the other layout would undo it
                const VkTexture *bounds = d.texture && d.texture->bounds ? static_cast<const VkTexture *>(d.texture->bounds.get()) : m_dummy.get();
                bounds->readEpoch = m_epoch;
                vk.vkCmdBindDescriptorSets(m_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_addLayout, 3, 1, &bounds->set, 0, nullptr);
            }
            vk.vkCmdPushConstants(m_cmd, m_pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                                  sizeof(DrawConstants), &d.constants);
            const VkRect2D scissor{{d.scissor.x0, d.scissor.y0},
                                   {static_cast<uint32_t>(std::max(0, d.scissor.x1 - d.scissor.x0)),
                                    static_cast<uint32_t>(std::max(0, d.scissor.y1 - d.scissor.y0))}};
            const auto cut = [&](const VkRect2D &to)
            {
                if (m_scissorBound && std::memcmp(&to, &m_boundScissor, sizeof(to)) == 0)
                    return;
                vk.vkCmdSetScissor(m_cmd, 0, 1, &to);
                m_boundScissor = to;
                m_scissorBound = true;
            };
            // addbox-1225: the vertices from `first` on, in runs with a scissor each where the draw has them. Only the blended pass takes them: what many short draws cost the exact shader is not known.
            const uint32_t boxes = key.add ? d.boxCount : 0u;
            if (!boxes)
                cut(scissor);
            const auto runs = [&](uint32_t first)
            {
                if (!boxes)
                    vk.vkCmdDraw(m_cmd, d.vertexCount, 1, first, 0);
                for (uint32_t i = 0; i < boxes; ++i)
                {
                    const DrawBox &b = d.boxes[i];
                    cut({{b.scissor.x0, b.scissor.y0}, {static_cast<uint32_t>(std::max(0, b.scissor.x1 - b.scissor.x0)), static_cast<uint32_t>(std::max(0, b.scissor.y1 - b.scissor.y0))}});
                    vk.vkCmdDraw(m_cmd, b.count, 1, first + b.first, 0);
                }
            };
            if (d.pipeline.vu1)
            {
                bindSet(2, static_cast<const VkVuBuffer *>(d.vu)->set);
                // an instanced level B draw (vuInfo bit 10, instances in bits 16-31)
                vk.vkCmdDraw(m_cmd, d.vertexCount, (d.constants.vuInfo & 0x400u) ? d.constants.vuInfo >> 16 : 1u, 0, 0);
            }
            else if (inSpan)
            {
                if (!m_spanBound)
                {
                    const VkDeviceSize offset = 0;
                    vk.vkCmdBindVertexBuffers(m_cmd, 0, 1, &m_span.buffer, &offset);
                    m_spanBound = true;
                    m_ringBound = false;
                }
                ++m_counters.spanDraws;
                const uintptr_t first = (from - reinterpret_cast<uintptr_t>(m_span.mapped)) / sizeof(GpuVertex);
                runs(static_cast<uint32_t>(first));
                return;
            }
            else
            {
                // The ring bound once; each draw starts at its own vertices.
                if (!m_ringBound)
                {
                    const VkDeviceSize offset = 0;
                    vk.vkCmdBindVertexBuffers(m_cmd, 0, 1, &m_ring.buffer, &offset);
                    m_ringBound = true;
                    m_spanBound = false;
                }
                runs(static_cast<uint32_t>(m_ringUsed / sizeof(GpuVertex)));
            }
            m_ringUsed += bytes;
        }

        GpuVertex *VulkanDevice::beginVertices(uint32_t minCount, uint32_t &capacity)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::Vertices); // R0c
            capacity = 0;
            if (m_spanOpen)
                return nullptr; // one at a time
            const VkDeviceSize need = static_cast<VkDeviceSize>(std::max(minCount, 1u)) * sizeof(GpuVertex);
            if (m_span.buffer && m_spanUsed + need > m_span.size && m_spanUsed)
                wantSpan(m_span.size * 2u, kSpanFull); // the picture needs more than one buffer: a submission and maybe a wait each time
            if (m_span.buffer && m_span.size < m_spanWant)
            {
                GpuBuffer old = m_span; // a larger one in its place; the draws recorded from it keep it until they are done
                defer([this, old]() mutable { freeBuffer(old); });
                m_span = {};
                m_spanBound = false;
            }
            if (m_span.buffer && m_spanUsed + need > m_span.size)
            {
                // Full: the buffer goes with a submission (what is recorded draws from it); the next flight's comes back.
                m_site = WaitSite::VertexRing;
                if (!drain())
                    return nullptr;
                if (m_span.buffer && m_spanUsed + need > m_span.size)
                {
                    // Nothing was recorded to go with, or too small: freed once the work recorded so far is done.
                    GpuBuffer old = m_span;
                    defer([this, old]() mutable { freeBuffer(old); });
                    m_span = {};
                }
            }
            if (m_spanSpare.buffer && m_spanSpare.size < m_spanWant)
                freeBuffer(m_spanSpare); // its submission is done
            if (!m_span.buffer && m_spanSpare.buffer && m_spanSpare.size >= need)
            {
                m_span = m_spanSpare;
                m_spanSpare = {};
                m_spanUsed = 0;
            }
            if (!m_span.buffer)
            {
                const VkDeviceSize least = std::max(kSpanSize, need), size = std::max(m_spanWant, least);
                const std::string error = m_error;
                const auto from = std::chrono::steady_clock::now();
                if (!allocBuffer(size, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, false, m_span, m_spanWarm))
                {
                    if (size == least)
                        return nullptr;
                    // No memory for the larger one: the usual size does, from now on.
                    m_error = error;
                    m_span = {};
                    m_spanWant = kSpanSize;
                    m_spanFixed = true;
                    if (!allocBuffer(least, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, false, m_span, m_spanWarm))
                        return nullptr;
                }
                if (m_spanWarm && ++m_spanLate <= 20u)
                    std::fprintf(stderr, "[gs] native submit adapt: a vertex buffer of %.0f MB made in play, %.1f ms\n", double(m_span.size) / 1048576.0,
                                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count());
                ++m_counters.spanBuffers;
                m_spanUsed = 0;
            }
            capacity = static_cast<uint32_t>(std::min<VkDeviceSize>((m_span.size - m_spanUsed) / sizeof(GpuVertex), UINT32_MAX));
            m_spanOpen = m_spanWritten = true;
            m_spanBegin = m_spanUsed;
            m_spanRoom = static_cast<VkDeviceSize>(capacity) * sizeof(GpuVertex);
            ++m_counters.vertexSpans;
            return reinterpret_cast<GpuVertex *>(static_cast<uint8_t *>(m_span.mapped) + m_spanBegin);
        }

        void VulkanDevice::endVertices(uint32_t count)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::Vertices); // R0c
            if (!m_spanOpen)
                return;
            m_spanOpen = false;
            m_spanUsed = m_spanBegin + std::min<VkDeviceSize>(static_cast<VkDeviceSize>(count) * sizeof(GpuVertex), m_spanRoom);
        }

        bool VulkanDevice::growVertices()
        {
            wantSpan(m_span.size * 2u, kSpanMost);
            return true; // also where there was no memory for it: to be asked for twice as much would only fail again
        }

        bool VulkanDevice::endFrame()
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::Scope); // R0c
            if (!m_recording)
                return m_error.empty();
            endRendering(); // submitted with what follows, when the CPU needs it (submit)
            m_recording = false;
            m_frameColor = m_frameDepth = nullptr;
            return m_error.empty();
        }

        bool VulkanDevice::readback(Texture &target, const Rect &area, std::vector<uint8_t> &out)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::Readback); // R0c
            m_op = DeviceCounters::OpReadback;
            if (m_recording)
            {
                m_error = "Vulkan: readback inside a frame";
                return false;
            }
            auto &t = static_cast<VkTexture &>(target);
            const bool depth = t.format == Format::D32F;
            const VkImageAspectFlags aspect = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
            const int32_t x0 = std::clamp<int32_t>(area.x0, 0, static_cast<int32_t>(t.width)),
                          y0 = std::clamp<int32_t>(area.y0, 0, static_cast<int32_t>(t.height));
            const uint32_t w = static_cast<uint32_t>(std::clamp<int32_t>(area.x1, x0, static_cast<int32_t>(t.width)) - x0),
                           h = static_cast<uint32_t>(std::clamp<int32_t>(area.y1, y0, static_cast<int32_t>(t.height)) - y0);
            out.clear();
            if (w == 0 || h == 0)
                return true;
            const size_t bytes = static_cast<size_t>(w) * h * 4;
            if (bytes > m_readback.size)
            {
                // No submission still uses the old one: every read-back waits for its copy.
                freeBuffer(m_readback);
                const VkDeviceSize size = (std::max<VkDeviceSize>(bytes, VkDeviceSize{4} << 20u) + 0xFFFFFu) & ~VkDeviceSize{0xFFFFFu};
                if (!allocBuffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, m_readback))
                    return false;
            }
            GpuBuffer &host = m_readback;
            const bool track = trackBarriers();
            if (!access({{&t, aspect, kRead}}, 0))
                return false;
            // After the frames recorded so far, in the same submission: one GPU round trip.
            const VkImageLayout previous = t.layout;
            if (!track)
                barrier(m_cmd, t, aspect, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkBufferImageCopy copy{};
            copy.imageSubresource = {aspect, 0, 0, 1};
            copy.imageOffset = {x0, y0, 0};
            copy.imageExtent = {w, h, 1};
            vk.vkCmdCopyImageToBuffer(m_cmd, t.image, track ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, host.buffer, 1,
                                      &copy);
            if (track)
                settle({{&t, aspect, kRead}});
            else
                barrier(m_cmd, t, aspect, previous);
            m_site = WaitSite::Readback;
            const bool ok = submit(true);
            if (ok)
            {
                vmaInvalidateAllocation(m_allocator, host.allocation, 0, VK_WHOLE_SIZE);
                out.assign(static_cast<const uint8_t *>(host.mapped), static_cast<const uint8_t *>(host.mapped) + bytes);
            }
            return ok;
        }

        bool VulkanDevice::writeTarget(Texture &target, const Rect &area, uint32_t scale, const void *pixels)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::WriteTarget); // R0c
            m_op = DeviceCounters::OpWriteTarget;
            if (m_recording)
            {
                m_error = "Vulkan: writeTarget inside a frame";
                return false;
            }
            auto &t = static_cast<VkTexture &>(target);
            const int32_t S = static_cast<int32_t>(std::max(scale, 1u));
            if (area.x0 < 0 || area.y0 < 0 || area.x1 > static_cast<int32_t>(t.width) || area.y1 > static_cast<int32_t>(t.height) ||
                area.x1 <= area.x0 || area.y1 <= area.y0 || (area.x1 - area.x0) % S != 0 || (area.y1 - area.y0) % S != 0)
            {
                m_error = "Vulkan: writeTarget outside the target, or not whole pixels at its scale";
                return false;
            }
            const uint32_t W = static_cast<uint32_t>(area.x1 - area.x0), H = static_cast<uint32_t>(area.y1 - area.y0);
            const uint32_t w = W / static_cast<uint32_t>(S), h = H / static_cast<uint32_t>(S);
            const bool depth = t.format == Format::D32F;
            const VkImageAspectFlags aspect = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
            // Up to the scale on the GPU (a nearest blit from a 1x copy) where the format blits, else on the CPU.
            std::unique_ptr<VkTexture> *scratch = nullptr;
            if (S > 1 && w <= kScratchSize && h <= kScratchSize)
            {
                if (t.format == Format::R32U && m_blitR32)
                    scratch = &m_scratchR32;
                else if (t.format == Format::RGBA8 && m_blitRgba8)
                    scratch = &m_scratchRgba8;
            }
            const size_t bytes = static_cast<size_t>(scratch || S == 1 ? w * h : W * H) * 4u;
            if (scratch && !*scratch)
            {
                *scratch = createImage(kScratchSize, kScratchSize, t.format == Format::R32U ? VK_FORMAT_R32_UINT : VK_FORMAT_R8G8B8A8_UNORM,
                                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
                if (!*scratch)
                    return false;
            }
            StageSpan staging;
            if (!stage(bytes, WaitSite::StagingWriteTarget, staging))
                return false;
            if (scratch || S == 1)
                std::memcpy(staging.mapped, pixels, bytes);
            else
            {
                const uint32_t *src = static_cast<const uint32_t *>(pixels);
                uint32_t *out = reinterpret_cast<uint32_t *>(staging.mapped);
                for (uint32_t y = 0; y < H; ++y)
                    for (uint32_t x = 0; x < W; ++x)
                        out[static_cast<size_t>(y) * W + x] = src[static_cast<size_t>(y / S) * w + x / S];
            }
            flushStage(staging, bytes);
            // In m_cmd, after the frames recorded before it and before those after it.
            const bool track = trackBarriers();
            const VkImageLayout dst = track ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            if (scratch)
            {
                VkTexture &small = **scratch;
                if (!access({{&small, VK_IMAGE_ASPECT_COLOR_BIT, kWrite}}, 0))
                    return false;
                const VkImageLayout previous = t.layout;
                if (!track)
                    barrier(m_cmd, small, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                VkBufferImageCopy copy{};
                copy.bufferOffset = staging.offset;
                copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                copy.imageExtent = {w, h, 1};
                vk.vkCmdCopyBufferToImage(m_cmd, staging.buffer, small.image, dst, 1, &copy);
                if (track)
                {
                    // The blit reads what the copy wrote: always a barrier (with the target's layout change if any).
                    if (!access({{&small, VK_IMAGE_ASPECT_COLOR_BIT, kRead}, {&t, aspect, kWrite}}, 0))
                        return false;
                }
                else
                {
                    barrier(m_cmd, small, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                    barrier(m_cmd, t, aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                }
                VkImageBlit b{};
                b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                b.srcOffsets[1] = {static_cast<int32_t>(w), static_cast<int32_t>(h), 1};
                b.dstSubresource = {aspect, 0, 0, 1};
                b.dstOffsets[0] = {area.x0, area.y0, 0};
                b.dstOffsets[1] = {area.x1, area.y1, 1};
                vk.vkCmdBlitImage(m_cmd, small.image, track ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t.image, dst, 1, &b,
                                  VK_FILTER_NEAREST);
                if (track)
                    settle({{&t, aspect, kWrite}});
                else
                    barrier(m_cmd, t, aspect, previous);
            }
            else
            {
                if (!access({{&t, aspect, kWrite}}, 0))
                    return false;
                const VkImageLayout previous = t.layout;
                if (!track)
                    barrier(m_cmd, t, aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                VkBufferImageCopy copy{};
                copy.bufferOffset = staging.offset;
                copy.imageSubresource = {aspect, 0, 0, 1};
                copy.imageOffset = {area.x0, area.y0, 0};
                copy.imageExtent = {W, H, 1};
                vk.vkCmdCopyBufferToImage(m_cmd, staging.buffer, t.image, dst, 1, &copy);
                if (track)
                    settle({{&t, aspect, kWrite}});
                else
                    barrier(m_cmd, t, aspect, previous);
            }
            return true;
        }

        bool VulkanDevice::copyTargetToTexture(Texture &texture, const Rect &area, Texture &target, int32_t x, int32_t y, uint32_t scale,
                                               const TargetTexels &how)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::Copy); // R0c
            m_op = DeviceCounters::OpCopy;
            if (m_recording)
            {
                m_error = "Vulkan: copyTargetToTexture inside a frame";
                return false;
            }
            auto &t = static_cast<VkTexture &>(texture);
            auto &src = static_cast<VkTexture &>(target);
            const int32_t S = static_cast<int32_t>(std::max(scale, 1u));
            const int32_t w = area.x1 - area.x0, h = area.y1 - area.y0;
            if (!m_texelsPipeline || src.format != Format::R32U || area.x0 < 0 || area.y0 < 0 || w <= 0 || h <= 0 ||
                area.x1 > static_cast<int32_t>(t.width) || area.y1 > static_cast<int32_t>(t.height) || x < 0 || y < 0 ||
                x + w * S > static_cast<int32_t>(src.width) || y + h * S > static_cast<int32_t>(src.height))
            {
                m_error = "Vulkan: copyTargetToTexture without exact mode, or outside the texture or the target";
                return false;
            }
            if (m_texelsSets == kTexelsSets && (m_site = WaitSite::TexelsSets, !drain())) // the pool is reset when the submission is done
                return false;
            VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            ai.descriptorPool = m_texelsPool;
            ai.descriptorSetCount = 1;
            ai.pSetLayouts = &m_texelsSetLayout;
            VkDescriptorSet set = VK_NULL_HANDLE;
            VkResult r = vk.vkAllocateDescriptorSets(m_device, &ai, &set);
            if (r != VK_SUCCESS)
                return fail("vkAllocateDescriptorSets (texels)", r);
            ++m_texelsSets;
            const VkDescriptorImageInfo images[2] = {{VK_NULL_HANDLE, src.view, VK_IMAGE_LAYOUT_GENERAL},
                                                     {VK_NULL_HANDLE, t.view, VK_IMAGE_LAYOUT_GENERAL}};
            VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            wr.dstSet = set;
            wr.descriptorCount = 2;
            wr.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            wr.pImageInfo = images;
            vk.vkUpdateDescriptorSets(m_device, 1, &wr, 0, nullptr);
            const bool track = trackBarriers();
            if (!access({{&src, VK_IMAGE_ASPECT_COLOR_BIT, kRead}, {&t, VK_IMAGE_ASPECT_COLOR_BIT, kWrite}}, 0)) // after the frames that drew the target
                return false;
            const VkImageLayout targetLayout = src.layout;
            if (!track)
            {
                barrier(m_cmd, src, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
                barrier(m_cmd, t, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            }
            TexelsConstants k{};
            k.origin[0] = x;
            k.origin[1] = y;
            k.size[0] = static_cast<uint32_t>(w);
            k.size[1] = static_cast<uint32_t>(h);
            k.dest[0] = area.x0;
            k.dest[1] = area.y0;
            k.scale = static_cast<uint32_t>(S);
            k.mode = how.mode;
            k.texa = how.ta0 | (how.ta1 << 8) | (how.aem ? 0x10000u : 0u);
            const bool mean = how.mean && m_texelsMeanPipeline && S % 2 == 0; // an even scale only (no centre sample there)
            vk.vkCmdBindPipeline(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, mean ? m_texelsMeanPipeline : m_texelsPipeline);
            vk.vkCmdBindDescriptorSets(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_texelsLayout, 0, 1, &set, 0, nullptr);
            vk.vkCmdPushConstants(m_cmd, m_texelsLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(k), &k);
            vk.vkCmdDispatch(m_cmd, (static_cast<uint32_t>(w) + 7u) / 8u, (static_cast<uint32_t>(h) + 7u) / 8u, 1);
            if (track)
            {
                settle({{&src, VK_IMAGE_ASPECT_COLOR_BIT, kRead}, {&t, VK_IMAGE_ASPECT_COLOR_BIT, kWrite}});
                return true;
            }
            barrier(m_cmd, t, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            barrier(m_cmd, src, VK_IMAGE_ASPECT_COLOR_BIT, targetLayout);
            return true;
        }

        bool VulkanDevice::clearTarget(Texture &target, uint32_t value)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::Copy); // R0c
            auto &t = static_cast<VkTexture &>(target);
            if (m_recording || t.format != Format::R32U)
                return false;
            m_op = DeviceCounters::OpWriteTarget;
            const bool track = trackBarriers();
            if (!access({{&t, VK_IMAGE_ASPECT_COLOR_BIT, kWrite}}, 0)) // after the target's draws
                return false;
            const VkImageLayout layout = t.layout;
            if (!track)
                barrier(m_cmd, t, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            VkClearColorValue v{};
            for (uint32_t &c : v.uint32)
                c = value;
            const VkImageSubresourceRange whole{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vk.vkCmdClearColorImage(m_cmd, t.image, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &whole);
            if (track)
                settle({{&t, VK_IMAGE_ASPECT_COLOR_BIT, kWrite}});
            else
                barrier(m_cmd, t, VK_IMAGE_ASPECT_COLOR_BIT, layout);
            return true;
        }

        bool VulkanDevice::copyTarget(Texture &to, Texture &from, const Rect *areas, uint32_t count)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::Copy); // R0c
            m_op = DeviceCounters::OpCopy;
            if (m_recording)
            {
                m_error = "Vulkan: copyTarget inside a frame";
                return false;
            }
            auto &dst = static_cast<VkTexture &>(to);
            auto &src = static_cast<VkTexture &>(from);
            constexpr uint32_t kMost = 64u;
            VkImageCopy regions[kMost];
            bool ok = &dst != &src && dst.format == Format::R32U && src.format == Format::R32U && count > 0u && count <= kMost;
            const int32_t w = static_cast<int32_t>(std::min(dst.width, src.width)), h = static_cast<int32_t>(std::min(dst.height, src.height));
            for (uint32_t i = 0; ok && i < count; ++i)
            {
                const Rect &a = areas[i];
                ok = a.x0 >= 0 && a.y0 >= 0 && a.x1 > a.x0 && a.y1 > a.y0 && a.x1 <= w && a.y1 <= h;
                VkImageCopy &c = regions[i];
                c = VkImageCopy{};
                c.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                c.dstSubresource = c.srcSubresource;
                c.srcOffset = {a.x0, a.y0, 0};
                c.dstOffset = c.srcOffset;
                c.extent = {static_cast<uint32_t>(a.x1 - a.x0), static_cast<uint32_t>(a.y1 - a.y0), 1u};
            }
            if (!ok)
            {
                m_error = "Vulkan: copyTarget without exact mode, or outside a target";
                return false;
            }
            const bool track = trackBarriers();
            if (!access({{&src, VK_IMAGE_ASPECT_COLOR_BIT, kRead}, {&dst, VK_IMAGE_ASPECT_COLOR_BIT, kWrite}}, 0)) // after the target's draws and load
                return false;
            const VkImageLayout srcLayout = src.layout, dstLayout = dst.layout;
            if (!track)
            {
                barrier(m_cmd, src, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
                barrier(m_cmd, dst, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            }
            vk.vkCmdCopyImage(m_cmd, src.image, VK_IMAGE_LAYOUT_GENERAL, dst.image, VK_IMAGE_LAYOUT_GENERAL, count, regions);
            if (track)
            {
                settle({{&src, VK_IMAGE_ASPECT_COLOR_BIT, kRead}, {&dst, VK_IMAGE_ASPECT_COLOR_BIT, kWrite}});
                return true;
            }
            barrier(m_cmd, dst, VK_IMAGE_ASPECT_COLOR_BIT, dstLayout);
            barrier(m_cmd, src, VK_IMAGE_ASPECT_COLOR_BIT, srcLayout);
            return true;
        }

        bool VulkanDevice::gsMemoryBuffer()
        {
            if (m_gsMemory.buffer)
                return true;
            VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bci.size = kGsMemoryBytes;
            bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            VmaAllocationCreateInfo aci{};
            aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
            VkResult r = vmaCreateBuffer(m_allocator, &bci, &aci, &m_gsMemory.buffer, &m_gsMemory.allocation, nullptr);
            if (r != VK_SUCCESS)
            {
                m_gsMemory = GpuBuffer{};
                return fail("vmaCreateBuffer (GS memory)", r);
            }
            m_gsMemory.size = kGsMemoryBytes;
            if (!access({}, kWrite)) // zeros first, as GSMemory starts
                return false;
            vk.vkCmdFillBuffer(m_cmd, m_gsMemory.buffer, 0, VK_WHOLE_SIZE, 0u);
            return true;
        }

        bool VulkanDevice::gsMemoryWrite(const GsMemoryRange *ranges, size_t count)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::GsWrite); // R0c
            m_op = DeviceCounters::OpGsWrite;
            if (m_recording)
            {
                m_error = "Vulkan: gsMemoryWrite inside a frame";
                return false;
            }
            if (!gsMemorySupported())
            {
                m_error = "Vulkan: no GS memory on the GPU";
                return false;
            }
            if (!gsMemoryBuffer())
                return false;
            size_t bytes = 0;
            for (size_t i = 0; i < count; ++i)
            {
                if (ranges[i].offset > kGsMemoryBufferBytes || ranges[i].bytes > kGsMemoryBufferBytes - ranges[i].offset || !ranges[i].host)
                {
                    m_error = "Vulkan: gsMemoryWrite outside GS memory";
                    return false;
                }
                bytes += ranges[i].bytes;
            }
            if (bytes == 0)
                return true;
            if (batchDecodes())
            {
                // b3b: CLUT entries (to the ring) and copies into GS memory proper wait in the batch; a copy into GS
                // memory proper after a pending decode, or onto a pending copy's bytes, records the batch first.
                const bool palette = count == 1 && ranges[0].offset == kGsMemoryPalette && ranges[0].bytes <= kGsMemoryPaletteBytes;
                bool proper = !palette, overlap = false;
                for (size_t i = 0; proper && i < count; ++i)
                {
                    const uint64_t from = ranges[i].offset, to = from + ranges[i].bytes;
                    proper = to <= kGsMemoryPalette;
                    for (const PendingCopy &c : m_pendingCopies)
                        overlap = overlap || (c.region.dstOffset < to && from < c.region.dstOffset + c.region.size);
                }
                if (palette || proper)
                {
                    if ((palette ? m_paletteUsed == kPaletteSlots : !m_pendingDecodes.empty() || overlap) && !flushPending())
                        return false;
                    StageSpan staging;
                    if (!stage(bytes, WaitSite::StagingGsWrite, staging)) // may submit: the batch so far goes with it
                        return false;
                    const uint32_t slot = kPaletteRing + m_paletteNext * kGsMemoryPaletteBytes;
                    VkDeviceSize at = 0;
                    for (size_t i = 0; i < count; ++i)
                    {
                        if (!ranges[i].bytes)
                            continue;
                        std::memcpy(staging.mapped + at, ranges[i].host, ranges[i].bytes);
                        m_pendingCopies.push_back({staging.buffer, {staging.offset + at, palette ? slot : ranges[i].offset, ranges[i].bytes}});
                        at += ranges[i].bytes;
                    }
                    flushStage(staging, bytes);
                    if (palette)
                    {
                        m_paletteAt = slot;
                        m_paletteNext = (m_paletteNext + 1u) % kPaletteSlots;
                        ++m_paletteUsed;
                    }
                    ++m_counters.deviceOps;
                    ++m_counters.opsBy[m_op];
                    return true;
                }
            }
            StageSpan staging;
            if (!stage(bytes, WaitSite::StagingGsWrite, staging))
                return false;
            std::vector<VkBufferCopy> copies;
            copies.reserve(count);
            VkDeviceSize at = 0;
            for (size_t i = 0; i < count; ++i)
            {
                if (!ranges[i].bytes)
                    continue;
                std::memcpy(staging.mapped + at, ranges[i].host, ranges[i].bytes);
                copies.push_back({staging.offset + at, ranges[i].offset, ranges[i].bytes});
                at += ranges[i].bytes;
            }
            flushStage(staging, bytes);
            GsSpan span; // b8
            for (const VkBufferCopy &c : copies)
                span.bytes(c.dstOffset, c.size);
            if (!access({}, nullptr, &span))
                return false;
            vk.vkCmdCopyBuffer(m_cmd, staging.buffer, m_gsMemory.buffer, static_cast<uint32_t>(copies.size()), copies.data());
            return true;
        }

        bool VulkanDevice::gsMemoryRead(const GsMemoryRange *ranges, size_t count)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::GsRead); // R0c
            m_op = DeviceCounters::OpGsRead;
            if (m_recording)
            {
                m_error = "Vulkan: gsMemoryRead inside a frame";
                return false;
            }
            if (!gsMemorySupported())
            {
                m_error = "Vulkan: no GS memory on the GPU";
                return false;
            }
            if (!gsMemoryBuffer())
                return false;
            size_t bytes = 0;
            for (size_t i = 0; i < count; ++i)
            {
                if (ranges[i].offset > kGsMemoryBufferBytes || ranges[i].bytes > kGsMemoryBufferBytes - ranges[i].offset || !ranges[i].host)
                {
                    m_error = "Vulkan: gsMemoryRead outside GS memory";
                    return false;
                }
                bytes += ranges[i].bytes;
            }
            if (bytes == 0)
                return true;
            if (bytes > m_readback.size)
            {
                freeBuffer(m_readback); // no submission still uses it: every read-back waits for its copy
                const VkDeviceSize size = (std::max<VkDeviceSize>(bytes, VkDeviceSize{4} << 20u) + 0xFFFFFu) & ~VkDeviceSize{0xFFFFFu};
                if (!allocBuffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, m_readback))
                    return false;
            }
            std::vector<VkBufferCopy> copies;
            copies.reserve(count);
            VkDeviceSize at = 0;
            for (size_t i = 0; i < count; ++i)
                if (ranges[i].bytes)
                {
                    copies.push_back({ranges[i].offset, at, ranges[i].bytes});
                    at += ranges[i].bytes;
                }
            GsSpan span; // b8
            for (const VkBufferCopy &c : copies)
                span.bytes(c.srcOffset, c.size);
            if (!access({}, &span, nullptr))
                return false;
            vk.vkCmdCopyBuffer(m_cmd, m_gsMemory.buffer, m_readback.buffer, static_cast<uint32_t>(copies.size()), copies.data());
            if ((m_site = WaitSite::GsMemoryRead, !submit(true)))
                return false;
            vmaInvalidateAllocation(m_allocator, m_readback.allocation, 0, VK_WHOLE_SIZE);
            at = 0;
            for (size_t i = 0; i < count; ++i)
                if (ranges[i].bytes)
                {
                    std::memcpy(ranges[i].host, static_cast<const uint8_t *>(m_readback.mapped) + at, ranges[i].bytes);
                    at += ranges[i].bytes;
                }
            return true;
        }

        bool VulkanDevice::gsMemoryOp(const GsMemoryOp &op)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::GsOp); // R0c
            if (m_recording)
            {
                m_error = "Vulkan: gsMemoryOp inside a frame";
                return false;
            }
            if (!gsMemorySupported() || (!op.image && op.kind != GsMemoryOp::Merge) || op.kind > GsMemoryOp::Merge)
            {
                m_error = "Vulkan: no GS memory on the GPU, or no image";
                return false;
            }
            if (op.kind == GsMemoryOp::Merge)
                return gsMemoryMerge(op.constants);
            m_op = op.kind == GsMemoryOp::Store ? DeviceCounters::OpStore
                   : op.kind == GsMemoryOp::Load ? DeviceCounters::OpLoad
                                                 : DeviceCounters::OpDecode;
            auto &image = static_cast<VkTexture &>(*op.image);
            const GsMemoryConstants &k = op.constants;
            const uint64_t S = std::max(k.scale, 1u);
            const bool decode = op.kind == GsMemoryOp::Decode;
            if (k.size[0] == 0 || k.size[1] == 0)
                return true;
            if (decode ? (image.format != Format::RGBA8 || uint64_t{k.origin[0]} + k.size[0] > image.width ||
                          uint64_t{k.origin[1]} + k.size[1] > image.height)
                       : (image.format != Format::R32U || (uint64_t{k.origin[0]} + k.size[0]) * S > image.width ||
                          uint64_t{std::min(k.origin[1] + uint64_t{k.size[1]}, uint64_t{k.height})} * S > image.height))
            {
                m_error = "Vulkan: gsMemoryOp outside its image, or the wrong image format";
                return false;
            }
            if (!gsMemoryBuffer())
                return false;
            VkDescriptorSet set = VK_NULL_HANDLE;
            if (keepGsMemorySets())
            {
                if (!(set = keptGsMemorySet(&image)))
                    return false;
            }
            else
            {
                if (m_gsMemorySets == kGsMemorySets && (m_site = WaitSite::GsMemorySets, !drain())) // the pool is reset when the submission is done
                    return false;
                VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                ai.descriptorPool = m_gsMemoryPool;
                ai.descriptorSetCount = 1;
                ai.pSetLayouts = &m_gsMemorySetLayout;
                VkResult r = vk.vkAllocateDescriptorSets(m_device, &ai, &set);
                if (r != VK_SUCCESS)
                    return fail("vkAllocateDescriptorSets (GS memory)", r);
                ++m_gsMemorySets;
                const VkDescriptorBufferInfo bi{m_gsMemory.buffer, 0, VK_WHOLE_SIZE};
                const VkDescriptorImageInfo ii{VK_NULL_HANDLE, image.view, VK_IMAGE_LAYOUT_GENERAL};
                VkWriteDescriptorSet wr[2]{{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
                wr[0].dstSet = set;
                wr[0].dstBinding = 0;
                wr[0].descriptorCount = 1;
                wr[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                wr[0].pBufferInfo = &bi;
                wr[1].dstSet = set;
                wr[1].dstBinding = 1;
                wr[1].descriptorCount = 1;
                wr[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                wr[1].pImageInfo = &ii;
                vk.vkUpdateDescriptorSets(m_device, 2, wr, 0, nullptr);
            }
            if (decode && batchDecodes())
            {
                PendingDecode d{&image, set, k};
                if (d.k.palette == kGsMemoryPalette)
                    d.k.palette = m_paletteAt; // b3b: the ring slot of the CLUT entries written last
                m_pendingDecodes.push_back(d);
                ++m_counters.deviceOps;
                ++m_counters.opsBy[m_op];
                return true;
            }
            const bool track = trackBarriers();
            // Decode: GS memory into a texture; Store: a target into GS memory; Load: GS memory into a target (taken
            // as a read too: its pixels outside the written ones stay).
            const uint32_t imageHow = decode ? kWrite : op.kind == GsMemoryOp::Store ? kRead : kRead | kWrite;
            // b8: Store and Load touch only the pass's pages (gs_memory.hlsl's targetPixel; a target starts on a page;
            // a CT24/Z24 store reads its words too); Decode reads anywhere (its texture and CLUT entries).
            static const GsSpan whole = GsSpan::whole();
            GsSpan pages;
            pages.pages(k.pages);
            const GsSpan *span = decode || (k.block & 31u) ? &whole : &pages; // a base inside a page: its words reach the next
            const GsSpan *gsRead = span, *gsWrite = op.kind == GsMemoryOp::Store ? span : nullptr;
            if (!access({{&image, VK_IMAGE_ASPECT_COLOR_BIT, imageHow}}, gsRead, gsWrite)) // after what is recorded so far
                return false;
            const VkImageLayout previous = image.layout;
            if (!track)
                barrier(m_cmd, image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            vk.vkCmdBindPipeline(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gsMemoryPipeline(op.kind, k.flags));
            vk.vkCmdBindDescriptorSets(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_gsMemoryLayout, 0, 1, &set, 0, nullptr);
            vk.vkCmdPushConstants(m_cmd, m_gsMemoryLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(k), &k);
            vk.vkCmdDispatch(m_cmd, (k.size[0] + 7u) / 8u, (k.size[1] + 7u) / 8u, 1);
            if (track)
            {
                settle({{&image, VK_IMAGE_ASPECT_COLOR_BIT, imageHow}});
                return true;
            }
            barrier(m_cmd, image, VK_IMAGE_ASPECT_COLOR_BIT,
                    decode ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : (previous == VK_IMAGE_LAYOUT_UNDEFINED ? VK_IMAGE_LAYOUT_GENERAL : previous));
            return true;
        }

        bool VulkanDevice::gsMemoryMerge(const GsMemoryConstants &k)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::GsMerge); // R0c
            m_op = DeviceCounters::OpMerge;
            if (k.size[0] == 0 || k.size[1] == 0)
                return true;
            if (k.size[0] > 2048u || k.size[1] > kGsMemoryMergePages)
            {
                m_error = "Vulkan: gsMemoryOp Merge with more than its slots";
                return false;
            }
            if (!gsMemoryBuffer())
                return false;
            VkDescriptorSet set = VK_NULL_HANDLE;
            if (keepGsMemorySets())
            {
                if (!(set = keptGsMemorySet(nullptr)))
                    return false;
            }
            else
            {
                if (m_gsMemorySets == kGsMemorySets && (m_site = WaitSite::GsMemoryMergeSets, !drain()))
                    return false;
                VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                ai.descriptorPool = m_gsMemoryPool;
                ai.descriptorSetCount = 1;
                ai.pSetLayouts = &m_gsMemorySetLayout;
                const VkResult r = vk.vkAllocateDescriptorSets(m_device, &ai, &set);
                if (r != VK_SUCCESS)
                    return fail("vkAllocateDescriptorSets (GS memory merge)", r);
                ++m_gsMemorySets;
                const VkDescriptorBufferInfo bi{m_gsMemory.buffer, 0, VK_WHOLE_SIZE};
                VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                wr.dstSet = set;
                wr.dstBinding = 0;
                wr.descriptorCount = 1;
                wr.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                wr.pBufferInfo = &bi;
                vk.vkUpdateDescriptorSets(m_device, 1, &wr, 0, nullptr);
            }
            // b8: reads its slots (words and masks), writes (and reads) the pages they go to (gs_memory_merge.hlsl).
            GsSpan slots, pages;
            slots.bytes(kGsMemoryMerge, uint64_t{std::min(k.size[1], kGsMemoryMergePages)} * kGsMemoryMergeSlotBytes);
            for (uint32_t s = 0; s < k.size[1] && s < kGsMemoryMergePages; ++s)
                pages.page((k.pages[s >> 1] >> ((s & 1u) * 16u)) & 511u);
            slots.add(pages);
            if (!access({}, &slots, &pages)) // after the slot copies and the earlier passes on those pages
                return false;
            vk.vkCmdBindPipeline(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_gsMemoryPipelines[GsMemoryOp::Merge]);
            vk.vkCmdBindDescriptorSets(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_gsMemoryLayout, 0, 1, &set, 0, nullptr);
            vk.vkCmdPushConstants(m_cmd, m_gsMemoryLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(k), &k);
            vk.vkCmdDispatch(m_cmd, (k.size[0] + 7u) / 8u, (k.size[1] + 7u) / 8u, 1);
            return true;
        }

        // ---- Presenting on the host window (DeviceOptions::present, n3 S4) ----

        bool VulkanDevice::attachPresent(const PresentWindow &window)
        {
            if (!m_presentEnabled)
            {
                m_error = "Vulkan: presenting is off (DeviceOptions::present, or the driver lacks the surface extensions)";
                return false;
            }
            if (m_surface)
            {
                m_a4kReattach = true; // PS2X_MOVIE_UPSCALE: not the game's end
                detachPresent();
                m_a4kReattach = false;
            }
            VkResult r = VK_ERROR_EXTENSION_NOT_PRESENT;
#ifdef _WIN32
            if (window.kind == PresentWindow::Kind::Win32 && window.window && m_createWin32Surface)
            {
                Win32SurfaceCreateInfo ci{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR, nullptr, 0, GetModuleHandleW(nullptr),
                                          reinterpret_cast<void *>(static_cast<uintptr_t>(window.window))};
                r = m_createWin32Surface(m_instance, &ci, nullptr, &m_surface);
            }
#elif defined(__APPLE__)
            if (window.kind == PresentWindow::Kind::Metal && window.window && m_createMetalSurface)
            {
                MetalSurfaceCreateInfo ci{kMetalSurfaceCreateInfo, nullptr, 0,
                                          reinterpret_cast<const void *>(static_cast<uintptr_t>(window.window))};
                r = m_createMetalSurface(m_instance, &ci, nullptr, &m_surface);
            }
#else
            if (window.kind == PresentWindow::Kind::X11 && window.window && window.display && m_createXlibSurface)
            {
                XlibSurfaceCreateInfo ci{VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR, nullptr, 0,
                                         reinterpret_cast<void *>(static_cast<uintptr_t>(window.display)),
                                         static_cast<unsigned long>(window.window)};
                r = m_createXlibSurface(m_instance, &ci, nullptr, &m_surface);
            }
#endif
            if (r != VK_SUCCESS)
            {
                m_surface = VK_NULL_HANDLE;
                if (r == VK_ERROR_EXTENSION_NOT_PRESENT)
                {
                    m_error = "Vulkan: no surface for this kind of window (Win32, X11 or Metal only)";
                    return false;
                }
                return fail("vkCreate*SurfaceKHR", r);
            }
            VkBool32 supported = VK_FALSE;
            r = vk.vkGetPhysicalDeviceSurfaceSupportKHR(m_physical, m_queueFamily, m_surface, &supported);
            if (r != VK_SUCCESS || !supported)
            {
                vk.vkDestroySurfaceKHR(m_instance, m_surface, nullptr);
                m_surface = VK_NULL_HANDLE;
                if (r != VK_SUCCESS)
                    return fail("vkGetPhysicalDeviceSurfaceSupportKHR", r);
                m_error = "Vulkan: the GPU's graphics queue cannot present on this window";
                return false;
            }
            // The frame is blitted with linear filtering (raylib's TEXTURE_FILTER_BILINEAR), nearest where RGBA8 lacks it.
            VkFormatProperties rgba{};
            vk.vkGetPhysicalDeviceFormatProperties(m_physical, VK_FORMAT_R8G8B8A8_UNORM, &rgba);
            if (!(rgba.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT))
            {
                vk.vkDestroySurfaceKHR(m_instance, m_surface, nullptr);
                m_surface = VK_NULL_HANDLE;
                m_error = "Vulkan: RGBA8 images cannot be blitted on this GPU";
                return false;
            }
            m_linearBlit = (rgba.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
            if (!presentObjects())
            {
                detachPresent();
                return false;
            }
            m_swapDirty = true;
            return true;
        }

        bool VulkanDevice::presentObjects()
        {
            VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            pci.queueFamilyIndex = m_queueFamily;
            VkResult r = vk.vkCreateCommandPool(m_device, &pci, nullptr, &m_presentPool);
            m_a4kWindow = true; // PS2X_MOVIE_UPSCALE: this device presents (its exit line)
            if (r != VK_SUCCESS)
                return fail("vkCreateCommandPool (present)", r);
            for (PresentSlot &slot : m_slots)
            {
                VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
                cai.commandPool = m_presentPool;
                cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                cai.commandBufferCount = 1;
                if ((r = vk.vkAllocateCommandBuffers(m_device, &cai, &slot.cmd)) != VK_SUCCESS)
                    return fail("vkAllocateCommandBuffers (present)", r);
                VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
                if ((r = vk.vkCreateFence(m_device, &fci, nullptr, &slot.fence)) != VK_SUCCESS)
                    return fail("vkCreateFence (present)", r);
                VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
                if ((r = vk.vkCreateSemaphore(m_device, &sci, nullptr, &slot.acquired)) != VK_SUCCESS)
                    return fail("vkCreateSemaphore (present)", r);
                slot.submitted = false;
            }
            m_slot = 0;
            {
                const char *v = std::getenv("PS2X_NATIVE_PRESENT_SLOTS");
                const long n = v && *v ? std::strtol(v, nullptr, 10) : 2;
                m_slotCount = static_cast<uint32_t>(std::clamp<long>(n, 2, static_cast<long>(kMaxSlots)));
                if (m_slotCount != 2)
                    std::fprintf(stderr, "[gs] native: %u present slots (PS2X_NATIVE_PRESENT_SLOTS)\n", m_slotCount);
            }
            return true;
        }

        void VulkanDevice::destroySwapchain()
        {
            // Called with the device idle (createSwapchain, detachPresent): no submission uses the image views.
            for (VkImageView view : m_swapViews)
                if (view)
                    vk.vkDestroyImageView(m_device, view, nullptr);
            m_swapViews.clear();
            if (m_swapchain)
                vk.vkDestroySwapchainKHR(m_device, m_swapchain, nullptr);
            m_swapchain = VK_NULL_HANDLE;
            m_swapImages.clear();
        }

        void VulkanDevice::retireSwapchain()
        {
            // keepSwapchain: the current swapchain (already handed over as oldSwapchain, or failed to be) is kept with
            // its views and semaphores until both slots have waited twice; the new one gets its own semaphores.
            if (!m_swapchain)
                return;
            RetiredSwapchain old;
            old.swapchain = m_swapchain;
            old.views = std::move(m_swapViews);
            old.renderDone = std::move(m_renderDone);
            old.until = m_slotWaits + 2u * static_cast<uint64_t>(m_slotCount);
            m_swapRetired.push_back(std::move(old));
            ++m_presentStats.retired;
            m_swapchain = VK_NULL_HANDLE;
            m_swapViews.clear();
            m_renderDone.clear();
            m_swapImages.clear();
            if (m_swapRetired.size() > 8)
            {
                // Bounded: presents that never reach a slot wait (minimized, failing) would keep them all.
                vk.vkDeviceWaitIdle(m_device);
                retireSwapchains(true);
            }
        }

        void VulkanDevice::retireSwapchains(bool all)
        {
            // all: the device is idle (detachPresent, or the bounded list above).
            for (size_t i = 0; i < m_swapRetired.size();)
            {
                RetiredSwapchain &old = m_swapRetired[i];
                if (!all && m_slotWaits < old.until)
                {
                    ++i;
                    continue;
                }
                // Vulkan allows this while the show thread presents the new swapchain, but an overlay inside that present call may still walk its
                // list of swapchains: wait for a moment without a present (the next slot wait tries again; never a wait here).
                std::unique_lock<std::mutex> lk(m_queueMu, std::defer_lock);
                if (!all && !lk.try_lock())
                    return;
                for (VkImageView view : old.views)
                    if (view)
                        vk.vkDestroyImageView(m_device, view, nullptr);
                for (VkSemaphore s : old.renderDone)
                    vk.vkDestroySemaphore(m_device, s, nullptr);
                if (old.swapchain)
                    vk.vkDestroySwapchainKHR(m_device, old.swapchain, nullptr);
                m_swapRetired.erase(m_swapRetired.begin() + static_cast<std::ptrdiff_t>(i));
            }
        }

        void VulkanDevice::detachPresent()
        {
            if (!m_device || (!m_surface && !m_presentPool))
                return;
            stopShowThread();
            const bool idle = vk.vkDeviceWaitIdle(m_device) == VK_SUCCESS;
            if (!m_a4kReattach)
                a4kExitLine("window detach", idle); // PS2X_MOVIE_UPSCALE: the game's end or a new window (the process may not destroy the device)
            retireSwapchains(true);
            destroyAcqSems();
            if (m_showLogged)
            {
                const ShowThreadStats &t = m_show.stats;
                std::fprintf(stderr,
                             "[gs] native show thread: %llu shows posted, %llu presented (%.2f ms per present, %.2f of it CPU, longest %.1f ms), paced %.1f ms "
                             "(late %.1f ms); %llu acquired ahead (%llu not ready), %llu out of date, %llu suboptimal, %llu failures; GS thread: %llu queue cap waits (%.1f ms), %llu timeouts, %llu skipped, %llu most waiting, %llu in-betweens skipped at the cap, %llu ready waits "
                             "(%.1f ms), %llu in-betweens skipped, queue mutex %llu waits (%.1f ms), vkQueueSubmit %.3f ms mean over %llu (longest %.2f ms); %llu stops, %llu fallbacks\n",
                             static_cast<unsigned long long>(t.posted.load()), static_cast<unsigned long long>(t.presents.load()),
                             t.presents.load() ? t.wallMicros.load() / 1000.0 / static_cast<double>(t.presents.load()) : 0.0,
                             t.presents.load() ? t.cpuMicros.load() / 1000.0 / static_cast<double>(t.presents.load()) : 0.0, t.maxWallMicros.load() / 1000.0,
                             t.paceMicros.load() / 1000.0, t.lateMicros.load() / 1000.0, static_cast<unsigned long long>(t.acquires.load()),
                             static_cast<unsigned long long>(t.acquireLater.load()), static_cast<unsigned long long>(t.outOfDate.load()),
                             static_cast<unsigned long long>(t.suboptimal.load()), static_cast<unsigned long long>(t.failures.load()),
                             static_cast<unsigned long long>(t.roomWaits.load()), t.roomWaitMicros.load() / 1000.0,
                             static_cast<unsigned long long>(t.roomTimeouts.load()), static_cast<unsigned long long>(t.roomSkips.load()),
                             static_cast<unsigned long long>(t.realMax.load()), static_cast<unsigned long long>(t.betweenSkips.load()),
                             static_cast<unsigned long long>(t.readyWaits.load()), t.readyWaitMicros.load() / 1000.0,
                             static_cast<unsigned long long>(m_showCounters.dropped), static_cast<unsigned long long>(m_showCounters.queueLockWaits),
                             m_showCounters.queueLockMicros / 1000.0,
                             m_showCounters.submitCalls ? m_showCounters.submitMicros / 1000.0 / static_cast<double>(m_showCounters.submitCalls) : 0.0,
                             static_cast<unsigned long long>(m_showCounters.submitCalls), m_showCounters.submitMaxMicros / 1000.0,
                             static_cast<unsigned long long>(m_showCounters.stops), static_cast<unsigned long long>(m_showCounters.fallbacks));
                if (m_betweenPace.decided)
                    std::fprintf(stderr, "[gs] in-between pacing: %llu in-betweens paced, %.1f ms total wait, %llu posted at once (no spare GS time); hold CPU %.1f ms (PS2X_PACE_LITE %s)\n",
                                 static_cast<unsigned long long>(m_betweenPace.paced), m_betweenPace.waitMs,
                                 static_cast<unsigned long long>(m_betweenPace.noRoom), m_betweenPace.holdCpuMs, paceLiteOn() ? "on" : "off");
                {
                    const LiteStamps &l = m_lite;
                    const auto mean = [](double v, uint64_t n) { return n ? v / static_cast<double>(n) : 0.0; };
                    std::fprintf(stderr, "[gs] pace-lite GPU per show (slot stamps): in-between %llu: warp %.3f, clear+sharp %.3f, blit+rest %.3f, all %.3f ms; "
                                 "real %llu: clear+sharp %.3f, blit+rest %.3f, all %.3f ms; swapchain clears %llu, skipped (picture covers the image) %llu\n",
                                 static_cast<unsigned long long>(l.n[1]), mean(l.warpMs[1], l.n[1]), mean(l.sharpMs[1], l.n[1]), mean(l.restMs[1], l.n[1]),
                                 mean(l.allMs[1], l.n[1]), static_cast<unsigned long long>(l.n[0]), mean(l.sharpMs[0], l.n[0]), mean(l.restMs[0], l.n[0]),
                                 mean(l.allMs[0], l.n[0]), static_cast<unsigned long long>(l.clears), static_cast<unsigned long long>(l.clearsSkipped));
                }
                if (t.gridHeld.load())
                    std::fprintf(stderr, "[gs] native show thread: %llu shows held to one present spacing after the previous one (PS2X_PRESENT_GRID)\n",
                                 static_cast<unsigned long long>(t.gridHeld.load()));
                if (t.endHeld.load())
                    std::fprintf(stderr, "[gs] native show thread: %llu shows held to one spacing after the previous present call's end "
                                         "(PS2X_PRESENT_GRID_POST)\n", static_cast<unsigned long long>(t.endHeld.load()));
                if (m_gridPostMoved.load() || m_gridPostUntargeted.load())
                    std::fprintf(stderr, "[gs] native post grid (PS2X_PRESENT_GRID_POST): %llu posts moved to one spacing after the previous post, "
                                         "%llu posts without a target given one\n",
                                 static_cast<unsigned long long>(m_gridPostMoved.load()), static_cast<unsigned long long>(m_gridPostUntargeted.load()));
                if (m_gridPostUntargeted.load())
                    std::fprintf(stderr, "[gs] native post grid untargeted posts by source: no new frame %llu, frame without in-betweens %llu, "
                                         "warp declined %llu, other %llu, outside the frame rate path %llu\n",
                                 static_cast<unsigned long long>(m_untargetedBy[1].load()), static_cast<unsigned long long>(m_untargetedBy[2].load()),
                                 static_cast<unsigned long long>(m_untargetedBy[3].load()), static_cast<unsigned long long>(m_untargetedBy[4].load()),
                                 static_cast<unsigned long long>(m_untargetedBy[0].load()));
            }
            if (const PresentStats &p = m_presentStats; p.swapchains)
                std::fprintf(stderr,
                             "[gs] native: Vulkan presents: %llu shown; skipped: %llu no extent, %llu acquire out of date, %llu acquire "
                             "timeout, %llu present out of date; %llu suboptimal answers; %llu swapchains made in %.1f ms (longest "
                             "%.1f ms; GPU idle %.1f, create %.1f, destroy %.1f ms; %llu kept for later%s)%s\n",
                             static_cast<unsigned long long>(p.shown), static_cast<unsigned long long>(p.noExtent),
                             static_cast<unsigned long long>(p.acquireOutOfDate), static_cast<unsigned long long>(p.acquireTimeout),
                             static_cast<unsigned long long>(p.presentOutOfDate), static_cast<unsigned long long>(p.suboptimal),
                             static_cast<unsigned long long>(p.swapchains), p.makeMicros / 1000.0, p.makeMaxMicros / 1000.0,
                             p.idleMicros / 1000.0, p.createMicros / 1000.0, p.destroyMicros / 1000.0,
                             static_cast<unsigned long long>(p.retired), keepSwapchain() ? ", PS2X_NATIVE_SWAP_KEEP" : "",
                             m_noExclusive ? "; exclusive fullscreen disallowed" : "");
            std::fprintf(stderr, "[gs] native edge smoothing: %llu pictures smoothed, %llu of them around text and HUD\n",
                         static_cast<unsigned long long>(m_fxaa.pictures), static_cast<unsigned long long>(m_fxaa.kept));
            if (m_smooth.pictures)
                std::fprintf(stderr, "[gs] native title smoothing: %llu pictures\n", static_cast<unsigned long long>(m_smooth.pictures));
            m_presentStats = PresentStats{};
            destroySwapchain();
            destroyOverlay();
            for (VkSemaphore s : m_renderDone)
                vk.vkDestroySemaphore(m_device, s, nullptr);
            m_renderDone.clear();
            for (PresentSlot &slot : m_slots)
            {
                if (slot.fence)
                    vk.vkDestroyFence(m_device, slot.fence, nullptr);
                if (slot.acquired)
                    vk.vkDestroySemaphore(m_device, slot.acquired, nullptr);
                freeBuffer(slot.staging);
                slot.image.reset();
                slot = PresentSlot{};
            }
            if (m_presentPool)
                vk.vkDestroyCommandPool(m_device, m_presentPool, nullptr);
            m_presentPool = VK_NULL_HANDLE;
            if (m_surface)
                vk.vkDestroySurfaceKHR(m_instance, m_surface, nullptr);
            m_surface = VK_NULL_HANDLE;
            m_swapAreaWidth = m_swapAreaHeight = 0;
            m_swapVsync = ~0u;
            m_presentLogged.clear();
        }

        int VulkanDevice::createSwapchain(uint32_t areaWidth, uint32_t areaHeight, uint32_t vsync)
        {
            using Clock = std::chrono::steady_clock;
            const auto micros = [](Clock::time_point from)
            { return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - from).count()); };
            const auto madeFrom = Clock::now();
            stopShowThread(); // the presenter owns the swapchain's acquire / present: it ends (presenting what is posted) before it changes
            // Nothing may still use the old swapchain's images or the slots (keepSwapchain: the old one is kept instead).
            const auto idle = [&]
            {
                const auto idleFrom = Clock::now();
                vk.vkDeviceWaitIdle(m_device);
                const uint64_t waited = micros(idleFrom);
                ++m_sites.sites[static_cast<size_t>(WaitSite::Swapchain)].syncWaits;
                m_sites.sites[static_cast<size_t>(WaitSite::Swapchain)].syncMicros += waited;
                m_presentStats.idleMicros += waited;
            };
            bool keep = keepSwapchain();
            if (!keep)
            {
                idle();
                freeAcqGarbage(); // the show thread is stopped above and the device idle: the parked acquire semaphores are unused
            }
            VkSurfaceCapabilitiesKHR caps{};
            VkResult r = vk.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(m_physical, m_surface, &caps);
            if (r != VK_SUCCESS)
            {
                fail("vkGetPhysicalDeviceSurfaceCapabilitiesKHR", r);
                return -1;
            }
            VkExtent2D extent = caps.currentExtent;
            if (extent.width == 0xFFFFFFFFu)
            {
                extent.width = std::clamp(areaWidth, caps.minImageExtent.width, caps.maxImageExtent.width);
                extent.height = std::clamp(areaHeight, caps.minImageExtent.height, caps.maxImageExtent.height);
            }
            if (extent.width == 0 || extent.height == 0)
                return 0;
            if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT))
            {
                m_error = "Vulkan: the window's swapchain images cannot be copied into (no TRANSFER_DST usage)";
                return -1;
            }

            uint32_t count = 0;
            vk.vkGetPhysicalDeviceSurfaceFormatsKHR(m_physical, m_surface, &count, nullptr);
            std::vector<VkSurfaceFormatKHR> formats(count);
            if (count)
                vk.vkGetPhysicalDeviceSurfaceFormatsKHR(m_physical, m_surface, &count, formats.data());
            // UNORM, not SRGB: the frame's bytes go to the display as they are (as raylib's and PCSX2's presents do).
            VkSurfaceFormatKHR format{VK_FORMAT_UNDEFINED, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
            for (VkFormat want : {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM})
            {
                for (const VkSurfaceFormatKHR &f : formats)
                    if (f.format == want && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
                    {
                        format = f;
                        break;
                    }
                if (format.format != VK_FORMAT_UNDEFINED)
                    break;
            }
            if (format.format == VK_FORMAT_UNDEFINED && formats.size() == 1 && formats[0].format == VK_FORMAT_UNDEFINED)
                format.format = VK_FORMAT_B8G8R8A8_UNORM; // any format allowed
            VkFormatProperties props{};
            if (format.format != VK_FORMAT_UNDEFINED)
                vk.vkGetPhysicalDeviceFormatProperties(m_physical, format.format, &props);
            if (format.format == VK_FORMAT_UNDEFINED || !(props.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT))
            {
                m_error = "Vulkan: the window offers no BGRA8 / RGBA8 UNORM format that can be blitted into";
                return -1;
            }

            vk.vkGetPhysicalDeviceSurfacePresentModesKHR(m_physical, m_surface, &count, nullptr);
            std::vector<VkPresentModeKHR> modes(count);
            if (count)
                vk.vkGetPhysicalDeviceSurfacePresentModesKHR(m_physical, m_surface, &count, modes.data());
            auto offered = [&](VkPresentModeKHR m) { return std::find(modes.begin(), modes.end(), m) != modes.end(); };
            VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR; // always there
            if (vsync == 0)
                mode = offered(VK_PRESENT_MODE_IMMEDIATE_KHR) ? VK_PRESENT_MODE_IMMEDIATE_KHR
                       : offered(VK_PRESENT_MODE_MAILBOX_KHR) ? VK_PRESENT_MODE_MAILBOX_KHR
                                                              : VK_PRESENT_MODE_FIFO_KHR;
            else if (vsync == 2 && offered(VK_PRESENT_MODE_MAILBOX_KHR))
                mode = VK_PRESENT_MODE_MAILBOX_KHR;
            // V present (S4 V, default off): PS2X_NATIVE_VK_PRESENT_MODE=fifo|fifo-relaxed|mailbox|immediate takes that
            // mode when the window offers it (whatever PS2X_PCSX2_VSYNC asks), PS2X_NATIVE_VK_IMAGES=2..8 the image
            // count (within the surface's limits). For the PC's A/B of vkQueuePresentKHR's ~1 vblank waits in engeve.
            static const VkPresentModeKHR forcedMode = []
            {
                const char *v = std::getenv("PS2X_NATIVE_VK_PRESENT_MODE");
                const std::string s = v ? v : "";
                return s == "fifo" ? VK_PRESENT_MODE_FIFO_KHR
                       : s == "fifo-relaxed" ? VK_PRESENT_MODE_FIFO_RELAXED_KHR
                       : s == "mailbox" ? VK_PRESENT_MODE_MAILBOX_KHR
                       : s == "immediate" ? VK_PRESENT_MODE_IMMEDIATE_KHR
                                          : VK_PRESENT_MODE_MAX_ENUM_KHR;
            }();
            static const uint32_t forcedImages = []
            {
                const char *v = std::getenv("PS2X_NATIVE_VK_IMAGES");
                if (!v || !*v)
                    return 0u;
                const unsigned long n = std::strtoul(v, nullptr, 10);
                if (n < 2 || n > 16)
                {
                    // an arm must never silently test nothing: say that the value was not used
                    std::fprintf(stderr, "[gs] native: PS2X_NATIVE_VK_IMAGES=%s ignored (not a number from 2 to 16): the default image count is used\n", v);
                    return 0u;
                }
                return static_cast<uint32_t>(n);
            }();
            if (forcedMode != VK_PRESENT_MODE_MAX_ENUM_KHR && offered(forcedMode))
                mode = forcedMode;

            uint32_t images = std::max(caps.minImageCount, forcedImages ? forcedImages : mode == VK_PRESENT_MODE_MAILBOX_KHR ? 3u : 2u);
            if (m_slotCount > 2 && !forcedImages)
                images = std::max(images, m_slotCount + 1u); // a deeper present ring needs images to acquire
            if (m_showWanted && !forcedImages)
                images = std::max(images, 10u); // the presenter acquires up to 6 ahead (an app can hold imageCount - minImageCount + 1)
            m_minImages = caps.minImageCount;
            if (caps.maxImageCount)
            {
                if (forcedImages && forcedImages > caps.maxImageCount)
                {
                    static bool clampLogged = false;
                    if (!clampLogged)
                    {
                        clampLogged = true;
                        std::fprintf(stderr, "[gs] native: PS2X_NATIVE_VK_IMAGES=%u clamped to %u: the surface allows at most %u images (minimum %u)\n", forcedImages,
                                     caps.maxImageCount, caps.maxImageCount, caps.minImageCount);
                    }
                }
                images = std::min(images, caps.maxImageCount);
            }
            VkSwapchainCreateInfoKHR sci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
            sci.surface = m_surface;
            sci.minImageCount = images;
            sci.imageFormat = format.format;
            sci.imageColorSpace = format.colorSpace;
            sci.imageExtent = extent;
            sci.imageArrayLayers = 1;
            sci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            if (m_overlayWanted && !m_overlayOff)
            {
                if (caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)
                    sci.imageUsage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
                else
                    overlayFail("the swapchain images cannot be colour attachments", m_error);
            }
            sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
            sci.preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
                                                                                                  : caps.currentTransform;
            sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
            if (!(caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR))
                for (VkCompositeAlphaFlagBitsKHR a : {VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR, VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
                                                      VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR})
                    if (caps.supportedCompositeAlpha & a)
                    {
                        sci.compositeAlpha = a;
                        break;
                    }
            sci.presentMode = mode;
            sci.clipped = VK_TRUE;
#ifdef _WIN32
            // Windowed presents only (VkSurfaceFullScreenExclusiveInfoEXT, DISALLOWED). The host's fullscreen is a
            // borderless window; with the driver free to take exclusive fullscreen for it, the window stayed black
            // after F11 back to a window until it was minimized and restored (S4c 01-W-V-win).
            struct
            {
                VkStructureType sType;
                const void *pNext;
                int32_t fullScreenExclusive;
            } exclusive{static_cast<VkStructureType>(1000255000), nullptr, 2};
            if (m_noExclusive)
                sci.pNext = &exclusive;
#endif
            // A new size starts from nothing: the old swapchain goes first (the device is idle, none of its images is
            // held), so nothing of the old size's presentation state is handed over. The same size (a present mode
            // change, a suboptimal or out-of-date swapchain) hands the old one over as usual. keepSwapchain hands it over
            // at a new size too and keeps it for later (retireSwapchain), unless the format changes.
            if (keep && m_swapchain && format.format != m_swapFormat)
            {
                idle(); // overlayObjects remakes the overlay pipeline for the new format: nothing may still use it
                keep = false;
            }
            auto destroyFrom = Clock::now();
            if (!keep && m_swapchain && (extent.width != m_swapExtent.width || extent.height != m_swapExtent.height))
                destroySwapchain();
            uint64_t destroyed = micros(destroyFrom);
            sci.oldSwapchain = m_swapchain;
            VkSwapchainKHR created = VK_NULL_HANDLE;
            const auto createFrom = Clock::now();
            r = vk.vkCreateSwapchainKHR(m_device, &sci, nullptr, &created);
            uint64_t made = micros(createFrom);
            destroyFrom = Clock::now();
            if (keep) // the old one is retired either way
                retireSwapchain();
            else
                destroySwapchain();
            destroyed += micros(destroyFrom);
            m_presentStats.destroyMicros += destroyed;
            if (r != VK_SUCCESS)
            {
                m_presentStats.createMicros += made;
                fail("vkCreateSwapchainKHR", r);
                return -1;
            }
            const auto imagesFrom = Clock::now();
            m_swapchain = created;
            m_swapUsage = sci.imageUsage;
            vk.vkGetSwapchainImagesKHR(m_device, m_swapchain, &count, nullptr);
            m_swapImages.resize(count);
            vk.vkGetSwapchainImagesKHR(m_device, m_swapchain, &count, m_swapImages.data());
            while (m_renderDone.size() < m_swapImages.size())
            {
                VkSemaphoreCreateInfo semi{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
                VkSemaphore s = VK_NULL_HANDLE;
                if ((r = vk.vkCreateSemaphore(m_device, &semi, nullptr, &s)) != VK_SUCCESS)
                {
                    fail("vkCreateSemaphore (present)", r);
                    return -1;
                }
                m_renderDone.push_back(s);
            }
            made += micros(imagesFrom);
            m_presentStats.createMicros += made;
            const uint64_t all = micros(madeFrom);
            m_presentStats.makeMicros += all;
            m_presentStats.makeMaxMicros = std::max(m_presentStats.makeMaxMicros, all);
            m_swapFormat = format.format;
            m_swapExtent = extent;
            m_swapMode = mode;
            m_swapAreaWidth = areaWidth;
            m_swapAreaHeight = areaHeight;
            m_swapVsync = vsync;
            m_swapDirty = false;
            m_swapMadeAt = std::chrono::steady_clock::now();
            ++m_presentStats.swapchains;
            // One line per change of size, mode, format or image count.
            char line[160];
            std::snprintf(line, sizeof(line), "%ux%u, %s, %s, %u images%s%s", extent.width, extent.height, presentModeName(mode),
                          format.format == VK_FORMAT_B8G8R8A8_UNORM ? "BGRA8" : "RGBA8", static_cast<unsigned>(m_swapImages.size()),
                          m_linearBlit ? "" : ", nearest filtering",
                          (m_swapUsage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) ? ", overlay" : "");
            if (forcedMode != VK_PRESENT_MODE_MAX_ENUM_KHR || forcedImages)
                std::snprintf(line + std::strlen(line), sizeof(line) - std::strlen(line), ", PS2X_NATIVE_VK_%s",
                              forcedMode != VK_PRESENT_MODE_MAX_ENUM_KHR && forcedImages ? "PRESENT_MODE + IMAGES"
                              : forcedImages                                              ? "IMAGES"
                                                                                          : "PRESENT_MODE");
            if (m_presentLogged != line)
            {
                m_presentLogged = line;
                std::fprintf(stderr, "[gs] native: Vulkan swapchain on the window (%s; PS2X_PCSX2_VSYNC=%u)\n", line, vsync);
            }
            return 1;
        }

        bool VulkanDevice::slotReady(PresentSlot &slot, uint32_t width, uint32_t height)
        {
            if (slot.submitted)
            {
                const bool waited = vk.vkGetFenceStatus(m_device, slot.fence) != VK_SUCCESS;
                const auto waitFrom = std::chrono::steady_clock::now();
                const VkResult r = waitFence(slot.fence);
                if (waited)
                {
                    ++m_sites.presentWaits;
                    m_sites.presentMicros += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - waitFrom).count());
                }
                if (r != VK_SUCCESS)
                    return fail("vkWaitForFences (present)", r);
                slot.submitted = false;
                if (slot.acqSem != ~0u)
                {
                    releaseAcqSem(slot.acqSem); // the submit that waited it is done
                    slot.acqSem = ~0u;
                }
                if (m_timingPool)
                    readTiming(kFlights + static_cast<uint32_t>(&slot - m_slots));
                for (std::unique_ptr<VkTexture> &t : slot.overlayGarbage)
                    freeOverlayTexture(t);
                slot.overlayGarbage.clear();
                ++m_slotWaits;
                if (!m_swapRetired.empty())
                    retireSwapchains(false);
            }
            // The frame's image (made again when the frame's size changes); a storage image too for presentMerged.
            if (!slot.image || slot.image->width != width || slot.image->height != height)
            {
                const VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                                (m_mergePipeline ? VK_IMAGE_USAGE_STORAGE_BIT : VkImageUsageFlags{0});
                slot.image = createImage(width, height, VK_FORMAT_R8G8B8A8_UNORM, usage, VK_IMAGE_ASPECT_COLOR_BIT);
                if (!slot.image)
                    return false;
            }
            return true;
        }

        // A suboptimal swapchain still shows its images. It is made again, but not more than once a second: a driver that
        // keeps answering suboptimal (seen around fullscreen changes) would otherwise have every image presented into a
        // swapchain that is retired before the image reaches the screen, which leaves the window black.
        void VulkanDevice::suboptimal()
        {
            ++m_presentStats.suboptimal;
            if (std::chrono::steady_clock::now() - m_swapMadeAt >= std::chrono::seconds(1))
                m_swapDirty = true;
        }

        // ---- nft-warp-1 show thread (see the members' comment): all of it runs on the GS thread except the two hooks ----

        // About `ms` (a plain Sleep(1) can take 15.6 ms on Windows: a high resolution waitable timer where there is one).
        static void showSleepMs(double ms)
        {
#if defined(_WIN32)
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002 // older SDK headers
#endif
            struct HighResTimer
            {
                HANDLE h = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
                ~HighResTimer()
                {
                    if (h)
                        CloseHandle(h);
                }
            };
            static thread_local HighResTimer highResTimer;
            const HANDLE timer = highResTimer.h;
            if (timer)
            {
                LARGE_INTEGER due;
                due.QuadPart = -static_cast<LONGLONG>(std::max(0.1, ms) * 10000.0);
                if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE) && WaitForSingleObject(timer, 100) == WAIT_OBJECT_0)
                    return;
            }
            Sleep(1);
#else
            std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(ms));
#endif
        }

        // The GS thread's submits take the shared queue's mutex only while the presenter runs on the same VkQueue; a wait is counted.
        std::unique_lock<std::mutex> VulkanDevice::lockQueue()
        {
            std::unique_lock<std::mutex> lk(m_queueMu, std::defer_lock);
            if (!m_showQueueLock)
                return lk;
            if (!lk.try_lock())
            {
                const auto from = std::chrono::steady_clock::now();
                lk.lock();
                ++m_showCounters.queueLockWaits;
                m_showCounters.queueLockMicros += static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - from).count());
            }
            return lk;
        }

        // The GS thread's vkQueueSubmit wall (both sites), including the mutex: the driver can serialise submit and present itself.
        void VulkanDevice::noteSubmit(std::chrono::steady_clock::time_point from)
        {
            const uint64_t us = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - from).count());
            ++m_showCounters.submitCalls;
            m_showCounters.submitMicros += us;
            m_showCounters.submitMaxMicros = std::max(m_showCounters.submitMaxMicros, us);
        }

        void VulkanDevice::releaseAcqSem(uint32_t id)
        {
            std::lock_guard<std::mutex> lk(m_acqMu);
            m_acqFree.push_back(id);
        }

        // A semaphore an acquire signalled and nothing waited (an image dropped at stop): kept aside until the device is idle, the id gets a new one.
        void VulkanDevice::taintAcqSem(uint32_t id)
        {
            VkSemaphoreCreateInfo semi{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            VkSemaphore fresh = VK_NULL_HANDLE;
            const bool made = vk.vkCreateSemaphore(m_device, &semi, nullptr, &fresh) == VK_SUCCESS;
            m_acqGarbage.push_back(m_acqSems[id]);
            m_acqSems[id] = made ? fresh : VK_NULL_HANDLE;
            if (made)
                releaseAcqSem(id);
        }

        void VulkanDevice::freeAcqGarbage() // the device is idle and the presenter stopped
        {
            for (VkSemaphore sem : m_acqGarbage)
                if (sem)
                    vk.vkDestroySemaphore(m_device, sem, nullptr);
            m_acqGarbage.clear();
        }

        void VulkanDevice::destroyAcqSems() // the device is idle and the presenter stopped
        {
            freeAcqGarbage();
            for (VkSemaphore sem : m_acqSems)
                if (sem)
                    vk.vkDestroySemaphore(m_device, sem, nullptr);
            m_acqSems.clear();
            std::lock_guard<std::mutex> lk(m_acqMu);
            m_acqFree.clear();
        }

        // Presents what is posted, joins the thread, takes the unused acquired images back (their semaphores are signalled: tainted).
        void VulkanDevice::stopShowThread()
        {
            if (!m_show.running())
                return;
            warpShowPredict() = nullptr;
            warpBetweenPace() = nullptr;
            const std::vector<ShowImage> left = m_show.stop();
            for (const ShowImage &l : left)
                taintAcqSem(l.sem);
            m_showQueueLock = false;
            warpShowThreadActive().store(false);
            ++m_showCounters.stops;
        }

        // A taken image whose show never reached the submit: it can be neither presented nor given back; the swapchain is made again.
        void VulkanDevice::showEntryLost(PresentSlot &slot)
        {
            if (!slot.viaThread)
                return;
            taintAcqSem(slot.acqSem);
            slot.viaThread = false;
            slot.acqSem = ~0u;
            m_swapDirty = true;
        }

        // boss-delay-1217: PS2X_PRESENT_QUEUE_CAP (default 2, 0 = off, 1-6): shows posted to the presenter and not yet presented; the GS thread
        // waits for room before it takes the next image for a real picture. Bounds the standing delay behind the display to about that many refreshes.
        // boss-delay-1217 (GS thread): the show presenter's present count at the last waiting show that timed out (~0: none since the
        // presenter started); a new presenter (swap chain recreate) starts without it.
        static uint64_t g_showTimedOutAt = ~0ull;

        static uint32_t presentQueueCap()
        {
            static const uint32_t cap = []
            {
                const char *v = std::getenv("PS2X_PRESENT_QUEUE_CAP");
                if (!v || !*v)
                    return 2u; // blk60c-1220: the default, below
                const int n = std::atoi(v);
                return static_cast<uint32_t>(std::clamp(n, 0, 6));
            }();
            // blk60c-1220: default 2 everywhere (blk60b-1220 PC: in-between pacing with cap 2 shows as many pictures as cap 4, field 141.5 against
            // 143.5 shows/s, at far lower delay: post to present p50 2.3 against 17.3 ms). blk60-1220's cap 4 with in-betweens is the knob's 4.
            return cap;
        }

        bool VulkanDevice::startShowThread()
        {
            g_showTimedOutAt = ~0ull;
            if (!m_swapchain || m_swapImages.empty() || !m_presentEnabled)
                return false;
            m_showDepth = std::clamp<uint32_t>(static_cast<uint32_t>(m_swapImages.size()) > m_minImages ? static_cast<uint32_t>(m_swapImages.size()) - m_minImages : 1u, 1u, 6u);
            const size_t want = m_showDepth + m_slotCount + 2u;
            if (m_acqSems.size() < want)
            {
                std::lock_guard<std::mutex> lk(m_acqMu);
                while (m_acqSems.size() < want)
                {
                    VkSemaphoreCreateInfo semi{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
                    VkSemaphore sem = VK_NULL_HANDLE;
                    if (vk.vkCreateSemaphore(m_device, &semi, nullptr, &sem) != VK_SUCCESS)
                        return false;
                    m_acqFree.push_back(static_cast<uint32_t>(m_acqSems.size()));
                    m_acqSems.push_back(sem);
                }
            }
            ShowPresenter::Hooks hooks;
            hooks.nowMs = [] { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
            hooks.sleepFor = [](double ms) { showSleepMs(ms); };
            hooks.acquire = [this](ShowImage &img, uint64_t timeoutNs)
            {
                uint32_t id;
                {
                    std::lock_guard<std::mutex> lk(m_acqMu);
                    if (m_acqFree.empty())
                        return ShowAcquireResult::Later;
                    id = m_acqFree.back();
                    m_acqFree.pop_back();
                }
                uint32_t index = 0;
                const VkResult r = vk.vkAcquireNextImageKHR(m_device, m_swapchain, timeoutNs, m_acqSems[id], VK_NULL_HANDLE, &index);
                if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR)
                {
                    if (r == VK_SUBOPTIMAL_KHR)
                        m_showSubopt.store(true);
                    img.index = index;
                    img.sem = id;
                    return ShowAcquireResult::Ok;
                }
                releaseAcqSem(id); // not signalled
                if (r == VK_TIMEOUT || r == VK_NOT_READY)
                    return ShowAcquireResult::Later;
                if (r == VK_ERROR_OUT_OF_DATE_KHR)
                    return ShowAcquireResult::OutOfDate;
                m_showResult.store(static_cast<int>(r));
                return ShowAcquireResult::Failed;
            };
            hooks.shown = [](double intervalMs) { texUpscalePresentedShow(intervalMs); };
            hooks.present = [this](const ShowJob &job, double &wallMs, double &cpuMs)
            {
                if (job.endGrid) // fps-cap-1214 N2: how far behind its target this show starts (the wrapper drops in-betweens while it lags)
                    warpShowGridLag().store(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count() - job.targetMs,
                                            std::memory_order_relaxed);
                VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
                pi.waitSemaphoreCount = 1;
                pi.pWaitSemaphores = &m_renderDone[job.image.index];
                pi.swapchainCount = 1;
                pi.pSwapchains = &m_swapchain;
                uint32_t index = job.image.index;
                pi.pImageIndices = &index;
                const auto from = std::chrono::steady_clock::now();
                const int64_t cpuFrom = threadCpuNow();
                VkResult r;
                {
                    // One queue: the GS thread's submits wait behind this call (counted there). Two: only retireSwapchains looks at it.
                    std::lock_guard<std::mutex> lk(m_queueMu);
                    r = vk.vkQueuePresentKHR(m_presentQueue, &pi);
                }
                wallMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
                cpuMs = threadCpuMs(cpuFrom, threadCpuNow());
                m_showLastWall.store(static_cast<uint64_t>(wallMs * 1000.0), std::memory_order_relaxed);
                m_showLastCpu.store(static_cast<uint64_t>(cpuMs * 1000.0), std::memory_order_relaxed);
                if (job.panel && (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR))
                    panelShownPresents().fetch_add(1, std::memory_order_relaxed); // play-hang-1221
                if (r == VK_SUCCESS)
                    return ShowPresentResult::Ok;
                if (r == VK_SUBOPTIMAL_KHR)
                    return ShowPresentResult::Suboptimal;
                if (r == VK_ERROR_OUT_OF_DATE_KHR)
                    return ShowPresentResult::OutOfDate;
                m_showResult.store(static_cast<int>(r));
                return ShowPresentResult::Failed;
            };
            // F1 (PS2X_FRAME_RATE_WARP_SHOWREFILL=1, default off): the presenter acquires ahead before its present call, not only after it.
            m_show.setRefillFirst([] { const char *v = std::getenv("PS2X_FRAME_RATE_WARP_SHOWREFILL"); return v && *v == '1'; }());
            if (const char *sp = std::getenv("PS2X_WARP_SHOW_STAMPS"); sp && *sp && !m_showStampSet)
            {
                m_showStampSet = true;
                m_show.setStampFile(sp); // the presenter's own present times (default off), see ShowPresenter::setStampFile
            }
            hooks.refreshMs = [] // fps-cap-1214: the present interval lines' refresh period
            {
                const float hz = hostDisplayRefreshHz();
                return hz > 1.0f ? 1000.0 / static_cast<double>(hz) : 0.0;
            };
            if (presentCountShown()) // fps-cap-1214 D3: the FPS counter counts the presents this thread makes
                hooks.counted = []
                {
                    warpShowShownCount().fetch_add(1, std::memory_order_relaxed);
                    ps2_host_display::noteSelfPresent();
                };
            else
                hooks.counted = [] { warpShowShownCount().fetch_add(1, std::memory_order_relaxed); };
            m_show.setEndBand(presentGridPost() ? presentGridEndBand() : 0.0); // fps-cap-1214 h (a)
            if (!m_show.start(std::move(hooks), m_showDepth, m_showMinGapMs))
                return false;
            m_showQueueLock = !m_showSecondQueue;
            warpShowThreadActive().store(true);
            warpShowPredict() = [this](double gapMs) { return m_show.predictStart(gapMs); }; // fps-cap-1214 h (b)
            // pace-b-1220: with only one picture in the ring even an in-between is a real copy (m_warpCopy).
            m_betweenPace.canWait = [this](double now, double spacing)
            {
                return m_warp.count >= 2 && m_show.canPaceBetween(now, spacing);
            };
            warpBetweenPace() = &m_betweenPace;
            if (!m_showLogged)
            {
                m_showLogged = true;
                std::fprintf(stderr,
                             "[gs] native show thread: on (PS2X_FRAME_RATE_WARP_SHOWTHREAD), presents on %s, %u images (minimum %u), %u acquired ahead, "
                             "minimum gap %.1f ms between shows%s\n",
                             m_showSecondQueue ? "a second queue" : "the shared queue (mutex)", static_cast<unsigned>(m_swapImages.size()),
                             m_minImages, m_showDepth, m_showMinGapMs, m_show.refillFirst() ? ", acquires ahead before the present (PS2X_FRAME_RATE_WARP_SHOWREFILL)" : "");
                std::fprintf(stderr, "[gs] native present queue cap (PS2X_PRESENT_QUEUE_CAP): %u shows waiting before a real picture waits, an in-between skipped at %u%s\n", presentQueueCap(), presentQueueCap() + 1u,
                             presentQueueCap() == 0u ? " (off)" : "");
            }
            return true;
        }

        // 1: an image was taken (slot.viaThread), 0: skip this show, -1: the inline path (a swapchain to make, or the thread is off).
        int VulkanDevice::acquireViaThread(PresentSlot &slot, uint32_t areaWidth, uint32_t areaHeight, uint32_t vsync, uint32_t &index)
        {
            const bool wanted = !m_swapchain || m_swapDirty || vsync != m_swapVsync || areaWidth != m_swapAreaWidth || areaHeight != m_swapAreaHeight;
            if (m_show.running())
            {
                if (m_show.failed())
                {
                    ++m_showCounters.fallbacks;
                    m_showFailed = true;
                    std::fprintf(stderr, "[gs] native show thread: a present or acquire failed (VkResult %d): back to presents on the GS thread\n", m_showResult.load());
                    m_swapDirty = true; // the images the thread held are lost with the swapchain
                    stopShowThread();
                    return -1;
                }
                if (wanted || m_show.dirty())
                {
                    stopShowThread(); // presents what is posted; the inline path makes the swapchain
                    m_swapDirty = m_swapDirty || m_show.dirty();
                    return -1;
                }
            }
            else
            {
                if (wanted)
                    return -1;
                if (!startShowThread())
                {
                    m_showFailed = true;
                    ++m_showCounters.fallbacks;
                    std::fprintf(stderr, "[gs] native show thread: could not start: presents stay on the GS thread\n");
                    return -1;
                }
            }
            if (m_show.takeSuboptimal() || m_showSubopt.exchange(false))
                suboptimal();
            ShowImage img;
            struct PaceNote // guard2-1222: on every way out of here, what the presenter's own pacing had of the waits below
            {
                decltype(m_show) &show;
                double from;
                ~PaceNote()
                {
                    const double ms = std::max(0.0, show.pacedMs() - from);
                    double seen = warpShowPaceWaitMs().load(std::memory_order_relaxed);
                    while (!warpShowPaceWaitMs().compare_exchange_weak(seen, seen + ms, std::memory_order_relaxed)) // no fetch_add on doubles in every libc++
                    {
                    }
                }
            } paceNote{m_show, m_show.pacedMs()};
            // boss-delay-1217 (GS thread): 100 ms for a waiting show, none right after a timeout while the presenter has not ended a present
            // call since (the fallback of a frame whose show timed out does not wait for the same stuck display a second time).
            // cap 0: 100 ms every time, as before the cap.
            const uint32_t cap = presentQueueCap();
            // the count before this show's wait: a present call that ends during the wait never makes the stamp below stricter
            const uint64_t ends0 = m_show.stats.callEnds.load(std::memory_order_relaxed);
            const double waitBudget = cap > 0u && ends0 == g_showTimedOutAt ? 0.0 : 100.0;
            if (m_showNoWait)
            {
                if (!m_show.betweenRoom(cap))
                {
                    ++m_showCounters.dropped; // boss-delay-1217: cap + 1 shows wait already
                    m_show.noteSkip(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(),
                                    warpShowTarget().load(std::memory_order_relaxed), 'B');
                    return 0;
                }
                if (!m_show.tryTakeReady(img))
                {
                    ++m_showCounters.dropped;
                    m_show.noteSkip(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(),
                                    warpShowTarget().load(std::memory_order_relaxed));
                    return 0;
                }
            }
            else if (const auto from = std::chrono::steady_clock::now(); !m_show.waitRoom(cap, waitBudget) ||
                     !m_show.takeReady(img, std::max(0.0, waitBudget - std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count())))
            { // boss-delay-1217: the room wait and the image wait share one budget (the GS thread never waits longer than before)
                if (!m_show.dirty() && !m_show.failed())
                {
                    // until the presenter ends a present call after this timeout, the next waiting show does not wait again
                    if (cap > 0u)
                        g_showTimedOutAt = ends0;
                    return 0; // a wait that timed out: this show is skipped
                }
                if (m_show.failed())
                {
                    ++m_showCounters.fallbacks;
                    m_showFailed = true;
                    std::fprintf(stderr, "[gs] native show thread: a present or acquire failed (VkResult %d): back to presents on the GS thread\n", m_showResult.load());
                }
                m_swapDirty = true;
                stopShowThread();
                return -1;
            }
            index = img.index;
            slot.acqSem = img.sem;
            slot.viaThread = true;
            return 1;
        }

        PresentResult VulkanDevice::acquireImage(PresentSlot &slot, uint32_t areaWidth, uint32_t areaHeight, uint32_t vsync, uint32_t &index)
        {
            slot.viaThread = false;
            if (m_showWanted && !m_showFailed)
            {
                const int taken = acquireViaThread(slot, areaWidth, areaHeight, vsync, index);
                if (taken == 1)
                    return PresentResult::Shown;
                if (taken == 0)
                    return PresentResult::Skipped;
            }
            return acquireImageInline(slot, areaWidth, areaHeight, vsync, index);
        }

        PresentResult VulkanDevice::acquireImageInline(PresentSlot &slot, uint32_t areaWidth, uint32_t areaHeight, uint32_t vsync, uint32_t &index)
        {
            VkResult r;
            for (int attempt = 0;; ++attempt)
            {
                if (!m_swapchain || m_swapDirty || vsync != m_swapVsync || areaWidth != m_swapAreaWidth || areaHeight != m_swapAreaHeight)
                {
                    const int made = createSwapchain(areaWidth, areaHeight, vsync);
                    if (made == 0)
                        ++m_presentStats.noExtent;
                    if (made <= 0)
                        return made == 0 ? PresentResult::Skipped : PresentResult::Failed;
                }
                r = vk.vkAcquireNextImageKHR(m_device, m_swapchain, kAcquireTimeout, slot.acquired, VK_NULL_HANDLE, &index);
                if (r == VK_ERROR_OUT_OF_DATE_KHR && attempt == 0)
                {
                    m_swapDirty = true;
                    continue;
                }
                break;
            }
            if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_TIMEOUT || r == VK_NOT_READY)
            {
                m_swapDirty = r == VK_ERROR_OUT_OF_DATE_KHR;
                ++(m_swapDirty ? m_presentStats.acquireOutOfDate : m_presentStats.acquireTimeout);
                return PresentResult::Skipped;
            }
            if (r == VK_SUBOPTIMAL_KHR)
                suboptimal(); // shown, then made again
            else if (r != VK_SUCCESS)
            {
                fail("vkAcquireNextImageKHR", r);
                return PresentResult::Failed;
            }
            return PresentResult::Shown;
        }

        PresentResult VulkanDevice::present(const PresentFrame &frame)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::Present); // R0c
            if (!m_surface || !m_presentPool)
            {
                m_error = "Vulkan: present without attachPresent";
                return PresentResult::Failed;
            }
            m_phases = {}; // measured by presentMerged only
            if (!frame.rgba || !frame.width || !frame.height || !frame.areaWidth || !frame.areaHeight)
                return PresentResult::Skipped;
            PresentSlot &slot = m_slots[m_slot];
            if (!slotReady(slot, frame.width, frame.height))
                return PresentResult::Failed;
            const VkDeviceSize bytes = VkDeviceSize(frame.width) * frame.height * 4u;
            if (slot.staging.size < bytes)
            {
                freeBuffer(slot.staging);
                if (!allocBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, false, slot.staging))
                    return PresentResult::Failed;
            }
            uint32_t index = 0;
            overlayWant(frame.overlay);
            const PresentResult acquired = acquireImage(slot, frame.areaWidth, frame.areaHeight, frame.vsync, index);
            if (acquired != PresentResult::Shown)
                return acquired;
            return showSlot(slot, index, frame.width, frame.height, frame.areaWidth, frame.areaHeight, frame.dst, frame.rgba,
                            frame.overlay);
        }

        // The direct merge where both circuits' places are the output pixel plus a constant (k takes its form then), else the general one.
        VkPipeline VulkanDevice::mergePipelineFor(MergeConstants &k)
        {
            DirectCircuit c1, c2;
            if (!m_mergeDirectPipeline || !directCircuit(k.rect1, k.div1, k.origin, k.size[0], k.size[1], k.size[2], c1) || !directCircuit(k.rect2, k.div2, k.origin, k.size[0], k.size[1], k.size[2], c2))
                return m_mergePipeline;
            if (!m_mergeDirectSaid)
                std::fprintf(stderr, "[gs] native merge: direct (PS2X_NATIVE_MERGE_DIRECT), circuit 1 %d,%d-%d,%d, circuit 2 %d,%d-%d,%d of %ux%u\n", c1.x0, c1.y0, c1.x1, c1.y1, c2.x0, c2.y0, c2.x1,
                             c2.y1, k.size[0], k.size[1]);
            m_mergeDirectSaid = true;
            const auto put = [](const DirectCircuit &c, int32_t *rect, uint32_t *div)
            {
                rect[0] = c.x0;
                rect[1] = c.y0;
                rect[2] = c.x1;
                rect[3] = c.y1;
                div[0] = static_cast<uint32_t>(c.dx);
                div[1] = static_cast<uint32_t>(c.dy);
            };
            put(c1, k.rect1, k.div1);
            put(c2, k.rect2, k.div2);
            return m_mergeDirectPipeline;
        }

        PresentResult VulkanDevice::presentMerged(const PresentMerge &merge)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::Present); // R0c
            memoryLine();
            m_op = DeviceCounters::OpOther;
            if (merge.warp == 1)
                return warpKeep(merge);
            if (merge.warp == 2)
            {
                // boss-delay-1217: every show that did not reach the window (left out, timed out, failed) is counted in one place, so the
                // frame-rate wrapper never hides a real picture behind it.
                const PresentResult shown = warpShow(merge);
                if (shown != PresentResult::Shown)
                    warpShowSkips().fetch_add(1, std::memory_order_relaxed);
                return shown;
            }
            if (!m_surface || !m_presentPool)
            {
                m_error = "Vulkan: presentMerged without attachPresent";
                return PresentResult::Failed;
            }
            if (!m_mergePipeline || m_recording)
            {
                m_error = "Vulkan: presentMerged without exact mode, or inside a frame";
                return PresentResult::Failed;
            }
            if (!merge.width || !merge.height || !merge.areaWidth || !merge.areaHeight)
                return PresentResult::Skipped;
            // The circuits' targets; a circuit that is off binds the other one's (the shader does not read it).
            VkTexture *sources[2] = {nullptr, nullptr};
            for (uint32_t c = 0; c < 2; ++c)
            {
                const MergeCircuit &circuit = merge.circuits[c];
                if (!circuit.source)
                    continue;
                auto &t = static_cast<VkTexture &>(*circuit.source);
                if (t.format != Format::R32U || circuit.hdiv <= 0 || circuit.vdiv <= 0)
                {
                    m_error = "Vulkan: presentMerged from a texture that is not an exact-mode target";
                    return PresentResult::Failed;
                }
                sources[c] = &t;
            }
            if (!sources[0] && !sources[1])
                return PresentResult::Skipped;
            if (!sources[0])
                sources[0] = sources[1];
            if (!sources[1])
                sources[1] = sources[0];

            using PhaseClock = std::chrono::steady_clock;
            auto ms = [](PhaseClock::time_point a, PhaseClock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
            m_phases = {};
            m_retireMs = 0;
            const auto phase0 = PhaseClock::now();
            PresentSlot &slot = m_slots[m_slot];
            if (!slotReady(slot, merge.width, merge.height))
            {
                if (merge.movieUpscale && m_a4k && !slot.submitted) // the slot's fence was fine: its 2x images failed
                {
                    a4kOff("the 2x picture could not be made");
                    a4kFreeImages(); // give the memory back for the old size
                    m_error.clear(); // not the renderer's failure: this present is skipped, the next one is the old size
                    return PresentResult::Skipped;
                }
                return PresentResult::Failed;
            }
            const auto phase1 = PhaseClock::now();
            m_phases.slot = ms(phase0, phase1);
            VkTexture *scratch = nullptr; // PresentMerge::fxaa: the merge writes it, fxaaPass the picture
            // PS2X_MOVIE_UPSCALE: the merge writes the movie at the renderer's scale into the pass's own image, the pass the picture
            VkDescriptorSet a4kSet = VK_NULL_HANDLE;
            const bool a4k = merge.movieUpscale && m_a4k && m_a4k->set && m_a4k->w1 * 2u == merge.width && m_a4k->h1 * 2u == merge.height &&
                             m_a4k->scale == std::max(merge.scale, 1u);
            if (merge.movieUpscale && !a4k)
                return PresentResult::Skipped; // not ready for this size (the back end asks movieUpscaleReady first): not expected
            const uint32_t mergeW = a4k ? m_a4k->w1 * m_a4k->scale : merge.width, mergeH = a4k ? m_a4k->h1 * m_a4k->scale : merge.height;
            if (!a4k && merge.fxaa && !fxaaScratch(merge.width, merge.height, scratch))
                return PresentResult::Failed;
            const bool fxaaOn = scratch != nullptr;
            const bool smoothOn = !a4k && merge.smooth && smoothReady();
            if (smoothOn && !scratch && !passScratch(merge.width, merge.height, scratch))
                return PresentResult::Failed;
            const bool bothOn = fxaaOn && smoothOn; // the merge writes the picture itself then
            if (a4k)
                scratch = m_a4k->merged.get();
            const uint32_t setCount = 1u + (fxaaOn ? 1u : 0u) + (smoothOn ? 1u : 0u);
            if (m_texelsSets + 2u * setCount > kTexelsSets && (m_site = WaitSite::PresentTexelsSets, !drain())) // the pool is reset when the submission is done
                return PresentResult::Failed;
            const VkDescriptorSetLayout setLayouts[3] = {m_mergeSetLayout, m_mergeSetLayout, m_mergeSetLayout};
            VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            ai.descriptorPool = m_texelsPool;
            ai.descriptorSetCount = setCount;
            ai.pSetLayouts = setLayouts;
            VkDescriptorSet sets[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
            VkResult r = vk.vkAllocateDescriptorSets(m_device, &ai, sets);
            const VkDescriptorSet set = sets[0];
            if (r != VK_SUCCESS)
            {
                fail("vkAllocateDescriptorSets (merge)", r);
                return PresentResult::Failed;
            }
            m_texelsSets += 2u * setCount; // three of the pool's images: two sets' worth
            VkTexture &image = *slot.image;
            const VkDescriptorImageInfo images[3] = {{VK_NULL_HANDLE, sources[0]->view, VK_IMAGE_LAYOUT_GENERAL},
                                                     {VK_NULL_HANDLE, sources[1]->view, VK_IMAGE_LAYOUT_GENERAL},
                                                     {VK_NULL_HANDLE, scratch && !bothOn ? scratch->view : image.view, VK_IMAGE_LAYOUT_GENERAL}};
            VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            wr.dstSet = set;
            wr.descriptorCount = 3;
            wr.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            wr.pImageInfo = images;
            vk.vkUpdateDescriptorSets(m_device, 1, &wr, 0, nullptr);
            if (fxaaOn)
                fxaaBind(sets[1], *scratch, image);
            if (smoothOn)
                fxaaBind(sets[setCount - 1u], bothOn ? image : *scratch, bothOn ? *scratch : image);
            if (a4k && !a4kTargetSet(image, a4kSet))
                return PresentResult::Skipped; // said once; the next present is the plain one

            MergeConstants k{};
            auto circuitConstants = [](const MergeCircuit &c, int32_t *rect, uint32_t *div)
            {
                rect[0] = c.dx;
                rect[1] = c.dy;
                rect[2] = c.dw;
                rect[3] = c.dh;
                div[0] = (static_cast<uint32_t>(c.hdiv) & 0xFFFFu) | (static_cast<uint32_t>(c.vdiv) << 16);
                div[1] = (c.dbx & 0xFFFFu) | (c.dby << 16);
                div[2] = c.originY;
                div[3] = (c.source ? 1u : 0u) | ((c.format & 3u) << 1);
            };
            circuitConstants(merge.circuits[0], k.rect1, k.div1);
            circuitConstants(merge.circuits[1], k.rect2, k.div2);
            k.origin[0] = merge.x0;
            k.origin[1] = merge.y0;
            k.origin[2] = merge.hstep;
            k.origin[3] = merge.vstep;
            k.size[0] = mergeW;
            k.size[1] = mergeH;
            k.size[2] = std::max(merge.scale, 1u);
            k.size[3] = (merge.mmod ? 1u : 0u) | (merge.slbg ? 2u : 0u) | ((merge.alp & 0xFFu) << 8);
            k.bgcolor = merge.bgcolor;

            // After the frames that drew the targets, in m_cmd: one submission (and the read-back when asked).
            // trackBarriers: no barrier from commands(); the image barriers below order the merge after the writes
            // of its sources and before what comes after it, and the merge touches nothing else.
            if (!commands())
                return PresentResult::Failed;
            const VkImageLayout layout0 = sources[0]->layout, layout1 = sources[1]->layout;
            barrier(m_cmd, *sources[0], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            if (sources[1] != sources[0])
                barrier(m_cmd, *sources[1], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            image.layout = VK_IMAGE_LAYOUT_UNDEFINED; // its last contents are not needed
            barrier(m_cmd, image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            if (scratch)
            {
                scratch->layout = VK_IMAGE_LAYOUT_UNDEFINED; // its last contents are not needed
                barrier(m_cmd, *scratch, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            }
            vk.vkCmdBindPipeline(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, mergePipelineFor(k));
            vk.vkCmdBindDescriptorSets(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_mergeLayout, 0, 1, &set, 0, nullptr);
            vk.vkCmdPushConstants(m_cmd, m_mergeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(k), &k);
            vk.vkCmdDispatch(m_cmd, (mergeW + 7u) / 8u, (mergeH + 7u) / 8u, 1);
            if (smoothOn)
                smoothPass(sets[setCount - 1u], bothOn ? image : *scratch, merge);
            if (fxaaOn)
                fxaaPass(sets[1], *scratch, merge);
            if (a4k)
                a4kRecord(a4kSet);
            barrier(m_cmd, image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            if (sources[1] != sources[0])
                barrier(m_cmd, *sources[1], VK_IMAGE_ASPECT_COLOR_BIT, layout1);
            barrier(m_cmd, *sources[0], VK_IMAGE_ASPECT_COLOR_BIT, layout0);
            if (merge.readback)
            {
                const Rect whole{0, 0, static_cast<int32_t>(merge.width), static_cast<int32_t>(merge.height)};
                if (!readback(image, whole, *merge.readback))
                    return PresentResult::Failed;
            }
            else if ((m_site = WaitSite::Present, ++m_sites.presents, m_flushNow = true, !submit())) // L1: the field's flush
                return PresentResult::Failed;
            const auto phase2 = PhaseClock::now();
            m_phases.retire = m_retireMs;
            m_phases.submit = ms(phase1, phase2) - m_retireMs;

            uint32_t index = 0;
            overlayWant(merge.overlay);
            const PresentResult acquired = acquireImage(slot, merge.areaWidth, merge.areaHeight, merge.vsync, index);
            const auto phase3 = PhaseClock::now();
            m_phases.acquire = ms(phase2, phase3);
            if (acquired != PresentResult::Shown)
                return acquired;
            const PresentResult shown =
                showSlot(slot, index, merge.width, merge.height, merge.areaWidth, merge.areaHeight, merge.dst, nullptr, merge.overlay);
            m_phases.queue = ms(phase3, PhaseClock::now());
            return shown;
        }

        // ---- PresentMerge::fxaa (gs_fxaa.hlsl) ----

        bool VulkanDevice::fxaaScratch(uint32_t width, uint32_t height, VkTexture *&scratch)
        {
            scratch = nullptr;
#ifdef TOA_RENDER_NO_FXAA_SPIRV
            (void)width, (void)height;
            if (!m_fxaa.tried)
                std::fprintf(stderr, "[gs] native: PS2X_NATIVE_FXAA: not built in, ignored\n");
            m_fxaa.tried = true;
            return true;
#else
            if (!m_fxaa.tried)
            {
                m_fxaa.tried = true;
                std::vector<uint32_t> words((sizeof(kGsFxaaCsSpirv) + 3) / 4);
                std::memcpy(words.data(), kGsFxaaCsSpirv, sizeof(kGsFxaaCsSpirv));
                VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
                smi.codeSize = sizeof(kGsFxaaCsSpirv);
                smi.pCode = words.data();
                // a module or a pipeline that cannot be made leaves the knob off (the plain merge), it does not stop the present
                const auto ignored = [](const char *call, VkResult result)
                {
                    std::fprintf(stderr, "[gs] native: PS2X_NATIVE_FXAA: %s failed (%s), ignored\n", call, resultName(result));
                    return true;
                };
                VkResult r = vk.vkCreateShaderModule(m_device, &smi, nullptr, &m_fxaa.module);
                if (r != VK_SUCCESS)
                {
                    m_fxaa.module = VK_NULL_HANDLE;
                    return ignored("vkCreateShaderModule", r);
                }
                VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
                ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
                ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
                ci.stage.module = m_fxaa.module;
                ci.stage.pName = "cs_fxaa";
                ci.layout = m_mergeLayout;
                if ((r = vk.vkCreateComputePipelines(m_device, m_pipeCache, 1, &ci, nullptr, &m_fxaa.pipe)) != VK_SUCCESS)
                {
                    m_fxaa.pipe = VK_NULL_HANDLE;
                    return ignored("vkCreateComputePipelines", r);
                }
                std::fprintf(stderr, "[gs] native: PS2X_NATIVE_FXAA=1: edge smoothing of the finished picture\n");
            }
            if (!m_fxaa.pipe)
                return true;
            return passScratch(width, height, scratch);
#endif
        }

        // The picture between two passes, of the picture's size.
        bool VulkanDevice::passScratch(uint32_t width, uint32_t height, VkTexture *&scratch)
        {
            if (!m_fxaa.scratch || m_fxaa.scratch->width != width || m_fxaa.scratch->height != height)
            {
                m_fxaa.scratch = createImage(width, height, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
                if (!m_fxaa.scratch)
                    return false;
            }
            scratch = m_fxaa.scratch.get();
            return true;
        }

        // ---- PresentMerge::smooth (gs_smooth.hlsl) ----

        bool VulkanDevice::smoothReady()
        {
#ifdef TOA_RENDER_NO_SMOOTH_SPIRV
            if (!m_smooth.tried)
                std::fprintf(stderr, "[gs] native: PS2X_NATIVE_TITLE_SMOOTH: not built in, ignored\n");
            m_smooth.tried = true;
#else
            if (!m_smooth.tried)
            {
                m_smooth.tried = true;
                std::vector<uint32_t> words((sizeof(kGsSmoothCsSpirv) + 3) / 4);
                std::memcpy(words.data(), kGsSmoothCsSpirv, sizeof(kGsSmoothCsSpirv));
                VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
                smi.codeSize = sizeof(kGsSmoothCsSpirv);
                smi.pCode = words.data();
                // a module or a pipeline that cannot be made leaves the title screen as it is, it does not stop the present
                const auto ignored = [](const char *call, VkResult result)
                {
                    std::fprintf(stderr, "[gs] native: PS2X_NATIVE_TITLE_SMOOTH: %s failed (%s), ignored\n", call, resultName(result));
                    return false;
                };
                VkResult r = vk.vkCreateShaderModule(m_device, &smi, nullptr, &m_smooth.module);
                if (r != VK_SUCCESS)
                {
                    m_smooth.module = VK_NULL_HANDLE;
                    return ignored("vkCreateShaderModule", r);
                }
                VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
                ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
                ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
                ci.stage.module = m_smooth.module;
                ci.stage.pName = "cs_smooth";
                ci.layout = m_mergeLayout;
                if ((r = vk.vkCreateComputePipelines(m_device, m_pipeCache, 1, &ci, nullptr, &m_smooth.pipe)) != VK_SUCCESS)
                {
                    m_smooth.pipe = VK_NULL_HANDLE;
                    return ignored("vkCreateComputePipelines", r);
                }
                std::fprintf(stderr, "[gs] native: PS2X_NATIVE_TITLE_SMOOTH: the title screen's colour steps are smoothed\n");
            }
#endif
            return m_smooth.pipe != VK_NULL_HANDLE;
        }

        void VulkanDevice::smoothPass(VkDescriptorSet set, VkTexture &from, const PresentMerge &merge)
        {
            ++m_smooth.pictures;
            barrier(m_cmd, from, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL); // after the merge's write
            vk.vkCmdBindPipeline(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_smooth.pipe);
            vk.vkCmdBindDescriptorSets(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_mergeLayout, 0, 1, &set, 0, nullptr);
            const uint32_t size[4] = {merge.width, merge.height, std::max(merge.scale, 1u) * 80u / 3u, 0u}; // the reach: 27 pixels of the game's own picture
            vk.vkCmdPushConstants(m_cmd, m_mergeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(size), size);
            vk.vkCmdDispatch(m_cmd, (merge.width + 7u) / 8u, (merge.height + 7u) / 8u, 1);
        }

        void VulkanDevice::fxaaBind(VkDescriptorSet set, VkTexture &scratch, VkTexture &image)
        {
            const VkDescriptorImageInfo images[3] = {{VK_NULL_HANDLE, scratch.view, VK_IMAGE_LAYOUT_GENERAL},
                                                     {VK_NULL_HANDLE, scratch.view, VK_IMAGE_LAYOUT_GENERAL}, // not read
                                                     {VK_NULL_HANDLE, image.view, VK_IMAGE_LAYOUT_GENERAL}};
            VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            wr.dstSet = set;
            wr.descriptorCount = 3;
            wr.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            wr.pImageInfo = images;
            vk.vkUpdateDescriptorSets(m_device, 1, &wr, 0, nullptr);
        }

        void VulkanDevice::fxaaPass(VkDescriptorSet set, VkTexture &scratch, const PresentMerge &merge)
        {
            const uint32_t width = merge.width, height = merge.height;
            ++m_fxaa.pictures;
            m_fxaa.kept += merge.fxaaKeepUi ? 1u : 0u;
            barrier(m_cmd, scratch, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL); // after the merge's write
            vk.vkCmdBindPipeline(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_fxaa.pipe);
            vk.vkCmdBindDescriptorSets(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_mergeLayout, 0, 1, &set, 0, nullptr);
            uint32_t size[32] = {width, height, merge.fxaaKeepUi ? 1u : 0u, 0u};
            std::memcpy(size + 4, merge.uiCells, sizeof(merge.uiCells));
            static_assert(sizeof(size) == 128 && sizeof(merge.uiCells) == 112);
            vk.vkCmdPushConstants(m_cmd, m_mergeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(size), size);
            vk.vkCmdDispatch(m_cmd, (width + 7u) / 8u, (height + 7u) / 8u, 1);
        }

        // ---- PS2X_NATIVE_PRESENT_SHARP (gs_sharp.hlsl) ----

        // PS2X_NATIVE_PRESENT_SHARP_FAST (sharp-cheap-1206, on by default; =0 turns it off): a picture shrunk on one axis and magnified
        // on the other (the height and the width with Aspect=stretch at 3x on 1080p, 2x on 720p) goes through one Lanczos-3 pass along
        // the shrunk axis into an unclamped float16 picture, and the present's linear blit magnifies the other axis and clamps
        // (ps2x_present_sharp::halfPath: not when the shrink is under 1.1x, and not without the float16 formats: today's passes);
        // every other case keeps today's passes. Shader not built in (an older macOS prebuilt dir): off. Read once.
        static bool sharpFastOn()
        {
#ifdef TOA_RENDER_SHARP_FAST
            static const bool on = []
            {
                const char *v = std::getenv("PS2X_NATIVE_PRESENT_SHARP_FAST");
#ifdef __APPLE__
                // off by default on Apple (12-07): on MoltenVK it is max 5 off today's passes (1 elsewhere) and slower; =1 turns it on
                return v && v[0] == '1' && !v[1];
#else
                return !(v && v[0] == '0' && !v[1]);
#endif
            }();
            return on;
#else
            return false;
#endif
        }

        bool VulkanDevice::sharpReady()
        {
            static const bool started = [] { const char *v = std::getenv("PS2X_NATIVE_PRESENT_SHARP"); return v && *v == '1'; }();
            const int live = live::presentSharp.load(std::memory_order_relaxed); // overlay-1212: the panel's switch
            const bool on = live < 0 ? started : live == 1;
            if (static int shown = -1; live >= 0 && live != shown) // the present that takes a panel switch first
            {
                shown = live;
                std::fprintf(stderr, "[gs] native present sharp: %s (set in the settings panel)\n", live == 1 ? "on" : "off");
            }
            if (!on || !m_mergeLayout)
                return false;
#ifdef TOA_RENDER_NO_SHARP_SPIRV
            std::call_once(m_sharp.once, [] { std::fprintf(stderr, "[gs] native: PS2X_NATIVE_PRESENT_SHARP: not built in, ignored\n"); });
            return false;
#else
            std::call_once(m_sharp.once, [this]
            {
                // a module, a pipeline or sets that cannot be made leave the knob off (the plain blit), they do not stop the present
                const auto ignored = [](const char *call, VkResult result)
                { std::fprintf(stderr, "[gs] native: PS2X_NATIVE_PRESENT_SHARP: %s failed (%s), ignored\n", call, resultName(result)); };
                std::vector<uint32_t> words((sizeof(kGsSharpCsSpirv) + 3) / 4);
                std::memcpy(words.data(), kGsSharpCsSpirv, sizeof(kGsSharpCsSpirv));
                VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
                smi.codeSize = sizeof(kGsSharpCsSpirv);
                smi.pCode = words.data();
                VkResult r = vk.vkCreateShaderModule(m_device, &smi, nullptr, &m_sharp.module);
                if (r != VK_SUCCESS)
                {
                    m_sharp.module = VK_NULL_HANDLE;
                    return ignored("vkCreateShaderModule", r);
                }
                VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
                ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
                ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
                ci.stage.module = m_sharp.module;
                ci.stage.pName = "cs_sharp";
                ci.layout = m_mergeLayout;
                if ((r = vk.vkCreateComputePipelines(m_device, m_pipeCache, 1, &ci, nullptr, &m_sharp.pipe)) != VK_SUCCESS)
                {
                    m_sharp.pipe = VK_NULL_HANDLE;
                    return ignored("vkCreateComputePipelines", r);
                }
                const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 6u * kMaxSlots};
                VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
                pi.maxSets = 2 * kMaxSlots;
                pi.poolSizeCount = 1;
                pi.pPoolSizes = &size;
                if ((r = vk.vkCreateDescriptorPool(m_device, &pi, nullptr, &m_sharp.pool)) != VK_SUCCESS)
                {
                    m_sharp.pool = VK_NULL_HANDLE;
                    return ignored("vkCreateDescriptorPool", r);
                }
                VkDescriptorSetLayout layouts[2 * kMaxSlots];
                std::fill(layouts, layouts + 2 * kMaxSlots, m_mergeSetLayout);
                VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                ai.descriptorPool = m_sharp.pool;
                ai.descriptorSetCount = 2 * kMaxSlots;
                ai.pSetLayouts = layouts;
                if ((r = vk.vkAllocateDescriptorSets(m_device, &ai, m_sharp.sets)) != VK_SUCCESS)
                {
                    std::fill(m_sharp.sets, m_sharp.sets + 2 * kMaxSlots, VkDescriptorSet{VK_NULL_HANDLE});
                    return ignored("vkAllocateDescriptorSets", r);
                }
#ifdef TOA_RENDER_SHARP_FAST
                if (!sharpFastOn())
                    std::fprintf(stderr, "[gs] native: PS2X_NATIVE_PRESENT_SHARP_FAST=0: today's two passes for a picture shrunk on one axis and magnified on the other\n");
                else
                {
                    // a module or pipeline that cannot be made: the float16 path falls back to today's passes
                    const auto make = [&](const void *code, size_t bytes, const char *entry, VkShaderModule &module, VkPipeline &pipe)
                    {
                        std::vector<uint32_t> w((bytes + 3) / 4);
                        std::memcpy(w.data(), code, bytes);
                        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
                        mi.codeSize = bytes;
                        mi.pCode = w.data();
                        VkResult made = vk.vkCreateShaderModule(m_device, &mi, nullptr, &module);
                        if (made != VK_SUCCESS)
                        {
                            module = VK_NULL_HANDLE;
                            return made;
                        }
                        VkComputePipelineCreateInfo pci = ci;
                        pci.stage.module = module;
                        pci.stage.pName = entry;
                        if ((made = vk.vkCreateComputePipelines(m_device, m_pipeCache, 1, &pci, nullptr, &pipe)) != VK_SUCCESS)
                            pipe = VK_NULL_HANDLE;
                        return made;
                    };
                    // The float16 picture: R16G16B16A16_SFLOAT as a storage image, a blit source and linearly filtered, and the
                    // swapchain's format as a blit target. PS2X_NATIVE_TEST_SHARP_NO_F16=1 (test only) acts as if one were missing.
                    // Missing: a picture shrunk on one axis and magnified on the other keeps today's two passes.
                    VkFormatProperties hp{}, sp{};
                    vk.vkGetPhysicalDeviceFormatProperties(m_physical, VK_FORMAT_R16G16B16A16_SFLOAT, &hp);
                    vk.vkGetPhysicalDeviceFormatProperties(m_physical, m_swapFormat, &sp);
                    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
                    const char *const noHalf = std::getenv("PS2X_NATIVE_TEST_SHARP_NO_F16");
                    const char *missing = noHalf && noHalf[0] == '1' && !noHalf[1]                     ? "PS2X_NATIVE_TEST_SHARP_NO_F16=1"
                                          : (hp.optimalTilingFeatures & need) != need                 ? "R16G16B16A16_SFLOAT as a storage image, blit source or linear filter"
                                          : !(sp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) ? "the swapchain format as a blit target"
                                                                                                        : nullptr;
                    if (!missing && (r = make(kGsSharpF16CsSpirv, sizeof(kGsSharpF16CsSpirv), "cs_sharp", m_sharp.moduleHalf, m_sharp.pipeHalf)) != VK_SUCCESS)
                        missing = "the float16 pipeline";
                    m_sharp.half = !missing;
                    if (missing)
                        std::fprintf(stderr, "[gs] native: PS2X_NATIVE_PRESENT_SHARP_FAST: no %s, a picture shrunk on one axis and magnified on the other keeps today's two passes\n",
                                     missing);
                    else
                        std::fprintf(stderr, "[gs] native: PS2X_NATIVE_PRESENT_SHARP_FAST (on; =0 turns it off): a picture shrunk on one axis (1.1x or more) and magnified on "
                                             "the other goes through one Lanczos-3 pass into a float16 picture, then the linear blit\n");
                    // PS2X_NATIVE_TEST_SHARP_FUSED=1 (test only, cost data): such a picture goes instead through one cs_sharp pass over
                    // both axes at the rectangle's size (Lanczos-3 x the linear tap pair, rgba8)
                    const char *const fusedEnv = std::getenv("PS2X_NATIVE_TEST_SHARP_FUSED");
                    m_sharp.fusedTest = fusedEnv && fusedEnv[0] == '1' && !fusedEnv[1];
                    if (m_sharp.fusedTest)
                        std::fprintf(stderr, "[gs] native: PS2X_NATIVE_TEST_SHARP_FUSED=1: one cs_sharp pass over both axes instead (test)\n");
                }
#else
                std::fprintf(stderr, "[gs] native: PS2X_NATIVE_PRESENT_SHARP_FAST: not built in (no gs_sharp_f16 shader), today's two passes\n");
#endif
                std::fprintf(stderr, "[gs] native: PS2X_NATIVE_PRESENT_SHARP=1: the window present shrinks the picture with Lanczos-3\n");
            });
            return m_sharp.pipe && m_sharp.sets[0];
#endif
        }

        // ---- nft-warp (gs_warp.hlsl) ----

        void VulkanDevice::warpMemoryBarrier(VkCommandBuffer cmd)
        {
            VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
            mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
            mb.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            mb.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            di.memoryBarrierCount = 1;
            di.pMemoryBarriers = &mb;
            vk.vkCmdPipelineBarrier2(cmd, &di);
        }

        bool VulkanDevice::warpInit()
        {
            if (m_warp.tried)
                return m_warp.ok;
            m_warp.tried = true;
#ifdef TOA_RENDER_NO_WARP_SPIRV
            return false;
#else
            VkResult r;
            VkDescriptorSetLayoutBinding b[8]{};
            for (uint32_t i = 0; i < 8; ++i)
            {
                b[i].binding = i;
                b[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                b[i].descriptorCount = 1;
                b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            }
            VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            li.bindingCount = 8;
            li.pBindings = b;
            if ((r = vk.vkCreateDescriptorSetLayout(m_device, &li, nullptr, &m_warp.setLayout)) != VK_SUCCESS)
                return fail("vkCreateDescriptorSetLayout (warp)", r);
            VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, 32};
            VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
            pli.setLayoutCount = 1;
            pli.pSetLayouts = &m_warp.setLayout;
            pli.pushConstantRangeCount = 1;
            pli.pPushConstantRanges = &range;
            if ((r = vk.vkCreatePipelineLayout(m_device, &pli, nullptr, &m_warp.layout)) != VK_SUCCESS)
                return fail("vkCreatePipelineLayout (warp)", r);
            struct Code
            {
                const unsigned char *code;
                size_t size;
                const char *entry;
            };
            // PS2X_FRAME_RATE_WARP_REAL=1 / 2 (battle-smooth-1128, default off): the shows use cs_warp's WARP_NEAR variant (the nearer
            // real picture on moving pixels the flow does not carry); unset, the seventh pipeline is not made and nothing changes.
            const char *realEnv = std::getenv("PS2X_FRAME_RATE_WARP_REAL");
            bool nearWanted = realEnv && (realEnv[0] == '1' || realEnv[0] == '2') && realEnv[1] == '\0';
#ifdef TOA_RENDER_NO_WARP_NEAR_SPIRV
            if (nearWanted)
                std::fprintf(stderr, "[gs] native warp: PS2X_FRAME_RATE_WARP_REAL: the pixel part is not built in (the prebuilt SPIR-V has no gs_warp_near), ignored\n");
            nearWanted = false;
            const unsigned char *nearCode = nullptr;
            const size_t nearSize = 0;
#else
            const unsigned char *nearCode = kGsWarpNearSpirv;
            const size_t nearSize = sizeof(kGsWarpNearSpirv);
#endif
            const Code codes[7] = {{kGsWarpLumaSpirv, sizeof(kGsWarpLumaSpirv), "cs_luma"},
                                   {kGsWarpFlow1Spirv, sizeof(kGsWarpFlow1Spirv), "cs_flow1"},
                                   {kGsWarpFlow2Spirv, sizeof(kGsWarpFlow2Spirv), "cs_flow2"},
                                   {kGsWarpFlowfiltSpirv, sizeof(kGsWarpFlowfiltSpirv), "cs_flowfilt"},
                                   {kGsWarpWarpSpirv, sizeof(kGsWarpWarpSpirv), "cs_warp"},
                                   {kGsWarpFadeSpirv, sizeof(kGsWarpFadeSpirv), "cs_fade"},
                                   {nearCode, nearSize, "cs_warp"}};
            for (int i = 0; i < (nearWanted ? 7 : 6); ++i)
            {
                std::vector<uint32_t> words((codes[i].size + 3) / 4);
                std::memcpy(words.data(), codes[i].code, codes[i].size);
                VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
                smi.codeSize = codes[i].size;
                smi.pCode = words.data();
                if ((r = vk.vkCreateShaderModule(m_device, &smi, nullptr, &m_warp.modules[i])) != VK_SUCCESS)
                    return fail("vkCreateShaderModule (warp)", r);
                VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
                ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
                ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
                ci.stage.module = m_warp.modules[i];
                ci.stage.pName = codes[i].entry;
                ci.layout = m_warp.layout;
                if ((r = vk.vkCreateComputePipelines(m_device, m_pipeCache, 1, &ci, nullptr, &m_warp.pipes[i])) != VK_SUCCESS)
                    return fail("vkCreateComputePipelines (warp)", r);
            }
            if (nearWanted)
            {
                m_warp.showPipe = 6;
                std::fprintf(stderr, "[gs] native warp: PS2X_FRAME_RATE_WARP_REAL=%c: moving pixels the flow does not carry show the nearer real picture\n", realEnv[0]);
            }
            constexpr uint32_t sets = kFlights + kMaxSlots;
            VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 8u * sets};
            VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            pi.maxSets = sets;
            pi.poolSizeCount = 1;
            pi.pPoolSizes = &size;
            if ((r = vk.vkCreateDescriptorPool(m_device, &pi, nullptr, &m_warp.pool)) != VK_SUCCESS)
                return fail("vkCreateDescriptorPool (warp)", r);
            VkDescriptorSetLayout layouts[sets];
            for (VkDescriptorSetLayout &l : layouts)
                l = m_warp.setLayout;
            VkDescriptorSet all[sets];
            VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            ai.descriptorPool = m_warp.pool;
            ai.descriptorSetCount = sets;
            ai.pSetLayouts = layouts;
            if ((r = vk.vkAllocateDescriptorSets(m_device, &ai, all)) != VK_SUCCESS)
                return fail("vkAllocateDescriptorSets (warp)", r);
            for (uint32_t i = 0; i < kFlights; ++i)
                m_warp.keepSets[i] = all[i];
            for (uint32_t i = 0; i < kMaxSlots; ++i)
                m_warp.showSets[i] = all[kFlights + i];
            m_warp.ok = true;
            std::fprintf(stderr, "[gs] native warp: the Vulkan warp pipelines are ready (PS2X_FRAME_RATE_WARP)\n");
            return true;
#endif
        }

        // The ring and the flow images at the output size (made again when the size changes; the kept pictures are then gone).
        bool VulkanDevice::warpImages(uint32_t width, uint32_t height)
        {
            if (m_warp.ring[0] && m_warp.width == width && m_warp.height == height)
                return true;
            m_warp.width = m_warp.height = 0; // a remake that fails half way is never taken for a whole set
            const VkImageUsageFlags storage = VK_IMAGE_USAGE_STORAGE_BIT;
            for (int i = 0; i < 2; ++i)
            {
                m_warp.ring[i] = createImage(width, height, VK_FORMAT_R8G8B8A8_UNORM, storage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
                m_warp.luma[i] = createImage(320, 224, VK_FORMAT_R32_SFLOAT, storage, VK_IMAGE_ASPECT_COLOR_BIT);
                if (!m_warp.ring[i] || !m_warp.luma[i])
                    return false;
            }
            m_warp.coarse = createImage(20, 15, VK_FORMAT_R32G32B32A32_SINT, storage, VK_IMAGE_ASPECT_COLOR_BIT);
            m_warp.fine = createImage(40, 28, VK_FORMAT_R32G32B32A32_SFLOAT, storage, VK_IMAGE_ASPECT_COLOR_BIT);
            m_warp.fineMed = createImage(40, 28, VK_FORMAT_R32G32B32A32_SFLOAT, storage, VK_IMAGE_ASPECT_COLOR_BIT);
            if (!m_warp.coarse || !m_warp.fine || !m_warp.fineMed)
                return false;
            m_warp.width = width;
            m_warp.height = height;
            m_warp.latest = -1;
            m_warp.count = 0;
            return true;
        }

        // The eight storage images of gs_warp.hlsl: F0, F1, the output, the luma grids of F0 / F1 (ring indexes a, b), the flow.
        void VulkanDevice::warpBind(VkDescriptorSet set, VkTexture &f0, VkTexture &f1, VkTexture &out, int a, int b)
        {
            const VkImageView views[8] = {f0.view, f1.view, out.view, m_warp.luma[a]->view, m_warp.luma[b]->view,
                                          m_warp.coarse->view, m_warp.fine->view, m_warp.fineMed->view};
            VkDescriptorImageInfo infos[8];
            VkWriteDescriptorSet wr[8];
            for (uint32_t i = 0; i < 8; ++i)
            {
                infos[i] = {VK_NULL_HANDLE, views[i], VK_IMAGE_LAYOUT_GENERAL};
                wr[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                wr[i].dstSet = set;
                wr[i].dstBinding = i;
                wr[i].descriptorCount = 1;
                wr[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                wr[i].pImageInfo = &infos[i];
            }
            vk.vkUpdateDescriptorSets(m_device, 8, wr, 0, nullptr);
        }

        // PresentMerge::warp = 1: the field merged into the ring (not shown), its luma and the flow against the previous picture.
        PresentResult VulkanDevice::warpKeep(const PresentMerge &merge)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::Present);
            m_op = DeviceCounters::OpOther;
            if (!m_mergePipeline || m_recording)
            {
                m_error = "Vulkan: warp keep without exact mode, or inside a frame";
                return PresentResult::Failed;
            }
            if (!merge.width || !merge.height)
                return PresentResult::Skipped;
            VkTexture *sources[2] = {nullptr, nullptr};
            for (uint32_t c = 0; c < 2; ++c)
            {
                const MergeCircuit &circuit = merge.circuits[c];
                if (!circuit.source)
                    continue;
                auto &t = static_cast<VkTexture &>(*circuit.source);
                if (t.format != Format::R32U || circuit.hdiv <= 0 || circuit.vdiv <= 0)
                {
                    m_error = "Vulkan: warp keep from a texture that is not an exact-mode target";
                    return PresentResult::Failed;
                }
                sources[c] = &t;
            }
            if (!sources[0] && !sources[1])
                return PresentResult::Skipped;
            if (!sources[0])
                sources[0] = sources[1];
            if (!sources[1])
                sources[1] = sources[0];
            const bool warpReady = warpInit();
            if (!warpReady || !warpImages(merge.width, merge.height))
            {
                if (warpReady && merge.movieUpscale && m_a4k)
                {
                    a4kOff("the 2x warp pictures could not be made");
                    a4kFreeImages(); // give the memory back for the old size
                    m_error.clear(); // not the renderer's failure: this present is skipped, the next one is the old size
                    return PresentResult::Skipped;
                }
                if (m_error.empty())
                    m_error = "Vulkan: the warp images could not be made";
                return PresentResult::Failed;
            }
            VkTexture *scratch = nullptr; // PresentMerge::fxaa: the merge writes it, fxaaPass the picture
            // PS2X_MOVIE_UPSCALE: the merge writes the movie at the renderer's scale into the pass's own image, the pass the picture
            VkDescriptorSet a4kSet = VK_NULL_HANDLE;
            const bool a4k = merge.movieUpscale && m_a4k && m_a4k->set && m_a4k->w1 * 2u == merge.width && m_a4k->h1 * 2u == merge.height &&
                             m_a4k->scale == std::max(merge.scale, 1u);
            if (merge.movieUpscale && !a4k)
                return PresentResult::Skipped; // not ready for this size (the back end asks movieUpscaleReady first): not expected
            const uint32_t mergeW = a4k ? m_a4k->w1 * m_a4k->scale : merge.width, mergeH = a4k ? m_a4k->h1 * m_a4k->scale : merge.height;
            if (!a4k && merge.fxaa && !fxaaScratch(merge.width, merge.height, scratch))
                return PresentResult::Failed;
            const bool fxaaOn = scratch != nullptr;
            const bool smoothOn = !a4k && merge.smooth && smoothReady();
            if (smoothOn && !scratch && !passScratch(merge.width, merge.height, scratch))
                return PresentResult::Failed;
            const bool bothOn = fxaaOn && smoothOn; // the merge writes the picture itself then
            if (a4k)
                scratch = m_a4k->merged.get();
            const uint32_t setCount = 1u + (fxaaOn ? 1u : 0u) + (smoothOn ? 1u : 0u);
            if (m_texelsSets + 2u * setCount > kTexelsSets && (m_site = WaitSite::PresentTexelsSets, !drain()))
                return PresentResult::Failed;
            const VkDescriptorSetLayout setLayouts[3] = {m_mergeSetLayout, m_mergeSetLayout, m_mergeSetLayout};
            VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            ai.descriptorPool = m_texelsPool;
            ai.descriptorSetCount = setCount;
            ai.pSetLayouts = setLayouts;
            VkDescriptorSet sets[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
            VkResult r = vk.vkAllocateDescriptorSets(m_device, &ai, sets);
            const VkDescriptorSet set = sets[0];
            if (r != VK_SUCCESS)
            {
                fail("vkAllocateDescriptorSets (warp merge)", r);
                return PresentResult::Failed;
            }
            m_texelsSets += 2u * setCount;
            const int idx = m_warp.count == 0 ? 0 : (m_warp.latest ^ 1);
            const int old = m_warp.count == 0 ? idx : m_warp.latest;
            // Tests (PS2X_WARP_HOLDOUT=1): every second picture after the first two is merged into the spare ring image only (read
            // back by PS2X_WARP_DUMP) and not kept: the shows then warp the pictures on its two sides, so the held-out one is the truth.
            static const bool holdoutKnob = std::getenv("PS2X_WARP_HOLDOUT") && *std::getenv("PS2X_WARP_HOLDOUT") == '1';
            const bool hold = holdoutKnob && m_warp.count >= 2 && (++m_warp.holdSeq & 1u) != 0u;
            VkTexture &image = *m_warp.ring[idx];
            const VkDescriptorImageInfo images[3] = {{VK_NULL_HANDLE, sources[0]->view, VK_IMAGE_LAYOUT_GENERAL},
                                                     {VK_NULL_HANDLE, sources[1]->view, VK_IMAGE_LAYOUT_GENERAL},
                                                     {VK_NULL_HANDLE, scratch && !bothOn ? scratch->view : image.view, VK_IMAGE_LAYOUT_GENERAL}};
            VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            wr.dstSet = set;
            wr.descriptorCount = 3;
            wr.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            wr.pImageInfo = images;
            vk.vkUpdateDescriptorSets(m_device, 1, &wr, 0, nullptr);
            if (fxaaOn)
                fxaaBind(sets[1], *scratch, image);
            if (smoothOn)
                fxaaBind(sets[setCount - 1u], bothOn ? image : *scratch, bothOn ? *scratch : image);
            if (a4k && !a4kTargetSet(image, a4kSet))
                return PresentResult::Skipped; // said once; the next present is the plain one

            MergeConstants k{};
            auto circuitConstants = [](const MergeCircuit &c, int32_t *rect, uint32_t *div)
            {
                rect[0] = c.dx;
                rect[1] = c.dy;
                rect[2] = c.dw;
                rect[3] = c.dh;
                div[0] = (static_cast<uint32_t>(c.hdiv) & 0xFFFFu) | (static_cast<uint32_t>(c.vdiv) << 16);
                div[1] = (c.dbx & 0xFFFFu) | (c.dby << 16);
                div[2] = c.originY;
                div[3] = (c.source ? 1u : 0u) | ((c.format & 3u) << 1);
            };
            circuitConstants(merge.circuits[0], k.rect1, k.div1);
            circuitConstants(merge.circuits[1], k.rect2, k.div2);
            k.origin[0] = merge.x0;
            k.origin[1] = merge.y0;
            k.origin[2] = merge.hstep;
            k.origin[3] = merge.vstep;
            k.size[0] = mergeW;
            k.size[1] = mergeH;
            k.size[2] = std::max(merge.scale, 1u);
            k.size[3] = (merge.mmod ? 1u : 0u) | (merge.slbg ? 2u : 0u) | ((merge.alp & 0xFFu) << 8);
            k.bgcolor = merge.bgcolor;

            if (!commands())
                return PresentResult::Failed;
            const VkImageLayout layout0 = sources[0]->layout, layout1 = sources[1]->layout;
            markGpu(kWarpKindBase); // merge into the ring (with its barriers)
            barrier(m_cmd, *sources[0], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            if (sources[1] != sources[0])
                barrier(m_cmd, *sources[1], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            for (VkTexture *t : {m_warp.ring[0].get(), m_warp.ring[1].get(), m_warp.luma[0].get(), m_warp.luma[1].get(), m_warp.coarse.get(),
                                 m_warp.fine.get(), m_warp.fineMed.get()})
                if (t->layout != VK_IMAGE_LAYOUT_GENERAL)
                    barrier(m_cmd, *t, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            if (scratch)
            {
                scratch->layout = VK_IMAGE_LAYOUT_UNDEFINED; // its last contents are not needed
                barrier(m_cmd, *scratch, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            }
            vk.vkCmdBindPipeline(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, mergePipelineFor(k));
            vk.vkCmdBindDescriptorSets(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_mergeLayout, 0, 1, &set, 0, nullptr);
            vk.vkCmdPushConstants(m_cmd, m_mergeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(k), &k);
            vk.vkCmdDispatch(m_cmd, (mergeW + 7u) / 8u, (mergeH + 7u) / 8u, 1);
            if (smoothOn)
                smoothPass(sets[setCount - 1u], bothOn ? image : *scratch, merge);
            if (fxaaOn)
                fxaaPass(sets[1], *scratch, merge);
            if (a4k)
                a4kRecord(a4kSet);
            if (sources[1] != sources[0])
                barrier(m_cmd, *sources[1], VK_IMAGE_ASPECT_COLOR_BIT, layout1);
            barrier(m_cmd, *sources[0], VK_IMAGE_ASPECT_COLOR_BIT, layout0);
            warpMemoryBarrier(m_cmd);

            // luma of the new picture, then the flow against the previous one (F1 = the new picture, F0 = the previous).
            if (!hold)
            {
            VkDescriptorSet ws = m_warp.keepSets[m_flight % kFlights];
            warpBind(ws, *m_warp.ring[old], image, image, old, idx);
            vk.vkCmdBindDescriptorSets(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_warp.layout, 0, 1, &ws, 0, nullptr);
            struct
            {
                int32_t size[4];
                float p[4];
            } wc{{int32_t(merge.width), int32_t(merge.height), 320, 224}, {1.0f, 2.0f, 14.0f, 1.0f}};
            vk.vkCmdPushConstants(m_cmd, m_warp.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(wc), &wc);
            markGpu(kWarpKindBase + 1u);
            vk.vkCmdBindPipeline(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_warp.pipes[0]);
            vk.vkCmdDispatch(m_cmd, 320u / 8u, 224u / 8u, 1);
            if (m_warp.count >= 1)
            {
                warpMemoryBarrier(m_cmd);
                markGpu(kWarpKindBase + 2u);
                vk.vkCmdBindPipeline(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_warp.pipes[5]); // a fade between the two? (row 14 of coarse)
                vk.vkCmdDispatch(m_cmd, 1u, 1u, 1);
                warpMemoryBarrier(m_cmd);
                vk.vkCmdBindPipeline(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_warp.pipes[1]);
                vk.vkCmdDispatch(m_cmd, 20u, 14u, 1);
                warpMemoryBarrier(m_cmd);
                markGpu(kWarpKindBase + 3u);
                vk.vkCmdBindPipeline(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_warp.pipes[2]);
                vk.vkCmdDispatch(m_cmd, 40u, 28u, 1);
                warpMemoryBarrier(m_cmd);
                markGpu(kWarpKindBase + 4u);
                vk.vkCmdBindPipeline(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_warp.pipes[3]);
                vk.vkCmdDispatch(m_cmd, 5u, 4u, 1);
            }
            m_warp.latest = idx;
            m_warp.count = std::min(2u, m_warp.count + 1u);
            if (static const bool trace = std::getenv("PS2X_WARP_TRACE") != nullptr; trace)
                std::fprintf(stderr, "[warp-trace] keep idx %d old %d count %u\n", idx, old, m_warp.count);
            }
            if (merge.readback)
            {
                // Tests: the kept picture read back (the ring picture goes back to GENERAL in the commands that follow).
                const Rect whole{0, 0, static_cast<int32_t>(merge.width), static_cast<int32_t>(merge.height)};
                barrier(m_cmd, image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                const bool ok = readback(image, whole, *merge.readback);
                if (!ok || !commands())
                    return PresentResult::Failed;
                barrier(m_cmd, image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            }
            if ((m_site = WaitSite::Present, ++m_sites.presents, m_flushNow = true, !submit())) // L1: the field's flush
                return PresentResult::Failed;
            return PresentResult::Skipped;
        }

        // PresentMerge::warp = 2: the in-between at warpT from the ring into the window (the newest picture itself at t = 1).
        PresentResult VulkanDevice::warpShow(const PresentMerge &merge)
        {
            ClassScope clsScope_(m_cls, NativeDeviceClasses::Present);
            m_op = DeviceCounters::OpOther;
            if (!m_surface || !m_presentPool || !m_warp.ok || m_warp.count == 0 || m_warp.latest < 0 || merge.width != m_warp.width ||
                merge.height != m_warp.height || !merge.areaWidth || !merge.areaHeight)
                return PresentResult::Skipped;
            using PhaseClock = std::chrono::steady_clock;
            auto ms = [](PhaseClock::time_point a, PhaseClock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
            m_phases = {};
            m_retireMs = 0;
            const auto phase0 = PhaseClock::now();
            PresentSlot &slot = m_slots[m_slot];
            if (!slotReady(slot, merge.width, merge.height))
            {
                if (merge.movieUpscale && m_a4k && !slot.submitted) // the slot's fence was fine: its 2x images failed
                {
                    a4kOff("the 2x picture could not be made");
                    a4kFreeImages(); // give the memory back for the old size
                    m_error.clear(); // not the renderer's failure: this present is skipped, the next one is the old size
                    return PresentResult::Skipped;
                }
                return PresentResult::Failed;
            }
            const auto phase1 = PhaseClock::now();
            m_phases.slot = ms(phase0, phase1);
            m_warpCopy = merge.warpT >= 0.999f || m_warp.count < 2;
            if (static const bool trace = std::getenv("PS2X_WARP_TRACE") != nullptr; trace)
                std::fprintf(stderr, "[warp-trace] show t %.3f latest %d count %u copy %d\n", merge.warpT, m_warp.latest, m_warp.count, m_warpCopy ? 1 : 0);
            m_warpT = merge.warpT;
            if (!m_warpCopy)
            {
                m_warpSet = m_warp.showSets[&slot - m_slots];
                const int newest = m_warp.latest, older = m_warp.latest ^ 1;
                warpBind(m_warpSet, *m_warp.ring[older], *m_warp.ring[newest], *slot.image, older, newest);
            }
            if (merge.readback)
            {
                // Tests (PS2X_NATIVE_DUMP-like readers): the same pass once more in the frame's commands, then read back.
                if (!commands())
                    return PresentResult::Failed;
                VkTexture &out = m_warpCopy ? *m_warp.ring[m_warp.latest] : *slot.image;
                if (!m_warpCopy)
                {
                    out.layout = VK_IMAGE_LAYOUT_UNDEFINED;
                    barrier(m_cmd, out, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
                    warpMemoryBarrier(m_cmd);
                    struct
                    {
                        int32_t size[4];
                        float p[4];
                    } k{{int32_t(merge.width), int32_t(merge.height), 320, 224}, {m_warpT, 2.0f, 14.0f, 1.0f}};
                    vk.vkCmdBindPipeline(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_warp.pipes[m_warp.showPipe]);
                    vk.vkCmdBindDescriptorSets(m_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_warp.layout, 0, 1, &m_warpSet, 0, nullptr);
                    vk.vkCmdPushConstants(m_cmd, m_warp.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(k), &k);
                    vk.vkCmdDispatch(m_cmd, (merge.width + 7u) / 8u, (merge.height + 7u) / 8u, 1);
                }
                barrier(m_cmd, out, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                const Rect whole{0, 0, static_cast<int32_t>(merge.width), static_cast<int32_t>(merge.height)};
                const bool ok = readback(out, whole, *merge.readback);
                if (m_warpCopy)
                    out.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; // brought back to GENERAL below
                if (!ok)
                    return PresentResult::Failed;
                if (m_warpCopy && !commands())
                    return PresentResult::Failed;
                if (m_warpCopy)
                {
                    barrier(m_cmd, out, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
                    if ((m_site = WaitSite::Present, ++m_sites.presents, !submit()))
                        return PresentResult::Failed;
                }
            }
            uint32_t index = 0;
            overlayWant(merge.overlay);
            m_showNoWait = !m_warpCopy; // show thread: an in-between is skipped when no acquired image is ready; the newest picture waits for one
            const PresentResult acquired = acquireImage(slot, merge.areaWidth, merge.areaHeight, merge.vsync, index);
            m_showNoWait = false;
            const auto phase3 = PhaseClock::now();
            m_phases.acquire = ms(phase1, phase3);
            if (acquired != PresentResult::Shown)
                return acquired;
            m_warpMode = 2;
            const PresentResult shown = showSlot(slot, index, merge.width, merge.height, merge.areaWidth, merge.areaHeight, merge.dst, nullptr, merge.overlay);
            m_warpMode = 0;
            m_phases.queue = ms(phase3, PhaseClock::now());
            return shown;
        }

        PresentResult VulkanDevice::showSlot(PresentSlot &slot, uint32_t index, uint32_t width, uint32_t height, uint32_t areaWidth,
                                             uint32_t areaHeight, const Rect &dst, const void *rgba, const OverlayList *overlay)
        {
            VkResult r;
            // n3 S5c: drawn only with something to draw, into a swapchain made for it; else nothing below changes.
            bool drawOverlay = overlay && !overlay->commands.empty() && !m_overlayOff &&
                               (m_swapUsage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && overlayValid(*overlay) && overlayObjects(index);
            if (rgba)
            {
                std::memcpy(slot.staging.mapped, rgba, static_cast<size_t>(VkDeviceSize(width) * height * 4u));
                vmaFlushAllocation(m_allocator, slot.staging.allocation, 0, VK_WHOLE_SIZE);
            }

            // pace-lite-1220 probe: the stamps of this slot's last show (its fence is done: the slot is recorded again)
            const uint32_t liteSlot = static_cast<uint32_t>(&slot - m_slots);
            if (!m_lite.tried && m_timingPool && !m_timingBar)
            {
                m_lite.tried = true;
                VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
                qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
                qi.queryCount = 4u * kMaxSlots;
                if (vk.vkCreateQueryPool(m_device, &qi, nullptr, &m_lite.pool) != VK_SUCCESS)
                    m_lite.pool = VK_NULL_HANDLE;
            }
            if (m_lite.pool && m_lite.pending[liteSlot])
            {
                m_lite.pending[liteSlot] = false;
                uint64_t t[4] = {};
                if (vk.vkGetQueryPoolResults(m_device, m_lite.pool, 4u * liteSlot, 4u, sizeof t, t, sizeof t[0], VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
                {
                    const auto d = [&](int a, int b) { return static_cast<double>((t[b] - t[a]) & m_timingMask) * m_timingPeriod / 1e6; };
                    const int k = m_lite.warp[liteSlot] ? 1 : 0;
                    ++m_lite.n[k];
                    m_lite.warpMs[k] += d(0, 1);
                    m_lite.sharpMs[k] += d(1, 2);
                    m_lite.restMs[k] += d(2, 3);
                    m_lite.allMs[k] += d(0, 3);
                }
            }
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            if ((r = vk.vkBeginCommandBuffer(slot.cmd, &bi)) != VK_SUCCESS)
            {
                fail("vkBeginCommandBuffer (present)", r);
                showEntryLost(slot);
                return PresentResult::Failed;
            }
            const bool liteStamp = m_lite.pool != VK_NULL_HANDLE && m_warpMode == 2;
            if (liteStamp)
            {
                vk.vkCmdResetQueryPool(slot.cmd, m_lite.pool, 4u * liteSlot, 4u);
                vk.vkCmdWriteTimestamp2(slot.cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, m_lite.pool, 4u * liteSlot);
            }
            if (drawOverlay)
                drawOverlay = overlayUpload(slot, *overlay);
            VkTexture &source = (m_warpMode == 2 && m_warpCopy && m_warp.latest >= 0) ? *m_warp.ring[m_warp.latest] : *slot.image;
            if (m_warpMode == 2 && !m_warpCopy)
            {
                // nft-warp: the in-between at t from the ring into the slot's image (its commands: the present's GPU timing covers it).
                source.layout = VK_IMAGE_LAYOUT_UNDEFINED; // its last contents are not needed
                barrier(slot.cmd, source, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
                warpMemoryBarrier(slot.cmd); // the keep's submission wrote the ring and the flow
                struct
                {
                    int32_t size[4];
                    float p[4];
                } k{{int32_t(width), int32_t(height), 320, 224}, {m_warpT, 2.0f, 14.0f, 1.0f}};
                vk.vkCmdBindPipeline(slot.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_warp.pipes[m_warp.showPipe]);
                vk.vkCmdBindDescriptorSets(slot.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_warp.layout, 0, 1, &m_warpSet, 0, nullptr);
                vk.vkCmdPushConstants(slot.cmd, m_warp.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(k), &k);
                vk.vkCmdDispatch(slot.cmd, (width + 7u) / 8u, (height + 7u) / 8u, 1);
            }
            if (liteStamp)
                vk.vkCmdWriteTimestamp2(slot.cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, m_lite.pool, 4u * liteSlot + 1u);
            if (rgba)
            {
                source.layout = VK_IMAGE_LAYOUT_UNDEFINED; // its last contents are not needed
                barrier(slot.cmd, source, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                VkBufferImageCopy copy{};
                copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                copy.imageExtent = {width, height, 1};
                vk.vkCmdCopyBufferToImage(slot.cmd, slot.staging.buffer, source.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
            }
            // Merged by presentMerged's submission (done): the barrier only orders its writes before the blit.
            barrier(slot.cmd, source, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

            const VkImage target = m_swapImages[index];
            auto targetBarrier = [&](VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess)
            {
                VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
                b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                b.srcAccessMask = from == VK_IMAGE_LAYOUT_UNDEFINED                  ? VK_ACCESS_2_NONE
                                  : from == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL ? VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT
                                                                                     : VK_ACCESS_2_TRANSFER_WRITE_BIT;
                b.dstStageMask = dstStage;
                b.dstAccessMask = dstAccess;
                b.oldLayout = from;
                b.newLayout = to;
                b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.image = target;
                b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                di.imageMemoryBarrierCount = 1;
                di.pImageMemoryBarriers = &b;
                vk.vkCmdPipelineBarrier2(slot.cmd, &di);
            };
            // The fit rectangle is in the area's pixels; the swapchain can differ from the area for a moment (a resize
            // between the size read and the swapchain): scaled to it, then clipped.
            auto scaled = [](int32_t v, uint32_t to, uint32_t from)
            { return static_cast<int32_t>(static_cast<int64_t>(v) * static_cast<int64_t>(to) / static_cast<int64_t>(from)); };
            const int32_t x0 = std::clamp(scaled(dst.x0, m_swapExtent.width, areaWidth), 0, int32_t(m_swapExtent.width));
            const int32_t y0 = std::clamp(scaled(dst.y0, m_swapExtent.height, areaHeight), 0, int32_t(m_swapExtent.height));
            const int32_t x1 = std::clamp(scaled(dst.x1, m_swapExtent.width, areaWidth), 0, int32_t(m_swapExtent.width));
            const int32_t y1 = std::clamp(scaled(dst.y1, m_swapExtent.height, areaHeight), 0, int32_t(m_swapExtent.height));
            targetBarrier(VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                          VK_ACCESS_2_TRANSFER_WRITE_BIT);
            // pace-lite-1220 G3: a picture that covers the whole image (no bars) leaves nothing of the clear: no clear then.
            if (paceLiteOn() && x0 == 0 && y0 == 0 && x1 == int32_t(m_swapExtent.width) && y1 == int32_t(m_swapExtent.height))
                ++m_lite.clearsSkipped;
            else
            {
                ++m_lite.clears;
                const VkClearColorValue black{{0.0f, 0.0f, 0.0f, 1.0f}};
                const VkImageSubresourceRange whole{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                vk.vkCmdClearColorImage(slot.cmd, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &whole);
                targetBarrier(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                              VK_ACCESS_2_TRANSFER_WRITE_BIT);
            }
            if (x1 > x0 && y1 > y0)
            {
                // PS2X_NATIVE_PRESENT_REDUCE=1 (test, default off): a LINEAR blit of more than 2:1 reads only 2x2 texels per output pixel and skips the rest
                // (a 2.6:1 downscale of the 3x picture showed alternate-row banding on MoltenVK). Halve first, per axis, with exact 2:1 LINEAR blits
                // (= box averages) into the slot's reduce images until the rest is at most 2:1, then blit as before.
                static const bool reduceOn = [] { const char *v = std::getenv("PS2X_NATIVE_PRESENT_REDUCE"); return v && *v == '1'; }();
                VkTexture *from = &source;
                uint32_t rw = width, rh = height;
                const uint32_t dw = static_cast<uint32_t>(x1 - x0), dh = static_cast<uint32_t>(y1 - y0);
                // PS2X_NATIVE_PRESENT_SHARP=1 (on by default with the native renderer, main.cpp): shrunk on an axis -> Lanczos-3 at the
                // rectangle's size (cs_sharp, a pass per axis that changes: the width first, then the height), then the blit below is
                // 1:1. The picture (the slot's image or the warp's ring) is a storage image whenever the merge pipeline exists.
                // PS2X_NATIVE_PRESENT_SHARP_FAST (on by default, =0 off): shrunk on one axis (1.1x or more) and magnified on the other ->
                // one pass along the shrunk axis into an unclamped float16 picture (m_sharp.half), and the blit below magnifies the
                // other axis with the same 2-tap linear filter cs_sharp computes for it otherwise and clamps after it, as the two
                // passes do. PS2X_NATIVE_TEST_SHARP_FUSED=1 (test only): such a picture through one cs_sharp pass over both axes at
                // the rectangle's size instead.
                bool sharpDone = false;
                if (m_linearBlit && (width > dw || height > dh) && sharpReady())
                {
                    const bool fast = sharpFastOn();
                    const bool magnify = fast && (width < dw || height < dh); // shrunk on one axis, magnified on the other
                    const bool fused = magnify && m_sharp.fusedTest;          // PS2X_NATIVE_TEST_SHARP_FUSED=1 (test only)
                    const bool half = magnify && !fused && m_sharp.half && ps2x_present_sharp::halfPath(width, height, dw, dh);
                    const uint32_t ow = half && width < dw ? width : dw, oh = half && height < dh ? height : dh; // cs_sharp's output size
                    // shrunk and magnified on today's two passes (under 1.1x, or no float16): today's pipeline, byte for byte
                    const VkPipeline sharpPipe = half ? m_sharp.pipeHalf : m_sharp.pipe;
                    const bool both = !half && !fused && width != dw && height != dh;
                    const auto image = [&](std::unique_ptr<VkTexture> &t, uint32_t w, uint32_t h, VkFormat format)
                    {
                        if (!t || t->width != w || t->height != h)
                            t = createImage(w, h, format, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
                        return t.get();
                    };
                    VkTexture *const out = half ? image(slot.sharpHalf, ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT) : image(slot.sharp, dw, dh, VK_FORMAT_R8G8B8A8_UNORM);
                    VkTexture *const row = both ? image(slot.sharpRow, dw, height, VK_FORMAT_R8G8B8A8_UNORM) : nullptr;
                    if (out && (row || !both))
                    {
                        const size_t base = 2 * static_cast<size_t>(&slot - m_slots);
                        const auto pass = [&](VkDescriptorSet set, VkTexture &in, VkTexture &to, uint32_t iw, uint32_t ih, uint32_t ow, uint32_t oh)
                        {
                            const VkDescriptorImageInfo images[3] = {{VK_NULL_HANDLE, in.view, VK_IMAGE_LAYOUT_GENERAL},
                                                                     {VK_NULL_HANDLE, to.view, VK_IMAGE_LAYOUT_GENERAL}, // not read
                                                                     {VK_NULL_HANDLE, to.view, VK_IMAGE_LAYOUT_GENERAL}};
                            VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                            wr.dstSet = set;
                            wr.descriptorCount = 3;
                            wr.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                            wr.pImageInfo = images;
                            vk.vkUpdateDescriptorSets(m_device, 1, &wr, 0, nullptr);
                            barrier(slot.cmd, in, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
                            to.layout = VK_IMAGE_LAYOUT_UNDEFINED; // its last contents are not needed
                            barrier(slot.cmd, to, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
                            vk.vkCmdBindPipeline(slot.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, sharpPipe);
                            vk.vkCmdBindDescriptorSets(slot.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_mergeLayout, 0, 1, &set, 0, nullptr);
                            const int32_t size[4] = {int32_t(iw), int32_t(ih), int32_t(ow), int32_t(oh)};
                            vk.vkCmdPushConstants(slot.cmd, m_mergeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(size), size);
                            vk.vkCmdDispatch(slot.cmd, (ow + 7u) / 8u, (oh + 7u) / 8u, 1);
                        };
                        if (both)
                        {
                            pass(m_sharp.sets[base], source, *row, width, height, dw, height);
                            pass(m_sharp.sets[base + 1], *row, *out, dw, height, dw, dh);
                        }
                        else
                            pass(m_sharp.sets[base], source, *out, width, height, ow, oh);
                        barrier(slot.cmd, *out, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                        from = out;
                        rw = ow;
                        rh = oh;
                        sharpDone = true;
                        // a line per new size pair (a window resize), at most 8
                        static std::atomic<uint64_t> said{0};
                        static std::atomic<int> lines{0};
                        const uint64_t key = (uint64_t(width) << 48) | (uint64_t(height) << 32) | (uint64_t(dw) << 16) | uint64_t(dh);
                        if (said.exchange(key) != key && lines.fetch_add(1) < 8)
                        {
                            if (half)
                                std::fprintf(stderr, "[gs] native present: Lanczos-3 of %ux%u into a float16 %ux%u, then the blit to %ux%u (PS2X_NATIVE_PRESENT_SHARP_FAST)\n",
                                             width, height, ow, oh, dw, dh);
                            else if (fused)
                                std::fprintf(stderr, "[gs] native present: Lanczos-3 x linear of %ux%u into %ux%u, one pass (PS2X_NATIVE_TEST_SHARP_FUSED)\n",
                                             width, height, dw, dh);
                            else
                                std::fprintf(stderr, "[gs] native present: Lanczos-3 of %ux%u into %ux%u%s (PS2X_NATIVE_PRESENT_SHARP)\n", width, height, dw, dh,
                                             both ? ", two passes" : "");
                        }
                    }
                }
                for (uint32_t level = 0; !sharpDone && reduceOn && m_linearBlit && level < 3 && (rw > 2u * dw || rh > 2u * dh); ++level)
                {
                    const uint32_t nw = rw > 2u * dw ? (rw + 1u) / 2u : rw, nh = rh > 2u * dh ? (rh + 1u) / 2u : rh;
                    std::unique_ptr<VkTexture> &r = slot.reduce[level];
                    if (!r || r->width != nw || r->height != nh)
                        r = createImage(nw, nh, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
                    if (!r)
                        break;
                    barrier(slot.cmd, *r, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                    VkImageBlit half{};
                    half.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                    half.srcOffsets[1] = {int32_t(rw), int32_t(rh), 1};
                    half.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                    half.dstOffsets[1] = {int32_t(nw), int32_t(nh), 1};
                    vk.vkCmdBlitImage(slot.cmd, from->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, r->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &half, VK_FILTER_LINEAR);
                    barrier(slot.cmd, *r, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                    from = r.get();
                    rw = nw;
                    rh = nh;
                    static bool said = false;
                    if (!said)
                    {
                        said = true;
                        std::fprintf(stderr, "[gs] native present: reducing %ux%u into %ux%u by halving (PS2X_NATIVE_PRESENT_REDUCE)\n", width, height, dw, dh);
                    }
                }
                if (liteStamp)
                    vk.vkCmdWriteTimestamp2(slot.cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, m_lite.pool, 4u * liteSlot + 2u);
                VkImageBlit blit{};
                blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                blit.srcOffsets[1] = {int32_t(rw), int32_t(rh), 1};
                blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                blit.dstOffsets[0] = {x0, y0, 0};
                blit.dstOffsets[1] = {x1, y1, 1};
                vk.vkCmdBlitImage(slot.cmd, from->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                                  &blit, m_linearBlit ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
            }
            if (&source != slot.image.get())
                barrier(slot.cmd, source, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL); // the ring picture goes back to its layout
            if (drawOverlay)
            {
                targetBarrier(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                              VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                              VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
                overlayDraw(slot, index, *overlay);
                targetBarrier(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                              VK_ACCESS_2_NONE);
            }
            else
                targetBarrier(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                              VK_ACCESS_2_NONE);
            if (liteStamp)
            {
                vk.vkCmdWriteTimestamp2(slot.cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, m_lite.pool, 4u * liteSlot + 3u);
                m_lite.warp[liteSlot] = !m_warpCopy;
            }
            if ((r = vk.vkEndCommandBuffer(slot.cmd)) != VK_SUCCESS)
            {
                fail("vkEndCommandBuffer (present)", r);
                unsubmittedGarbage(slot);
                showEntryLost(slot);
                return PresentResult::Failed;
            }

            const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.waitSemaphoreCount = 1;
            si.pWaitSemaphores = slot.viaThread ? &m_acqSems[slot.acqSem] : &slot.acquired;
            si.pWaitDstStageMask = &waitStage;
            const uint32_t pair = kFlights + static_cast<uint32_t>(&slot - m_slots);
            const VkCommandBuffer timed[3] = {m_timingBegin[pair], slot.cmd, m_timingEnd[pair]};
            const bool timing = timingNow();
            si.commandBufferCount = timing ? 3u : 1u;
            si.pCommandBuffers = timing ? timed : &slot.cmd;
            si.signalSemaphoreCount = 1;
            si.pSignalSemaphores = &m_renderDone[index];
            // queue_ms split for frames.csv (qsubmit_ms, qpresent_ms): this submit and vkQueuePresentKHR alone.
            const auto submitFrom = std::chrono::steady_clock::now();
            if ((r = vk.vkResetFences(m_device, 1, &slot.fence)) == VK_SUCCESS)
            {
                std::unique_lock<std::mutex> qlk = lockQueue();
                r = vk.vkQueueSubmit(m_queue, 1, &si, slot.fence);
                qlk = {};
                if (m_showWanted)
                    noteSubmit(submitFrom);
            }
            if (r != VK_SUCCESS)
            {
                fail("vkQueueSubmit (present)", r);
                ++m_a4kSubmitFails; // PS2X_MOVIE_UPSCALE: its timing reads are not trusted
                unsubmittedGarbage(slot);
                showEntryLost(slot);
                return PresentResult::Failed;
            }
            if (timing)
                m_timingPending[pair] = true;
            if (liteStamp)
                m_lite.pending[liteSlot] = (x1 > x0 && y1 > y0); // submitted; stamp 2 sits in the blit branch
            const auto presentFrom = std::chrono::steady_clock::now();
            m_phases.queueSubmit = std::chrono::duration<double, std::milli>(presentFrom - submitFrom).count();
            slot.submitted = true;
            m_slot = (m_slot + 1u) % m_slotCount;
            if (slot.viaThread)
            {
                // The presenter thread presents it (at the show's target time, paced); an acquired image is always presented.
                ShowJob job;
                job.image = {index, slot.acqSem};
                job.panel = presentCarriesPanel(); // play-hang-1221
                const double target = warpShowTarget().exchange(-1.0);
                job.targetMs = target;
                job.paced = target > 0.0;
                job.gapMs = warpShowGap().exchange(-1.0); // fps-cap-1214 D1: the present spacing (< 0: the minimum gap only)
                if (const double gridPost = presentGridPost() ? warpShowGridPostGap().load(std::memory_order_relaxed) : -1.0; gridPost > 0.0)
                {
                    // fps-cap-1214 N1: every post on the GS thread's grid: at least one spacing after the previous post's target; a post
                    // without a target (the ordinary present) gets one, so nothing reaches the presenter unpaced (back to back with the
                    // previous present: the mailbox drops one) and the presenter's own floor (D1) applies to it too.
                    const double last = warpShowGridPostLast().load(std::memory_order_relaxed);
                    double at = target > 0.0 ? target : std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
                    if (last > 0.0 && at < last + gridPost)
                    {
                        at = last + gridPost;
                        m_gridPostMoved.fetch_add(1, std::memory_order_relaxed);
                    }
                    if (target <= 0.0)
                    {
                        m_gridPostUntargeted.fetch_add(1, std::memory_order_relaxed);
                        const int src = warpShowSource().exchange(0, std::memory_order_relaxed);
                        m_untargetedBy[src >= 0 && src <= 4 ? src : 0].fetch_add(1, std::memory_order_relaxed);
                    }
                    else
                        warpShowSource().store(0, std::memory_order_relaxed);
                    job.targetMs = at;
                    job.paced = true;
                    job.endGrid = true; // N1b
                    if (job.gapMs <= 0.0)
                        job.gapMs = gridPost;
                    warpShowGridPostLast().store(at, std::memory_order_relaxed);
                }
                warpShowPostedViaThread() = true;         // fps-cap-1214 D3: a post, counted when the presenter shows it
                slot.viaThread = false; // the semaphore id stays in slot.acqSem until the slot's fence is done
                m_phases.queuePresent = m_showLastWall.load(std::memory_order_relaxed) / 1000.0; // the presenter's previous call
                m_phases.queuePresentCpu = m_showLastCpu.load(std::memory_order_relaxed) / 1000.0;
                m_show.post(job);
                {
                    // F2: the in-betweens the wrapper left out for this window (GS thread only), into the stamp file as 'L' rows
                    std::vector<double> &late = warpShowLateSkips();
                    if (!late.empty())
                    {
                        const double now = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
                        for (const double t : late)
                            m_show.noteSkip(now, t, 'L');
                        late.clear();
                    }
                }
                ++m_presentStats.shown;
                return PresentResult::Shown;
            }

            VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
            pi.waitSemaphoreCount = 1;
            pi.pWaitSemaphores = &m_renderDone[index];
            pi.swapchainCount = 1;
            pi.pSwapchains = &m_swapchain;
            pi.pImageIndices = &index;
            const int64_t presentCpuFrom = threadCpuNow(); // qpresent_cpu_ms: driver work or a wait (n4c-3)
            r = vk.vkQueuePresentKHR(m_queue, &pi);
            m_phases.queuePresent = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - presentFrom).count();
            m_phases.queuePresentCpu = threadCpuMs(presentCpuFrom, threadCpuNow());
            if (r == VK_SUBOPTIMAL_KHR)
            {
                suboptimal();
                ++m_presentStats.shown;
                return PresentResult::Shown;
            }
            if (r == VK_ERROR_OUT_OF_DATE_KHR)
            {
                m_swapDirty = true;
                ++m_presentStats.presentOutOfDate;
                return PresentResult::Skipped;
            }
            if (r != VK_SUCCESS)
            {
                fail("vkQueuePresentKHR", r);
                return PresentResult::Failed;
            }
            ++m_presentStats.shown;
            return PresentResult::Shown;
        }

        void VulkanDevice::overlayFail(const char *what, const std::string &keepError)
        {
            const std::string why = what ? std::string(what) : m_error;
            m_error = keepError; // the present goes on: its error stays as it was
            if (!m_overlayOff)
                std::fprintf(stderr, "[gs] native: Vulkan overlay off (%s); the host UI is not drawn\n", why.c_str());
            m_overlayOff = true;
        }

        // A present that failed before its submit: this slot's fence never covers the overlay textures it dropped. The
        // other slot's submission, when there is one, is the last that can still use them (the queue runs in order, and
        // only presents use overlay textures); with none in flight nothing does and they go now.
        // PS2X_NATIVE_FRAME_TIMING=1: the query pool and the stamp command buffers (none without the knob, or where the
        // graphics queue has no timestamps: then the line says so and only the CPU numbers are there).
        // The frame-rate wrapper's probe precheck needs the GPU ms per field (PS2X_FRAME_RATE_OBSERVE_MEDIAN=1 with PS2X_FRAME_RATE > 60):
        // the timestamps then come on alone, without the CPU observer and the log lines (PS2X_NATIVE_FRAME_TIMING=1 and up keep both).
        // Without any of these (60 fps, field60 off) they are there for the FPS bar's GPU field, stamped only while the bar shows.
        void VulkanDevice::initTiming()
        {
            const bool logs = nativeFrameTimingOn();
            if (!logs)
            {
                const char *om = std::getenv("PS2X_FRAME_RATE_OBSERVE_MEDIAN");
                const char *ws = std::getenv("PS2X_WARP_STAMPS");
                m_timingBar = !(ws && *ws == '1') && !(om && *om == '1' && (nativeFrameRate() > 60u || fieldBetweenArmed60()));
            }
            VkPhysicalDeviceProperties p;
            vk.vkGetPhysicalDeviceProperties(m_physical, &p);
            uint32_t qcount = 0;
            vk.vkGetPhysicalDeviceQueueFamilyProperties(m_physical, &qcount, nullptr);
            std::vector<VkQueueFamilyProperties> families(qcount);
            vk.vkGetPhysicalDeviceQueueFamilyProperties(m_physical, &qcount, families.data());
            const uint32_t bits = m_queueFamily < qcount ? families[m_queueFamily].timestampValidBits : 0u;
            if (bits == 0u || p.limits.timestampPeriod <= 0.0f)
            {
                nativeGpuTiming().state = 2;
                if (logs)
                    std::fprintf(stderr, "[gs] native frame timing: the graphics queue has no timestamps, CPU numbers only\n");
                return;
            }
            VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
            {
                const char *ws = std::getenv("PS2X_WARP_STAMPS"); // nft-warp: the per-op stamps (no CPU class timers) without PS2X_NATIVE_FRAME_TIMING=5
                m_stamps = (logs && nativeGpuKindsOn()) || (ws && *ws == '1');
            }
            qi.queryCount = 2u * kTimingPairs + (m_stamps ? kFlights * kStampMax : 0u);
            VkQueryPool pool = VK_NULL_HANDLE;
            VkResult r = vk.vkCreateQueryPool(m_device, &qi, nullptr, &pool);
            VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            cai.commandPool = m_pool;
            cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cai.commandBufferCount = kTimingPairs;
            if (r == VK_SUCCESS)
                r = vk.vkAllocateCommandBuffers(m_device, &cai, m_timingBegin);
            if (r == VK_SUCCESS)
                r = vk.vkAllocateCommandBuffers(m_device, &cai, m_timingEnd);
            for (uint32_t i = 0; i < kTimingPairs && r == VK_SUCCESS; ++i)
            {
                VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                if ((r = vk.vkBeginCommandBuffer(m_timingBegin[i], &bi)) != VK_SUCCESS)
                    break;
                vk.vkCmdResetQueryPool(m_timingBegin[i], pool, 2u * i, 2u);
                if (m_stamps && i < kFlights)
                    vk.vkCmdResetQueryPool(m_timingBegin[i], pool, stampBase(i), kStampMax);
                vk.vkCmdWriteTimestamp2(m_timingBegin[i], VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, pool, 2u * i);
                if ((r = vk.vkEndCommandBuffer(m_timingBegin[i])) != VK_SUCCESS || (r = vk.vkBeginCommandBuffer(m_timingEnd[i], &bi)) != VK_SUCCESS)
                    break;
                vk.vkCmdWriteTimestamp2(m_timingEnd[i], VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, pool, 2u * i + 1u);
                r = vk.vkEndCommandBuffer(m_timingEnd[i]);
            }
            if (r != VK_SUCCESS)
            {
                if (pool)
                    vk.vkDestroyQueryPool(m_device, pool, nullptr);
                m_stamps = false;
                nativeGpuTiming().state = 2;
                if (logs)
                    std::fprintf(stderr, "[gs] native frame timing: timestamp queries failed (%d), CPU numbers only\n", static_cast<int>(r));
                return;
            }
            m_timingPool = pool;
            m_timingPeriod = p.limits.timestampPeriod;
            m_timingMask = bits >= 64u ? ~0ull : ((1ull << bits) - 1ull);
            nativeGpuTiming().state = 1;
            if (logs)
                std::fprintf(stderr, "[gs] native frame timing: GPU timestamps on (Vulkan, %.3f ns per tick, %u bits%s)\n", m_timingPeriod, bits,
                             m_stamps ? "; op-kind stamps on (R0e, PS2X_NATIVE_FRAME_TIMING=5)" : "");
            if (m_timingBar)
                return; // the bar needs no flush-to-end measure
            // L1: the GPU clock at a flush (VK_EXT_calibrated_timestamps, the device time domain).
            if (m_calibratedWanted)
            {
                const auto domainsOf = reinterpret_cast<PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsEXT>(
                    vk.vkGetInstanceProcAddr(m_instance, "vkGetPhysicalDeviceCalibrateableTimeDomainsEXT"));
                const auto calibrated = reinterpret_cast<PFN_vkGetCalibratedTimestampsEXT>(vk.vkGetDeviceProcAddr(m_device, "vkGetCalibratedTimestampsEXT"));
                uint32_t n = 0;
                std::vector<VkTimeDomainEXT> domains;
                if (domainsOf && calibrated && domainsOf(m_physical, &n, nullptr) == VK_SUCCESS && n)
                {
                    domains.resize(n);
                    if (domainsOf(m_physical, &n, domains.data()) == VK_SUCCESS)
                        domains.resize(n);
                    else
                        domains.clear();
                }
                if (std::find(domains.begin(), domains.end(), VK_TIME_DOMAIN_DEVICE_EXT) != domains.end())
                    m_calibrated = calibrated;
                std::fprintf(stderr, "[gs] native submit chunks: flush-to-end measure %s\n",
                             m_calibrated ? "on (VK_EXT_calibrated_timestamps, device time domain)" : "off (no device time domain)");
            }
            if (m_chunkMs > 0.0 && !m_calibrated)
            {
                // The late-show policy reads the flush to end while the chunks are on: without it, as before.
                m_chunkMs = 0.0;
                std::fprintf(stderr, "[gs] native submit chunks: off, the GPU timestamps are on but the flush-to-end measure is not (VK_EXT_calibrated_timestamps)\n");
            }
            nativeGpuTiming().chunkMode = m_chunkMs > 0.0 ? 1 : 0;
        }

        void VulkanDevice::readTiming(uint32_t pair)
        {
            if (pair >= kTimingPairs || !m_timingPending[pair])
                return;
            m_timingPending[pair] = false;
            uint64_t t[2] = {};
            const VkResult r = vk.vkGetQueryPoolResults(m_device, m_timingPool, 2u * pair, 2u, sizeof t, t, sizeof t[0], VK_QUERY_RESULT_64_BIT);
            NativeGpuTiming &g = nativeGpuTiming();
            if (r != VK_SUCCESS)
            {
                ++g.untimed;
                return;
            }
            const uint64_t ticks = (t[1] - t[0]) & m_timingMask;
            const uint64_t spanNs = static_cast<uint64_t>(static_cast<double>(ticks) * m_timingPeriod);
            g.ns += spanNs;
            ++g.timed;
            (pair < kFlights ? g.flightNs : g.presentNs) += spanNs;
            ++(pair < kFlights ? g.flightCount : g.presentCount);
            if (pair < kFlights && toa_lbgpu::g_mode > 0) // level B only: knob off takes no lock (g_mode is set before the GS threads start)
                toa_lbgpu::noteFlight(spanNs);
            if (pair < kFlights && m_pairKind[pair] == 1)
            {
                g.chunkNs += spanNs; // L1: a chunk's own GPU time
                ++g.chunkCount;
            }
            else if (pair < kFlights && m_pairKind[pair] == 2)
            {
                // L1: the flush from its vkQueueSubmit (the GPU clock then) to its end stamp.
                const uint64_t d = (t[1] - m_gpuAtSubmit[pair]) & m_timingMask;
                if (d < (m_timingMask >> 1))
                {
                    const uint64_t postNs = static_cast<uint64_t>(static_cast<double>(d) * m_timingPeriod);
                    g.postNs += postNs;
                    ++g.postCount;
                    g.flushSpanNs += spanNs; // L1: the flush's own GPU time
                    ++g.flushSpanCount;
                    ++g.postHist[std::min<uint64_t>(postNs / 500000u, NativeGpuTiming::kPostBins - 1)];
                    if (postNs > g.postMaxNs.load(std::memory_order_relaxed))
                        g.postMaxNs.store(postNs, std::memory_order_relaxed);
                }
            }
            if (pair < kFlights)
                m_pairKind[pair] = 0;
            if (m_stamps)
            {
                if (pair < kFlights)
                {
                    const uint32_t n = m_stampN[pair];
                    m_stampN[pair] = 0;
                    uint64_t s[kStampMax];
                    if (n && n <= kStampMax &&
                        vk.vkGetQueryPoolResults(m_device, m_timingPool, stampBase(pair), n, n * sizeof s[0], s, sizeof s[0], VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
                    {
                        const auto since = [&](uint64_t from, uint64_t to) {
                            return static_cast<uint64_t>(static_cast<double>((to - from) & m_timingMask) * m_timingPeriod);
                        };
                        g.kindNs[NativeGpuTiming::kGpuKindStart] += since(t[0], s[0]);
                        ++g.kindSegs[NativeGpuTiming::kGpuKindStart];
                        for (uint32_t i = 0; i < n; ++i)
                        {
                            const uint8_t kind = m_stampKind[pair][i];
                            if (kind >= kWarpKindBase && kind < kWarpKindBase + 8u)
                            {
                                g.warpNs[kind - kWarpKindBase] += since(s[i], i + 1 < n ? s[i + 1] : t[1]);
                                ++g.warpSegs[kind - kWarpKindBase];
                                continue;
                            }
                            const uint8_t k = kind < NativeGpuTiming::kGpuKindStart ? kind : 0;
                            g.kindNs[k] += since(s[i], i + 1 < n ? s[i + 1] : t[1]);
                            ++g.kindSegs[k];
                        }
                    }
                }
            }
        }

        void VulkanDevice::unsubmittedGarbage(PresentSlot &slot)
        {
            PresentSlot &other = m_slots[(static_cast<uint32_t>(&slot - m_slots) + m_slotCount - 1u) % m_slotCount]; // the slot submitted before
            for (std::unique_ptr<VkTexture> &t : slot.overlayGarbage)
            {
                if (other.submitted)
                    other.overlayGarbage.push_back(std::move(t));
                else
                    freeOverlayTexture(t);
            }
            slot.overlayGarbage.clear();
        }

        void VulkanDevice::freeOverlayTexture(std::unique_ptr<VkTexture> &t)
        {
            if (!t)
                return;
            if (t->set && m_overlayPool)
                vk.vkFreeDescriptorSets(m_device, m_overlayPool, 1, &t->set);
            if (t->view)
                vk.vkDestroyImageView(m_device, t->view, nullptr);
            if (t->image)
                vmaDestroyImage(m_allocator, t->image, t->allocation);
            t.reset();
        }

        bool VulkanDevice::overlayObjects(uint32_t index)
        {
            const std::string keep = m_error;
            VkResult r = VK_SUCCESS;
            if (!m_overlaySetLayout)
            {
                VkSamplerCreateInfo sai{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
                sai.magFilter = sai.minFilter = VK_FILTER_LINEAR;
                sai.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
                sai.addressModeU = sai.addressModeV = sai.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                if ((r = vk.vkCreateSampler(m_device, &sai, nullptr, &m_overlaySampler)) != VK_SUCCESS)
                    return fail("vkCreateSampler (overlay)", r), overlayFail(nullptr, keep), false;
                VkDescriptorSetLayoutBinding bindings[2]{};
                bindings[0].binding = 0;
                bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
                bindings[0].descriptorCount = 1;
                bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
                bindings[1].binding = 1;
                bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
                bindings[1].descriptorCount = 1;
                bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
                bindings[1].pImmutableSamplers = &m_overlaySampler;
                VkDescriptorSetLayoutCreateInfo sli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
                sli.bindingCount = 2;
                sli.pBindings = bindings;
                if ((r = vk.vkCreateDescriptorSetLayout(m_device, &sli, nullptr, &m_overlaySetLayout)) != VK_SUCCESS)
                    return fail("vkCreateDescriptorSetLayout (overlay)", r), overlayFail(nullptr, keep), false;
            }
            if (!m_overlayLayout)
            {
                VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT, 0, 4u * sizeof(float)};
                VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
                pli.setLayoutCount = 1;
                pli.pSetLayouts = &m_overlaySetLayout;
                pli.pushConstantRangeCount = 1;
                pli.pPushConstantRanges = &range;
                if ((r = vk.vkCreatePipelineLayout(m_device, &pli, nullptr, &m_overlayLayout)) != VK_SUCCESS)
                    return fail("vkCreatePipelineLayout (overlay)", r), overlayFail(nullptr, keep), false;
            }
            if (!m_overlayPool)
            {
                // Every live texture plus the two slots' garbage, each at most kOverlayMaxTextures.
                const uint32_t sets = static_cast<uint32_t>(3u * kOverlayMaxTextures);
                const VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, sets}, {VK_DESCRIPTOR_TYPE_SAMPLER, sets}};
                VkDescriptorPoolCreateInfo ppi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
                ppi.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
                ppi.maxSets = sets;
                ppi.poolSizeCount = 2;
                ppi.pPoolSizes = sizes;
                if ((r = vk.vkCreateDescriptorPool(m_device, &ppi, nullptr, &m_overlayPool)) != VK_SUCCESS)
                    return fail("vkCreateDescriptorPool (overlay)", r), overlayFail(nullptr, keep), false;
            }
            const auto module = [&](const unsigned char *code, size_t size, VkShaderModule &out)
            {
                std::vector<uint32_t> words((size + 3) / 4);
                std::memcpy(words.data(), code, size);
                VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
                smi.codeSize = size;
                smi.pCode = words.data();
                return vk.vkCreateShaderModule(m_device, &smi, nullptr, &out);
            };
            if (!m_overlayVs && (r = module(kGsOverlayVsSpirv, sizeof(kGsOverlayVsSpirv), m_overlayVs)) != VK_SUCCESS)
                return fail("vkCreateShaderModule (overlay)", r), overlayFail(nullptr, keep), false;
            if (!m_overlayPs && (r = module(kGsOverlayPsSpirv, sizeof(kGsOverlayPsSpirv), m_overlayPs)) != VK_SUCCESS)
                return fail("vkCreateShaderModule (overlay)", r), overlayFail(nullptr, keep), false;
            // One pipeline for the swapchain's format. A new format comes with a new swapchain, made with the device
            // idle, and no submission since used the old pipeline.
            if (m_overlayPipeline && m_overlayPipelineFormat != m_swapFormat)
            {
                vk.vkDestroyPipeline(m_device, m_overlayPipeline, nullptr);
                m_overlayPipeline = VK_NULL_HANDLE;
            }
            if (!m_overlayPipeline)
            {
                VkPipelineShaderStageCreateInfo stages[2]{};
                stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
                stages[0].module = m_overlayVs;
                stages[0].pName = "vs_overlay";
                stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
                stages[1].module = m_overlayPs;
                stages[1].pName = "ps_overlay";
                const VkVertexInputBindingDescription binding{0, sizeof(OverlayVertex), VK_VERTEX_INPUT_RATE_VERTEX};
                const VkVertexInputAttributeDescription attributes[3] = {
                    {0, 0, VK_FORMAT_R32G32_SFLOAT, static_cast<uint32_t>(offsetof(OverlayVertex, x))},
                    {1, 0, VK_FORMAT_R32G32_SFLOAT, static_cast<uint32_t>(offsetof(OverlayVertex, u))},
                    {2, 0, VK_FORMAT_R8G8B8A8_UNORM, static_cast<uint32_t>(offsetof(OverlayVertex, color))}};
                VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
                vi.vertexBindingDescriptionCount = 1;
                vi.pVertexBindingDescriptions = &binding;
                vi.vertexAttributeDescriptionCount = 3;
                vi.pVertexAttributeDescriptions = attributes;
                VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
                ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
                VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
                vp.viewportCount = 1;
                vp.scissorCount = 1;
                VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
                rs.polygonMode = VK_POLYGON_MODE_FILL;
                rs.cullMode = VK_CULL_MODE_NONE;
                rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
                rs.lineWidth = 1.0f;
                VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
                ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
                VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
                // Straight alpha over the picture, as Dear ImGui's own back ends blend.
                VkPipelineColorBlendAttachmentState blend{};
                blend.blendEnable = VK_TRUE;
                blend.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
                blend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                blend.colorBlendOp = VK_BLEND_OP_ADD;
                blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
                blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                blend.alphaBlendOp = VK_BLEND_OP_ADD;
                blend.colorWriteMask =
                    VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
                VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
                cb.attachmentCount = 1;
                cb.pAttachments = &blend;
                const VkDynamicState dynamics[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
                VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
                dy.dynamicStateCount = 2;
                dy.pDynamicStates = dynamics;
                VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
                rendering.colorAttachmentCount = 1;
                rendering.pColorAttachmentFormats = &m_swapFormat;
                VkGraphicsPipelineCreateInfo gpi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
                gpi.pNext = &rendering;
                gpi.stageCount = 2;
                gpi.pStages = stages;
                gpi.pVertexInputState = &vi;
                gpi.pInputAssemblyState = &ia;
                gpi.pViewportState = &vp;
                gpi.pRasterizationState = &rs;
                gpi.pMultisampleState = &ms;
                gpi.pDepthStencilState = &ds;
                gpi.pColorBlendState = &cb;
                gpi.pDynamicState = &dy;
                gpi.layout = m_overlayLayout;
                if ((r = vk.vkCreateGraphicsPipelines(m_device, m_pipeCache, 1, &gpi, nullptr, &m_overlayPipeline)) != VK_SUCCESS)
                {
                    m_overlayPipeline = VK_NULL_HANDLE;
                    return fail("vkCreateGraphicsPipelines (overlay)", r), overlayFail(nullptr, keep), false;
                }
                m_overlayPipelineFormat = m_swapFormat;
            }
            if (m_swapViews.size() != m_swapImages.size())
            {
                for (VkImageView view : m_swapViews)
                    if (view)
                        vk.vkDestroyImageView(m_device, view, nullptr);
                m_swapViews.assign(m_swapImages.size(), VK_NULL_HANDLE);
            }
            if (index >= m_swapViews.size())
                return false;
            if (!m_swapViews[index])
            {
                VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
                vci.image = m_swapImages[index];
                vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
                vci.format = m_swapFormat;
                vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                if ((r = vk.vkCreateImageView(m_device, &vci, nullptr, &m_swapViews[index])) != VK_SUCCESS)
                {
                    m_swapViews[index] = VK_NULL_HANDLE;
                    return fail("vkCreateImageView (overlay)", r), overlayFail(nullptr, keep), false;
                }
            }
            return true;
        }

        bool VulkanDevice::overlayUpload(PresentSlot &slot, const OverlayList &list)
        {
            const std::string keep = m_error;
            // Copies of textures the host no longer has are dropped (WantDestroy); this slot's fence ends them.
            for (auto it = m_overlayTextures.begin(); it != m_overlayTextures.end();)
            {
                bool live = false;
                for (const OverlayTexture &t : list.textures)
                    live = live || t.id == it->first;
                if (live)
                {
                    ++it;
                    continue;
                }
                slot.overlayGarbage.push_back(std::move(it->second.image));
                it = m_overlayTextures.erase(it);
            }
            // New or changed textures: made (a new size makes a new image), then copied in through the slot's staging.
            struct Copy
            {
                VkTexture *image;
                const OverlayTexture *from;
                VkDeviceSize offset;
            };
            std::vector<Copy> copies;
            VkDeviceSize staged = 0;
            for (const OverlayTexture &t : list.textures)
            {
                OverlayGpuTexture &gpu = m_overlayTextures[t.id];
                if (gpu.image && gpu.version == t.version)
                    continue;
                if (gpu.image && (gpu.image->width != t.width || gpu.image->height != t.height))
                    slot.overlayGarbage.push_back(std::move(gpu.image));
                if (!gpu.image)
                {
                    std::unique_ptr<VkTexture> image = createImage(t.width, t.height, VK_FORMAT_R8G8B8A8_UNORM,
                                                                   VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                                                   VK_IMAGE_ASPECT_COLOR_BIT);
                    if (!image)
                    {
                        m_overlayTextures.erase(t.id);
                        overlayFail(nullptr, keep);
                        return false;
                    }
                    image->release = nullptr; // ended by freeOverlayTexture, after the fence of the slot that drops it
                    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                    dai.descriptorPool = m_overlayPool;
                    dai.descriptorSetCount = 1;
                    dai.pSetLayouts = &m_overlaySetLayout;
                    const VkResult r = vk.vkAllocateDescriptorSets(m_device, &dai, &image->set);
                    if (r != VK_SUCCESS)
                    {
                        image->set = VK_NULL_HANDLE;
                        freeOverlayTexture(image);
                        m_overlayTextures.erase(t.id);
                        fail("vkAllocateDescriptorSets (overlay)", r);
                        overlayFail(nullptr, keep);
                        return false;
                    }
                    VkDescriptorImageInfo info{VK_NULL_HANDLE, image->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                    w.dstSet = image->set;
                    w.dstBinding = 0;
                    w.descriptorCount = 1;
                    w.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
                    w.pImageInfo = &info;
                    vk.vkUpdateDescriptorSets(m_device, 1, &w, 0, nullptr);
                    gpu.image = std::move(image);
                    gpu.version = t.version - 1u; // not uploaded yet
                }
                copies.push_back({gpu.image.get(), &t, staged});
                staged += (VkDeviceSize(t.rgba->size()) + 255u) & ~VkDeviceSize(255u);
            }
            const auto grow = [&](GpuBuffer &b, VkDeviceSize bytes, VkBufferUsageFlags usage)
            {
                if (b.size >= bytes)
                    return true;
                // This slot's last submission is done (slotReady): the old buffer is free.
                freeBuffer(b);
                VkDeviceSize size = 4096;
                while (size < bytes)
                    size *= 2u;
                return allocBuffer(size, usage, false, b);
            };
            if (!copies.empty())
            {
                if (!grow(slot.overlayStaging, staged, VK_BUFFER_USAGE_TRANSFER_SRC_BIT))
                {
                    overlayFail(nullptr, keep);
                    return false;
                }
                for (const Copy &c : copies)
                    std::memcpy(static_cast<uint8_t *>(slot.overlayStaging.mapped) + c.offset, c.from->rgba->data(), c.from->rgba->size());
                vmaFlushAllocation(m_allocator, slot.overlayStaging.allocation, 0, VK_WHOLE_SIZE);
                for (const Copy &c : copies)
                {
                    // The whole image is written: its last contents are not needed. The barrier's first scope also
                    // takes the other slot's draws that may still sample it (same queue, earlier submission).
                    c.image->layout = VK_IMAGE_LAYOUT_UNDEFINED;
                    barrier(slot.cmd, *c.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                    VkBufferImageCopy copy{};
                    copy.bufferOffset = c.offset;
                    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                    copy.imageExtent = {c.from->width, c.from->height, 1};
                    vk.vkCmdCopyBufferToImage(slot.cmd, slot.overlayStaging.buffer, c.image->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                                              &copy);
                    barrier(slot.cmd, *c.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                    m_overlayTextures[c.from->id].version = c.from->version;
                }
            }
            const VkDeviceSize vertexBytes = VkDeviceSize(list.vertices.size()) * sizeof(OverlayVertex);
            const VkDeviceSize indexBytes = VkDeviceSize(list.indices.size()) * sizeof(uint16_t);
            if (!grow(slot.overlayVertices, vertexBytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT) ||
                !grow(slot.overlayIndices, indexBytes, VK_BUFFER_USAGE_INDEX_BUFFER_BIT))
            {
                overlayFail(nullptr, keep);
                return false;
            }
            if (vertexBytes)
                std::memcpy(slot.overlayVertices.mapped, list.vertices.data(), static_cast<size_t>(vertexBytes));
            if (indexBytes)
                std::memcpy(slot.overlayIndices.mapped, list.indices.data(), static_cast<size_t>(indexBytes));
            vmaFlushAllocation(m_allocator, slot.overlayVertices.allocation, 0, VK_WHOLE_SIZE);
            vmaFlushAllocation(m_allocator, slot.overlayIndices.allocation, 0, VK_WHOLE_SIZE);
            return true;
        }

        void VulkanDevice::overlayDraw(PresentSlot &slot, uint32_t index, const OverlayList &list)
        {
            const VkCommandBuffer cmd = slot.cmd;
            VkRenderingAttachmentInfo attachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            attachment.imageView = m_swapViews[index];
            attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; // over the picture
            attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
            ri.renderArea = {{0, 0}, m_swapExtent};
            ri.layerCount = 1;
            ri.colorAttachmentCount = 1;
            ri.pColorAttachments = &attachment;
            vk.vkCmdBeginRendering(cmd, &ri);
            vk.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_overlayPipeline);
            const float w = static_cast<float>(m_swapExtent.width), h = static_cast<float>(m_swapExtent.height);
            const VkViewport viewport{0.0f, 0.0f, w, h, 0.0f, 1.0f};
            vk.vkCmdSetViewport(cmd, 0, 1, &viewport);
            const VkDeviceSize zero = 0;
            vk.vkCmdBindVertexBuffers(cmd, 0, 1, &slot.overlayVertices.buffer, &zero);
            vk.vkCmdBindIndexBuffer(cmd, slot.overlayIndices.buffer, 0, VK_INDEX_TYPE_UINT16);
            // Display units to normalised device coordinates, y up (the vertex shader's -fvk-invert-y flips it).
            const float constants[4] = {2.0f / list.displayWidth, -2.0f / list.displayHeight,
                                        -1.0f - list.displayX * 2.0f / list.displayWidth, 1.0f + list.displayY * 2.0f / list.displayHeight};
            vk.vkCmdPushConstants(cmd, m_overlayLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(constants), constants);
            // Clip rectangles to swapchain pixels; the display area covers the whole image (the window's).
            const float sx = w / list.displayWidth, sy = h / list.displayHeight;
            VkDescriptorSet bound = VK_NULL_HANDLE;
            for (const OverlayCommand &c : list.commands)
            {
                if (c.indexCount == 0)
                    continue;
                const float x0 = std::fmax((c.clip[0] - list.displayX) * sx, 0.0f), y0 = std::fmax((c.clip[1] - list.displayY) * sy, 0.0f);
                const float x1 = std::fmin((c.clip[2] - list.displayX) * sx, w), y1 = std::fmin((c.clip[3] - list.displayY) * sy, h);
                if (!(x1 > x0) || !(y1 > y0))
                    continue;
                const auto found = m_overlayTextures.find(c.texture);
                if (found == m_overlayTextures.end() || !found->second.image)
                    continue;
                const VkRect2D scissor{{static_cast<int32_t>(x0), static_cast<int32_t>(y0)},
                                       {static_cast<uint32_t>(x1 - std::floor(x0)), static_cast<uint32_t>(y1 - std::floor(y0))}};
                if (scissor.extent.width == 0 || scissor.extent.height == 0)
                    continue;
                vk.vkCmdSetScissor(cmd, 0, 1, &scissor);
                if (found->second.image->set != bound)
                {
                    bound = found->second.image->set;
                    vk.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_overlayLayout, 0, 1, &bound, 0, nullptr);
                }
                vk.vkCmdDrawIndexed(cmd, c.indexCount, 1, c.indexOffset, static_cast<int32_t>(c.vertexOffset), 0);
            }
            vk.vkCmdEndRendering(cmd);
        }

        void VulkanDevice::destroyOverlay()
        {
            for (auto &[id, gpu] : m_overlayTextures)
                freeOverlayTexture(gpu.image);
            m_overlayTextures.clear();
            for (PresentSlot &slot : m_slots)
            {
                for (std::unique_ptr<VkTexture> &t : slot.overlayGarbage)
                    freeOverlayTexture(t);
                slot.overlayGarbage.clear();
                freeBuffer(slot.overlayVertices);
                freeBuffer(slot.overlayIndices);
                freeBuffer(slot.overlayStaging);
            }
            if (m_overlayPipeline)
                vk.vkDestroyPipeline(m_device, m_overlayPipeline, nullptr);
            if (m_overlayPool)
                vk.vkDestroyDescriptorPool(m_device, m_overlayPool, nullptr);
            if (m_overlayLayout)
                vk.vkDestroyPipelineLayout(m_device, m_overlayLayout, nullptr);
            if (m_overlaySetLayout)
                vk.vkDestroyDescriptorSetLayout(m_device, m_overlaySetLayout, nullptr);
            if (m_overlaySampler)
                vk.vkDestroySampler(m_device, m_overlaySampler, nullptr);
            if (m_overlayVs)
                vk.vkDestroyShaderModule(m_device, m_overlayVs, nullptr);
            if (m_overlayPs)
                vk.vkDestroyShaderModule(m_device, m_overlayPs, nullptr);
            m_overlayPipeline = VK_NULL_HANDLE;
            m_overlayPool = VK_NULL_HANDLE;
            m_overlayLayout = VK_NULL_HANDLE;
            m_overlaySetLayout = VK_NULL_HANDLE;
            m_overlaySampler = VK_NULL_HANDLE;
            m_overlayVs = m_overlayPs = VK_NULL_HANDLE;
            m_overlayPipelineFormat = VK_FORMAT_UNDEFINED;
            m_swapUsage = 0;
            m_overlayWanted = m_overlayOff = false;
        }

#include "vk_movie_upscale.inc" // PS2X_MOVIE_UPSCALE (anime4k-build-1219)
    }

    std::unique_ptr<Device> createVulkanDevice(const DeviceOptions &options, std::string &error)
    {
        auto device = std::make_unique<VulkanDevice>();
        if (!device->init(options))
        {
            error = device->error();
            return nullptr;
        }
        return device;
    }

    // Level B: bytes into the mapped memory of a VU buffer made by createBuffer(nullptr, ..),
    // and the flush of a written range (no-op on coherent memory). Vulkan only (the back end checks the device).
    void lbgpuWrite(Buffer &buffer, uint32_t offset, const void *data, uint32_t bytes)
    {
        std::memcpy(static_cast<uint8_t *>(static_cast<VkVuBuffer &>(buffer).gpu.mapped) + offset, data, bytes);
    }

    void lbgpuFlush(Buffer &buffer, uint32_t offset, uint32_t bytes)
    {
        if (g_lbAllocator)
            vmaFlushAllocation(g_lbAllocator, static_cast<VkVuBuffer &>(buffer).gpu.allocation, offset, bytes);
    }
}
