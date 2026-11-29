#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>

// PS2X_PRESENT_PACE's schedule (GSThreadedBackend::PaceVSync), kept apart from the waiting so a test can drive it with
// simulated times (present-pace).
struct GSPresentSchedule
{
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::duration<double, std::milli> kField{1000.0 / 59.94}; // NTSC field
    static constexpr double kRate = 0.98;          // a little faster than the game's cadence: a hold does not carry over
    static constexpr uint32_t kMaxFields = 4u;     // more fields without a new image: loading or a scene change
    static constexpr uint64_t kMaxAhead = 2u;      // fields the EE has already ended after this one: the queue would grow
    static constexpr double kMaxHoldFields = 2.0;  // the longest hold

    Clock::time_point last{}; // when the previous image's hold ended (not snapped to the display's vblank)

    static Clock::duration Fields(double fields) { return std::chrono::duration_cast<Clock::duration>(kField * fields); }

    // When an image the GS thread reached at `now`, `fields` vsyncs after the previous image, may be presented
    // (`now`: at once). A late image goes at once, and the schedule restarts from it.
    Clock::time_point Due(Clock::time_point now, uint32_t fields, uint64_t ahead) const
    {
        if (last == Clock::time_point{} || fields > kMaxFields || ahead >= kMaxAhead)
            return now;
        const Clock::time_point cadence = last + Fields(kRate * fields);
        return std::max(now, std::min(cadence, now + Fields(kMaxHoldFields)));
    }

    // The hold ended at `t` (the present starts). Not the display's next vblank: at 144 Hz that adds ~3.5 ms per image,
    // more than kRate takes back, and every hold would drift to the cap.
    void Presented(Clock::time_point t) { last = t; }
    void Reset() { last = {}; }
};
