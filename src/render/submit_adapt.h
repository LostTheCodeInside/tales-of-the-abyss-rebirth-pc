#pragma once
// Above 60 pictures a second every draw is recorded at once and the card gets its work every millisecond (main.cpp, "submit chunks"): more in-between
// pictures, but the GS thread pays about 2 ms a game tick for it. Where that thread is nearly full in a town at 60 ticks it falls behind and the sound
// breaks, so there the fields are recorded and sent whole until it has room again. PS2X_NATIVE_SUBMIT_ADAPT: 1 on (the default together with
// the pair), 0 off, full:<ms> with another limit, flip:<n> changes every n fields (both tests).
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace toa::render
{
    // Field ticks run at 60 so far: written by the game thread, read by the GS thread.
    inline std::atomic<uint32_t> &fieldTicksAt60()
    {
        static std::atomic<uint32_t> ticks{0u};
        return ticks;
    }

    constexpr uint32_t kSubmitAdaptMb = 22u; // each of the three vertex buffers of whole fields, made at the start: twice the most one held (10.7 MB, the plaza of Grand Chokmah at Scale 3)

    class SubmitAdapt
    {
    public:
        static constexpr uint32_t kShort = 16u;   // ticks of the mean that sends whole fields: 0.27 s, before the second a break in the sound takes to build up
        static constexpr uint32_t kBlock = 60u;   // ticks of the calm second that goes back
        static constexpr double kFullMs = 14.25;  // of the 16.7 ms a tick has; a second's mean over 14.5 has late pictures almost always, one under 14 seldom
        static constexpr double kRoomMs = 11.8;   // measured with whole fields; in pieces it is about 2 ms more
        static constexpr uint64_t kGapTicks = 8u; // a longer gap is a load or a pause: nothing is known about the tick

        // One picture: `tick` the vsync it belongs to, `ms` the GS thread's CPU since the last call (negative: not known), `ticks60` is
        // fieldTicksAt60(). True when the way changed.
        bool step(uint64_t tick, double ms, uint32_t ticks60)
        {
            const uint64_t ticks = m_seen && tick > m_tick ? tick - m_tick : 0u;
            if (m_seen && tick == m_tick)
            {
                m_carry += std::max(ms, 0.0); // a second present of the same tick
                return false;
            }
            const double spent = ms + m_carry;
            m_seen = true;
            m_tick = tick;
            m_carry = 0.0;
            if (ticks60 != m_ticks60)
                m_last60 = tick;
            m_ticks60 = ticks60;
            if (m_last60 == 0u || tick - m_last60 > kGapTicks) // the two threads are not in step: a picture without a new tick means nothing
            {
                clear();
                return set(false);
            }
            if (ms < 0.0 || ticks == 0u || ticks > kGapTicks)
            {
                clear();
                return false;
            }
            const double each = spent / static_cast<double>(ticks);
            for (uint64_t i = 0; i < ticks; ++i)
            {
                m_sum += each - m_ring[m_at];
                m_ring[m_at] = each;
                m_at = (m_at + 1u) % kShort;
                m_have = std::min(m_have + 1u, kShort);
                m_block += each;
                ++m_blockTicks;
            }
            m_mean = m_sum / static_cast<double>(std::max(m_have, 1u));
            if (!m_whole)
            {
                if (m_have < kShort || m_mean < m_full)
                    return false;
                return set(true);
            }
            if (m_blockTicks < kBlock)
                return false;
            m_mean = m_block / static_cast<double>(m_blockTicks);
            m_block = 0.0;
            m_blockTicks = 0u;
            return m_mean < kRoomMs && set(false);
        }

        void setFull(double ms) { m_full = ms; } // tests
        bool whole() const { return m_whole; }
        double mean() const { return m_mean; }

    private:
        bool set(bool whole)
        {
            if (m_whole == whole)
                return false;
            m_whole = whole;
            const double mean = m_mean;
            clear(); // the times of the other way say nothing about this one
            m_mean = mean;
            return true;
        }
        void clear()
        {
            std::fill(std::begin(m_ring), std::end(m_ring), 0.0);
            m_sum = m_block = m_mean = 0.0;
            m_at = m_have = m_blockTicks = 0u;
        }

        bool m_seen = false, m_whole = false;
        uint64_t m_tick = 0u, m_last60 = 0u;
        uint32_t m_ticks60 = 0u;
        double m_ring[kShort] = {}, m_sum = 0.0, m_block = 0.0, m_mean = 0.0, m_carry = 0.0;
        uint32_t m_at = 0u, m_have = 0u, m_blockTicks = 0u;
        double m_full = kFullMs;
    };

    struct SubmitAdaptKnob
    {
        bool on = false;
        uint32_t flip = 0u;
        double full = SubmitAdapt::kFullMs;
    };
    inline SubmitAdaptKnob submitAdaptKnob(const char *value)
    {
        SubmitAdaptKnob knob;
        if (!value || !*value)
            return knob;
        if (std::strncmp(value, "flip:", 5) == 0)
            knob.flip = static_cast<uint32_t>(std::strtoul(value + 5, nullptr, 10));
        const double full = std::strncmp(value, "full:", 5) == 0 ? std::atof(value + 5) : 0.0;
        if (full > 0.0)
            knob.full = full;
        knob.on = knob.flip != 0u || full > 0.0 || std::strcmp(value, "1") == 0;
        return knob;
    }
}
