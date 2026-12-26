#pragma once

#include <cstdint>
#include <filesystem>

class PS2Runtime;

namespace toa::field60
{
// PS2X_FIELD_60=1: towns and dungeons (mode 6) run 60 game ticks per second instead of 30; =2 also the world map
// (mode 9). Unset or any other value: nothing is bound, the game is unchanged.
void install(PS2Runtime &runtime);
// l26: the guard's learning file (data folder); before install(). The running exe's size and write time name the build
// (another exe or an update = learn again).
void setLearnFile(const std::filesystem::path &path);
// EE thread. sceneOn: field60 is on and an event / dialogue holds the field; at60: this field tick is a 60-rate tick.
bool sceneOn();
bool at60();
// npcfast-1224. walkSpeeds30: a character's walk speed (+0x6C0) is the step of a 30-rate tick at every rate, and a tick at 60 walks
// half of it; wholeStep(actor): it goes the whole step in this tick (npc_unstick.cpp).
bool walkSpeeds30();
void wholeStep(uint32_t actor);
}
