// vu1_gpu_check: VU1 runs recorded in the game (PS2X_VU1_TRACE) through the VU1 compute shader (vu1_exec.hlsl),
// compared with the port's compiled VU1 code (AOT, as the game runs it, with the native routines) and its interpreter.
// docs/findings/016-vu1-gpu.md, vu1-gpu.
//
//   vu1_gpu_check <trace.v1t> [options]
//     --images H1,H2       only runs of these images (hex hash or a prefix); default all
//     --first N --count N  records of the trace to take
//     --backend B          cpu (the shader's code compiled for the CPU), vulkan, d3d12 (Windows); repeatable;
//                          default cpu,vulkan
//     --gpu NAME           a substring of the GPU's name
//     --batch N            runs per batch (default 1024); --per-dispatch N runs per submission (default 256)
//     --out-kb N           packet area per run (default 32)
//     --no-interp          skip the interpreter reference
//     --native             the reference keeps the native routines (src/vu1_native.cpp), as the game runs; by default
//                          it is the recompiled VU1 code itself (PS2X_VU1_NATIVE=0: the native routines do not keep the
//                          MAC and status flags)
//     --end-interpreter    time the end of each run as the interpreter does (every pipeline runs out cycle by cycle)
//                          and compare with the interpreter
//
// The reference runs each image the way the game does (VU1InterpreterAccess::runLoop with the compiled programs: an
// image's own code, or as a variant of other compiled images, the interpreter only where none holds the code).
//     --diffs N            differences printed per image (default 8)
//     --report FILE        a Markdown summary
//     --kernels R          loop kernels (vu1_skin): runs stop before a loop a kernel takes, R rounds of kernel and
//                          interpreter follow (default 0: the interpreter runs everything)
//     --emit-hlsl DIR      write each image of the trace compiled ahead (vu1_img_<hash>.hlsl, game code: never publish)
//     --image-shaders DIR  run the images DIR holds compiled (vu1_img_<hash>.spv for Vulkan, .dxil for Direct3D 12)
//     --profile DIR        VU cycles per pc of each image (the cpu back end): DIR/<image>.csv with pc,cycles,count
//     --perturb N [--seed S] N more copies of each recorded run with random changes to its input (vertex words between
//                          XTOP and vi10, the constants at qwords 1012-1023, VF registers): run once with --native and
//                          once without, the same seed; differences only the --native run shows are a native routine's
//     --hash-out FILE      one line per run: record, image, entry, a hash of the reference's outcome (registers, flags,
//                          VU memory, packets, end pc, VU cycles), its cycles, MAC, status, clip; diff two such files
//     --hash-no-flags      leave the FMAC flags out of that hash: MAC, status Z/S/U/O and their sticky bits (native
//                          routines that do not keep them; the D/I bits stay)
//     --hash-all-sticky    keep the sticky Z/S/U/O status bits (6-9) in that hash and its status column also for images
//                          whose code has no status reader (FSEQ/FSSET/FSAND/FSOR). By default they are left out there:
//                          no later program can read them, and the compiled code drops them on purpose
//                          (VU1_RECOMP_KILL_FLAGS: fmacE keeps no flags), so the native routines, which keep them like
//                          the interpreter, would differ only there. Images with a status reader always keep them.
//     --hash-dump N        the outcome of the run on line N of that file (from 1) as text in FILE.dump: registers,
//                          end pc, cycles, every VU memory qword, the packets (diff two dumps for a run that differs)
//     --max-cycles N       every recorded run stops after N VU cycles instead of its recorded limit (where two runs
//                          part: bisect N with --hash-dump)
//     --repeat N           run the reference N times (its time per run in the summary: native routines against none)
//   vu1_gpu_check --fuzz N [--seed S] [options]
//     N random programs (every instruction but JR/JALR/XGKICK; forward branches; random registers, flags and VU memory)
//     against the interpreter, end timing included (--end-interpreter implied)
//   vu1_gpu_check --fuzz N --seed S --fuzz-export DIR
//     --fuzz-flags         flag traps: a third of the lower instructions are MAC readers (FMEQ/FMAND/FMOR) or short
//                          branches (into their delay slot or just past it, 1-pair blocks); one program in three also
//                          gets status readers and FSSET (images that keep the sticky status flags); M bits; a third
//                          of the VF registers huge (overflow flags). Other seeds than without it.
//     writes the random programs as DIR/vu1_<hash>.bin and their runs as DIR/runs.v1t (a PS2X_VU1_TRACE recording), for
//     vu1_recomp and a test tool linked with that compiled code (fuzz_aot.py)
// Exit code 0 when every compared run of every backend is identical to the AOT run (to the interpreter where the
// image has no compiled code of its own): registers, VU memory, GIF packets, end pc and VU cycles.
#include "ps2_vu1_impl.inl"
#include "ps2_runtime.h"

#include "../vu1_compute.h"
#include "../vu1_gpu.h"
#include "../vu1_run.h"
#include "../vu1_layout.hlsli"

#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

// ps2_runtime refers to the game's function table (generated/register_functions.cpp), which is not linked here.
extern const uint32_t g_ps2RecompiledFunctionTableBase = 0u;
extern const uint32_t g_ps2RecompiledFunctionTableEnd = 0u;
extern const uint32_t g_ps2RecompiledFunctionTableSlotCount = 0u;
PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable[1] = {};

void registerGeneratedVu1Programs(); // vu1_recomp's vu1_programs.cpp, in toa_vu1

namespace
{
    using Clock = std::chrono::steady_clock;
    constexpr uint64_t kNoNativeTag = 0x4E4F4E4154495645ull; // vu1_recomp's "NONATIVE"
    constexpr uint32_t kTraceMagic = 0x52543156u;

    struct Options
    {
        std::string trace;
        std::vector<std::string> images;
        uint64_t first = 0;
        uint64_t count = ~0ull;
        std::vector<std::string> backends;
        std::string gpu;
        uint32_t batch = 1024;
        uint32_t perDispatch = 256;
        uint32_t outKb = 32;
        bool interp = true;
        bool native = false;
        bool endInterpreter = false;
        uint32_t diffs = 8;
        std::string report;
        std::string profile;
        uint32_t kernels = 0;
        std::string emitHlsl;
        std::string imageShaders;
        uint64_t fuzz = 0;
        uint64_t seed = 1;
        int64_t only = -1; // --only K: of the random programs, run only number K (and print it)
        std::string fuzzExport;
        bool fuzzFlags = false; // --fuzz-flags
        uint32_t perturb = 0; // --perturb N
        std::string hashOut;  // --hash-out FILE
        bool hashNoFlags = false; // --hash-no-flags
        bool hashAllSticky = false; // --hash-all-sticky
        uint64_t hashDump = 0;    // --hash-dump N
        uint32_t maxCycles = 0;   // --max-cycles N
        uint32_t repeat = 1;  // --repeat N
    } gOptions;

