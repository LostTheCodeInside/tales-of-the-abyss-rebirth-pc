#pragma once

#include "iop_native.h"

namespace ps2x::iop::detail
{
    // mcman's card-page arithmetic (mcman_native.cpp). Offsets from the module's base (0x1cb00 in this game).
    inline constexpr uint32_t kMcmanEcc128 = 0x3FC4u;     // 0x20ac4: ECC of a 128-byte chunk, 3 bytes to a1
    inline constexpr uint32_t kMcmanEcc128Bytes = 0x74u;
    inline constexpr uint32_t kMcmanXorSum = 0x04A4u;     // 0x1cfa4: XOR of a1 bytes at a0, returned in v0
    inline constexpr uint32_t kMcmanXorSumBytes = 0x2Cu;
    bool mcmanEcc128(IopNativeCall &call);
    bool mcmanXorSum(IopNativeCall &call);
}
