#pragma once
// The card on the screen for what was earned (achievements-1224): which text, when, how long. No drawing, no game memory
// (test/card_test.cpp). Rules: only while the player walks freely, one second after that began; behind a side quest's
// notice, never beside it; four seconds; three or more at once are one card; an earlier save brings one line for all.
#include "achievements.h"
#include "achievements_table.h"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <string>
#include <utility>
#include <vector>

namespace toa::achievements
{
    class Cards
    {
    public:
        struct Card
        {
            std::string title, body;
            uint32_t serial = 0u; // 0: nothing to show; changes with every new card
        };

        void add(std::vector<News> &&news, bool quiet = false)
        {
            if (quiet)
            {
                if (waiting())
                    *this = Cards{}; // discard even a card already on screen
                return;
            }
            for (News &n : news)
                if (!n.rows.empty() && n.earlier)
                    m_earlier += n.rows.size();
                else
                    m_rows.insert(m_rows.end(), n.rows.begin(), n.rows.end());
        }

        [[nodiscard]] bool waiting() const { return m_on || m_again || m_earlier != 0u || !m_rows.empty(); }

        // Once per frame while waiting(). walks: the player walks freely; busy: another notice is on the screen.
        void step(bool walks, bool busy, double seconds)
        {
            m_free = walks && !busy ? m_free + seconds : 0.0;
            if (m_free < kSettle)
            {
                if (m_on)
                {
                    m_on = false; // off at once; one that could be read does not come back
                    if (m_shown < kEnough)
                        m_again = true;
                }
                return;
            }
            if (!m_on)
            {
                if (!std::exchange(m_again, false) && !next())
                    return;
                m_on = true;
                m_shown = 0.0;
                ++m_card.serial;
            }
            else if ((m_shown += seconds) >= kSeconds)
                m_on = false;
        }

        [[nodiscard]] Card card() const { return m_on ? m_card : Card{}; }

    private:
        static constexpr double kSettle = 1.0, kSeconds = 4.0, kEnough = 2.5;

        bool next()
        {
            if (m_earlier != 0u)
            {
                m_card.title = "Achievements";
                m_card.body = std::to_string(std::exchange(m_earlier, 0u)) + " earned in this save";
                return true;
            }
            if (m_rows.empty())
                return false;
            if (m_rows.size() >= 3u)
            {
                m_card.title = std::to_string(m_rows.size()) + " achievements";
                m_card.body.clear();
                for (const uint8_t row : m_rows)
                    m_card.body += std::string(m_card.body.empty() ? "" : ", ") + kRows[row].name;
                m_rows.clear();
                return true;
            }
            const Row &row = kRows[m_rows.front()];
            m_rows.pop_front();
            m_card.title = row.name;
            m_card.body = row.text;
            if (!m_card.body.empty() && m_card.body.back() == '.')
                m_card.body.pop_back();
            return true;
        }

        std::deque<uint8_t> m_rows;
        size_t m_earlier = 0u;
        Card m_card;
        bool m_on = false, m_again = false;
        double m_free = 0.0, m_shown = 0.0;
    };
}
