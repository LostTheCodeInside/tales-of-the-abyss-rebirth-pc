// Direct3D 12 backend of render_device.h (finding 011): one direct queue, a root signature with the draw constants
// as root constants and one SRV table, pipeline state objects per PipelineKey, dual-source blending, gs_texels.hlsl as
// a compute pipeline, and the vendored D3D12 Memory Allocator. Falls back to WARP when no hardware adapter works.
#include "../render_device.h"
#include "../thread_cpu.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "D3D12MemAlloc.h"

#include "gs_blit_ps_dxil.h"
#include "gs_blit_vs_dxil.h"
#include "gs_draw_ps_dxil.h"
#include "gs_draw_ps_exact_dxil.h"
#include "gs_draw_vs_dxil.h"
#include "gs_draw_vs_vu1_dxil.h"
#include "gs_memory_decode_dxil.h"
#include "gs_memory_load_dxil.h"
#include "gs_memory_merge_dxil.h"
#include "gs_memory_store_dxil.h"
#include "gs_overlay_ps_dxil.h"
#include "gs_overlay_vs_dxil.h"
#include "gs_present_cs_dxil.h"
#include "gs_texels_cs_dxil.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <functional>
#include <unordered_map>
#include <vector>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")

namespace toa::render
{
    namespace
    {
        using Microsoft::WRL::ComPtr;

        constexpr UINT64 kRingSize = 32u << 20u;
        constexpr UINT64 kSpanSize = 16u << 20u; // n5-4 part 2: a vertex span buffer (more if a span asks for it)
        constexpr UINT64 kStagingLimit = 64u << 20u;
        // n4-4 upload arenas (the Vulkan device's): each flight stages its uploads in persistently mapped chunks, used
        // again once the flight's fence is signalled; a full chunk takes the next one (made while every arena together
        // stays under the cap) instead of a submission; an upload larger than a chunk gets a chunk of its own, freed
        // with its flight. PS2X_NATIVE_UPLOAD_ARENA=0: the staging ring of kStagingLimit per flight, as before.
        constexpr UINT64 kArenaChunk = 16u << 20u;
        constexpr UINT64 kArenaCap = 256u << 20u; // all flights' chunks together
        constexpr size_t kArenaKeep = 4u;         // chunks a flight keeps after its fence (64 MB)
        // The shader-visible heap: first the views one submission's work binds by table (two for each exact frame's
        // targets and for each texels dispatch), then textures and VU buffers.
        constexpr UINT kTransientSlots = 2048;
        // Submissions the GPU may still run while the next one records (the Vulkan device's kFlights, n3 S4c flicker
        // item): each has its own command allocator, staging ring, vertex ring and transient views.
        constexpr UINT kFlights = 3;
        constexpr UINT kSrvSlots = 16384 + (kFlights - 1) * kTransientSlots;
        constexpr UINT kTargetSlots = 64;
        constexpr DWORD kFenceTimeoutMs = 10000;

        // n5-5 (PS2X_NATIVE_SWAP_KEEP=1, default off): a new window size (F11) waits only for the GPU to finish the
        // last present's submission (the only one that uses the back buffers) before ResizeBuffers, not for every
        // submission with the open one flushed first.
        bool keepSwapchain()
        {
            static const bool on = [] {
                const char *v = std::getenv("PS2X_NATIVE_SWAP_KEEP");
                return v && *v == '1';
            }();
            return on;
        }
        constexpr UINT64 kGsMemoryBytes = kGsMemoryBufferBytes; // GS memory, the CLUT entries, the merge slots

        // Root constants of gs_texels.hlsl.
        struct TexelsConstants
        {
            int32_t origin[2];
            uint32_t size[2];
            int32_t dest[2];
            uint32_t scale, mode, texa;
        };

        // gs_present.hlsl's root constants (its Constants, 100 bytes), as vk_device.cpp's.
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

        // The swapchain's back buffers (flip model) and how long present waits for the frame latency object at most.
        constexpr UINT kBackBuffers = 3;
        constexpr DWORD kLatencyWaitMs = 100;

        struct D3DTexture final : Texture
        {
            ComPtr<ID3D12Resource> resource;
            ComPtr<D3D12MA::Allocation> allocation;
            D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
            D3D12_GPU_DESCRIPTOR_HANDLE srv{};
            D3D12_CPU_DESCRIPTOR_HANDLE view{}; // RTV or DSV of a target
            bool uav = false;                   // copyTargetToTexture writes it on the GPU
            std::function<void()> release;      // to the device, which keeps it until the work recorded with it is done
            ~D3DTexture() override
            {
                if (release)
                    release();
            }
        };

        struct D3DVuBuffer final : Buffer
        {
            ComPtr<ID3D12Resource> resource;
            ComPtr<D3D12MA::Allocation> allocation;
            D3D12_GPU_DESCRIPTOR_HANDLE srv{};
            std::function<void()> release;
            ~D3DVuBuffer() override
            {
                if (release)
                    release();
            }
        };

        // A free descriptor slot: one given back, else the next unused; UINT_MAX when the heap is full.
        UINT takeSlot(std::vector<UINT> &freed, UINT &used, UINT limit)
        {
            if (!freed.empty())
            {
                const UINT slot = freed.back();
                freed.pop_back();
                return slot;
            }
            return used < limit ? used++ : UINT_MAX;
        }

        std::string narrow(const wchar_t *text)
        {
            std::string out;
            for (; *text; ++text)
                out.push_back(*text < 128 ? static_cast<char>(*text) : '?');
            return out;
        }

        // One command list records uploads, copies, frames and dispatches in order; it goes to the GPU only when the CPU
        // needs a result (readback), when the vertex ring, the staging memory or the transient views are full - a GPU
        // round trip costs far more on a real GPU than the recording. Released resources and their descriptor slots
        // stay until the submission that may use them is done.
        class D3D12Device final : public Device
        {
        public:
            ~D3D12Device() override;
            bool init(const DeviceOptions &options);

            std::string description() const override { return m_description; }
            std::unique_ptr<Texture> createTexture(uint32_t width, uint32_t height, const void *rgba, bool gpuWritten) override;
            std::unique_ptr<Texture> createTarget(uint32_t width, uint32_t height, Format format, const void *initial) override;
            bool exactSupported() const override { return m_exactSupported; }
            std::unique_ptr<Buffer> createBuffer(const void *data, uint32_t bytes) override;
            bool beginFrame(Texture &color, Texture &depth) override;
            void draw(const Draw &draw) override;
            bool endFrame() override;
            GpuVertex *beginVertices(uint32_t minCount, uint32_t &capacity) override;
            void endVertices(uint32_t count) override;
            bool readback(Texture &target, const Rect &area, std::vector<uint8_t> &out) override;
            bool writeTarget(Texture &target, const Rect &area, uint32_t scale, const void *pixels) override;
            bool copyTargetToTexture(Texture &texture, const Rect &area, Texture &target, int32_t x, int32_t y, uint32_t scale,
                                     const TargetTexels &how) override;
            bool gsMemorySupported() const override { return m_gsMemoryPipelines[0] != nullptr; }
            bool gsMemoryWrite(const GsMemoryRange *ranges, size_t count) override;
            bool gsMemoryRead(const GsMemoryRange *ranges, size_t count) override;
            bool gsMemoryOp(const GsMemoryOp &op) override;
            const std::string &error() const override { return m_error; }
            DeviceCounters counters() const override { return m_counters; }
            uint64_t localMemoryUsedMB() const override
            {
                ComPtr<IDXGIAdapter3> adapter;
                DXGI_QUERY_VIDEO_MEMORY_INFO info{};
                if (!m_adapter || FAILED(m_adapter.As(&adapter)) ||
                    FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
                    return 0u;
                return (info.CurrentUsage + (1u << 19)) >> 20;
            }
            WaitSiteCounters waitSites() const override { return m_sites; }
            bool presentSupported() const override { return m_presentEnabled; }
            bool attachPresent(const PresentWindow &window) override;
            void detachPresent() override;
            PresentResult present(const PresentFrame &frame) override;
            bool mergeSupported() const override { return m_mergePipeline != nullptr; }
            PresentResult presentMerged(const PresentMerge &merge) override;
            PresentPhases presentPhases() const override { return m_phases; }
            PresentPhases m_phases;
            double m_retireMs = 0, m_latencyMs = 0; // submit's oldest-flight wait and swapReady's latency wait (presentMerged)

        private:
            struct Garbage
            {
                ComPtr<ID3D12Resource> resource;
                ComPtr<D3D12MA::Allocation> allocation;
                std::vector<UINT> *slots; // where its descriptor slot goes back, or null
                UINT slot;
            };
            struct Staging
            {
                ComPtr<ID3D12Resource> resource;
                ComPtr<D3D12MA::Allocation> allocation;
            };
            // n4-4: an upload arena chunk, mapped for its whole life, and the bytes the open submission took from it.
            struct ArenaChunk
            {
                ComPtr<ID3D12Resource> resource;
                ComPtr<D3D12MA::Allocation> allocation;
                uint8_t *mapped = nullptr;
                UINT64 size = 0, used = 0;
                bool large = false; // one upload larger than kArenaChunk; freed when its flight retires
            };

            bool fail(const char *what, HRESULT hr)
            {
                char text[256];
                std::snprintf(text, sizeof(text), "Direct3D 12: %s failed (0x%08lX)", what, static_cast<unsigned long>(hr));
                m_error = text;
                return false;
            }
            bool pickAdapter(const DeviceOptions &options);
            bool createObjects();
            bool createTexelsPipeline();
            bool createGsMemoryPipelines();
            bool gsMemoryBuffer(); // m_gsMemory, made (zeros: a committed resource) on first use
            void gsMemoryState(D3D12_RESOURCE_STATES to);
            bool gsMemoryRanges(const GsMemoryRange *ranges, size_t count, UINT64 &bytes);
            ID3D12PipelineState *pipeline(const PipelineKey &key);
            std::unique_ptr<D3DTexture> createResource(uint32_t width, uint32_t height, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags);
            void retire(ComPtr<ID3D12Resource> &resource, ComPtr<D3D12MA::Allocation> &allocation, std::vector<UINT> *slots, UINT slot);
            D3D12_CPU_DESCRIPTOR_HANDLE cpuSlot(UINT slot) const;
            D3D12_GPU_DESCRIPTOR_HANDLE gpuSlot(UINT slot) const;
            // Upload space for `bytes` (offset `offset` in `buffer`, CPU address `base` + offset), in the open submission.
            bool stage(UINT64 bytes, uint8_t *&base, ID3D12Resource *&buffer, UINT64 &offset);
            bool stageArena(UINT64 bytes, uint8_t *&base, ID3D12Resource *&buffer, UINT64 &offset); // n4-4
            // The flight's arena used again: large chunks and those past kArenaKeep freed, the rest empty.
            void resetArena(std::vector<ArenaChunk> &arena);
            bool upload(D3DTexture &t, const void *data, uint32_t bytesPerTexel, D3D12_RESOURCE_STATES finalState);
            void transition(D3DTexture &t, D3D12_RESOURCE_STATES to);
            bool open();
            // Closes and executes the open list without waiting for the GPU; the submission kFlights - 1 before it is
            // waited for (only if the GPU has not finished it) and its memory reused. `wait`: also every earlier one
            // (CPU reads of GPU results, swapchain resizes; also without an open list).
            bool submit(bool wait = false);
            bool flush();
            // n5-4 part 2 (PS2X_NATIVE_VERTEX_SPAN): a vertex span buffer (upload heap, mapped while it lives).
            struct SpanBuffer
            {
                ComPtr<ID3D12Resource> resource;
                ComPtr<D3D12MA::Allocation> allocation;
                uint8_t *mapped = nullptr;
                UINT64 size = 0;
            };
            struct Flight
            {
                ComPtr<ID3D12CommandAllocator> allocator;
                UINT64 fence = 0; // 0: nothing pending
                std::vector<Garbage> garbage;
                std::vector<Staging> staging;
                std::vector<ArenaChunk> arena; // n4-4: the flight's upload chunks (the large ones last)
                ComPtr<ID3D12Resource> upload, ring;
                ComPtr<D3D12MA::Allocation> uploadAllocation, ringAllocation;
                uint8_t *uploadMapped = nullptr, *ringMapped = nullptr;
                UINT64 ringSize = 0;
                SpanBuffer span; // n5-4 part 2: the vertex span buffer it drew from (none when a span was open)
            };
            bool retireFlight(Flight &f);
            bool applyFrame();
            bool ensureRing();
            // n3 S4c, presenting on the window: the blit (and with exact mode the merge) pipelines, made by init with
            // options.present; the swapchain's back buffers and their views; the picture at `width` x `height`
            // (made again when the size changes); the swapchain at the area's size, then the frame latency wait;
            // the picture drawn into the fit rectangle of the back buffer and presented.
            bool createPresentPipelines();
            bool swapBuffers();
            bool pictureReady(uint32_t width, uint32_t height);
            PresentResult swapReady(uint32_t areaWidth, uint32_t areaHeight);
            PresentResult showPicture(uint32_t areaWidth, uint32_t areaHeight, const Rect &dst, uint32_t vsync,
                                      const OverlayList *overlay);
            // n3 S5c: the host UI's overlay over the picture (gs_overlay.hlsl). overlayPrepare runs in the open
            // submission before the back buffer's barrier (an upload may start a new submission): it brings the
            // textures up to date and stages the vertices and indices. overlayDraw records the draws into the back
            // buffer. False (m_error set): nothing drawn.
            bool overlayObjects();
            bool overlayPrepare(const OverlayList &list, D3D12_VERTEX_BUFFER_VIEW &vertices, D3D12_INDEX_BUFFER_VIEW &indices);
            void overlayDraw(const OverlayList &list, D3D12_CPU_DESCRIPTOR_HANDLE rtv, const D3D12_VERTEX_BUFFER_VIEW &vertices,
                             const D3D12_INDEX_BUFFER_VIEW &indices);
            void overlayFail(const std::string &restore);
            void destroyOverlay();

            ComPtr<IDXGIFactory4> m_factory;
            ComPtr<IDXGIAdapter1> m_adapter;
            ComPtr<ID3D12Device> m_device;
            ComPtr<ID3D12CommandQueue> m_queue;
            ComPtr<ID3D12CommandAllocator> m_commandAllocator;
            ComPtr<ID3D12GraphicsCommandList> m_list;
            bool m_open = false; // m_list records (reset and not yet submitted)
            ComPtr<ID3D12Fence> m_fence;
            HANDLE m_event = nullptr;
            UINT64 m_fenceValue = 0;
            UINT64 m_presentFence = 0; // the fence of the last present's submission (keepSwapchain)
            // n5-5: ResizeBuffers calls, all of swapReady's resize work and its longest, and the GPU wait in it (us)
            uint64_t m_resizes = 0, m_resizeMicros = 0, m_resizeMaxMicros = 0, m_resizeWaitMicros = 0;
            ComPtr<D3D12MA::Allocator> m_allocator;
            ComPtr<ID3D12RootSignature> m_rootSignature, m_texelsSignature;
            ComPtr<ID3D12PipelineState> m_texelsPipeline; // null: copyTargetToTexture reads back and converts on the CPU
            // GS memory on the GPU (exact mode): a raw UAV buffer and gs_memory.hlsl's passes (Decode, Store, Load).
            ComPtr<ID3D12RootSignature> m_gsMemorySignature;
            ComPtr<ID3D12PipelineState> m_gsMemoryPipelines[4];
            ComPtr<ID3D12Resource> m_gsMemory;
            ComPtr<D3D12MA::Allocation> m_gsMemoryAllocation;
            D3D12_RESOURCE_STATES m_gsMemoryResourceState = D3D12_RESOURCE_STATE_COMMON;
            ComPtr<ID3D12DescriptorHeap> m_srvHeap, m_rtvHeap, m_dsvHeap;
            UINT m_srvUsed = kFlights * kTransientSlots, m_rtvUsed = 0, m_dsvUsed = 0, m_srvSize = 0, m_rtvSize = 0, m_dsvSize = 0;
            UINT m_transientUsed = 0, m_transientBase = 0; // the open submission's views: m_transientBase + [0, kTransientSlots)
            std::vector<UINT> m_freeSrv, m_freeRtv, m_freeDsv; // slots of textures, targets and VU buffers that went
            std::vector<Garbage> m_garbage;                     // released while the open submission may use them
            std::vector<Staging> m_staging;                     // uploads too big for the staging ring, until submitted
            UINT64 m_stagingBytes = 0;                          // staging ring bytes the open submission uses
            std::vector<ArenaChunk> m_arena;                    // n4-4: the open submission's upload chunks
            size_t m_arenaCursor = 0;                           // the chunk the next upload tries first
            // Made once and kept mapped (a resource made, mapped and freed for every upload or read-back costs more
            // than the copy): the staging ring, free again after each submission, and the read-back buffer, grown.
            ComPtr<ID3D12Resource> m_upload, m_readbackBuffer;
            ComPtr<D3D12MA::Allocation> m_uploadAllocation, m_readbackAllocation;
            uint8_t *m_uploadMapped = nullptr;
            UINT64 m_readbackSize = 0;
            bool m_exactSupported = false, m_exactFrame = false;
            std::unordered_map<uint32_t, ComPtr<ID3D12PipelineState>> m_pipelines;
            ComPtr<ID3D12Resource> m_ring;
            ComPtr<D3D12MA::Allocation> m_ringAllocation;
            uint8_t *m_ringMapped = nullptr;
            UINT64 m_ringSize = 0, m_ringUsed = 0;
            // n5-4 part 2 (PS2X_NATIVE_VERTEX_SPAN): the vertex span buffer recording goes on with (made on first use; a
            // submission made while no span is open takes it and the next flight's comes back), its bytes in use, the
            // open span (first byte, room), and a buffer a submission made while a span was open had no use for.
            SpanBuffer m_span, m_spanSpare;
            UINT64 m_spanUsed = 0, m_spanBegin = 0, m_spanRoom = 0;
            bool m_spanOpen = false;
            // What the list has set already in this frame (draw sets only what changes).
            ID3D12PipelineState *m_boundPso = nullptr;
            UINT64 m_boundTexture = 0, m_boundVu = 0;
            D3D12_PRIMITIVE_TOPOLOGY m_boundTopology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
            D3D12_RECT m_boundScissor{};
            bool m_scissorBound = false, m_ringBound = false, m_spanBound = false;
            std::unique_ptr<D3DTexture> m_dummy;
            D3DTexture *m_frameColor = nullptr, *m_frameDepth = nullptr;
            bool m_recording = false; // between beginFrame and endFrame
            DeviceCounters m_counters;
            WaitSiteCounters m_sites;          // n4-6: m_counters per call site
            WaitSite m_site = WaitSite::Other; // the site of the next submission (set before it, reset by submit)
            // The submission being recorded uses the members above (allocator, garbage, staging, rings); the others wait in
            // their seats, m_flight is the current one's.
            Flight m_flights[kFlights];
            UINT m_flight = 0;
            // With options.debug: the debug layer's messages (warnings and worse) on stderr after each submission.
            ComPtr<ID3D12InfoQueue> m_infoQueue;
            uint64_t m_debugMessages = 0;
            void drainMessages();
            std::string m_description, m_error;

            // Presenting (declared last: released before the device's other objects).
            bool m_presentEnabled = false, m_tearing = false;
            ComPtr<ID3D12RootSignature> m_blitSignature, m_mergeSignature;
            ComPtr<ID3D12PipelineState> m_blitPipeline, m_mergePipeline; // m_mergePipeline null: the caller merges on the CPU
            ComPtr<IDXGISwapChain3> m_swapchain;
            ComPtr<ID3D12Resource> m_backBuffers[kBackBuffers];
            ComPtr<ID3D12DescriptorHeap> m_swapRtvHeap;
            HANDLE m_latency = nullptr; // the swapchain's frame latency object
            UINT m_swapFlags = 0, m_swapWidth = 0, m_swapHeight = 0;
            std::unique_ptr<D3DTexture> m_picture; // RGBA8, a UAV for the merge, a view for the blit
            // n3 S5c overlay: its root signature and pipeline (made at the first overlay that draws), the host's
            // textures by id with the version uploaded.
            struct OverlayGpu
            {
                uint64_t version = 0;
                std::unique_ptr<D3DTexture> texture;
            };
            ComPtr<ID3D12RootSignature> m_overlaySignature;
            ComPtr<ID3D12PipelineState> m_overlayPipeline;
            std::unordered_map<uint64_t, OverlayGpu> m_overlayTextures;
            bool m_overlayOff = false; // failed once: no overlay until the next attachPresent (one log line)
        };

