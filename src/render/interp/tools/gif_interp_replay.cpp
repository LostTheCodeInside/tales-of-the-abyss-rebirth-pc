// gif_interp_replay: plays a PS2X_GIF_DUMP file (the raw GIF stream and vsyncs the port sent PCSX2's GS) through
// libpcsx2gs.so, plainly or through the in-between frame module (gif_interp.h), and hashes the image the GS shows at
// every real vsync. M1 of docs/findings/021-high-fps.md: the real image after in-between passes must be the same as
// without them.
//
//   gif_interp_replay <dump> --mode ref|twice|lerp|stats [--passes N] [--lib DIR] [--scale S] [--keep DIR]
//                     [--hashes FILE] [--json FILE] [--bench PRIMS] [--regs FILE]
//
// ref: the stream as it came (tag by tag); twice: each frame held and sent twice (unchanged) before its vsync; lerp:
// the first pass(es) with moved vertices (t = k / (N + 1)); stats: the module only, without the GS (match rate,
// parse and match times). --regs: GIF data sent after the dump's VRAM (gs_state_regs: the registers the save state
// restored before the dump started; PCSX2 resets them with the VRAM). Needs an X display (Xvfb) and Vulkan (lavapipe on the build host).
#include "../gif_interp.h"
#include "pcsx2gs_api.h"

#include <X11/Xlib.h>
#include <dlfcn.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace
{
using Clock = std::chrono::steady_clock;

double ms(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); }

uint64_t fnv(const uint8_t *p, size_t n)
{
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; ++i)
        h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

struct Record
{
    char type;
    std::vector<uint8_t> data;
};

bool readDump(const char *path, std::vector<Record> &out)
{
    std::FILE *f = std::fopen(path, "rb");
    if (!f)
        return false;
    for (;;)
    {
        int type = std::fgetc(f);
        uint32_t size = 0;
        if (type == EOF || std::fread(&size, 4, 1, f) != 1)
            break;
        Record r{static_cast<char>(type), std::vector<uint8_t>(size)};
        if (size && std::fread(r.data.data(), 1, size, f) != size)
            break;
        out.push_back(std::move(r));
    }
    std::fclose(f);
    return true;
}

struct Gs
{
    const Pcsx2GsApi *api = nullptr;
};

class GsSink : public toa::interp::Sink
{
public:
    const Pcsx2GsApi *api = nullptr;
    std::string snapPath;
    std::string keepDir;
    std::vector<uint64_t> hashes; // per real vsync
    uint64_t realCount = 0, betweenCount = 0;
    double gifMs = 0, vsyncMs = 0, betweenGifMs = 0, betweenVsyncMs = 0;
    bool inBetween = false;       // the next Gif calls are part of an in-between pass
    double frameGifMs = 0;        // real passes of shown frames (Pass(false) to the vsync)
    bool inFrame = false;
    std::vector<uint8_t> fifo;

    void Gif(const uint8_t *data, uint32_t qwc) override
    {
        if (!api)
            return;
        const auto t0 = Clock::now();
        api->gif(data, qwc);
        const double d = ms(t0, Clock::now());
        (inBetween ? betweenGifMs : gifMs) += d;
        if (inFrame)
            frameGifMs += d;
    }
    void Pass(bool between) override
    {
        inBetween = between;
        inFrame = !between;
    }
    void VSync(const toa::interp::VSyncRegs &regs, bool between, float t) override
    {
        if (!api)
        {
            (between ? betweenCount : realCount)++;
            return;
        }
        const auto t0 = Clock::now();
        api->vsync(reinterpret_cast<const Pcsx2GsPrivRegs *>(&regs));
        (between ? betweenVsyncMs : vsyncMs) += ms(t0, Clock::now());
        if (between)
        {
            if (!keepDir.empty())
            {
                char name[64];
                std::snprintf(name, sizeof name, "/mid-%05llu-%03d.bmp", static_cast<unsigned long long>(realCount),
                              static_cast<int>(t * 1000.0f + 0.5f));
                api->snapshot((keepDir + name).c_str());
            }
            ++betweenCount;
            return;
        }
        inBetween = false;
        inFrame = false;
        uint64_t h = 0;
        std::string path = snapPath;
        if (!keepDir.empty())
        {
            char name[64];
            std::snprintf(name, sizeof name, "/real-%05llu.bmp", static_cast<unsigned long long>(realCount));
            path = keepDir + name;
        }
        if (api->snapshot(path.c_str()))
        {
            std::FILE *f = std::fopen(path.c_str(), "rb");
            if (f)
            {
                std::vector<uint8_t> bytes;
                uint8_t buf[65536];
                size_t n;
                while ((n = std::fread(buf, 1, sizeof buf, f)) > 0)
                    bytes.insert(bytes.end(), buf, buf + n);
                std::fclose(f);
                h = fnv(bytes.data(), bytes.size());
            }
        }
        hashes.push_back(h);
        ++realCount;
    }
    void Readback(uint32_t qwc) override
    {
        if (!api || qwc == 0u)
            return;
        fifo.resize(static_cast<size_t>(qwc) * 16u);
        api->read_fifo(fifo.data(), qwc);
    }
};

