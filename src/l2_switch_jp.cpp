// The Japanese release (toa_jp): no quick character switch yet (l2_switch.cpp holds USA addresses, not compiled here).
#include "l2_switch.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace toa::l2_switch
{
void install(PS2Runtime &)
{
    const char *value = std::getenv("PS2X_L2_SWITCH");
    if (value && std::strcmp(value, "1") == 0)
        std::fprintf(stderr, "[l2-switch] Japan: not available (USA only for now)\n");
}
void setLive(bool) {}
bool available() { return false; }
void fieldTick(const uint8_t *) {}
}
