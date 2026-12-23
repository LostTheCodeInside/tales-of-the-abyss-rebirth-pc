#pragma once

// PS2X_NATIVE_DEPTH_MASK: the pass that makes the mask of the game's depth of field, known in advance and drawn as one sprite.
//
// Once a picture, in towns and dungeons, the game reads its 512 x 448 depth buffer (Z16S) back as 8-bit textures and writes the high byte
// of each depth, through a palette of 256 strengths, into the picture's alpha: 8 x 14 tiles of 64 x 32 pixels, 64 sprites each. Their
// states differ in the tile's place in GS memory and on the screen, and in the wrap mode. The blur that follows is laid over the picture
// by that alpha.
//
// The 7168 sprites are the same every time, and at the end every pixel holds the strength of its own depth: the tiles, the wrap modes and
// the sprites over sprites only undo the difference between the places of 8-bit and 16-bit pixels in GS memory. DepthMaskList holds the
// calls back as they come while each one is the next on the list; at the last one GSRenderer makes the whole mask in one compute step
// (gs_memory.hlsl) and draws it as one sprite. At the first call that is not on the list, the ones held so far are made again, in order,
// and drawn as ever.

#include "runtime/gs/gs_state_padding.h"
#include "runtime/gs/gs_types.h"

#include <cstdint>
#include <cstring>

namespace toa::render
{
    class DepthMaskList
    {
    public:
        static constexpr uint32_t kWidth = 512u, kHeight = 448u;
        static constexpr uint32_t kColumns = 8u, kRows = 14u, kTiles = kColumns * kRows, kSprites = 64u;
        // A tile's sprites, then (but for the last tile) a texture flush and the palette load of the next tile's TEX0.
        static constexpr uint32_t kTileSteps = kSprites + 2u, kSteps = kTiles * kTileSteps - 2u;
        // CLAMP of a tile's sprites: the first 16 REGION_REPEAT with U & 3F7, V & 3FB; the next 16 with (U & 3FF) | 8, V & 3FB; then REPEAT.
        static constexpr uint64_t wrap(uint32_t n) { return n < 16u ? 0x3FB003F7Full : n < 32u ? 0x3FB023FFFull : 0u; }
        // The tile's state from the first one's: its texture, its place on the screen (XYOFFSET: the vertices are the same in every tile).
        static void toTile(GSDrawState &st, const GSDrawState &first, uint32_t tile)
        {
            st.context.tex0.tbp0 = tileBlock(first.context.tex0.tbp0, tile);
            st.context.xyoffset.ofx = static_cast<uint16_t>(first.context.xyoffset.ofx - tile % kColumns * 64u * 16u);
            st.context.xyoffset.ofy = static_cast<uint16_t>(first.context.xyoffset.ofy - tile / kColumns * 32u * 16u);
        }

        // One sprite of a tile: its corner and size in pixels from the tile's, its first texel (the texels go along one per pixel).
        struct Piece
        {
            uint32_t x, y, w, h, u, v;
        };
        static constexpr Piece piece(uint32_t n)
        {
            // Cells of 16 x 8 pixels, four by four. Of each cell first the upper six rows, in two halves that show the same 8 texels;
            // then two bands of two rows over the whole cell.
            const bool band = n >= 32u;
            const uint32_t i = band ? (n - 32u) / 2u : n % 16u;
            const uint32_t cx = i % 4u, cy = i / 4u, low = band ? (n & 1u) : 0u, half = band ? 0u : n / 16u;
            const uint32_t u = (cx < 2u ? 64u : 0u) + (cy & 1u) * 16u, v = (cy < 2u ? 38u : 6u) + (cx & 1u) * 16u;
            return band ? Piece{cx * 16u, cy * 8u + (low ? 6u : 2u), 16u, 2u, u, v + low * 8u} : Piece{cx * 16u + half * 8u, cy * 8u, 8u, 6u, u + 4u, v};
        }
        // A tile's texture: the page of the depth buffer it lies on, its lower half four blocks further.
        static constexpr uint32_t tileBlock(uint32_t zBlock, uint32_t tile)
        {
            const uint32_t row = tile / kColumns, column = tile % kColumns;
            return zBlock + (row / 2u * kColumns + column) * 32u + (row & 1u) * 4u;
        }

