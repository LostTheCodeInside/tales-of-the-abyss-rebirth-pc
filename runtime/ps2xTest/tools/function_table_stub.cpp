// gs_replay replays GS recordings without the game. The runtime it links refers to the recompiled function table,
// which the game's generated/register_functions.cpp (or the runner's src/runner/register_functions.cpp) defines; an
// empty table stands in for it here, so the tool links on its own.
#include "ps2_runtime.h"

extern const uint32_t g_ps2RecompiledFunctionTableBase = 0u;
extern const uint32_t g_ps2RecompiledFunctionTableEnd = 0u;
extern const uint32_t g_ps2RecompiledFunctionTableSlotCount = 0u;
PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable[1] = {};
