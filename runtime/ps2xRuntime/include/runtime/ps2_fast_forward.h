#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>

// Fast-forward (B3.3): while the key is held (Tab, toa.ini [Input] FastForwardKey) the EE no longer waits for real time
// (no pacing sleep, no wait for the next vblank's host time), the GS presents at most about 60 images a second (the
// others are skipped; the emulation, the drawing included, still runs), the audio drops what the SPU2 makes. Released,
// the next vblank's host time is re-anchored to now and the audio queue refills to its prime. Never on by itself.
namespace ps2x::ff
{
    inline std::atomic<bool> g_active{false};

    inline bool active() noexcept { return g_active.load(std::memory_order_relaxed); }

    // The host thread, once per input sample. `fields` is the game's field counter (for the log line).
    inline void update(bool held, uint64_t fields) noexcept
    {
        static std::chrono::steady_clock::time_point since;
        static uint64_t fieldsSince = 0u;
        if (held == g_active.load(std::memory_order_relaxed))
            return;
        const auto now = std::chrono::steady_clock::now();
        if (held)
        {
            since = now;
            fieldsSince = fields;
            std::fprintf(stderr, "[ff] on\n");
        }
        else
        {
            std::fprintf(stderr, "[ff] off %.1f %llu\n", std::chrono::duration<double>(now - since).count(),
                         static_cast<unsigned long long>(fields - fieldsSince));
        }
        g_active.store(held, std::memory_order_release);
    }
}
