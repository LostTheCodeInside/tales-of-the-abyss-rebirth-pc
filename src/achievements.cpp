#include "achievements.h"
#include "battle_retry.h"

#include "achievements_rules.h"
#include "recomp_launcher.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_save_state.h"

#include "achievements_file.h" // last: windows.h

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <future>
#include <mutex>
#include <string_view>
#include <system_error>
#include <utility>

namespace toa::achievements
{
namespace
{
    namespace tb = side_quests::table;
    using Clock = std::chrono::steady_clock;

    constexpr uint32_t kRamMask = 0x1FFFFFFu;
    constexpr uint32_t kGamePtr = TOA_A(0x5D7808u), kVarPtr = TOA_A(0x5F4FC0u), kBattlePtr = TOA_A(0x5D86E0u);
    constexpr uint32_t kCurMap = TOA_A(0x5D7AE0u), kClears = TOA_A(0x615670u), kItemTable = TOA_A(0x5D7B70u);
    constexpr uint32_t kSkitTable = TOA_A(0x53A390u), kBuild = TOA_A(0x2E2850u); // the save block's builder (object, ..)
    constexpr uint32_t kGameSize = 0x4E148u, kVarCount = 4096u, kProgressVar = 0x88u, kHardVar = 0x172u, kTitleMap = 648u;
    // The game block; the same in both releases.
    constexpr uint32_t kDifficulty = 0xBu, kStory = 0x58u, kSkits = 0x258u, kMode = 0x3ACu, kModeBattle = 8u, kPlayTime = 0x3B4u, kMemberAt = 0x690u, kMemberSize = 0x350u;
    constexpr uint32_t kRecords = 0x2144u, kItemBits = 0x3D204u;
    constexpr uint32_t kWonClock = 0x5C8u; // in the records: every won fight adds its clock here, nothing else does
    // The save block (built at [object + 4]): the records start here.
    constexpr uint32_t kBlockPtr = 4u, kBlockRecords = 0x228Cu;
    // The battle's work.
#if defined(TOA_REGION_JP) && TOA_REGION_JP
    constexpr uint32_t kFoeCount = 0x2289u, kFoes = 0x2292u, kState = 0x2268u, kFightClock = 0x2244u, kMysticActor = 0x2334u, kActorSize = 0x2D00u;
#else
    constexpr uint32_t kFoeCount = 0x2291u, kFoes = 0x229Au, kState = 0x2270u, kFightClock = 0x224Cu, kMysticActor = 0x233Cu, kActorSize = 0x2D10u;
#endif
    constexpr uint32_t kActors = 0x99070u, kFriends = 4u, kMaxFoes = 8u, kFightOn = 2u, kBattleSize = kActors + (kFriends + kMaxFoes) * kActorSize;
    constexpr uint32_t kActorSide = 0x24Au, kActorWho = 0x24Cu, kActorMonster = 0x24Eu; // side: bits 0-1, 0 party, 1 foe

    constexpr auto kEvery = std::chrono::milliseconds(500);    // the full look
    constexpr auto kWriteEvery = std::chrono::seconds(30);     // progress numbers; an earned one is written at once
    constexpr uint32_t kJump = 3600u;                          // frames the play time cannot move between two looks: another save
#ifdef TOA_REGION_JP
    constexpr const char *kDisc = "SLPS-25586";
#else
    constexpr const char *kDisc = "SLUS-21386";
#endif

    using Handler = PS2Runtime::RecompiledFunction;

    // Atomics and g_keys: also the game's thread. The rest: main thread.
    std::atomic<bool> g_cheats{false};  // this run
    std::atomic<bool> g_tainted{false}; // the save it was loaded from was made with cheats on
    std::atomic<int> g_fromState{-1};   // a loaded save state said so (0 / 1)
    std::mutex g_keysMutex;
    std::vector<uint64_t> g_keys; // saves built with cheats on, not in the file yet
    uint8_t *g_ram = nullptr;
    Handler g_build = nullptr;
    uint32_t g_buildObject = 0u, g_buildReturn = 0u; // the game's thread