    using vu1gpu::compare;
    using vu1gpu::Diff;
    using vu1gpu::Job;
    using vu1gpu::Outcome;
    using vu1gpu::packRun;
    using vu1gpu::unpackRun;

    std::string hex64(uint64_t value)
    {
        char text[24];
        std::snprintf(text, sizeof(text), "%016" PRIx64, value);
        return text;
    }

    bool imageSelected(uint64_t image)
    {
        if (gOptions.images.empty())
            return true;
        const std::string hex = hex64(image);
        for (const std::string &prefix : gOptions.images)
            if (hex.compare(0, prefix.size(), prefix) == 0)
                return true;
        return false;
    }

    // ---- The references: the runtime's interpreter and compiled code ------------------------------------------------

    alignas(GS) unsigned char gGsStorage[sizeof(GS)];

    PS2Memory gMemory; // only for runLoop's lookup of the compiled image (its code generation); never initialized

    // compiled: as the game runs the image (runLoop: its own compiled code or a variant); otherwise the interpreter.
    Outcome runReference(VU1Interpreter &vu, const Job &job, std::vector<uint8_t> &code, bool compiled)
    {
        VU1InterpreterAccess::traceRestore(vu, job.state);
        vu1NormShadow.valid = false; // the compiled code keeps normalized copies of the registers: not this run's
        Outcome out;
        out.mem = job.data;
        vu1_impl::Vu1PacketSink sink;
        sink.forward = false;
        vu1_impl::packetSink = &sink;
        GS &gs = *reinterpret_cast<GS *>(gGsStorage); // never reached: packets go to the sink
        const bool ended = compiled ? VU1InterpreterAccess::runLoop(vu, code.data(), vu1gpu::kImageBytes, out.mem.data(),
                                                                    vu1gpu::kDataBytes, gs, &gMemory, job.maxCycles, true)
                                    : VU1InterpreterAccess::runLoopWith(vu, code.data(), vu1gpu::kImageBytes, out.mem.data(),
                                                                        vu1gpu::kDataBytes, gs, nullptr, job.maxCycles, nullptr);
        vu1_impl::packetSink = nullptr;
        vu1gpu::outcomeOf(out, vu, job, ended);
        out.packets = std::move(sink.packets);
        return out;
    }

    // ---- Comparison ----------------------------------------------------------------------------------------------

    struct Stats
    {
        uint64_t runs = 0;
        uint64_t same = 0;          // identical to the reference in everything compared
        uint64_t packetsSame = 0;   // GIF packets identical
        uint64_t packetBytes = 0;
        uint64_t maxUlp = 0;
        uint32_t printed = 0;
    };

    struct ImageStats
    {
        bool hasAot = false;
        bool decoded = true;
        std::string decodeProblem;
        uint64_t runs = 0;
        uint64_t vuCycles = 0;
        Stats aotVsInterp;
        std::map<std::string, Stats> backend; // vs the primary reference
    };

    std::map<uint64_t, ImageStats> gImages;
    std::map<std::string, double> gTime; // ms per implementation
    std::map<std::string, double> gGpuTime;

    void record(Stats &s, const Diff &d, const Outcome &o, const char *what, const Job &job)
    {
        ++s.runs;
        if (d.same)
            ++s.same;
        if (d.packetsSame)
            ++s.packetsSame;
        for (const auto &p : o.packets)
            s.packetBytes += p.size();
        s.maxUlp = std::max(s.maxUlp, d.maxUlp);
        if (!d.same && s.printed < gOptions.diffs)
        {
            ++s.printed;
            std::printf("  %s: image %s record %" PRIu64 " entry %04x: %s\n", what, hex64(job.image).c_str(), job.record,
                        job.state.state.pc, d.text.c_str());
        }
    }

    std::vector<uint8_t> &codeOf(uint64_t image);

    // True when some instruction of the image's code reads or sets the status flags (FSEQ/FSSET/FSAND/FSOR): the
    // test of vu1_recomp (no reader: fmacFastN, and with VU1_RECOMP_KILL_FLAGS fmacE) and of the runtime's
    // microcodeReadsStatus. An image without its code file counts as a reader (its hash keeps every bit).
    bool imageReadsStatus(uint64_t image)
    {
        static std::map<uint64_t, bool> known;
        const auto found = known.find(image);
        if (found != known.end())
            return found->second;
        const std::vector<uint8_t> &code = codeOf(image);
        bool reads = code.empty();
        for (size_t pc = 0; !reads && pc + 8u <= code.size(); pc += 8u)
        {
            uint32_t lower, upper;
            std::memcpy(&lower, code.data() + pc, 4u);
            std::memcpy(&upper, code.data() + pc + 4u, 4u);
            const uint32_t opHi = (lower >> 25) & 0x7Fu;
            reads = !(upper & 0x80000000u) && opHi >= 0x14u && opHi <= 0x17u;
        }
        if (!reads && !gOptions.hashAllSticky && !gOptions.hashNoFlags)
            std::fprintf(stderr, "hash: image %s has no status reader: sticky Z/S/U/O (status bits 6-9) left out\n",
                         hex64(image).c_str());
        return known.emplace(image, reads).first->second;
    }

