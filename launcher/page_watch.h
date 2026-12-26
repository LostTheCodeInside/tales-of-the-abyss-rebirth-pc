// When the launcher's page or its browser (WebView2) stops: what to do about it. Only the decisions, with the clock passed
// in; launcher.cpp asks the page, loads it again and ends the browser. WebView2 itself reports a page or a browser that
// ends, but not a browser that stands still.
#pragma once

#include <cstdint>

namespace toa::pagewatch
{
    constexpr std::uint32_t kTickMs = 3000;      // the page is asked this often
    constexpr std::uint64_t kSilentMs = 9000;    // no answer for this long: load the page again
    constexpr std::uint64_t kReloadedMs = 6000;  // still none after that: end the browser
    constexpr std::uint64_t kLateMs = 7000;      // the launcher itself stood still or the PC slept: nothing counts
    constexpr std::uint64_t kStartMs = 90000;    // a page that has not come up yet may take this long (a slow PC's first start)
    constexpr std::uint64_t kLongMs = 30000;     // no question this soon after a late tick
    constexpr std::uint64_t kShortMs = 15000;    // ... after the page came up, a game, a dialog, a file job, a minimized window
    constexpr std::uint64_t kGoodMs = 60000;     // an answer this long after the last trouble: the counts start again
    constexpr int kReloads = 3;                  // then the browser is ended instead
    constexpr int kBrowsers = 3;                 // new browsers, then the player is asked

    enum class Do
    {
        nothing,
        ask,       // ask the page the question `asked`
        reload,    // load the page again, then ask
        endBrowser // end the browser's process; its end then starts a new one
    };

    struct Watch
    {
        unsigned asked = 0;     // the last question's number
        int reloads = 0;        // since the last good minute
        int browsers = 0;

        // A new browser loads the page.
        void started(std::uint64_t now)
        {
            m_quietUntil = 0;
            quiet(now, kStartMs);
            m_last = now;
        }

        // The page came up: it asked the launcher for its settings.
        void pageUp(std::uint64_t now)
        {
            m_quietUntil = 0;
            quiet(now, kShortMs);
        }

        // Every kTickMs. watched: the page is on the screen and nothing else keeps the launcher busy.
        Do tick(std::uint64_t now, bool watched)
        {
            const bool late = m_last && now - m_last > kLateMs;
            m_last = now;
            if (late)
                quiet(now, kLongMs);
            else if (!watched)
                quiet(now, kShortMs);
            if (!watched || now < m_quietUntil)
                return Do::nothing;
            if (!m_open)
            {
                m_open = true;
                m_since = now;
            }
            else if (now - m_since >= (m_reloaded ? kReloadedMs : kSilentMs))
            {
                m_trouble = now;
                if (m_reloaded || reloads >= kReloads)
                {
                    quiet(now, kShortMs);
                    return Do::endBrowser;
                }
                ++reloads;
                m_reloaded = true;
                m_since = now;
                m_from = asked;
                ++asked;
                return Do::reload;
            }
            ++asked;
            return Do::ask;
        }

        // The page answered question `number`; one asked before the page was loaded again does not count.
        void answered(unsigned number, std::uint64_t now)
        {
            if (number <= m_from)
                return;
            m_open = m_reloaded = false;
            if (m_trouble && now - m_trouble >= kGoodMs)
            {
                reloads = browsers = 0;
                m_trouble = 0;
            }
        }

        // The page's process ended.
        Do pageEnded(std::uint64_t now)
        {
            m_trouble = now;
            quiet(now, kShortMs);
            return ++reloads <= kReloads ? Do::reload : Do::endBrowser;
        }

        // The browser ended or did not start: true = start a new one, false = ask the player.
        bool browserEnded(std::uint64_t now)
        {
            m_trouble = now;
            quiet(now, kShortMs);
            reloads = 0;
            return ++browsers <= kBrowsers;
        }

    private:
        void quiet(std::uint64_t now, std::uint64_t ms)
        {
            m_open = m_reloaded = false;
            m_from = asked;
            if (m_quietUntil < now + ms)
                m_quietUntil = now + ms;
        }

        std::uint64_t m_last = 0;       // the last tick
        std::uint64_t m_quietUntil = 0;
        std::uint64_t m_since = 0;      // the first unanswered question
        std::uint64_t m_trouble = 0;    // the last time something was wrong; 0 = forgotten
        unsigned m_from = 0;            // answers up to this number are old
        bool m_open = false;            // a question waits for its answer
        bool m_reloaded = false;        // the page was loaded again and has not answered yet
    };
}
