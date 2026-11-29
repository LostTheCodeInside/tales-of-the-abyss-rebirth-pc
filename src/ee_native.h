#pragma once

class PS2Runtime;

namespace toa::ee_native
{
    // TOA_EE_NATIVE=1: hand-written versions of hot EE routines (the LZSS decoder sub_00335560, memcpy sub_00281D28,
    // memset sub_00281EE0) in place of their recompiled code; =verify runs both and compares (finding 019). Off by
    // default. Call after loadELF, with the other function bindings.
    void install(PS2Runtime &runtime);
}