    // --hash-out: the reference's outcome of each run, as one line.
    void writeHash(const Job &job, const Outcome &o)
    {
        static FILE *out = std::fopen(gOptions.hashOut.c_str(), "w");
        if (!out)
            return;
        uint64_t h = 0xCBF29CE484222325ull;
        const auto mix = [&h](const void *p, size_t n)
        {
            for (size_t i = 0; i < n; ++i)
                h = (h ^ static_cast<const uint8_t *>(p)[i]) * 0x100000001B3ull;
        };
        mix(&o.how, sizeof(o.how));
        mix(&o.error, sizeof(o.error));
        mix(&o.cycles, sizeof(o.cycles));
        mix(&o.pc, sizeof(o.pc));
        mix(o.vf, sizeof(o.vf));
        mix(o.vi, sizeof(o.vi));
        mix(o.acc, sizeof(o.acc));
        const uint32_t status = gOptions.hashNoFlags                                        ? o.status & 0xC30u
                                : gOptions.hashAllSticky || imageReadsStatus(job.image) ? o.status
                                                                                        : o.status & ~0x3C0u;
        const uint32_t scalars[] = {o.q, o.p, o.i, o.r, gOptions.hashNoFlags ? 0u : o.mac, status, o.clip};
        mix(scalars, sizeof(scalars));
        mix(o.mem.data(), o.mem.size());
        for (const auto &packet : o.packets)
        {
            const uint64_t size = packet.size();
            mix(&size, sizeof(size));
            mix(packet.data(), packet.size());
        }
        std::fprintf(out, "%" PRIu64 " %s %04x %016" PRIx64 " cycles %" PRIu64 " mac %04x status %03x clip %06x\n", job.record,
                     hex64(job.image).c_str(), job.state.state.pc, h, o.cycles, o.mac, gOptions.hashNoFlags ? o.status : status,
                     o.clip);
        static uint64_t line = 0;
        if (++line != gOptions.hashDump)
            return;
        if (FILE *dump = std::fopen((gOptions.hashOut + ".dump").c_str(), "w"))
        {
            std::fprintf(dump, "how %u error %u cycles %" PRIu64 " pc %04x\n", o.how, o.error, o.cycles, o.pc);
            for (uint32_t reg = 0; reg < 32u; ++reg)
                std::fprintf(dump, "vf%02u %08x %08x %08x %08x\n", reg, o.vf[reg * 4u], o.vf[reg * 4u + 1u], o.vf[reg * 4u + 2u],
                             o.vf[reg * 4u + 3u]);
            for (uint32_t reg = 0; reg < 16u; ++reg)
                std::fprintf(dump, "vi%02u %04x\n", reg, o.vi[reg] & 0xFFFFu);
            std::fprintf(dump, "acc %08x %08x %08x %08x\nq %08x p %08x i %08x r %08x mac %04x status %03x clip %06x\n", o.acc[0],
                         o.acc[1], o.acc[2], o.acc[3], o.q, o.p, o.i, o.r, o.mac, o.status, o.clip);
            const auto qwords = [dump](const char *what, const std::vector<uint8_t> &bytes)
            {
                for (size_t at = 0; at + 16u <= bytes.size(); at += 16u)
                {
                    uint32_t w[4];
                    std::memcpy(w, bytes.data() + at, 16u);
                    std::fprintf(dump, "%s %04zx %08x %08x %08x %08x\n", what, at / 16u, w[0], w[1], w[2], w[3]);
                }
            };
            qwords("mem", o.mem);
            for (size_t k = 0; k < o.packets.size(); ++k)
            {
                std::fprintf(dump, "packet %zu, %zu bytes\n", k, o.packets[k].size());
                qwords("gif", o.packets[k]);
            }
            std::fclose(dump);
        }
    }

    // ---- Batches ------------------------------------------------------------------------------------------------

    std::map<uint64_t, std::vector<uint8_t>> gCodes;          // image -> 16 KB code
    std::map<uint64_t, vu1gpu::PairProfile> gProfiles;        // --profile
    uint64_t gKernelRuns = 0, gKernelDeclined = 0;            // --kernels, the cpu back end
    uint64_t gKernelWhy[8] = {};                              // declined runs by RS_KERNEL_SKIP
    std::map<uint64_t, std::vector<uint32_t>> gDecoded;       // image -> pair table (empty: not decodable)
    std::vector<std::pair<std::string, std::unique_ptr<vu1gpu::Compute>>> gBackends;

    std::vector<uint8_t> &codeOf(uint64_t image)
    {
        auto found = gCodes.find(image);
        if (found != gCodes.end())
            return found->second;
        std::vector<uint8_t> code;
        char name[64];
        std::snprintf(name, sizeof(name), "vu1_%016" PRIx64 ".bin", image);
        const std::filesystem::path path = std::filesystem::path(gOptions.trace).parent_path() / name;
        if (FILE *file = std::fopen(path.string().c_str(), "rb"))
        {
            code.assign(vu1gpu::kImageBytes, 0u);
            if (std::fread(code.data(), 1, code.size(), file) != code.size())
                code.clear();
            std::fclose(file);
        }
        return gCodes.emplace(image, std::move(code)).first->second;
    }

    // --image-shaders: the pipeline of an image compiled ahead on a back end (0: none, the interpreter).
    std::map<std::string, std::map<uint64_t, uint32_t>> gImagePipelines;