    std::optional<Files> g_files;
    Data g_data;
    bool g_dirty = false, g_urgent = false, g_never = false, g_copied = false;
    std::string g_lastNote;
    std::future<Sync> g_writing;
    Clock::time_point g_nextLook{}, g_nextWrite{};

    struct Look
    {
        bool game = false;
        uint32_t map = 0u, time = 0u;
        Facts facts;
        bool operator==(const Look &) const = default;
    };
    Look g_look, g_again;
    std::optional<Look> g_seen; // the last one worked out
    World g_world;
    bool g_fresh = true; // the next look is the first at this save
    uint32_t g_loads = 0u, g_time = 0u;

    struct Fight
    {
        bool on = false, given = false;
        uint32_t battle = 0u, clock = 0u, wonBefore = 0u;
        Won won;
        uint8_t mystic = 0u; // bit c: character c has used a Mystic Arte in it
    } g_fight;

    std::vector<News> g_news;
    std::mutex g_pageMutex;
    Page g_page; // seen(): any thread
    Cost g_cost;
    bool g_report = false;
    uint32_t g_reportedLoads = 0u;

    // A state can land in a fight, before the next full look at the save.
    void reportState()
    {
        const uint32_t loads = ps2x::savestate::loadCount();
        if (loads != g_reportedLoads)
        {
            g_reportedLoads = loads;
            recomp::casual(recomp::Reason::State);
        }
    }

    bool inRam(uint32_t at, uint32_t size) { return at != 0u && at < PS2_RAM_SIZE && size <= PS2_RAM_SIZE - at; }
    uint32_t rd32(uint32_t at)
    {
        uint32_t v = 0u;
        std::memcpy(&v, g_ram + (at & kRamMask & ~3u), 4u);
        return v;
    }
    uint32_t rd16(uint32_t at)
    {
        uint16_t v = 0u;
        std::memcpy(&v, g_ram + (at & kRamMask & ~1u), 2u);
        return v;
    }
    uint32_t rd8(uint32_t at) { return g_ram[at & kRamMask]; }

    std::string keyText(uint64_t key)
    {
        char text[24];
        std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(key));
        return text;
    }

    uint32_t gameBlock()
    {
        const uint32_t game = rd32(kGamePtr) & kRamMask;
        return (game & 3u) == 0u && game >= 0x100000u && inRam(game, kGameSize) ? game : 0u; // below: the kernel's
    }

    bool counts(const Row &row) { return !g_cheats.load(std::memory_order_relaxed) && (row.plain || !g_tainted.load(std::memory_order_relaxed)); }

    void earn(size_t id, News &news)
    {
        const auto [at, added] = g_data.earned.try_emplace(kRows[id].id, Earned{static_cast<int64_t>(std::time(nullptr)), kDisc, news.earlier});
        if (!added)
            return;
        news.rows.push_back(static_cast<uint8_t>(id));
        g_dirty = g_urgent = true;
    }

    void tell(News &&news)
    {
        size_t others = 0u;
        for (size_t i = 0u; i < kAll; ++i)
            others += g_data.has(kRows[i].id) ? 1u : 0u;
        if (others == kAll && !g_cheats.load(std::memory_order_relaxed))
            earn(kAll, news);
        if (news.rows.empty())
            return;
        std::string ids;
        for (const uint8_t id : news.rows)
        {
            ids += std::string(ids.empty() ? "" : " ") + kRows[id].id;
            if (g_report)
                recomp::event(id, g_cost.frames, news.earlier);
        }
        std::fprintf(stderr, "[achievements] %s: %s\n", news.earlier ? "already earned in this save" : "earned", ids.c_str());
        if (g_news.size() < 64u && !recomp::quiet())
            g_news.push_back(std::move(news));
    }

    void meet(uint32_t monster)
    {
        for (const Row &row : kRows)
            if (row.boss == monster && g_data.met.insert(static_cast<uint16_t>(monster)).second)
                g_dirty = true;
    }