int usage()
{
    std::fprintf(stderr, "usage: gif_interp_replay <dump> --mode ref|twice|lerp|stats [--passes N] [--lib DIR] "
                         "[--scale S] [--keep DIR] [--hashes FILE] [--json FILE] [--bench PRIMS] [--regs FILE]\n");
    return 2;
}
} // namespace

int main(int argc, char **argv)
{
    if (argc < 2)
        return usage();
    const char *dumpPath = argv[1];
    std::string mode = "ref", lib = ".", keep, hashesPath, jsonPath, regsPath;
    uint32_t passes = 1, bench = 0;
    float scale = 1.0f;
    for (int i = 2; i < argc; ++i)
    {
        const std::string a = argv[i];
        const auto next = [&]() -> const char * { return i + 1 < argc ? argv[++i] : nullptr; };
        const char *v = nullptr;
        if (a == "--mode" && (v = next()))
            mode = v;
        else if (a == "--passes" && (v = next()))
            passes = static_cast<uint32_t>(std::atoi(v));
        else if (a == "--lib" && (v = next()))
            lib = v;
        else if (a == "--scale" && (v = next()))
            scale = static_cast<float>(std::atof(v));
        else if (a == "--keep" && (v = next()))
            keep = v;
        else if (a == "--hashes" && (v = next()))
            hashesPath = v;
        else if (a == "--json" && (v = next()))
            jsonPath = v;
        else if (a == "--regs" && (v = next()))
            regsPath = v;
        else if (a == "--bench" && (v = next()))
            bench = static_cast<uint32_t>(std::atoi(v));
        else
            return usage();
    }
    if (mode != "ref" && mode != "raw" && mode != "twice" && mode != "lerp" && mode != "stats")
        return usage();

    std::vector<Record> records;
    if (!readDump(dumpPath, records) || records.empty())
    {
        std::fprintf(stderr, "%s: not readable or empty\n", dumpPath);
        return 1;
    }

    std::vector<uint8_t> regsPacket;
    if (!regsPath.empty())
    {
        std::FILE *f = std::fopen(regsPath.c_str(), "rb");
        uint8_t buffer[4096];
        size_t n;
        while (f && (n = std::fread(buffer, 1, sizeof buffer, f)) > 0)
            regsPacket.insert(regsPacket.end(), buffer, buffer + n);
        if (f)
            std::fclose(f);
        if (regsPacket.empty() || regsPacket.size() % 16u)
        {
            std::fprintf(stderr, "%s: not a GIF packet\n", regsPath.c_str());
            return 1;
        }
    }

    GsSink sink;
    Display *display = nullptr;
    if (mode != "stats")
    {
        const std::string so = lib + "/libpcsx2gs.so";
        void *module = dlopen(so.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!module)
        {
            std::fprintf(stderr, "%s: %s\n", so.c_str(), dlerror());
            return 1;
        }
        const auto getApi = reinterpret_cast<Pcsx2GsGetApiFn>(dlsym(module, "pcsx2gs_get_api"));
        sink.api = getApi ? getApi(PCSX2GS_API_VERSION) : nullptr;
        if (!sink.api)
        {
            std::fprintf(stderr, "%s: no pcsx2gs_get_api version %u\n", so.c_str(), PCSX2GS_API_VERSION);
            return 1;
        }
        display = XOpenDisplay(nullptr);
        if (!display)
        {
            std::fprintf(stderr, "no X display (DISPLAY)\n");
            return 1;
        }
        const Window window = XCreateSimpleWindow(display, DefaultRootWindow(display), 0, 0, 640, 448, 0, 0, 0);
        XMapWindow(display, window);
        XSync(display, False);
        const std::string resources = lib + "/resources";
        const std::string cache = lib + "/shadercache";
        const char *blending = std::getenv("PS2X_PCSX2_BLENDING");
        const char *optionsEnv = std::getenv("GIF_INTERP_OPTIONS");
        const std::string options = optionsEnv ? std::string(optionsEnv) : std::string("fxaa=0;") + (blending ? std::string("blending=") + blending + ";" : "");
        Pcsx2GsOpenParams params{};
        params.hwnd = reinterpret_cast<void *>(static_cast<uintptr_t>(window));
        params.width = 640;
        params.height = 448;
        params.scale = scale;
        params.resources = resources.c_str();
        params.cache = cache.c_str();
        params.vsync = 0;
        params.stretch = 0;
        params.options = options.c_str();
        if (!sink.api->open(&params))
        {
            std::fprintf(stderr, "pcsx2gs open failed\n");
            return 1;
        }
        char snap[64];
        std::snprintf(snap, sizeof snap, "/tmp/gif_interp_replay-%d.bmp", static_cast<int>(getpid()));
        sink.snapPath = snap;
        sink.keepDir = keep;
    }

    toa::interp::Config config;
    config.hold = mode != "ref";
    config.move = mode == "lerp" || mode == "stats";
    if (const char *w = std::getenv("GIF_INTERP_WINDOW"))
        config.window = static_cast<uint32_t>(std::atoi(w));
    toa::interp::Interpolator interp(sink, config);
    std::vector<float> ts;
    for (uint32_t k = 1; k <= passes; ++k)
        ts.push_back(static_cast<float>(k) / static_cast<float>(passes + 1u));
    if (mode == "ref")
        ts.clear();

    if (sink.api && std::getenv("GIF_INTERP_SYNTH"))
    {
        // Debug: a blue clear of the displayed buffer with the dump's first vsync registers (or the test's 480p ones).
        toa::interp::VSyncRegs regs{};
        for (const Record &v : records)
            if (v.type == 'V')
            {
                std::memcpy(&regs, v.data.data() + 8, sizeof regs);
                break;
            }
        const uint32_t fbp = static_cast<uint32_t>(regs.regset1[7] & 0x1FFu);
        std::vector<uint64_t> w;
        const auto ad = [&w](uint8_t reg, uint64_t value) { w.push_back(value); w.push_back(reg); };
        w.push_back(0); w.push_back(0);
        ad(0x4C, fbp | (8ull << 16));
        ad(0x4E, 1ull << 32);
        ad(0x40, 511ull << 16 | 447ull << 48);
        ad(0x18, 0);
        ad(0x47, (1ull << 16) | (1ull << 17));
        ad(0x1A, 1);
        ad(0x00, 6);
        ad(0x01, 0x90u << 16 | 0x30u << 8 | 0x10u | 0x80ull << 24);
        ad(0x05, 0);
        ad(0x05, (512ull << 4) | (448ull << 4 << 16));
        const uint64_t n = (w.size() - 2u) / 2u;
        w[0] = n | (1ull << 15) | (1ull << 60);
        w[1] = 0xE;
        for (int i = 0; i < 3; ++i)
        {
            sink.api->gif(reinterpret_cast<const uint8_t *>(w.data()), static_cast<uint32_t>(w.size() / 2u));
            regs.csr = (i & 1) ? 0x2000u : 0u;
            sink.VSync(regs, false, 1.0f);
        }
        std::fprintf(stderr, "synthetic: fbp %x hashes %016llx %016llx\n", fbp,
                     static_cast<unsigned long long>(sink.hashes[1]), static_cast<unsigned long long>(sink.hashes[2]));
        return 0;
    }

    const auto start = Clock::now();
    size_t vsyncs = 0;
    for (const Record &r : records)
    {
        if (r.type == 'M')
        {
            if (sink.api && !std::getenv("GIF_INTERP_NO_VRAM"))
                sink.api->load_vram(r.data.data(), static_cast<uint32_t>(r.data.size()));
            if (sink.api && std::getenv("GIF_INTERP_PRE_VSYNC"))
                for (const Record &v : records)
                    if (v.type == 'V')
                    {
                        sink.api->vsync(reinterpret_cast<const Pcsx2GsPrivRegs *>(v.data.data() + 8));
                        break;
                    }
            if (!regsPacket.empty())
            {
                const uint32_t qwc = static_cast<uint32_t>(regsPacket.size() / 16u);
                if (mode == "raw")
                    sink.Gif(regsPacket.data(), qwc);
                else
                    interp.Gif(regsPacket.data(), qwc);
            }
        }
        else if (r.type == 'G' && mode == "raw")
            sink.Gif(r.data.data(), static_cast<uint32_t>(r.data.size() / 16u));
        else if (r.type == 'V' && mode == "raw")
        {
            toa::interp::VSyncRegs regs;
            std::memcpy(&regs, r.data.data() + 8, sizeof regs);
            sink.VSync(regs, false, 1.0f);
            ++vsyncs;
        }
        else if (r.type == 'G')
            interp.Gif(r.data.data(), static_cast<uint32_t>(r.data.size() / 16u));
        else if (r.type == 'V' && r.data.size() >= 8u + sizeof(toa::interp::VSyncRegs))
        {
            toa::interp::VSyncRegs regs;
            std::memcpy(&regs, r.data.data() + 8, sizeof regs);
            interp.VSync(regs, ts.data(), static_cast<uint32_t>(ts.size()));
            ++vsyncs;
        }
    }
    interp.Flush();
    const double totalMs = ms(start, Clock::now());

    if (sink.api && std::getenv("GIF_INTERP_VRAM"))
    {
        std::vector<uint8_t> vram(4u << 20);
        vram.resize(sink.api->save_vram(vram.data(), static_cast<uint32_t>(vram.size())));
        if (std::FILE *f = std::fopen(std::getenv("GIF_INTERP_VRAM"), "wb"))
        {
            std::fwrite(vram.data(), 1, vram.size(), f);
            std::fclose(f);
        }
    }
    if (sink.api)
    {
        std::remove(sink.snapPath.c_str());
        sink.api->close();
    }
    if (display)
        XCloseDisplay(display);

    if (!hashesPath.empty())
    {
        std::FILE *f = std::fopen(hashesPath.c_str(), "w");
        if (f)
        {
            for (size_t i = 0; i < sink.hashes.size(); ++i)
                std::fprintf(f, "%zu %016llx\n", i, static_cast<unsigned long long>(sink.hashes[i]));
            std::fclose(f);
        }
    }

    double benchMs = -1.0;
    uint32_t benchMatched = 0;
    if (bench)
        benchMs = interp.BenchMatch(bench, &benchMatched);

    const toa::interp::Totals &tot = interp.Total();
    std::FILE *j = jsonPath.empty() ? stdout : std::fopen(jsonPath.c_str(), "w");
    if (!j)
        j = stdout;
    std::fprintf(j, "{\"mode\": \"%s\", \"passes\": %u, \"vsyncs\": %zu, \"real_vsyncs\": %llu, \"between\": %llu,\n",
                 mode.c_str(), static_cast<unsigned>(ts.size()), vsyncs, static_cast<unsigned long long>(sink.realCount),
                 static_cast<unsigned long long>(sink.betweenCount));
    std::fprintf(j, " \"total_ms\": %.1f, \"parse_ms\": %.2f, \"gif_ms\": %.1f, \"vsync_ms\": %.1f, \"between_gif_ms\": %.1f, "
                    "\"between_vsync_ms\": %.1f, \"frame_gif_ms\": %.1f,\n",
                 totalMs, tot.parseMs, sink.gifMs, sink.vsyncMs, sink.betweenGifMs, sink.betweenVsyncMs, sink.frameGifMs);
    std::fprintf(j, " \"tags\": %llu, \"bytes\": %llu, \"frames\": %llu, \"interpolated\": %llu, \"passthrough\": %llu, "
                    "\"flushes\": %llu, \"readbacks\": %llu,\n",
                 static_cast<unsigned long long>(tot.tags), static_cast<unsigned long long>(tot.bytes),
                 static_cast<unsigned long long>(tot.frames), static_cast<unsigned long long>(tot.interpolated),
                 static_cast<unsigned long long>(tot.passthrough), static_cast<unsigned long long>(tot.flushes),
                 static_cast<unsigned long long>(tot.readbacks));
    if (bench)
        std::fprintf(j, " \"bench_prims\": %u, \"bench_ms\": %.3f, \"bench_matched\": %u,\n", bench, benchMs, benchMatched);
    std::fprintf(j, " \"frame_list\": [\n");
    const auto &frames = interp.Frames();
    for (size_t i = 0; i < frames.size(); ++i)
    {
        const auto &f = frames[i];
        std::fprintf(j, "  {\"i\": %llu, \"bytes\": %u, \"tags\": %u, \"verts\": %u, \"prims\": %u, \"matched\": %u, "
                        "\"area\": %.0f, \"area_matched\": %.0f, \"area_known\": %.0f, \"patched\": %u, \"match_ms\": %.3f, \"patch_ms\": %.3f, "
                        "\"interpolated\": %s, \"cut\": %s, \"why\": \"%s\", \"unknown_reg\": %d}%s\n",
                     static_cast<unsigned long long>(f.index), f.bytes, f.tags, f.vertices, f.prims, f.matched, f.area,
                     f.areaMatched, f.areaKnown, f.patchedWrites, f.matchMs, f.patchMs, f.interpolated ? "true" : "false",
                     f.cut ? "true" : "false", f.why, f.unknownReg, i + 1 < frames.size() ? "," : "");
    }
    std::fprintf(j, " ]}\n");
    if (j != stdout)
        std::fclose(j);
    return 0;
}
