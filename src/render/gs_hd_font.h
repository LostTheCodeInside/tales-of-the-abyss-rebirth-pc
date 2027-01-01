#pragma once
// The game's drawn letters in high resolution (PS2X_NATIVE_HD_FONT): the digits, letters, signs and ready-made words ("Level Up!", "OVER LIMIT")
// that the battle display, the camp menus and the results screen take out of one 256x512 PSMT4 texture. Each is known by a hash of its own cell,
// one by one; what is not known stays the game's texel for texel. The pictures come from closed curves drawn for the port (gs_hd_font_data.inc), at
// the game's places and widths, in the colours of the draw's own palette. There is one picture for each size a letter can have on the screen
// (kScales), made on a worker when it is first wanted, so a number that shrinks reads a smaller picture instead of skipping texels.
// The box of the battle display (frame, plate, the plate behind the face) and the banner of an arte's name (plate, gold frame, the arte's icon) are
// known and drawn the same way out of their own 256x256 texture; the name's letters are the dialogue font's.
// The font's letters are ours wherever the game draws them; the Japanese ones stay the game's. The status icons over the boxes are ours while the
// battle display is on the screen. The plates behind the results' numbers are three small textures of their own. The words of the
// title's menu and the two lines below it are a texture each; the logo is not a font's.
#include "render_device.h"
#include "runtime/gs/gs_types.h"

