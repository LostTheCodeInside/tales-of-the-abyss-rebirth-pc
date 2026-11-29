// render_proto: the first native renderer prototype (finding 011, section 3.13). Draws the GS primitives a GS
// recording (PS2X_GS_RECORD with PS2X_GS_RECORD_CHECKPOINTS) holds between two checkpoints with the native renderer,
// on the frame buffer and Z buffer of the first checkpoint, and compares the result with the GS's own frame buffer at
// the second one.
//
//   render_proto <f.gsr> <out prefix> [--from N] [--to N] [--scale N] [--backend vulkan|d3d12] [--gpu NAME] [--debug]
//                [--batches FIRST-LAST] [--textures DIR] [--fixed] [--no-blend-floor] [--sw-rounding]
//                [--vu1 <f.v1t> --runs <runs.txt> [--vu1-snap | --vu1-float]]
//
// Writes <out>_native.png (at the scale), <out>_native1x.png (box-filtered to 1x), <out>_gs.png (the GS's frame
// buffer at --to), <out>_start.png (at --from), <out>_diff.png (largest channel difference x4 at 1x) and <out>.json
// (counts, PSNR over the frame and over the pixels the GS changed, Z agreement). Exit code 0 when it rendered.
// Exact mode (the GS's pixel operations in the shader, interlock/ROVs) when the GPU has it; --fixed uses fixed-function
// blending and depth instead. Debugging: --batches draws only those batches (recording-wide numbers), --textures
// writes every decoded texture, --no-blend-floor blends with the GPU's rounding in fixed mode (no floor emulation),
// --sw-rounding truncates Gouraud colour and fog like the port's software GS (the reference) to check the rest exactly.
// Level B: --vu1 with the same frame's PS2X_VU1_TRACE recording and a run list (vu1_layout.py plan) draws those VU1
// runs from their VU memory instead of their primitives; positions snap to 1/16 pixel at 1x (--vu1-snap/--vu1-float
// choose).
#include "../gs_memory.h"
#include "../gs_renderer.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using namespace toa::render;

namespace
{
    enum Op : uint8_t
    {
        OpState = 1,
        OpSubmit = 2,
        OpLoadClut = 3,
        OpBeginTransfer = 4,
        OpUpload = 5,
        OpTextureFlush = 6,
        OpClear = 7,
        OpWriteVram = 8,
        OpField = 10,
        OpEnd = 13,
    };

    struct LoadClutArgs
    {
        GSTex0Reg tex0;
        GSTexClutReg texclut;
    };

    struct ClearArgs // gs_recording.cpp
    {
        GSContext context;
        uint32_t rgba;
        uint32_t result;
    };

    struct WriteVramArgs
    {
        uint32_t psm, base, bw, x, y, value;
    };

    struct Record
    {
        uint8_t op;
        std::vector<uint8_t> payload;
    };

