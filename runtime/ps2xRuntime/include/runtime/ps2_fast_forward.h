#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>

// Fast-forward (B3.3): while held or toggled on (Backspace by default) the EE no longer waits for real
// time (no pacing sleep, no wait for the next vblank's host time), the GS presents at most about 60 images a second (the
// others are skipped; the emulation, the drawing included, still runs), the audio drops what the SPU2 makes. When turned off,
// the next vblank's host time is re-anchored to now and the audio queue refills to its prime. Never on by itself.
//
// Cutscene skip (cutscene-skip-1214) runs the same way through setSkip(): the game goes on at full speed until the
// event ends. While it runs the presents drop to about 10 a second (a covered screen), and the native GS may drop the
// draws (setDiscardDraws) since nothing drawn is shown.
namespace ps2x::ff
{
    enum class Manual { Off, Hold, Toggle };

    // Window thread. The keyboard backend supplies non-repeat presses (including short taps).
    // Gamepads supply levels, so a button must be seen up before its first press counts.
    struct Input
    {
        bool toggle = false;
        bool keyDown = false;
        bool keyPressed = false;
        uint32_t padId = 0;
        bool buttonDown = false;
        bool blocked = false;
        bool focused = true;
    };

    struct Controls
    {
        bool wasToggle = false;
        uint32_t previousPad = 0;
        bool buttonReady = false;
        bool latched = false;
        bool fromPad = false;

        Manual sample(const Input &in, bool reset) noexcept
        {
            const bool changed = wasToggle != in.toggle;
            wasToggle = in.toggle;
            const bool allowed = in.focused && !in.blocked;
            const bool padChanged = previousPad != in.padId;
            previousPad = in.padId;
            const bool buttonPressed = !padChanged && in.buttonDown && buttonReady;
            buttonReady = allowed && in.padId && !in.buttonDown;
            if (!in.toggle)
            {
                latched = false;
                return allowed && (in.keyDown || (in.padId && in.buttonDown)) ? Manual::Hold : Manual::Off;
            }
            if (!allowed || changed || reset || (latched && fromPad && padChanged))
                latched = false;
            else if (in.keyPressed || buttonPressed)
            {
                latched = !latched;
                fromPad = latched && !in.keyPressed;
            }
            return latched ? Manual::Toggle : Manual::Off;
        }
    };

    inline std::atomic<Manual> g_manual{Manual::Off};
    inline std::atomic<bool> g_cancelToggle{false};
    inline std::atomic<bool> g_skip{false};    // a cutscene skip runs (src/cutscene_skip.cpp)
    inline std::atomic<bool> g_discard{false}; // the threaded GS drops draw commands (cutscene skip, native only)

    // A load or skip on the EE thread can happen between two samples. Mask the latch immediately.
    // Only the window thread clears the request, after publishing Off.
    inline void cancelToggle() noexcept { g_cancelToggle.store(true, std::memory_order_release); }
    inline Manual manual() noexcept
    {
        const Manual state = g_manual.load(std::memory_order_relaxed);
        return state == Manual::Toggle && g_cancelToggle.load(std::memory_order_acquire) ? Manual::Off : state;
    }
    inline bool toggled() noexcept { return manual() == Manual::Toggle; }
    inline bool active() noexcept
    {
        return manual() != Manual::Off || g_skip.load(std::memory_order_relaxed);
    }
    inline bool skipping() noexcept { return g_skip.load(std::memory_order_relaxed); }
    inline bool discardDraws() noexcept { return g_discard.load(std::memory_order_relaxed); }

    // The shortest gap between two presents while fast (ms): 16 for the key, 100 for a skip (nothing new is shown).
    inline double presentGapMs() noexcept { return skipping() ? 100.0 : 16.0; }

    // EE thread (cutscene skip): the skip runs / stops. Logged like the key.
    inline void setSkip(bool on) noexcept
    {
        if (g_skip.exchange(on, std::memory_order_acq_rel) != on)
        {
            if (on)
                cancelToggle();
            std::fprintf(stderr, "[ff] skip %s\n", on ? "on" : "off");
        }
    }
    inline void setDiscardDraws(bool on) noexcept { g_discard.store(on, std::memory_order_release); }

    inline void publish(Manual state, uint64_t fields) noexcept
    {
        static std::chrono::steady_clock::time_point since;
        static uint64_t fieldsSince = 0u;
        if (state == g_manual.load(std::memory_order_relaxed))
            return;
        const auto now = std::chrono::steady_clock::now();
        if (state != Manual::Off)
        {
            since = now;
            fieldsSince = fields;
            std::fprintf(stderr, "[ff] on\n");
        }
        else
        {
            std::fprintf(stderr, "[ff] off %.1f %llu\n", std::chrono::duration<double>(now - since).count(),
                         static_cast<unsigned long long>(fields >= fieldsSince ? fields - fieldsSince : 0u));
        }
        g_manual.store(state, std::memory_order_release);
    }

    // Once per host sample. A pending cancellation always produces Off before it is acknowledged.
    inline void update(const Input &in, uint64_t fields) noexcept
    {
        static Controls controls;
        const bool cancel = in.toggle && g_cancelToggle.load(std::memory_order_acquire);
        publish(controls.sample(in, cancel || skipping()), fields);
        if (cancel)
            g_cancelToggle.store(false, std::memory_order_release);
    }
}
