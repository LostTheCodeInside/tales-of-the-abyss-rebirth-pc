// The Japanese release (toa_jp): no side-quest markers (side_quests.cpp holds USA addresses and a USA quest table, not
// compiled here; the panel's Side quests tab stays hidden because available() is false).
#include "side_quests.h"

#include <cstdio>
#include <cstdlib>

namespace toa::side_quests
{
const char *modeValue(Mode mode) { return mode == Mode::Off ? "off" : mode == Mode::All ? "all" : "missable"; }
void install(PS2Runtime &)
{
    const char *value = std::getenv("PS2X_SIDEQUEST_MARKERS");
    if (value && *value && std::getenv("PS2X_SIDEQUEST_LOG"))
        std::fprintf(stderr, "[sidequests] Japan: not available (USA only)\n");
}
bool available() { return false; }
Mode mode() { return Mode::Off; }
void setMode(Mode) {}
void frame() {}
Message message() { return {}; }
std::vector<Entry> list() { return {}; }
bool inGame() { return false; }
Cost cost() { return {}; }
}
