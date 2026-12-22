#pragma once

// The game's movies on screen. Every movie frame is 512x448 and stands for a 4:3 picture; the anime and story movies
// carry black bars above and below the picture inside that frame. While one plays, the movie player (src/fmv) names
// the rows that hold the picture, and the renderer's present shows only those, in the picture's own shape, whatever
// [Display] Aspect / Widescreen says for the game. Its own header so that changing it does not rebuild the generated code.

#include <atomic>
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include "runtime/ps2_widescreen.h"

namespace ps2_movie_view
{
    constexpr uint32_t kFrameRows = 448;

    struct Rows
    {
        uint32_t top = 0;
        uint32_t count = 0; // 0: no movie on screen; kFrameRows: the whole frame is picture
    };

    inline std::atomic<uint32_t> g_rows{0};  // top << 16 | count
    inline std::atomic<uint32_t> g_touch{0}; // counts the game's calls for a frame

    inline void set(uint32_t top, uint32_t count) { g_rows.store(top << 16 | count, std::memory_order_relaxed); }
    inline void clear() { g_rows.store(0, std::memory_order_relaxed); }
    inline void touch() { g_touch.fetch_add(1, std::memory_order_relaxed); }

    // TOA_MOVIE_VIEW_HOLD=0: a stopped movie's rows end at once (the picture before the fix).
    inline bool holdOn()
    {
        static const bool on = []
        {
            const char *v = std::getenv("TOA_MOVIE_VIEW_HOLD");
            return !(v && v[0] == '0' && v[1] == '\0');
        }();
        return on;
    }

    // The presenting side's view (one thread; tick: about 60 a second). A movie the game no longer asks for frames of
    // (a save state loaded over it, which may set the tick back) is off after a second.
    class Reader
    {
    public:
        Rows read(uint64_t tick)
        {
            const uint32_t rows = g_rows.load(std::memory_order_relaxed);
            const uint32_t touch = g_touch.load(std::memory_order_relaxed);
            if (touch != m_touch)
            {
                m_touch = touch;
                m_since = tick;
            }
            if (!rows || (tick > m_since ? tick - m_since : m_since - tick) > 60u)
                return {};
            return {rows >> 16, rows & 0xFFFFu};
        }

        // read() for a picture of width x height; draws: a count of the game's own pictures so far (the back end's, it only
        // grows; a movie frame or a clear does not count). A movie stopped early (Start, or the Triangle skip, which presses
        // Start) leaves its last frame on screen for a few more pictures; without its rows that frame shows its black bars
        // and shrinks. Seen on the title's opening movie: the last frame 7 ticks, then black, the title screen 60 ticks
        // later. So the last movie's rows stay while the count is still the one of its last frame and the picture keeps a
        // movie frame's layout (512 x 448), at most half a second: the game's next picture (field, battle, title) ends them.
        Rows read(uint64_t tick, uint32_t width, uint32_t height, uint64_t draws)
        {
            const Rows now = read(tick);
            if (now.count)
            {
                m_last = now;
                m_lastTick = tick;
                m_lastDraws = draws;
                m_held = 0;
                return now;
            }
            const uint64_t age = tick > m_lastTick ? tick - m_lastTick : m_lastTick - tick;
            const bool drew = draws != m_lastDraws;
            if (m_last.count && holdOn() && !drew && width == 512u && height == kFrameRows && age <= 30u)
            {
                if (m_held++ == 0u)
                    std::cout << "[movie-view] the movie stopped with its frame still on screen: its rows stay" << std::endl;
                return m_last;
            }
            if (m_held)
                std::cout << "[movie-view] rows kept for " << m_held << " picture(s) after the movie stopped (ended by "
                          << (drew ? "the game's own picture" : (width == 512u && height == kFrameRows) ? "the half-second cap" : "another layout")
                          << ", next picture " << width << "x" << height << ")" << std::endl;
            m_last = {};
            m_held = 0;
            return {};
        }

    private:
        uint32_t m_touch = 0;
        uint64_t m_since = 0;
        Rows m_last;            // the rows of the movie last shown
        uint64_t m_lastTick = 0;
        uint32_t m_held = 0;    // pictures shown with m_last since the movie stopped
        uint64_t m_lastDraws = 0; // read()'s draws at the movie's last frame
    };

    // Width / height of `count` rows of a movie frame.
    inline float aspect(uint32_t count) { return count ? 4.0f / 3.0f * static_cast<float>(kFrameRows) / static_cast<float>(count) : 0.0f; }

    // The movie player has already identified and excluded the encoded black bars in Rows.
    // Mode 1 keeps every picture row; only the explicit fill mode may crop the picture further.
    inline Rows ultrawideCrop(Rows rows)
    {
        if (!rows.count)
            return rows;
        static const char cropMode = [] {
            const char *enabled = std::getenv("TOA_MOVIE_ULTRAWIDE");
            return enabled && (enabled[0] == '1' || enabled[0] == '2') && enabled[1] == '\0' ? enabled[0] : '0';
        }();
        static const float wide = [] {
            const char *mode = std::getenv("PS2X_WIDESCREEN");
            return mode ? ps2_widescreen::aspect(mode) : 0.0f;
        }();
        if (cropMode != '2')
            return rows;
        if (wide <= aspect(rows.count))
            return rows;
        uint32_t kept = static_cast<uint32_t>((4.0f / 3.0f) * static_cast<float>(kFrameRows) / wide + 0.5f);
        if (kept == 0u || kept >= rows.count)
            return rows;
        rows.top += (rows.count - kept) / 2u;
        rows.count = kept;
        return rows;
    }
}
