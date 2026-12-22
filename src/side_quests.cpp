#include "side_quests.h"

#include "side_quests_table.h"

#include "fmv/disc.h"
#include "overlay/panel_raster.h"
#include "ps2_runtime.h"
#include "runtime/ps2_cd_image.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string_view>

// Guest layout (USA SLUS-21386, sq-markers-070 flags.md): G = *(u32*)0x5D7808 (0x4E148 bytes, allocated once at boot):
// G+0x58 story flags (0x200 bytes), G+0x3AC u16 mode (6 field, 9 world map). Script variables: *(u32*)0x5F4FC0, 4096 x 8
// bytes (u8 0, u8 type, u16, u32 value); variable 0x88 = scenario progress P. *(s32*)0x5D7AE0 current map, *(u32*)0x5D7AE4
// field map object (+0x264 event lock, +8 bit 0 talk), *(u32*)0x638A04 camp menu open, G+0x3C4 the map being entered.
// Map table *(u32*)0x5D7B10: 650 x 20 bytes, +4 display name. Title table: 7 pointers at 0x567F70 (Luke .. Asch), each to
// a run of (u32 id from 1, char *name, char *description).
namespace toa::side_quests
{
namespace
{
    using Clock = std::chrono::steady_clock;
    namespace tb = table;

    constexpr uint32_t kGamePtr = 0x5D7808u, kVarPtr = 0x5F4FC0u, kCurMap = 0x5D7AE0u, kFieldMap = 0x5D7AE4u;
    constexpr uint32_t kMenuOpen = 0x638A04u, kMapTable = 0x5D7B10u, kTitleRuns = 0x567F70u;
    constexpr uint32_t kGameSize = 0x4E148u, kStoryOff = 0x58u, kModeOff = 0x3ACu, kNextMapOff = 0x3C4u;
    constexpr uint32_t kVarCount = 4096u, kProgressVar = 0x88u, kNgPlusFlag = 2013u;
    constexpr uint32_t kLockOff = 0x264u, kTalkOff = 0x8u;
    constexpr uint32_t kMapCount = 650u, kTitleMap = 648u, kWorldMap = 8000u;
    constexpr uint32_t kModeField = 6u, kModeWorldMap = 9u;
    constexpr size_t kRows = sizeof(tb::kRows) / sizeof(tb::kRows[0]);
    constexpr size_t kQueueMax = 3u;
    constexpr double kControlSettle = 1.0; // s of free control before a message shows
    constexpr double kToastSeconds = 4.0, kNoteSeconds = 3.0, kShownEnough = 2.5;

    bool inRam(uint32_t at, uint32_t size) { return at >= 0x100000u && at < PS2_RAM_SIZE && size <= PS2_RAM_SIZE - at; }

    // Guest reads with the address checked first; a failed read marks the reader bad (nothing is evaluated then).
    struct Reader
    {
        const uint8_t *ram;
        bool ok = true;
        uint32_t u32(uint32_t at)
        {
            at &= 0x1FFFFFFu;
            uint32_t v = 0u;
            if (!inRam(at, 4u))
            {
                ok = false;
                return 0u;
            }
            std::memcpy(&v, ram + at, 4u);
            return v;
        }
        uint32_t u16(uint32_t at)
        {
            at &= 0x1FFFFFFu;
            uint16_t v = 0u;
            if (!inRam(at, 2u))
            {
                ok = false;
                return 0u;
            }
            std::memcpy(&v, ram + at, 2u);
            return v;
        }
        uint8_t u8(uint32_t at)
        {
            at &= 0x1FFFFFFu;
            if (!inRam(at, 1u))
            {
                ok = false;
                return 0u;
            }
            return ram[at];
        }
        // A NUL-ended Latin-1 string of at most 64 printable bytes, as UTF-8; empty on anything else.
        std::string text(uint32_t at)
        {
            at &= 0x1FFFFFFu;
            if (at == 0u || !inRam(at, 1u))
                return {};
            std::string out;
            for (uint32_t i = 0u; i < 65u && inRam(at + i, 1u); ++i)
            {
                const uint8_t c = ram[at + i];
                if (c == 0u)
                    return out;
                if (c < 0x20u || (c >= 0x7Fu && c < 0xA0u))
                    return {};
                if (c < 0x80u)
                    out.push_back(char(c));
                else
                {
                    out.push_back(char(0xC0u | (c >> 6)));
                    out.push_back(char(0x80u | (c & 0x3Fu)));
                }
            }
            return {}; // no end within 64 bytes
        }
    };

