// PS2X_VU1_GPU=verify (docs/findings/016-vu1-gpu.md): every VU1 run of the game also goes through the VU1 compute
// shader, on a thread of its own, and what the shader leaves (registers, flags, VU memory, GIF packets, end pc, VU
// cycles) is compared with what the game's own run left, which stays the one that counts. PS2X_VU1_GPU_API picks the
// back end: d3d12 (the default on Windows), vulkan (elsewhere) or cpu (the shader's code built for the CPU);
// PS2X_VU1_GPU_DEVICE=<part of a name> the GPU. Differences go to stderr as [vu1-gpu] lines, with a summary every 2000
// runs and at exit. Runs wait in a bounded queue; when the GPU falls behind, the runs that do not fit are counted as
// dropped, not checked.
#include "ps2_vu1_impl.inl"

#include "vu1_compute.h"
#include "vu1_gpu.h"
#include "vu1_layout.hlsli"
#include "vu1_run.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <thread>

using Vu1RunObserver = void (*)(VU1Interpreter &vu, const uint8_t *code, const uint8_t *data, uint32_t dataSize,
                                PS2Memory *memory, uint32_t maxCycles, bool compiled, int phase);
void ps2xSetVu1RunObserver(Vu1RunObserver observer); // ps2_vu1_core.cpp

namespace
{
    constexpr size_t kMaxQueued = 4096;     // runs waiting for the shader (about 50 KB each)
    constexpr uint32_t kBatch = 1024;       // runs per batch
    constexpr uint32_t kPerDispatch = 256;  // runs per GPU submission
    constexpr uint32_t kOutCap = 32u * 1024u; // packet bytes a run may kick
    constexpr uint64_t kReportEvery = 2000;

    struct Checked
    {
        vu1gpu::Job job;
        vu1gpu::Outcome want; // the game's own run
        uint32_t endMode = END_COMPILED;
    };

    struct Verifier
    {
        std::mutex lock;
        std::condition_variable wake;
        std::deque<Checked> queue;                       // under lock
        std::map<uint64_t, std::vector<uint8_t>> codes; // under lock: images the worker has not seen yet
        std::thread worker;
        bool stop = false; // under lock
        std::atomic<uint64_t> dropped{0};
        std::atomic<uint64_t> uncaptured{0};

        // The worker's.
        std::string api;
        std::unique_ptr<vu1gpu::Compute> compute;
        std::map<uint64_t, std::vector<uint32_t>> decoded; // empty: an image the shader does not model
        uint64_t runs = 0, differ = 0, packetDiffer = 0, flagsOnly = 0, undecodable = 0, reported = 0;
        uint64_t maxUlp = 0;
        double gpuMs = 0.0;
    };

    Verifier &verifier()
    {
        static Verifier *v = new Verifier(); // never destroyed: the game may still run VU1 code while exiting
        return *v;
    }

    uint64_t fnv1a64(const uint8_t *bytes, size_t size)
    {
        uint64_t hash = 1469598103934665603ull;
        for (size_t k = 0; k < size; ++k)
            hash = (hash ^ bytes[k]) * 1099511628211ull;
        return hash;
    }

    // The game thread's run in progress (begin to end of one VU1 run).
    thread_local std::unique_ptr<Checked> t_current;
    thread_local vu1_impl::Vu1PacketSink t_sink;
    thread_local vu1_impl::Vu1PacketSink *t_previousSink = nullptr;
    thread_local const PS2Memory *t_memory = nullptr;
    thread_local uint64_t t_generation = ~0ull;
    thread_local uint64_t t_imageHash = 0;

    void observe(VU1Interpreter &vu, const uint8_t *code, const uint8_t *data, uint32_t dataSize, PS2Memory *memory,
                 uint32_t maxCycles, bool compiled, int phase)
    {
        Verifier &v = verifier();
        if (phase == 0)
        {
            t_current.reset();
            auto run = std::make_unique<Checked>();
            if (!VU1InterpreterAccess::traceCapture(vu, run->job.state))
            {
                v.uncaptured.fetch_add(1u, std::memory_order_relaxed);
                return;
            }
            const uint64_t generation = memory ? memory->getVU1CodeGeneration() : 0u;
            const bool known = memory && memory == t_memory && generation == t_generation;
            if (!known)
            {
                t_memory = memory;
                t_generation = generation;
                t_imageHash = fnv1a64(code, vu1gpu::kImageBytes);
            }
            {
                std::lock_guard<std::mutex> guard(v.lock);
                if (v.stop || v.queue.size() >= kMaxQueued)
                {
                    v.dropped.fetch_add(1u, std::memory_order_relaxed);
                    return;
                }
                if (!known)
                    v.codes.emplace(t_imageHash, std::vector<uint8_t>(code, code + vu1gpu::kImageBytes));
            }
            run->job.image = t_imageHash;
            run->job.maxCycles = maxCycles;
            run->job.data.assign(data, data + dataSize);
            run->endMode = compiled ? END_COMPILED : END_INTERPRETER;
            t_sink.packets.clear();
            t_sink.forward = true;
            t_previousSink = vu1_impl::packetSink;
            vu1_impl::packetSink = &t_sink;
            t_current = std::move(run);
            return;
        }
        if (!t_current)
            return;
        vu1_impl::packetSink = t_previousSink;
        Checked &run = *t_current;
        vu1gpu::outcomeOf(run.want, vu, run.job, phase == 1);
        run.want.mem.assign(data, data + dataSize);
        run.want.packets = std::move(t_sink.packets);
        t_sink.packets.clear();
        {
            std::lock_guard<std::mutex> guard(v.lock);
            v.queue.push_back(std::move(run));
        }
        t_current.reset();
        v.wake.notify_one();
    }

