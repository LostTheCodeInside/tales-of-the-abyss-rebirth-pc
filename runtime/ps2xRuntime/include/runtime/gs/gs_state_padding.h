#pragma once
// GSDrawState's padding bytes, zeroed (pad-1207). A batch's state is filled member by member, so the bytes between its
// members hold whatever was in memory before; the native renderer compares states with memcmp over the whole struct
// to merge batches into one draw, and a stray padding byte split draws whose states were equal. The layout stays as it
// is (recordings keep their format): the asserts below fail when a member moves, and then the holes listed here must
// be checked again.
#include "runtime/gs/gs_types.h"
#include <cstddef>
#include <cstring>

static_assert(sizeof(GSFrameReg) == 16 && offsetof(GSFrameReg, psm) == 8 && offsetof(GSFrameReg, fbmsk) == 12);
static_assert(sizeof(GSScissorReg) == 8 && sizeof(GSXYOffsetReg) == 4);
static_assert(sizeof(GSTex0Reg) == 20 && offsetof(GSTex0Reg, tfx) == 9 && offsetof(GSTex0Reg, cbp) == 12 &&
              offsetof(GSTex0Reg, cld) == 19);
static_assert(sizeof(GSZbufReg) == 8 && offsetof(GSZbufReg, zmask) == 5);
static_assert(sizeof(GSContext) == 112 && offsetof(GSContext, scissor) == 16 && offsetof(GSContext, tex0) == 24 &&
              offsetof(GSContext, xyoffset) == 44 && offsetof(GSContext, zbuf) == 48 && offsetof(GSContext, tex1) == 56);
static_assert(sizeof(GSPrimReg) == 9 && sizeof(GSTexaReg) == 3 && sizeof(GSTexClutReg) == 4);
static_assert(sizeof(GSDrawState) == 184 && offsetof(GSDrawState, prim) == 112 && offsetof(GSDrawState, texa) == 121 &&
              offsetof(GSDrawState, texclut) == 124 && offsetof(GSDrawState, pabe) == 128 &&
              offsetof(GSDrawState, scanmsk) == 136 && offsetof(GSDrawState, fogB) == 170 &&
              offsetof(GSDrawState, textureWidth) == 172 && offsetof(GSDrawState, linearFilter) == 176);

// Every padding hole of GSDrawState: {offset, bytes}. 22 bytes; the members fill the other 162.
inline constexpr struct { unsigned char at, bytes; } kGSDrawStateHoles[] = {
    {9, 3},    // context.frame: psm .. fbmsk
    {34, 2},   // context.tex0: tfx .. cbp
    {54, 2},   // context.zbuf: after zmask
    {129, 7},  // pabe .. scanmsk
    {171, 1},  // fogB .. textureWidth
    {177, 7},  // after linearFilter (the struct's tail)
};

inline void gsZeroStatePadding(GSDrawState &state)
{
    unsigned char *bytes = reinterpret_cast<unsigned char *>(&state);
    for (const auto &hole : kGSDrawStateHoles)
        std::memset(bytes + hole.at, 0, hole.bytes);
}
