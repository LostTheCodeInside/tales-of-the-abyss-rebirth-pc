#pragma once
// The mouse pointer over the game window hides by itself after three seconds without mouse movement and comes back at
// once with a movement or a mouse button. The rule (HostCursorRule) knows no window library; ps2_host_backend.cpp feeds
// it once per host frame, after the event pump, and calls the window library only when the answer changes. The pointer
// is the window's own: outside the game window nothing is ever hidden. Main thread only.
#include <cstdint>

struct HostCursorFacts
{
    bool active = false;   // the mouse moved, or a mouse button went down or up, since the last host frame
    bool focused = false;  // the game window has the keyboard focus
    bool over = false;     // the pointer is over the game window's picture
    bool captured = false; // the mouse camera holds the pointer (hostCursorDisable): the window library hides it itself
    bool keep = false;     // a window of ours that takes the mouse is open
};

class HostCursorRule
{
public:
    static constexpr uint64_t kHideAfterNs = 3'000'000'000ull;

    // Whether the pointer is hidden from now on. The three seconds start anew with everything that shows it.
    bool update(uint64_t nowNs, const HostCursorFacts &facts)
    {
        if (!m_started || facts.active || !facts.focused || !facts.over || facts.captured || facts.keep)
        {
            m_started = true;
            m_since = nowNs;
            m_hidden = false;
        }
        else if (nowNs - m_since >= kHideAfterNs)
            m_hidden = true;
        return m_hidden;
    }
    [[nodiscard]] bool hidden() const { return m_hidden; }
    void reset() { *this = HostCursorRule{}; }

private:
    bool m_started = false;
    bool m_hidden = false;
    uint64_t m_since = 0u;
};

// Once per host frame, after the event pump and before the input is sampled (a click may capture the pointer there).
void hostCursorTick(bool keepVisible);
// Gives the pointer back at once: the host loop has ended, or the window closes.
void hostCursorRelease();
// Keeps the pointer visible at the next tick: called at every frame in which a window of ours that takes the mouse is drawn.
void hostCursorKeep();
// Such a window was there at the last tick.
bool hostCursorKept();
// The pointer is hidden by the rule now: ImGui's back end must leave it alone (it shows it at every frame of its own).
bool hostCursorHidden();
