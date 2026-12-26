// pace-rate-1212 (user decision: option 2): the esrgan texture network's GPU budget per present, from the real present period.
// pace = clamp(period - 12.5 ms, 1, 4): 4 ms up to ~60.6 Hz (a 16.7 ms frame has the room), 1 ms from 74 Hz up
// (120 / 144 / 240 / no limit keep the 1 ms that pace144-1212 measured as free on a GTX 1650). The period is the median of
// the last real present intervals (the presenter's at 60, the show thread's above 60), so a "no limit" rate or a monitor
// that runs off its nominal rate gets its measured period; fewer than 8 intervals, or none valid: the 1 ms floor.
// A game that runs slow at 60 (longer intervals) keeps 4 ms; its late presents still hold the network (TexPace's late rule).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace toa::render
{
    constexpr double kTexPaceRateMin = 1.0, kTexPaceRateMax = 4.0, kTexPaceRateRoom = 12.5;

    inline double texPaceRateMs(double medianIntervalMs, size_t samples)
    {
        if (samples < 8u || !std::isfinite(medianIntervalMs) || !(medianIntervalMs > 0.0))
            return kTexPaceRateMin;
        return std::clamp(medianIntervalMs - kTexPaceRateRoom, kTexPaceRateMin, kTexPaceRateMax);
    }

    // texbudget-1222 (PS2X_NATIVE_TEX_PACE_GPU, default on): the rule above gave 4 ms at 60 also where the game alone fills the GPU (Engeve on a GTX 1650:
    // 15 to 18 of 16.7 ms), and pictures came late until every texture of the disc was on disk. Now the budget is what the GPU has left: with the game's
    // share of the GPU's time measured, the network fills it up to 75 %, at most half a present period and 8 ms. Under 0.3 ms: nothing for the bake of
    // the rest of the disc. A texture the scene waits for (it is shown unscaled until then) always gets texPaceSceneMs, also while a late picture holds the
    // bake.
    constexpr double kTexPaceShare = 0.75, kTexPaceLeast = 0.3, kTexPaceMost = 8.0;

    // The game's share of the GPU's time. `parked30`: field60 holds this map at 30 game ticks; the budget reckons with the 60 it may go back to.
    inline double texPaceShareOf(double flightMs, double presentMs, double wallMs, bool parked30)
    {
        return wallMs > 0.0 ? (flightMs * (parked30 ? 2.0 : 1.0) + presentMs) / wallMs : 1.0;
    }

    // Once per texture: the result stays in the cache. A map that field60 holds at 30 has 33 ms for a picture of the game, about twice what it needs, and
    // shows 35 to 40 pictures a second there: 3 ms each are a 256x512 texture (about 6 s of a GTX 1650) in under a minute.
    inline double texPaceSceneMs(bool parked30)
    {
        return parked30 ? 3.0 : kTexPaceRateMin;
    }

    // net-hold-1223 (PS2X_NATIVE_TEX_PACE_CALM, default on; =0: every late picture holds, as before). A late picture holds the network for 8 pictures, in
    // case its work on the card made it late. Where the game leaves much of the card idle, late pictures come from the game's own threads (the world map on
    // a GTX 1650: 35 % of the card, a third of the pictures late with or without the network), and the hold never ended: a view took minutes instead of
    // seconds. So a late picture holds only when the game's measured share of the card is at least this, or not known. Engeve is at 65 to 90 %.
    constexpr double kTexPaceCalm = 0.6;
    inline bool texPaceLateHolds(bool shareKnown, double gameShare)
    {
        return !shareKnown || !(gameShare < kTexPaceCalm);
    }

    inline double texPaceRoomMs(double medianIntervalMs, size_t samples, double gameShare)
    {
        if (samples < 8u || !std::isfinite(medianIntervalMs) || !(medianIntervalMs > 0.0) || !std::isfinite(gameShare))
            return kTexPaceRateMin;
        const double room = (kTexPaceShare - std::max(gameShare, 0.0)) * medianIntervalMs;
        return room < kTexPaceLeast ? 0.0 : std::min({room, 0.5 * medianIntervalMs, kTexPaceMost});
    }
}