    void report(Verifier &v, const char *when)
    {
        std::fprintf(stderr,
                     "[vu1-gpu] %s%llu runs checked on %s: %llu differ (%llu in GIF packets, largest float difference %llu "
                     "ulp), %llu in MAC/status/clip only; %llu dropped, %llu not capturable, %llu of images the shader "
                     "does not model; GPU %.1f ms\n",
                     when, static_cast<unsigned long long>(v.runs), v.api.c_str(), static_cast<unsigned long long>(v.differ),
                     static_cast<unsigned long long>(v.packetDiffer), static_cast<unsigned long long>(v.maxUlp),
                     static_cast<unsigned long long>(v.flagsOnly), static_cast<unsigned long long>(v.dropped.load()),
                     static_cast<unsigned long long>(v.uncaptured.load()), static_cast<unsigned long long>(v.undecodable),
                     v.gpuMs);
        std::fflush(stderr);
    }

    void check(Verifier &v, std::vector<Checked> &batch)
    {
        std::vector<uint32_t> prog;
        std::map<uint64_t, uint32_t> progWord;
        std::vector<Checked *> runs;
        for (Checked &run : batch)
        {
            const auto decoded = v.decoded.find(run.job.image);
            if (decoded == v.decoded.end() || decoded->second.empty())
            {
                ++v.undecodable;
                continue;
            }
            if (!progWord.count(run.job.image))
            {
                progWord[run.job.image] = static_cast<uint32_t>(prog.size());
                prog.insert(prog.end(), decoded->second.begin(), decoded->second.end());
            }
            runs.push_back(&run);
        }
        if (runs.empty())
            return;
        const uint32_t count = static_cast<uint32_t>(runs.size());
        std::vector<uint32_t> records(static_cast<size_t>(count) * vu1gpu::kRunRecordWords);
        std::vector<uint32_t> mem(static_cast<size_t>(count) * vu1gpu::kDataBytes / 4u);
        std::vector<uint32_t> out(static_cast<size_t>(count) * kOutCap / 4u, 0u);
        for (uint32_t k = 0; k < count; ++k)
        {
            const Checked &run = *runs[k];
            vu1gpu::packRun(records.data() + static_cast<size_t>(k) * vu1gpu::kRunRecordWords, run.job, progWord[run.job.image],
                            k * vu1gpu::kDataBytes, k * kOutCap, kOutCap, run.endMode);
            std::memcpy(mem.data() + static_cast<size_t>(k) * vu1gpu::kDataBytes / 4u, run.job.data.data(), vu1gpu::kDataBytes);
        }
        if (v.compute)
        {
            vu1gpu::ComputeTiming timing;
            std::string error;
            if (!v.compute->dispatch(prog, records, mem, out, count, kPerDispatch, 0u, timing, error))
            {
                std::fprintf(stderr, "[vu1-gpu] %s: %s; checking stops\n", v.api.c_str(), error.c_str());
                ps2xSetVu1RunObserver(nullptr);
                v.compute.reset();
                std::lock_guard<std::mutex> guard(v.lock);
                v.stop = true;
                return;
            }
            v.gpuMs += timing.gpuMs >= 0.0 ? timing.gpuMs : timing.wallMs;
        }
        else
        {
            const vu1gpu::Buffers buffers{prog.data(), records.data(), mem.data(), out.data()};
            for (uint32_t k = 0; k < count; ++k)
                vu1gpu::runCpu(buffers, k);
        }
        for (uint32_t k = 0; k < count; ++k)
        {
            const Checked &run = *runs[k];
            const vu1gpu::Outcome got =
                vu1gpu::unpackRun(records.data() + static_cast<size_t>(k) * vu1gpu::kRunRecordWords,
                                  mem.data() + static_cast<size_t>(k) * vu1gpu::kDataBytes / 4u,
                                  out.data() + static_cast<size_t>(k) * kOutCap / 4u);
            const vu1gpu::Diff diff = vu1gpu::compare(got, run.want);
            ++v.runs;
            if (diff.flagsOnly)
                ++v.flagsOnly;
            else if (!diff.same)
            {
                ++v.differ;
                v.maxUlp = std::max(v.maxUlp, diff.maxUlp);
                if (!diff.packetsSame)
                    ++v.packetDiffer;
                if (v.differ <= 20u || v.differ % 1000u == 0u)
                    std::fprintf(stderr, "[vu1-gpu] mismatch #%llu run %llu image %016llx entry %04x (shader/game): %s\n",
                                 static_cast<unsigned long long>(v.differ), static_cast<unsigned long long>(v.runs),
                                 static_cast<unsigned long long>(run.job.image), run.job.state.state.pc, diff.text.c_str());
            }
            if (v.runs - v.reported >= kReportEvery)
            {
                v.reported = v.runs;
                report(v, "");
            }
        }
    }

