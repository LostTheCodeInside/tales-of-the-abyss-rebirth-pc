#pragma once

class PS2Runtime;

namespace toa
{
    // Binds the SDK functions of sdk_functions.inc to the runtime's handlers; call after loadELF, before run().
    void installHle(PS2Runtime &runtime);
}