    // The fight is over and was not one that is tried again.
    void giveMystic()
    {
        const uint32_t casters = std::exchange(g_fight.mystic, uint8_t(0));
        bool added = false;
        for (uint8_t who = 1u; who <= 6u; ++who)
            added = ((casters >> who & 1u) != 0u && g_data.mystic.insert(who).second) || added;
        if (!added)
            return;
        g_dirty = true;
        News news;
        earn(kMystic1, news);
        if (g_data.mystic.size() >= kRows[kMystic6].target)
            earn(kMystic6, news);
        tell(std::move(news));
    }

    // Every host frame: what only shows while a fight is on.
    void fightFrame(uint32_t game)
    {
        if (battle_retry::takeRetried())
        {
            g_fight.mystic = 0u;
            if (g_report)
                recomp::casual(recomp::Reason::State);
        }
        const uint32_t battle = rd32(kBattlePtr) & kRamMask;
        if (!inRam(battle, kBattleSize))
        {
            giveMystic();
            g_fight = {};
            return;
        }
        const uint32_t won = rd32(game + kRecords + kWonClock);
        if (rd32(battle + kState) == kFightOn)
        {
            const uint32_t clock = rd32(battle + kFightClock);
            if (!g_fight.on || g_fight.battle != battle || clock < g_fight.clock) // also the second of two fights in a row
            {
                giveMystic();
                g_fight = {};
                g_fight.on = true;
                g_fight.battle = battle;
                g_fight.wonBefore = won;
                g_fight.won.difficulty = 0xFFu;
            }
            g_fight.clock = clock;
            g_fight.won.difficulty = std::min(g_fight.won.difficulty, static_cast<uint8_t>(rd8(game + kDifficulty)));
            for (uint32_t i = 0u, n = std::min(rd8(battle + kFoeCount), kMaxFoes); i < n; ++i)
            {
                const uint32_t foe = rd8(battle + kFoes + i);
                if (foe >= kMaxFoes)
                    continue;
                const uint32_t actor = battle + kActors + (kFriends + foe) * kActorSize;
                const uint32_t monster = rd16(actor + kActorMonster);
                if ((rd8(actor + kActorSide) & 3u) != 1u || monster >= kMonsters || g_fight.won.monsters[monster])
                    continue;
                g_fight.won.monsters.set(monster);
                meet(monster);
            }
            // A Mystic Arte runs: its caster, when that is one of ours.
            const uint32_t caster = rd32(battle + kMysticActor) & kRamMask, first = battle + kActors;
            if (caster >= first && caster < first + kFriends * kActorSize && (caster - first) % kActorSize == 0u && (rd8(caster + kActorSide) & 3u) == 0u)
                if (const uint32_t who = rd8(caster + kActorWho); who >= 1u && who <= 6u && counts(kRows[kMystic6]))
                    g_fight.mystic |= static_cast<uint8_t>(1u << who);
        }
        if (g_fight.on && !g_fight.given && won > g_fight.wonBefore)
        {
            g_fight.given = true;
            giveMystic();
            g_fight.won.clock = won - g_fight.wonBefore;
            const std::bitset<kCount> got = wins(g_fight.won);
            News news;
            for (size_t i = 0u; i < kCount; ++i)
                if (got[i] && counts(kRows[i]))
                    earn(i, news);
            tell(std::move(news));
            if (got.any())
                std::fprintf(stderr, "[achievements] a big fight was won: %.1f s, difficulty %u%s\n", g_fight.won.clock / 60.0, g_fight.won.difficulty,
                             g_cheats.load() ? ", cheats on" : g_tainted.load() ? ", a save made with cheats on" : "");
        }
    }