    uint32_t imagePipeline(const std::string &name, vu1gpu::Compute &compute, uint64_t image)
    {
        auto &pipelines = gImagePipelines[name];
        const auto found = pipelines.find(image);
        if (found != pipelines.end())
            return found->second;
        uint32_t index = 0;
        const char *extension = name == "d3d12" ? ".dxil" : ".spv";
        const std::filesystem::path path = std::filesystem::path(gOptions.imageShaders) / ("vu1_img_" + hex64(image) + extension);
        if (FILE *file = std::fopen(path.string().c_str(), "rb"))
        {
            std::vector<uint8_t> code(std::filesystem::file_size(path));
            const bool read = std::fread(code.data(), 1, code.size(), file) == code.size();
            std::fclose(file);
            std::string error;
            const auto t0 = Clock::now();
            if (read)
                index = compute.addPipeline(code.data(), code.size(), error);
            std::printf("%s: image %s compiled ahead, %zu bytes, pipeline %s in %.0f ms\n", name.c_str(), hex64(image).c_str(),
                        code.size(), index ? "made" : ("failed: " + error).c_str(),
                        std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
        }
        pipelines[image] = index;
        return index;
    }

    void runBatch(std::vector<Job> &jobs, VU1Interpreter &vu)
    {
        if (jobs.empty())
            return;
        // An image's runs together, so that each image compiled ahead takes them in one group.
        if (!gOptions.imageShaders.empty())
            std::stable_sort(jobs.begin(), jobs.end(), [](const Job &a, const Job &b) { return a.image < b.image; });
        // Images of the batch, decoded once per image.
        std::vector<uint64_t> images;
        std::map<uint64_t, uint32_t> progWord;
        std::vector<uint32_t> prog;
        for (const Job &job : jobs)
        {
            if (progWord.count(job.image))
                continue;
            auto decoded = gDecoded.find(job.image);
            if (decoded == gDecoded.end())
            {
                std::vector<uint32_t> table(vu1gpu::kImagePairs * vu1gpu::kDecodedPairWords);
                std::string why;
                if (!vu1gpu::decodeImage(codeOf(job.image).data(), table.data(), &why))
                {
                    gImages[job.image].decoded = false;
                    gImages[job.image].decodeProblem = why;
                    std::printf("image %s: %s\n", hex64(job.image).c_str(), why.c_str());
                }
                else if (!gOptions.emitHlsl.empty())
                {
                    std::string text;
                    if (vu1gpu::imageHlsl(codeOf(job.image).data(), job.image, text, &why))
                    {
                        std::filesystem::create_directories(gOptions.emitHlsl);
                        const std::string path =
                            (std::filesystem::path(gOptions.emitHlsl) / ("vu1_img_" + hex64(job.image) + ".hlsl")).string();
                        if (FILE *file = std::fopen(path.c_str(), "wb"))
                        {
                            std::fwrite(text.data(), 1, text.size(), file);
                            std::fclose(file);
                        }
                    }
                }
                decoded = gDecoded.emplace(job.image, std::move(table)).first;
            }
            progWord[job.image] = static_cast<uint32_t>(prog.size());
            prog.insert(prog.end(), decoded->second.begin(), decoded->second.end());
        }

        const uint32_t count = static_cast<uint32_t>(jobs.size());
        const uint32_t outCap = gOptions.outKb * 1024u;
        std::vector<uint32_t> runsIn(static_cast<size_t>(count) * vu1gpu::kRunRecordWords);
        std::vector<uint32_t> memIn(static_cast<size_t>(count) * vu1gpu::kDataBytes / 4u);
        for (uint32_t k = 0; k < count; ++k)
        {
            packRun(runsIn.data() + static_cast<size_t>(k) * vu1gpu::kRunRecordWords, jobs[k], progWord[jobs[k].image],
                    k * vu1gpu::kDataBytes, k * outCap, outCap, gOptions.endInterpreter ? END_INTERPRETER : END_COMPILED);
            if (gOptions.kernels)
                runsIn[static_cast<size_t>(k) * vu1gpu::kRunRecordWords + RS_KERNEL_PC] = vu1gpu::kernelPcFor(codeOf(jobs[k].image).data());
            std::memcpy(memIn.data() + static_cast<size_t>(k) * vu1gpu::kDataBytes / 4u, jobs[k].data.data(),
                        vu1gpu::kDataBytes);
        }

        // References.
        std::vector<Outcome> game(count), interp(count);
        double tGame = 0.0, tInterp = 0.0;
        for (uint32_t k = 0; k < count; ++k)
        {
            Job &job = jobs[k];
            ImageStats &is = gImages[job.image];
            ++is.runs;
            std::vector<uint8_t> &code = codeOf(job.image);
            is.hasAot = findCompiledVu1ProgramByHash(job.image) != nullptr;
            if (!gOptions.endInterpreter)
            {
                const auto t0 = Clock::now();
                for (uint32_t rep = 1; rep < gOptions.repeat; ++rep)
                    runReference(vu, job, code, true);
                game[k] = runReference(vu, job, code, true);
                tGame += std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
                if (!gOptions.hashOut.empty())
                    writeHash(job, game[k]);
            }
            if (gOptions.interp || gOptions.endInterpreter)
            {
                const auto t0 = Clock::now();
                interp[k] = runReference(vu, job, code, false);
                tInterp += std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
            }
            const Outcome &ref = gOptions.endInterpreter ? interp[k] : game[k];
            is.vuCycles += ref.cycles;
            if (!gOptions.endInterpreter && gOptions.interp)
                record(is.aotVsInterp, compare(game[k], interp[k]), game[k], "aot vs interpreter", job);
        }
        gTime[gOptions.native ? "aot+native" : "aot"] += tGame;
        gTime["interpreter"] += tInterp;

        // The shader.
        for (auto &[name, compute] : gBackends)
        {
            std::vector<uint32_t> runs = runsIn;
            std::vector<uint32_t> mem = memIn;
            std::vector<uint32_t> out(static_cast<size_t>(count) * outCap / 4u, 0u);
            const auto t0 = Clock::now();
            if (!compute)
            {
                const vu1gpu::Buffers buffers{prog.data(), runs.data(), mem.data(), out.data()};
                // As the GPU back ends do it: the interpreter, then rounds of kernel and interpreter.
                for (uint32_t round = 0; round <= gOptions.kernels; ++round)
                {
                    if (round != 0u)
                        for (uint32_t k = 0; k < count; ++k)
                            if (runs[static_cast<size_t>(k) * vu1gpu::kRunRecordWords + RS_RESULT] == RESULT_KERNEL)
                            {
                                ++gKernelRuns;
                                vu1gpu::runCpuSkin(buffers, k);
                                if (const uint32_t why = runs[static_cast<size_t>(k) * vu1gpu::kRunRecordWords + RS_KERNEL_SKIP])
                                {
                                    ++gKernelDeclined;
                                    ++gKernelWhy[why & 7u];
                                }
                            }
                    for (uint32_t k = 0; k < count; ++k)
                    {
                        if (!gOptions.profile.empty())
                            vu1gpu::setProfile(&gProfiles[jobs[k].image]);
                        vu1gpu::runCpu(buffers, k, round < gOptions.kernels);
                    }
                    vu1gpu::setProfile(nullptr);
                }
            }
            else
            {
                vu1gpu::ComputeTiming timing;
                std::string error;
                std::vector<vu1gpu::RunGroup> groups;
                if (!gOptions.imageShaders.empty())
                    for (uint32_t k = 0; k < count; ++k)
                    {
                        const uint32_t pipeline = imagePipeline(name, *compute, jobs[k].image);
                        if (!groups.empty() && groups.back().pipeline == pipeline)
                            ++groups.back().count;
                        else
                            groups.push_back({pipeline, k, 1u});
                    }
                if (!compute->dispatch(prog, runs, mem, out, count, gOptions.perDispatch, gOptions.kernels, timing, error,
                                       &groups))
                {
                    std::printf("%s: %s\n", name.c_str(), error.c_str());
                    std::exit(2);
                }
                if (timing.gpuMs >= 0.0)
                    gGpuTime[name] += timing.gpuMs;
            }
            gTime[name] += std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
            for (uint32_t k = 0; k < count; ++k)
            {
                const Outcome o = unpackRun(runs.data() + static_cast<size_t>(k) * vu1gpu::kRunRecordWords,
                                            mem.data() + static_cast<size_t>(k) * vu1gpu::kDataBytes / 4u,
                                            out.data() + static_cast<size_t>(k) * outCap / 4u);
                const Outcome &ref = gOptions.endInterpreter ? interp[k] : game[k];
                if (const char *dump = std::getenv("VU1_GPU_DUMP_RECORD"); dump && std::strtoull(dump, nullptr, 0) == jobs[k].record)
                {
                    const uint32_t *rec = runs.data() + static_cast<size_t>(k) * vu1gpu::kRunRecordWords;
                    std::printf("%s record %" PRIu64 ":", name.c_str(), jobs[k].record);
                    for (uint32_t w = 389; w < 420; ++w)
                        std::printf(" %u=%08x", w, rec[w]);
                    std::printf("\n");
                }
                record(gImages[jobs[k].image].backend[name], compare(o, ref), o, name.c_str(), jobs[k]);
            }
        }
        jobs.clear();
        if (gOptions.fuzz)
        {
            gDecoded.clear(); // every random program is its own image
            gCodes.clear();
        }
    }

    // ---- Random programs (--fuzz) --------------------------------------------------------------------------------

    struct Rng
    {
        uint64_t state;
        uint64_t next()
        {
            uint64_t z = (state += 0x9E3779B97F4A7C15ull);
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
            return z ^ (z >> 31);
        }
        uint32_t u32() { return static_cast<uint32_t>(next()); }
        uint32_t below(uint32_t n) { return n ? static_cast<uint32_t>(next() % n) : 0u; }
    };

    uint32_t randomFloatBits(Rng &r)
    {
        const uint32_t sign = r.below(2) ? 0x80000000u : 0u;
        switch (r.below(10))
        {
        case 0: return sign; // +-0
        case 1: return sign | (r.u32() & 0x7FFFFFu); // denormal
        case 2: return sign | ((250u + r.below(6)) << 23) | (r.u32() & 0x7FFFFFu); // huge, inf/NaN patterns
        case 3: return sign | ((1u + r.below(6)) << 23) | (r.u32() & 0x7FFFFFu); // tiny
        case 4: return r.u32() & 0xFFFFu; // small integer bits (ITOF, MTIR)
        case 5: return r.u32();
        case 6: return sign | 0x3F800000u; // +-1
        default: return sign | ((110u + r.below(40)) << 23) | (r.u32() & 0x7FFFFFu);
        }
    }

    // --perturb: random changes to a recorded run's input, where the native routines read it.
    void perturb(Job &job, Rng &r)
    {
        VU1State &s = job.state.state;
        const uint32_t top = s.top & 0x3FFu;
        const uint32_t end = std::min<uint32_t>(std::max<uint32_t>(static_cast<uint16_t>(s.vi[10]), top), 0x400u);
        const uint32_t changes = 1u + r.below(8);
        for (uint32_t k = 0; k < changes; ++k)
        {
            const uint32_t what = r.below(10);
            const uint32_t bits = randomFloatBits(r);
            if (what < 7u && end > top) // a vertex word
                std::memcpy(job.data.data() + ((top + r.below(end - top)) * 4u + r.below(4)) * 4u, &bits, 4u);
            else if (what < 9u) // the constants
                std::memcpy(job.data.data() + ((1012u + r.below(12)) * 4u + r.below(4)) * 4u, &bits, 4u);
            else
                std::memcpy(&s.vf[1u + r.below(31)][r.below(4)], &bits, 4u);
        }
    }

    uint32_t randomUpper(Rng &r)
    {
        const uint32_t dest = r.below(16);
        const uint32_t ft = r.below(32), fs = r.below(32), fd = r.below(32);
        if (r.below(10) < 7)
        {
            uint32_t op = r.below(0x30);
            return (dest << 21) | (ft << 16) | (fs << 11) | (fd << 6) | op;
        }
        static const uint32_t kSpecial[] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D,
                                            0x0E, 0x0F, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x1B,
                                            0x1C, 0x1D, 0x1E, 0x1F, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x29,
                                            0x2A, 0x2C, 0x2D, 0x2E, 0x2F};
        const uint32_t sop = kSpecial[r.below(sizeof(kSpecial) / sizeof(kSpecial[0]))];
        return (dest << 21) | (ft << 16) | (fs << 11) | ((sop >> 2) << 6) | 0x3Cu | (sop & 3u);
    }