#include <array>
#include <bitset>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace toa::render
{
    class GSMemory;

    class HdFont
    {
    public:
        static constexpr size_t kMaxCells = 254; // a cell + 1 is a byte
        using Cells = std::bitset<kMaxCells>;
        static constexpr uint32_t kWidth = 256u;
        enum Sheet : uint8_t
        {
            Letters, // 256x512, the letters are in the first 280 rows
            Box,     // 256x256
            Text,    // 256x256, the dialogue font: 24x24 cells
            Panel,   // 64x32 or 32x32: one end or the middle of the plates behind the numbers of the results, a cell each
            Title,   // 256x32 or 512x32: one word of the title's menu or a line below it, a cell each
            Deco,    // 128x64, 8x64 or 64x128: the leaf ends and the line round a place's name, the menu's "New"
            Menu,    // any small one: rules, strips, digits, cursor of the menus; the texture is one picture, which may repeat
            Print,   // 256x256, the battle menu's cards: the lines of small print, a cell each (the USA disc's)
        };
        static constexpr uint32_t rows(Sheet s) { return s == Deco ? 128u : s == Print ? 256u : s >= Panel ? 32u : s == Letters ? 280u : 256u; }
        static constexpr uint32_t height(const GSTex0Reg &tex0) { return 1u << (tex0.th & 15u); }
        static constexpr uint32_t width(const GSTex0Reg &tex0) { return 1u << (tex0.tw & 15u); }
        static constexpr std::array<uint8_t, 4> kScales{2u, 3u, 4u, 6u};       // texels of the picture per texel of the game's
        static constexpr size_t kBudget = 64u << 20u;                          // GPU memory of the pictures; the longest unused go first

        // The cells of one texture that are ours, and the pictures of one palette.
        struct Face;

        // `wait`: the worker's result is waited for (tests: pictures independent of its timing).
        HdFont(Device &device, bool wait);
        ~HdFont();
        HdFont(const HdFont &) = delete;
        HdFont &operator=(const HdFont &) = delete;

        // The menus' small textures: 8 to 128 texels each way, inside one page's width; the 128x256 one of the item icons; the 256x32 one of a long title.
        static bool menuSize(const GSTex0Reg &tex0)
        {
            const uint32_t w = tex0.tw & 15u, h = tex0.th & 15u;
            return tex0.psm == GS_PSM_T4 && ((tex0.tbw == 2u && w >= 3u && w <= 7u && h >= 3u && (h <= 7u || (h == 8u && w == 7u))) || (tex0.tbw == 4u && w == 8u && h == 5u && (tex0.tbp0 & 31u) == 0u));
        }
        static bool candidate(const GSTex0Reg &tex0)
        {
            const uint32_t w = tex0.tw & 15u, h = tex0.th & 15u;
            return menuSize(tex0) || (tex0.psm == GS_PSM_T4 && ((tex0.tbw == 4u && w == 8u && (h == 9u || h == 8u)) || (tex0.tbw == 2u && h == 5u && (w == 5u || w == 6u) && (tex0.tbp0 & 3u) == 0u) ||
                                               (h == 5u && ((tex0.tbw == 4u && w == 8u) || (tex0.tbw == 8u && w == 9u)) && (tex0.tbp0 & 31u) == 0u) ||
                                               (tex0.tbw == 2u && (tex0.tbp0 & 31u) == 0u && ((h == 6u && (w == 7u || w == 3u)) || (h == 7u && w == 6u)))));
        }
        static Sheet sheet(const GSTex0Reg &tex0) { return menuSize(tex0) && !known(tex0) ? Menu : (tex0.th & 15u) == 5u ? ((tex0.tw & 15u) >= 8u ? Title : Panel) : (tex0.th & 15u) == 6u || (tex0.th & 15u) == 7u ? Deco : (tex0.th & 15u) == 8u ? Box : Letters; }
        // What a sprite or triangle shows: its cell + 1 << 16, + the picture's scale it wants (0: neither, the game's own
        // texel). x, y: target pixels; u, v: the game's texels.
        // A 256x256 texture may be the box's or the font's: text() puts the font's answer beside the box's, has() takes the one the face knows.
        // The picture of a whole texture, asked by a primitive that stays inside it across / down (whole()): its opposite edge is not
        // mixed in where the two differ. The game's own edge texel takes half of it, ours would show it as a thin line.
        static constexpr uint32_t kScaleBits = 0x0Fu, kClampU = 0x10u, kClampV = 0x20u;
        static uint32_t text(uint32_t box, uint32_t font) { return box | (font & 0xFF0000u) << 8u | (font & 0xFFu) << 8u; }
        enum Part : uint8_t
        {
            Other,
            BattleBox,  // the box of the battle display: a battle, or its results
            StatusIcon, // ours only there
        };
        static Part part(uint32_t want);
        // The scale for a texture that is one picture, for text() as the font's answer: 0 if it is drawn no larger than the game's texels.
        static uint32_t whole(const float (&x)[3], const float (&y)[3], const float (&u)[3], const float (&v)[3], uint32_t count, uint32_t targetScale, uint32_t width = 0, uint32_t height = 0);
        // The part of the picture a primitive shows, across (low half) and down: its first and last texel + 1 (last << 16); 0: all of it, or it repeats, or
        // it does not end on whole texels. Its neighbour in the texture is another piece: mixed in at the edge it would show as a thin line.
        static bool menu(const Face &face); // a menu's picture, drawn as one
        // The HP, TP and Over Limit bars: a pen's outline (two ends, lines between them) with a pen's strokes laid over it.
        enum Bar : uint8_t
        {
            NoBar,
            BarEnd,
            BarLines,
            BarStrokes,
        };
        static Bar bar(const Face &face);
        static uint64_t piece(const float (&u)[3], const float (&v)[3], uint32_t count, uint32_t width, uint32_t height);
        static uint32_t wanted(Sheet sheet, const float (&x)[3], const float (&y)[3], const float (&u)[3], const float (&v)[3], uint32_t count, uint32_t targetScale, uint32_t width = kWidth);

        // The face for the texture at tex0 in GS memory's CPU copy (null: none of its cells is known).
        std::shared_ptr<Face> find(const GSMemory &memory, const GSTex0Reg &tex0, const uint32_t (&palette)[16], uint64_t field);
        // Once, at the start: the dialogue font's pictures for targets of this scale, there before the first text and as long as this is; and the
        // shapes of the menus' pictures, so that a page has them a field or two after it opens.
        void keep(uint32_t targetScale);
        // The pages of GS memory find() reads: their CPU copy must be current.
        static std::bitset<512> pages(const GSTex0Reg &tex0);
        static uint32_t kind(const Face &face, uint32_t want); // what a draw shows, for the log: its sheet, 8 "New", 9 a status icon
        static bool dialogue(const Face &face); // letters of the dialogue font
        // Which of `want` (wanted()) the face has: its scale, or 0.
        static uint32_t has(const Face &face, uint32_t want);
        // The picture at this scale, or the nearest one there is (its scale in `scale`); null: none yet.
        const Texture *picture(const std::shared_ptr<Face> &face, uint32_t &scale, uint64_t field);
        // Once a field: the worker's results go to the GPU, a few rows a field. `retired` takes the pictures that go.
        void endField(uint64_t field, std::vector<std::unique_ptr<Texture>> &retired);

        struct Stats
        {
            uint64_t looked = 0, looks = 0, faces = 0, made = 0, failed = 0, dropped = 0, lookUs = 0, workUs = 0;
            size_t bytes = 0, peak = 0;
        };
        Stats stats();

        // One picture (its width * scale x rows(sheet) * scale texels, rows top down) of the cells in `have`; the worker's part, also for the unit test.
        static std::vector<uint32_t> paint(Sheet sheet, const Cells &have, const uint32_t (&palette)[16], uint32_t scale, uint32_t width = kWidth);
        // The two lines of small print on the sheet with the camp menu's large words (`area`: where, in its texels): how much of each texel they cover.
        static std::vector<float> smallLines(uint32_t scale, std::array<uint32_t, 4> &area);
        static uint32_t cellCount(); // the letters', then the box's

    private:
        struct Job
        {
            std::shared_ptr<Face> face;
            uint32_t size = 0;
            std::vector<uint32_t> texels;
        };
        // The first 384 rows of the letters are six whole pages one after another, the box's texture four; a plate's piece two or four blocks;
        // a title's word the upper quarter of two or four pages side by side; the others lie in one page.
        static size_t readBytes(const GSTex0Reg &tex0) { const Sheet s = sheet(tex0); return s == Menu ? menuBytes(tex0) : s == Deco ? 8192u : s == Title ? width(tex0) * 64u : s == Panel ? width(tex0) * 16u : (s == Letters ? 6u : 4u) * 8192u; }
        // Sizes the plates, the ornament, "New" and the title's words have too: looked for there first.
        static bool known(const GSTex0Reg &tex0)
        {
            const uint32_t w = tex0.tw & 15u, h = tex0.th & 15u;
            return (h == 5u && (w == 8u || ((w == 5u || w == 6u) && (tex0.tbp0 & 3u) == 0u))) || ((tex0.tbp0 & 31u) == 0u && ((h == 6u && (w == 7u || w == 3u)) || (h == 7u && w == 6u)));
        }
        // Up to the last of its blocks (32x16 texels each; a page has their rows and columns in turns).
        static size_t menuBytes(const GSTex0Reg &tex0)
        {
            const uint32_t w = tex0.tw & 15u, h = tex0.th & 15u;
            if (h > 7u || w > 7u)
                return 2u * 8192u; // two pages
            return 256u * (1u + (h > 4u ? 1u : 0u) + (w > 5u ? 2u : 0u) + (h > 5u ? 4u : 0u) + (w > 6u ? 8u : 0u) + (h > 6u ? 16u : 0u));
        }
        static uint8_t menu(const GSMemory &memory, const GSTex0Reg &tex0, const uint32_t (&palette)[16]); // its number + 1, 0: not known
        // A menu's picture before its colours: how much of each layer shows in each texel. It takes most of the time and is the same for every palette.
        struct Shapes
        {
            std::vector<uint8_t> count, layer; // a texel's layers, then the next one's
            std::vector<float> part;
        };
        static Shapes shapeMenu(uint8_t number, uint32_t scale);
        static std::vector<uint32_t> paintMenu(uint8_t number, const Shapes &shapes, const uint32_t (&palette)[16]);
        static Cells panel(const GSMemory &memory, const GSTex0Reg &tex0);
        static Cells deco(const GSMemory &memory, const GSTex0Reg &tex0);
        const Cells &look(const GSMemory &memory, const GSTex0Reg &tex0);
        static std::shared_ptr<Face> face(Sheet s, const Cells &have, const uint32_t (&palette)[16], uint32_t width);
        bool admit(uint64_t field);
        void upload(std::vector<std::unique_ptr<Texture>> &retired, size_t budget);
        void work();

        Device &m_device;
        bool m_wait = false;
        size_t m_kept = 0; // keep(): the size in kScales
        std::vector<std::shared_ptr<Face>> m_faces;
        struct Look
        {
            uint64_t hash = 0;
            Cells have;
        };
        std::vector<Look> m_looks; // by the hash of the raw pages
        size_t m_lookNext = 0;
        std::vector<Job> m_uploads; // on their way to the GPU
        uint64_t m_field = 0;
        static constexpr uint32_t kNewFaces = 24u; // the results of a battle: 14 at once
        uint64_t m_newSince = 0;
        uint32_t m_newFaces = 0;
        Stats m_stats;

        std::mutex m_mutex; // the four below
        std::condition_variable m_wake, m_idle;
        std::vector<Job> m_jobs, m_done;
        std::vector<uint16_t> m_ahead; // menus' shapes still to make: size << 8 | number, the last one first
        bool m_stop = false, m_busy = false;
        uint64_t m_workUs = 0;
        std::map<uint16_t, Shapes> m_shapes; // the worker's own
        std::thread m_thread;
    };
}
