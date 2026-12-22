#pragma once

// Anime4K mode A for the Sofdec movies (anime4k-build-1219): Clamp_Highlights -> Restore_CNN_M -> Upscale_CNN_x2_M on the
// movie picture, then the present's normal scaler (anime4k/gs_anime4k.hlsl, vk/vk_movie_upscale.inc). Movies only: the pass
// is asked for only while a movie plays on the movie-view path (ps2_movie_view.h), and its pipelines and images are made at
// the first movie frame; field, battle, menus, in-engine cutscenes and the game-drawn staff roll never reach it.
//   PS2X_MOVIE_UPSCALE        unset / 1: on (Vulkan; Direct3D 12 and the PCSX2 GS keep bilinear), 0: off (today's picture),
//                             force: on also on a CPU Vulkan device (lavapipe; tests)
//   PS2X_MOVIE_UPSCALE_BUDGET_MS  the network's GPU time per movie frame above which it turns off for the session (3 frames
//                             in a row; default 8, 0: never)

#include <cstdlib>
#include <cstring>

namespace toa::render::movie_upscale
{
    enum class Mode
    {
        Off,
        On,
        Force
    };

    inline Mode mode()
    {
        static const Mode m = []
        {
            const char *v = std::getenv("PS2X_MOVIE_UPSCALE");
            if (!v || !*v || std::strcmp(v, "1") == 0)
                return Mode::On;
            if (std::strcmp(v, "force") == 0)
                return Mode::Force;
            return Mode::Off; // 0 and anything unknown: today's picture
        }();
        return m;
    }

    inline double budgetMs()
    {
        static const double ms = []
        {
            const char *v = std::getenv("PS2X_MOVIE_UPSCALE_BUDGET_MS");
            if (!v || !*v)
                return 8.0;
            const double d = std::atof(v);
            return d >= 0.0 && d <= 1000.0 ? d : 8.0;
        }();
        return ms;
    }
}
