#include "bgm_player.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_save_state.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>

void sub_003385E0_0x3385e0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

// The game's Sound Test (title menu) takes its list from a table in the main program: categories {name, entries} up to 0,
// entries {id, name, loops, length in 1/60 s} up to id -1. It plays with sub_003374A0(id, channel, level, fade), which
// handles both kinds of track (ADX stream, sequence) and stops the one before; id -1 stops. sub_002D2E90 ends a sequence
// without its fade, as the game does with every stop.
//
// The requests are made here in place of one frame of the game's music driver (sub_003385E0, called once a frame in every
// mode), one a frame: the game's own code runs them, at a place where it runs music code anyway. The map's track and its
// level are kept at the first play() and asked for again by leave(); the track then starts from its beginning, as it does
// after a battle. If the game itself asks for other music in between, its choice stands and nothing is brought back.
namespace toa::bgm_player
{
namespace
{
    constexpr uint32_t kDriver = TOA_A(0x3385E0u);
    constexpr uint32_t kRequest = TOA_A(0x3374A0u);
    constexpr uint32_t kEndSequence = TOA_A(0x2D2E90u);
    constexpr uint32_t kCategories = TOA_A(0x567940u);
    constexpr uint32_t kPlaying = TOA_A(0x5D68E0u); // s16: id on the main music channel, -1 = none
    constexpr uint32_t kLevel = TOA_A(0x5D68D8u);   // u8: level of the last request, 0x7F = full
    constexpr uint32_t kMaxCategories = 16u, kMaxTracks = 256u;
    constexpr int kNone = -1;
    constexpr uint32_t kFullLevel = 0x7Fu;
    constexpr double kLongestFrame = 0.1; // seconds; a longer gap is a pause (settings panel, load), not music

    struct Session
    {
        bool open = false;    // the map's music is replaced, or about to be
        bool leaving = false; // leave() was called, its requests are not all made yet
        int mapTrack = kNone;
        uint32_t mapLevel = kFullLevel;
        int id = kNone; // chosen track; kNone: stopped
        bool playing = false, failed = false;
        double elapsed = 0.0;
    };
    struct Request
    {
        uint32_t function = 0u;
        int id = kNone;
        uint32_t level = 0u;
    };

    uint8_t *g_ram = nullptr;
    bool g_bound = false, g_trace = false;
    std::vector<Track> g_tracks;
    std::vector<uint8_t> g_loops; // beside g_tracks
    Session g_session;
    std::array<Request, 4> g_requests{};
    size_t g_requestAt = 0u, g_requestEnd = 0u;
    uint32_t g_loads = 0u;
    std::optional<Session> g_loaded; // from the save state that was just loaded
    std::chrono::steady_clock::time_point g_lastFrame;

    uint32_t rd32(uint32_t address)
    {
        uint32_t v = 0u;
        std::memcpy(&v, g_ram + (address & (PS2_RAM_SIZE - 1u) & ~3u), 4u);
        return v;
    }
    bool inRam(uint32_t address) { return address >= (1u << 20) && address < PS2_RAM_SIZE - 64u; }
    int playingId()
    {
        int16_t v = 0;
        std::memcpy(&v, g_ram + kPlaying, 2u);
        return v;
    }

    bool pending() { return g_requestAt != g_requestEnd; }
    void clearRequests() { g_requestAt = g_requestEnd = 0u; }
    void ask(uint32_t function, int id = kNone, uint32_t level = 0u)
    {
        if (g_requestEnd < g_requests.size())
            g_requests[g_requestEnd++] = {function, id, level};
    }
    void askStop()
    {
        ask(kRequest, kNone, kFullLevel);
        ask(kEndSequence);
    }

