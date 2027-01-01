#include "skit_player.h"

#include "heard_tracks.h"
#include "movie_list.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_save_state.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <iterator>

void sub_0031B0C0_0x31b0c0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // the skit prompt, once per frame
void sub_00336EA0_0x336ea0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // does a sequenced track play?
void sub_00341130_0x341130(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // opens the camp menu
void sub_00340F50_0x340f50(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // opens its page on the quick button
void sub_00340E50_0x340e50(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // opens its Save page (world map)

// SLUS-21386 addresses. The skit table has 538 rows of 0x1C bytes: s16 type at +0 (0 = cut from the game, -1 = end),
// title pointer at +0x14; the row number is the skit's id and its bit in the seen flags (game object +0x258).
// A skit runs in main mode 0xB: 0x5E60D4 holds its id, the mode word's old value goes to +0x3AE, and the main loop
// returns to that mode at the end. The prompt function is where the game starts one itself (the Select button); it
// answers 1 then, and the field ends its frame there, so nothing else can start in it.
//
// What a replay moves in the game's memory, all put back at the first frame with control, before the player can act:
// the mode word's old value, the idle time that offers skits, the counters of the skit conditions (0x317CC0; the first
// field frame may count, because the idle time ran on), the list of offered skits, 0x5E60D4 and script variable 0.
// The field looks at the menu button before the prompt, so opening the camp menu puts them back too. Everything else in
// the save block is left alone.
// A skit's background is the game's copy of the screen. The field asks for a new one at the end of every whole frame
// (0x215F6C, after the prompt), and opening the camp menu gives the copy's video memory away (0x2D87E0). So a replay
// waits until the field has made its copy again; a skit from the Select button always has one.
// A save state made during a replay: after loading it the skit goes on, and these few values stay as the replay left
// them, as after the game's own Skit Theater. Nothing is kept in the state for that.
//
// A movie runs in main mode 5, started by script function 0x2446B0: its number in 0x5D66F0 (-1 while none plays; the movie's
// fades hang on it), its file name at game + 0x358, and the byte 0x5D66EC says that Start may end it. The end (0x2ADF80)
// goes back to the old mode, whose own start brings the picture and the music back.
// - The scripts stop a sequenced track before a movie, and the movie's start pauses streams only (0x336EA0): a replay says
//   "no sequence plays" there, so the game pauses that too, as before a battle (0x337AE0).
// - The scripts lock the player before a movie, so no name of a map or action is up then; in a replay it would stay over the
//   whole movie. It is hidden in the same place; the field shows it again by itself.
// - Never on the world map: the movie's code is loaded over the map's, and the game then makes the map anew while the old one
//   still holds its files open (0x6BE610), which never ends. The game itself starts no movie there either.
namespace toa::skit_player
{
namespace
{
    constexpr uint32_t kRamMask = PS2_RAM_SIZE - 1u;
    constexpr uint32_t kPrompt = TOA_A(0x31B0C0u), kOpenMenu = TOA_A(0x341130u), kOpenQuick = TOA_A(0x340F50u);
    constexpr uint32_t kOpenSave = TOA_A(0x340E50u);
    constexpr uint32_t kGamePtr = TOA_A(0x5D7808u), kFieldPtr = TOA_A(0x5D7AE4u), kVarPtr = TOA_A(0x5F4FC0u);
    constexpr uint32_t kTable = TOA_A(0x53A390u), kManager = TOA_A(0x5E5AF0u), kMenuOpen = TOA_A(0x638A04u);
    // The screen copy (0x2D87F0): its raster at +0x14; the raster's texture cache data has a byte that is set while the copy
    // keeps its place in video memory (0x1BF7A8).
    constexpr uint32_t kScreenCopy = TOA_A(0x5E5960u), kCacheData = TOA_A(0x5D7A28u), kKeptByte = 0x17u;
    constexpr uint32_t kSettle = 3u; // frames with free control and a copy
    constexpr uint32_t kMapId = 0x3C4u, kMapNoCopy = 0x289u; // the one map whose field never asks for a copy (0x215CA4)
    constexpr uint32_t kSystem = TOA_A(0x5D802Cu); // its first word counts the fields, 60 a second, also in menus and battles
    constexpr uint32_t kMapKind = TOA_A(0x5D7D4Cu), kWorldPtr = TOA_A(0x5D9008u);
    constexpr uint32_t kRow = 0x1Cu, kRows = 538u, kTitle = 0x14u;
    constexpr uint32_t kSkitId = 0x5E4u, kPrompts = 0x5ECu, kPromptBytes = 0x88u; // in the manager
    constexpr uint32_t kSeen = 0x258u, kMode = 0x3ACu, kModePrev = 0x3AEu, kSkitsOn = 0x4D60Cu;
    constexpr uint32_t kEventLock = 0x264u, kTalk = 8u;
    // World map object: its state (1 = free control, the only one with skits; 6 = a menu is open, and the way back from
    // there always goes to 1, 0x654CDC), and a byte that is set while it changes to a skit and back (0x695B60).
    // 0x10 lower in the Japanese release.
    constexpr uint32_t kWorldFree = 1u, kWorldMenu = 6u;
#ifdef TOA_REGION_JP
    constexpr uint32_t kWorldState = 0x84AAFu, kWorldChanges = 0x84AB4u;
#else
    constexpr uint32_t kWorldState = 0x84ABFu, kWorldChanges = 0x84AC4u;
#endif
    constexpr uint32_t kGameSize = 0x4E148u; // the block the game saves
    constexpr uint32_t kModeMask = 0xFFFu, kStarted = 0x8000u, kMoviePlays = 5u, kField = 6u, kWorld = 9u, kSkit = 0xBu;
    constexpr uint32_t kSequence = TOA_A(0x336EA0u);
    // The names shown in the field: the map's, and what the action button does here ("Talk"). The start of a skit hides them.
    constexpr uint32_t kHideNames = TOA_A(0x2B4500u), kNamesAt = 0x260u;
#ifdef TOA_REGION_JP
    constexpr uint32_t kMovieStarts = 0x1283FCu;
#else
    constexpr uint32_t kMovieStarts = 0x11A0DCu; // where the movie's start goes on after kSequence
#endif
    constexpr uint32_t kMovieId = TOA_A(0x5D66F0u), kMovieMayEnd = TOA_A(0x5D66ECu), kMovieFiles = TOA_A(0x537BA0u);
    constexpr uint32_t kMovieFile = 0x358u, kMovieFileBytes = 0x40u; // in the game object
    constexpr uint32_t kStory = 0x88u; // the script variable with the story's progress: 8 bytes each, the value at +4
    constexpr uint32_t kPatience = 300u; // fields until a skit that does not start is given up (5 s)

    constexpr uint32_t kIdle = 0x4D614u; // float: time without a skit, 1200 = the timed conditions are looked at
    constexpr uint32_t kCounters = 0x4D61Eu, kCounterBytes = 0x4D812u - kCounters;

    uint8_t *g_ram = nullptr;
    constexpr uint64_t kNoRequest = ~uint64_t{0u};
    std::atomic<uint64_t> g_request{kNoRequest}; // the skit's id; above it the count of loaded states when it was asked for
    std::atomic<bool> g_running{false};

    // EE thread only.
    struct Kept
    {
        uint32_t game = 0u, vars = 0u, loads = 0u, waited = 0u, idle = 0u;
        uint16_t mode = 0u, before = 0u;
        bool movie = false;
        std::array<uint8_t, kMovieFileBytes> file;
        std::array<uint8_t, kCounterBytes> counters;
        std::array<uint8_t, kPromptBytes> prompts;
        std::array<uint8_t, 8> var0;
        uint32_t skitId = 0u;
    } g_kept;
    uint32_t g_copied = 0u; // frames in a row with free control and a copy, since the request
    uint32_t g_askedAt = 0u, g_askedMap = 0u; // the game's field count and the map when the skit was asked for

    uint32_t rd32(uint32_t a)
    {
        uint32_t v = 0u;
        std::memcpy(&v, g_ram + (a & kRamMask & ~3u), 4u);
        return v;
    }
    uint16_t rd16(uint32_t a)
    {
        uint16_t v = 0u;
        std::memcpy(&v, g_ram + (a & kRamMask & ~1u), 2u);
        return v;
    }
    uint8_t rd8(uint32_t a) { return g_ram[a & kRamMask]; }
    void wr32(uint32_t a, uint32_t v) { std::memcpy(g_ram + (a & kRamMask & ~3u), &v, 4u); }
    void wr16(uint32_t a, uint16_t v) { std::memcpy(g_ram + (a & kRamMask & ~1u), &v, 2u); }

    uint32_t gameObject() // 0: none yet
    {
        const uint32_t g = rd32(kGamePtr) & kRamMask;
        return g != 0u && g + kGameSize <= PS2_RAM_SIZE ? g : 0u;
    }
    bool real(uint32_t id) { return id < kRows && static_cast<int16_t>(rd16(kTable + id * kRow)) > 0; }
    bool seen(uint32_t game, uint32_t id) { return (rd8(game + kSeen + (id >> 3)) >> (id & 7u) & 1u) != 0u; }

    uint32_t fieldCount() { return rd32(rd32(kSystem) & kRamMask); }
    void forget() { g_copied = 0u, g_request.store(kNoRequest, std::memory_order_release); }

    bool screenCopied()
    {
        const uint32_t raster = rd32(kScreenCopy + 0x14u) & kRamMask;
        return raster != 0u && rd8(raster + rd32(kCacheData) + kKeptByte) != 0u;
    }

    const Movie *movieOf(uint32_t id)
    {
        for (const Movie &m : kMovies)
            if (m.id == id)
                return &m;
        return nullptr;
    }
    bool movieSeen(const Movie &m) { return heard_tracks::cleared() || m.step == kAlways || (m.step != kAfterTheEnd && rd32((rd32(kVarPtr) & kRamMask) + kStory * 8u + 4u) > m.step); }
    bool known(uint32_t request, uint32_t game)
    {
        if ((request & kMovieBit) == 0u)
            return real(request) && seen(game, request);
        const Movie *m = movieOf(request & ~kMovieBit);
        return m != nullptr && movieSeen(*m);
    }

    // The conditions of the game's own prompt (0x31B0C0).
    Block state(bool movie)
    {
        const uint32_t game = gameObject();
        if (game == 0u || rd32(kVarPtr) == 0u)
            return Block::NoGame;
        const uint16_t word = rd16(game + kMode);
        const uint32_t mode = word & kModeMask;
        if ((word & kStarted) == 0u)
            return Block::NoGame;
        if (mode != kField && mode != kWorld)
            return Block::Busy;
        const uint32_t field = rd32(kFieldPtr) & kRamMask;
        if (field != 0u && (rd32(field + kEventLock) != 0u || (rd32(field + kTalk) & 1u) != 0u))
            return Block::Busy;
        if (rd16(game + kSkitsOn) == 0u || (mode == kField && rd32(game + kMapId) == kMapNoCopy) || (movie && mode == kWorld))
            return Block::NotHere;
        const uint32_t world = rd32(kWorldPtr) & kRamMask;
        if (mode == kWorld && world != 0u && rd8(world + kWorldChanges) != 0u)
            return Block::Busy;
        if (mode == kWorld && rd32(kMapKind) == 0x10u)
        {
            // Asked from a page of the camp menu, the answer is for the moment after the menu.
            const uint8_t now = world != 0u ? rd8(world + kWorldState) : 0u;
            if (now != kWorldFree && !(now == kWorldMenu && rd32(kMenuOpen) != 0u))
                return Block::NotHere;
        }
        return Block::None;
    }

    void begin(uint32_t id)
    {
        const uint32_t game = gameObject();
        g_kept.game = game;
        g_kept.vars = rd32(kVarPtr) & kRamMask;
        g_kept.loads = ps2x::savestate::loadCount();
        g_kept.waited = 0u;
        g_kept.mode = rd16(game + kMode);
        g_kept.before = rd16(game + kModePrev);
        g_kept.idle = rd32(game + kIdle);
        std::memcpy(g_kept.counters.data(), g_ram + game + kCounters, kCounterBytes);
        std::memcpy(g_kept.prompts.data(), g_ram + kManager + kPrompts, kPromptBytes);
        std::memcpy(g_kept.var0.data(), g_ram + g_kept.vars, g_kept.var0.size());
        g_kept.skitId = rd32(kManager + kSkitId);
        g_kept.movie = (id & kMovieBit) != 0u;
        std::memcpy(g_kept.file.data(), g_ram + game + kMovieFile, kMovieFileBytes);

        if (g_kept.movie)
        {
            const uint32_t movie = id & ~kMovieBit, name = rd32(kMovieFiles + movie * 4u) & kRamMask;
            wr32(kMovieId, movie);
            std::memcpy(g_ram + game + kMovieFile, g_ram + std::min(name, PS2_RAM_SIZE - kMovieFileBytes), kMovieFileBytes);
            g_ram[game + kMovieFile + kMovieFileBytes - 1u] = 0u;
            g_ram[kMovieMayEnd & kRamMask] = 1u;
        }
        else
            wr32(kManager + kSkitId, id);
        wr16(game + kModePrev, g_kept.mode);
        wr16(game + kMode, g_kept.movie ? kMoviePlays : kSkit);
        g_running.store(true, std::memory_order_release);
        std::fprintf(stderr, "[skits] replay %s%u\n", g_kept.movie ? "movie " : "", id & ~kMovieBit);
    }

    // The skit is over and the old mode has started again.
    void putBack(bool atMenu)
    {
        uint32_t changed = 0u;
        for (uint32_t i = 0u; i < kCounterBytes; ++i)
            changed += g_ram[g_kept.game + kCounters + i] != g_kept.counters[i] ? 1u : 0u;
        std::memcpy(g_ram + g_kept.game + kCounters, g_kept.counters.data(), kCounterBytes);
        wr32(g_kept.game + kIdle, g_kept.idle);
        wr16(g_kept.game + kModePrev, g_kept.before);
        std::memcpy(g_ram + kManager + kPrompts, g_kept.prompts.data(), kPromptBytes);
        std::memcpy(g_ram + g_kept.vars, g_kept.var0.data(), g_kept.var0.size());
        if (g_kept.movie)
            std::memcpy(g_ram + g_kept.game + kMovieFile, g_kept.file.data(), kMovieFileBytes);
        wr32(kManager + kSkitId, g_kept.skitId);
        std::fprintf(stderr, "[skits] replay over, %u counters put back%s\n", changed, atMenu ? " as the menu opened" : "");
    }

    void follow(bool atMenu = false)
    {
        const uint32_t game = gameObject();
        const uint16_t word = game != 0u ? rd16(game + kMode) : 0u, prev = game != 0u ? rd16(game + kModePrev) : 0u;
        // The world map takes the skit's mode back for one frame and asks for it again when its own change is ready
        // (0x695B60): only a skit that has started, as the mode before this one, is a skit that is over.
        const uint32_t plays = g_kept.movie ? kMoviePlays : kSkit, now = word & kModeMask;
        const bool over = prev == (kStarted | plays), waits = prev == kSkit || prev == g_kept.mode;
        // A loaded save state, the title screen or anything else than the way back: the kept values belong to a game
        // that is gone, so nothing is written.
        const bool lost = game != g_kept.game || (rd32(kVarPtr) & kRamMask) != g_kept.vars ||
                          ps2x::savestate::loadCount() != g_kept.loads || (!over && !waits) ||
                          (now != kSkit && now != plays && now != (g_kept.mode & kModeMask));
        if (!lost && (now == kSkit || now == plays || (word & kStarted) == 0u))
            return;
        if (!lost && !over)
        {
            if (++g_kept.waited < kPatience)
                return;
            wr32(kManager + kSkitId, g_kept.skitId);
            if (g_kept.movie)
                wr32(kMovieId, ~0u);
            std::fprintf(stderr, "[skits] the replay did not start\n");
        }
        else if (lost)
            std::fprintf(stderr, "[skits] replay left\n");
        else
            putBack(atMenu);
        g_running.store(false, std::memory_order_release);
    }

    void promptHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (g_running.load(std::memory_order_relaxed))
            follow();
        const uint32_t ra = GPR_U32(ctx, 31);
        sub_0031B0C0_0x31b0c0(rdram, ctx, runtime);
        const uint64_t request = g_request.load(std::memory_order_acquire);
        if (request == kNoRequest || ctx->pc != ra)
            return;
        const uint32_t id = static_cast<uint32_t>(request), game = gameObject();
        const bool open = rd32(kMenuOpen) != 0u;
        // A skit that could not start soon is given up: never later, on another map, after a battle or in another game.
        const bool late = fieldCount() - g_askedAt > kPatience || rd32(game + kMapId) != g_askedMap;
        if (static_cast<uint32_t>(request >> 32) != ps2x::savestate::loadCount())
            std::fprintf(stderr, "[skits] replay %u dropped: another state was loaded\n", id);
        else if (late)
            std::fprintf(stderr, "[skits] replay %u dropped: no free control or no screen copy in time\n", id);
        else
        {
            const bool free = state((id & kMovieBit) != 0u) == Block::None && !open && known(id, game) && !g_running.load(std::memory_order_relaxed);
            g_copied = free && screenCopied() ? g_copied + 1u : 0u;
            // The world map makes its copy itself, in its own change to the skit.
            if (free && ((rd16(game + kMode) & kModeMask) == kWorld || g_copied >= kSettle))
            {
                begin(id);
                SET_GPR_U32(ctx, 2, 1u); // the game's own answer when a skit starts
            }
            else
                return;
        }
        forget();
    }

    void sequenceHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const bool entry = ctx->pc == kSequence, back = entry && GPR_U32(ctx, 31) == kSequence;
        if (back || (entry && g_running.load(std::memory_order_relaxed) && g_kept.movie && rd16(gameObject() + kMode) == (kStarted | kMoviePlays)))
        {
            const uint32_t field = rd32(kFieldPtr) & kRamMask, names = field != 0u ? rd32(field + kNamesAt) : 0u;
            if (GPR_U32(ctx, 31) == kMovieStarts && names != 0u)
            {
                SET_GPR_U32(ctx, 4, names);
                SET_GPR_U32(ctx, 31, kSequence); // back here afterwards, then on with the movie's start
                ctx->pc = kHideNames;
                return;
            }
            if (back)
                SET_GPR_U32(ctx, 31, kMovieStarts);
            SET_GPR_U32(ctx, 2, 0u);
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }
        sub_00336EA0_0x336ea0(rdram, ctx, runtime);
    }

    // The camp menu opens before the frame's prompt call: put everything back before the player can change something, and
    // forget a skit that has not started yet (the page asks for one while the menu is open, so never here).
    void menuOpens()
    {
        if (g_running.load(std::memory_order_relaxed))
            follow(true);
        forget();
    }
    void menuHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kOpenMenu)
            menuOpens();
        sub_00341130_0x341130(rdram, ctx, runtime);
    }
    void quickHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kOpenQuick)
            menuOpens();
        sub_00340F50_0x340f50(rdram, ctx, runtime);
    }
    void saveHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kOpenSave)
            menuOpens();
        sub_00340E50_0x340e50(rdram, ctx, runtime);
    }
}

