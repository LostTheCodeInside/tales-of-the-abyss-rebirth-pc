#include "side_quests.h"

#include "main_quest_table.h"
#include "side_quests_table.h"

#include "fmv/disc.h"
#if defined(TOA_REGION_JP) && TOA_REGION_JP
#include "overlay/noto_jp.h"
#endif
#include "overlay/panel_raster.h"
#include "ps2_runtime.h"
#include "runtime/ps2_cd_image.h"

#include <algorithm>
#include <atomic>
#include <array>
#include <bitset>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string_view>
#include <utility>

// Guest layout (USA SLUS-21386, sq-markers-070 flags.md): G = *(u32*)0x5D7808 (0x4E148 bytes, allocated once at boot):
// G+0x58 story flags (0x200 bytes), G+0x3AC u16 mode (6 field, 9 world map), G+0x690 the characters (0x350 bytes each,
// Luke first; +0x14 u32 owned titles). Script variables: *(u32*)0x5F4FC0, 4096 x 8
// bytes (u8 0, u8 type, u16, u32 value); variable 0x88 = scenario progress P. *(s32*)0x5D7AE0 current map, *(u32*)0x5D7AE4
// field map object (+0x264 event lock, +8 bit 0 talk), *(u32*)0x638A04 camp menu open, G+0x3C4 the map being entered.
// Map table *(u32*)0x5D7B10: 650 x 20 bytes, +4 display name. Title table: 7 pointers at 0x567F70 (Luke .. Asch), each to
// a run of (u32 id from 1, char *name, char *description). The Japanese disc has the same tables at its own addresses
// (region_jp.h); its text is Shift-JIS.
namespace toa::side_quests
{
namespace
{
    using Clock = std::chrono::steady_clock;
    namespace tb = table;

    constexpr uint32_t kGamePtr = TOA_A(0x5D7808u), kVarPtr = TOA_A(0x5F4FC0u);
    constexpr uint32_t kCurMap = TOA_A(0x5D7AE0u), kFieldMap = TOA_A(0x5D7AE4u);
    constexpr uint32_t kClears = TOA_A(0x615670u); // != 0: a cleared game is on the card (title_menu.cpp)
    constexpr uint32_t kMenuOpen = TOA_A(0x638A04u), kMapTable = TOA_A(0x5D7B10u), kTitleRuns = TOA_A(0x567F70u);
    constexpr uint32_t kCharactersOff = 0x690u, kCharacterSize = 0x350u, kTitlesOff = 0x14u;
    constexpr uint32_t kGameSize = 0x4E148u, kStoryOff = 0x58u, kPartyOff = 0x661u, kModeOff = 0x3ACu, kNextMapOff = 0x3C4u;
    constexpr uint32_t kVarCount = 4096u, kProgressVar = 0x88u, kNgPlusFlag = 2013u;
    constexpr uint32_t kLockOff = 0x264u, kTalkOff = 0x8u;
    constexpr uint32_t kMapCount = 650u, kTitleMap = 648u, kWorldMap = 8000u;
    constexpr uint32_t kNoMap = 0xFFFFFFu; // the current map while a door changes it (some 11 ticks)
    constexpr uint32_t kModeField = 6u, kModeWorldMap = 9u;
    constexpr size_t kGroupFrom = 3u; // this many new quests waiting to be told: one message for all
    constexpr double kControlSettle = 1.0; // s of free control before a message shows
    constexpr double kToastSeconds = 4.0, kNoteSeconds = 3.0, kShownEnough = 2.5;
    constexpr double kNoteEnough = 1.0; // a note cut off by a door after this long is not shown again behind it