    // Read from the main thread while the game runs, as the side quest reader does: aligned words, two looks that agree.
    void take(Look &l)
    {
        l = Look{};
        const uint32_t game = gameBlock(), vars = rd32(kVarPtr) & kRamMask;
        if (game == 0u || !inRam(vars, kVarCount * 8u))
            return;
        l.map = rd32(kCurMap);
        l.time = rd32(game + kPlayTime);
        const auto variable = [&](uint32_t n) { return rd8(vars + n * 8u + 1u) == 2u ? rd32(vars + n * 8u + 4u) : 0u; }; // type 2: a number
        Facts &f = l.facts;
        f.quest.p = variable(kProgressVar);
        f.hardWins = variable(kHardVar);
        f.quest.cleared = rd32(kClears) != 0u;
        std::memcpy(f.quest.story.data(), g_ram + game + kStory, tb::kStoryBytes);
        std::memcpy(f.records.data(), g_ram + game + kRecords, kRecordBytes);
        std::memcpy(f.items.data(), g_ram + game + kItemBits, f.items.size());
        for (uint8_t &item : f.items)
            item &= 1u;
        std::memcpy(f.skits.data(), g_ram + game + kSkits, f.skits.size());
        for (uint32_t c = 0u; c < kMembers; ++c)
        {
            const uint32_t at = game + kMemberAt + c * kMemberSize;
            f.members[c] = {rd8(at + 0x10u), rd32(at + 0x14u), rd32(at + 0xACu)};
            f.quest.titles[c] = f.members[c].titles;
        }
        l.game = f.quest.p != 0u && l.map != kTitleMap && sane(f);
    }

    void readWorld()
    {
        const uint32_t object = rd32(kItemTable) & kRamMask, table = inRam(object, 16u) ? rd32(object + 12u) & kRamMask : 0u;
        if (inRam(table, kItems * 0x3Cu))
            for (uint32_t i = 1u; i < kItems; ++i)
                g_world.countedItems[i] = rd8(table + i * 0x3Cu + 0x15u) != 0x27u; // the game's own test (sub_00230750)
        for (uint32_t s = 0u; s < kSkitRows; ++s)
            g_world.skits[s] = static_cast<int16_t>(rd16(kSkitTable + s * 0x1Cu)) > 0;
    }