    // A lower instruction at pair `index` of a program whose E bit pair is at `endPair` (branches go forward, at most
    // to the E bit pair). flagMode (--fuzz-flags): 0 off, 1 flag traps with MAC readers only, 2 also status readers.
    uint32_t randomLower(Rng &r, uint32_t index, uint32_t endPair, uint32_t flagMode)
    {
        const uint32_t dest = r.below(15) + 1u;
        const uint32_t t = r.below(32), s = r.below(32), d = r.below(16);
        const uint32_t imm11 = (r.below(64) - 32u) & 0x7FFu;
        const uint32_t room = endPair > index + 1u ? endPair - index - 1u : 0u;
        const uint32_t forward = room ? r.below(room) : 0u; // target = index + 1 + forward
        static const uint32_t kBranches[] = {0x20, 0x21, 0x28, 0x29, 0x2C, 0x2D, 0x2E, 0x2F};
        if (flagMode != 0u && r.below(3) == 0u)
        {
            static const uint32_t kMacReaders[] = {0x18, 0x1A, 0x1B};       // FMEQ, FMAND, FMOR
            static const uint32_t kStatusOps[] = {0x14, 0x15, 0x16, 0x17}; // FSEQ, FSSET, FSAND, FSOR
            const uint32_t pick = r.below(8);
            uint32_t op;
            if (pick < 5u || (pick < 7u && flagMode == 1u))
                op = kMacReaders[r.below(3)];
            else if (pick < 7u)
                op = kStatusOps[r.below(4)];
            else // a branch into its own delay slot or to the pair after it
                return room ? (kBranches[r.below(8)] << 25) | ((t & 15u) << 16) | ((s & 15u) << 11) | r.below(std::min(room, 2u))
                            : 0u;
            return (op << 25) | ((r.u32() & 1u) << 21) | ((t & 15u) << 16) | ((s & 15u) << 11) | (r.u32() & 0x7FFu);
        }
        switch (r.below(8))
        {
        case 0:
        {
            static const uint32_t kOps[] = {0x00, 0x01, 0x04, 0x05};
            return (kOps[r.below(4)] << 25) | (dest << 21) | (t << 16) | (s << 11) | imm11;
        }
        case 1:
            return ((0x08u + r.below(2)) << 25) | ((r.u32() & 0xFu) << 21) | ((t & 15u) << 16) | ((s & 15u) << 11) |
                   (r.u32() & 0x7FFu);
        case 2:
        {
            static const uint32_t kOps[] = {0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x1A, 0x1B, 0x1C};
            const uint32_t op = kOps[r.below(12)];
            if (op == 0x10 || op == 0x11 || op == 0x12 || op == 0x13)
                return (op << 25) | (r.below(4) == 0 ? 0xFFFFFFu : r.u32() & 0xFFFFFFu);
            return (op << 25) | ((r.u32() & 1u) << 21) | ((t & 15u) << 16) | ((s & 15u) << 11) | (r.u32() & 0x7FFu);
        }
        case 3:
        {
            if (!room)
                return 0u;
            return (kBranches[r.below(8)] << 25) | ((t & 15u) << 16) | ((s & 15u) << 11) | forward;
        }
        case 4:
        {
            static const uint32_t kFunct[] = {0x30, 0x31, 0x32, 0x34, 0x35};
            const uint32_t funct = kFunct[r.below(5)];
            return (0x40u << 25) | ((t & 15u) << 16) | ((s & 15u) << 11) | (d << 6) | funct;
        }
        default:
        {
            static const uint32_t kSpecial[] = {0x30, 0x31, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D,
                                                0x3E, 0x3F, 0x40, 0x41, 0x42, 0x43, 0x64, 0x68, 0x69, 0x70, 0x71, 0x72,
                                                0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x7B, 0x7C, 0x7D};
            const uint32_t f2 = kSpecial[r.below(sizeof(kSpecial) / sizeof(kSpecial[0]))];
            return (0x40u << 25) | (dest << 21) | (t << 16) | (s << 11) | ((f2 >> 2) << 6) | 0x3Cu | (f2 & 3u);
        }
        }
    }

