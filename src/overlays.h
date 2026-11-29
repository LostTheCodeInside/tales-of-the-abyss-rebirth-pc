#pragma once

namespace toa
{
    // Registers the overlays' function tables with the runtime; call before PS2Runtime::run().
    void installOverlays();
}