    void work(const Look &l)
    {
        const Clock::time_point t0 = Clock::now();
        News news;
        news.earlier = g_fresh;
        g_fresh = false;
        const Values v = values(l.facts, g_world);
        for (const Row &row : kRows)
            if (row.hidden == Hidden::UntilMet && kills(l.facts, row.boss) != 0u)
                meet(row.boss);
        if (l.facts.quest.p >= 2020010u) // past the fight in the story
            meet(297u);
        if (l.facts.quest.p >= 3033050u)
            meet(281u);
        for (size_t i = 0u; i < kCount; ++i)
        {
            const Row &row = kRows[i];
            if (!row.old || !counts(row))
                continue;
            if (v[i] >= row.target)
                earn(i, news);
            if (row.target > 1u && v[i] != 0u)
                if (uint32_t &most = g_data.progress[row.id]; v[i] > most)
                {
                    most = v[i];
                    g_dirty = true;
                }
        }
        if (const uint32_t n = static_cast<uint32_t>(g_data.mystic.size()); n != 0u && g_data.progress[kRows[kMystic6].id] < n)
            g_data.progress[kRows[kMystic6].id] = n;
        tell(std::move(news));
        ++g_cost.evals;
        g_cost.evalNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count());
    }

    void look()
    {
        take(g_look);
        take(g_again);
        if (!g_look.game || !(g_look == g_again))
            return;
        const uint32_t loads = ps2x::savestate::loadCount();
        const bool state = loads != g_loads, jump = g_look.time < g_time || g_look.time - g_time > kJump;
        if (!g_seen || state || jump) // another save, a new game, a save state
        {
            if (g_report)
            {
                reportState();
                recomp::saveLoaded(g_cost.frames);
            }
            const std::string key = keyText(recordsKey(g_look.facts.records.data()));
            const int said = g_fromState.exchange(-1);
            const bool tainted = g_data.isCheated(key) || (state && said == 1);
            if (tainted != g_tainted.exchange(tainted) || !g_seen)
                std::fprintf(stderr, "[achievements] save %s%s\n", key.c_str(), tainted ? ": made with cheats on, only the story and quests count" : "");
            g_loads = loads;
            g_fresh = true;
            g_seen.reset();
            if (g_world.countedItems.none())
                readWorld();
        }
        g_time = g_look.time;
        if (g_seen && g_seen->facts == g_look.facts)
            return;
        // A fight can still be lost and tried again: what it brings counts when it is over.
        if (!g_fresh && (battle_retry::running() || (rd32(gameBlock() + kMode) & 0xFFFu) == kModeBattle))
            return;
        g_seen = g_look;
        work(g_look);
    }

    void say(const std::string &note)
    {
        if (!note.empty() && note != g_lastNote)
            std::fprintf(stderr, "[achievements] %s\n", note.c_str());
        g_lastNote = note;
    }

    void adopt(Sync &&s)
    {
        say(s.note);
        g_never = g_never || s.never;
        g_copied = g_copied || s.written;
        const Data written = s.data;
        g_data.root = std::move(s.data.root);
        // A second game may have added rows to the same file.
        if (g_report)
            for (uint8_t i = 0; i < kCount; ++i)
                if (!g_data.has(kRows[i].id) && s.data.has(kRows[i].id))
                    recomp::event(i, g_cost.frames, true);
        join(g_data, s.data);
        if (!s.written || !(g_data == written))
            g_dirty = true; // something new came meanwhile, or it goes again
    }

    void writeFrame(Clock::time_point now)
    {
        if (g_writing.valid())
        {
            if (g_writing.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                return;
            adopt(g_writing.get());
        }
        {
            const std::lock_guard<std::mutex> hold(g_keysMutex);
            for (const uint64_t key : g_keys)
            {
                g_data.addCheated(keyText(key));
                g_dirty = g_urgent = true;
            }
            g_keys.clear();
        }
        if (!g_dirty || g_never || (!g_urgent && now < g_nextWrite))
            return;
        g_dirty = g_urgent = false;
        g_nextWrite = now + kWriteEvery;
        try
        {
            g_writing = std::async(std::launch::async, [files = *g_files, mine = g_data, copy = !g_copied] { return sync(files, mine, copy, true); });
        }
        catch (const std::system_error &)
        {
            g_dirty = true;
        }
    }

    bool tainted() { return g_cheats.load(std::memory_order_relaxed) || g_tainted.load(std::memory_order_relaxed); }

    void showPage()
    {
        std::vector<Seen> rows(kCount);
        for (size_t i = 0u; i < kCount; ++i)
        {
            Seen &s = rows[i];
            if (const auto e = g_data.earned.find(std::string_view(kRows[i].id)); e != g_data.earned.end())
                s.earned = true, s.old = e->second.old, s.at = e->second.at;
            if (const auto most = g_data.progress.find(std::string_view(kRows[i].id)); most != g_data.progress.end())
                s.have = most->second;
            s.met = kRows[i].boss != 0u && g_data.met.contains(kRows[i].boss);
        }
        rows[kAll].have = static_cast<uint32_t>(std::count_if(rows.begin(), rows.begin() + kAll, [](const Seen &s) { return s.earned; }));
        const std::lock_guard<std::mutex> hold(g_pageMutex);
        g_page.rows.swap(rows);
    }

    // The game's thread: the save's block is ready. Its records are what a later load finds.
    void buildHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kBuild)
        {
            g_buildObject = GPR_U32(ctx, 4) & kRamMask;
            g_buildReturn = GPR_U32(ctx, 31);
        }
        g_build(rdram, ctx, runtime);
        if (g_buildObject == 0u || ctx->pc != g_buildReturn)
            return;
        const uint32_t block = inRam(g_buildObject, 16u) ? rd32(g_buildObject + kBlockPtr) & kRamMask : 0u;
        g_buildObject = 0u;
        if (!tainted() || !inRam(block, kBlockRecords + kRecordBytes))
            return;
        const std::lock_guard<std::mutex> hold(g_keysMutex);
        if (g_keys.size() < kMaxCheated)
            g_keys.push_back(recordsKey(g_ram + block + kBlockRecords));
    }
}

