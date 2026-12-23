#pragma once
// The game's message strings (backlog-1222): text with control codes below 0x20. Lengths as 0x33DD00 / 0x33DDC0 (the
// game's own "next code" / "skip a code") have them; meanings from the text builder 0x339DE0. Plain functions, unit-tested.
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>

namespace toa::text_log
{
    // Bytes a character or a control code takes.
    inline uint32_t codeSize(const std::function<uint8_t(uint32_t)> &at, uint32_t i)
    {
        switch (at(i))
        {
        case 0x0D: return 3u + 2u * at(i + 2u);
        case 0x02: case 0x03: case 0x04: case 0x0B: return 2u;
        case 0x01: return 9u;
        case 0x09: return 5u;
        default: return 1u;
        }
    }

    // `at(i)`: byte i of the string (0 past its end). `charName(id)`: the raw name of party member `id` (code 0x04).
    // Out comes what the game's own text function can draw again: letters as they are, 0x0A = new line, 0x0B n = button icon.
    inline std::string decode(const std::function<uint8_t(uint32_t)> &at, uint32_t limit,
                              const std::function<std::string(uint8_t)> &charName)
    {
        std::string out;
        for (uint32_t i = 0u; i < limit;)
        {
            const uint8_t c = at(i);
            if (c == 0u)
                break;
            if (c == 0x0Au || c == 0x0Cu) // new line, new page
                out += '\n';
            else if (c == 0x0Bu && at(i + 1u) != 0u)
                out += '\x0B', out += static_cast<char>(at(i + 1u));
            else if (c == 0x04u) // a party member's name (the player may have changed it)
                out += charName(at(i + 1u));
            else if (c >= 0x20u)
                out += static_cast<char>(c);
            // Left out: 0x01 letter size, 0x02 letter fade, 0x03 colour, 0x09 voice clip, 0x0D reading above the letters.
            i += codeSize(at, i);
        }
        while (!out.empty() && (out.back() == '\n' || out.back() == ' '))
            out.pop_back();
        return out;
    }

    // A skit line names its speaker in the text ("NAME: line"): moved into `name` as "Name". Anything else stays as it is.
    inline void splitSpeaker(std::string &name, std::string &text)
    {
        const size_t at = text.find(": ");
        if (!name.empty() || at == std::string::npos || at == 0u || at > 24u)
            return;
        std::string who;
        bool start = true;
        for (size_t i = 0u; i < at; ++i)
        {
            const char c = text[i];
            if (c >= 'A' && c <= 'Z')
                who += start ? c : static_cast<char>(c + 32), start = false;
            else if (c == ' ' || c == '.' || c == '-' || c == '&' || c == '?')
                who += c, start = true;
            else if (c == '\'' || (c >= '0' && c <= '9'))
                who += c;
            else
                return;
        }
        name = who;
        text.erase(0u, at + 2u);
    }
}
