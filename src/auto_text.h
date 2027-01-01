#pragma once
// Text Auto-Advance: a message of a talk goes on by itself when there was time to read it, or to hear it. On by default
// (option_rows.h).
// It never answers a choice and never touches a message that a script closes or times itself, and it waits while a menu, the
// text log or the panel is open. Towns, dungeons and the world map; battles and skits go on as ever.
#include "text_log_decode.h"

#include <algorithm>
#include <cstdint>
#include <functional>

class PS2Runtime;

namespace toa::auto_text
{
    // Letters of the page that ends at `end` (its length when it is the last one). A page begins after a page break, or at `from`
    // where the page before it is known to have ended (long lines break without a code). `at(i)`: byte i of the message.
    inline uint32_t letters(const std::function<uint8_t(uint32_t)> &at, uint32_t from, uint32_t end, bool sjis)
    {
        uint32_t count = 0u;
        for (uint32_t i = 0u; i < end;)
        {
            const uint8_t c = at(i);
            if (c == 0u)
                break;
            if (i == from)
                count = 0u;
            if (c == 0x0Cu && i + 1u < end)
                count = 0u;
            else if (c == 0x04u) // a party member's name
                count += sjis ? 3u : 5u;
            else if (c == 0x0Bu || c > 0x20u)
                ++count;
            const bool wide = sjis && ((c >= 0x81u && c <= 0x9Fu) || (c >= 0xE0u && c <= 0xFCu));
            i += wide ? 2u : text_log::codeSize(at, i);
        }
        return count;
    }

    // Fields (60 a second) a page without a voice stays: a second, and 0.04 s a letter (a Japanese one says as much as two), at most 6 s.
    constexpr float readingTime(uint32_t count, bool sjis) { return std::min(60.0f + static_cast<float>(count) * (sjis ? 4.8f : 2.4f), 360.0f); }

    constexpr float kAfterVoice = 30.0f;    // fields after the voice ends
    constexpr float kLongestVoice = 3600.0f; // a voice that does not end holds a page no longer than this,
    constexpr float kLongestLoad = 600.0f;   // and one that does not begin no longer than this

    enum class Voice { None, Loading, Playing };

    // One page of a message, looked at once per update; `t`: fields since its text is complete.
    struct Page
    {
        float hold = 0.0f, last = -1.0f; // the clock when something last held it, and at the last look
        bool voiced = false;             // it had a voice: no reading time

        bool turned(float t) const { return t < last; }
        bool due(float t, Voice voice, bool held, float reading)
        {
            last = t;
            const bool speaks = (voice == Voice::Playing && t < kLongestVoice) || (voice == Voice::Loading && t < kLongestLoad);
            voiced = voiced || speaks;
            if (speaks || held)
                hold = t;
            return !speaks && !held && t >= std::max(voiced ? 0.0f : reading, hold + kAfterVoice);
        }
    };

    void install(PS2Runtime &runtime); // after battle_subs, cutscene_skip and log_page
}