void install(PS2Runtime &runtime, const std::filesystem::path &folder, bool cheatsOn)
{
    if (const char *off = std::getenv("PS2X_ACHIEVEMENTS"); off && std::string_view(off) == "0")
        return;
    Handler before = runtime.lookupFunction(kBuild);
    if (before == nullptr || !runtime.replaceFunction(kBuild, &buildHandler))
    {
        std::fprintf(stderr, "[achievements] off: the game code is not the expected one\n");
        return;
    }
    g_build = before;
    g_files.emplace(folder);
    g_cheats.store(cheatsOn);
    Sync s = sync(*g_files, g_data, false, false);
    say(s.note);
    g_never = s.never;
    g_data = std::move(s.data);
    ps2x::savestate::registerExtension(
        "toa.achievements", [](ps2x::state::Writer &out) {
            const uint8_t byte = tainted() ? 1u : 0u;
            out.raw(&byte, 1u);
        },
        [](ps2x::state::Reader &in) {
            uint8_t byte = 0u;
            in.raw(&byte, 1u);
            g_fromState.store(byte == 1u ? 1 : 0);
        });
    g_loads = ps2x::savestate::loadCount();
    g_report = recomp::start();
    if (g_report)
    {
        g_reportedLoads = g_loads;
        if (cheatsOn)
            recomp::casual(recomp::Reason::Cheats);
        // Both old and live entries on disk predate this session.
        for (uint8_t i = 0; i < kCount; ++i)
            if (g_data.has(kRows[i].id))
                recomp::event(i, 0, true);
    }
    g_ram = runtime.memory().getRDRAM();
    showPage();
    g_page.on = true; // before the game's thread is there
    std::fprintf(stderr, "[achievements] %zu of %zu earned%s\n", g_data.earned.size(), static_cast<size_t>(kCount), cheatsOn ? ", cheats are on: none in this run" : "");
}

bool enabled() { return g_ram != nullptr; }

void frame()
{
    if (g_ram == nullptr)
        return;
    const Clock::time_point t0 = Clock::now();
    if (g_report)
        reportState();
    if (const uint32_t game = gameBlock(); game != 0u)
        fightFrame(game);
    if (t0 >= g_nextLook)
    {
        g_nextLook = t0 + kEvery;
        look();
        writeFrame(t0);
        showPage();
    }
    const uint64_t ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count());
    ++g_cost.frames;
    g_cost.totalNs += ns;
    g_cost.worstNs = std::max(g_cost.worstNs, ns);
}

void close()
{
    if (g_ram == nullptr)
        return;
    if (g_writing.valid())
        adopt(g_writing.get());
    g_urgent = true;
    writeFrame(Clock::now());
    if (g_writing.valid())
        adopt(g_writing.get());
    if (g_report)
    {
        reportState();
        recomp::stop();
        g_report = false;
    }
    if (g_cost.frames != 0u)
        std::fprintf(stderr, "[achievements] cost: %.2f us a frame, worst %.0f us, %llu full looks of %.1f us\n", g_cost.totalNs / 1000.0 / static_cast<double>(g_cost.frames),
                     g_cost.worstNs / 1000.0, static_cast<unsigned long long>(g_cost.evals), g_cost.evals ? g_cost.evalNs / 1000.0 / static_cast<double>(g_cost.evals) : 0.0);
    g_ram = nullptr;
}

void cheated(const char *why)
{
    if (!g_cheats.exchange(true))
    {
        recomp::casual(recomp::Reason::Debug);
        std::fprintf(stderr, "[achievements] %s: nothing is earned in this run from here on\n", why);
    }
}

Page seen()
{
    const std::lock_guard<std::mutex> hold(g_pageMutex);
    Page page = g_page;
    page.cheats = g_cheats.load(std::memory_order_relaxed);
    return page;
}

std::vector<News> takeNews() { return std::exchange(g_news, {}); }
Cost cost() { return g_cost; }
}