    Job randomJob(Rng &r, uint64_t number)
    {
        Job job;
        job.record = number;
        job.image = 0xF0220000000000ull | number;
        job.maxCycles = 20000u;
        std::vector<uint8_t> code(vu1gpu::kImageBytes, 0u);
        const uint32_t endPair = 4u + r.below(28);
        const uint32_t flagMode = gOptions.fuzzFlags ? (r.below(3) == 0u ? 2u : 1u) : 0u;
        for (uint32_t i = 0; i <= endPair + 1u; ++i)
        {
            uint32_t upper = randomUpper(r);
            uint32_t lower = randomLower(r, i, endPair, flagMode);
            if (i >= endPair)
            {
                upper = 0x000002FFu; // NOP
                lower = 0x8000033Cu;
                if (i == endPair)
                    upper |= 0x40000000u; // E bit
            }
            else if (r.below(20) == 0)
            {
                upper |= 0x80000000u; // I bit: the lower word is the immediate
                lower = randomFloatBits(r);
            }
            if (flagMode != 0u && i < endPair && r.below(12) == 0u)
                upper |= 0x20000000u; // M bit
            std::memcpy(code.data() + i * 8u, &lower, 4);
            std::memcpy(code.data() + i * 8u + 4u, &upper, 4);
        }
        gCodes[job.image] = std::move(code);
        auto &ts = job.state;
        ts = {};
        VU1State &st = ts.state;
        for (int reg = 1; reg < 32; ++reg)
            for (int c = 0; c < 4; ++c)
            {
                // --fuzz-flags: a third huge (products and sums that overflow)
                const uint32_t bits = flagMode != 0u && r.below(3) == 0u
                                          ? (r.below(2) ? 0x80000000u : 0u) | ((240u + r.below(15)) << 23) | (r.u32() & 0x7FFFFFu)
                                          : randomFloatBits(r);
                std::memcpy(&st.vf[reg][c], &bits, 4);
            }
        st.vf[0][3] = 1.0f;
        for (int k = 1; k < 16; ++k)
            st.vi[k] = static_cast<int16_t>(r.below(4) ? r.below(0x400) : r.u32());
        for (int c = 0; c < 4; ++c)
        {
            const uint32_t bits = randomFloatBits(r);
            std::memcpy(&st.acc[c], &bits, 4);
        }
        const uint32_t q = randomFloatBits(r), p = randomFloatBits(r), i = randomFloatBits(r);
        std::memcpy(&st.q, &q, 4);
        std::memcpy(&st.p, &p, 4);
        std::memcpy(&st.i, &i, 4);
        st.r = 0x3F800000u | (r.u32() & 0x7FFFFFu);
        st.mac = r.u32() & 0xFFFFu;
        st.status = r.u32() & 0xFFFu;
        st.clip = r.u32() & 0xFFFFFFu;
        st.top = r.below(0x400);
        st.itop = r.below(0x400);
        ts.cycle = 100000u;
        ts.workingClip = st.clip;
        ts.nextCommitCycle = ~0ull;
        job.data.resize(vu1gpu::kDataBytes);
        for (uint32_t k = 0; k < vu1gpu::kDataBytes; k += 4)
        {
            const uint32_t bits = randomFloatBits(r);
            std::memcpy(job.data.data() + k, &bits, 4);
        }
        return job;
    }

    bool parseArgs(int argc, char **argv)
    {
        if (argc < 2)
            return false;
        int k = 1;
        if (std::string(argv[1]).rfind("--", 0) != 0)
            gOptions.trace = argv[k++];
        for (; k < argc; ++k)
        {
            const std::string arg = argv[k];
            const auto next = [&]() -> std::string { return k + 1 < argc ? argv[++k] : std::string(); };
            if (arg == "--images")
            {
                std::string list = next();
                size_t start = 0;
                while (start <= list.size())
                {
                    const size_t comma = list.find(',', start);
                    const std::string item = list.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                    if (!item.empty())
                        gOptions.images.push_back(item);
                    if (comma == std::string::npos)
                        break;
                    start = comma + 1;
                }
            }
            else if (arg == "--first")
                gOptions.first = std::strtoull(next().c_str(), nullptr, 0);
            else if (arg == "--count")
                gOptions.count = std::strtoull(next().c_str(), nullptr, 0);
            else if (arg == "--backend")
                gOptions.backends.push_back(next());
            else if (arg == "--gpu")
                gOptions.gpu = next();
            else if (arg == "--batch")
                gOptions.batch = static_cast<uint32_t>(std::strtoul(next().c_str(), nullptr, 0));
            else if (arg == "--per-dispatch")
                gOptions.perDispatch = static_cast<uint32_t>(std::strtoul(next().c_str(), nullptr, 0));
            else if (arg == "--out-kb")
                gOptions.outKb = static_cast<uint32_t>(std::strtoul(next().c_str(), nullptr, 0));
            else if (arg == "--no-interp")
                gOptions.interp = false;
            else if (arg == "--native")
                gOptions.native = true;
            else if (arg == "--end-interpreter")
                gOptions.endInterpreter = true;
            else if (arg == "--diffs")
                gOptions.diffs = static_cast<uint32_t>(std::strtoul(next().c_str(), nullptr, 0));
            else if (arg == "--report")
                gOptions.report = next();
            else if (arg == "--profile")
                gOptions.profile = next();
            else if (arg == "--emit-hlsl")
                gOptions.emitHlsl = next();
            else if (arg == "--image-shaders")
                gOptions.imageShaders = next();
            else if (arg == "--kernels")
                gOptions.kernels = static_cast<uint32_t>(std::strtoul(next().c_str(), nullptr, 0));
            else if (arg == "--fuzz")
                gOptions.fuzz = std::strtoull(next().c_str(), nullptr, 0);
            else if (arg == "--seed")
                gOptions.seed = std::strtoull(next().c_str(), nullptr, 0);
            else if (arg == "--hash-out")
                gOptions.hashOut = next();
            else if (arg == "--hash-no-flags")
                gOptions.hashNoFlags = true;
            else if (arg == "--hash-all-sticky")
                gOptions.hashAllSticky = true;
            else if (arg == "--hash-dump")
                gOptions.hashDump = std::strtoull(next().c_str(), nullptr, 0);
            else if (arg == "--max-cycles")
                gOptions.maxCycles = static_cast<uint32_t>(std::strtoul(next().c_str(), nullptr, 0));
            else if (arg == "--repeat")
                gOptions.repeat = std::max(1u, static_cast<uint32_t>(std::strtoul(next().c_str(), nullptr, 0)));
            else if (arg == "--perturb")
                gOptions.perturb = static_cast<uint32_t>(std::strtoul(next().c_str(), nullptr, 0));
            else if (arg == "--fuzz-export")
                gOptions.fuzzExport = next();
            else if (arg == "--fuzz-flags")
                gOptions.fuzzFlags = true;
            else if (arg == "--only")
                gOptions.only = static_cast<int64_t>(std::strtoll(next().c_str(), nullptr, 0));
            else
            {
                std::fprintf(stderr, "unknown option %s\n", arg.c_str());
                return false;
            }
        }
        if (gOptions.backends.empty())
            gOptions.backends = {"cpu", "vulkan"};
        if (gOptions.fuzz)
            gOptions.endInterpreter = true;
        else if (gOptions.trace.empty())
            return false;
        if (gOptions.batch == 0u)
            gOptions.batch = 1024u;
        return true;
    }
}

