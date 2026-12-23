#pragma once

class PS2Runtime;

// GitHub issue 12 (extra-artes-1214): a second page of arte slots and shortcuts per character, the same data and
// controls as the PS2 "extra artes" code cheat, without its code. Knob PS2X_EXTRA_ARTES=1 (default off: nothing is
// bound, nothing read or written).
namespace toa::extra_artes
{
    void install(PS2Runtime &runtime);
}