        // Whether this is the state of the pass at its first tile. The frame buffer's place, the palette's, the fog colour and the blend
        // setting (neither used) are the picture's own.
        static bool startState(const GSDrawState &st)
        {
            const GSContext &c = st.context;
            const GSTex0Reg &t = c.tex0;
            const GSPrimReg &p = st.prim;
            return c.frame.fbmsk == 0x00FFFFFFu && c.frame.psm == GS_PSM_CT32 && c.frame.fbw == kColumns && p.type == GS_PRIM_SPRITE && p.tme && p.fst && !p.fge && !p.abe &&
                   !p.aa1 && c.scissor.x0 == 0u && c.scissor.y0 == 0u && c.scissor.x1 == kWidth - 1u && c.scissor.y1 == kHeight - 1u && c.zbuf.psm == GS_PSM_Z16S && c.zbuf.zmask &&
                   c.test == 0x70000u && (c.fba & 1u) == 0u && c.clamp == wrap(0u) && t.psm == GS_PSM_T8 && t.tbw == 2u && t.tw == 7u && t.th == 6u && t.tcc == 1u && t.tfx == 1u &&
                   t.csm == 0u && (t.cld == 1u || t.cld == 2u) && t.tbp0 == c.zbuf.zbp << 5 && !st.linearFilter && st.textureWidth == 128u && st.textureHeight == 64u;
        }

        bool holding() const { return m_count != 0u; }
        bool done() const { return m_count == kSteps; }
        uint32_t held() const { return m_count; }
        void drop() { m_count = 0u; }
        const GSPrimitiveBatch &first() const { return m_first; } // the first tile's first sprite as it came

        // Each: whether the call is the next on the list (then it is held).
        bool sprite(const GSPrimitiveBatch &batch)
        {
            if (m_count == 0u)
            {
                if (!startState(batch.state) || batch.vertexCount != 2u)
                    return false;
                m_first = batch;
                gsZeroStatePadding(m_first.state);
                std::memcpy(&m_state, &m_first.state, sizeof(GSDrawState)); // an assignment may leave the unused bytes at the end, and sameState() compares them
                m_x = static_cast<float>(batch.state.context.xyoffset.ofx) / 16.0f;
                m_y = static_cast<float>(batch.state.context.xyoffset.ofy) / 16.0f;
            }
            const uint32_t step = m_count % kTileSteps;
            if (step >= kSprites || m_count >= kSteps || batch.vertexCount != 2u)
                return false;
            m_state.context.clamp = wrap(step);
            if (!sameState(batch.state))
                return false;
            const Piece p = piece(step);
            const float x = m_x + static_cast<float>(p.x), y = m_y + static_cast<float>(p.y);
            if (!corner(batch.vertices[0], m_first.vertices[0], x, y, p.u * 16u + 8u, p.v * 16u + 8u) ||
                !corner(batch.vertices[1], m_first.vertices[1], x + static_cast<float>(p.w), y + static_cast<float>(p.h), (p.u + p.w) * 16u + 8u, (p.v + p.h) * 16u + 8u))
                return false;
            ++m_count;
            return true;
        }
        bool flush()
        {
            if (m_count == 0u || m_count % kTileSteps != kSprites || m_count >= kSteps)
                return false;
            ++m_count;
            return true;
        }
        bool clut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
        {
            if (m_count == 0u || m_count % kTileSteps != kSprites + 1u || m_count >= kSteps)
                return false;
            GSTex0Reg next = m_state.context.tex0;
            next.tbp0 = tileBlock(m_first.state.context.tex0.tbp0, m_count / kTileSteps + 1u);
            const GSTexClutReg &k = m_state.texclut;
            if (tex0.tbp0 != next.tbp0 || tex0.tbw != next.tbw || tex0.psm != next.psm || tex0.tw != next.tw || tex0.th != next.th || tex0.tcc != next.tcc || tex0.tfx != next.tfx ||
                tex0.cbp != next.cbp || tex0.cpsm != next.cpsm || tex0.csm != next.csm || tex0.csa != next.csa || tex0.cld != next.cld || texclut.cbw != k.cbw ||
                texclut.cou != k.cou || texclut.cov != k.cov)
                return false;
            toTile(m_state, m_first.state, m_count / kTileSteps + 1u); // the next sprites' state
            ++m_count;
            return true;
        }