int main(int argc, char **argv)
{
    if (!parseArgs(argc, argv))
    {
        std::fprintf(stderr, "usage: vu1_gpu_check <trace.v1t> [--images H,..] [--first N] [--count N] [--backend cpu|vulkan|d3d12]"
                             " [--gpu NAME] [--batch N] [--per-dispatch N] [--out-kb N] [--no-interp] [--diffs N] [--report FILE]\n");
        return 2;
    }
    if (!gOptions.native)
    {
#ifdef _WIN32
        _putenv_s("PS2X_VU1_NATIVE", "0");
#else
        setenv("PS2X_VU1_NATIVE", "0", 1);
#endif
    }
    registerGeneratedVu1Programs();
    for (const std::string &name : gOptions.backends)
    {
        std::string error;
        std::unique_ptr<vu1gpu::Compute> compute;
        if (name == "cpu")
        {
            gBackends.emplace_back(name, nullptr);
            continue;
        }
        if (name == "vulkan")
            compute = vu1gpu::createVulkanCompute(gOptions.gpu, error);
#ifdef _WIN32
        else if (name == "d3d12")
            compute = vu1gpu::createD3D12Compute(gOptions.gpu, error);
#endif
        else
            error = "unknown backend";
        if (!compute)
        {
            std::fprintf(stderr, "%s: %s\n", name.c_str(), error.c_str());
            return 2;
        }
        std::printf("%s: %s\n", name.c_str(), compute->name().c_str());
        gBackends.emplace_back(name, std::move(compute));
    }

    if (gOptions.fuzz && !gOptions.fuzzExport.empty())
    {
        // The random programs as captured images and a trace of their runs.
        const std::filesystem::path dir = gOptions.fuzzExport;
        std::filesystem::create_directories(dir);
        FILE *trace = std::fopen((dir / "runs.v1t").string().c_str(), "wb");
        if (!trace)
            return 2;
        Rng rng{gOptions.seed};
        std::vector<uint8_t> previous(vu1gpu::kDataBytes, 0u);
        for (uint64_t n = 0; n < gOptions.fuzz; ++n)
        {
            Job job = randomJob(rng, n);
            const std::vector<uint8_t> &code = gCodes[job.image];
            uint64_t hash = 0xCBF29CE484222325ull; // vu1_recomp's and the runtime's image hash (FNV-1a)
            for (uint8_t byte : code)
                hash = (hash ^ byte) * 0x100000001B3ull;
            char name[64];
            std::snprintf(name, sizeof(name), "vu1_%016" PRIx64 ".bin", hash);
            if (FILE *bin = std::fopen((dir / name).string().c_str(), "wb"))
            {
                std::fwrite(code.data(), 1, code.size(), bin);
                std::fclose(bin);
            }
            gCodes.clear();
            const uint32_t magic = kTraceMagic;
            std::fwrite(&magic, 4, 1, trace);
            std::fwrite(&job.maxCycles, 4, 1, trace);
            std::fwrite(&hash, 8, 1, trace);
            std::fwrite(&n, 8, 1, trace);
            std::fwrite(&job.state, sizeof(job.state), 1, trace);
            for (uint32_t index = 0; index < vu1gpu::kDataBytes / 16u; ++index)
                if (std::memcmp(job.data.data() + index * 16u, previous.data() + index * 16u, 16u) != 0)
                {
                    const uint16_t header[2] = {static_cast<uint16_t>(index), 1u};
                    std::fwrite(header, sizeof(header), 1, trace);
                    std::fwrite(job.data.data() + index * 16u, 16u, 1, trace);
                }
            const uint16_t terminator[2] = {0xFFFFu, 0u};
            std::fwrite(terminator, sizeof(terminator), 1, trace);
            previous = job.data;
        }
        std::fclose(trace);
        std::printf("%" PRIu64 " programs written to %s\n", gOptions.fuzz, dir.string().c_str());
        return 0;
    }

    if (gOptions.fuzz)
    {
        const auto vuFuzz = std::make_unique<VU1Interpreter>(VU1Interpreter::Unit::VU1);
        Rng rng{gOptions.seed};
        std::vector<Job> jobs;
        for (uint64_t n = 0; n < gOptions.fuzz; ++n)
        {
            Job job = randomJob(rng, n);
            if (gOptions.only >= 0 && static_cast<int64_t>(n) != gOptions.only)
            {
                gCodes.erase(job.image);
                continue;
            }
            if (gOptions.only >= 0)
            {
                const std::vector<uint8_t> &code = gCodes[job.image];
                for (uint32_t pc = 0; pc < 0x200u; pc += 8u)
                {
                    uint32_t lower, upper;
                    std::memcpy(&lower, code.data() + pc, 4);
                    std::memcpy(&upper, code.data() + pc + 4, 4);
                    if (lower == 0u && upper == 0u)
                        break;
                    std::printf("%04x %08x %08x\n", pc, upper, lower);
                }
                const VU1State &st = job.state.state;
                for (int reg = 0; reg < 32; ++reg)
                {
                    uint32_t w[4];
                    std::memcpy(w, st.vf[reg], 16);
                    std::printf("vf%02d %08x %08x %08x %08x\n", reg, w[0], w[1], w[2], w[3]);
                }
                uint32_t a[4], q, p, i;
                std::memcpy(a, st.acc, 16);
                std::memcpy(&q, &st.q, 4);
                std::memcpy(&p, &st.p, 4);
                std::memcpy(&i, &st.i, 4);
                std::printf("acc %08x %08x %08x %08x q %08x p %08x i %08x status %03x mac %04x clip %06x\nvi", a[0], a[1], a[2],
                            a[3], q, p, i, st.status, st.mac, st.clip);
                for (int k = 0; k < 16; ++k)
                    std::printf(" %04x", st.vi[k] & 0xFFFF);
                std::printf("\n");
            }
            jobs.push_back(std::move(job));
            if (jobs.size() >= gOptions.batch)
                runBatch(jobs, *vuFuzz);
        }
        runBatch(jobs, *vuFuzz);
        uint64_t runs = 0, same = 0;
        bool allSame = true;
        for (const auto &[image, is] : gImages)
            for (const auto &[name, st] : is.backend)
            {
                runs += st.runs;
                same += st.same;
                allSame = allSame && st.same == st.runs && is.decoded;
            }
        std::printf("fuzz: %" PRIu64 " programs, %" PRIu64 "/%" PRIu64 " backend runs identical to the interpreter; %s\n",
                    gOptions.fuzz, same, runs, allSame ? "ALL IDENTICAL" : "DIFFERENCES");
        for (const auto &[name, ms] : gTime)
            std::printf("  %s %.1f ms\n", name.c_str(), ms);
        return allSame ? 0 : 1;
    }

    FILE *file = std::fopen(gOptions.trace.c_str(), "rb");
    if (!file)
    {
        std::fprintf(stderr, "cannot open %s\n", gOptions.trace.c_str());
        return 2;
    }
    const auto vuPtr = std::make_unique<VU1Interpreter>(VU1Interpreter::Unit::VU1);
    std::vector<uint8_t> data(vu1gpu::kDataBytes, 0u);
    std::vector<Job> jobs;
    uint64_t records = 0;
    for (;;)
    {
        uint32_t magic = 0, maxCycles = 0;
        uint64_t image = 0, tick = 0;
        VU1InterpreterAccess::TraceState state;
        if (std::fread(&magic, 4, 1, file) != 1)
            break;
        if (magic != kTraceMagic || std::fread(&maxCycles, 4, 1, file) != 1 || std::fread(&image, 8, 1, file) != 1 ||
            std::fread(&tick, 8, 1, file) != 1 || std::fread(&state, sizeof(state), 1, file) != 1)
        {
            std::fprintf(stderr, "bad record %" PRIu64 " (TraceState of this build: %zu bytes)\n", records, sizeof(state));
            return 2;
        }
        for (;;)
        {
            uint16_t header[2];
            if (std::fread(header, sizeof(header), 1, file) != 1 || header[0] == 0xFFFFu)
                break;
            if (std::fread(data.data() + header[0] * 16u, 16u, header[1], file) != header[1])
                break;
        }
        const uint64_t index = records++;
        if (index < gOptions.first || index - gOptions.first >= gOptions.count || !imageSelected(image) ||
            codeOf(image).empty())
            continue;
        Job job;
        job.record = index;
        job.image = image;
        job.maxCycles = gOptions.maxCycles ? gOptions.maxCycles : maxCycles;
        job.state = state;
        job.data = data;
        jobs.push_back(std::move(job));
        for (uint32_t k = 0; k < gOptions.perturb; ++k)
        {
            Rng rng{gOptions.seed * 0x9E3779B97F4A7C15ull ^ (index << 8) ^ k};
            Job copy = jobs.back();
            perturb(copy, rng);
            jobs.push_back(std::move(copy));
        }
        if (jobs.size() >= gOptions.batch)
            runBatch(jobs, *vuPtr);
    }
    runBatch(jobs, *vuPtr);
    std::fclose(file);

    // Summary.
    bool allSame = true;
    std::string md = std::string("Reference: ") +
                     (gOptions.endInterpreter ? "the interpreter" : gOptions.native ? "compiled code with native routines" : "compiled code") +
                     "\n\n| Image | Own AOT | Runs | VU cycles/run | AOT = interpreter |";
    for (const auto &backend : gBackends)
        md += " " + backend.first + " identical | " + backend.first + " packets |";
    md += "\n|---|---|---|---|---|";
    for (size_t k = 0; k < gBackends.size(); ++k)
        md += "---|---|";
    md += "\n";
    for (const auto &[image, is] : gImages)
    {
        char row[320];
        const auto ratio = [](const Stats &s) { return s.runs ? std::to_string(s.same) + "/" + std::to_string(s.runs) : std::string("-"); };
        std::snprintf(row, sizeof(row), "| %s | %s | %" PRIu64 " | %.0f | %s |", hex64(image).c_str(), is.hasAot ? "yes" : "no",
                      is.runs, is.runs ? static_cast<double>(is.vuCycles) / is.runs : 0.0, ratio(is.aotVsInterp).c_str());
        md += row;
        for (const auto &backend : gBackends)
        {
            const auto found = is.backend.find(backend.first);
            const Stats s = found != is.backend.end() ? found->second : Stats{};
            if (s.same != s.runs || !is.decoded)
                allSame = false;
            std::snprintf(row, sizeof(row), " %" PRIu64 "/%" PRIu64 "%s | %" PRIu64 "/%" PRIu64 " |", s.same, s.runs,
                          s.maxUlp ? (" (max " + std::to_string(s.maxUlp) + " ulp)").c_str() : "", s.packetsSame, s.runs);
            md += row;
        }
        md += "\n";
    }
    md += "\nTime (ms, wall):";
    for (const auto &[name, ms] : gTime)
    {
        char t[96];
        std::snprintf(t, sizeof(t), " %s %.1f", name.c_str(), ms);
        md += t;
    }
    for (const auto &[name, ms] : gGpuTime)
    {
        char t[96];
        std::snprintf(t, sizeof(t), "; %s GPU timestamps %.2f", name.c_str(), ms);
        md += t;
    }
    md += "\n";
    std::printf("\n%s", md.c_str());
    std::printf("%" PRIu64 " records in the trace; %s\n", records, allSame ? "ALL IDENTICAL" : "DIFFERENCES");
    if (gOptions.kernels)
    {
        std::printf("loop kernels (cpu back end): %" PRIu64 " runs taken, %" PRIu64 " handed back to the interpreter",
                    gKernelRuns, gKernelDeclined);
        for (uint32_t why = 1; why < 8u; ++why)
            if (gKernelWhy[why])
                std::printf(" (%" PRIu64 " for %u)", gKernelWhy[why], why);
        std::printf("\n");
    }
    if (!gOptions.profile.empty())
    {
        std::filesystem::create_directories(gOptions.profile);
        for (const auto &[image, profile] : gProfiles)
        {
            const std::string path = (std::filesystem::path(gOptions.profile) / (hex64(image) + ".csv")).string();
            if (FILE *file = std::fopen(path.c_str(), "wb"))
            {
                std::fprintf(file, "pc,cycles,count\n");
                for (uint32_t pair = 0; pair < vu1gpu::kImagePairs; ++pair)
                    if (profile.count[pair])
                        std::fprintf(file, "%04x,%" PRIu64 ",%" PRIu64 "\n", pair * 8u, profile.cycles[pair], profile.count[pair]);
                std::fclose(file);
            }
        }
    }
    if (!gOptions.report.empty())
        if (FILE *report = std::fopen(gOptions.report.c_str(), "wb"))
        {
            std::fprintf(report, "# vu1_gpu_check %s\n\n%s\n%s\n", gOptions.trace.c_str(), md.c_str(),
                         allSame ? "All identical." : "Differences.");
            std::fclose(report);
        }
    return allSame ? 0 : 1;
}