    bool inRam(uint32_t at, uint32_t size) { return at >= 0x100000u && at < PS2_RAM_SIZE && size <= PS2_RAM_SIZE - at; }

#if defined(TOA_REGION_JP) && TOA_REGION_JP
    // A Shift-JIS name, kept in the disc's own code; empty on control codes (furigana among them) or a broken pair.
    std::string shiftJis(const uint8_t *p, size_t n)
    {
        std::string out;
        for (size_t i = 0; i < n && p[i]; ++i)
        {
            const uint8_t c = p[i];
            if (c == 0x0Du && i + 2u < n) // the reading of the next characters: their number, its length, its characters
            {
                i += 2u + 2u * p[i + 2u];
                continue;
            }
            if (c < 0x20u || c == 0x7Fu || c == 0x80u || c == 0xA0u || c > 0xFCu)
                return {};
            out.push_back(char(c));
            if (c < 0x81u || (c > 0xA0u && c < 0xE0u))
                continue; // one byte
            if (++i >= n || p[i] < 0x40u || p[i] == 0x7Fu || p[i] > 0xFCu)
                return {};
            out.push_back(char(p[i]));
        }
        return out;
    }

    // Such a name as UTF-8, through the pairs that come with the panel's Japanese font; empty when a character is not
    // among them (the font has no picture for it either).
    std::string utf8Name(const std::string &name)
    {
        std::string out;
        for (size_t i = 0; i < name.size(); ++i)
        {
            uint32_t c = uint8_t(name[i]);
            if (c < 0x80u)
            {
                out.push_back(char(c));
                continue;
            }
            if ((c < 0xA1u || c >= 0xE0u) && i + 1u < name.size())
                c = c << 8 | uint8_t(name[++i]);
            const auto *pair = std::find_if(std::begin(toa::overlay::kJpChars), std::end(toa::overlay::kJpChars),
                                            [&](const toa::overlay::JpChar &p) { return p.shiftJis == c; });
            if (pair == std::end(toa::overlay::kJpChars))
                return {};
            const uint32_t u = pair->unicode;
            if (u < 0x800u)
                out.push_back(char(0xC0u | u >> 6));
            else
            {
                out.push_back(char(0xE0u | u >> 12));
                out.push_back(char(0x80u | (u >> 6 & 0x3Fu)));
            }
            out.push_back(char(0x80u | (u & 0x3Fu)));
        }
        return out;
    }
#endif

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
        // A NUL-ended Latin-1 string of at most 64 printable bytes, as UTF-8 (JP: Shift-JIS as it is); empty on anything
        // else.
        std::string text(uint32_t at)
        {
            at &= 0x1FFFFFFu;
            if (at == 0u || !inRam(at, 1u))
                return {};
#if defined(TOA_REGION_JP) && TOA_REGION_JP
            const size_t room = std::min<size_t>(65u, PS2_RAM_SIZE - at);
            return std::memchr(ram + at, 0, room) ? shiftJis(ram + at, room) : std::string{};
#else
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
#endif
        }
    };

#if !(defined(TOA_REGION_JP) && TOA_REGION_JP)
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
#endif