    // A loaded save state brings its own music. The state knows what this module had replaced when it was made.
    void sync()
    {
        const uint32_t loads = ps2x::savestate::loadCount();
        if (loads == g_loads)
            return;
        g_loads = loads;
        clearRequests();
        g_session = g_loaded.value_or(Session{});
        g_loaded.reset();
        if (g_session.leaving) // made between leave() and its requests
        {
            g_session.leaving = false;
            leave();
        }
    }
    void saveState(ps2x::state::Writer &out)
    {
        if (!g_session.open)
            return;
        const int32_t words[6] = {1, g_session.mapTrack, static_cast<int32_t>(g_session.mapLevel), g_session.id,
                                  (g_session.playing ? 1 : 0) | (g_session.leaving ? 2 : 0), static_cast<int32_t>(g_session.elapsed)};
        out.raw(words, sizeof words);
    }
    void loadState(ps2x::state::Reader &in)
    {
        int32_t words[6] = {};
        g_loaded.reset();
        if (in.remaining() < sizeof words)
            return;
        in.raw(words, sizeof words);
        if (words[0] != 1)
            return;
        Session s;
        s.open = true;
        s.mapTrack = words[1];
        s.mapLevel = static_cast<uint32_t>(words[2]) & 0x7Fu;
        s.id = words[3];
        s.playing = (words[4] & 1) != 0;
        s.leaving = (words[4] & 2) != 0;
        s.elapsed = std::max(0, words[5]);
        g_loaded = s;
    }

    size_t indexOf(int id)
    {
        const auto &list = tracks();
        return static_cast<size_t>(std::find_if(list.begin(), list.end(), [id](const Track &t) { return t.id == id; }) - list.begin());
    }

    void follow()
    {
        const auto at = std::chrono::steady_clock::now();
        const double step = std::chrono::duration<double>(at - g_lastFrame).count();
        g_lastFrame = at;
        if (!g_session.open)
            return;
        if (g_session.leaving)
        {
            g_session = Session{};
            return;
        }
        const int id = playingId();
        if (id != g_session.id && id != kNone) // the game asked for other music
        {
            g_session = Session{};
            return;
        }
        if (!g_session.playing)
            return;
        if (id == kNone)
        {
            g_session.playing = false;
            g_session.failed = g_session.elapsed == 0.0;
            return;
        }
        g_session.elapsed += std::min(step, kLongestFrame);
        const size_t i = indexOf(g_session.id);
        if (i < g_tracks.size() && g_loops[i] == 0u && g_session.elapsed >= g_tracks[i].seconds + 1.0)
            g_session.playing = false;
    }

    void driver(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc != kDriver) // the rest of a call that waited
        {
            sub_003385E0_0x3385e0(rdram, ctx, runtime);
            return;
        }
        sync();
        if (g_trace)
        {
            static uint32_t s_frames = 0u;
            static int s_last = -2;
            const int id = playingId();
            if (++s_frames % 300u == 0u || id != s_last)
                std::fprintf(stderr, "[bgm] frame %u: game track %d, page %d, chosen %d, second %.0f, map track %d\n", s_frames, id,
                             g_session.open ? 1 : 0, g_session.id, g_session.elapsed, g_session.mapTrack);
            s_last = id;
        }
        if (!pending())
        {
            follow();
            sub_003385E0_0x3385e0(rdram, ctx, runtime);
            return;
        }
        g_lastFrame = std::chrono::steady_clock::now();
        const Request r = g_requests[g_requestAt++];
        if (!pending())
            clearRequests();
        if (g_trace)
            std::fprintf(stderr, "[bgm] request %x id %d level %u\n", r.function, r.id, r.level);
        SET_GPR_U64(ctx, 4, static_cast<uint64_t>(static_cast<int64_t>(r.id)));
        SET_GPR_U64(ctx, 5, uint64_t{0u}); // main music channel
        SET_GPR_U64(ctx, 6, static_cast<uint64_t>(r.level));
        SET_GPR_U64(ctx, 7, uint64_t{0u}); // no fade
        ctx->pc = r.function; // a jump, as the game's own callers do it: a hook on the function sees it, $ra is the driver's caller
    }
}