        // The first `count` held calls again, in the order they came.
        template <class Sprite, class Flush, class Clut>
        static void replay(const GSPrimitiveBatch &first, uint32_t count, Sprite &&sprite, Flush &&flush, Clut &&clut)
        {
            GSPrimitiveBatch b = first;
            const float ox = static_cast<float>(first.state.context.xyoffset.ofx) / 16.0f, oy = static_cast<float>(first.state.context.xyoffset.ofy) / 16.0f;
            for (uint32_t i = 0; i < count; ++i)
            {
                const uint32_t step = i % kTileSteps;
                if (step == kSprites)
                    flush();
                else if (step > kSprites)
                {
                    toTile(b.state, first.state, i / kTileSteps + 1u);
                    clut(b.state.context.tex0, b.state.texclut);
                }
                else
                {
                    const Piece p = piece(step);
                    const float x = ox + static_cast<float>(p.x), y = oy + static_cast<float>(p.y);
                    b.state.context.clamp = wrap(step);
                    place(b.vertices[0], x, y, p.u * 16u + 8u, p.v * 16u + 8u);
                    place(b.vertices[1], x + static_cast<float>(p.w), y + static_cast<float>(p.h), (p.u + p.w) * 16u + 8u, (p.v + p.h) * 16u + 8u);
                    sprite(b);
                }
            }
        }

        // The whole mask as one sprite: a texel per pixel of a 512 x 448 texture (GSRenderer::depthMaskTexture), the state otherwise the pass's.
        static GSPrimitiveBatch whole(const GSPrimitiveBatch &first)
        {
            GSPrimitiveBatch b = first;
            GSContext &c = b.state.context;
            c.clamp = 5u; // CLAMP both ways
            b.state.textureWidth = static_cast<uint16_t>(kWidth);
            b.state.textureHeight = static_cast<uint16_t>(kHeight);
            const float ox = static_cast<float>(c.xyoffset.ofx) / 16.0f, oy = static_cast<float>(c.xyoffset.ofy) / 16.0f;
            place(b.vertices[0], ox, oy, 8u, 8u);
            place(b.vertices[1], ox + static_cast<float>(kWidth), oy + static_cast<float>(kHeight), kWidth * 16u + 8u, kHeight * 16u + 8u);
            return b;
        }

    private:
        static void place(GSVertex &v, float x, float y, uint32_t u, uint32_t t)
        {
            v.x = x;
            v.y = y;
            v.u = static_cast<uint16_t>(u);
            v.v = static_cast<uint16_t>(t);
        }
        static bool corner(const GSVertex &v, const GSVertex &as, float x, float y, uint32_t u, uint32_t t)
        {
            return v.x == x && v.y == y && v.u == u && v.v == t && v.z == 65535.0 && v.r == as.r && v.g == as.g && v.b == as.b && v.a == as.a && v.q == as.q && v.s == as.s &&
                   v.t == as.t && v.fog == as.fog;
        }
        bool sameState(const GSDrawState &st) const
        {
            if (std::memcmp(&m_state, &st, sizeof(GSDrawState)) == 0)
                return true;
            GSDrawState key = st; // other bytes in the padding (submit()'s sameAsKept)
            gsZeroStatePadding(key);
            return std::memcmp(&m_state, &key, sizeof(GSDrawState)) == 0;
        }

        GSPrimitiveBatch m_first{};
        GSDrawState m_state{}; // the state of the tile the list is at
        float m_x = 0.0f, m_y = 0.0f;
        uint32_t m_count = 0u; // calls held
    };
}
