#pragma once
// h1-budget (finding 021, 2026-11-18): the in-between frames' present spacing against the display, and the counters of
// the 10 s `[interp] budget` line. Shared by PCSX2's GS path (runtime/ps2xRuntime/src/lib/gs/gs_pcsx2_backend.cpp, M3)
// and the native renderer's (src/render/gs_native_frame_rate.cpp, M3). Header only, no dependencies: the callers pass
// the display's refresh (hostDisplayRefreshHz, ps2_host_backend.h) and their clock in ms.
//
// Display cap: in-between presents are never closer than the display's refresh period. With 120 asked on a 60 Hz
// panel the clock otherwise asks for two or three in-between images per frame; a FIFO swap chain (MoltenVK offers no
// mailbox) blocks each extra present until a vblank, the pass cost grows past a field and the GS thread falls behind
// the game. Capped, a 30 frame scene gets two in-between images per frame on a 60 Hz panel (60 new images a second
// instead of 30); a 60 frame scene has one slot per frame there, which shows the real image (no in-between pass: the
// panel cannot show more than the game draws). A display at or above the asked rate changes nothing. Unlocked (no
// asked period) is capped to the display only when the presents are known to wait for the vblank (PS2X_PCSX2_VSYNC=1,
// FIFO asked); with 0 or 2 (immediate or mailbox asked, the swap chain may still fall back to FIFO: not known here) or
// unset it stays uncapped, as before h1-budget.
//
// Block guard (the refresh unknown or wrong): while the present call's mean time stays over half the spacing, the
// spacing widens to the measured time between presents (at most twice the spacing). It narrows again 2 s after the
// last blocked present; when it blocks again within that time of narrowing, the next hold is twice as long (up to
// 32 s; a minute without a block resets it to 2 s). Only the spacing changes: the real image keeps its time.
//
// PS2X_FRAME_RATE_DISPLAY_HZ: unset = the host window's display (0 = unknown: no cap), 0 = neither the cap nor the guard
// (the spacing before h1-budget, A/B), N (20-1000) = a display of N Hz (tests, the simulated clock).
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace toa::interp
{
    class PresentBudget
    {
    public:
        enum Refusal : uint32_t
        {
            GameWaits = 0, // the game thread waited for the GS thread: the real pass at once
            NoFit,         // the real pass would not fit in the window after this one
            OneSlot,       // the display has one slot in this frame's window: it shows the real image
            Refusals
        };

        // -1 = from the host window, 0 = off, else the display's Hz.
        static double EnvHz()
        {
            static const double hz = []
            {
                const char *v = std::getenv("PS2X_FRAME_RATE_DISPLAY_HZ");
                if (!v || !*v)
                    return -1.0;
                char *end = nullptr;
                const double h = std::strtod(v, &end);
                if (h >= 20.0 && h <= 1000.0)
                    return h;
                if (end == v || h != 0.0) // not a number, or one outside the range
                    std::fprintf(stderr, "[interp] PS2X_FRAME_RATE_DISPLAY_HZ=%.32s is not 0 or 20-1000: taken as 0 (no display cap, no guard)\n", v);
                return 0.0;
            }();
            return hz;
        }

        // The presents are known to wait for the vblank: FIFO asked (PS2X_PCSX2_VSYNC=1; Display.Vsync in toa.ini). Read as
        // the swap chains read it (atoi: "01" and "1 " are 1 too).
        static bool EnvPresentsWait()
        {
            static const bool fifo = []
            {
                const char *v = std::getenv("PS2X_PCSX2_VSYNC");
                return v && *v && std::atoi(v) == 1;
            }();
            return fifo;
        }

        // The spacing of the next presents in ms: the asked period (0 = unlocked), the display's and the guard's.
        double Spacing(double periodMs, double displayHz, double nowMs) { return Spacing(periodMs, displayHz, nowMs, EnvPresentsWait()); }
        double Spacing(double periodMs, double displayHz, double nowMs, bool presentsWait)
        {
            const double env = EnvHz();
            if (env == 0.0)
            {
                m_base = m_spacing = periodMs;
                m_displayHz = 0.0;
                return m_spacing;
            }
            const double hz = env > 0.0 ? env : displayHz;
            // hz-over-1218 B2: with FollowDisplayWhenUnlocked (the native renderer's warp path) unlocked (period 0) follows the display
            // when its rate is known: the in-between slots get the display's spacing, as at Auto; without it every slot sat at "now" and
            // the late-show rule dropped them all (60/s on a 144 Hz panel). A frame rate (period > 0), FIFO and the PCSX2 GS path (no
            // flag) are unchanged; an unknown display rate (0) keeps the old unlocked spacing of 0.
            m_displayHz = hz >= 20.0 && hz <= 1000.0 && (periodMs > 0.0 || presentsWait || m_unlockedFollowsDisplay) ? hz : 0.0;
            m_base = std::max(periodMs, m_displayHz > 0.0 ? 1000.0 / m_displayHz : 0.0);
            if (m_widened > 0.0 && nowMs - m_lastBlock > m_holdMs)
            {
                m_win.widenedMs += std::max(m_lastBlock - m_widenedAt, 0.0); // the log restarts m_widenedAt per line
                m_widened = 0.0;
                m_narrowedAt = nowMs;
            }
            if (m_lastBlock >= 0.0 && nowMs - m_lastBlock > 60000.0)
                m_holdMs = kHoldMs;
            m_spacing = m_widened > 0.0 ? std::max(m_base, m_widened) : m_base;
            return m_spacing;
        }

        // After a present: the GIF send time of its pass (ms, -1 = unknown), the present call's time and when it
        // returned. measured = false (the simulated clock): counted only.
        // guard-1222, guard2-1222: paceMs = the part of callMs in which our own presenter thread only held an earlier show back for its time.
        // No display blocked there, so it is left out: counted, it widened the spacing to the rate the pictures come at, the full queue never
        // emptied and the guard held itself (30 a second at Engeve instead of 60). A present or acquire call that blocks still counts.
        void Presented(double sendMs, double callMs, double doneMs, bool between, bool measured, double paceMs = 0.0)
        {
            if (paceMs > 0.0)
            {
                m_win.paceMs += std::min(paceMs, callMs);
                callMs = std::max(callMs - paceMs, 0.0);
            }
            ++(between ? m_win.betweens : m_win.reals);
            if (!measured)
                return;
            if (between && sendMs >= 0.0)
                m_sendEma = m_sendEma == 0.0 ? sendMs : m_sendEma * 0.8 + sendMs * 0.2;
            m_callEma = m_callEma == 0.0 ? callMs : m_callEma * 0.8 + callMs * 0.2;
            if (m_lastDone >= 0.0)
            {
                const double gap = doneMs - m_lastDone;
                if (gap > 0.0 && gap < 100.0)
                    m_gapEma = m_gapEma == 0.0 ? gap : m_gapEma * 0.8 + gap * 0.2;
            }
            m_lastDone = doneMs;
            if (EnvHz() == 0.0 || m_base <= 0.0 || m_callEma <= 0.5 * m_base)
                return;
            if (m_widened == 0.0)
            {
                ++m_win.widens;
                if (m_narrowedAt >= 0.0 && doneMs - m_narrowedAt < m_holdMs)
                    m_holdMs = std::min(m_holdMs * 2.0, kMaxHoldMs);
                m_widenedAt = doneMs;
            }
            m_widened = std::clamp(m_gapEma, m_base, 2.0 * m_base);
            m_lastBlock = doneMs;
        }

        void Refused(Refusal why) { ++m_win.refused[why]; }

        // A state load or a restart of the interpolator: no measured times, no widening, a new log window.
        void Reset()
        {
            const bool follow = m_unlockedFollowsDisplay;
            *this = PresentBudget{};
            m_unlockedFollowsDisplay = follow;
        }

        // hz-over-1218 B2: see Spacing (set once by the native renderer).
        void FollowDisplayWhenUnlocked(bool on) { m_unlockedFollowsDisplay = on; }

        // hz-over-1218: the frame rate changed at run time (the settings panel): a widening the guard built up for the old rate
        // ends now instead of after its hold (2-32 s).
        void EndWidening(double nowMs)
        {
            if (m_widened > 0.0)
            {
                m_win.widenedMs += std::max(nowMs - std::max(m_widenedAt, m_winStart), 0.0);
                m_widened = 0.0;
                m_narrowedAt = nowMs;
            }
            m_holdMs = kHoldMs;
        }

        // One line per 10 s (tag: "native" or "pcsx2"); passEmaMs = the caller's pass cost (send + present call).
        void MaybeLog(const char *tag, double nowMs, double passEmaMs)
        {
            if (m_winStart < 0.0)
                m_winStart = nowMs;
            if (nowMs - m_winStart < 10000.0)
                return;
            const double widened = m_win.widenedMs + (m_widened > 0.0 ? nowMs - std::max(m_widenedAt, m_winStart) : 0.0);
            std::fprintf(stderr,
                         "[interp] budget %s: %.1f s, %u in-between and %u real presents, refused %u (game thread waits) %u "
                         "(no fit) %u (one display slot); pass %.2f ms (EMA), send %.2f, present call %.2f, %.2f ms between presents; display "
                         "%.2f Hz, spacing %.3f ms, guard %u widens (%.1f s, hold %.0f s), %.1f ms of waits for our own pacing left out\n",
                         tag, (nowMs - m_winStart) / 1000.0, m_win.betweens, m_win.reals, m_win.refused[GameWaits],
                         m_win.refused[NoFit], m_win.refused[OneSlot], passEmaMs, m_sendEma, m_callEma, m_gapEma, m_displayHz, m_spacing,
                         m_win.widens, std::max(widened, 0.0) / 1000.0, m_holdMs / 1000.0, m_win.paceMs);
            m_win = Window{};
            m_winStart = nowMs;
            if (m_widened > 0.0)
                m_widenedAt = nowMs;
        }

        // The display, not the asked rate, sets the spacing (so a window may hold a single slot).
        bool Capped(double periodMs) const { return m_displayHz > 0.0 && (periodMs <= 0.0 || m_base > periodMs * 1.02); }

    private:
        static constexpr double kHoldMs = 2000.0, kMaxHoldMs = 32000.0;
        struct Window
        {
            uint32_t betweens = 0, reals = 0, widens = 0;
            uint32_t refused[Refusals] = {};
            double widenedMs = 0.0, paceMs = 0.0;
        };
        Window m_win;
        double m_winStart = -1.0;
        double m_displayHz = 0.0, m_base = 0.0, m_spacing = 0.0;
        double m_sendEma = 0.0, m_callEma = 0.0, m_gapEma = 0.0, m_lastDone = -1.0;
        bool m_unlockedFollowsDisplay = false;
        double m_widened = 0.0, m_widenedAt = -1.0, m_lastBlock = -1.0, m_narrowedAt = -1.0, m_holdMs = kHoldMs;
    };
} // namespace toa::interp
