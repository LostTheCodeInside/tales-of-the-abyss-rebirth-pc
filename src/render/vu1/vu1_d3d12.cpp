// Direct3D 12 back end of the VU1 shader's test tool: root constants and root SRV/UAVs (raw buffers), default-heap
// buffers filled from an upload heap and read back through a readback heap, the dispatches split into submissions of
// runsPerDispatch runs. WARP when no hardware adapter works (or the name asks for it).
#include "vu1_compute.h"

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "vu1_exec_dxil.h"
#include "vu1_skin_dxil.h"

#include <algorithm>
#include <chrono>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace vu1gpu
{
    namespace
    {
        std::string hrError(const char *what, HRESULT hr)
        {
            char text[160];
            std::snprintf(text, sizeof(text), "%s failed (HRESULT 0x%08lx)", what, static_cast<unsigned long>(hr));
            return text;
        }

        std::string narrow(const wchar_t *text)
        {
            std::string out;
            for (; *text; ++text)
                out += *text < 128 ? static_cast<char>(*text) : '?';
            return out;
        }

        class D3D12Compute final : public Compute
        {
        public:
            ~D3D12Compute() override
            {
                if (m_event)
                    CloseHandle(m_event);
            }

            bool init(const std::string &gpu, std::string &error)
            {
                ComPtr<IDXGIFactory4> factory;
                HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
                if (FAILED(hr))
                {
                    error = hrError("CreateDXGIFactory2", hr);
                    return false;
                }
                ComPtr<IDXGIFactory6> factory6;
                factory.As(&factory6);
                const bool warp = gpu == "warp";
                for (UINT i = 0; !warp && !m_device; ++i)
                {
                    ComPtr<IDXGIAdapter1> adapter;
                    hr = factory6 ? factory6->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter))
                                  : factory->EnumAdapters1(i, &adapter);
                    if (hr == DXGI_ERROR_NOT_FOUND)
                        break;
                    if (FAILED(hr))
                        continue;
                    DXGI_ADAPTER_DESC1 desc{};
                    adapter->GetDesc1(&desc);
                    if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
                        continue;
                    const std::string name = narrow(desc.Description);
                    if (!gpu.empty() && name.find(gpu) == std::string::npos)
                        continue;
                    if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&m_device))))
                        m_name = name;
                }
                if (!m_device)
                {
                    ComPtr<IDXGIAdapter> adapter;
                    if (SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))) &&
                        SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&m_device))))
                        m_name = "WARP";
                }
                if (!m_device)
                {
                    error = "no Direct3D 12 device";
                    return false;
                }
                // Root signature: b0 four constants, t0 the program, u0-u2 runs, memories, packets (raw buffers).
                D3D12_ROOT_PARAMETER params[5]{};
                params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                params[0].Constants.Num32BitValues = 4;
                params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
                params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                for (UINT i = 0; i < 3; ++i)
                {
                    params[2 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
                    params[2 + i].Descriptor.ShaderRegister = i;
                    params[2 + i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                }
                D3D12_ROOT_SIGNATURE_DESC rootDesc{};
                rootDesc.NumParameters = 5;
                rootDesc.pParameters = params;
                ComPtr<ID3DBlob> blob;
                ComPtr<ID3DBlob> errors;
                hr = D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors);
                if (FAILED(hr))
                {
                    error = hrError("D3D12SerializeRootSignature", hr);
                    return false;
                }
                hr = m_device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&m_root));
                if (FAILED(hr))
                {
                    error = hrError("CreateRootSignature", hr);
                    return false;
                }
                D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
                pso.pRootSignature = m_root.Get();
                pso.CS = {kVu1ExecDxil, sizeof(kVu1ExecDxil)};
                const auto t0 = std::chrono::steady_clock::now();
                hr = m_device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&m_pso));
                if (SUCCEEDED(hr))
                {
                    pso.CS = {kVu1SkinDxil, sizeof(kVu1SkinDxil)};
                    hr = m_device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&m_skinPso));
                }
                m_pipelineMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                if (FAILED(hr))
                {
                    error = hrError("CreateComputePipelineState", hr);
                    return false;
                }
                D3D12_COMMAND_QUEUE_DESC queueDesc{};
                queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
                if (FAILED(hr = m_device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&m_queue))) ||
                    FAILED(hr = m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m_allocator))) ||
                    FAILED(hr = m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_allocator.Get(), nullptr,
                                                            IID_PPV_ARGS(&m_list))) ||
                    FAILED(hr = m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence))))
                {
                    error = hrError("queue/allocator/list/fence", hr);
                    return false;
                }
                m_list->Close();
                m_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                D3D12_QUERY_HEAP_DESC queryDesc{};
                queryDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
                queryDesc.Count = 2;
                if (FAILED(m_device->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(&m_queries))) ||
                    FAILED(m_queue->GetTimestampFrequency(&m_frequency)))
                    m_queries.Reset();
                return true;
            }

            std::string name() const override
            {
                char pipeline[64];
                std::snprintf(pipeline, sizeof(pipeline), " (Direct3D 12, pipeline made in %.0f ms)", m_pipelineMs);
                return m_name + pipeline;
            }

            bool dispatch(const std::vector<uint32_t> &prog, std::vector<uint32_t> &runs, std::vector<uint32_t> &mem,
                          std::vector<uint32_t> &out, uint32_t runCount, uint32_t runsPerDispatch, uint32_t kernelRounds,
                          ComputeTiming &timing, std::string &error, const std::vector<RunGroup> *groups) override
            {
                const auto start = std::chrono::steady_clock::now();
                const UINT64 sizes[4] = {bytes(prog), bytes(runs), bytes(mem), bytes(out)};
                UINT64 offsets[4];
                UINT64 total = 0;
                for (int i = 0; i < 4; ++i)
                {
                    offsets[i] = total;
                    total += sizes[i];
                }
                if (!ensureBuffers(sizes, total, error))
                    return false;
                uint8_t *upload = nullptr;
                D3D12_RANGE none{0, 0};
                m_upload->Map(0, &none, reinterpret_cast<void **>(&upload));
                std::memcpy(upload + offsets[0], prog.data(), sizes[0]);
                std::memcpy(upload + offsets[1], runs.data(), sizes[1]);
                std::memcpy(upload + offsets[2], mem.data(), sizes[2]);
                std::memset(upload + offsets[3], 0, sizes[3]);
                m_upload->Unmap(0, nullptr);

                if (runsPerDispatch == 0u)
                    runsPerDispatch = std::max(runCount, 1u);
                const std::vector<RunGroup> chunks = splitGroups(groups, runCount, runsPerDispatch);
                double gpuMs = 0.0;
                bool haveTimestamps = m_queries != nullptr;
                for (size_t chunk = 0; chunk < chunks.size(); ++chunk)
                {
                    const uint32_t first = chunks[chunk].first;
                    const uint32_t count = chunks[chunk].count;
                    ID3D12PipelineState *image = chunks[chunk].pipeline ? m_images[chunks[chunk].pipeline - 1u].Get() : nullptr;
                    const uint32_t rounds = image ? 0u : kernelRounds;
                    const bool upload0 = chunk == 0u;
                    const bool readback = chunk + 1u == chunks.size();
                    m_allocator->Reset();
                    m_list->Reset(m_allocator.Get(), m_pso.Get());
                    if (upload0)
                    {
                        for (int i = 0; i < 4; ++i)
                        {
                            transition(m_buffers[i].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
                            m_list->CopyBufferRegion(m_buffers[i].Get(), 0, m_upload.Get(), offsets[i], sizes[i]);
                            transition(m_buffers[i].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        }
                    }
                    if (haveTimestamps)
                        m_list->EndQuery(m_queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
                    m_list->SetComputeRootSignature(m_root.Get());
                    m_list->SetComputeRootShaderResourceView(1, m_buffers[0]->GetGPUVirtualAddress());
                    for (int i = 0; i < 3; ++i)
                        m_list->SetComputeRootUnorderedAccessView(2 + i, m_buffers[1 + i]->GetGPUVirtualAddress());
                    D3D12_RESOURCE_BARRIER uav{};
                    uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    // The interpreter; with loop kernels, rounds of kernel and interpreter after it, the last one
                    // running what still stops before a loop in the interpreter.
                    for (uint32_t round = 0; round <= rounds && count != 0u; ++round)
                    {
                        if (round != 0u)
                        {
                            m_list->ResourceBarrier(1, &uav);
                            m_list->SetPipelineState(m_skinPso.Get());
                            const uint32_t params[4] = {count, first, 0u, 0u};
                            m_list->SetComputeRoot32BitConstants(0, 4, params, 0);
                            m_list->Dispatch(count, 1, 1);
                            m_list->ResourceBarrier(1, &uav);
                        }
                        m_list->SetPipelineState(image ? image : m_pso.Get());
                        const uint32_t params[4] = {count, first, round < rounds ? kParamKernels : 0u, 0u};
                        m_list->SetComputeRoot32BitConstants(0, 4, params, 0);
                        m_list->Dispatch((count + 31u) / 32u, 1, 1);
                    }
                    m_list->ResourceBarrier(1, &uav);
                    if (haveTimestamps)
                    {
                        m_list->EndQuery(m_queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
                        m_list->ResolveQueryData(m_queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, m_readback.Get(), total);
                    }
                    if (readback)
                        for (int i = 1; i < 4; ++i)
                        {
                            transition(m_buffers[i].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                            m_list->CopyBufferRegion(m_readback.Get(), offsets[i], m_buffers[i].Get(), 0, sizes[i]);
                            transition(m_buffers[i].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        }
                    HRESULT hr = m_list->Close();
                    if (FAILED(hr))
                    {
                        error = hrError("Close", hr);
                        return false;
                    }
                    ID3D12CommandList *lists[] = {m_list.Get()};
                    m_queue->ExecuteCommandLists(1, lists);
                    m_queue->Signal(m_fence.Get(), ++m_fenceValue);
                    if (m_fence->GetCompletedValue() < m_fenceValue)
                    {
                        m_fence->SetEventOnCompletion(m_fenceValue, m_event);
                        WaitForSingleObject(m_event, INFINITE);
                    }
                    hr = m_device->GetDeviceRemovedReason();
                    if (FAILED(hr))
                    {
                        error = hrError("device removed", hr);
                        return false;
                    }
                    if (haveTimestamps)
                    {
                        uint8_t *back = nullptr;
                        D3D12_RANGE range{static_cast<SIZE_T>(total), static_cast<SIZE_T>(total + 16)};
                        m_readback->Map(0, &range, reinterpret_cast<void **>(&back));
                        UINT64 stamps[2];
                        std::memcpy(stamps, back + total, sizeof(stamps));
                        m_readback->Unmap(0, &none);
                        gpuMs += static_cast<double>(stamps[1] - stamps[0]) * 1000.0 / static_cast<double>(m_frequency);
                    }
                }
                uint8_t *back = nullptr;
                D3D12_RANGE range{0, static_cast<SIZE_T>(total)};
                m_readback->Map(0, &range, reinterpret_cast<void **>(&back));
                std::memcpy(runs.data(), back + offsets[1], sizes[1]);
                std::memcpy(mem.data(), back + offsets[2], sizes[2]);
                std::memcpy(out.data(), back + offsets[3], sizes[3]);
                m_readback->Unmap(0, &none);
                timing.gpuMs = haveTimestamps ? gpuMs : -1.0;
                timing.wallMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
                return true;
            }

            uint32_t addPipeline(const void *code, size_t size, std::string &error) override
            {
                D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
                pso.pRootSignature = m_root.Get();
                pso.CS = {code, size};
                ComPtr<ID3D12PipelineState> state;
                const HRESULT hr = m_device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&state));
                if (FAILED(hr))
                {
                    error = hrError("CreateComputePipelineState", hr);
                    return 0u;
                }
                m_images.push_back(state);
                return static_cast<uint32_t>(m_images.size());
            }

        private:
            static UINT64 bytes(const std::vector<uint32_t> &v)
            {
                return static_cast<UINT64>(v.size()) * 4u;
            }

            void transition(ID3D12Resource *resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
            {
                D3D12_RESOURCE_BARRIER barrier{};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Transition.pResource = resource;
                barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                barrier.Transition.StateBefore = before;
                barrier.Transition.StateAfter = after;
                m_list->ResourceBarrier(1, &barrier);
            }

            bool makeBuffer(ComPtr<ID3D12Resource> &buffer, UINT64 size, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state,
                            D3D12_RESOURCE_FLAGS flags, std::string &error)
            {
                D3D12_HEAP_PROPERTIES props{};
                props.Type = heap;
                D3D12_RESOURCE_DESC desc{};
                desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                desc.Width = size < 256u ? 256u : size;
                desc.Height = 1;
                desc.DepthOrArraySize = 1;
                desc.MipLevels = 1;
                desc.SampleDesc.Count = 1;
                desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                desc.Flags = flags;
                const HRESULT hr = m_device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                                                     IID_PPV_ARGS(&buffer));
                if (FAILED(hr))
                {
                    error = hrError("CreateCommittedResource", hr);
                    return false;
                }
                return true;
            }

            bool ensureBuffers(const UINT64 sizes[4], UINT64 total, std::string &error)
            {
                bool same = m_total == total;
                for (int i = 0; i < 4; ++i)
                    same = same && m_sizes[i] == sizes[i];
                if (same)
                    return true;
                for (int i = 0; i < 4; ++i)
                {
                    m_buffers[i].Reset();
                    if (!makeBuffer(m_buffers[i], sizes[i], D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, error))
                        return false;
                    m_sizes[i] = sizes[i];
                }
                m_upload.Reset();
                m_readback.Reset();
                if (!makeBuffer(m_upload, total, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE,
                                error) ||
                    !makeBuffer(m_readback, total + 16u, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
                                D3D12_RESOURCE_FLAG_NONE, error))
                    return false;
                m_total = total;
                return true;
            }

            ComPtr<ID3D12Device> m_device;
            ComPtr<ID3D12RootSignature> m_root;
            ComPtr<ID3D12PipelineState> m_pso;
            ComPtr<ID3D12PipelineState> m_skinPso;
            std::vector<ComPtr<ID3D12PipelineState>> m_images; // addPipeline
            ComPtr<ID3D12CommandQueue> m_queue;
            ComPtr<ID3D12CommandAllocator> m_allocator;
            ComPtr<ID3D12GraphicsCommandList> m_list;
            ComPtr<ID3D12Fence> m_fence;
            ComPtr<ID3D12QueryHeap> m_queries;
            ComPtr<ID3D12Resource> m_buffers[4];
            ComPtr<ID3D12Resource> m_upload;
            ComPtr<ID3D12Resource> m_readback;
            UINT64 m_sizes[4]{};
            UINT64 m_total = 0;
            UINT64 m_fenceValue = 0;
            UINT64 m_frequency = 1;
            HANDLE m_event = nullptr;
            std::string m_name;
            double m_pipelineMs = 0.0;
        };
    }

    std::unique_ptr<Compute> createD3D12Compute(const std::string &gpu, std::string &error)
    {
        auto compute = std::make_unique<D3D12Compute>();
        if (!compute->init(gpu, error))
            return nullptr;
        return compute;
    }
}
