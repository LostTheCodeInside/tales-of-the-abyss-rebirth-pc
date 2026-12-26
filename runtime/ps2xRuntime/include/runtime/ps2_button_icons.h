#pragma once

// Button icons that follow the device (btn-icons-1123): a game's PS button icon textures swapped for Xbox or keyboard
// ones while they go to the GS. PS2X_BUTTON_ICONS (toa.ini [Input] ButtonIcons) = playstation (default: nothing is
// touched), auto (the last device used: keyboard -> key caps, an Xbox pad -> Xbox, any other pad -> PS), xbox or
// keyboard. The game hands over its art as a Table (register()); gs_frontend.cpp swaps the uploads on the GS thread,
// the input side (ps2_host_input.cpp) only writes the atomics below.

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <vector>

#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmt4.h"

namespace ps2x::btnicons
{
    enum Set : uint8_t
    {
        PlayStation,
        Xbox,
        Keyboard,
        SetCount
    };

    enum Mode : uint8_t
    {
        Off, // playstation: the hooks return at once
        Auto,
        FixedXbox,
        FixedKeyboard
    };

    // PS buttons with an icon texture of their own.
    enum Button : uint8_t
    {
        Cross,
        Circle,
        Square,
        Triangle,
        L1,
        R1,
        L2,
        R2,
        L3,
        R3,
        Select,
        Start,
        ButtonCount
    };

    struct Icon
    {
        uint64_t hash;         // hash() of the game's upload
        uint16_t width;        // texels of the PSMT4 texture: 64x32 (two 32x32 cells) or 64x64 (two 64x32 cells)
        uint16_t height;
        Button button;
        const uint8_t *xbox;   // index map, two texels a byte (low nibble = even x), rows top down; width * height / 2
        const uint8_t *keycap; // the same for the key cap; the label is drawn into labelBox
    };

    // One button's own CLUT with one entry changed while the Xbox set is shown. The game sends a CT32 16x2 copy of it right
    // behind the icon's texture (kClutBlocks further): entries 0-7 in the first 32 bytes, 8-15 in bytes 64-95.
    struct Clut
    {
        Button button;
        uint8_t palette[64]; // the game's 16 entries, RGBA; anything else is left alone
        uint8_t entry;
        uint8_t xbox[4];     // RGBA of that entry in the Xbox set
    };
    constexpr uint32_t kClutBlocks = 0x20u, kClutBytes = 128u;

    inline bool clutMatches(const Clut &clut, const uint8_t *data, uint32_t size)
    {
        return size == kClutBytes && std::memcmp(data, clut.palette, 32u) == 0 && std::memcmp(data + 64u, clut.palette + 32u, 32u) == 0;
    }

    inline std::vector<uint8_t> clutBytes(const Clut &clut, const uint8_t *data)
    {
        std::vector<uint8_t> out(data, data + kClutBytes);
        std::memcpy(out.data() + (clut.entry & 8u) * 8u + (clut.entry & 7u) * 4u, clut.xbox, 4u);
        return out;
    }

    struct Table
    {
        const Icon *icons;
        uint32_t count;
        const uint8_t *font7;       // 5x7 glyphs, one byte a row (bit 7 = left), codes 1-4 (arrows) then 0x20-0x7E
        const uint8_t *font5;       // 3x5 glyphs, same order
        const uint8_t (*labelSmall)[4]; // per cell: x, y, w, h of the label box (64x32 textures)
        const uint8_t (*labelWide)[4];  // the same for 64x64 textures
        uint8_t labelInk;           // CLUT index of the label
        const Clut *clut;           // or nullptr
    };

    inline Mode mode()
    {
        static const Mode value = []
        {
            const char *v = std::getenv("PS2X_BUTTON_ICONS");
            const std::string_view s = v ? v : "";
            if (s == "auto")
                return Auto;
            if (s == "xbox")
                return FixedXbox;
            if (s == "keyboard")
                return FixedKeyboard;
            return Off;
        }();
        return value;
    }

    inline std::atomic<const Table *> g_table{nullptr};
    inline void registerTable(const Table *table) { g_table.store(table, std::memory_order_release); }

    // Auto mode: the set of the device used last (window thread writes, GS thread reads).
    inline std::atomic<uint8_t> g_autoSet{PlayStation};

    // Key cap labels (up to 3 characters, little endian in a uint32; 0 = no key bound: the PS icon stays). Written by
    // the input side before g_labelsReady, and again when the Controls page changes a key (then g_labelEpoch goes up).
    inline std::array<std::atomic<uint32_t>, ButtonCount> g_keyLabels{};
    inline std::atomic<bool> g_labelsReady{false};
    inline std::atomic<uint32_t> g_labelEpoch{0};

    // Bumped when GS memory is replaced wholesale (state load, GS reset): where an icon was uploaded before no longer
    // holds it, so a device switch must not re-upload there.
    inline std::atomic<uint32_t> g_vramEpoch{0};

    inline Set wantedSet()
    {
        switch (mode())
        {
        case Auto:
            return static_cast<Set>(g_autoSet.load(std::memory_order_relaxed));
        case FixedXbox:
            return Xbox;
        case FixedKeyboard:
            return Keyboard;
        default:
            return PlayStation;
        }
    }