    void work(Verifier &v)
    {
        std::string error;
        const char *device = std::getenv("PS2X_VU1_GPU_DEVICE");
        const std::string gpu = device ? device : "";
        if (v.api == "vulkan")
            v.compute = vu1gpu::createVulkanCompute(gpu, error);
#ifdef _WIN32
        else if (v.api == "d3d12")
            v.compute = vu1gpu::createD3D12Compute(gpu, error);
#endif
        if (v.api != "cpu" && !v.compute)
        {
            std::fprintf(stderr, "[vu1-gpu] no %s compute device (%s); nothing is checked\n", v.api.c_str(), error.c_str());
            ps2xSetVu1RunObserver(nullptr);
            std::lock_guard<std::mutex> guard(v.lock);
            v.stop = true;
            v.queue.clear();
            return;
        }
        if (v.compute)
            v.api = v.compute->name();
        std::fprintf(stderr, "[vu1-gpu] checking VU1 runs on %s\n", v.api.c_str());
        for (;;)
        {
            std::vector<Checked> batch;
            std::map<uint64_t, std::vector<uint8_t>> codes;
            bool stopping = false;
            {
                std::unique_lock<std::mutex> guard(v.lock);
                v.wake.wait_for(guard, std::chrono::milliseconds(100), [&] { return v.stop || v.queue.size() >= kBatch; });
                stopping = v.stop;
                const size_t take = std::min<size_t>(v.queue.size(), kBatch);
                for (size_t k = 0; k < take; ++k)
                {
                    batch.push_back(std::move(v.queue.front()));
                    v.queue.pop_front();
                }
                codes.swap(v.codes);
            }
            for (auto &[image, code] : codes)
            {
                if (v.decoded.count(image))
                    continue;
                std::vector<uint32_t> table(vu1gpu::kImagePairs * vu1gpu::kDecodedPairWords);
                std::string why;
                if (!vu1gpu::decodeImage(code.data(), table.data(), &why))
                {
                    std::fprintf(stderr, "[vu1-gpu] image %016llx is not checked: %s\n", static_cast<unsigned long long>(image),
                                 why.c_str());
                    table.clear();
                }
                v.decoded.emplace(image, std::move(table));
            }
            if (!batch.empty())
                check(v, batch);
            if (stopping)
                break;
        }
        report(v, "at exit: ");
    }

    void stopAtExit()
    {
        Verifier &v = verifier();
        ps2xSetVu1RunObserver(nullptr);
        {
            std::lock_guard<std::mutex> guard(v.lock);
            v.stop = true;
        }
        v.wake.notify_one();
        if (v.worker.joinable())
            v.worker.join();
    }

    [[maybe_unused]] const bool g_started = []
    {
        const char *value = std::getenv("PS2X_VU1_GPU");
        if (!value || !*value || std::strcmp(value, "0") == 0)
            return false;
        if (std::strcmp(value, "verify") != 0)
        {
            std::fprintf(stderr, "[vu1-gpu] PS2X_VU1_GPU=%s: only \"verify\" is known; nothing is checked\n", value);
            return false;
        }
        Verifier &v = verifier();
        const char *api = std::getenv("PS2X_VU1_GPU_API");
#ifdef _WIN32
        v.api = api && *api ? api : "d3d12";
#else
        v.api = api && *api ? api : "vulkan";
#endif
        if (const char *native = std::getenv("PS2X_VU1_NATIVE"); !native || std::strcmp(native, "0") != 0)
            std::fprintf(stderr, "[vu1-gpu] the native VU1 routines are on (PS2X_VU1_NATIVE=0 turns them off): they do not "
                                 "keep MAC/status/clip, so their runs differ there\n");
        v.worker = std::thread(work, std::ref(v));
        std::atexit(stopAtExit);
        ps2xSetVu1RunObserver(observe);
        return true;
    }();
}

#include "vu1_levelb_count.inc"
#include "vu1_levelb.inc"