void install(PS2Runtime &runtime)
{
    g_ram = runtime.memory().getRDRAM();
    g_loads = ps2x::savestate::loadCount();
    const char *trace = std::getenv("PS2X_BGM_TRACE");
    g_trace = trace != nullptr && std::strcmp(trace, "1") == 0;
    g_bound = runtime.hasFunction(kRequest) && runtime.hasFunction(kEndSequence) && runtime.hasFunction(kDriver) &&
              runtime.replaceFunction(kDriver, &driver);
    if (g_bound)
        ps2x::savestate::registerExtension("bgm_player", &saveState, &loadState);
    else
        std::fprintf(stderr, "[bgm] the game's music driver was not found; the Extras page has no music\n");
}

const std::vector<Track> &tracks()
{
    if (!g_tracks.empty() || !g_bound)
        return g_tracks;
    std::vector<Track> list;
    std::vector<uint8_t> loops;
    for (uint32_t c = 0u; c < kMaxCategories; ++c)
    {
        const uint32_t name = rd32(kCategories + c * 8u), entries = rd32(kCategories + c * 8u + 4u);
        if (name == 0u)
            break;
        if (!inRam(name) || !inRam(entries))
            return g_tracks; // not the table (the game is not in memory yet)
        for (uint32_t e = entries; inRam(e) && rd32(e) != 0xFFFFFFFFu; e += 16u)
        {
            const uint32_t id = rd32(e), text = rd32(e + 4u);
            if (id > 0xFFu || !inRam(text) || list.size() >= kMaxTracks)
                return g_tracks;
            list.push_back({static_cast<int>(id), text, rd32(e + 12u) / 60u, static_cast<int>(c)});
            loops.push_back(rd32(e + 8u) != 0u ? 1u : 0u);
        }
    }
    g_tracks = std::move(list);
    g_loops = std::move(loops);
    return g_tracks;
}

bool play(int id)
{
    if (!g_bound || indexOf(id) >= g_tracks.size())
        return false;
    sync();
    clearRequests();
    if (!g_session.open)
    {
        g_session.mapTrack = playingId();
        g_session.mapLevel = g_ram[kLevel] & 0x7Fu;
    }
    g_session.open = true;
    g_session.leaving = false;
    g_session.id = id;
    g_session.playing = true;
    g_session.failed = false;
    g_session.elapsed = 0.0;
    if (playingId() == id) // the game ignores a request for the track that plays: from the beginning, as for any other
        askStop();
    ask(kRequest, id, kFullLevel);
    return true;
}

void stop()
{
    sync();
    if (!g_session.open || g_session.leaving)
        return;
    clearRequests();
    g_session.id = kNone;
    g_session.playing = g_session.failed = false;
    g_session.elapsed = 0.0;
    askStop();
}

Now now()
{
    if (!g_bound)
        return {};
    sync();
    Now n;
    if (!g_session.open || g_session.leaving || g_session.id == kNone)
        return n;
    n.id = g_session.id;
    n.playing = g_session.playing;
    n.failed = g_session.failed;
    const size_t i = indexOf(n.id);
    const double length = i < g_tracks.size() ? g_tracks[i].seconds : 0.0;
    const bool loops = i < g_tracks.size() && g_loops[i] != 0u;
    n.second = static_cast<uint32_t>(length <= 0.0 ? g_session.elapsed : loops ? std::fmod(g_session.elapsed, length) : std::min(g_session.elapsed, length));
    return n;
}

void leave()
{
    if (!g_bound)
        return;
    sync();
    if (!g_session.open || g_session.leaving)
        return;
    clearRequests();
    g_session.leaving = true;
    if (g_session.mapTrack == kNone)
    {
        askStop();
        return;
    }
    // The map's own track was chosen here and still plays, at full level: the game would ignore the request but keep its
    // level's number. Only a new start brings the level back.
    if (playingId() == g_session.mapTrack && (g_ram[kLevel] & 0x7Fu) != g_session.mapLevel)
        askStop();
    ask(kRequest, g_session.mapTrack, g_session.mapLevel);
}
}
