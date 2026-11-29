// The four code overlays (docs/findings/001) are loaded whole, header included, at 0x0064B880 and share the
// addresses up to 0x006D0580. Each one is recompiled as its own module (recomp/ovl_*.toml); the id in the header
// of the overlay in memory picks the function table.
#include "overlays.h"

#include "ps2_runtime.h"

#include <cstring>

#define TOA_OVERLAY_TABLE(m)                                         \
    extern const uint32_t g_ps2RecompiledFunctionTableBase_##m;      \
    extern const uint32_t g_ps2RecompiledFunctionTableEnd_##m;       \
    extern PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable_##m[];

TOA_OVERLAY_TABLE(btl)
TOA_OVERLAY_TABLE(skit)
TOA_OVERLAY_TABLE(field)
TOA_OVERLAY_TABLE(sfd)

namespace toa
{
    namespace
    {
        constexpr uint32_t kSlot = 0x0064B880u;
        constexpr uint32_t kSlotEnd = 0x006D0580u;
        constexpr uint32_t kMagic = 0x336F574Du; // "MWo3"
        constexpr uint32_t kLoaderSlot = 0x005D54B4u; // the loader (0x2C7BE0) copies an overlay to *kLoaderSlot
        constexpr uint32_t kLoaderLastId = 0x005D7D4Cu; // gp-0x57A4: file id of the last loaded overlay (0xF-0x12)

        uint32_t overlayInMemory(const uint8_t *rdram)
        {
            uint32_t magic = 0u;
            uint32_t id = 0u;
            std::memcpy(&magic, rdram + kSlot, sizeof(magic));
            std::memcpy(&id, rdram + kSlot + 4u, sizeof(id));
            return magic == kMagic ? id : 0u;
        }
    }

    void installOverlays()
    {
        PS2Runtime::setOverlayRange(kSlot, kSlotEnd, overlayInMemory);
        PS2Runtime::addOverlayReportWord(kLoaderSlot);
        PS2Runtime::addOverlayReportWord(kLoaderLastId);
        PS2Runtime::addOverlayTable(1u, g_ps2RecompiledFunctionTableBase_btl, g_ps2RecompiledFunctionTableEnd_btl,
                                    g_ps2RecompiledFunctionTable_btl);
        PS2Runtime::addOverlayTable(2u, g_ps2RecompiledFunctionTableBase_skit, g_ps2RecompiledFunctionTableEnd_skit,
                                    g_ps2RecompiledFunctionTable_skit);
        PS2Runtime::addOverlayTable(3u, g_ps2RecompiledFunctionTableBase_field, g_ps2RecompiledFunctionTableEnd_field,
                                    g_ps2RecompiledFunctionTable_field);
        PS2Runtime::addOverlayTable(4u, g_ps2RecompiledFunctionTableBase_sfd, g_ps2RecompiledFunctionTableEnd_sfd,
                                    g_ps2RecompiledFunctionTable_sfd);
    }
}