    std::string latin1(const uint8_t *p, size_t n)
    {
        std::string out;
        for (size_t i = 0; i < n && p[i]; ++i)
        {
            const uint8_t c = p[i];
            if (c < 0x20u || (c >= 0x7Fu && c < 0xA0u))
                return {}; // control codes or Shift-JIS leftovers: not a name
            if (c < 0x80u)
                out.push_back(char(c));
            else
            {
                out.push_back(char(0xC0u | (c >> 6)));
                out.push_back(char(0x80u | (c & 0x3Fu)));
            }
        }
        while (!out.empty() && out.back() == ' ')
            out.pop_back();
        while (!out.empty() && out.front() == ' ')
            out.erase(out.begin());
        return out;
    }

    // One sample of what the reader needs, taken twice per frame (torn reads: both must agree).
    struct Sample
    {
        bool game = false;    // G and the variable table are set up
        bool control = false; // field or world map, free control (no event, talk, camp menu, map load)
        uint32_t map = 0u, mode = 0u, p = 0u;
        std::array<uint8_t, tb::kStoryBytes> story{};
        bool operator==(const Sample &o) const
        {
            return game == o.game && control == o.control && map == o.map && mode == o.mode && p == o.p && story == o.story;
        }
    };

    // Read from the main thread while the EE may run, with no lock: the
    // values are aligned 32-bit words, so no read is torn, and the caller takes two samples and uses them only when
    // they are equal. A stale read only shows a marker one tick late.
    bool take(const uint8_t *ram, Sample &s)
    {
        Reader r{ram};
        s = Sample{};
        const uint32_t game = r.u32(kGamePtr) & 0x1FFFFFFu, vars = r.u32(kVarPtr) & 0x1FFFFFFu;
        if (!r.ok || game == 0u || vars == 0u || !inRam(game, kGameSize) || !inRam(vars, kVarCount * 8u))
            return true; // boot / title before the game's init: valid, nothing set up
        s.map = r.u32(kCurMap);
        s.mode = r.u16(game + kModeOff) & 0xFFFu;
        const uint32_t entry = vars + kProgressVar * 8u;
        s.p = r.u8(entry + 1u) == 2u ? r.u32(entry + 4u) : 0u; // type 2 = int
        std::memcpy(s.story.data(), ram + game + kStoryOff, tb::kStoryBytes);
        s.game = true;
        if (s.map == kTitleMap || (s.mode != kModeField && s.mode != kModeWorldMap) || r.u32(kMenuOpen) != 0u)
            return r.ok;
        const uint32_t fm = r.u32(kFieldMap) & 0x1FFFFFFu;
        if (fm == 0u || !inRam(fm, kLockOff + 4u))
            return r.ok;
        const uint32_t word = r.u16(game + kModeOff); // 0x8000: the mode's init has run (cutscene_skip.cpp)
        const bool loading = (word & 0x8000u) == 0u || (s.mode == kModeField && r.u32(game + kNextMapOff) != s.map);
        s.control = !loading && r.u32(fm + kLockOff) == 0u && (r.u32(fm + kTalkOff) & 1u) == 0u;
        return r.ok;
    }

    struct Queued
    {
        enum class Kind : uint8_t
        {
            Available,
            LastChance,
            Note,
        } kind;
        size_t row;
        uint32_t map = 0u; // Note: the map it belongs to
        double shown = 0.0;
    };

    struct State
    {
        bool installed = false;
        Mode mode = Mode::Off;
        const uint8_t *ram = nullptr;
        // names (resolved once; empty: not readable, the row is not shown)
        bool discRead = false;
        std::array<std::string, kRows> name{}, place{};
        std::array<bool, kRows> nameTried{}, placeTried{}, glyphsChecked{}, glyphsOk{};
        bool namesSaid = false;
        // reader
        Sample last{};           // the previous frame's agreed sample
        bool haveLast = false;
        Sample committed{};      // stable for two frames: what the quest states come from
        bool haveCommitted = false;
        std::array<tb::Status, kRows> status{};
        std::array<bool, kRows> toldOpen{}, toldLast{};
        uint32_t lastP = 0u;
        bool lastNgPlus = false;
        uint32_t notedMap = 0u;
        // messages
        std::deque<Queued> queue;
        bool showing = false;
        uint32_t serial = 0u;
        Clock::time_point controlSince{}, lastFrame{};
        bool controlNow = false;
        Cost cost;
        bool log = false;
        Clock::time_point costAt{};
    };
    State g;

