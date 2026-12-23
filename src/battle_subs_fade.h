#pragma once
// How visible each of the two caption windows is (battle_subs.cpp): the line comes in 0.24 s, goes in 0.40 s, always at
// its full size. Steps are the battle's window updates, 60 per second. No game memory here, so it can be tested alone.
#include <algorithm>
#include <cstdint>

namespace toa::battle_subs
{
    // A caption goes after 4 s on screen also when its voice goes on (a fonic hymn sings one short line for 10 s). One of
    // more than 60 letters needs the time to be read: it stays as long as its voice. Time in a menu does not count.
    constexpr uint32_t kLongest = 240u, kLongText = 60u; // steps, letters
    constexpr bool overstays(uint32_t steps, uint32_t letters) { return steps >= kLongest && letters <= kLongText; }

    class Fades
    {
    public:
        static constexpr uint32_t kIn = 14u, kOut = 24u;
        static constexpr uint32_t kHurry = 6u; // both windows are taken and a third line waits: the older one goes in 0.1 s

        void reset() { m_window[0] = m_window[1] = {}; }
        void opened(uint32_t i) { m_window[i] = {.open = true}; }                                   // nothing to see yet
        void whole(uint32_t i, uint32_t step) // its text is there: it comes in from here
        {
            if (m_window[i].open && !m_window[i].in)
                m_window[i].in = true, m_window[i].from = step;
        }
        void leave(uint32_t i, uint32_t step)
        {
            Window &w = m_window[i];
            if (!w.out)
                w.level = alpha(i, step), w.out = true, w.left = step, w.length = kOut;
        }
        void room(uint32_t step) // the one that is nearer to its end
        {
            const auto rest = [step](const Window &w) { return w.out ? static_cast<int64_t>(w.left) + w.length - step : INT64_MAX; };
            Window &w = rest(m_window[0]) <= rest(m_window[1]) ? m_window[0] : m_window[1];
            if (w.out && rest(w) > kHurry)
                w.level = alpha(static_cast<uint32_t>(&w - m_window), step), w.left = step, w.length = kHurry;
        }
        [[nodiscard]] bool gone(uint32_t i, uint32_t step) const { return m_window[i].out && alpha(i, step) <= 0.0f; }
        void closed(uint32_t i) { m_window[i] = {}; }

        // 0 = not there, 1 = full. In: quick at first, then slowing down; out: slow, quick, slow.
        [[nodiscard]] float alpha(uint32_t i, uint32_t step) const
        {
            const Window &w = m_window[i];
            if (w.out)
            {
                const float t = part(step - w.left, w.length);
                return w.level * (1.0f - t * t * (3.0f - 2.0f * t));
            }
            if (!w.in)
                return 0.0f;
            const float rest = 1.0f - part(step - w.from, kIn);
            return 1.0f - rest * rest;
        }
        // The dark edge is four copies that lie over each other under the white letter: with the letter's own alpha the
        // letter would turn into a dark ghost on its way out. The square keeps letter and edge together to the eye.
        [[nodiscard]] static float edge(float alpha) { return alpha * alpha; }

    private:
        struct Window
        {
            bool open = false, in = false, out = false;
            uint32_t from = 0u, left = 0u, length = kOut;
            float level = 0.0f; // what it had when it began to leave
        };
        static float part(uint32_t steps, uint32_t of) { return std::min(1.0f, static_cast<float>(steps) / static_cast<float>(of)); }
        Window m_window[2];
    };
}
