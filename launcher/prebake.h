// The AI texture bake (toa.exe --prebake-textures, src/render/gs_tex_prebake.cpp) as the launcher sees it: one line
// per event on its standard output, "prebake <kind> key=value ...", and an exit code. The launcher keeps the last line
// of each kind for the page, which reads the fields itself (ui/js/prebake.js).
#pragma once

#include <string_view>

namespace toa::prebake
{
    enum Kind : int
    {
        kNone = -1,
        kStart = 0, // prebake start scale= cap= unpinned=
        kScope,     // prebake scope total= texels= done= doneTexels= bytes= total2= texels2= done2= doneTexels2= bytes2= seconds=
                    //   (after the first pass; the plain fields are the first tier, the "2" ones the second)
        kProgress,  // prebake progress tier= done= total= texels= totalTexels= bytes= done2= total2= texels2= totalTexels2= bytes2= cvm=
                    //   (at most 4 a second)
        kEnd,       // prebake end result=done|cap|game|nonetwork|error|stopped|running [why=] ...
        kKinds
    };

    // Which kind a line is, or kNone for any other output (the bake's notes on stderr, a cut-off line).
    inline int lineKind(std::string_view line)
    {
        constexpr std::string_view prefix = "prebake ";
        if (line.substr(0, prefix.size()) != prefix)
            return kNone;
        line.remove_prefix(prefix.size());
        constexpr std::string_view names[kKinds] = {"start", "scope", "progress", "end"};
        for (int kind = 0; kind < kKinds; ++kind)
        {
            const std::string_view name = names[kind];
            if (line.substr(0, name.size()) == name && (line.size() == name.size() || line[name.size()] == ' '))
                return kind;
        }
        return kNone;
    }

    // How a bake that ended by itself went, from toa.exe's exit code: 0 everything is baked, 3 the cache cap is reached
    // (what fits is baked), 4 the game started, 5 the network has no GPU to run on, 6 another bake runs on the folder
    // (one left running when the launcher closed), 7 stopped from the background bake's tray icon, 1 (2: a build
    // without the native renderer) an error its end line names; anything else is a crash.
    inline const char *resultOf(unsigned long code)
    {
        switch (code)
        {
        case 0: return "done";
        case 3: return "cap";
        case 4: return "game";
        case 5: return "nonetwork";
        case 6: return "running";
        case 7: return "stopped";
        case 1:
        case 2: return "error";
        default: return "crash";
        }
    }
}