    bool shown(const tb::Row &row) { return row.ship && (g.mode == Mode::All || (g.mode == Mode::Missable && row.missable)); }

    // _I_.DAT / _SP_.DAT in TO7ROOT.CVM: +8 count, +0xC first record, 0x3C bytes per record, +0 offset of the name.
    void readDiscNames()
    {
        g.discRead = true;
        PS2CdImage &image = PS2CdImage::instance();
        if (!image.ensureOpenFromIoPaths())
        {
            std::fprintf(stderr, "[sidequests] no disc image: item and arte names not read\n");
            return;
        }
        for (const char *file : {"_I_.DAT", "_SP_.DAT"})
        {
            const tb::NameKind kind = file[1] == 'I' ? tb::NameKind::Item : tb::NameKind::Arte;
            toa::fmv::DiscFile where;
            std::string error;
            if (!toa::fmv::findCvmFile(image.path(), "TO7ROOT.CVM", file, where, error) || where.size < 16u || where.size > (1u << 20))
            {
                std::fprintf(stderr, "[sidequests] %s: %s\n", file, error.empty() ? "unexpected size" : error.c_str());
                continue;
            }
            std::vector<uint8_t> data(static_cast<size_t>(where.size));
            if (!image.read(where.offset, data.data(), data.size()))
            {
                std::fprintf(stderr, "[sidequests] %s: read failed\n", file);
                continue;
            }
            uint32_t count = 0u, first = 0u;
            std::memcpy(&count, data.data() + 8, 4u);
            std::memcpy(&first, data.data() + 12, 4u);
            for (size_t i = 0; i < kRows; ++i)
            {
                const tb::Row &row = tb::kRows[i];
                if (row.name.kind != kind || row.name.id >= count)
                    continue;
                const uint64_t rec = uint64_t(first) + uint64_t(row.name.id) * 0x3Cu;
                if (rec + 4u > data.size())
                    continue;
                uint32_t at = 0u;
                std::memcpy(&at, data.data() + rec, 4u);
                if (at == 0u || at >= data.size())
                    continue;
                g.name[i] = latin1(data.data() + at, std::min<size_t>(64u, data.size() - at));
            }
        }
    }

    // A row shows once both names were read and the panel's fonts can draw them (a disc whose text has characters
    // outside Latin-1 hides the row instead of drawing boxes).
    bool rowReady(size_t i)
    {
        if (g.name[i].empty() || g.place[i].empty())
            return false;
        if (!g.glyphsChecked[i])
        {
            g.glyphsChecked[i] = true;
            g.glyphsOk[i] = toa::overlay::panelCovers(g.name[i] + g.place[i]);
            if (!g.glyphsOk[i])
                std::fprintf(stderr, "[sidequests] row %u: name has characters the panel font lacks: hidden\n", tb::kRows[i].quest);
        }
        return g.glyphsOk[i];
    }

    void resolveNames(Reader &r)
    {
        if (!g.discRead)
            readDiscNames();
        const uint32_t table = r.u32(kMapTable) & 0x1FFFFFFu;
        for (size_t i = 0; i < kRows; ++i)
        {
            const tb::Row &row = tb::kRows[i];
            if (row.name.kind == tb::NameKind::Title && !g.nameTried[i])
            {
                g.nameTried[i] = true;
                const uint32_t run = r.u32(kTitleRuns + 4u * row.name.character) & 0x1FFFFFFu;
                for (uint32_t k = 0u; k < 40u && run != 0u && inRam(run + 12u * k, 12u); ++k)
                {
                    const uint32_t id = r.u32(run + 12u * k);
                    if (id != k + 1u)
                        break; // the run ended
                    if (id == row.name.id)
                    {
                        g.name[i] = r.text(r.u32(run + 12u * k + 4u));
                        break;
                    }
                }
            }
            if (!g.placeTried[i] && table != 0u && inRam(table, kMapCount * 20u) && row.place < kMapCount)
            {
                g.placeTried[i] = true;
                std::string place = r.text(r.u32(table + 20u * row.place + 4u));
                if (const size_t comma = place.find(','); comma != std::string::npos)
                    place.resize(comma); // "Chesedonia, Malkuth" -> the town
                g.place[i] = place;
            }
        }
        r.ok = true; // a name that could not be read only hides its row
        if (!g.namesSaid && table != 0u)
        {
            g.namesSaid = true;
            size_t ready = 0u, ship = 0u;
            for (size_t i = 0; i < kRows; ++i)
            {
                ship += tb::kRows[i].ship ? 1u : 0u;
                ready += tb::kRows[i].ship && rowReady(i) ? 1u : 0u;
            }
            std::fprintf(stderr, "[sidequests] names read: %zu of %zu quests can be shown\n", ready, ship);
        }
    }