    // One sample of what the reader needs, taken twice per frame (torn reads: both must agree).
    struct Sample
    {
        bool game = false;    // G and the variable table are set up
        bool control = false; // field or world map, free control (no event, talk, camp menu, map load)
        uint32_t map = 0u, mode = 0u;
        tb::Facts facts;
        bool operator==(const Sample &o) const = default;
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
        s.facts.p = r.u8(entry + 1u) == 2u ? r.u32(entry + 4u) : 0u; // type 2 = int
        s.facts.cleared = r.u32(kClears) != 0u;
        for (uint32_t c = 0u; c < tb::kCharacters; ++c)
            s.facts.titles[c] = r.u32(game + kCharactersOff + c * kCharacterSize + kTitlesOff);
        std::memcpy(s.facts.story.data(), ram + game + kStoryOff, tb::kStoryBytes);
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
            Group, // several new quests
            Note,
        } kind;
        size_t quest = 0u, part = 0u;
        uint32_t area = 0u;                     // Note: the place it belongs to
        std::bitset<tb::kQuestCount> quests{};  // Group: which
        size_t count = 0u;                      // Group: how many were open when it came on screen
        double shown = 0.0;
    };

    struct Town
    {
        std::string name;  // as the panel draws it
        uint32_t id = 0u;  // the same for all maps of a town (0: the map has no name)
        uint32_t area = 0u; // the same for all maps of a place, its houses and castle with names of their own too (0: none)
        bool drawn = false; // the panel's fonts have all of it
    };

    struct State
    {
        bool installed = false;
        Mode mode = Mode::Off;
        const uint8_t *ram = nullptr;
        // names (resolved once; empty: not readable, the quest is not shown)
        bool discRead = false, townsRead = false, namesSaid = false;
        std::array<std::string, tb::kQuestCount> name{};
        std::array<bool, tb::kQuestCount> nameTried{}, readyTried{}, ready{};
        std::array<Town, kMapCount> town{};
        // reader
        Sample last{};           // the previous frame's agreed sample
        bool haveLast = false;
        Sample committed{};      // stable for two frames: what the quest states come from
        bool haveCommitted = false;
        tb::Result now{};
        std::array<bool, tb::kQuestCount> toldOpen{};
        std::array<bool, tb::kPartCount> toldLast{};
        uint32_t lastP = 0u;
        bool lastNgPlus = false;
        std::vector<uint32_t> noted; // the places (Town::area) whose note was due since the world map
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

    bool shown(size_t q) { return g.mode == Mode::All || (g.mode == Mode::Missable && g.now.quest[q].missable); }
    bool isOpen(tb::Status s) { return s == tb::Status::Open || s == tb::Status::LastChance; }
    uint32_t townOf(uint32_t map) { return map < kMapCount ? g.town[map].id : 0u; }
    uint32_t areaOf(uint32_t map) { return map < kMapCount ? g.town[map].area : 0u; }

    size_t openCount(const std::bitset<tb::kQuestCount> &quests)
    {
        size_t n = 0u;
        for (size_t q = 0; q < tb::kQuestCount; ++q)
            n += quests[q] && isOpen(g.now.quest[q].status) ? 1u : 0u;
        return n;
    }

    // The part to show for an open quest: one in its last chance, else one in this town, else the first open one.
    size_t openPart(size_t q)
    {
        const uint32_t here = townOf(g.committed.map);
        size_t best = tb::kFirst[q];
        int rank = 0;
        for (size_t i = tb::kFirst[q]; i < tb::kFirst[q + 1u]; ++i)
        {
            const int r = g.now.part[i] == tb::Status::LastChance                                 ? 3
                          : g.now.part[i] != tb::Status::Open                                     ? 0
                          : here != 0u && townOf(tb::kParts[i].place) == here                     ? 2
                                                                                                  : 1;
            if (r > rank)
                best = i, rank = r;
        }
        return best;
    }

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
            for (size_t i = 0; i < tb::kQuestCount; ++i)
            {
                const tb::Name &name = tb::kQuests[i].name;
                if (name.kind != kind || name.id >= count)
                    continue;
                const uint64_t rec = uint64_t(first) + uint64_t(name.id) * 0x3Cu;
                if (rec + 4u > data.size())
                    continue;
                uint32_t at = 0u;
                std::memcpy(&at, data.data() + rec, 4u);
                if (at == 0u || at >= data.size())
                    continue;
#if defined(TOA_REGION_JP) && TOA_REGION_JP
                g.name[i] = utf8Name(shiftJis(data.data() + at, std::min<size_t>(64u, data.size() - at)));
#else
                g.name[i] = latin1(data.data() + at, std::min<size_t>(64u, data.size() - at));
#endif
            }
        }
    }

    // The map whose name has the town in front, and whether two towns are the same one.
#if defined(TOA_REGION_JP) && TOA_REGION_JP
    // St. Binah and Belkend: maps with the town second or left out; 596: the palace's room in Grand Chokmah.
    uint32_t townMap(uint32_t map) { return map == 485u || map == 486u ? 465u : map == 458u ? 455u : map == 596u ? 594u : map; }
    // Many maps carry a byname in front of the town. 483, 484: the fallen St. Binah, not the town.
    bool sameTown(const std::string &a, const std::string &b, uint32_t map)
    {
        return a == b || (map != 483u && map != 484u && (a.ends_with(b) || b.ends_with(a)));
    }
#else
    uint32_t townMap(uint32_t map) { return map; }
    bool sameTown(const std::string &a, const std::string &b, uint32_t) { return a == b; }
