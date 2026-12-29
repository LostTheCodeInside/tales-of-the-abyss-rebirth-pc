#include "ach_page.h"

#include "achievements.h"
#include "achievements_table.h"
#include "log_page.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace toa::ach_page
{
using namespace extras_menu::page;
namespace
{
    namespace ach = achievements;
    constexpr uint32_t kGroupCount = static_cast<uint32_t>(std::size(ach::kGroups));
    static_assert(kGroupCount == 7u); // a stamp each

    // The list's window, in its own units.
    constexpr int16_t kW = 358, kH = 267, kBoxY = kH + 5, kBoxH = 82, kBarH = kRowH * static_cast<int>(kRowsShown) - 12;
    constexpr float kBarX = kW - 16.0f, kBarY = kRow0 + 6.0f, kTextX = 16.0f, kTextMost = kW - 32.0f;
    constexpr Font kFont{0x11u, 0x14u};
    // Sprites: the scroll line and its handle, the arrows, the ticks, the progress line and what is done of it.
    constexpr uint32_t kTicks = 4u, kPart = kTicks + kRowsShown;
    // Texts: the names, then these.
    constexpr uint32_t kBandName = kRowsShown, kBandCount = kBandName + 1u, kLines = kBandCount + 1u, kMostLines = 3u, kStatus = kLines + kMostLines, kTextCount = kStatus + 1u;
    constexpr uint32_t kStringBytes = 0x60u; // a string each, on the game's heap

    // The stamps' window: x of the first stamp, left of it room for the postmark.
    constexpr float kStampX = 18.0f, kStampY = 8.0f, kStampStep = 36.0f, kUp4 = 4.0f;
    constexpr uint32_t kPlain = 0u, kPlainIcon = kGroupCount, kOpen = 2u * kGroupCount, kOpenIcon = 3u * kGroupCount, kPostmark = 4u * kGroupCount;
    struct Icon { int16_t picture, colours, u, v, size; };
    constexpr Icon kIcons[kGroupCount] = {{11, 0, 98, 74, 20}, {11, 0, 26, 98, 20}, {14, 2, 64, 0, 32}, {14, 13, 0, 64, 32}, {13, 4, 40, 0, 24}, {14, 5, 32, 32, 32}, {13, 5, 0, 104, 24}};
    constexpr float kIconSide = 28.0f; // the smaller ones are drawn this large

#ifdef TOA_REGION_JP
    constexpr bool kSjis = true;
#else
    constexpr bool kSjis = false;
#endif

    // --- what is shown ------------------------------------------------------------------------------------------------
    struct Entry
    {
        std::string name, text, status;
        bool earned = false;
        float part = -1.0f; // of the way; less than 0: no line
    };
    struct Group
    {
        std::vector<Entry> rows;
        std::string count;
    };
    std::array<Group, kGroupCount> g_groups; // the game's thread, like the page
    uint32_t g_earned = 0u;
    bool g_cheats = false;

    // The Japanese release knows Latin letters and numbers, but no signs of one byte.
    std::string letters(std::string_view s)
    {
        if (!kSjis)
            return std::string(s);
        std::string out;
        for (const char c : s)
        {
            constexpr std::string_view kSigns = ".,-':!?/&%()";
            constexpr const char *kWide[] = {"\x81\x44", "\x81\x43", "\x81\x7C", "\x81\x66", "\x81\x46", "\x81\x49", "\x81\x48", "\x81\x5E", "\x81\x95", "\x81\x93", "\x81\x69", "\x81\x6A"};
            static_assert(kSigns.size() == std::size(kWide));
            const size_t i = kSigns.find(c);
            if (i == std::string_view::npos)
                out += c;
            else
                out += kWide[i];
        }
        return out;
    }
    std::string number(uint32_t n)
    {
        std::string s = std::to_string(n);
        for (size_t i = s.size(); i > 3u; i -= 3u)
            s.insert(i - 3u, 1u, ',');
        return s;
    }
    std::string earnedAt(const ach::Seen &seen)
    {
        if (seen.old)
            return "Earlier save"; // as in the launcher
        const std::time_t at = static_cast<std::time_t>(seen.at);
        std::tm day{};
#ifdef _WIN32
        const bool ok = seen.at > 0 && localtime_s(&day, &at) == 0;
#else
        const bool ok = seen.at > 0 && localtime_r(&at, &day) != nullptr;
#endif
        if (!ok || day.tm_mon < 0 || day.tm_mon > 11)
            return "Earned";
        constexpr const char *kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
        char text[48];
        std::snprintf(text, sizeof text, "Earned %d %s %d", day.tm_mday, kMonths[day.tm_mon], day.tm_year + 1900);
        return text;
    }

    std::vector<std::string> wrap(const std::string &s, uint32_t font)
    {
        std::vector<std::string> lines(1);
        for (size_t i = 0u; i < s.size();)
        {
            const size_t end = std::min(s.find(' ', i), s.size());
            const std::string one = s.substr(i, end - i), longer = lines.back().empty() ? one : lines.back() + " " + one;
            if (lines.back().empty() || log_page::width(longer, font) <= kTextMost)
                lines.back() = longer;
            else
                lines.push_back(one);
            i = end + 1u;
        }
        return lines;
    }
    // The text in two lines; a long one in narrower letters, and only then in three lines, which sit closer.
    struct Fit
    {
        std::vector<std::string> lines;
        Font font = kFont;
        float y = 8.0f, step = 22.0f, status = 56.0f;
    };
    Fit fit(const std::string &s)
    {
        constexpr uint32_t kNarrowest = 14u;
        Fit f;
        for (uint32_t most = 2u; most <= kMostLines; ++most)
        {
            if (most == kMostLines)
                f.y = 4.0f, f.step = 18.0f, f.status = 60.0f, f.font.h = 18u;
            for (f.font.w = kFont.w; f.font.w >= kNarrowest; --f.font.w)
                if (f.lines = wrap(s, f.font.w); f.lines.size() <= most)
                    return f;
        }
        f.font.w = kNarrowest;
        while (f.lines.size() > kMostLines) // no text of the list is so long; addText makes the line narrower still
        {
            f.lines[kMostLines - 1u] += " " + f.lines[kMostLines];
            f.lines.erase(f.lines.begin() + kMostLines);
        }
        return f;
    }

    uint32_t group() { return std::min(get(kBAchGroup), kGroupCount - 1u); }
    uint32_t stringAt(uint32_t i) // an empty string when the game's heap had no room
    {
        const uint32_t base = get(kBAchText);
        return base == 0u ? kBlock + kBEmpty : base + i * kStringBytes;
    }
    void writeString(uint32_t i, const std::string &s)
    {
        if (get(kBAchText) == 0u)
            return;
        const uint32_t to = stringAt(i) & kRamMask;
        size_t n = 0u;
        while (n < s.size() && n + log_page::letterBytes(s, n) < kStringBytes)
            n += log_page::letterBytes(s, n);
        std::memset(g_ram + to, 0, kStringBytes);
        std::memcpy(g_ram + to, s.data(), n);
    }
    void addString(Run &run, uint32_t i, const std::string &s, float x, float y, Font font, Colour ink, float most)
    {
        run.steps.push_back([=] { writeString(i, s); return Call{}; });
        addTextAt(run, kAchList, i, [i] { return stringAt(i); }, x, y, font, ink, most);
    }
}

bool available() { return ach::seen().on; }

void readRows()
{
    const ach::Page now = ach::seen();
    g_groups = {};
    g_earned = 0u;
    g_cheats = now.cheats;
    std::array<uint32_t, kGroupCount> all{}, got{}, hidden{};
    for (const bool earnedOnes : {true, false}) // what is earned stands first
        for (uint32_t i = 0u; i < ach::kCount; ++i)
        {
            const ach::Row &row = ach::kRows[i];
            const ach::Seen seen = i < now.rows.size() ? now.rows[i] : ach::Seen{};
            if (seen.earned != earnedOnes)
                continue;
            ++all[row.group];
            got[row.group] += seen.earned ? 1u : 0u;
            if (!seen.earned && (row.hidden == ach::Hidden::UntilEarned || (row.hidden == ach::Hidden::UntilMet && !seen.met)))
            {
                ++hidden[row.group];
                continue;
            }
            Entry e{letters(row.name), letters(row.text), "", seen.earned};
            if (seen.earned)
                e.status = earnedAt(seen);
            else if (row.target > 1u)
            {
                const uint32_t have = std::min(seen.have, row.target);
                e.status = letters(number(have) + " of " + number(row.target));
                e.part = static_cast<float>(have) / static_cast<float>(row.target);
            }
            else if (!row.old)
                e.status = "Counts from now on"; // an earlier save cannot tell
            g_groups[row.group].rows.push_back(std::move(e));
        }
    for (uint32_t g = 0u; g < kGroupCount; ++g)
    {
        if (hidden[g] != 0u) // one row for all of them, without their names
            g_groups[g].rows.push_back({std::to_string(hidden[g]) + " hidden", letters("You see the name once you have earned it."), "", false});
        g_groups[g].count = std::to_string(got[g]) + " of " + std::to_string(all[g]);
        g_earned += got[g];
    }
}
uint32_t rowCount() { return static_cast<uint32_t>(g_groups[group()].rows.size()); }
uint32_t earned() { return g_earned; }
uint32_t total() { return ach::kCount; }
void turn(bool back)
{
    set(kBAchGroup, (group() + (back ? kGroupCount - 1u : 1u)) % kGroupCount);
    set(kBSel, 0u, kAch);
    set(kBTop, 0u, kAch);
}

Place listPlace() { return {kAchList, kX, kY}; }
Place stampPlace() { return {kAchStamps, kX + kW - kStampStep * static_cast<float>(kGroupCount) - 4.0f - kStampX, 26.0f - kStampY}; }

void addReset(Run &run, R5900Context *ctx)
{
    constexpr uint32_t kBytes = kTextCount * kStringBytes;
    run.steps.push_back([] { return call(kAlloc, {kBytes}); });
    run.steps.push_back([=] {
        const uint32_t strings = GPR_U32(ctx, 2);
        if (strings != 0u && (strings & kRamMask) + kBytes <= PS2_RAM_SIZE)
        {
            std::memset(g_ram + (strings & kRamMask), 0, kBytes);
            set(kBAchText, strings);
        }
        wr(kAchList, kPlainClass);
        wr(kAchStamps, kPlainClass);
        return call(kPlainReset, {kAchList});
    });
    run.steps.push_back([] { return call(kPlainReset, {kAchStamps}); });
}
void giveBack() { wr(kAchList, kAchListClass), wr(kAchStamps, kAchStampsClass); }
void addClose(Run &run) // always the same steps: the block may be empty again when they are made again
{
    for (const uint32_t w : {kAchList, kAchStamps})
        run.steps.push_back([w] { return open() ? call(kWindowClose, {w}) : Call{}; });
    run.steps.push_back([] { return get(kBAchText) != 0u ? call(kFree, {get(kBAchText)}) : Call{}; });
}

void listTables(Table &t, uint32_t &texts)
{
    t.sprite(35, 0, 0, 8, kBarH, kBarX, kBarY, -3, 0u);
    t.sprite(36, 0, 0, 8, kBarH, kBarX, kBarY, -4, 0u);
    t.sprite(37, 0, 0, 24, 24, kW - 24.0f, kBand / 2.0f, -3, 2u, kWhite, true);
    t.sprite(37, 0, 0, 24, 24, kW / 2.0f - 7.0f, kH + 2.0f, -3, 0u, kWhite, true);
    for (uint32_t r = 0u; r < kRowsShown; ++r)
        t.sprite(42, 24, 24, 24, 24, 10.0f, static_cast<float>(kRow0 + static_cast<int>(r) * kRowH + 3), -4, 0u);
    t.sprite(35, 0, 0, 8, 100, kTextX, kBoxY + 63.0f, -3, 4u);
    t.sprite(36, 0, 0, 8, 100, kTextX, kBoxY + 63.0f, -4, 4u);
    t.sprite(3, 0, 0, kW, kBand, 0.0f, 0.0f, -1, 0u);
    t.box(20, 0.0f, 0.0f, kW, kH, 0, kWhite);
    t.box(20, 0.0f, kBoxY, kW, kBoxH, 0, kWhite);
    // The lines come last: the game takes the window's height from the last sprites, and with an odd one everything sits half a unit off.
    for (uint32_t r = 1u; r <= kRowsShown; ++r)
    {
        const float y = static_cast<float>(kRow0 + static_cast<int>(r) * kRowH - 1);
        t.sprite(4, 0, 0, kW - 88, 8, 36.0f, y, -2, 0u);
        t.sprite(4, 0, 8, 32, 8, 4.0f, y, -2, 0u);
        t.sprite(4, 0, 8, 32, 8, kW - 52.0f, y, -2, 1u);
    }
    t.endSprites();
    texts = t.at;
    for (uint32_t i = 0u; i < kTextCount; ++i)
        t.text(static_cast<int16_t>(kFont.w), static_cast<int16_t>(kFont.h), -4);
    t.endTexts();
}
void stampTables(Table &t, uint32_t &texts)
{
    const auto stamps = [&t](bool open) {
        for (uint32_t i = 0u; i < kGroupCount; ++i)
            t.sprite(13, 0, 0, 40, 40, kStampX + static_cast<float>(i) * kStampStep, kStampY - (open ? kUp4 : 0.0f), open ? -2 : 0, 0u, kWhite, false, open ? 1 : 0);
        for (uint32_t i = 0u; i < kGroupCount; ++i)
        {
            const Icon &c = kIcons[i];
            const float middle = 19.5f - static_cast<float>(c.size) / 2.0f; // made larger round its middle by addIcons
            t.sprite(c.picture, c.u, c.v, c.size, c.size, kStampX + static_cast<float>(i) * kStampStep + middle, kStampY + middle - (open ? kUp4 : 0.0f), open ? -3 : -1, 0u, kWhite, false, c.colours);
        }
    };
    stamps(false);
    stamps(true);
    for (uint32_t i = 0u; i < kGroupCount; ++i)
        t.sprite(13, 0, 40, 32, 32, kStampX + static_cast<float>(i) * kStampStep - 17.0f, kStampY - 8.0f, -4, 0u, kWhite, false, 2);
    t.endSprites();
    texts = t.at;
    t.endTexts();
}
void addIcons(Run &run)
{
    for (uint32_t i = 0u; i < kGroupCount; ++i)
        if (static_cast<float>(kIcons[i].size) < kIconSide)
            for (const uint32_t first : {kPlainIcon, kOpenIcon})
                run.steps.push_back([=] { return call(kSpriteBig, {sprite(kAchStamps, first + i)}, {kIconSide, kIconSide}); });
}

void addTitle(Run &run)
{
    const uint32_t on = group();
    for (uint32_t i = 0u; i < kGroupCount; ++i)
        for (const uint32_t first : {kPlain, kPlainIcon, kOpen, kOpenIcon, kPostmark})
            run.steps.push_back([=] { return virtualCall(sprite(kAchStamps, first + i), (i == on) == (first >= kOpen) ? 0x18u : 0x1Cu); });
    constexpr Font kTitle{0x12u, 0x14u};
    const std::string &count = g_groups[on].count;
    addString(run, kBandName, letters(ach::kGroups[on].name), 14.0f, 3.0f, kTitle, kCream, 200.0f);
    addString(run, kBandCount, count, kW - 42.0f - std::min(log_page::width(count, kTitle.w), 120.0f), 3.0f, kTitle, kCream, 120.0f);
}
void addRows(Run &run)
{
    const std::vector<Entry> &rows = g_groups[group()].rows;
    for (uint32_t r = 0u; r < kRowsShown; ++r)
    {
        const uint32_t i = get(kBTop, kAch) + r;
        const Entry e = i < rows.size() ? rows[i] : Entry{};
        addString(run, r, e.name, 38.0f, static_cast<float>(kRow0 + 7 + static_cast<int>(r) * kRowH), kFont, e.earned ? kInk : kSoft, 296.0f);
        run.steps.push_back([=] { return virtualCall(sprite(kAchList, kTicks + r), e.earned ? 0x18u : 0x1Cu); });
    }
    run.steps.push_back([] {
        return call(kScrollBar, {kAchList, sprite(kAchList, 0u), static_cast<uint32_t>(kBarX), static_cast<uint32_t>(kBarY), static_cast<uint32_t>(kBarH), rowCount(), kRowsShown},
                    {static_cast<float>(get(kBTop, kAch))});
    });
    run.steps.push_back([] { return virtualCall(sprite(kAchList, 1u), rowCount() > kRowsShown ? 0x18u : 0x1Cu); }); // nothing to scroll: no handle
}
void addDetail(Run &run)
{
    const std::vector<Entry> &rows = g_groups[group()].rows;
    const uint32_t i = get(kBSel, kAch);
    const Entry e = i < rows.size() ? rows[i] : Entry{};
    const Fit f = fit(e.text);
    for (uint32_t l = 0u; l < kMostLines; ++l)
        addString(run, kLines + l, l < f.lines.size() ? f.lines[l] : "", kTextX, kBoxY + f.y + static_cast<float>(l) * f.step, f.font, kInk, kTextMost);
    addString(run, kStatus, e.status, kTextX, kBoxY + f.status, kFont, kRed, e.part < 0.0f ? kTextMost : 220.0f);
    const float x = kTextX + std::min(log_page::width(e.status, kFont.w), 220.0f) + 14.0f, w = e.part < 0.0f ? 0.0f : kW - 20.0f - x, y = kBoxY + f.status + 7.5f; // the half: on a whole one the first line of pixels mixes in the picture's other edge
    addSprite(run, kAchList, kPart, x, y, w, 8.0f);
    addSprite(run, kAchList, kPart + 1u, x, y, w > 0.0f ? std::max(1.0f, w * e.part) : 0.0f, 8.0f);
}
void addNotice(Run &run)
{
    constexpr Word kNotice[kNoticeTexts] = {kWCheats1, kWCheats2, kWCheats3};
    for (uint32_t i = 0u; i < kNoticeTexts; ++i)
        addText(run, kPanel, kNoticeText + i, get(kBTab) == kAch && g_cheats ? word(kNotice[i]) : kBlock + kBEmpty, kPanelW / 2.0f, 262.0f + 24.0f * static_cast<float>(i), kFont, kCream, true, 194.0f);
}
}