        D3D12Device::~D3D12Device()
        {
            detachPresent();
            if (m_open)
            {
                m_list->Close();
                m_open = false;
            }
            if (m_queue && m_fence && m_event)
            {
                m_queue->Signal(m_fence.Get(), ++m_fenceValue);
                if (m_fence->GetCompletedValue() < m_fenceValue && SUCCEEDED(m_fence->SetEventOnCompletion(m_fenceValue, m_event)))
                    WaitForSingleObject(m_event, kFenceTimeoutMs);
            }
            m_dummy.reset();
            m_garbage.clear();
            m_staging.clear();
            m_arena.clear();
            for (Flight &f : m_flights)
            {
                if (f.ring && f.ringMapped)
                    f.ring->Unmap(0, nullptr);
                if (f.upload && f.uploadMapped)
                    f.upload->Unmap(0, nullptr);
                if (f.span.resource && f.span.mapped)
                    f.span.resource->Unmap(0, nullptr);
                f = Flight{};
            }
            for (SpanBuffer *b : {&m_span, &m_spanSpare})
            {
                if (b->resource && b->mapped)
                    b->resource->Unmap(0, nullptr);
                *b = SpanBuffer{};
            }
            if (m_ring && m_ringMapped)
                m_ring->Unmap(0, nullptr);
            if (m_upload && m_uploadMapped)
                m_upload->Unmap(0, nullptr);
            m_upload.Reset();
            m_uploadAllocation.Reset();
            m_readbackBuffer.Reset();
            m_readbackAllocation.Reset();
            m_gsMemory.Reset();
            m_gsMemoryAllocation.Reset();
            if (m_event)
                CloseHandle(m_event);
            drainMessages();
            if (m_infoQueue)
                std::fprintf(stderr, "[d3d12 debug] %llu messages (warnings and worse)\n", static_cast<unsigned long long>(m_debugMessages));
        }