#endif

    // A quest shows once its name and its towns were read and the panel's fonts can draw them (a disc whose text has other
    // characters hides the quest instead of drawing boxes).
    bool questReady(size_t q)
    {
        if (g.name[q].empty() || !g.townsRead)
            return false;
        if (!g.readyTried[q])
        {
            g.readyTried[q] = true;
            g.ready[q] = toa::overlay::panelCovers(g.name[q]);
            for (size_t i = tb::kFirst[q]; i < tb::kFirst[q + 1u]; ++i)
                g.ready[q] = g.ready[q] && g.town[tb::kParts[i].place].drawn;
            if (!g.ready[q])
                std::fprintf(stderr, "[sidequests] quest %u: a name is missing or has characters the panel font lacks: hidden\n", tb::kQuests[q].number);
        }
        return g.ready[q];
    }

    void resolveNames(Reader &r)
    {
        if (!g.discRead)
            readDiscNames();
        for (size_t i = 0; i < tb::kQuestCount; ++i)
        {
            const tb::Name &name = tb::kQuests[i].name;
            if (g.nameTried[i] || (name.kind != tb::NameKind::Title && name.kind != tb::NameKind::Text))
                continue;
            g.nameTried[i] = true;
            if (name.kind == tb::NameKind::Text)
            {
                g.name[i] = name.text;
                continue;
            }
            const uint32_t run = r.u32(kTitleRuns + 4u * name.character) & 0x1FFFFFFu;
            for (uint32_t k = 0u; k < 40u && run != 0u && inRam(run + 12u * k, 12u); ++k)
            {
                const uint32_t id = r.u32(run + 12u * k);
                if (id != k + 1u)
                    break; // the run ended
                if (id == name.id)
                {
                    g.name[i] = r.text(r.u32(run + 12u * k + 4u));
#if defined(TOA_REGION_JP) && TOA_REGION_JP
                    g.name[i] = utf8Name(g.name[i]);
#endif
                    break;
                }
            }
        }
        const uint32_t table = r.u32(kMapTable) & 0x1FFFFFFu;
        if (!g.townsRead && table != 0u && inRam(table, kMapCount * 20u))
        {
            g.townsRead = true;
            std::vector<std::string> seen; // the towns so far, as the disc has them
            for (uint32_t map = 0u; map < kMapCount; ++map)
            {
                // the disc's own map name starts with its place: cap_t00e, cap_i05_01 = Baticul and its castle
                const std::string file = r.text(r.u32(table + 20u * map));
                if (file.size() > 4u && file[3] == '_')
                    g.town[map].area = uint32_t(uint8_t(file[0])) << 16 | uint32_t(uint8_t(file[1])) << 8 | uint8_t(file[2]);
                std::string place = r.text(r.u32(table + 20u * townMap(map) + 4u));
#if defined(TOA_REGION_JP) && TOA_REGION_JP
                if (const size_t space = std::min(place.find("\x81\x40"), place.find(' ')); space != std::string::npos)
                    place.resize(space); // the (full-width) space between the town and the part of it
#else
                if (const size_t comma = place.find(','); comma != std::string::npos)
                    place.resize(comma); // "Chesedonia, Malkuth" -> the town
#endif
                if (place.empty())
                    continue;
                const auto at = std::find_if(seen.begin(), seen.end(), [&](const std::string &s) { return sameTown(s, place, map); });
                Town &town = g.town[map];
                town.id = static_cast<uint32_t>(at - seen.begin()) + 1u;
                if (at == seen.end())
                    seen.push_back(place);
#if defined(TOA_REGION_JP) && TOA_REGION_JP
                place = utf8Name(place);
#endif
                town.drawn = !place.empty() && toa::overlay::panelCovers(place);
                town.name = std::move(place);
            }
#if defined(TOA_REGION_JP) && TOA_REGION_JP
            std::vector<std::string> plain(seen.size() + 1u); // one form per town: the one without the byname
            for (const Town &t : g.town)
                if (t.drawn && (plain[t.id].empty() || t.name.size() < plain[t.id].size()))
                    plain[t.id] = t.name;
            for (Town &t : g.town)
                if (t.drawn)
                    t.name = plain[t.id];
#endif
        }
        r.ok = true; // a name that could not be read only hides its quest
        if (!g.namesSaid && g.townsRead)
        {
            g.namesSaid = true;
            size_t ready = 0u;
            for (size_t i = 0; i < tb::kQuestCount; ++i)
                ready += questReady(i) ? 1u : 0u;
            std::fprintf(stderr, "[sidequests] names read: %zu of %zu quests can be shown\n", ready, tb::kQuestCount);
        }
    }

    void enqueue(Queued q)
    {
        using Kind = Queued::Kind;
        const auto waiting = [] { return g.queue.begin() + (g.showing && !g.queue.empty() ? 1 : 0); }; // behind the one on screen
        // never the same quest twice; a last chance replaces that quest's "available"
        for (auto it = g.queue.begin(); it != g.queue.end(); ++it)
            if (it->kind != Kind::Group && it->quest == q.quest)
            {
                if (q.kind == Kind::LastChance && it->kind != Kind::LastChance)
                {
                    *it = q;
                    if (g.showing && it == g.queue.begin())
                        g.showing = false; // on screen: shown again as the last chance (new serial, full time)
                }
                return;
            }
        const auto count = [&](Kind kind) { return std::count_if(waiting(), g.queue.end(), [kind](const Queued &w) { return w.kind == kind; }); };
        const auto group = std::find_if(waiting(), g.queue.end(), [](const Queued &w) { return w.kind == Kind::Group; });
        if (group != g.queue.end() && q.kind != Kind::Note)
        {
            group->quests.set(q.quest, q.kind == Kind::Available);
            if (q.kind == Kind::Available)
                return;
        }
        else if (q.kind == Kind::Available && size_t(count(Kind::Available)) + 1u >= kGroupFrom)
        {
            q.kind = Kind::Group;
            q.quests.set(q.quest);
            g.queue.erase(std::remove_if(waiting(), g.queue.end(),
                                         [&q](const Queued &w)
                                         {
                                             if (w.kind == Kind::Available)
                                                 q.quests.set(w.quest);
                                             return w.kind == Kind::Available;
                                         }),
                          g.queue.end());
        }
        // last chances go before the new quests, those before the note
        auto at = waiting();
        while (at != g.queue.end() && (q.kind == Kind::LastChance ? at->kind == Kind::LastChance : q.kind == Kind::Note || at->kind != Kind::Note))
            ++at;
        g.queue.insert(at, q);
    }

    void resetTold(bool statuses = true)
    {
        g.toldOpen.fill(false);
        g.toldLast.fill(false);
        if (statuses)
            g.now = tb::Result{};
        g.queue.clear();
        g.showing = false;
        g.noted.clear();
    }

    void evaluate(const Sample &s)
    {
        ++g.cost.evals;
        const uint32_t p = s.facts.p;
        const bool ngPlus = tb::has(s.facts, kNgPlusFlag);
        if (p < g.lastP || (ngPlus && !g.lastNgPlus))
        {
            if (g.log)
                std::fprintf(stderr, "[sidequests] progress went back (%u -> %u%s): markers start over\n", g.lastP, p,
                             ngPlus && !g.lastNgPlus ? ", New Game+" : "");
            resetTold();
        }
        g.lastP = p;
        g.lastNgPlus = ngPlus;
        const tb::Result before = std::exchange(g.now, tb::evaluate(s.facts));
        for (size_t q = 0; q < tb::kQuestCount; ++q)
        {
            const tb::QuestState &now = g.now.quest[q];
            if (g.log && !(now == before.quest[q]))
                std::fprintf(stderr, "[sidequests] quest %u: %d -> %d, %u of %u parts done (P %u)\n", tb::kQuests[q].number,
                             int(before.quest[q].status), int(now.status), now.done, tb::kQuests[q].parts, p);
            if (!isOpen(now.status) || !shown(q) || !questReady(q))
                continue;
            const size_t part = openPart(q);
            bool lastNew = false;
            for (size_t i = tb::kFirst[q]; i < tb::kFirst[q + 1u]; ++i)
                if (g.now.part[i] == tb::Status::LastChance && !std::exchange(g.toldLast[i], true))
                    lastNew = true;
            const bool openNew = !std::exchange(g.toldOpen[q], true);
            if (lastNew)
                enqueue({.kind = Queued::Kind::LastChance, .quest = q, .part = part});
            else if (openNew && now.done == 0u && now.status == tb::Status::Open) // no message for the next part of a quest
                enqueue({.kind = Queued::Kind::Available, .quest = q, .part = part});
        }
        // the note on entering a place: its most urgent open quest, once until the world map is reached again. Its houses and
        // the areas behind its doors (Daath and the headquarters under it) do not start it over.
        const uint32_t area = areaOf(s.map);
        if (s.map >= kWorldMap && s.map != kNoMap)
            g.noted.clear();
        if (area != 0u && std::find(g.noted.begin(), g.noted.end(), area) == g.noted.end())
        {
            g.noted.push_back(area);
            size_t best = 0u, bestPart = 0u;
            int rank = 0;
            for (size_t q = 0; q < tb::kQuestCount; ++q)
                for (size_t i = tb::kFirst[q]; i < tb::kFirst[q + 1u]; ++i)
                {
                    const int r = !isOpen(g.now.part[i]) || areaOf(tb::kParts[i].place) != area ? 0
                                  : g.now.part[i] == tb::Status::LastChance                    ? 3
                                  : g.now.quest[q].missable                                    ? 2
                                                                                               : 1;
                    if (r > rank && shown(q) && questReady(q))
                        best = q, bestPart = i, rank = r;
                }
            if (rank != 0)
            {
                // a stale note of another place goes
                g.queue.erase(std::remove_if(g.queue.begin() + (g.showing && !g.queue.empty() ? 1 : 0), g.queue.end(),
                                             [](const Queued &q) { return q.kind == Queued::Kind::Note; }),
                              g.queue.end());
                enqueue({.kind = Queued::Kind::Note, .quest = best, .part = bestPart, .area = area});
            }
        }
    }

    // openPlaces(): written here (main thread), read by the game thread
    std::mutex g_placesLock;
    std::vector<Place> g_places;
    std::atomic<uint32_t> g_placesSerial{1u};
    void publishPlaces()
    {
        std::vector<Place> now;
        if (g.installed && g.mode != Mode::Off && g.haveCommitted && g.committed.facts.p != 0u)
            for (int pass = 0; pass < 3; ++pass)
                for (size_t q = 0; q < tb::kQuestCount; ++q)
                    for (size_t i = tb::kFirst[q]; i < tb::kFirst[q + 1u]; ++i)
                    {
                        const uint16_t map = tb::kParts[i].place;
                        const bool last = g.now.part[i] == tb::Status::LastChance, open = g.now.part[i] == tb::Status::Open;
                        if ((pass == 0 ? !last : !open || g.now.quest[q].missable != (pass == 1)) || !shown(q) || !questReady(q))
                            continue;
                        if (std::none_of(now.begin(), now.end(), [map](const Place &p) { return p.map == map; }))
                            now.push_back({map, last});
                    }
        const std::lock_guard<std::mutex> lock(g_placesLock);
        if (std::equal(now.begin(), now.end(), g_places.begin(), g_places.end(),
                       [](const Place &a, const Place &b) { return a.map == b.map && a.lastChance == b.lastChance; }))
            return;
        g_places = std::move(now);
        g_placesSerial.fetch_add(1u, std::memory_order_release);
    }
}

