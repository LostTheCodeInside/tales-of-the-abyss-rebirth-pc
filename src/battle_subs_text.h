#pragma once
// The text of the battle subtitles. UTF-8 lines, four fields with a tab between them:
//   <clip> <start> <speaker> <text>
// clip: the voice's number in BTL.AFS. start: milliseconds from the start of the clip. speaker: 1-7 = that party
// member (name and place from the game), "-" = whoever speaks the clip, anything else = the name to show. text: ASCII,
// "\n" = new line; longer lines are wrapped at kWrap (the window does not do it). Several lines per clip are allowed. "#" starts a comment. A bad line is left out and counted;
// more than two lines in a victory talk is such a line: split it with a second start time. Nothing here throws to the caller or stops the game.
#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace toa::battle_subs
{
    inline constexpr uint32_t kClips = 2012u;           // entries in BTL.AFS
    inline constexpr size_t kNameMax = 31u, kTextMax = 255u; // the sizes the game's own battle scripts use
    inline constexpr size_t kWrap = 36u;                     // characters that fit on a 4:3 picture
    inline constexpr uint32_t kTalksFrom = 1532u, kTalksTo = 1593u; // after a fight: at most two lines, in the middle
    inline constexpr uint32_t kWinFrom = 837u, kWinTo = 921u;      // the same, said by one party member
    // The winner's line when a level was gained: Luke 41, Anise 351, Natalia 566 (0x691DD0 picks these three only).
    inline constexpr bool levelUp(uint32_t clip) { return clip == 41u || clip == 351u || clip == 566u; }
    inline constexpr bool afterFight(uint32_t clip) { return (clip >= kTalksFrom && clip <= kTalksTo) || (clip >= kWinFrom && clip <= kWinTo) || levelUp(clip); }
    // The party's own Mystic Arte lines (section 15 of each member) and the four lines of such scenes at the end of the list.
    inline constexpr bool mysticArte(uint32_t clip)
    {
        constexpr uint32_t kLines[][2] = {{93u, 101u}, {197u, 202u}, {305u, 310u}, {423u, 432u}, {519u, 525u}, {632u, 637u}, {736u, 741u}, {2008u, 2011u}};
        for (const uint32_t (&r)[2] : kLines)
            if (clip >= r[0] && clip <= r[1])
                return true;
        return false;
    }
    // [Game] BattleSubs / PS2X_BATTLE_SUBS: 0 (off), 1 (Mystic Artes and what is said after a won fight; also when it is
    // missing or something else), 2 (every line).
    enum Mode : int { kOff = 0, kMain = 1, kAll = 2 };
    inline constexpr int modeOf(const char *value)
    {
        const std::string_view v = value ? value : "";
        return v == "0" || v == "off" ? kOff : v == "2" ? kAll : kMain;
    }
    inline constexpr bool wanted(int mode, uint32_t clip) { return mode == kAll || (mode == kMain && (afterFight(clip) || mysticArte(clip))); }
    inline constexpr size_t kTalkLinesMax = 2u, kLinesMax = 5u, kFileMax = 1u << 20;
    inline constexpr size_t kCuesPerClip = 16u;
    inline constexpr uint32_t kStartMax = 60000u;

    struct Cue
    {
        uint32_t clip = 0u, start = 0u;
        uint8_t member = 0u; // 1-7; 0 = the clip's speaker, or name when it is not empty
        std::string name, text;
    };

    struct Table
    {
        std::vector<Cue> cues; // by clip, then start
        uint32_t bad = 0u, firstBad = 0u; // lines left out, the first one's number (1-based)

        // The cues of a clip: [first, last) in cues.
        void find(uint32_t clip, uint32_t &first, uint32_t &last) const
        {
            const auto less = [](const Cue &c, uint32_t v) { return c.clip < v; };
            first = static_cast<uint32_t>(std::lower_bound(cues.begin(), cues.end(), clip, less) - cues.begin());
            last = static_cast<uint32_t>(std::lower_bound(cues.begin(), cues.end(), clip + 1u, less) - cues.begin());
        }
    };

    inline bool number(std::string_view s, uint32_t max, uint32_t &out)
    {
        if (s.empty() || s.size() > 6u)
            return false;
        uint32_t v = 0u;
        for (const char c : s)
        {
            if (c < '0' || c > '9')
                return false;
            v = v * 10u + static_cast<uint32_t>(c - '0');
        }
        out = v;
        return v <= max;
    }

    inline bool printable(std::string_view s)
    {
        return std::all_of(s.begin(), s.end(), [](char c) { return c >= 0x20 && c <= 0x7E; });
    }

    inline bool parseLine(std::string_view line, Cue &cue)
    {
        std::string_view f[4];
        for (int i = 0; i < 3; ++i)
        {
            const size_t tab = line.find('\t');
            if (tab == std::string_view::npos)
                return false;
            f[i] = line.substr(0, tab);
            line.remove_prefix(tab + 1u);
        }
        f[3] = line;
        if (!number(f[0], kClips - 1u, cue.clip) || !number(f[1], kStartMax, cue.start) || f[2].empty() || f[3].empty())
            return false;
        if (f[2].size() == 1u && f[2][0] >= '1' && f[2][0] <= '7')
            cue.member = static_cast<uint8_t>(f[2][0] - '0');
        else if (f[2] != "-")
        {
            if (f[2].size() > kNameMax || !printable(f[2]))
                return false;
            cue.name = f[2];
        }
        size_t lines = 1u;
        for (size_t i = 0; i < f[3].size(); ++i)
        {
            if (f[3][i] == '\\')
            {
                if (i + 1u >= f[3].size() || f[3][i + 1u] != 'n')
                    return false;
                cue.text += '\n', ++i;
            }
            else
                cue.text += f[3][i];
        }
        size_t begin = 0u, space = 0u; // of the current line; its last space
        for (size_t i = 0; i < cue.text.size(); ++i)
        {
            if (cue.text[i] == ' ')
                space = i;
            if (cue.text[i] != '\n' && i - begin >= kWrap && space > begin)
                cue.text[space] = '\n', begin = space + 1u, ++lines;
            else if (cue.text[i] == '\n')
                begin = i + 1u, space = begin, ++lines;
        }
        return lines <= (afterFight(cue.clip) ? kTalkLinesMax : kLinesMax) && cue.text.size() <= kTextMax &&
               std::all_of(cue.text.begin(), cue.text.end(), [](char c) { return c == '\n' || (c >= 0x20 && c <= 0x7E); });
    }

    inline Table parse(std::string_view data)
    {
        Table t;
        if (data.size() > kFileMax)
        {
            t.bad = 1u;
            return t;
        }
        if (data.substr(0, 3) == "\xEF\xBB\xBF")
            data.remove_prefix(3u);
        std::vector<uint8_t> count(kClips, 0u);
        for (uint32_t n = 1u; !data.empty(); ++n)
        {
            const size_t end = data.find('\n');
            std::string_view line = data.substr(0, end);
            data.remove_prefix(end == std::string_view::npos ? data.size() : end + 1u);
            if (!line.empty() && line.back() == '\r')
                line.remove_suffix(1u);
            if (line.empty() || line[0] == '#')
                continue;
            Cue cue;
            if (!parseLine(line, cue) || count[cue.clip] >= kCuesPerClip)
            {
                if (t.bad++ == 0u)
                    t.firstBad = n;
                continue;
            }
            ++count[cue.clip];
            t.cues.push_back(std::move(cue));
        }
        std::stable_sort(t.cues.begin(), t.cues.end(), [](const Cue &a, const Cue &b)
                         { return a.clip != b.clip ? a.clip < b.clip : a.start < b.start; });
        return t;
    }
}