    void enqueue(Queued q)
    {
        // never the same row twice; a last chance replaces that row's "available"
        for (auto it = g.queue.begin(); it != g.queue.end(); ++it)
            if (it->row == q.row)
            {
                if (q.kind == Queued::Kind::LastChance && it->kind != Queued::Kind::LastChance)
                {
                    *it = q;
                    if (g.showing && it == g.queue.begin())
                        g.showing = false; // on screen: shown again as the last chance (new serial, full time)
                    return;
                }
                return;
            }
        if (g.queue.size() >= kQueueMax)
        {
            if (q.kind != Queued::Kind::LastChance)
                return;
            // drop the last non-"last chance" entry for it
            for (auto it = g.queue.end(); it != g.queue.begin();)
            {
                --it;
                if (it->kind != Queued::Kind::LastChance && !(g.showing && it == g.queue.begin()))
                {
                    g.queue.erase(it);
                    break;
                }
            }
            if (g.queue.size() >= kQueueMax)
                return;
        }
        // last chances go before plain toasts and notes (behind the one on screen)
        auto at = g.queue.begin() + (g.showing && !g.queue.empty() ? 1 : 0);
        if (q.kind == Queued::Kind::LastChance)
            while (at != g.queue.end() && at->kind == Queued::Kind::LastChance)
                ++at;
        else if (q.kind == Queued::Kind::Available)
            while (at != g.queue.end() && at->kind != Queued::Kind::Note)
                ++at;
        else
            at = g.queue.end();
        g.queue.insert(at, q);
    }

    void resetTold(bool statuses = true)
    {
        g.toldOpen.fill(false);
        g.toldLast.fill(false);
        if (statuses)
            g.status.fill(tb::Status::NotYet);
        g.queue.clear();
        g.showing = false;
        g.notedMap = 0u;
    }

