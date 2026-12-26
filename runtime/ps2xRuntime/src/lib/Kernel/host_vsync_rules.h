#pragma once
// The rules of the emulated vblank's lock to the host display, without a clock and without <windows.h>, so a test can run them
// (EeScheduler.cpp lockToHostVsync applies them, host_vsync.cpp measures). vrrlock-1223.
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace ps2x::hostvsync
{
    inline constexpr int64_t kEmulatedFieldNs = 16683400; // NTSC field (1001/60000 s)

    // Refreshes per emulated field: 1 on a 60 Hz display, 2/3/4 at 120/180/240 Hz (each image then stays exactly
    // that many refreshes). 0 = no whole multiple within 2% (75, 144, 165 Hz...): those cannot show 60 images a
    // second evenly without VRR, so the clock is left alone.
    inline int64_t refreshesPerField(int64_t periodNs) noexcept
    {
        for (int64_t n = 1; n <= 8; ++n)
            if (periodNs * n >= kEmulatedFieldNs * 98 / 100 && periodNs * n <= kEmulatedFieldNs * 102 / 100)
                return n;
        return 0;
    }

    // How far (ns) the next emulated vblank lies from its place in the host refresh, for a vblank due sinceVblankNs after a host one.
    inline int64_t phaseErrorNs(int64_t sinceVblankNs, int64_t periodNs, double targetPhase60Ns) noexcept
    {
        const int64_t targetPhaseNs = static_cast<int64_t>(targetPhase60Ns * static_cast<double>(periodNs) / static_cast<double>(kEmulatedFieldNs));
        int64_t phase = sinceVblankNs % periodNs;
        if (phase < 0)
            phase += periodNs;
        int64_t error = phase - targetPhaseNs;
        if (error > periodNs / 2)
            error -= periodNs;
        else if (error < -periodNs / 2)
            error += periodNs;
        return error;
    }

    // The pull of one field: 1/8 of the error, at most 0.25 ms (1.5 % of a field).
    inline int64_t lockStepNs(int64_t errorNs) noexcept
    {
        constexpr int64_t kMaxStepNs = 250000;
        return std::clamp<int64_t>(-errorNs / 8, -kMaxStepNs, kMaxStepNs);
    }

    // The measured refresh period after one more interval (0 = none yet): smoothed; intervals off by more than 25% (a missed
    // wakeup) are ignored.
    inline int64_t smoothedPeriodNs(int64_t periodNs, int64_t intervalNs) noexcept
    {
        if (periodNs == 0)
            return intervalNs;
        if (intervalNs > periodNs * 3 / 4 && intervalNs < periodNs * 5 / 4)
            return periodNs + (intervalNs - periodNs) / 32;
        return periodNs;
    }

    // While a machine is busy the thread that waits for the vblanks wakes late now and then: long intervals are ignored, the short ones
    // after them count, and a fixed 60 Hz display measures as 61 to 62 Hz. That went back and forth over the 2 % edge, and the lock
    // with it, several times a second (GitHub issue 40). The times of the vblanks are as wrong as the rate then, so nothing is pulled
    // before the rate has fitted for a second again. The first second on a display is as it comes: the measurement settles there.
    class LockHold
    {
    public:
        // One field: fits = the measured rate is a multiple of the field rate. True: the field may be pulled.
        bool field(bool fits) noexcept
        {
            if (!fits)
                m_wait = m_fitted >= kFields ? kFields : 0;
            else if (m_wait > 0)
                --m_wait;
            else
            {
                m_fitted = std::min(m_fitted + 1, kFields);
                return true;
            }
            return false;
        }
        bool waiting() const noexcept { return m_wait > 0; }

    private:
        static constexpr int kFields = 60;
        int m_wait = 0, m_fitted = 0;
    };

    // What a field is longer or shorter on a display of this mode (exact; 0 = unknown), without a look at the vblanks: it keeps the
    // game's place in the refresh while LockHold waits.
    inline int64_t modeStepNs(double modeHz) noexcept
    {
        const int64_t refreshNs = modeHz >= 20.0 ? static_cast<int64_t>(1e9 / modeHz) : 0;
        const int64_t multiple = refreshNs != 0 ? refreshesPerField(refreshNs) : 0;
        return multiple != 0 ? multiple * refreshNs - kEmulatedFieldNs : 0;
    }

    // Variable refresh displays (G-Sync, FreeSync) refresh when we present: their vblanks follow the game, and a game clock locked to
    // them chases itself. It ran up to 1.5 % slow or fast, and the sound queue ran dry. Windows has no call that tells whether
    // variable refresh is active for a window, but the display's mode does not move, so two rules on it are enough:
    // 1. The mode's own refresh has to be a whole multiple of the field rate (modeHz 0 = unknown: no objection). A 144 or 165 Hz
    //    display never locks, whatever its vblanks seem to do.
    inline bool modeLocks(double modeHz) noexcept
    {
        return !(modeHz >= 20.0) || refreshesPerField(static_cast<int64_t>(1e9 / modeHz)) != 0;
    }

    // 2. On a fixed display all pulls together only make up for the difference between the mode and the field rate, and move the phase
    //    by less than one refresh. More than that means that the display went along.
    class PullWatch
    {
    public:
        // One locked field: its pull. onTime = the field before came at its time; a late one moves the phase itself, so the count
        // starts again. modeHz = the exact refresh of the mode (0: no verdict). True when the display turned out to have a variable
        // refresh. The length a field should have comes from the mode alone: the measured period may be from before a mode change, or
        // several refreshes long.
        bool field(int64_t stepNs, bool onTime, double modeHz) noexcept
        {
            const int64_t refreshNs = modeHz >= 20.0 ? static_cast<int64_t>(1e9 / modeHz) : 0;
            const int64_t nominalNs = refreshNs != 0 ? refreshesPerField(refreshNs) * refreshNs : 0;
            if (!onTime || nominalNs == 0)
            {
                m_extraNs = m_lockedNs = 0.0;
                return false;
            }
            m_extraNs += static_cast<double>(stepNs - (nominalNs - kEmulatedFieldNs));
            m_lockedNs += static_cast<double>(kEmulatedFieldNs);
            return std::abs(m_extraNs) > kLimitNs + kModeError * m_lockedNs;
        }

    private:
        // 1.5 % off is seen after 3 s, 0.5 % after 12 s, below 0.15 % never: a mode told as 60 Hz may be one of 59.94 (0.1 %), and the
        // sound's own rate control covers as much.
        static constexpr double kLimitNs = 40e6, kModeError = 0.0015;
        double m_extraNs = 0.0, m_lockedNs = 0.0;
    };
}