    // A PS2X_VU1_TRACE recording (ps2_vu1_core.cpp traceVu1Run): per run a 24-byte header (magic, cycles, image, tick),
    // the interpreter's state (its size depends on the build: found from the first record), then VU data memory as
    // changes against the previous run (u16 qword, u16 count, data; 0xFFFF ends). Rebuilt here: memory per run.
    bool loadVuTrace(const char *path, std::vector<std::vector<uint8_t>> &memory, std::string &error)
    {
        FILE *f = std::fopen(path, "rb");
        if (!f)
        {
            error = std::string("cannot open ") + path;
            return false;
        }
        std::vector<uint8_t> data;
        uint8_t chunk[1 << 16];
        for (size_t n; (n = std::fread(chunk, 1, sizeof(chunk), f)) != 0;)
            data.insert(data.end(), chunk, chunk + n);
        std::fclose(f);
        constexpr uint32_t kMagic = 0x52543156u;
        const auto u32 = [&](size_t at) { uint32_t v = 0; if (at + 4 <= data.size()) std::memcpy(&v, data.data() + at, 4); return v; };
        const auto u16 = [&](size_t at) { uint16_t v = 0xFFFFu; if (at + 2 <= data.size()) std::memcpy(&v, data.data() + at, 2); return v; };
        // The diff list from `at`: its end, or 0 when it does not parse.
        const auto diffEnd = [&](size_t at) -> size_t
        {
            for (int entries = 0; entries < 4096; ++entries)
            {
                if (at + 4 > data.size())
                    return 0;
                const uint16_t index = u16(at), count = u16(at + 2);
                at += 4;
                if (index == 0xFFFFu)
                    return count == 0 ? at : 0;
                if (static_cast<uint32_t>(index) + count > 1024u)
                    return 0;
                at += static_cast<size_t>(count) * 16u;
            }
            return 0;
        };
        if (u32(0) != kMagic)
        {
            error = std::string(path) + " is not a VU1 trace";
            return false;
        }
        // The state size that makes the first few records parse one after the other.
        size_t stateSize = 0;
        for (size_t candidate = 4; candidate <= 16384 && !stateSize; candidate += 4)
        {
            size_t at = 0;
            int parsed = 0;
            for (; parsed < 4 && at < data.size(); ++parsed)
            {
                const size_t end = u32(at) == kMagic ? diffEnd(at + 24 + candidate) : 0;
                if (!end || (end != data.size() && u32(end) != kMagic))
                    break;
                at = end;
            }
            if (parsed == 4 || (parsed > 0 && at == data.size()))
                stateSize = candidate;
        }
        if (!stateSize)
        {
            error = std::string(path) + ": the run state's size was not found";
            return false;
        }
        std::vector<uint8_t> current(0x4000, 0u);
        for (size_t at = 0; at < data.size();)
        {
            if (u32(at) != kMagic)
            {
                error = "VU1 trace: bad record " + std::to_string(memory.size());
                return false;
            }
            size_t p = at + 24 + stateSize;
            const size_t end = diffEnd(p);
            if (!end)
            {
                error = "VU1 trace: bad changes in record " + std::to_string(memory.size());
                return false;
            }
            while (u16(p) != 0xFFFFu)
            {
                const uint16_t index = u16(p), count = u16(p + 2);
                std::memcpy(current.data() + index * 16u, data.data() + p + 4, static_cast<size_t>(count) * 16u);
                p += 4 + static_cast<size_t>(count) * 16u;
            }
            memory.push_back(current);
            at = end;
        }
        return true;
    }

    struct Vu1Run
    {
        uint32_t record, first, last, kind, top, itop, clipped; // clipped: the program clips the batch (informational)
    };

    bool loadRuns(const char *path, std::vector<Vu1Run> &runs, std::string &error)
    {
        FILE *f = std::fopen(path, "r");
        if (!f)
        {
            error = std::string("cannot open ") + path;
            return false;
        }
        // record first last kind top itop [clipped]
        char line[256];
        while (std::fgets(line, sizeof(line), f))
        {
            Vu1Run r{};
            const int n = std::sscanf(line, "%u %u %u %u %u %u %u", &r.record, &r.first, &r.last, &r.kind, &r.top, &r.itop, &r.clipped);
            if (n >= 6)
                runs.push_back(r);
        }
        std::fclose(f);
        return true;
    }

    bool isCheckpoint(uint8_t op)
    {
        return op == OpState || op == OpField || op == OpEnd;
    }

    bool load(const char *path, std::vector<Record> &records, std::string &error)
    {
        FILE *f = std::fopen(path, "rb");
        if (!f)
        {
            error = std::string("cannot open ") + path;
            return false;
        }
        char magic[8];
        if (std::fread(magic, 1, 8, f) != 8 || std::memcmp(magic, "PS2XGSR1", 8) != 0)
        {
            std::fclose(f);
            error = std::string(path) + " is not a GS recording (PS2XGSR1)";
            return false;
        }
        for (;;)
        {
            uint8_t op;
            uint32_t size;
            if (std::fread(&op, 1, 1, f) != 1 || std::fread(&size, 4, 1, f) != 1)
                break;
            Record r{op, std::vector<uint8_t>(size)};
            if (size && std::fread(r.payload.data(), 1, size, f) != size)
            {
                std::fclose(f);
                error = "truncated record";
                return false;
            }
            records.push_back(std::move(r));
        }
        std::fclose(f);
        return true;
    }