    void evaluate(const Sample &s)
    {
        ++g.cost.evals;
        const bool ngPlus = tb::flag(s.story.data(), kNgPlusFlag);
        if (s.p < g.lastP || (ngPlus && !g.lastNgPlus))
        {
            if (g.log)
                std::fprintf(stderr, "[sidequests] progress went back (%u -> %u%s): markers start over\n", g.lastP, s.p,
                             ngPlus && !g.lastNgPlus ? ", New Game+" : "");
            resetTold();
        }
        g.lastP = s.p;
        g.lastNgPlus = ngPlus;
        for (size_t i = 0; i < kRows; ++i)
        {
            const tb::Row &row = tb::kRows[i];
            const tb::Status now = tb::evaluate(row, s.story.data(), s.p);
            const tb::Status before = g.status[i];
            g.status[i] = now;
            if (g.log && now != before)
                std::fprintf(stderr, "[sidequests] row %u: %d -> %d (P %u)\n", row.quest, int(before), int(now), s.p);
            if (!shown(row) || !rowReady(i))
                continue;
            if (now == tb::Status::LastChance && !g.toldLast[i])
            {
                g.toldLast[i] = g.toldOpen[i] = true;
                enqueue({Queued::Kind::LastChance, i});
            }
            else if (now == tb::Status::Open && !g.toldOpen[i])
            {
                g.toldOpen[i] = true;
                enqueue({Queued::Kind::Available, i});
            }
        }
        // area-entry note: the first open quest whose step is on this map, once per entry
        if (s.map != g.notedMap && s.map != 0u)
        {
            g.notedMap = s.map; // the world map counts as leaving: the next entry notes again
            for (size_t i = 0; i < kRows && s.map < kWorldMap; ++i)
            {
                const tb::Row &row = tb::kRows[i];
                const bool open = g.status[i] == tb::Status::Open || g.status[i] == tb::Status::LastChance;
                if (!open || !shown(row) || !rowReady(i) || std::find(std::begin(row.notes), std::end(row.notes), s.map) == std::end(row.notes))
                    continue;
                // a stale note of another map goes
                g.queue.erase(std::remove_if(g.queue.begin() + (g.showing && !g.queue.empty() ? 1 : 0), g.queue.end(),
                                             [](const Queued &q) { return q.kind == Queued::Kind::Note; }),
                              g.queue.end());
                enqueue({Queued::Kind::Note, i, s.map});
                break;
            }
        }
    }
}

const char *modeValue(Mode mode)
{
    return mode == Mode::Off ? "off" : mode == Mode::All ? "all" : "missable";
}

void install(PS2Runtime &runtime)
{
#if defined(TOA_REGION_JP) && TOA_REGION_JP
    (void)runtime; // the panel has no glyphs for the Japanese text, and the table is USA data: always off
    return;
#else
    const char *value = std::getenv("PS2X_SIDEQUEST_MARKERS");
    const std::string_view v = value ? value : "";
    g.mode = v == "off" || v == "0" ? Mode::Off : v == "all" ? Mode::All : Mode::Missable;
    if (!v.empty() && v != "off" && v != "0" && v != "all" && v != "missable")
        std::fprintf(stderr, "[sidequests] SideQuestMarkers=%s is not off, missable or all: missable\n", value);
    g.ram = runtime.memory().getRDRAM();
    g.installed = g.ram != nullptr;
    const char *log = std::getenv("PS2X_SIDEQUEST_LOG");
    g.log = log && *log == '1';
    size_t ship = 0u;
    for (const tb::Row &row : tb::kRows)
        ship += row.ship ? 1u : 0u;
    std::fprintf(stderr, "[sidequests] %s (%zu of %zu quests in the table)\n", modeValue(g.mode), ship, kRows);
#endif
}

bool available() { return g.installed; }
Mode mode() { return g.installed ? g.mode : Mode::Off; }

void setMode(Mode mode)
{
    if (!g.installed || mode == g.mode)
        return;
    std::fprintf(stderr, "[sidequests] %s -> %s (panel)\n", modeValue(g.mode), modeValue(mode));
    g.mode = mode;
    resetTold(false); // the new set is told from the start (after the panel closes)
    g.haveCommitted = false;
    g.haveLast = false;
    if (mode == Mode::Off)
        return;
    // on (from Off, or Missable <-> All) with the game held by the panel: evaluate now, so the panel lists what is open
    // at once
    Sample a, b;
    if (take(g.ram, a) && take(g.ram, b) && a == b && a.game && a.p != 0u)
    {
        Reader r{g.ram};
        resolveNames(r);
        g.committed = a;
        g.haveCommitted = true;
        g.last = a;
        g.haveLast = true;
        evaluate(a);
    }
}

void frame()
{
    if (!g.installed || g.mode == Mode::Off)
        return;
    const Clock::time_point t0 = Clock::now();
    const double dt = g.lastFrame == Clock::time_point{} ? 0.0 : std::min(0.25, std::chrono::duration<double>(t0 - g.lastFrame).count());
    g.lastFrame = t0;

    Sample a, b;
    const bool okA = take(g.ram, a), okB = take(g.ram, b);
    bool agreed = okA && okB && a == b;
    if (!agreed)
        ++g.cost.torn;
    if (agreed && a.game)
    {
        // stable for two frames in a row (a load rewrites flags and variables in one burst): commit
        const bool stable = g.haveLast && g.last.p == a.p && g.last.map == a.map && g.last.story == a.story;
        const bool changed = !g.haveCommitted || g.committed.p != a.p || g.committed.map != a.map || g.committed.story != a.story;
        if (stable && changed && a.p != 0u)
        {
            Reader r{g.ram};
            resolveNames(r);
            g.committed = a;
            g.haveCommitted = true;
            evaluate(a);
        }
        else if (stable && changed && a.p == 0u)
        {
            g.committed = a; // title / New Game+ re-init: nothing open; a later rise is not "progress went back"
            g.haveCommitted = true;
            resetTold();
            g.lastP = 0u;
        }
    }
    if (agreed)
    {
        g.last = a;
        g.haveLast = true;
    }
    // messages: only after a stretch of free control; time counts only while one is on screen
    const bool control = agreed ? a.control : false;
    if (control && !g.controlNow)
        g.controlSince = t0;
    g.controlNow = control;
    const bool settled = control && std::chrono::duration<double>(t0 - g.controlSince).count() >= kControlSettle;
    // drop fronts that no longer apply, in one loop: a note whose map was left (even while on screen), and
    // a waiting toast whose quest is no longer open (done or missed meanwhile)
    while (!g.queue.empty())
    {
        const Queued &f = g.queue.front();
        const bool leftMap = f.kind == Queued::Kind::Note && agreed && a.map != f.map;
        const bool stale = !g.showing && f.kind != Queued::Kind::Note && g.status[f.row] != tb::Status::Open &&
                           g.status[f.row] != tb::Status::LastChance;
        if (!leftMap && !stale)
            break;
        g.queue.pop_front();
        g.showing = false;
    }
    if (!g.queue.empty())
    {
        Queued &q = g.queue.front();
        if (settled)
        {
            if (!g.showing)
            {
                g.showing = true;
                ++g.serial;
                if (g.log)
                    std::fprintf(stderr, "[sidequests] show %s row %u\n",
                                 q.kind == Queued::Kind::Note ? "note" : q.kind == Queued::Kind::LastChance ? "last chance" : "available",
                                 tb::kRows[q.row].quest);
            }
            q.shown += dt;
            if (q.shown >= (q.kind == Queued::Kind::Note ? kNoteSeconds : kToastSeconds))
            {
                g.queue.pop_front();
                g.showing = false;
            }
        }
        else if (g.showing)
        {
            g.showing = false; // a talk, event, menu or battle: off at once
            if (q.shown >= kShownEnough)
                g.queue.pop_front();
        }
    }
    const uint64_t ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count());
    ++g.cost.frames;
    g.cost.totalNs += ns;
    g.cost.worstNs = std::max(g.cost.worstNs, ns);
    if (g.log && t0 >= g.costAt)
    {
        if (g.costAt != Clock::time_point{})
            std::fprintf(stderr, "[sidequests] cost: %llu frames, mean %.0f ns, worst %llu ns, %llu evaluations, %llu torn\n",
                         static_cast<unsigned long long>(g.cost.frames), double(g.cost.totalNs) / double(std::max<uint64_t>(1u, g.cost.frames)),
                         static_cast<unsigned long long>(g.cost.worstNs), static_cast<unsigned long long>(g.cost.evals),
                         static_cast<unsigned long long>(g.cost.torn));
        g.costAt = t0 + std::chrono::seconds(10);
    }
}

