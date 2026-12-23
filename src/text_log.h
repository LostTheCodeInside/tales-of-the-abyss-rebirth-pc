#pragma once
// Dialogue and text backlog (backlog-1222, GitHub issue 11): the last lines the game showed in its message windows, for
// the log page (log_page.h). Every message window opens through one game function (0x2A53F0: manager, slot, actor, flags,
// name, text); its strings are copied on the way in, guest memory is only read. Kept in host memory (kMaxLines), dropped
// when a state is loaded or the title screen is reached, never written to disk.
#include <cstdint>
#include <string>
#include <vector>

class PS2Runtime;

namespace toa::text_log
{
    enum class Kind : uint8_t
    {
        Talk,   // a field event or an NPC
        Skit,
        Choice, // the question and its options, one per line
        System, // found / received / use item ...
        Battle, // a caption in battle
    };
    struct Line
    {
        uint64_t serial = 0u;
        Kind kind = Kind::Talk;
        bool skipped = false;          // passed by the cutscene skip
        bool here = true;              // `place` is the place (empty: the world map); false: a scene whose place is not known
        std::string place, name, text; // the game's own letters; in `text` 0x0A = new line, 0x0B n = button icon
        int options = 0;               // Choice: the last `options` lines of the text are the options
        int picked = -1;               // the option taken, from 0; -1: none yet, or closed without one
    };
    inline constexpr size_t kMaxLines = 200u;

    void install(PS2Runtime &runtime); // main.cpp, before the game starts
    // EE thread
    [[nodiscard]] std::vector<Line> lines(); // oldest first
    [[nodiscard]] uint64_t count();          // lines since the start
    void clear();                            // the title screen
    void walked(const uint8_t *rdram);       // once a field update: where the player walks
}