    // FNV-1a 64 over little-endian qwords, then xor the size (sizes are multiples of 8).
    inline uint64_t hash(const uint8_t *data, uint32_t size)
    {
        uint64_t h = 0xcbf29ce484222325ull;
        for (uint32_t i = 0; i + 8u <= size; i += 8u)
        {
            uint64_t w;
            std::memcpy(&w, data + i, 8u);
            h = (h ^ w) * 0x100000001b3ull;
        }
        return h ^ size;
    }

    // The label's glyph rows: 5x7 for one character, else 3x5. Unknown characters: empty.
    inline const uint8_t *glyph(const Table &table, bool big, char ch)
    {
        const unsigned c = static_cast<unsigned char>(ch);
        unsigned slot;
        if (c >= 1u && c <= 4u)
            slot = c - 1u;
        else if (c >= 0x20u && c <= 0x7Eu)
            slot = 4u + (c - 0x20u);
        else
            return nullptr;
        return big ? table.font7 + slot * 7u : table.font5 + slot * 5u;
    }

    // Index map (one byte a texel) of an icon in a set; the key cap gets `label` drawn into each cell's box.
    inline std::vector<uint8_t> indexMap(const Table &table, const Icon &icon, Set set, std::string_view label)
    {
        const uint32_t w = icon.width, h = icon.height;
        const uint8_t *packed = set == Xbox ? icon.xbox : icon.keycap;
        std::vector<uint8_t> map(static_cast<size_t>(w) * h);
        for (uint32_t i = 0; i < w * h; ++i)
            map[i] = (packed[i >> 1u] >> ((i & 1u) * 4u)) & 0xFu;
        if (set != Keyboard || label.empty())
            return map;
        const bool big = label.size() == 1u;
        const uint32_t gw = big ? 5u : 3u, gh = big ? 7u : 5u;
        const uint32_t textW = static_cast<uint32_t>(label.size()) * (gw + 1u) - 1u;
        const uint8_t (*boxes)[4] = h == 32u ? table.labelSmall : table.labelWide;
        for (uint32_t cell = 0; cell < 2u; ++cell)
        {
            const uint32_t ox = h == 32u ? 32u * cell : 0u, oy = h == 32u ? 0u : 32u * cell;
            const uint8_t *box = boxes[cell];
            const int x0 = static_cast<int>(ox + box[0]) + (static_cast<int>(box[2]) - static_cast<int>(textW)) / 2;
            const int y0 = static_cast<int>(oy + box[1]) + (static_cast<int>(box[3]) - static_cast<int>(gh)) / 2;
            for (size_t k = 0; k < label.size(); ++k)
            {
                const uint8_t *rows = glyph(table, big, label[k]);
                if (!rows)
                    continue;
                for (uint32_t gy = 0; gy < gh; ++gy)
                    for (uint32_t gx = 0; gx < gw; ++gx)
                    {
                        if (!(rows[gy] & (0x80u >> gx)))
                            continue;
                        const int x = x0 + static_cast<int>(k * (gw + 1u) + gx), y = y0 + static_cast<int>(gy);
                        // cut to the box, as the generator's draw_label does
                        if (x < static_cast<int>(ox + box[0]) || x >= static_cast<int>(ox + box[0] + box[2]) ||
                            y < static_cast<int>(oy + box[1]) || y >= static_cast<int>(oy + box[1] + box[3]))
                            continue;
                        map[static_cast<size_t>(y) * w + static_cast<size_t>(x)] = table.labelInk;
                    }
            }
        }
        return map;
    }

    // The game uploads these PSMT4 textures as PSMCT16 (width/2 x height/2, buffer width 1): the upload's bytes for an
    // index map, through GS memory order (T4 at buffer width 2 over the same page as CT16 at width 1).
    inline std::vector<uint8_t> uploadBytes(const std::vector<uint8_t> &map, uint32_t w, uint32_t h)
    {
        std::vector<uint8_t> vram(16384u, 0u);
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x)
            {
                const uint32_t nib = GSPSMT4::addrPSMT4(0u, 2u, x, y);
                if ((nib >> 1u) >= vram.size())
                    continue;
                uint8_t &b = vram[nib >> 1u];
                b = static_cast<uint8_t>((nib & 1u) ? ((b & 0x0Fu) | (map[y * w + x] << 4u)) : ((b & 0xF0u) | map[y * w + x]));
            }
        const uint32_t rrw = w / 2u, rrh = h / 2u;
        std::vector<uint8_t> out(static_cast<size_t>(rrw) * rrh * 2u);
        for (uint32_t k = 0; k < rrw * rrh; ++k)
        {
            const uint32_t a = GSPSMCT16::addrPSMCT16(0u, 1u, k % rrw, k / rrw);
            if (a + 1u < vram.size())
            {
                out[k * 2u] = vram[a];
                out[k * 2u + 1u] = vram[a + 1u];
            }
        }
        return out;
    }

    inline std::string_view label(uint32_t packed, char (&buf)[4])
    {
        size_t n = 0;
        for (; n < 3u && ((packed >> (8u * n)) & 0xFFu) != 0u; ++n)
            buf[n] = static_cast<char>((packed >> (8u * n)) & 0xFFu);
        buf[n] = '\0';
        return {buf, n};
    }
}