uint32_t openPlaces(std::vector<Place> &out, uint32_t seen)
{
    if (g_placesSerial.load(std::memory_order_acquire) == seen)
        return seen;
    const std::lock_guard<std::mutex> lock(g_placesLock);
    out = g_places;
    return g_placesSerial.load(std::memory_order_relaxed);
}

bool steps(Steps &out)
{
    static_assert(area_goals::kSideQuestParts == tb::kPartCount && tb::kPartCount < area_goals::kStory && tb::kQuestCount < area_goals::kStory); // made for this kParts
    Sample now;
    if (!g.installed || !take(g.ram, now) || now.facts.p == 0u)
        return false;
    out.progress = now.facts.p;
    static_assert(tb::kStoryBytes * 8u == uint32_t(area_goals::kParty) && std::tuple_size_v<decltype(out.flags)> == tb::kStoryBytes + 1u);
    std::copy(now.facts.story.begin(), now.facts.story.end(), out.flags.begin());
    Reader r{g.ram};
    const uint32_t party = (r.u32(kGamePtr) & 0x1FFFFFFu) + kPartyOff; // take() has checked it
    out.flags.back() = 0u;
    for (uint32_t i = 0u; i < tb::kCharacters; ++i)
        if (const uint8_t who = r.u8(party + i); who >= 1u && who <= tb::kCharacters)
            out.flags.back() |= uint8_t(1u << who);
    out.parts.clear();
    if (g.mode != Mode::Off && g.haveCommitted && g.committed.facts.p != 0u)
        for (size_t q = 0; q < tb::kQuestCount; ++q)
            for (size_t i = tb::kFirst[q]; i < tb::kFirst[q + 1u]; ++i)
                if (isOpen(g.now.part[i]) && shown(q) && questReady(q))
                    out.parts.push_back({uint8_t(i), g.now.part[i] == tb::Status::LastChance, uint8_t(q)});
    return true;
}

