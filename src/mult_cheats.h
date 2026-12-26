#pragma once

#include <map>
#include <string>

class PS2Runtime;

namespace toa::cheats
{
    // EXP, Gald and arte usage multipliers for battles (GitHub issue 4). toa.ini [Cheats], the launcher's Cheats page:
    //   ExpMultiplier, GaldMultiplier, ArteUsageMultiplier = 1 | 2 | 4 | 8 | 16, default 1 (the game's own numbers)
    // Battle rewards only: shop, script and event gald stay as they are. They go on top of the Grade Shop's items (its
    // 10x EXP and 16 here make 160x). Anything but the five values counts as 1 and is named in the log; with all three at 1
    // nothing is installed. The Japanese release reads each key with a JP suffix.
    // true: at least one is on.
    bool installMultipliers(PS2Runtime &runtime, const std::map<std::string, std::string> &section);

    // NoEncounters = 0 | 1, default 0: the enemies walking in towns and dungeons start no battle when they touch the party.
    // Story enemies with an event of their own and battles started by scripts stay. JP suffix in the Japanese release.
    bool installNoEncounters(PS2Runtime &runtime, const std::map<std::string, std::string> &section);
}