    // A checkpoint's GS memory and CLUT buffer: tick, 7 display registers, VRAM size, VRAM, then the backend state
    // (gs_recording.cpp AppendState: CLUT buffer, CLUT CBPs, ...).
    bool readCheckpoint(const Record &r, GSMemory &memory, std::string &error)
    {
        if (r.payload.size() < 68)
        {
            error = "short checkpoint";
            return false;
        }
        uint32_t vramSize;
        std::memcpy(&vramSize, r.payload.data() + 64, 4);
        if (vramSize != GSMemory::kSize || r.payload.size() < 68 + vramSize + 1024 + 8)
        {
            error = "checkpoint without 4 MB of GS memory and the CLUT buffer";
            return false;
        }
        std::memcpy(memory.data(), r.payload.data() + 68, vramSize);
        std::memcpy(memory.clut().data(), r.payload.data() + 68 + vramSize, 1024);
        std::memcpy(memory.clutCbp().data(), r.payload.data() + 68 + vramSize + 1024, 8);
        return true;
    }

    // --- PNG (stored deflate blocks: no compressor needed) -------------------------------------------------------
    uint32_t crc32(const uint8_t *data, size_t size, uint32_t crc)
    {
        static uint32_t table[256];
        if (!table[1])
            for (uint32_t i = 0; i < 256; ++i)
            {
                uint32_t c = i;
                for (int k = 0; k < 8; ++k)
                    c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
                table[i] = c;
            }
        crc = ~crc;
        for (size_t i = 0; i < size; ++i)
            crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
        return ~crc;
    }

    bool writePng(const std::string &path, const std::vector<uint32_t> &rgba, uint32_t w, uint32_t h)
    {
        std::vector<uint8_t> raw;
        raw.reserve((static_cast<size_t>(w) * 3 + 1) * h);
        for (uint32_t y = 0; y < h; ++y)
        {
            raw.push_back(0);
            for (uint32_t x = 0; x < w; ++x)
            {
                const uint32_t c = rgba[static_cast<size_t>(y) * w + x];
                raw.push_back(c & 0xFF);
                raw.push_back((c >> 8) & 0xFF);
                raw.push_back((c >> 16) & 0xFF);
            }
        }
        std::vector<uint8_t> z = {0x78, 0x01};
        for (size_t off = 0;;)
        {
            const size_t n = std::min<size_t>(65535, raw.size() - off);
            const bool last = off + n >= raw.size();
            z.push_back(last ? 1 : 0);
            z.push_back(n & 0xFF);
            z.push_back((n >> 8) & 0xFF);
            z.push_back(~n & 0xFF);
            z.push_back((~n >> 8) & 0xFF);
            z.insert(z.end(), raw.begin() + static_cast<std::ptrdiff_t>(off), raw.begin() + static_cast<std::ptrdiff_t>(off + n));
            off += n;
            if (last)
                break;
        }
        uint32_t a = 1, b = 0;
        for (uint8_t v : raw)
        {
            a = (a + v) % 65521;
            b = (b + a) % 65521;
        }
        const uint32_t adler = (b << 16) | a;
        for (int s = 24; s >= 0; s -= 8)
            z.push_back((adler >> s) & 0xFF);
        FILE *f = std::fopen(path.c_str(), "wb");
        if (!f)
            return false;
        const auto be = [](uint32_t v) { return std::vector<uint8_t>{uint8_t(v >> 24), uint8_t(v >> 16), uint8_t(v >> 8), uint8_t(v)}; };
        const auto chunk = [&](const char *type, const std::vector<uint8_t> &data)
        {
            const auto len = be(static_cast<uint32_t>(data.size()));
            std::fwrite(len.data(), 1, 4, f);
            std::vector<uint8_t> td(type, type + 4);
            td.insert(td.end(), data.begin(), data.end());
            std::fwrite(td.data(), 1, td.size(), f);
            const auto crc = be(crc32(td.data(), td.size(), 0));
            std::fwrite(crc.data(), 1, 4, f);
        };
        const uint8_t sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
        std::fwrite(sig, 1, 8, f);
        std::vector<uint8_t> ihdr = be(w);
        const auto hb = be(h);
        ihdr.insert(ihdr.end(), hb.begin(), hb.end());
        ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
        chunk("IHDR", ihdr);
        chunk("IDAT", z);
        chunk("IEND", {});
        return std::fclose(f) == 0;
    }

