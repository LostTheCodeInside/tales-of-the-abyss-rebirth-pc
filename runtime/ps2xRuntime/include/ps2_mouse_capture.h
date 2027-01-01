#pragma once
// When the game window holds the mouse pointer so that the mouse can turn a camera, and when it gives it back. The rule
// knows no window library; ps2_host_input.cpp feeds it once per host frame. A click takes the pointer, only while the game
// says that the mouse could turn the camera now; that click is no button press for the game. Everything that ends this
// gives the pointer back in the same host frame.

struct MouseCaptureFacts
{
    bool wanted = false;  // the setting is on and the player can turn the camera now
    bool focused = false; // the game window has the keyboard focus
    bool blocked = false; // a window of ours has the input
    bool escape = false;  // Esc went down
    int pressed = -1;     // the mouse button that went down, -1 none
    unsigned down = 0u;   // the mouse buttons that are down, 1 << button
};

class MouseCapture
{
public:
    // Whether the pointer is held from now on.
    bool update(const MouseCaptureFacts &facts)
    {
        if (m_swallowed >= 0 && (facts.down >> m_swallowed & 1u) == 0u)
            m_swallowed = -1;
        if (!facts.wanted || !facts.focused || facts.blocked || facts.escape)
            m_held = false;
        else if (m_held)
            m_frames += m_frames < 2;
        else if (facts.pressed >= 0)
        {
            m_held = true;
            m_frames = 0;
            m_swallowed = facts.pressed;
        }
        return m_held;
    }
    void release() { m_held = false; }
    [[nodiscard]] bool held() const { return m_held; }
    // Whether the mouse's movement counts: from the second frame on, the first one can have the way to the click in it.
    [[nodiscard]] bool moves() const { return m_held && m_frames == 2; }
    // The button of the click that took the pointer, until it is let go (also when the pointer is given back before that).
    [[nodiscard]] bool swallowed(int button) const { return button == m_swallowed; }

private:
    bool m_held = false;
    int m_frames = 0; // since the click
    int m_swallowed = -1;
};
