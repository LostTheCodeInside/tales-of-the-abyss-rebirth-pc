#pragma once
// The game's pace as the EE scheduler sees it, for the host audio queue (ps2_audio_queue.h, PS2X_AUDIO_SLOWGUARD).
// The emulated SPU2 makes 48 kHz of emulated time, so a field that takes longer than its 16.7 ms of real time means
// less sound per real second. The audio queue only notices that from what arrives (0.5 s windows), after the queue has
// already run dry; the scheduler knows it at the first late vblank. Host time only: nothing here touches emulated
// state, so the fingerprint path is unchanged.
#include <atomic>
#include <cstdint>

namespace ps2_audio
{
    struct GamePace
    {
        // The last field's length against the field plus the real time its vblank lost, in 1/1000 (1000 = full speed;
        // a field that lost its own length again = 500). Written by the EE thread once a field.
        std::atomic<uint32_t> fieldSpeedPermille{1000u};
        // Increases with each write above, so a reader sees every new field once.
        std::atomic<uint64_t> fields{0u};
    };

    inline GamePace g_gamePace;

    // EE thread, once a vblank: the real seconds this vblank came too late (beyond the scheduler's catch-up, so time the
    // game really lost) and the field's nominal length.
    inline void noteField(double lostSeconds, double fieldSeconds)
    {
        // A loss this long is a pause, a state load or a debugger stop, not a slow field.
        if (lostSeconds < 0.0 || fieldSeconds <= 0.0 || lostSeconds > 0.25)
            return;
        double ratio = fieldSeconds / (fieldSeconds + lostSeconds);
        ratio = ratio < 0.25 ? 0.25 : (ratio > 1.5 ? 1.5 : ratio);
        g_gamePace.fieldSpeedPermille.store(static_cast<uint32_t>(ratio * 1000.0 + 0.5), std::memory_order_relaxed);
        g_gamePace.fields.fetch_add(1u, std::memory_order_release);
    }
}
