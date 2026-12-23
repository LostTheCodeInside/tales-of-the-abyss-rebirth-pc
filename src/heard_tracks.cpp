#include "heard_tracks.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "ps2x/iop/toasave.h"

#include <atomic>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <future>
#include <system_error>
#include <vector>

void sub_003374A0_0x3374a0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

namespace toa::heard_tracks
{
namespace
{
    // sub_003374A0(id, channel, volume, fade): every start of a piece of music, ADX file or sequence; -1 stops.
    constexpr uint32_t kStart = TOA_A(0x3374A0u);
    constexpr uint32_t kFileId = TOA_A(0x5D68CCu), kSequenceId = TOA_A(0x5D68D0u); // what plays, 16 bits, -1: nothing
    constexpr uint32_t kCleared = TOA_A(0x615670u); // from the system data; != 0: the Sound Test is in the menu
    constexpr int kTwin = 51, kTwinOf = 4;          // the same sequence under a second number; the list has only the first
#ifdef TOA_REGION_JP
    constexpr std::string_view kHead = "toa heard tracks 1 SLPS-25586\n";
    constexpr const char *kFile = "heard-tracks-SLPS-25586.txt";
#else
    constexpr std::string_view kHead = "toa heard tracks 1 SLUS-21386\n";
    constexpr const char *kFile = "heard-tracks-SLUS-21386.txt";
#endif
    constexpr size_t kMaxBytes = 4096u;

    uint8_t *g_ram = nullptr; // null: not installed
    std::filesystem::path g_path;
    bool (*g_ignore)() = nullptr;
    Ids g_heard; // EE thread after install
    bool g_readOnly = false; // the file is there but could not be read (locked, no access): it is not written in this run
    std::future<void> g_writing; // the last write; one at a time

    int16_t half(uint32_t a)
    {
        int16_t v = 0;
        std::memcpy(&v, g_ram + (a & (PS2_RAM_SIZE - 1u) & ~1u), 2u);
        return v;
    }

    uint32_t checksum(std::string_view text)
    {
        uint32_t h = 0x811C9DC5u;
        for (const char c : text)
            h = (h ^ static_cast<uint8_t>(c)) * 16777619u; // FNV-1a
        return h;
    }

    void load()
    {
        g_readOnly = false;
        std::error_code ec;
        const auto kind = std::filesystem::status(g_path, ec).type();
        if (kind == std::filesystem::file_type::not_found)
            return; // the first start
        const auto size = std::filesystem::file_size(g_path, ec);
        bool read = !ec;
        std::string text;
        if (read && size <= kMaxBytes)
        {
            text.resize(static_cast<size_t>(size));
            std::ifstream in(g_path, std::ios::binary);
            in.read(text.data(), static_cast<std::streamsize>(text.size()));
            read = in.good();
        }
        if (!read)
        {
            g_readOnly = true;
            std::fprintf(stderr, "[extras] the list of heard tracks could not be read: it is left as it is, new tracks count for this run only\n");
        }
        else if (!parse(text, g_heard))
            std::fprintf(stderr, "[extras] the list of heard tracks is damaged: it starts again empty\n");
    }

    // A few hundred bytes, once per new track, on a thread of its own: the write waits for the disk (a power cut leaves the
    // old file or the new one), and the game goes on meanwhile.
    void save()
    {
        if (g_readOnly)
            return;
        const auto failed = [](const char *why) {
            static std::atomic<bool> said{false};
            if (!said.exchange(true))
                std::fprintf(stderr, "[extras] the list of heard tracks could not be written (%s): it is kept for this run only\n", why);
        };
        if (g_writing.valid())
            g_writing.wait();
        const std::string text = format(g_heard);
        try
        {
            g_writing = std::async(std::launch::async, [path = g_path, bytes = std::vector<uint8_t>(text.begin(), text.end()), failed] {
                std::error_code ec;
                std::filesystem::create_directories(path.parent_path(), ec);
                if (std::string why; !ps2x::toasave::writeAtomic(path, bytes, why))
                    failed(why.c_str());
            });
        }
        catch (const std::system_error &)
        {
            failed("no thread");
        }
    }

    void note(int id)
    {
        if (id == kTwin)
            id = kTwinOf;
        if (id < 0 || static_cast<size_t>(id) >= kIds || g_heard[static_cast<size_t>(id)])
            return;
        g_heard.set(static_cast<size_t>(id));
        save();
    }

    void startHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kStart && !g_ignore())
            note(static_cast<int16_t>(GPR_U32(ctx, 4)));
        sub_003374A0_0x3374a0(rdram, ctx, runtime);
    }
}

std::string format(const Ids &ids)
{
    std::string text(kHead);
    for (size_t i = 0u; i < kIds; ++i)
        if (ids[i])
            text += std::to_string(i) + ' ';
    text += '\n';
    char sum[24];
    std::snprintf(sum, sizeof sum, "sum %08x\n", checksum(text));
    return text + sum;
}

bool parse(std::string_view text, Ids &ids)
{
    ids.reset();
    if (text.size() > kMaxBytes || text.substr(0u, kHead.size()) != kHead)
        return false;
    Ids found;
    const char *p = text.data() + kHead.size(), *const end = text.data() + text.size();
    while (p != end && *p != '\n')
    {
        size_t id = kIds;
        const auto [next, error] = std::from_chars(p, end, id);
        if (error != std::errc{} || id >= kIds || next == end || *next != ' ')
            return false;
        found.set(id);
        p = next + 1;
    }
    if (format(found) != text) // the order and the sum too
        return false;
    ids = found;
    return true;
}

bool cleared()
{
    uint32_t v = 0u;
    if (g_ram != nullptr)
        std::memcpy(&v, g_ram + (kCleared & (PS2_RAM_SIZE - 1u)), 4u);
    return v != 0u;
}

bool open(int id)
{
    if (g_ram == nullptr || cleared())
        return true;
    return id >= 0 && static_cast<size_t>(id) < kIds && g_heard[static_cast<size_t>(id)];
}

void noteCurrent()
{
    if (g_ram == nullptr)
        return;
    note(half(kFileId));
    note(half(kSequenceId));
}

bool install(PS2Runtime &runtime, const std::filesystem::path &folder, bool (*ignore)())
{
    if (ignore == nullptr || !runtime.hasFunction(kStart))
        return false;
    g_path = folder / kFile;
    g_ignore = ignore;
    g_heard.reset();
    load();
    if (!runtime.replaceFunction(kStart, &startHandler))
        return false;
    g_ram = runtime.memory().getRDRAM();
    return true;
}
}