void install(PS2Runtime &runtime)
{
    const bool known = runtime.hasFunction(kPrompt) && runtime.hasFunction(kOpenMenu) && runtime.hasFunction(kOpenQuick) &&
                       runtime.hasFunction(kOpenSave) && runtime.hasFunction(kSequence) && runtime.hasFunction(kHideNames);
    if (!known || !runtime.replaceFunction(kOpenMenu, &menuHandler) || !runtime.replaceFunction(kOpenQuick, &quickHandler) ||
        !runtime.replaceFunction(kOpenSave, &saveHandler) || !runtime.replaceFunction(kSequence, &sequenceHandler) || !runtime.replaceFunction(kPrompt, &promptHandler))
    {
        std::fprintf(stderr, "[skits] the game code is not the expected one: no replays\n");
        return;
    }
    g_ram = runtime.memory().getRDRAM();
}

std::vector<uint16_t> seenIds(uint32_t &total)
{
    std::vector<uint16_t> ids;
    total = 0u;
    if (const uint32_t game = g_ram != nullptr ? gameObject() : 0u; game != 0u)
        for (uint32_t id = 0u; id < kRows; ++id)
            if (real(id))
            {
                ++total;
                if (seen(game, id))
                    ids.push_back(static_cast<uint16_t>(id));
            }
    return ids;
}

uint32_t titleAddress(uint16_t id) { return rd32(kTable + id * kRow + kTitle); }

Block blocked(bool movie) { return g_ram != nullptr ? state(movie) : Block::NoGame; }

std::vector<const Movie *> seenMovies(uint32_t &total)
{
    std::vector<const Movie *> list;
    total = static_cast<uint32_t>(std::size(kMovies));
    if (g_ram != nullptr && gameObject() != 0u && rd32(kVarPtr) != 0u)
        for (const Movie &m : kMovies)
            if (movieSeen(m))
                list.push_back(&m);
    return list;
}

bool request(uint16_t id)
{
    if (g_ram == nullptr || running() || gameObject() == 0u || rd32(kVarPtr) == 0u || !known(id, gameObject()))
        return false;
    if (g_request.load(std::memory_order_acquire) != kNoRequest)
        return false;
    g_askedAt = fieldCount(), g_askedMap = rd32(gameObject() + kMapId), g_copied = 0u;
    g_request.store(uint64_t{ps2x::savestate::loadCount()} << 32 | id, std::memory_order_release);
    return true;
}

bool running() { return g_running.load(std::memory_order_acquire); }
}
