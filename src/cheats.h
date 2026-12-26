#pragma once

#include <filesystem>
#include <map>
#include <string>

class PS2Runtime;

namespace toa::cheats
{
// Cheats (cheats-1211). toa.ini [Cheats] holds the player's choice, written by the launcher's Cheats page:
//   Builtin = max-gald,all-titles   ids of the built-in list (cheats_list.h builtinText); unknown ids are ignored
//   Files   = mine.pnach;more.pnach  .pnach files in <data folder>/cheats, base names only
//   ExpMultiplier, GaldMultiplier, ArteUsageMultiplier = 1 | 2 | 4 | 8 | 16   battle rewards (mult_cheats.h)
//   NoEncounters = 0 | 1   enemies in towns and dungeons start no battle (mult_cheats.h)
// PS2X_PNACH (a ';' list of files, "none" = off) wins over the section, as every environment variable wins over toa.ini.
// No key and no variable: nothing is loaded and the game runs unchanged. Limits and the file guard: cheats_list.h.
using Section = std::map<std::string, std::string>;
void install(PS2Runtime &runtime, const Section *section, const std::filesystem::path &dataDir);
// After install: one of them is on in this run (the achievements count nothing then).
[[nodiscard]] bool anyOn();
}