MainQuest mainQuestPlace()
{
    if (!g.installed)
        return {};
    Reader r{g.ram};
    const uint32_t vars = r.u32(kVarPtr) & 0x1FFFFFFu, entry = vars + kProgressVar * 8u;
    if (!r.ok || !inRam(vars, kVarCount * 8u) || r.u8(entry + 1u) != 2u) // before the game's init; type 2 = int
        return {};
    const tb::Goal goal = tb::goalAt(r.u32(entry + 4u));
    return {goal.place, (goal.maps & 1u) != 0u, (goal.maps & 2u) != 0u};
}

const char *modeValue(Mode mode)
{
    return mode == Mode::Off ? "off" : mode == Mode::All ? "all" : "missable";
}

void install(PS2Runtime &runtime)
{
    const char *value = std::getenv("PS2X_SIDEQUEST_MARKERS");
    const std::string_view v = value ? value : "";
    g.mode = v == "off" || v == "0" ? Mode::Off : v == "all" ? Mode::All : Mode::Missable;
    if (!v.empty() && v != "off" && v != "0" && v != "all" && v != "missable")
        std::fprintf(stderr, "[sidequests] SideQuestMarkers=%s is not off, missable or all: missable\n", value);
    g.ram = runtime.memory().getRDRAM();
    g.installed = g.ram != nullptr;
    const char *log = std::getenv("PS2X_SIDEQUEST_LOG");
    g.log = log && *log == '1';
    std::fprintf(stderr, "[sidequests] %s (%zu quests, %zu parts in the table)\n", modeValue(g.mode), tb::kQuestCount, tb::kPartCount);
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
    publishPlaces(); // nothing until the evaluation below
    if (mode == Mode::Off)
        return;
    // on (from Off, or Missable <-> All) with the game held by the panel: evaluate now, so the panel lists what is open
    // at once (a switch between the two on modes left the list empty until the panel closed)
    Sample a, b;
    if (take(g.ram, a) && take(g.ram, b) && a == b && a.game && a.facts.p != 0u)
    {
        Reader r{g.ram};
        resolveNames(r);
        g.committed = a;
        g.haveCommitted = true;
        g.last = a;
        g.haveLast = true;
        evaluate(a);
        publishPlaces();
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
        const bool stable = g.haveLast && g.last.map == a.map && g.last.facts == a.facts;
        const bool changed = !g.haveCommitted || g.committed.map != a.map || !(g.committed.facts == a.facts);
        if (stable && changed && a.facts.p != 0u)
        {
            Reader r{g.ram};
            resolveNames(r);
            g.committed = a;
            g.haveCommitted = true;
            evaluate(a);
            publishPlaces();
        }
        else if (stable && changed && a.facts.p == 0u)
        {
            g.committed = a; // title / New Game+ re-init: nothing open; a later rise is not "progress went back"
            g.haveCommitted = true;
            resetTold();
            g.lastP = 0u;
            publishPlaces();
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
    // drop fronts that no longer apply, in one loop: a note whose place was left (even while on screen), and a waiting
    // toast whose part is no longer open (done or missed meanwhile)
    while (!g.queue.empty())
    {
        const Queued &f = g.queue.front();
        const bool left = f.kind == Queued::Kind::Note && agreed && a.map != kNoMap && areaOf(a.map) != f.area;
        const bool stale = !g.showing && f.kind != Queued::Kind::Note &&
                           (f.kind == Queued::Kind::Group ? openCount(f.quests) == 0u : !isOpen(g.now.part[f.part]));
        if (!left && !stale)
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
                q.count = openCount(q.quests);
                if (g.log)
                    std::fprintf(stderr, "[sidequests] show %s %zu\n",
                                 q.kind == Queued::Kind::Note         ? "note: quest"
                                 : q.kind == Queued::Kind::LastChance ? "last chance: quest"
                                 : q.kind == Queued::Kind::Group      ? "new quests:"
                                                                      : "available: quest",
                                 q.kind == Queued::Kind::Group ? q.count : size_t(tb::kQuests[q.quest].number));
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
            if (q.shown >= (q.kind == Queued::Kind::Note ? kNoteEnough : kShownEnough))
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
    m.serial = g.serial;
    switch (q.kind)
    {
    case Queued::Kind::Available:
        m.title = "Side quest available";
        m.body = g.name[q.quest] + " - " + g.town[tb::kParts[q.part].place].name;
        break;
    case Queued::Kind::LastChance:
        m.title = "Last chance";
        m.body = g.name[q.quest] + " - closes at the next story event";
        m.lastChance = true;
        break;
    case Queued::Kind::Group:
        m.title = std::to_string(q.count) + (q.count == 1u ? " new side quest" : " new side quests");
        m.body = "The list is in the port settings, Side quests";
        break;
    case Queued::Kind::Note:
        m.title = "Side quest here";
        m.body = g.name[q.quest];
        m.note = true;
        break;
    }
    return m;
}

std::vector<Entry> list(View view)
{
    using Is = Entry::Status;
    std::vector<Entry> out;
    if (!g.installed || g.mode == Mode::Off || !g.haveCommitted || g.committed.facts.p == 0u)
        return out;
    const uint32_t here = townOf(g.committed.map);
    for (size_t q = 0; q < tb::kQuestCount; ++q)
    {
        const tb::QuestState &s = g.now.quest[q];
        const bool inView = view == View::Open      ? isOpen(s.status)
                            : view == View::Waiting ? s.status == tb::Status::Waiting
                                                    : s.status == tb::Status::Done;
        if (!inView || !shown(q) || !questReady(q))
            continue;
        // the part whose town is shown: the open one, waiting: the next one, done: the last one done
        size_t part = openPart(q);
        if (view != View::Open)
            for (size_t i = tb::kFirst[q]; i < tb::kFirst[q + 1u]; ++i)
                if (g.now.part[i] == (view == View::Waiting ? tb::Status::NotYet : tb::Status::Done))
                {
                    part = i;
                    if (view == View::Waiting)
                        break;
                }
        Entry e;
        e.status = s.status == tb::Status::LastChance                               ? Is::LastChance
                   : view == View::Waiting                                          ? Is::Waiting
                   : view == View::Done                                             ? (s.done == tb::kQuests[q].parts ? Is::Done : Is::Over)
                   : s.missable                                                     ? Is::Missable
                   : here != 0u && townOf(tb::kParts[part].place) == here           ? Is::Here
                                                                                    : Is::Open;
        e.name = g.name[q];
        e.place = g.town[tb::kParts[part].place].name;
        e.done = s.done;
        e.parts = tb::kQuests[q].parts;
        out.push_back(std::move(e));
    }
    std::stable_sort(out.begin(), out.end(), [](const Entry &a, const Entry &b) { return a.status < b.status; });
    return out;
}

bool walking()
{
    Sample a, b;
    return g.installed && take(g.ram, a) && take(g.ram, b) && a == b && a.control;
}

bool inGame() { return g.installed && g.haveCommitted && g.committed.facts.p != 0u; }

Cost cost() { return g.cost; }
}