        bool D3D12Device::pickAdapter(const DeviceOptions &options)
        {
            ComPtr<IDXGIFactory6> factory6;
            m_factory.As(&factory6);
            std::vector<ComPtr<IDXGIAdapter1>> adapters;
            for (UINT i = 0;; ++i)
            {
                ComPtr<IDXGIAdapter1> adapter;
                const HRESULT hr = factory6 ? factory6->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter))
                                            : m_factory->EnumAdapters1(i, &adapter);
                if (hr == DXGI_ERROR_NOT_FOUND)
                    break;
                if (SUCCEEDED(hr))
                    adapters.push_back(adapter);
            }
            const bool byIndex = !options.adapter.empty() &&
                                 std::all_of(options.adapter.begin(), options.adapter.end(), [](char c) { return c >= '0' && c <= '9'; });
            for (size_t i = 0; i < adapters.size(); ++i)
            {
                DXGI_ADAPTER_DESC1 desc;
                adapters[i]->GetDesc1(&desc);
                const std::string name = narrow(desc.Description);
                if (!options.adapter.empty() && (byIndex ? std::stoul(options.adapter) != i : name.find(options.adapter) == std::string::npos))
                    continue;
                if (options.adapter.empty() && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
                    continue;
                if (SUCCEEDED(D3D12CreateDevice(adapters[i].Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&m_device))))
                {
                    m_adapter = adapters[i];
                    m_description = "Direct3D 12: " + name;
                    return true;
                }
            }
            if (options.adapter.empty())
            {
                ComPtr<IDXGIAdapter1> warp;
                if (SUCCEEDED(m_factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) &&
                    SUCCEEDED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&m_device))))
                {
                    m_adapter = warp;
                    m_description = "Direct3D 12: WARP (software)";
                    return true;
                }
            }
            m_error = "Direct3D 12: no adapter with Direct3D 12" +
                      (options.adapter.empty() ? std::string() : " matching \"" + options.adapter + "\"");
            return false;
        }

        bool D3D12Device::init(const DeviceOptions &options)
        {
            UINT factoryFlags = 0;
            if (options.debug)
            {
                ComPtr<ID3D12Debug> debug;
                if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))
                {
                    debug->EnableDebugLayer();
                    factoryFlags |= DXGI_CREATE_FACTORY_DEBUG;
                }
                else
                    std::fprintf(stderr, "Direct3D 12: debug layer not installed (Graphics Tools), running without it\n");
            }
            HRESULT hr = CreateDXGIFactory2(factoryFlags, IID_PPV_ARGS(&m_factory));
            if (FAILED(hr))
                return fail("CreateDXGIFactory2", hr);
            if (!pickAdapter(options))
                return false;
            if (options.debug)
                m_device.As(&m_infoQueue);
            m_presentEnabled = options.present;
            return createObjects();
        }

        void D3D12Device::drainMessages()
        {
            if (!m_infoQueue)
                return;
            const UINT64 count = m_infoQueue->GetNumStoredMessages();
            std::vector<uint8_t> buffer;
            for (UINT64 i = 0; i < count; ++i)
            {
                SIZE_T length = 0;
                if (FAILED(m_infoQueue->GetMessage(i, nullptr, &length)) || length == 0)
                    continue;
                buffer.resize(length);
                auto *message = reinterpret_cast<D3D12_MESSAGE *>(buffer.data());
                if (FAILED(m_infoQueue->GetMessage(i, message, &length)) || message->Severity > D3D12_MESSAGE_SEVERITY_WARNING)
                    continue;
                static const char *const kSeverity[] = {"corruption", "error", "warning"};
                if (++m_debugMessages <= 200u)
                    std::fprintf(stderr, "[d3d12 debug] %s %d: %.*s\n", kSeverity[message->Severity], static_cast<int>(message->ID),
                                 static_cast<int>(message->DescriptionByteLength), message->pDescription);
            }
            m_infoQueue->ClearStoredMessages();
        }

        bool D3D12Device::createObjects()
        {
            D3D12_COMMAND_QUEUE_DESC qd{};
            qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            HRESULT hr = m_device->CreateCommandQueue(&qd, IID_PPV_ARGS(&m_queue));
            if (FAILED(hr))
                return fail("CreateCommandQueue", hr);
            if (FAILED(hr = m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m_commandAllocator))))
                return fail("CreateCommandAllocator", hr);
            if (FAILED(hr = m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_commandAllocator.Get(), nullptr,
                                                        IID_PPV_ARGS(&m_list))))
                return fail("CreateCommandList", hr);
            m_list->Close();
            for (UINT i = 1; i < kFlights; ++i)
                if (FAILED(hr = m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m_flights[i].allocator))))
                    return fail("CreateCommandAllocator", hr);
            if (FAILED(hr = m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence))))
                return fail("CreateFence", hr);
            m_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!m_event)
                return fail("CreateEvent", HRESULT_FROM_WIN32(GetLastError()));

            D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
            m_exactSupported = SUCCEEDED(m_device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options))) &&
                               options.ROVsSupported;

            D3D12MA::ALLOCATOR_DESC ad{};
            ad.pDevice = m_device.Get();
            ad.pAdapter = m_adapter.Get();
            if (FAILED(hr = D3D12MA::CreateAllocator(&ad, &m_allocator)))
                return fail("D3D12MA::CreateAllocator", hr);

            // Root signature: [0] DrawConstants as root constants (b0), [1] one SRV (t0) for the pixel shader, [2] the
            // exact frame's targets (u1, u2).
            D3D12_DESCRIPTOR_RANGE range{};
            range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            range.NumDescriptors = 1;
            range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
            D3D12_DESCRIPTOR_RANGE uavRange{};
            uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            uavRange.NumDescriptors = 2;
            uavRange.BaseShaderRegister = 1;
            uavRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
            D3D12_DESCRIPTOR_RANGE vuRange{};
            vuRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            vuRange.NumDescriptors = 1;
            vuRange.BaseShaderRegister = 1;
            vuRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
            D3D12_ROOT_PARAMETER params[4]{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[0].Constants.Num32BitValues = sizeof(DrawConstants) / 4;
            params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable.NumDescriptorRanges = 1;
            params[1].DescriptorTable.pDescriptorRanges = &range;
            params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[2].DescriptorTable.NumDescriptorRanges = 1;
            params[2].DescriptorTable.pDescriptorRanges = &uavRange;
            params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            // [3] level B: a VU1 run's memory (t1) for the vertex shader.
            params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[3].DescriptorTable.NumDescriptorRanges = 1;
            params[3].DescriptorTable.pDescriptorRanges = &vuRange;
            params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
            D3D12_ROOT_SIGNATURE_DESC rsd{};
            rsd.NumParameters = 4;
            rsd.pParameters = params;
            rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
            ComPtr<ID3DBlob> blob, errors;
            if (FAILED(hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)))
            {
                if (errors)
                    m_error = std::string("Direct3D 12: root signature: ") + static_cast<const char *>(errors->GetBufferPointer());
                return errors ? false : fail("D3D12SerializeRootSignature", hr);
            }
            if (FAILED(hr = m_device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&m_rootSignature))))
                return fail("CreateRootSignature", hr);

            D3D12_DESCRIPTOR_HEAP_DESC hd{};
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            hd.NumDescriptors = kSrvSlots;
            hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            if (FAILED(hr = m_device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&m_srvHeap))))
                return fail("CreateDescriptorHeap (SRV)", hr);
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
            hd.NumDescriptors = kTargetSlots;
            hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
            if (FAILED(hr = m_device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&m_rtvHeap))))
                return fail("CreateDescriptorHeap (RTV)", hr);
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
            if (FAILED(hr = m_device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&m_dsvHeap))))
                return fail("CreateDescriptorHeap (DSV)", hr);
            m_srvSize = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            m_rtvSize = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            m_dsvSize = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);

            // Without it copyTargetToTexture reads back and converts on the CPU (the device still works).
            if (!createTexelsPipeline())
            {
                std::fprintf(stderr, "%s; render-to-texture reads go through the CPU\n", m_error.c_str());
                m_error.clear();
                m_texelsSignature.Reset();
                m_texelsPipeline.Reset();
            }
            // Without them GSRenderer keeps GS memory on the CPU (not an error).
            if (m_exactSupported && !createGsMemoryPipelines())
            {
                std::fprintf(stderr, "%s; GS memory stays on the CPU\n", m_error.c_str());
                m_error.clear();
                m_gsMemorySignature.Reset();
                for (auto &p : m_gsMemoryPipelines)
                    p.Reset();
            }

            // Without them the device stays headless (presentSupported() false; not an error).
            if (m_presentEnabled && !createPresentPipelines())
            {
                std::fprintf(stderr, "%s; no present on the window\n", m_error.c_str());
                m_error.clear();
                m_presentEnabled = false;
                m_blitSignature.Reset();
                m_blitPipeline.Reset();
                m_mergeSignature.Reset();
                m_mergePipeline.Reset();
            }

            const uint32_t white = 0xFFFFFFFFu;
            auto dummy = createTexture(1, 1, &white, false);
            if (!dummy)
                return false;
            m_dummy.reset(static_cast<D3DTexture *>(dummy.release()));
            return true;
        }

        std::unique_ptr<D3DTexture> D3D12Device::createResource(uint32_t width, uint32_t height, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags)
        {
            auto t = std::make_unique<D3DTexture>();
            t->width = width;
            t->height = height;
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width = width;
            rd.Height = height;
            rd.DepthOrArraySize = 1;
            rd.MipLevels = 1;
            rd.Format = format;
            rd.SampleDesc.Count = 1;
            rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            rd.Flags = flags;
            D3D12MA::ALLOCATION_DESC ad{};
            ad.HeapType = D3D12_HEAP_TYPE_DEFAULT;
            t->state = D3D12_RESOURCE_STATE_COPY_DEST;
            const HRESULT hr = m_allocator->CreateResource(&ad, &rd, t->state, nullptr, &t->allocation, IID_PPV_ARGS(&t->resource));
            if (FAILED(hr))
            {
                fail("CreateResource (texture)", hr);
                return nullptr;
            }
            D3DTexture *raw = t.get();
            t->release = [this, raw] { retire(raw->resource, raw->allocation, nullptr, 0); };
            return t;
        }

        void D3D12Device::retire(ComPtr<ID3D12Resource> &resource, ComPtr<D3D12MA::Allocation> &allocation, std::vector<UINT> *slots, UINT slot)
        {
            // Earlier submissions may still use it even when no list is open: it goes with the next submission.
            m_garbage.push_back(Garbage{std::move(resource), std::move(allocation), slots, slot});
        }

        D3D12_CPU_DESCRIPTOR_HANDLE D3D12Device::cpuSlot(UINT slot) const
        {
            D3D12_CPU_DESCRIPTOR_HANDLE cpu = m_srvHeap->GetCPUDescriptorHandleForHeapStart();
            cpu.ptr += static_cast<SIZE_T>(slot) * m_srvSize;
            return cpu;
        }

        D3D12_GPU_DESCRIPTOR_HANDLE D3D12Device::gpuSlot(UINT slot) const
        {
            D3D12_GPU_DESCRIPTOR_HANDLE gpu = m_srvHeap->GetGPUDescriptorHandleForHeapStart();
            gpu.ptr += static_cast<UINT64>(slot) * m_srvSize;
            return gpu;
        }

        bool D3D12Device::open()
        {
            if (m_open)
                return true;
            // The allocator's last submission is done (submit retired its seat): its memory is free again.
            HRESULT hr = m_commandAllocator->Reset();
            if (SUCCEEDED(hr))
                hr = m_list->Reset(m_commandAllocator.Get(), nullptr);
            if (FAILED(hr))
                return fail("command list reset", hr);
            ID3D12DescriptorHeap *heaps[] = {m_srvHeap.Get()};
            m_list->SetDescriptorHeaps(1, heaps);
            m_list->SetGraphicsRootSignature(m_rootSignature.Get());
            m_open = true;
            return true;
        }

        bool D3D12Device::retireFlight(Flight &f)
        {
            bool ok = true;
            if (f.fence && m_fence->GetCompletedValue() < f.fence)
            {
                ++m_counters.waits;
                const auto started = std::chrono::steady_clock::now();
                HRESULT hr = m_fence->SetEventOnCompletion(f.fence, m_event);
                const bool done = SUCCEEDED(hr) && WaitForSingleObject(m_event, kFenceTimeoutMs) == WAIT_OBJECT_0;
                m_counters.waitMicros += static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count());
                if (!done)
                {
                    // The GPU may still use what the submission recorded: keep it (garbage, staging) for good.
                    if (FAILED(hr))
                        return fail("SetEventOnCompletion", hr);
                    const HRESULT removed = m_device->GetDeviceRemovedReason();
                    return fail(FAILED(removed) ? "GPU work (device removed)" : "GPU work (timeout)", removed);
                }
            }
            f.fence = 0;
            for (Garbage &g : f.garbage)
                if (g.slots)
                    g.slots->push_back(g.slot);
            f.garbage.clear();
            f.staging.clear();
            resetArena(f.arena);
            return ok;
        }

        bool D3D12Device::submit(bool wait)
        {
            bool ok = true;
            const WaitSite site = m_site;
            m_site = WaitSite::Other;
            if (m_open)
            {
                m_open = false;
                HRESULT hr = m_list->Close();
                if (FAILED(hr))
                    return fail("Close", hr);
                ID3D12CommandList *lists[] = {m_list.Get()};
                m_queue->ExecuteCommandLists(1, lists);
                if (FAILED(hr = m_queue->Signal(m_fence.Get(), ++m_fenceValue)))
                    return fail("Signal", hr);
                ++m_counters.submits;
                ++m_sites.sites[static_cast<size_t>(site)].submits;
                // Park the submission in its seat, then take the next seat's (oldest) once the GPU is done with it.
                Flight &done = m_flights[m_flight];
                done.allocator = std::move(m_commandAllocator);
                done.fence = m_fenceValue;
                done.garbage = std::move(m_garbage);
                done.staging = std::move(m_staging);
                done.arena = std::move(m_arena);
                done.upload = std::move(m_upload);
                done.uploadAllocation = std::move(m_uploadAllocation);
                done.uploadMapped = m_uploadMapped;
                done.ring = std::move(m_ring);
                done.ringAllocation = std::move(m_ringAllocation);
                done.ringMapped = m_ringMapped;
                done.ringSize = m_ringSize;
                if (!m_spanOpen) // an open span's buffer stays with the recording
                {
                    done.span = std::move(m_span);
                    m_span = SpanBuffer{};
                }
                m_garbage.clear();
                m_staging.clear();
                m_flight = (m_flight + 1u) % kFlights;
                Flight &next = m_flights[m_flight];
                const auto retireFrom = std::chrono::steady_clock::now();
                const uint64_t waits = m_counters.waits, micros = m_counters.waitMicros;
                ok = retireFlight(next);
                m_sites.sites[static_cast<size_t>(site)].wrapWaits += m_counters.waits - waits;
                m_sites.sites[static_cast<size_t>(site)].wrapMicros += m_counters.waitMicros - micros;
                m_retireMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - retireFrom).count();
                if (!ok)
                    return false;
                m_commandAllocator = std::move(next.allocator);
                m_upload = std::move(next.upload);
                m_uploadAllocation = std::move(next.uploadAllocation);
                m_uploadMapped = next.uploadMapped;
                m_ring = std::move(next.ring);
                m_ringAllocation = std::move(next.ringAllocation);
                m_ringMapped = next.ringMapped;
                m_ringSize = std::max(m_ringSize, next.ringSize); // ensureRing makes it at that size
                if (m_ring && next.ringSize < m_ringSize)
                {
                    m_ring->Unmap(0, nullptr);
                    m_ring.Reset();
                    m_ringAllocation.Reset();
                    m_ringMapped = nullptr;
                }
                if (m_spanOpen)
                {
                    // n5-4 part 2: the open span's vertices are drawn after this submission, so its buffer stays; the
                    // next flight's (done now) is kept spare.
                    ++m_counters.spanKeeps;
                    if (!m_spanSpare.resource)
                        m_spanSpare = std::move(next.span);
                }
                else
                {
                    m_span = std::move(next.span);
                    m_spanUsed = 0;
                }
                m_arena = std::move(next.arena);
                m_arenaCursor = 0;
                next = Flight{};
                m_stagingBytes = 0;
                m_ringUsed = 0;
                m_transientUsed = 0;
                m_transientBase = m_flight * kTransientSlots;
            }
            if (wait)
            {
                const uint64_t waits = m_counters.waits, micros = m_counters.waitMicros;
                for (UINT i = 1; i < kFlights; ++i)
                    ok = retireFlight(m_flights[(m_flight + i) % kFlights]) && ok;
                m_sites.sites[static_cast<size_t>(site)].syncWaits += m_counters.waits - waits;
                m_sites.sites[static_cast<size_t>(site)].syncMicros += m_counters.waitMicros - micros;
                // Released with no list open: nothing of the GPU's uses them now.
                for (Garbage &g : m_garbage)
                    if (g.slots)
                        g.slots->push_back(g.slot);
                m_garbage.clear();
            }
            drainMessages();
            return ok;
        }

        bool D3D12Device::flush()
        {
            // Inside a frame the new list needs the frame's state again.
            return submit() && (!m_recording || (open() && applyFrame()));
        }

        bool D3D12Device::stage(UINT64 bytes, uint8_t *&base, ID3D12Resource *&buffer, UINT64 &offset)
        {
            static const bool arenas = [] {
                const char *v = std::getenv("PS2X_NATIVE_UPLOAD_ARENA");
                return !(v && *v == '0');
            }();
            if (arenas)
                return stageArena(bytes, base, buffer, offset);
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Height = 1;
            bd.DepthOrArraySize = 1;
            bd.MipLevels = 1;
            bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            D3D12MA::ALLOCATION_DESC ad{};
            ad.HeapType = D3D12_HEAP_TYPE_UPLOAD;
            if (bytes > kStagingLimit)
            {
                // Bigger than the ring: its own buffer, alone in a submission.
                if ((m_stagingBytes > 0 || !m_staging.empty()) && (m_site = WaitSite::StagingLarge, !flush()))
                    return false;
                if (!open())
                    return false;
                bd.Width = bytes;
                Staging s;
                HRESULT hr = m_allocator->CreateResource(&ad, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, &s.allocation, IID_PPV_ARGS(&s.resource));
                if (FAILED(hr))
                    return fail("CreateResource (upload)", hr);
                if (FAILED(hr = s.resource->Map(0, nullptr, reinterpret_cast<void **>(&base))))
                    return fail("Map (upload)", hr);
                buffer = s.resource.Get();
                offset = 0;
                m_staging.push_back(std::move(s));
                m_stagingBytes = kStagingLimit; // the next upload starts a new submission
                return true;
            }
            if (!m_upload)
            {
                bd.Width = kStagingLimit;
                HRESULT hr = m_allocator->CreateResource(&ad, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, &m_uploadAllocation,
                                                         IID_PPV_ARGS(&m_upload));
                if (FAILED(hr))
                    return fail("CreateResource (staging ring)", hr);
                if (FAILED(hr = m_upload->Map(0, nullptr, reinterpret_cast<void **>(&m_uploadMapped))))
                    return fail("Map (staging ring)", hr);
            }
            constexpr UINT64 align = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
            UINT64 at = (m_stagingBytes + align - 1) & ~(align - 1);
            if (at + bytes > kStagingLimit)
            {
                if ((m_site = WaitSite::Staging, !flush())) // the ring is free again once the submission is done
                    return false;
                at = 0;
            }
            if (!open())
                return false;
            m_stagingBytes = at + bytes;
            base = m_uploadMapped;
            buffer = m_upload.Get();
            offset = at;
            return true;
        }

        bool D3D12Device::stageArena(UINT64 bytes, uint8_t *&base, ID3D12Resource *&buffer, UINT64 &offset)
        {
            constexpr UINT64 align = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
            const bool large = bytes > kArenaChunk;
            for (bool flushed = false;; flushed = true)
            {
                if (!large)
                    for (; m_arenaCursor < m_arena.size(); ++m_arenaCursor)
                    {
                        ArenaChunk &c = m_arena[m_arenaCursor];
                        const UINT64 at = (c.used + align - 1) & ~(align - 1);
                        if (!c.large && at + bytes <= c.size)
                        {
                            if (!open())
                                return false;
                            c.used = at + bytes;
                            base = c.mapped;
                            buffer = c.resource.Get();
                            offset = at;
                            return true;
                        }
                    }
                const UINT64 size = large ? bytes : kArenaChunk;
                // Over the cap: submit what waits (once), which hands this submission an arena whose fence is signalled.
                if (!flushed && m_counters.arenaBytes + size > kArenaCap && m_open)
                {
                    ++m_counters.arenaCapDrains;
                    m_site = large ? WaitSite::StagingLarge : WaitSite::Staging;
                    if (!flush())
                        return false;
                    continue;
                }
                D3D12_RESOURCE_DESC bd{};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bd.Width = size;
                bd.Height = 1;
                bd.DepthOrArraySize = 1;
                bd.MipLevels = 1;
                bd.SampleDesc.Count = 1;
                bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                D3D12MA::ALLOCATION_DESC ad{};
                ad.HeapType = D3D12_HEAP_TYPE_UPLOAD;
                ArenaChunk c;
                c.size = size;
                c.large = large;
                HRESULT hr = m_allocator->CreateResource(&ad, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, &c.allocation,
                                                         IID_PPV_ARGS(&c.resource));
                if (FAILED(hr))
                    return fail("CreateResource (upload arena)", hr);
                if (FAILED(hr = c.resource->Map(0, nullptr, reinterpret_cast<void **>(&c.mapped))))
                    return fail("Map (upload arena)", hr);
                if (!open())
                    return false;
                c.used = bytes;
                ++m_counters.arenaChunks;
                m_counters.arenaLarge += large ? 1u : 0u;
                m_counters.arenaBytes += size;
                m_counters.arenaPeakBytes = std::max(m_counters.arenaPeakBytes, m_counters.arenaBytes);
                base = c.mapped;
                buffer = c.resource.Get();
                offset = 0;
                if (large)
                    m_arena.push_back(std::move(c)); // after every smallCount chunk: the cursor never stops on it
                else
                {
                    // Before the large chunks, at the cursor: the next uploads fill it.
                    size_t smallCount = 0;
                    while (smallCount < m_arena.size() && !m_arena[smallCount].large)
                        ++smallCount;
                    m_arena.insert(m_arena.begin() + static_cast<std::ptrdiff_t>(smallCount), std::move(c));
                    m_arenaCursor = smallCount;
                }
                return true;
            }
        }

        void D3D12Device::resetArena(std::vector<ArenaChunk> &arena)
        {
            size_t kept = 0;
            for (size_t i = 0; i < arena.size(); ++i)
            {
                ArenaChunk &c = arena[i];
                if (c.large || kept == kArenaKeep)
                {
                    m_counters.arenaBytes -= c.size;
                    c.resource->Unmap(0, nullptr);
                    continue; // released by the resize
                }
                c.used = 0;
                if (kept != i)
                    arena[kept] = std::move(c);
                ++kept;
            }
            arena.resize(kept);
        }

        void D3D12Device::transition(D3DTexture &t, D3D12_RESOURCE_STATES to)
        {
            if (t.state == to)
                return;
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = t.resource.Get();
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = t.state;
            b.Transition.StateAfter = to;
            m_list->ResourceBarrier(1, &b);
            t.state = to;
        }

        bool D3D12Device::upload(D3DTexture &t, const void *data, uint32_t bytesPerTexel, D3D12_RESOURCE_STATES finalState)
        {
            if (data)
            {
                const D3D12_RESOURCE_DESC rd = t.resource->GetDesc();
                D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
                UINT64 total = 0;
                m_device->GetCopyableFootprints(&rd, 0, 1, 0, &footprint, nullptr, nullptr, &total);
                uint8_t *base = nullptr;
                ID3D12Resource *staging = nullptr;
                UINT64 offset = 0;
                if (!stage(total, base, staging, offset))
                    return false;
                footprint.Offset += offset;
                const size_t row = static_cast<size_t>(t.width) * bytesPerTexel;
                for (uint32_t y = 0; y < t.height; ++y)
                    std::memcpy(base + footprint.Offset + static_cast<size_t>(y) * footprint.Footprint.RowPitch,
                                static_cast<const uint8_t *>(data) + y * row, row);
                transition(t, D3D12_RESOURCE_STATE_COPY_DEST);
                D3D12_TEXTURE_COPY_LOCATION dst{};
                dst.pResource = t.resource.Get();
                dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                D3D12_TEXTURE_COPY_LOCATION src{};
                src.pResource = staging;
                src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                src.PlacedFootprint = footprint;
                m_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            }
            else if (!open())
                return false;
            transition(t, finalState);
            return true;
        }

        std::unique_ptr<Texture> D3D12Device::createTexture(uint32_t width, uint32_t height, const void *rgba, bool gpuWritten)
        {
            auto t = createResource(width, height, DXGI_FORMAT_R8G8B8A8_UNORM,
                                    gpuWritten ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE);
            if (!t || !upload(*t, rgba, 4, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE))
                return nullptr;
            t->uav = gpuWritten;
            const UINT slot = takeSlot(m_freeSrv, m_srvUsed, kSrvSlots);
            if (slot == UINT_MAX)
            {
                m_error = "Direct3D 12: out of SRV descriptors";
                return nullptr;
            }
            D3DTexture *raw = t.get();
            t->release = [this, raw, slot] { retire(raw->resource, raw->allocation, &m_freeSrv, slot); };
            m_device->CreateShaderResourceView(t->resource.Get(), nullptr, cpuSlot(slot));
            t->srv = gpuSlot(slot);
            return t;
        }

        std::unique_ptr<Buffer> D3D12Device::createBuffer(const void *data, uint32_t bytes)
        {
            auto b = std::make_unique<D3DVuBuffer>();
            b->size = bytes;
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = bytes;
            bd.Height = 1;
            bd.DepthOrArraySize = 1;
            bd.MipLevels = 1;
            bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            D3D12MA::ALLOCATION_DESC ad{};
            ad.HeapType = D3D12_HEAP_TYPE_UPLOAD;
            HRESULT hr = m_allocator->CreateResource(&ad, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, &b->allocation,
                                                     IID_PPV_ARGS(&b->resource));
            if (FAILED(hr))
            {
                fail("CreateResource (VU memory)", hr);
                return nullptr;
            }
            void *mapped = nullptr;
            if (FAILED(hr = b->resource->Map(0, nullptr, &mapped)))
            {
                fail("Map (VU memory)", hr);
                return nullptr;
            }
            std::memcpy(mapped, data, bytes);
            b->resource->Unmap(0, nullptr);
            D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = DXGI_FORMAT_UNKNOWN;
            sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sd.Buffer.NumElements = bytes / 16;
            sd.Buffer.StructureByteStride = 16;
            const UINT slot = takeSlot(m_freeSrv, m_srvUsed, kSrvSlots);
            if (slot == UINT_MAX)
            {
                m_error = "Direct3D 12: out of SRV descriptors";
                return nullptr;
            }
            D3DVuBuffer *raw = b.get();
            b->release = [this, raw, slot] { retire(raw->resource, raw->allocation, &m_freeSrv, slot); };
            m_device->CreateShaderResourceView(b->resource.Get(), &sd, cpuSlot(slot));
            b->srv = gpuSlot(slot);
            return b;
        }

        std::unique_ptr<Texture> D3D12Device::createTarget(uint32_t width, uint32_t height, Format format, const void *initial)
        {
            if (format == Format::R32U)
            {
                if (!m_exactSupported)
                {
                    m_error = "Direct3D 12: exact mode needs rasterizer-ordered views (ROVsSupported)";
                    return nullptr;
                }
                auto t = createResource(width, height, DXGI_FORMAT_R32_UINT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
                if (!t)
                    return nullptr;
                t->format = format;
                if (!upload(*t, initial, 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
                    return nullptr;
                return t;
            }
            const bool depth = format == Format::D32F;
            auto t = createResource(width, height, depth ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM,
                                    depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
            if (!t)
                return nullptr;
            t->format = format;
            if (!upload(*t, initial, 4, depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET))
                return nullptr;
            std::vector<UINT> &freed = depth ? m_freeDsv : m_freeRtv;
            const UINT slot = takeSlot(freed, depth ? m_dsvUsed : m_rtvUsed, kTargetSlots);
            if (slot == UINT_MAX)
            {
                m_error = "Direct3D 12: out of target descriptors";
                return nullptr;
            }
            D3DTexture *raw = t.get();
            t->release = [this, raw, &freed, slot] { retire(raw->resource, raw->allocation, &freed, slot); };
            if (depth)
            {
                t->view = m_dsvHeap->GetCPUDescriptorHandleForHeapStart();
                t->view.ptr += static_cast<SIZE_T>(slot) * m_dsvSize;
                m_device->CreateDepthStencilView(t->resource.Get(), nullptr, t->view);
            }
            else
            {
                t->view = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
                t->view.ptr += static_cast<SIZE_T>(slot) * m_rtvSize;
                m_device->CreateRenderTargetView(t->resource.Get(), nullptr, t->view);
            }
            return t;
        }

        ID3D12PipelineState *D3D12Device::pipeline(const PipelineKey &key)
        {
            const uint32_t packed = key.packed();
            auto found = m_pipelines.find(packed);
            if (found != m_pipelines.end())
                return found->second.Get();
            static const D3D12_INPUT_ELEMENT_DESC layout[] = {
                {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(GpuVertex, x), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, offsetof(GpuVertex, r), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"TEXCOORD", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(GpuVertex, s), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT, 0, offsetof(GpuVertex, fog), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
            static const D3D12_BLEND factors[6] = {D3D12_BLEND_ZERO, D3D12_BLEND_ONE, D3D12_BLEND_SRC1_ALPHA,
                                                   D3D12_BLEND_INV_SRC1_ALPHA, D3D12_BLEND_DEST_ALPHA, D3D12_BLEND_INV_DEST_ALPHA};
            static const D3D12_BLEND_OP ops[3] = {D3D12_BLEND_OP_ADD, D3D12_BLEND_OP_SUBTRACT, D3D12_BLEND_OP_REV_SUBTRACT};
            static const D3D12_COMPARISON_FUNC compare[4] = {D3D12_COMPARISON_FUNC_NEVER, D3D12_COMPARISON_FUNC_ALWAYS,
                                                             D3D12_COMPARISON_FUNC_GREATER_EQUAL, D3D12_COMPARISON_FUNC_GREATER};
            D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = m_rootSignature.Get();
            if (key.vu1)
                pd.VS = {kGsDrawVsVu1Dxil, sizeof(kGsDrawVsVu1Dxil)};
            else
                pd.VS = {kGsDrawVsDxil, sizeof(kGsDrawVsDxil)};
            if (key.exact)
                pd.PS = {kGsDrawPsExactDxil, sizeof(kGsDrawPsExactDxil)};
            else
                pd.PS = {kGsDrawPsDxil, sizeof(kGsDrawPsDxil)};
            auto &rt = pd.BlendState.RenderTarget[0];
            rt.BlendEnable = key.blend ? TRUE : FALSE;
            rt.SrcBlend = factors[static_cast<int>(key.src)];
            rt.DestBlend = factors[static_cast<int>(key.dst)];
            rt.BlendOp = ops[static_cast<int>(key.op)];
            // The stored alpha is the source's (the GS blends colour only).
            rt.SrcBlendAlpha = D3D12_BLEND_ONE;
            rt.DestBlendAlpha = D3D12_BLEND_ZERO;
            rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
            rt.LogicOp = D3D12_LOGIC_OP_NOOP;
            rt.RenderTargetWriteMask = key.colorMask;
            pd.SampleMask = UINT_MAX;
            pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            pd.RasterizerState.FrontCounterClockwise = TRUE;
            pd.RasterizerState.DepthClipEnable = TRUE;
            // "Always" when the GS does not test: Direct3D writes depth only with the test on.
            pd.DepthStencilState.DepthEnable = key.exact ? FALSE : TRUE;
            pd.DepthStencilState.DepthWriteMask = key.depthWrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
            pd.DepthStencilState.DepthFunc = compare[static_cast<int>(key.depthTest)];
            pd.InputLayout = key.vu1 ? D3D12_INPUT_LAYOUT_DESC{nullptr, 0} : D3D12_INPUT_LAYOUT_DESC{layout, 4};
            pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            // Exact: no render targets, the shader writes the targets through rasterizer-ordered views.
            pd.NumRenderTargets = key.exact ? 0 : 1;
            pd.RTVFormats[0] = key.exact ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R8G8B8A8_UNORM;
            pd.DSVFormat = key.exact ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_D32_FLOAT;
            if (key.exact)
                rt.BlendEnable = FALSE;
            pd.SampleDesc.Count = 1;
            ComPtr<ID3D12PipelineState> pso;
            const HRESULT hr = m_device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
            if (FAILED(hr))
            {
                fail("CreateGraphicsPipelineState", hr);
                return nullptr;
            }
            return (m_pipelines[packed] = pso).Get();
        }

        bool D3D12Device::ensureRing()
        {
            if (m_ring)
                return true;
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = m_ringSize = std::max<UINT64>(m_ringSize, kRingSize);
            bd.Height = 1;
            bd.DepthOrArraySize = 1;
            bd.MipLevels = 1;
            bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            D3D12MA::ALLOCATION_DESC ad{};
            ad.HeapType = D3D12_HEAP_TYPE_UPLOAD;
            HRESULT hr = m_allocator->CreateResource(&ad, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, &m_ringAllocation, IID_PPV_ARGS(&m_ring));
            if (FAILED(hr))
                return fail("CreateResource (vertex ring)", hr);
            if (FAILED(hr = m_ring->Map(0, nullptr, reinterpret_cast<void **>(&m_ringMapped))))
                return fail("Map (vertex ring)", hr);
            return true;
        }

        bool D3D12Device::applyFrame()
        {
            if (!ensureRing())
                return false;
            ID3D12GraphicsCommandList *list = m_list.Get();
            if (m_exactFrame)
            {
                // The two targets' views (u1, u2) in this submission's next transient pair; earlier work of the
                // submission may have written them.
                const UINT slot = m_transientBase + m_transientUsed;
                m_transientUsed += 2;
                D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
                uav.Format = DXGI_FORMAT_R32_UINT;
                uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                m_device->CreateUnorderedAccessView(m_frameColor->resource.Get(), nullptr, &uav, cpuSlot(slot));
                m_device->CreateUnorderedAccessView(m_frameDepth->resource.Get(), nullptr, &uav, cpuSlot(slot + 1));
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                list->ResourceBarrier(1, &b);
                list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
                list->SetGraphicsRootDescriptorTable(2, gpuSlot(slot));
            }
            else
                list->OMSetRenderTargets(1, &m_frameColor->view, FALSE, &m_frameDepth->view);
            const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(m_frameColor->width), static_cast<float>(m_frameColor->height), 0.0f, 1.0f};
            list->RSSetViewports(1, &viewport);
            list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            m_boundTopology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
            m_boundPso = nullptr;
            m_boundTexture = m_boundVu = 0;
            m_scissorBound = m_ringBound = m_spanBound = false;
            return true;
        }

        bool D3D12Device::beginFrame(Texture &color, Texture &depth)
        {
            if (m_recording)
            {
                m_error = "Direct3D 12: beginFrame inside a frame";
                return false;
            }
            m_frameColor = static_cast<D3DTexture *>(&color);
            m_frameDepth = static_cast<D3DTexture *>(&depth);
            m_exactFrame = color.format == Format::R32U && depth.format == Format::R32U;
            if (m_exactFrame && m_transientUsed + 2 > kTransientSlots && (m_site = WaitSite::Transient, !submit()))
                return false;
            if (!open())
                return false;
            m_recording = true;
            return applyFrame();
        }

        void D3D12Device::draw(const Draw &d)
        {
            if (!m_recording || d.vertexCount == 0 || (d.pipeline.vu1 && !d.vu))
                return;
            // Level B pulls its vertices from VU memory: nothing goes through the ring.
            const UINT64 bytes = d.pipeline.vu1 ? 0 : static_cast<UINT64>(d.vertexCount) * sizeof(GpuVertex);
            // n5-4 part 2: vertices inside the open span are drawn where they are (no ring room, no copy).
            const uintptr_t from = reinterpret_cast<uintptr_t>(d.vertices);
            const uintptr_t spanAt = reinterpret_cast<uintptr_t>(m_span.mapped) + m_spanBegin;
            const bool inSpan = bytes && m_spanOpen && from >= spanAt && from + bytes <= spanAt + m_spanRoom;
            if (!inSpan && bytes > m_ringSize)
            {
                // Larger than the whole ring: submit what is recorded, then a ring that holds it.
                if ((m_site = WaitSite::VertexHuge, !submit()))
                    return;
                // The ring now is a retired submission's (or none): the GPU no longer reads it.
                if (m_ring)
                    m_ring->Unmap(0, nullptr);
                m_ring.Reset();
                m_ringAllocation.Reset();
                m_ringMapped = nullptr;
                m_ringSize = bytes;
                if (!open() || !applyFrame())
                    return;
            }
            else if (!inSpan && m_ringUsed + bytes > m_ringSize)
            {
                if ((m_site = WaitSite::VertexRing, !flush()))
                    return;
            }
            ID3D12PipelineState *pso = pipeline(d.pipeline);
            if (!pso)
                return;
            if (bytes && !inSpan)
                std::memcpy(m_ringMapped + m_ringUsed, d.vertices, bytes);
            // Only what changed since the last draw of the frame (a game field has thousands of draws).
            ID3D12GraphicsCommandList *list = m_list.Get();
            if (pso != m_boundPso)
            {
                list->SetPipelineState(pso);
                m_boundPso = pso;
            }
            list->SetGraphicsRoot32BitConstants(0, sizeof(DrawConstants) / 4, &d.constants, 0);
            const D3DTexture *t = d.texture ? static_cast<const D3DTexture *>(d.texture) : m_dummy.get();
            if (t->srv.ptr != m_boundTexture)
            {
                list->SetGraphicsRootDescriptorTable(1, t->srv);
                m_boundTexture = t->srv.ptr;
            }
            const D3D12_RECT scissor{d.scissor.x0, d.scissor.y0, d.scissor.x1, d.scissor.y1};
            if (!m_scissorBound || std::memcmp(&scissor, &m_boundScissor, sizeof(scissor)) != 0)
            {
                list->RSSetScissorRects(1, &scissor);
                m_boundScissor = scissor;
                m_scissorBound = true;
            }
            const D3D12_PRIMITIVE_TOPOLOGY topology = d.pipeline.vu1 ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
            if (topology != m_boundTopology)
            {
                list->IASetPrimitiveTopology(topology);
                m_boundTopology = topology;
            }
            if (d.pipeline.vu1)
            {
                const D3D12_GPU_DESCRIPTOR_HANDLE vu = static_cast<const D3DVuBuffer *>(d.vu)->srv;
                if (vu.ptr != m_boundVu)
                {
                    list->SetGraphicsRootDescriptorTable(3, vu);
                    m_boundVu = vu.ptr;
                }
                list->DrawInstanced(d.vertexCount, 1, 0, 0);
            }
            else if (inSpan)
            {
                if (!m_spanBound)
                {
                    D3D12_VERTEX_BUFFER_VIEW vbv{};
                    vbv.BufferLocation = m_span.resource->GetGPUVirtualAddress();
                    vbv.SizeInBytes = static_cast<UINT>(m_span.size);
                    vbv.StrideInBytes = sizeof(GpuVertex);
                    list->IASetVertexBuffers(0, 1, &vbv);
                    m_spanBound = true;
                    m_ringBound = false;
                }
                ++m_counters.spanDraws;
                const uintptr_t first = (from - reinterpret_cast<uintptr_t>(m_span.mapped)) / sizeof(GpuVertex);
                list->DrawInstanced(d.vertexCount, 1, static_cast<UINT>(first), 0);
                return;
            }
            else
            {
                // The ring set once; each draw starts at its own vertices.
                if (!m_ringBound)
                {
                    D3D12_VERTEX_BUFFER_VIEW vbv{};
                    vbv.BufferLocation = m_ring->GetGPUVirtualAddress();
                    vbv.SizeInBytes = static_cast<UINT>(m_ringSize);
                    vbv.StrideInBytes = sizeof(GpuVertex);
                    list->IASetVertexBuffers(0, 1, &vbv);
                    m_ringBound = true;
                    m_spanBound = false;
                }
                list->DrawInstanced(d.vertexCount, 1, static_cast<UINT>(m_ringUsed / sizeof(GpuVertex)), 0);
            }
            m_ringUsed += bytes;
        }

        GpuVertex *D3D12Device::beginVertices(uint32_t minCount, uint32_t &capacity)
        {
            capacity = 0;
            if (m_spanOpen)
                return nullptr; // one at a time
            const UINT64 need = static_cast<UINT64>(std::max(minCount, 1u)) * sizeof(GpuVertex);
            if (m_span.resource && m_spanUsed + need > m_span.size)
            {
                // Full: the buffer goes with a submission (what is recorded draws from it); the next flight's comes back.
                if ((m_site = WaitSite::VertexRing, !flush()))
                    return nullptr;
                if (m_span.resource && m_spanUsed + need > m_span.size)
                {
                    // Nothing was recorded to go with, or too small: released once the work recorded so far is done.
                    m_garbage.push_back(Garbage{std::move(m_span.resource), std::move(m_span.allocation), nullptr, 0});
                    m_span = SpanBuffer{};
                }
            }
            if (!m_span.resource && m_spanSpare.resource && m_spanSpare.size >= need)
            {
                m_span = std::move(m_spanSpare);
                m_spanSpare = SpanBuffer{};
                m_spanUsed = 0;
            }
            if (!m_span.resource)
            {
                D3D12_RESOURCE_DESC bd{};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bd.Width = std::max(kSpanSize, need);
                bd.Height = 1;
                bd.DepthOrArraySize = 1;
                bd.MipLevels = 1;
                bd.SampleDesc.Count = 1;
                bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                D3D12MA::ALLOCATION_DESC ad{};
                ad.HeapType = D3D12_HEAP_TYPE_UPLOAD;
                SpanBuffer b;
                HRESULT hr = m_allocator->CreateResource(&ad, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, &b.allocation,
                                                         IID_PPV_ARGS(&b.resource));
                if (FAILED(hr))
                {
                    fail("CreateResource (vertex span)", hr);
                    return nullptr;
                }
                if (FAILED(hr = b.resource->Map(0, nullptr, reinterpret_cast<void **>(&b.mapped))))
                {
                    fail("Map (vertex span)", hr);
                    return nullptr;
                }
                b.size = bd.Width;
                m_span = std::move(b);
                ++m_counters.spanBuffers;
                m_spanUsed = 0;
            }
            capacity = static_cast<uint32_t>(std::min<UINT64>((m_span.size - m_spanUsed) / sizeof(GpuVertex), UINT32_MAX));
            m_spanOpen = true;
            m_spanBegin = m_spanUsed;
            m_spanRoom = static_cast<UINT64>(capacity) * sizeof(GpuVertex);
            ++m_counters.vertexSpans;
            return reinterpret_cast<GpuVertex *>(m_span.mapped + m_spanBegin);
        }

        void D3D12Device::endVertices(uint32_t count)
        {
            if (!m_spanOpen)
                return;
            m_spanOpen = false;
            m_spanUsed = m_spanBegin + std::min<UINT64>(static_cast<UINT64>(count) * sizeof(GpuVertex), m_spanRoom);
        }

        bool D3D12Device::endFrame()
        {
            if (!m_recording)
                return m_error.empty();
            // Nothing is submitted here: the frame goes with the next submission (see the class comment).
            m_recording = false;
            m_frameColor = m_frameDepth = nullptr;
            return m_error.empty();
        }

        bool D3D12Device::readback(Texture &target, const Rect &area, std::vector<uint8_t> &out)
        {
            if (m_recording)
            {
                m_error = "Direct3D 12: readback inside a frame";
                return false;
            }
            auto &t = static_cast<D3DTexture &>(target);
            const UINT x0 = static_cast<UINT>(std::clamp<int32_t>(area.x0, 0, static_cast<int32_t>(t.width))),
                       y0 = static_cast<UINT>(std::clamp<int32_t>(area.y0, 0, static_cast<int32_t>(t.height)));
            const UINT x1 = static_cast<UINT>(std::clamp<int32_t>(area.x1, static_cast<int32_t>(x0), static_cast<int32_t>(t.width))),
                       y1 = static_cast<UINT>(std::clamp<int32_t>(area.y1, static_cast<int32_t>(y0), static_cast<int32_t>(t.height)));
            out.clear();
            if (x1 == x0 || y1 == y0)
                return true;
            // A depth buffer copies whole (CopyTextureRegion takes no box there): cut out afterwards.
            const bool whole = t.format == Format::D32F;
            D3D12_RESOURCE_DESC rd = t.resource->GetDesc();
            if (!whole)
            {
                rd.Width = x1 - x0;
                rd.Height = y1 - y0;
            }
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
            UINT64 total = 0;
            m_device->GetCopyableFootprints(&rd, 0, 1, 0, &footprint, nullptr, nullptr, &total);
            HRESULT hr = S_OK;
            if (total > m_readbackSize)
            {
                // No submission still uses the old one: every read-back waits for its copy.
                m_readbackBuffer.Reset();
                m_readbackAllocation.Reset();
                m_readbackSize = 0;
                const UINT64 size = (std::max<UINT64>(total, 4u << 20u) + 0xFFFFFu) & ~UINT64{0xFFFFFu};
                D3D12_RESOURCE_DESC bd{};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bd.Width = size;
                bd.Height = 1;
                bd.DepthOrArraySize = 1;
                bd.MipLevels = 1;
                bd.SampleDesc.Count = 1;
                bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                D3D12MA::ALLOCATION_DESC ad{};
                ad.HeapType = D3D12_HEAP_TYPE_READBACK;
                hr = m_allocator->CreateResource(&ad, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, &m_readbackAllocation,
                                                 IID_PPV_ARGS(&m_readbackBuffer));
                if (FAILED(hr))
                    return fail("CreateResource (readback)", hr);
                m_readbackSize = size;
            }
            ID3D12Resource *host = m_readbackBuffer.Get();
            if (!open())
                return false;
            const D3D12_RESOURCE_STATES previous = t.state;
            transition(t, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION src{};
            src.pResource = t.resource.Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_TEXTURE_COPY_LOCATION dst{};
            dst.pResource = host;
            dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint = footprint;
            const D3D12_BOX box{x0, y0, 0, x1, y1, 1};
            m_list->CopyTextureRegion(&dst, 0, 0, 0, &src, whole ? nullptr : &box);
            transition(t, previous);
            if ((m_site = WaitSite::Readback, !submit(true))) // the CPU reads the result
                return false;
            uint8_t *mapped = nullptr;
            const D3D12_RANGE range{0, static_cast<SIZE_T>(total)};
            if (FAILED(hr = host->Map(0, &range, reinterpret_cast<void **>(&mapped))))
                return fail("Map (readback)", hr);
            const size_t row = static_cast<size_t>(x1 - x0) * 4, skip = whole ? static_cast<size_t>(x0) * 4 : 0;
            out.resize(row * (y1 - y0));
            for (UINT y = 0; y < y1 - y0; ++y)
                std::memcpy(out.data() + y * row,
                            mapped + footprint.Offset + static_cast<size_t>(whole ? y + y0 : y) * footprint.Footprint.RowPitch + skip, row);
            const D3D12_RANGE none{0, 0};
            host->Unmap(0, &none);
            return true;
        }

        bool D3D12Device::writeTarget(Texture &target, const Rect &area, uint32_t scale, const void *pixels)
        {
            if (m_recording)
            {
                m_error = "Direct3D 12: writeTarget inside a frame";
                return false;
            }
            auto &t = static_cast<D3DTexture &>(target);
            const int32_t S = static_cast<int32_t>(std::max(scale, 1u));
            if (area.x0 < 0 || area.y0 < 0 || area.x1 > static_cast<int32_t>(t.width) || area.y1 > static_cast<int32_t>(t.height) ||
                area.x1 <= area.x0 || area.y1 <= area.y0 || (area.x1 - area.x0) % S != 0 || (area.y1 - area.y0) % S != 0)
            {
                m_error = "Direct3D 12: writeTarget outside the target, or not whole pixels at its scale";
                return false;
            }
            const UINT W = static_cast<UINT>(area.x1 - area.x0), H = static_cast<UINT>(area.y1 - area.y0), w = W / static_cast<UINT>(S);
            const uint32_t *src = static_cast<const uint32_t *>(pixels);
            const auto texel = [&](UINT x, UINT y) { return src[static_cast<size_t>(y / S) * w + x / S]; };
            if (t.format == Format::D32F)
            {
                // A depth buffer copies whole: read it back, change the area, upload it all.
                std::vector<uint8_t> whole;
                if (!Device::readback(t, whole))
                    return false;
                uint32_t *texels = reinterpret_cast<uint32_t *>(whole.data());
                for (UINT y = 0; y < H; ++y)
                    for (UINT x = 0; x < W; ++x)
                        texels[static_cast<size_t>(y + area.y0) * t.width + x + area.x0] = texel(x, y);
                return upload(t, whole.data(), 4, t.state);
            }
            D3D12_RESOURCE_DESC rd = t.resource->GetDesc();
            rd.Width = W;
            rd.Height = H;
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
            UINT64 total = 0;
            m_device->GetCopyableFootprints(&rd, 0, 1, 0, &footprint, nullptr, nullptr, &total);
            uint8_t *base = nullptr;
            ID3D12Resource *staging = nullptr;
            UINT64 offset = 0;
            if (!stage(total, base, staging, offset))
                return false;
            footprint.Offset += offset;
            // Whole rows into the (write-combined) upload memory; at a scale each source row widened once.
            uint8_t *out = base + footprint.Offset;
            const size_t pitch = footprint.Footprint.RowPitch, bytes = static_cast<size_t>(W) * 4u;
            if (S == 1)
                for (UINT y = 0; y < H; ++y)
                    std::memcpy(out + y * pitch, src + static_cast<size_t>(y) * w, bytes);
            else
            {
                std::vector<uint32_t> line(W);
                for (UINT sy = 0; sy < H / static_cast<UINT>(S); ++sy)
                {
                    const uint32_t *in = src + static_cast<size_t>(sy) * w;
                    for (UINT sx = 0, x = 0; sx < w; ++sx)
                        for (int32_t k = 0; k < S; ++k)
                            line[x++] = in[sx];
                    for (int32_t k = 0; k < S; ++k)
                        std::memcpy(out + (static_cast<size_t>(sy) * S + k) * pitch, line.data(), bytes);
                }
            }
            const D3D12_RESOURCE_STATES previous = t.state;
            transition(t, D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_TEXTURE_COPY_LOCATION dst{};
            dst.pResource = t.resource.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_TEXTURE_COPY_LOCATION from{};
            from.pResource = staging;
            from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            from.PlacedFootprint = footprint;
            m_list->CopyTextureRegion(&dst, static_cast<UINT>(area.x0), static_cast<UINT>(area.y0), 0, &from, nullptr);
            transition(t, previous);
            return true;
        }

        bool D3D12Device::copyTargetToTexture(Texture &texture, const Rect &area, Texture &target, int32_t x, int32_t y, uint32_t scale,
                                              const TargetTexels &how)
        {
            const int32_t S = static_cast<int32_t>(std::max(scale, 1u));
            const int32_t w = area.x1 - area.x0, h = area.y1 - area.y0;
            if (m_recording || target.format != Format::R32U || w <= 0 || h <= 0)
            {
                m_error = "Direct3D 12: copyTargetToTexture inside a frame, without exact mode, or an empty area";
                return false;
            }
            auto &tex = static_cast<D3DTexture &>(texture);
            auto &src = static_cast<D3DTexture &>(target);
            if (m_texelsPipeline && tex.uav)
            {
                // gs_texels.hlsl: no read-back.
                if (m_transientUsed + 2 > kTransientSlots && (m_site = WaitSite::Transient, !submit()))
                    return false;
                if (!open())
                    return false;
                const UINT slot = m_transientBase + m_transientUsed;
                m_transientUsed += 2;
                D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
                uav.Format = DXGI_FORMAT_R32_UINT;
                uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                m_device->CreateUnorderedAccessView(src.resource.Get(), nullptr, &uav, cpuSlot(slot));
                uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                m_device->CreateUnorderedAccessView(tex.resource.Get(), nullptr, &uav, cpuSlot(slot + 1));
                transition(src, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                transition(tex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; // the frames before it wrote the target
                ID3D12GraphicsCommandList *list = m_list.Get();
                list->ResourceBarrier(1, &b);
                TexelsConstants c{};
                c.origin[0] = x;
                c.origin[1] = y;
                c.size[0] = static_cast<uint32_t>(w);
                c.size[1] = static_cast<uint32_t>(h);
                c.dest[0] = area.x0;
                c.dest[1] = area.y0;
                c.scale = static_cast<uint32_t>(S);
                c.mode = how.mode;
                c.texa = how.ta0 | how.ta1 << 8 | (how.aem ? 1u << 16 : 0u);
                list->SetComputeRootSignature(m_texelsSignature.Get());
                list->SetPipelineState(m_texelsPipeline.Get());
                list->SetComputeRoot32BitConstants(0, sizeof(c) / 4, &c, 0);
                list->SetComputeRootDescriptorTable(1, gpuSlot(slot));
                list->Dispatch((static_cast<UINT>(w) + 7u) / 8u, (static_cast<UINT>(h) + 7u) / 8u, 1);
                list->ResourceBarrier(1, &b); // before the frames after it write the target again
                transition(tex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                m_boundPso = nullptr;
                return true;
            }
            // On the CPU: the target's area read back, the centre samples converted, written into the texture.
            std::vector<uint8_t> bytes;
            if (!readback(target, Rect{x, y, x + w * S, y + h * S}, bytes))
                return false;
            if (bytes.size() != static_cast<size_t>(w) * S * h * S * 4u)
            {
                m_error = "Direct3D 12: copyTargetToTexture outside the target";
                return false;
            }
            const uint32_t *raw = reinterpret_cast<const uint32_t *>(bytes.data());
            std::vector<uint32_t> texels(static_cast<size_t>(w) * h);
            for (int32_t ty = 0; ty < h; ++ty)
                for (int32_t tx = 0; tx < w; ++tx)
                    texels[static_cast<size_t>(ty) * w + tx] =
                        targetTexel(raw[static_cast<size_t>(ty * S + S / 2) * (w * S) + tx * S + S / 2], how);
            return writeTarget(texture, area, 1, texels.data());
        }

        bool D3D12Device::createTexelsPipeline()
        {
            // Root signature: [0] TexelsConstants (b0), [1] the target and the texture (u0, u1).
            D3D12_DESCRIPTOR_RANGE range{};
            range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            range.NumDescriptors = 2;
            range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
            D3D12_ROOT_PARAMETER params[2]{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[0].Constants.Num32BitValues = sizeof(TexelsConstants) / 4;
            params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable.NumDescriptorRanges = 1;
            params[1].DescriptorTable.pDescriptorRanges = &range;
            params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            D3D12_ROOT_SIGNATURE_DESC rsd{};
            rsd.NumParameters = 2;
            rsd.pParameters = params;
            ComPtr<ID3DBlob> blob, errors;
            HRESULT hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors);
            if (FAILED(hr))
                return fail("D3D12SerializeRootSignature (texels)", hr);
            if (FAILED(hr = m_device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&m_texelsSignature))))
                return fail("CreateRootSignature (texels)", hr);
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = m_texelsSignature.Get();
            pd.CS = {kGsTexelsCsDxil, sizeof(kGsTexelsCsDxil)};
            if (FAILED(hr = m_device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&m_texelsPipeline))))
                return fail("CreateComputePipelineState (texels)", hr);
            return true;
        }

        bool D3D12Device::createGsMemoryPipelines()
        {
            // Root signature: [0] GsMemoryConstants (b0), [1] GS memory and the image (u0, u1).
            D3D12_DESCRIPTOR_RANGE range{};
            range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            range.NumDescriptors = 2;
            range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
            D3D12_ROOT_PARAMETER params[2]{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[0].Constants.Num32BitValues = sizeof(GsMemoryConstants) / 4;
            params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable.NumDescriptorRanges = 1;
            params[1].DescriptorTable.pDescriptorRanges = &range;
            params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            D3D12_ROOT_SIGNATURE_DESC rsd{};
            rsd.NumParameters = 2;
            rsd.pParameters = params;
            ComPtr<ID3DBlob> blob, errors;
            HRESULT hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors);
            if (FAILED(hr))
                return fail("D3D12SerializeRootSignature (GS memory)", hr);
            if (FAILED(hr = m_device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&m_gsMemorySignature))))
                return fail("CreateRootSignature (GS memory)", hr);
            const D3D12_SHADER_BYTECODE code[4] = {{kGsMemoryDecodeDxil, sizeof(kGsMemoryDecodeDxil)},
                                                   {kGsMemoryStoreDxil, sizeof(kGsMemoryStoreDxil)},
                                                   {kGsMemoryLoadDxil, sizeof(kGsMemoryLoadDxil)},
                                                   {kGsMemoryMergeDxil, sizeof(kGsMemoryMergeDxil)}};
            for (int i = 0; i < 4; ++i)
            {
                D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
                pd.pRootSignature = m_gsMemorySignature.Get();
                pd.CS = code[i];
                if (FAILED(hr = m_device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&m_gsMemoryPipelines[i]))))
                    return fail("CreateComputePipelineState (GS memory)", hr);
            }
            return true;
        }

        bool D3D12Device::gsMemoryBuffer()
        {
            if (m_gsMemory)
                return true;
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = kGsMemoryBytes;
            bd.Height = 1;
            bd.DepthOrArraySize = 1;
            bd.MipLevels = 1;
            bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            D3D12MA::ALLOCATION_DESC ad{};
            ad.HeapType = D3D12_HEAP_TYPE_DEFAULT;
            ad.Flags = D3D12MA::ALLOCATION_FLAG_COMMITTED; // a committed resource starts zeroed, as GSMemory does
            HRESULT hr = m_allocator->CreateResource(&ad, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, &m_gsMemoryAllocation,
                                                     IID_PPV_ARGS(&m_gsMemory));
            if (FAILED(hr))
            {
                m_gsMemory.Reset();
                m_gsMemoryAllocation.Reset();
                return fail("CreateResource (GS memory)", hr);
            }
            m_gsMemoryResourceState = D3D12_RESOURCE_STATE_COMMON;
            return true;
        }

        void D3D12Device::gsMemoryState(D3D12_RESOURCE_STATES to)
        {
            D3D12_RESOURCE_BARRIER b{};
            if (m_gsMemoryResourceState == to)
            {
                if (to != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
                    return;
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; // one pass after the other
                b.UAV.pResource = m_gsMemory.Get();
            }
            else
            {
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition.pResource = m_gsMemory.Get();
                b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                b.Transition.StateBefore = m_gsMemoryResourceState;
                b.Transition.StateAfter = to;
                m_gsMemoryResourceState = to;
            }
            m_list->ResourceBarrier(1, &b);
        }

        bool D3D12Device::gsMemoryRanges(const GsMemoryRange *ranges, size_t count, UINT64 &bytes)
        {
            bytes = 0;
            if (m_recording)
            {
                m_error = "Direct3D 12: GS memory copy inside a frame";
                return false;
            }
            if (!gsMemorySupported())
            {
                m_error = "Direct3D 12: no GS memory on the GPU";
                return false;
            }
            for (size_t i = 0; i < count; ++i)
            {
                if (ranges[i].offset > kGsMemoryBytes || ranges[i].bytes > kGsMemoryBytes - ranges[i].offset || !ranges[i].host)
                {
                    m_error = "Direct3D 12: GS memory copy outside GS memory";
                    return false;
                }
                bytes += ranges[i].bytes;
            }
            return gsMemoryBuffer();
        }

        bool D3D12Device::gsMemoryWrite(const GsMemoryRange *ranges, size_t count)
        {
            UINT64 bytes = 0;
            if (!gsMemoryRanges(ranges, count, bytes))
                return false;
            if (bytes == 0)
                return true;
            uint8_t *base = nullptr;
            ID3D12Resource *buffer = nullptr;
            UINT64 offset = 0;
            if (!stage(bytes, base, buffer, offset)) // opens the list
                return false;
            gsMemoryState(D3D12_RESOURCE_STATE_COPY_DEST);
            UINT64 at = offset;
            for (size_t i = 0; i < count; ++i)
                if (ranges[i].bytes)
                {
                    std::memcpy(base + at, ranges[i].host, ranges[i].bytes);
                    m_list->CopyBufferRegion(m_gsMemory.Get(), ranges[i].offset, buffer, at, ranges[i].bytes);
                    at += ranges[i].bytes;
                }
            return true;
        }

        bool D3D12Device::gsMemoryRead(const GsMemoryRange *ranges, size_t count)
        {
            UINT64 bytes = 0;
            if (!gsMemoryRanges(ranges, count, bytes))
                return false;
            if (bytes == 0)
                return true;
            HRESULT hr = S_OK;
            if (bytes > m_readbackSize)
            {
                // No submission still uses the old one: every read-back waits for its copy.
                m_readbackBuffer.Reset();
                m_readbackAllocation.Reset();
                m_readbackSize = 0;
                const UINT64 size = (std::max<UINT64>(bytes, 4u << 20u) + 0xFFFFFu) & ~UINT64{0xFFFFFu};
                D3D12_RESOURCE_DESC bd{};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bd.Width = size;
                bd.Height = 1;
                bd.DepthOrArraySize = 1;
                bd.MipLevels = 1;
                bd.SampleDesc.Count = 1;
                bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                D3D12MA::ALLOCATION_DESC ad{};
                ad.HeapType = D3D12_HEAP_TYPE_READBACK;
                hr = m_allocator->CreateResource(&ad, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, &m_readbackAllocation,
                                                 IID_PPV_ARGS(&m_readbackBuffer));
                if (FAILED(hr))
                    return fail("CreateResource (readback)", hr);
                m_readbackSize = size;
            }
            ID3D12Resource *host = m_readbackBuffer.Get();
            if (!open())
                return false;
            gsMemoryState(D3D12_RESOURCE_STATE_COPY_SOURCE);
            UINT64 at = 0;
            for (size_t i = 0; i < count; ++i)
                if (ranges[i].bytes)
                {
                    m_list->CopyBufferRegion(host, at, m_gsMemory.Get(), ranges[i].offset, ranges[i].bytes);
                    at += ranges[i].bytes;
                }
            if ((m_site = WaitSite::GsMemoryRead, !submit(true))) // the CPU reads the result
                return false;
            uint8_t *mapped = nullptr;
            const D3D12_RANGE range{0, static_cast<SIZE_T>(bytes)};
            if (FAILED(hr = host->Map(0, &range, reinterpret_cast<void **>(&mapped))))
                return fail("Map (readback)", hr);
            at = 0;
            for (size_t i = 0; i < count; ++i)
                if (ranges[i].bytes)
                {
                    std::memcpy(ranges[i].host, mapped + at, ranges[i].bytes);
                    at += ranges[i].bytes;
                }
            const D3D12_RANGE none{0, 0};
            host->Unmap(0, &none);
            return true;
        }

        bool D3D12Device::gsMemoryOp(const GsMemoryOp &op)
        {
            const bool merge = op.kind == GsMemoryOp::Merge; // no image: u1 gets a null view
            if (m_recording || !gsMemorySupported() || (!op.image && !merge) || op.kind > GsMemoryOp::Merge)
            {
                m_error = "Direct3D 12: gsMemoryOp inside a frame, without GS memory on the GPU, or without an image";
                return false;
            }
            const GsMemoryConstants &k = op.constants;
            const uint64_t S = std::max(k.scale, 1u);
            const bool decode = op.kind == GsMemoryOp::Decode;
            if (k.size[0] == 0 || k.size[1] == 0)
                return true;
            if (merge ? (k.size[0] > 2048u || k.size[1] > kGsMemoryMergePages) : false)
            {
                m_error = "Direct3D 12: gsMemoryOp Merge with more than its slots";
                return false;
            }
            D3DTexture *const imagePtr = merge ? nullptr : static_cast<D3DTexture *>(op.image);
            if (!merge && (decode ? (imagePtr->format != Format::RGBA8 || !imagePtr->uav || uint64_t{k.origin[0]} + k.size[0] > imagePtr->width ||
                                     uint64_t{k.origin[1]} + k.size[1] > imagePtr->height)
                       : (imagePtr->format != Format::R32U || (uint64_t{k.origin[0]} + k.size[0]) * S > imagePtr->width ||
                          std::min(uint64_t{k.origin[1]} + k.size[1], uint64_t{k.height}) * S > imagePtr->height)))
            {
                m_error = "Direct3D 12: gsMemoryOp outside its image, or the wrong image";
                return false;
            }
            if (!gsMemoryBuffer())
                return false;
            if (m_transientUsed + 2 > kTransientSlots && (m_site = WaitSite::Transient, !submit()))
                return false;
            if (!open())
                return false;
            const UINT slot = m_transientBase + m_transientUsed;
            m_transientUsed += 2;
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
            uav.Format = DXGI_FORMAT_R32_TYPELESS;
            uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            uav.Buffer.NumElements = static_cast<UINT>(kGsMemoryBytes / 4);
            uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            m_device->CreateUnorderedAccessView(m_gsMemory.Get(), nullptr, &uav, cpuSlot(slot));
            uav = {};
            uav.Format = decode ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R32_UINT;
            uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            m_device->CreateUnorderedAccessView(merge ? nullptr : imagePtr->resource.Get(), nullptr, &uav, cpuSlot(slot + 1));
            ID3D12GraphicsCommandList *list = m_list.Get();
            gsMemoryState(D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            if (!merge)
                transition(*imagePtr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; // the frames before it wrote the target
            list->ResourceBarrier(1, &b);
            list->SetComputeRootSignature(m_gsMemorySignature.Get());
            list->SetPipelineState(m_gsMemoryPipelines[op.kind].Get());
            list->SetComputeRoot32BitConstants(0, sizeof(k) / 4, &k, 0);
            list->SetComputeRootDescriptorTable(1, gpuSlot(slot));
            list->Dispatch((k.size[0] + 7u) / 8u, (k.size[1] + 7u) / 8u, 1);
            list->ResourceBarrier(1, &b); // before what comes after it uses the memory or the image
            if (decode)
                transition(*imagePtr, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            m_boundPso = nullptr;
            return true;
        }

        bool D3D12Device::createPresentPipelines()
        {
            // The blit: [0] the picture (t0) in a table, a static linear sampler (s0).
            D3D12_DESCRIPTOR_RANGE range{};
            range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            range.NumDescriptors = 1;
            range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
            D3D12_ROOT_PARAMETER param{};
            param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            param.DescriptorTable.NumDescriptorRanges = 1;
            param.DescriptorTable.pDescriptorRanges = &range;
            param.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            D3D12_STATIC_SAMPLER_DESC sampler{};
            sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
            sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sampler.MaxLOD = D3D12_FLOAT32_MAX;
            sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            D3D12_ROOT_SIGNATURE_DESC rsd{};
            rsd.NumParameters = 1;
            rsd.pParameters = &param;
            rsd.NumStaticSamplers = 1;
            rsd.pStaticSamplers = &sampler;
            ComPtr<ID3DBlob> blob, errors;
            HRESULT hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors);
            if (FAILED(hr))
                return fail("D3D12SerializeRootSignature (blit)", hr);
            if (FAILED(hr = m_device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&m_blitSignature))))
                return fail("CreateRootSignature (blit)", hr);
            D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = m_blitSignature.Get();
            pd.VS = {kGsBlitVsDxil, sizeof(kGsBlitVsDxil)};
            pd.PS = {kGsBlitPsDxil, sizeof(kGsBlitPsDxil)};
            pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            pd.SampleMask = UINT_MAX;
            pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            pd.RasterizerState.DepthClipEnable = TRUE;
            pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            pd.NumRenderTargets = 1;
            pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
            pd.SampleDesc.Count = 1;
            if (FAILED(hr = m_device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&m_blitPipeline))))
                return fail("CreateGraphicsPipelineState (blit)", hr);

            // Tearing for vsync 0 where the system has it (else Present(0) without it, as mailbox).
            ComPtr<IDXGIFactory5> factory5;
            BOOL tearing = FALSE;
            m_tearing = SUCCEEDED(m_factory.As(&factory5)) &&
                        SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing))) && tearing;

            // The merge (exact mode only: its sources are R32U targets): [0] MergeConstants (b0), [1] the two circuits'
            // targets and the picture (u0 to u2). Without it the caller merges on the CPU (not an error).
            if (!m_exactSupported)
                return true;
            D3D12_DESCRIPTOR_RANGE uavs{};
            uavs.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            uavs.NumDescriptors = 3;
            uavs.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
            D3D12_ROOT_PARAMETER params[2]{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[0].Constants.Num32BitValues = sizeof(MergeConstants) / 4;
            params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable.NumDescriptorRanges = 1;
            params[1].DescriptorTable.pDescriptorRanges = &uavs;
            params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            D3D12_ROOT_SIGNATURE_DESC msd{};
            msd.NumParameters = 2;
            msd.pParameters = params;
            blob.Reset();
            errors.Reset();
            ComPtr<ID3D12RootSignature> signature;
            ComPtr<ID3D12PipelineState> pipeline;
            D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
            if (FAILED(hr = D3D12SerializeRootSignature(&msd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
                FAILED(hr = m_device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&signature))))
            {
                std::fprintf(stderr, "Direct3D 12: merge root signature failed (0x%08lX); the present merges on the CPU\n",
                             static_cast<unsigned long>(hr));
                return true;
            }
            cd.pRootSignature = signature.Get();
            cd.CS = {kGsPresentCsDxil, sizeof(kGsPresentCsDxil)};
            if (FAILED(hr = m_device->CreateComputePipelineState(&cd, IID_PPV_ARGS(&pipeline))))
            {
                std::fprintf(stderr, "Direct3D 12: merge pipeline failed (0x%08lX); the present merges on the CPU\n",
                             static_cast<unsigned long>(hr));
                return true;
            }
            m_mergeSignature = std::move(signature);
            m_mergePipeline = std::move(pipeline);
            return true;
        }

        bool D3D12Device::attachPresent(const PresentWindow &window)
        {
            detachPresent();
            if (!m_presentEnabled || window.kind != PresentWindow::Kind::Win32 || !window.window)
            {
                m_error = "Direct3D 12: no present (not a Win32 window, or DeviceOptions::present off)";
                return false;
            }
            const HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(window.window));
            RECT client{};
            GetClientRect(hwnd, &client);
            DXGI_SWAP_CHAIN_DESC1 sd{};
            sd.Width = static_cast<UINT>(std::max<LONG>(client.right - client.left, 8));
            sd.Height = static_cast<UINT>(std::max<LONG>(client.bottom - client.top, 8));
            sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            sd.SampleDesc.Count = 1;
            sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            sd.BufferCount = kBackBuffers;
            sd.Scaling = DXGI_SCALING_STRETCH;
            sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
            sd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT | (m_tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u);
            ComPtr<IDXGISwapChain1> swapchain1;
            HRESULT hr = m_factory->CreateSwapChainForHwnd(m_queue.Get(), hwnd, &sd, nullptr, nullptr, &swapchain1);
            if (FAILED(hr))
                return fail("CreateSwapChainForHwnd", hr);
            // The host window owns F11 and Alt+Enter (borderless; no exclusive full screen).
            m_factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
            if (FAILED(hr = swapchain1.As(&m_swapchain)))
            {
                m_swapchain.Reset();
                return fail("IDXGISwapChain3", hr);
            }
            m_swapFlags = sd.Flags;
            m_swapWidth = sd.Width;
            m_swapHeight = sd.Height;
            // At most two frames queued: FIFO waits for the display without a third frame of latency.
            m_swapchain->SetMaximumFrameLatency(2);
            m_latency = m_swapchain->GetFrameLatencyWaitableObject();
            D3D12_DESCRIPTOR_HEAP_DESC hd{};
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
            hd.NumDescriptors = kBackBuffers;
            if (FAILED(hr = m_device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&m_swapRtvHeap))) || !swapBuffers())
            {
                const std::string error = FAILED(hr) ? "Direct3D 12: CreateDescriptorHeap (swapchain) failed" : m_error;
                detachPresent();
                m_error = error;
                return false;
            }
            return true;
        }

        bool D3D12Device::swapBuffers()
        {
            D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_swapRtvHeap->GetCPUDescriptorHandleForHeapStart();
            for (UINT i = 0; i < kBackBuffers; ++i, rtv.ptr += m_rtvSize)
            {
                const HRESULT hr = m_swapchain->GetBuffer(i, IID_PPV_ARGS(&m_backBuffers[i]));
                if (FAILED(hr))
                    return fail("GetBuffer (swapchain)", hr);
                m_device->CreateRenderTargetView(m_backBuffers[i].Get(), nullptr, rtv);
            }
            return true;
        }

        void D3D12Device::detachPresent()
        {
            // submit(true) waits for every submission: after it nothing uses the back buffers or the picture.
            if ((m_site = WaitSite::Swapchain, !submit(true)))
                std::fprintf(stderr, "%s (detaching the present)\n", m_error.c_str());
            if (m_resizes) // n5-5: the F11 cost (the first size comes from attachPresent, not from here)
                std::fprintf(stderr, "[gs] native: Direct3D 12 presents: %llu resizes in %.1f ms (longest %.1f ms; GPU wait %.1f ms)%s\n",
                             static_cast<unsigned long long>(m_resizes), m_resizeMicros / 1000.0, m_resizeMaxMicros / 1000.0,
                             m_resizeWaitMicros / 1000.0, keepSwapchain() ? ", PS2X_NATIVE_SWAP_KEEP" : "");
            m_resizes = m_resizeMicros = m_resizeMaxMicros = m_resizeWaitMicros = 0;
            for (auto &b : m_backBuffers)
                b.Reset();
            m_swapRtvHeap.Reset();
            if (m_latency)
                CloseHandle(m_latency);
            m_latency = nullptr;
            m_swapchain.Reset();
            m_swapWidth = m_swapHeight = 0;
            m_picture.reset();
            destroyOverlay();
        }

        bool D3D12Device::pictureReady(uint32_t width, uint32_t height)
        {
            if (m_picture && m_picture->width == width && m_picture->height == height)
                return true;
            m_picture.reset(); // its resource and view slot go when the open submission is done
            auto t = createTexture(width, height, nullptr, true);
            if (!t)
                return false;
            m_picture.reset(static_cast<D3DTexture *>(t.release()));
            return true;
        }

        PresentResult D3D12Device::swapReady(uint32_t areaWidth, uint32_t areaHeight)
        {
            const UINT w = std::min<UINT>(areaWidth, D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION),
                       h = std::min<UINT>(areaHeight, D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION);
            if (w != m_swapWidth || h != m_swapHeight)
            {
                // ResizeBuffers needs every reference to the back buffers gone and the GPU done with them.
                // keepSwapchain: only the last present's submission uses them (showPicture records them last,
                // right before its submit), so its fence is enough and the open submission keeps recording.
                using Clock = std::chrono::steady_clock;
                const auto micros = [](Clock::time_point from) {
                    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - from).count());
                };
                const auto resizeFrom = Clock::now();
                if (keepSwapchain())
                {
                    if (m_fence->GetCompletedValue() < m_presentFence)
                    {
                        const auto waitFrom = Clock::now();
                        HRESULT hr = m_fence->SetEventOnCompletion(m_presentFence, m_event);
                        if (FAILED(hr) || WaitForSingleObject(m_event, kFenceTimeoutMs) != WAIT_OBJECT_0)
                        {
                            const HRESULT removed = m_device->GetDeviceRemovedReason();
                            fail(FAILED(removed) ? "present fence (device removed)" : "present fence wait",
                                 FAILED(removed) ? removed : (FAILED(hr) ? hr : E_FAIL));
                            return PresentResult::Failed;
                        }
                        const uint64_t waited = micros(waitFrom);
                        ++m_sites.sites[static_cast<size_t>(WaitSite::Swapchain)].syncWaits;
                        m_sites.sites[static_cast<size_t>(WaitSite::Swapchain)].syncMicros += waited;
                        m_resizeWaitMicros += waited;
                    }
                }
                else
                {
                    const auto waitFrom = Clock::now();
                    if ((m_site = WaitSite::Swapchain, !submit(true)))
                        return PresentResult::Failed;
                    m_resizeWaitMicros += micros(waitFrom);
                }
                for (auto &b : m_backBuffers)
                    b.Reset();
                HRESULT hr = m_swapchain->ResizeBuffers(kBackBuffers, w, h, DXGI_FORMAT_UNKNOWN, m_swapFlags);
                if (FAILED(hr))
                {
                    const HRESULT removed = m_device->GetDeviceRemovedReason();
                    fail(FAILED(removed) ? "ResizeBuffers (device removed)" : "ResizeBuffers", FAILED(removed) ? removed : hr);
                    return PresentResult::Failed;
                }
                m_swapWidth = w;
                m_swapHeight = h;
                if (!swapBuffers())
                    return PresentResult::Failed;
                const uint64_t took = micros(resizeFrom);
                ++m_resizes;
                m_resizeMicros += took;
                m_resizeMaxMicros = std::max(m_resizeMaxMicros, took);
            }
            if (m_latency)
            {
                const auto latencyFrom = std::chrono::steady_clock::now();
                // A zero wait first tells a wait apart (it takes the signal when there is one, as the timed wait would).
                if (WaitForSingleObjectEx(m_latency, 0, FALSE) == WAIT_TIMEOUT)
                {
                    WaitForSingleObjectEx(m_latency, kLatencyWaitMs, FALSE);
                    ++m_sites.presentWaits;
                    m_sites.presentMicros += static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - latencyFrom).count());
                }
                m_latencyMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - latencyFrom).count();
            }
            return PresentResult::Shown;
        }

        PresentResult D3D12Device::showPicture(uint32_t areaWidth, uint32_t areaHeight, const Rect &dst, uint32_t vsync,
                                               const OverlayList *overlay)
        {
            if (!open())
                return PresentResult::Failed;
            transition(*m_picture, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            // The overlay (n3 S5c), only when it has draws: its uploads go before the back buffer's barrier. Without
            // one nothing more is recorded.
            D3D12_VERTEX_BUFFER_VIEW overlayVertices{};
            D3D12_INDEX_BUFFER_VIEW overlayIndices{};
            bool drawOverlay = false;
            if (overlay && !overlay->commands.empty() && !m_overlayOff && overlayValid(*overlay))
            {
                const std::string before = m_error;
                drawOverlay = overlayObjects() && overlayPrepare(*overlay, overlayVertices, overlayIndices);
                if (!drawOverlay)
                {
                    if (!m_open) // a submission failed on the way: the device's error, not the overlay's
                        return PresentResult::Failed;
                    overlayFail(before);
                }
            }
            ID3D12GraphicsCommandList *list = m_list.Get();
            const UINT index = m_swapchain->GetCurrentBackBufferIndex();
            ID3D12Resource *back = m_backBuffers[index].Get();
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = back;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
            list->ResourceBarrier(1, &b);
            D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_swapRtvHeap->GetCPUDescriptorHandleForHeapStart();
            rtv.ptr += static_cast<SIZE_T>(index) * m_rtvSize;
            const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            list->ClearRenderTargetView(rtv, black, 0, nullptr);
            // The fit rectangle is in the area's pixels; the swapchain is at the area's size unless it was clamped.
            auto scaled = [](int32_t v, uint32_t to, uint32_t from)
            { return static_cast<int32_t>(static_cast<int64_t>(v) * static_cast<int64_t>(to) / static_cast<int64_t>(from)); };
            const int32_t x0 = std::clamp(scaled(dst.x0, m_swapWidth, areaWidth), 0, int32_t(m_swapWidth));
            const int32_t y0 = std::clamp(scaled(dst.y0, m_swapHeight, areaHeight), 0, int32_t(m_swapHeight));
            const int32_t x1 = std::clamp(scaled(dst.x1, m_swapWidth, areaWidth), 0, int32_t(m_swapWidth));
            const int32_t y1 = std::clamp(scaled(dst.y1, m_swapHeight, areaHeight), 0, int32_t(m_swapHeight));
            if (x1 > x0 && y1 > y0)
            {
                list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
                list->SetGraphicsRootSignature(m_blitSignature.Get());
                list->SetPipelineState(m_blitPipeline.Get());
                list->SetGraphicsRootDescriptorTable(0, m_picture->srv);
                const D3D12_VIEWPORT viewport{float(x0), float(y0), float(x1 - x0), float(y1 - y0), 0.0f, 1.0f};
                const D3D12_RECT scissor{x0, y0, x1, y1};
                list->RSSetViewports(1, &viewport);
                list->RSSetScissorRects(1, &scissor);
                list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                list->DrawInstanced(3, 1, 0, 0);
            }
            if (drawOverlay)
                overlayDraw(*overlay, rtv, overlayVertices, overlayIndices);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            list->ResourceBarrier(1, &b);
            // The list's next user sets its own state (open() and applyFrame() set the draws' root signature and state).
            m_boundPso = nullptr;
            m_boundTexture = m_boundVu = 0;
            m_boundTopology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
            m_scissorBound = m_ringBound = m_spanBound = false;
            ++m_sites.presents;
            if ((m_site = WaitSite::Present, !submit()))
                return PresentResult::Failed;
            m_presentFence = m_fenceValue; // the submission that drew into the back buffer (swapReady's keep wait)
            // vsync 1: FIFO; 2: the newest image replaces a queued one (flip model, interval 0, no tearing: mailbox);
            // 0: tearing where the system allows it, else as 2.
            const UINT interval = vsync == 1 ? 1u : 0u;
            const UINT flags = vsync == 0 && m_tearing ? DXGI_PRESENT_ALLOW_TEARING : 0u;
            // qpresent_ms / qpresent_cpu_ms: the Present call alone, its wall and its CPU time (n4c-3)
            const auto presentFrom = std::chrono::steady_clock::now();
            const int64_t presentCpuFrom = threadCpuNow();
            const HRESULT hr = m_swapchain->Present(interval, flags);
            m_phases.queuePresentCpu = threadCpuMs(presentCpuFrom, threadCpuNow());
            m_phases.queuePresent = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - presentFrom).count();
            if (hr == DXGI_STATUS_OCCLUDED)
                return PresentResult::Skipped;
            if (FAILED(hr))
            {
                const HRESULT removed = m_device->GetDeviceRemovedReason();
                fail(FAILED(removed) ? "Present (device removed)" : "Present", FAILED(removed) ? removed : hr);
                return PresentResult::Failed;
            }
            return PresentResult::Shown;
        }

        bool D3D12Device::overlayObjects()
        {
            if (m_overlayPipeline)
                return true;
            // [0] OverlayConstants (b0, 4 values, vertex shader), [1] the texture (t0) in a table; a static linear clamp
            // sampler (s0) with no mip filter, as the Vulkan pass's.
            D3D12_DESCRIPTOR_RANGE range{};
            range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            range.NumDescriptors = 1;
            range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
            D3D12_ROOT_PARAMETER params[2]{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[0].Constants.Num32BitValues = 4;
            params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable.NumDescriptorRanges = 1;
            params[1].DescriptorTable.pDescriptorRanges = &range;
            params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            D3D12_STATIC_SAMPLER_DESC sampler{};
            sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
            sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sampler.MaxLOD = D3D12_FLOAT32_MAX;
            sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            D3D12_ROOT_SIGNATURE_DESC rsd{};
            rsd.NumParameters = 2;
            rsd.pParameters = params;
            rsd.NumStaticSamplers = 1;
            rsd.pStaticSamplers = &sampler;
            rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
            ComPtr<ID3DBlob> blob, errors;
            HRESULT hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors);
            if (FAILED(hr))
                return fail("D3D12SerializeRootSignature (overlay)", hr);
            if (FAILED(hr = m_device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                          IID_PPV_ARGS(&m_overlaySignature))))
                return fail("CreateRootSignature (overlay)", hr);
            // OverlayVertex: position, uv, RGBA8 colour (R in the low byte).
            static const D3D12_INPUT_ELEMENT_DESC layout[3] = {
                {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, offsetof(OverlayVertex, x), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, offsetof(OverlayVertex, u), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, offsetof(OverlayVertex, color), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            };
            D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = m_overlaySignature.Get();
            pd.VS = {kGsOverlayVsDxil, sizeof(kGsOverlayVsDxil)};
            pd.PS = {kGsOverlayPsDxil, sizeof(kGsOverlayPsDxil)};
            pd.InputLayout = {layout, 3};
            // Straight alpha over the picture; the alpha channel as the Vulkan pass's (ONE, INV_SRC_ALPHA).
            D3D12_RENDER_TARGET_BLEND_DESC &blend = pd.BlendState.RenderTarget[0];
            blend.BlendEnable = TRUE;
            blend.SrcBlend = D3D12_BLEND_SRC_ALPHA;
            blend.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
            blend.BlendOp = D3D12_BLEND_OP_ADD;
            blend.SrcBlendAlpha = D3D12_BLEND_ONE;
            blend.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
            blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
            blend.LogicOp = D3D12_LOGIC_OP_NOOP;
            blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            pd.SampleMask = UINT_MAX;
            pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            pd.RasterizerState.DepthClipEnable = TRUE;
            pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            pd.NumRenderTargets = 1;
            pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM; // the swapchain's (attachPresent)
            pd.SampleDesc.Count = 1;
            if (FAILED(hr = m_device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&m_overlayPipeline))))
            {
                m_overlaySignature.Reset();
                return fail("CreateGraphicsPipelineState (overlay)", hr);
            }
            return true;
        }

        bool D3D12Device::overlayPrepare(const OverlayList &list, D3D12_VERTEX_BUFFER_VIEW &vertices, D3D12_INDEX_BUFFER_VIEW &indices)
        {
            // The host's textures: drop the ids it no longer has (their resources go once the submissions that use them
            // are done), make the new ones, upload the changed ones (the copy is ordered after the earlier presents'
            // reads on the queue, as the picture's upload).
            const auto alive = [&list](uint64_t id)
            {
                for (const OverlayTexture &t : list.textures)
                    if (t.id == id)
                        return true;
                return false;
            };
            for (auto it = m_overlayTextures.begin(); it != m_overlayTextures.end();)
                if (alive(it->first))
                    ++it;
                else
                    it = m_overlayTextures.erase(it);
            for (const OverlayTexture &t : list.textures)
            {
                OverlayGpu &gpu = m_overlayTextures[t.id];
                const bool sameSize = gpu.texture && gpu.texture->width == t.width && gpu.texture->height == t.height;
                if (sameSize && gpu.version == t.version)
                    continue;
                if (sameSize)
                {
                    if (!upload(*gpu.texture, t.rgba->data(), 4, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE))
                        return false;
                }
                else
                {
                    gpu.texture.reset();
                    auto made = createTexture(t.width, t.height, t.rgba->data(), false);
                    if (!made)
                        return false;
                    gpu.texture.reset(static_cast<D3DTexture *>(made.release()));
                }
                gpu.version = t.version;
            }
            // Vertices and indices in one staging range (two ranges could land in two submissions' rings).
            const UINT64 vertexBytes = list.vertices.size() * sizeof(OverlayVertex);
            const UINT64 indexAt = (vertexBytes + 255u) & ~UINT64(255u);
            const UINT64 indexBytes = list.indices.size() * sizeof(uint16_t);
            uint8_t *base = nullptr;
            ID3D12Resource *buffer = nullptr;
            UINT64 offset = 0;
            if (!stage(indexAt + indexBytes, base, buffer, offset))
                return false;
            if (vertexBytes)
                std::memcpy(base + offset, list.vertices.data(), static_cast<size_t>(vertexBytes));
            if (indexBytes)
                std::memcpy(base + offset + indexAt, list.indices.data(), static_cast<size_t>(indexBytes));
            const D3D12_GPU_VIRTUAL_ADDRESS at = buffer->GetGPUVirtualAddress() + offset;
            vertices = {at, static_cast<UINT>(vertexBytes), static_cast<UINT>(sizeof(OverlayVertex))};
            indices = {at + indexAt, static_cast<UINT>(indexBytes), DXGI_FORMAT_R16_UINT};
            return true;
        }

        void D3D12Device::overlayDraw(const OverlayList &list, D3D12_CPU_DESCRIPTOR_HANDLE rtv, const D3D12_VERTEX_BUFFER_VIEW &vertices,
                                      const D3D12_INDEX_BUFFER_VIEW &indices)
        {
            ID3D12GraphicsCommandList *cmd = m_list.Get();
            cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            cmd->SetGraphicsRootSignature(m_overlaySignature.Get());
            cmd->SetPipelineState(m_overlayPipeline.Get());
            const float w = static_cast<float>(m_swapWidth), h = static_cast<float>(m_swapHeight);
            const D3D12_VIEWPORT viewport{0.0f, 0.0f, w, h, 0.0f, 1.0f};
            cmd->RSSetViewports(1, &viewport);
            cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            cmd->IASetVertexBuffers(0, 1, &vertices);
            cmd->IASetIndexBuffer(&indices);
            // Display units to normalised device coordinates, y up.
            const float constants[4] = {2.0f / list.displayWidth, -2.0f / list.displayHeight,
                                        -1.0f - list.displayX * 2.0f / list.displayWidth, 1.0f + list.displayY * 2.0f / list.displayHeight};
            cmd->SetGraphicsRoot32BitConstants(0, 4, constants, 0);
            // Clip rectangles to back buffer pixels; the display area covers the whole back buffer (the window's).
            const float sx = w / list.displayWidth, sy = h / list.displayHeight;
            UINT64 bound = 0;
            for (const OverlayCommand &c : list.commands)
            {
                if (c.indexCount == 0)
                    continue;
                const float x0 = std::fmax((c.clip[0] - list.displayX) * sx, 0.0f), y0 = std::fmax((c.clip[1] - list.displayY) * sy, 0.0f);
                const float x1 = std::fmin((c.clip[2] - list.displayX) * sx, w), y1 = std::fmin((c.clip[3] - list.displayY) * sy, h);
                if (!(x1 > x0) || !(y1 > y0))
                    continue;
                const auto found = m_overlayTextures.find(c.texture);
                if (found == m_overlayTextures.end() || !found->second.texture)
                    continue;
                const D3D12_RECT scissor{static_cast<LONG>(x0), static_cast<LONG>(y0), static_cast<LONG>(x1), static_cast<LONG>(y1)};
                if (scissor.right <= scissor.left || scissor.bottom <= scissor.top)
                    continue;
                cmd->RSSetScissorRects(1, &scissor);
                const D3D12_GPU_DESCRIPTOR_HANDLE srv = found->second.texture->srv;
                if (srv.ptr != bound)
                {
                    bound = srv.ptr;
                    cmd->SetGraphicsRootDescriptorTable(1, srv);
                }
                cmd->DrawIndexedInstanced(c.indexCount, 1, c.indexOffset, static_cast<INT>(c.vertexOffset), 0);
            }
        }

        void D3D12Device::overlayFail(const std::string &restore)
        {
            // The overlay's own failure: one line, then the picture goes on without it until the next attachPresent.
            std::fprintf(stderr, "[gs] native: Direct3D 12 overlay off (%s); the host UI is not drawn\n", m_error.c_str());
            m_error = restore;
            m_overlayTextures.clear();
            m_overlayOff = true;
        }

        void D3D12Device::destroyOverlay()
        {
            m_overlayTextures.clear(); // each resource goes when the submission that may use it is done (retire)
            m_overlayPipeline.Reset();
            m_overlaySignature.Reset();
            m_overlayOff = false;
        }

        PresentResult D3D12Device::present(const PresentFrame &frame)
        {
            if (!m_swapchain)
            {
                m_error = "Direct3D 12: present without attachPresent";
                return PresentResult::Failed;
            }
            m_phases = {}; // measured by presentMerged only
            if (m_recording)
            {
                m_error = "Direct3D 12: present inside a frame";
                return PresentResult::Failed;
            }
            if (!frame.rgba || !frame.width || !frame.height || !frame.areaWidth || !frame.areaHeight)
                return PresentResult::Skipped;
            if (!pictureReady(frame.width, frame.height))
                return PresentResult::Failed;
            const PresentResult ready = swapReady(frame.areaWidth, frame.areaHeight);
            if (ready != PresentResult::Shown)
                return ready;
            if (!upload(*m_picture, frame.rgba, 4, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE))
                return PresentResult::Failed;
            return showPicture(frame.areaWidth, frame.areaHeight, frame.dst, frame.vsync, frame.overlay);
        }

        PresentResult D3D12Device::presentMerged(const PresentMerge &merge)
        {
            if (!m_swapchain)
            {
                m_error = "Direct3D 12: presentMerged without attachPresent";
                return PresentResult::Failed;
            }
            using PhaseClock = std::chrono::steady_clock;
            auto ms = [](PhaseClock::time_point a, PhaseClock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
            m_phases = {};
            m_retireMs = m_latencyMs = 0;
            const auto phase0 = PhaseClock::now();
            if (!m_mergePipeline || m_recording)
            {
                m_error = "Direct3D 12: presentMerged without exact mode, or inside a frame";
                return PresentResult::Failed;
            }
            if (!merge.width || !merge.height || !merge.areaWidth || !merge.areaHeight)
                return PresentResult::Skipped;
            // The circuits' targets; a circuit that is off binds the other one's (the shader does not read it).
            D3DTexture *sources[2] = {nullptr, nullptr};
            for (uint32_t c = 0; c < 2; ++c)
            {
                const MergeCircuit &circuit = merge.circuits[c];
                if (!circuit.source)
                    continue;
                auto &t = static_cast<D3DTexture &>(*circuit.source);
                if (t.format != Format::R32U || circuit.hdiv <= 0 || circuit.vdiv <= 0)
                {
                    m_error = "Direct3D 12: presentMerged from a texture that is not an exact-mode target";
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
            if (!pictureReady(merge.width, merge.height))
                return PresentResult::Failed;
            const PresentResult ready = swapReady(merge.areaWidth, merge.areaHeight);
            if (ready != PresentResult::Shown)
                return ready;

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
            k.size[0] = merge.width;
            k.size[1] = merge.height;
            k.size[2] = std::max(merge.scale, 1u);
            k.size[3] = (merge.mmod ? 1u : 0u) | (merge.slbg ? 2u : 0u) | ((merge.alp & 0xFFu) << 8);
            k.bgcolor = merge.bgcolor;

            // After the frames that drew the targets, in the same list: one submission with the blit.
            if (m_transientUsed + 3 > kTransientSlots && (m_site = WaitSite::Transient, !submit()))
                return PresentResult::Failed;
            if (!open())
                return PresentResult::Failed;
            const UINT slot = m_transientBase + m_transientUsed;
            m_transientUsed += 3;
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
            uav.Format = DXGI_FORMAT_R32_UINT;
            uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            m_device->CreateUnorderedAccessView(sources[0]->resource.Get(), nullptr, &uav, cpuSlot(slot));
            m_device->CreateUnorderedAccessView(sources[1]->resource.Get(), nullptr, &uav, cpuSlot(slot + 1));
            uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            m_device->CreateUnorderedAccessView(m_picture->resource.Get(), nullptr, &uav, cpuSlot(slot + 2));
            ID3D12GraphicsCommandList *list = m_list.Get();
            transition(*sources[0], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            transition(*sources[1], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            transition(*m_picture, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; // the frames before it wrote the targets
            list->ResourceBarrier(1, &b);
            list->SetComputeRootSignature(m_mergeSignature.Get());
            list->SetPipelineState(m_mergePipeline.Get());
            list->SetComputeRoot32BitConstants(0, sizeof(k) / 4, &k, 0);
            list->SetComputeRootDescriptorTable(1, gpuSlot(slot));
            list->Dispatch((merge.width + 7u) / 8u, (merge.height + 7u) / 8u, 1);
            list->ResourceBarrier(1, &b); // before the frames after it write the targets again
            transition(*m_picture, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            m_boundPso = nullptr;
            if (merge.readback)
            {
                const Rect whole{0, 0, static_cast<int32_t>(merge.width), static_cast<int32_t>(merge.height)};
                if (!readback(*m_picture, whole, *merge.readback))
                    return PresentResult::Failed;
            }
            const double retireBefore = m_retireMs;
            const auto phase1 = PhaseClock::now();
            const PresentResult shown = showPicture(merge.areaWidth, merge.areaHeight, merge.dst, merge.vsync, merge.overlay);
            const auto phase2 = PhaseClock::now();
            m_phases.acquire = m_latencyMs;
            m_phases.retire = m_retireMs;
            m_phases.queue = ms(phase1, phase2) - (m_retireMs - retireBefore);
            m_phases.submit = ms(phase0, phase2) - m_phases.acquire - m_phases.retire - m_phases.queue;
            return shown;
        }
    }

    std::unique_ptr<Device> createD3D12Device(const DeviceOptions &options, std::string &error)
    {
        auto device = std::make_unique<D3D12Device>();
        if (!device->init(options))
        {
            error = device->error();
            return nullptr;
        }
        return device;
    }
}