    double psnr(double sumSquares, double samples)
    {
        if (samples <= 0)
            return 0.0;
        const double mse = sumSquares / samples;
        return mse > 0 ? 10.0 * std::log10(255.0 * 255.0 / mse) : 99.0;
    }

    void usage()
    {
        std::fprintf(stderr, "usage: render_proto <f.gsr> <out prefix> [--from N] [--to N] [--scale N] [--backend vulkan|d3d12] "
                             "[--gpu NAME] [--debug] [--batches FIRST-LAST] [--textures DIR] [--fixed] [--no-blend-floor] [--sw-rounding] "
                             "[--vu1 <f.v1t> --runs <runs.txt> [--vu1-snap|--vu1-float]]\n");
    }
}

int main(int argc, char **argv)
{
    if (argc < 3)
    {
        usage();
        return 2;
    }
    const char *recordingPath = argv[1];
    const std::string prefix = argv[2];
    size_t from = 1, to = 2;
    uint32_t scale = 1;
    std::string backend = "vulkan";
    DeviceOptions options;
    size_t onlyFirst = 0, onlyLast = SIZE_MAX;
    bool blendFloor = true, exact = true, swRounding = false;
    const char *vu1Path = nullptr, *runsPath = nullptr;
    int vu1Snap = -1; // -1: at 1x only
    std::string textureDir;
    for (int i = 3; i < argc; ++i)
    {
        const std::string a = argv[i];
        const bool hasValue = i + 1 < argc;
        if (a == "--from" && hasValue)
            from = std::strtoul(argv[++i], nullptr, 0);
        else if (a == "--to" && hasValue)
            to = std::strtoul(argv[++i], nullptr, 0);
        else if (a == "--scale" && hasValue)
            scale = std::clamp<uint32_t>(static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 0)), 1u, 8u);
        else if (a == "--backend" && hasValue)
            backend = argv[++i];
        else if (a == "--gpu" && hasValue)
            options.adapter = argv[++i];
        else if (a == "--debug")
            options.debug = true;
        else if (a == "--batches" && hasValue)
        {
            char *end = nullptr;
            onlyFirst = std::strtoull(argv[++i], &end, 0);
            onlyLast = (end && *end == '-') ? std::strtoull(end + 1, nullptr, 0) : onlyFirst;
        }
        else if (a == "--textures" && hasValue)
            textureDir = argv[++i];
        else if (a == "--no-blend-floor")
            blendFloor = false;
        else if (a == "--fixed")
            exact = false;
        else if (a == "--sw-rounding")
            swRounding = true;
        else if (a == "--vu1" && hasValue)
            vu1Path = argv[++i];
        else if (a == "--runs" && hasValue)
            runsPath = argv[++i];
        else if (a == "--vu1-snap")
            vu1Snap = 1;
        else if (a == "--vu1-float")
            vu1Snap = 0;
        else
        {
            usage();
            return 2;
        }
    }

    std::vector<Record> records;
    std::string error;
    if (!load(recordingPath, records, error))
    {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    std::vector<size_t> checkpoints;
    for (size_t i = 0; i < records.size(); ++i)
        if (isCheckpoint(records[i].op))
            checkpoints.push_back(i);
    if (from >= checkpoints.size() || to >= checkpoints.size() || from >= to)
    {
        std::fprintf(stderr, "the recording has %zu checkpoints (0-%zu); --from must be before --to\n", checkpoints.size(),
                     checkpoints.empty() ? 0 : checkpoints.size() - 1);
        return 1;
    }
    const size_t first = checkpoints[from] + 1, last = checkpoints[to];

    std::vector<std::vector<uint8_t>> vuMemory;
    std::vector<Vu1Run> vu1Runs;
    if ((vu1Path != nullptr) != (runsPath != nullptr))
    {
        std::fprintf(stderr, "--vu1 and --runs go together\n");
        return 2;
    }
    if (vu1Path && (!loadVuTrace(vu1Path, vuMemory, error) || !loadRuns(runsPath, vu1Runs, error)))
    {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }

    GSMemory memory, reference, start;
    if (!readCheckpoint(records[checkpoints[from]], memory, error) || !readCheckpoint(records[checkpoints[to]], reference, error) ||
        !readCheckpoint(records[checkpoints[from]], start, error))
    {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }

    // The target: the frame buffer of the first draw, as wide as its scissor (and FBW) allow.
    const GSPrimitiveBatch *firstBatch = nullptr;
    size_t batchIndex = 0, firstBatchIndex = 0;
    for (size_t i = 0; i < first; ++i)
        batchIndex += records[i].op == OpSubmit;
    for (size_t i = first; i < last && !firstBatch; ++i)
        if (records[i].op == OpSubmit)
        {
            if (records[i].payload.size() != sizeof(GSPrimitiveBatch))
            {
                std::fprintf(stderr, "batch records of %zu bytes, this build's GSPrimitiveBatch has %zu\n", records[i].payload.size(),
                             sizeof(GSPrimitiveBatch));
                return 1;
            }
            firstBatch = reinterpret_cast<const GSPrimitiveBatch *>(records[i].payload.data());
            firstBatchIndex = batchIndex;
        }
    if (!firstBatch)
    {
        std::fprintf(stderr, "no primitives between checkpoints %zu and %zu\n", from, to);
        return 1;
    }
    GSPrimitiveBatch head;
    std::memcpy(&head, firstBatch, sizeof(head));
    const GSContext &ctx = head.state.context;
    const uint32_t fbw = std::max<uint32_t>(ctx.frame.fbw, 1u);
    // The frame's size: the scissor most batches to this frame buffer use (a clear may cover the whole buffer).
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> scissors;
    for (size_t i = first; i < last; ++i)
        if (records[i].op == OpSubmit && records[i].payload.size() == sizeof(GSPrimitiveBatch))
        {
            GSPrimitiveBatch b;
            std::memcpy(&b, records[i].payload.data(), sizeof(b));
            if (b.state.context.frame.fbp == ctx.frame.fbp)
                ++scissors[{b.state.context.scissor.x1 + 1u, b.state.context.scissor.y1 + 1u}];
        }
    std::pair<uint32_t, uint32_t> common{ctx.scissor.x1 + 1u, ctx.scissor.y1 + 1u};
    uint32_t commonCount = 0;
    for (const auto &[size, count] : scissors)
        if (count > commonCount)
        {
            common = size;
            commonCount = count;
        }
    const uint32_t width = std::min<uint32_t>(common.first, fbw * 64u), height = common.second;

    std::unique_ptr<Device> device;
    if (backend == "vulkan")
        device = createVulkanDevice(options, error);
#ifdef _WIN32
    else if (backend == "d3d12")
        device = createD3D12Device(options, error);
#endif
    else
    {
        std::fprintf(stderr, "backend %s not built\n", backend.c_str());
        return 2;
    }
    if (!device)
    {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    std::printf("%s\n", device->description().c_str());

    GSRenderer renderer(*device, memory, scale);
    renderer.setBlendFloor(blendFloor);
    renderer.setExact(exact);
    renderer.setSoftwareRounding(swRounding);
    if (const char *mirror = std::getenv("PS2X_NATIVE_GPU_MEMORY"))
        renderer.setGpuMemory(*mirror != '0');
    uint32_t textureFiles = 0;
    if (!textureDir.empty())
        renderer.onTextureDecoded = [&](const GSDrawState &st, const std::vector<uint32_t> &texels, uint32_t w, uint32_t h)
        {
            const GSTex0Reg &t = st.context.tex0;
            char name[160];
            std::snprintf(name, sizeof(name), "/%03u_tbp%04x_psm%u_%ux%u_cbp%04x_csa%u.png", textureFiles++, t.tbp0, t.psm, w, h, t.cbp, t.csa);
            writePng(textureDir + name, texels, w, h);
        };
    const auto t0 = std::chrono::steady_clock::now();
    if (!renderer.begin(ctx.frame, ctx.zbuf, width, height))
    {
        std::fprintf(stderr, "%s\n", renderer.error().c_str());
        return 1;
    }
    uint32_t loadCluts = 0, batches = 0, transfers = 0, clears = 0;
    const uint32_t notEmulated = 0; // JSON field kept: the renderer keeps its targets coherent with every memory write
    size_t nextRun = 0;
    uint32_t passesDrawn = 0; // of the current level B run: bit 0 first pass, bit 1 second
    const bool snap = vu1Snap < 0 ? scale == 1 : vu1Snap == 1;
    for (size_t i = first; i < last; ++i)
    {
        const Record &r = records[i];
        switch (r.op)
        {
        case OpSubmit:
        {
            const size_t index = firstBatchIndex + batches++;
            if (index < onlyFirst || index > onlyLast)
                break;
            GSPrimitiveBatch b;
            std::memcpy(&b, r.payload.data(), sizeof(b));
            // Level B: a listed run's first primitive stands for the run, drawn from its VU memory; the rest are skipped.
            // A two-pass run (kind 2) is drawn at the first primitive of each pass (GS context), so that each pass's
            // texture is decoded with the CLUT buffer of its own time.
            while (nextRun < vu1Runs.size() && vu1Runs[nextRun].last < index)
            {
                ++nextRun;
                passesDrawn = 0;
            }
            if (nextRun < vu1Runs.size() && vu1Runs[nextRun].first <= index)
            {
                const Vu1Run &run = vu1Runs[nextRun];
                const uint32_t pass = run.kind == 2 && b.state.prim.ctxt ? 1u : 0u;
                if (run.record < vuMemory.size() && !(passesDrawn & (1u << pass)) && (run.kind == 2 || index == run.first))
                {
                    renderer.submitVu1(vuMemory[run.record].data(), run.top, run.itop, run.kind, b, snap, pass == 1u);
                    passesDrawn |= 1u << pass;
                }
                break;
            }
            renderer.submit(b);
            break;
        }
        case OpTextureFlush:
            renderer.textureFlush();
            break;
        case OpLoadClut:
            if (r.payload.size() == sizeof(LoadClutArgs))
            {
                LoadClutArgs args;
                std::memcpy(&args, r.payload.data(), sizeof(args));
                renderer.loadClut(args.tex0, args.texclut);
                ++loadCluts;
            }
            break;
        case OpBeginTransfer:
            if (r.payload.size() == sizeof(GSTransferCommand))
            {
                GSTransferCommand command;
                std::memcpy(&command, r.payload.data(), sizeof(command));
                renderer.beginTransfer(command); // into a target's pages: it goes, made again from GS memory
                ++transfers;
            }
            break;
        case OpUpload:
            renderer.upload(r.payload.data(), r.payload.size());
            break;
        case OpClear:
            if (r.payload.size() == sizeof(ClearArgs))
            {
                ClearArgs args;
                std::memcpy(&args, r.payload.data(), sizeof(args));
                if (args.result)
                {
                    renderer.clear(args.context, args.rgba);
                    ++clears;
                }
            }
            break;
        case OpWriteVram:
            if (r.payload.size() == sizeof(WriteVramArgs))
            {
                WriteVramArgs args;
                std::memcpy(&args, r.payload.data(), sizeof(args));
                renderer.writeVram(static_cast<uint8_t>(args.psm), args.base, args.bw, args.x, args.y, args.value);
            }
            break;
        default:
            break;
        }
    }
    std::vector<uint32_t> native;
    std::vector<float> nativeZ;
    // The time includes the GPU work: Vulkan submits it with the first read-back (render_device.h).
    const bool drawn = renderer.end() && renderer.readColor(native);
    const double renderMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (!drawn || !renderer.readDepth(nativeZ))
    {
        std::fprintf(stderr, "%s\n", renderer.error().c_str());
        return 1;
    }

    // Comparison at 1x: the native image box-filtered, against the GS's frame buffer at --to. "Changed" pixels are
    // those the GS changed between the checkpoints. Z: the native sample at the GS pixel's own position.
    const uint32_t W = renderer.width();
    const uint32_t fbBlock = ctx.frame.fbp << 5, zBlock = ctx.zbuf.zbp << 5;
    const size_t pixels = static_cast<size_t>(width) * height;
    std::vector<uint32_t> gs(pixels), down(pixels), diff(pixels), before(pixels);
    double sq = 0, sqChanged = 0, sumAbs = 0;
    uint64_t changed = 0, over8 = 0, over32 = 0, zEqual = 0, zOff1 = 0, zWritten = 0, zWrittenEqual = 0;
    double zMaxDiff = 0;
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x)
        {
            const size_t i = static_cast<size_t>(y) * width + x;
            const uint32_t g = reference.read(GS_PSM_CT32, fbBlock, fbw, x, y);
            const uint32_t s = start.read(GS_PSM_CT32, fbBlock, fbw, x, y);
            gs[i] = g;
            before[i] = s;
            uint32_t acc[3] = {0, 0, 0};
            for (uint32_t sy = 0; sy < scale; ++sy)
                for (uint32_t sx = 0; sx < scale; ++sx)
                {
                    const uint32_t n = native[static_cast<size_t>(y * scale + sy) * W + x * scale + sx];
                    for (int k = 0; k < 3; ++k)
                        acc[k] += (n >> (8 * k)) & 0xFF;
                }
            const bool pixelChanged = (g & 0xFFFFFFu) != (s & 0xFFFFFFu);
            changed += pixelChanged;
            uint32_t maxd = 0, dpx = 0;
            for (int k = 0; k < 3; ++k)
            {
                const uint32_t nv = (acc[k] + scale * scale / 2) / (scale * scale), gv = (g >> (8 * k)) & 0xFF;
                const uint32_t d = nv > gv ? nv - gv : gv - nv;
                maxd = std::max(maxd, d);
                sumAbs += d;
                sq += double(d) * d;
                if (pixelChanged)
                    sqChanged += double(d) * d;
                dpx |= nv << (8 * k);
            }
            down[i] = dpx;
            over8 += maxd > 8;
            over32 += maxd > 32;
            const uint32_t v = std::min<uint32_t>(255u, maxd * 4u);
            diff[i] = v | (v << 8) | (v << 16);

            const double zg = reference.read(ctx.zbuf.psm, zBlock, fbw, x, y);
            const double zs = start.read(ctx.zbuf.psm, zBlock, fbw, x, y);
            const double zn = std::floor(nativeZ[static_cast<size_t>(y * scale + scale / 2) * W + x * scale + scale / 2] + 0.5);
            const double dz = std::fabs(zn - zg);
            zEqual += dz == 0;
            zOff1 += dz <= 1;
            zMaxDiff = std::max(zMaxDiff, dz);
            if (zg != zs)
            {
                ++zWritten;
                zWrittenEqual += dz == 0;
            }
        }
    const double samples = double(pixels) * 3.0;
    const GSRenderer::Stats &st = renderer.stats();
    const double framePsnr = psnr(sq, samples), changedPsnr = psnr(sqChanged, double(changed) * 3.0);

    std::printf("batches %zu-%zu (%u), %u triangles in %u draws, %u textures (%u cache hits), %u CLUT loads, %u transfers, "
                "%u clears, %u target reads, %u other-target, %u unsupported, targets %u made / %u dropped\n",
                firstBatchIndex, firstBatchIndex + batches - 1, batches, st.triangles, st.draws, st.textures, st.textureHits, loadCluts,
                transfers, clears, st.targetReads, st.otherTarget, st.unsupported, st.targetsCreated, st.targetsDropped);
    if (renderer.gpuMemory())
        std::printf("GPU memory: %u uploads (%u pages), %u target stores, %u GPU decodes, fetches %u textures / %u writes / %u reads "
                    "(%u pages), %u conflicts\n",
                    st.mirrorUploads, st.mirrorUploadPages, st.mirrorStores, st.gpuDecodes, st.fetches[GSRenderer::FetchTexture],
                    st.fetches[GSRenderer::FetchWrite], st.fetches[GSRenderer::FetchRead], st.fetchPages, st.mirrorConflicts);
    for (int k = 0; k < GSRenderer::InexactCount; ++k)
        if (st.inexact[k])
            std::printf("  inexact: %s in %u draws\n", GSRenderer::inexactName(k), st.inexact[k]);
    if (vu1Path)
        std::printf("level B: %u VU1 runs (%u triangles) drawn from VU memory%s, %u triangles through level A\n", st.vu1Runs,
                    st.vu1Triangles, snap ? " (snapped to 1/16 pixel)" : " (float positions)", st.triangles);
    const char *mode = renderer.exact() ? (swRounding ? "exact, software-GS rounding" : "exact")
                                        : (swRounding ? "fixed-function, software-GS rounding" : "fixed-function");
    const DeviceCounters dc = device->counters();
    std::printf("frame %ux%u at %ux (%ux%u), %s mode%s, %.0f ms (%llu GPU round trips, %llu ms waiting)\n", width, height, scale, W,
                renderer.height(), mode, exact && !renderer.exact() ? " (no interlock/ROVs on this GPU)" : "", renderMs,
                static_cast<unsigned long long>(dc.waits), static_cast<unsigned long long>(dc.waitMicros / 1000u));
    std::printf("vs GS frame buffer: PSNR %.2f dB (frame), %.2f dB over the %llu pixels the GS changed; mean |diff| %.3f; "
                "pixels off by >8: %.3f%%, >32: %.3f%%\n",
                framePsnr, changedPsnr, static_cast<unsigned long long>(changed), sumAbs / samples, 100.0 * over8 / pixels,
                100.0 * over32 / pixels);
    std::printf("Z vs GS Z buffer: %.3f%% equal, %.3f%% within 1, largest difference %.0f; of the %llu Z values the GS wrote, "
                "%.3f%% equal\n",
                100.0 * zEqual / pixels, 100.0 * zOff1 / pixels, zMaxDiff, static_cast<unsigned long long>(zWritten),
                zWritten ? 100.0 * zWrittenEqual / zWritten : 100.0);

    bool ok = writePng(prefix + "_native.png", native, W, renderer.height());
    ok &= writePng(prefix + "_native1x.png", down, width, height);
    ok &= writePng(prefix + "_gs.png", gs, width, height);
    ok &= writePng(prefix + "_start.png", before, width, height);
    ok &= writePng(prefix + "_diff.png", diff, width, height);
    if (FILE *f = std::fopen((prefix + ".json").c_str(), "w"))
    {
        std::string desc = device->description();
        std::replace(desc.begin(), desc.end(), '"', '\'');
        std::fprintf(f,
                     "{\n  \"device\": \"%s\",\n  \"backend\": \"%s\",\n  \"mode\": \"%s\",\n  \"scale\": %u,\n  \"width\": %u,\n  \"height\": %u,\n"
                     "  \"batches\": %u,\n  \"first_batch\": %zu,\n  \"triangles\": %u,\n  \"draws\": %u,\n  \"textures\": %u,\n"
                     "  \"clut_loads\": %u,\n  \"other_target\": %u,\n  \"unsupported\": %u,\n  \"not_emulated\": %u,\n"
                     "  \"render_ms\": %.1f,\n  \"psnr\": %.3f,\n  \"psnr_changed\": %.3f,\n  \"changed_pixels\": %llu,\n"
                     "  \"mean_abs\": %.4f,\n  \"over8_pct\": %.4f,\n  \"over32_pct\": %.4f,\n  \"z_equal_pct\": %.4f,\n"
                     "  \"z_within1_pct\": %.4f,\n  \"z_max_diff\": %.0f,\n  \"z_written\": %llu,\n  \"z_written_equal_pct\": %.4f,\n"
                     "  \"level_b_runs\": %u,\n  \"level_b_triangles\": %u,\n  \"inexact\": {",
                     desc.c_str(), backend.c_str(), mode, scale, width, height, batches, firstBatchIndex, st.triangles, st.draws, st.textures,
                     loadCluts, st.otherTarget, st.unsupported, notEmulated, renderMs, framePsnr, changedPsnr,
                     static_cast<unsigned long long>(changed), sumAbs / samples, 100.0 * over8 / pixels, 100.0 * over32 / pixels,
                     100.0 * zEqual / pixels, 100.0 * zOff1 / pixels, zMaxDiff, static_cast<unsigned long long>(zWritten),
                     zWritten ? 100.0 * zWrittenEqual / zWritten : 100.0, st.vu1Runs, st.vu1Triangles);
        bool firstEntry = true;
        for (int k = 0; k < GSRenderer::InexactCount; ++k)
            if (st.inexact[k])
            {
                std::fprintf(f, "%s\"%s\": %u", firstEntry ? "" : ", ", GSRenderer::inexactName(k), st.inexact[k]);
                firstEntry = false;
            }
        std::fprintf(f, "}\n}\n");
        ok &= std::fclose(f) == 0;
    }
    else
        ok = false;
    if (!ok)
    {
        std::fprintf(stderr, "cannot write %s_*.png / .json\n", prefix.c_str());
        return 1;
    }
    return 0;
}