Message message()
{
    Message m;
    if (!g.installed || g.mode == Mode::Off || !g.showing || g.queue.empty())
        return m;
    const Queued &q = g.queue.front();
    const size_t i = q.row;
    m.serial = g.serial;
    switch (q.kind)
    {
    case Queued::Kind::Available:
        m.title = "Side quest available";
        m.body = g.name[i] + " - " + g.place[i];
        break;
    case Queued::Kind::LastChance:
        m.title = "Last chance";
        m.body = g.name[i] + " - closes at the next story event";
        m.lastChance = true;
        break;
    case Queued::Kind::Note:
        m.title = "Side quest here";
        m.body = g.name[i];
        m.note = true;
        break;
    }
    return m;
}

std::vector<Entry> list()
{
    std::vector<Entry> out;
    if (!g.installed || g.mode == Mode::Off || !g.haveCommitted || g.committed.p == 0u)
        return out;
    for (int pass = 0; pass < 4; ++pass)
        for (size_t i = 0; i < kRows; ++i)
        {
            const tb::Row &row = tb::kRows[i];
            const tb::Status s = g.status[i];
            const bool open = s == tb::Status::Open;
            const bool take = pass == 0   ? s == tb::Status::LastChance
                              : pass == 1 ? open && row.missable
                              : pass == 2 ? open && !row.missable
                                          : s == tb::Status::Done;
            if (!take || !shown(row) || !rowReady(i))
                continue;
            if (s == tb::Status::Done)
            {
                // done: listed only while P is still inside one of its windows (what the player just did)
                bool inside = false;
                for (const tb::Range &r : row.range)
                    inside = inside || (r.to != 0u && g.committed.p >= r.from && g.committed.p <= r.to);
                if (!inside)
                    continue;
            }
            Entry e;
            e.status = s == tb::Status::LastChance ? Entry::Status::LastChance
                       : s == tb::Status::Done     ? Entry::Status::Done
                       : row.missable              ? Entry::Status::Missable
                                                   : Entry::Status::Open;
            e.name = g.name[i];
            e.place = g.place[i];
            e.missable = row.missable;
            out.push_back(std::move(e));
        }
    return out;
}

bool inGame() { return g.installed && g.haveCommitted && g.committed.p != 0u; }

Cost cost() { return g.cost; }
}
