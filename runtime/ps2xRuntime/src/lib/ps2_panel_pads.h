#pragma once
// What the settings panel reads from one controller (ps2_hold.cpp): its keys as panel bits, and SELECT + START held for a second.
// Each controller is judged alone, so a second one, a virtual one or a worn stick cannot keep the panel shut. No SDL and no clock here.
#include "ps2_host_gamepads.h"
#include "ps2x/iop/iop_pad.h"
#include "runtime/ps2_hold.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

namespace ps2x::hold
{
    constexpr int64_t kComboHoldNs = 1'000'000'000; // normal play never holds SELECT and START together that long
    constexpr int64_t kPadSettleNs = 500'000'000;   // SDL reads 0 from a controller until its first report
    constexpr float kAxisOn = 0.5f, kAxisRest = 0.4f;

    struct PadView
    {
        uint32_t buttons = 0u; // bit = ps2_host_gamepads::Button
        std::array<float, ps2_host_gamepads::AxisCount> axes{};
        [[nodiscard]] bool has(int button) const { return (buttons >> button & 1u) != 0u; }
    };

    // A set of the game's own buttons (ps2x::iop::PadButton) as a controller.
    inline PadView padViewOf(uint16_t game)
    {
        namespace PB = ps2x::iop::PadButton;
        using namespace ps2_host_gamepads;
        static constexpr struct { uint16_t from; Button to; } kMap[] = {
            {PB::Cross, South}, {PB::Circle, East}, {PB::Square, West}, {PB::Triangle, North}, {PB::Select, Back}, {PB::Start, Start},
            {PB::L3, LeftStick}, {PB::R3, RightStick}, {PB::L1, LeftShoulder}, {PB::R1, RightShoulder},
            {PB::Up, DPadUp}, {PB::Down, DPadDown}, {PB::Left, DPadLeft}, {PB::Right, DPadRight}};
        PadView view;
        for (const auto &m : kMap)
            if (game & m.from)
                view.buttons |= 1u << m.to;
        view.axes[LeftTrigger] = game & PB::L2 ? 1.0f : 0.0f;
        view.axes[RightTrigger] = game & PB::R2 ? 1.0f : 0.0f;
        return view;
    }

    class PanelPad
    {
    public:
        // One host frame of a connected controller; the panel bits it holds down.
        uint32_t step(const PadView &pad, int64_t now)
        {
            using namespace ps2_host_gamepads;
            if (!m_seen)
            {
                m_seen = true;
                m_since = now;
            }
            // A stick, trigger or button counts once it has been seen at rest: one that rests past half, or a switch that is always on,
            // presses nothing.
            const bool settled = now - m_since >= kPadSettleNs;
            m_view = pad;
            m_liveButtons |= settled ? ~pad.buttons : 0u;
            m_view.buttons &= m_liveButtons;
            for (int a = 0; a < AxisCount; ++a)
            {
                if (settled && std::abs(pad.axes[a]) < kAxisRest)
                    m_live |= 1u << a;
                if (!(m_live >> a & 1u))
                    m_view.axes[a] = 0.0f;
            }
            stepCombo(now);
            return bits();
        }
        void disconnected() { *this = {}; }
        void panelOpened() { m_live = 0u; } // what is pushed now moves nothing in the panel until it has been let go

        // This frame SELECT + START, and nothing else of the game's on this controller, are down for a second. Once until both are let go.
        [[nodiscard]] bool combo() const { return m_combo; }
        // Both are down for a second, and one of these keeps the panel shut (blockers()).
        [[nodiscard]] bool refused() const { return m_refused; }
        // The game's other buttons that are down: bit = Button, then the two triggers. HOME, share, the touchpad and paddles do not count:
        // the game has no such buttons, and some controllers send HOME for SELECT + START.
        [[nodiscard]] uint32_t blockers() const
        {
            using namespace ps2_host_gamepads;
            constexpr uint32_t kGame = 1u << South | 1u << East | 1u << West | 1u << North | 1u << LeftStick | 1u << RightStick |
                                       1u << LeftShoulder | 1u << RightShoulder | 1u << DPadUp | 1u << DPadDown | 1u << DPadLeft | 1u << DPadRight;
            return (m_view.buttons & kGame) | (m_view.axes[LeftTrigger] > kAxisOn ? kLeftTrigger : 0u) |
                   (m_view.axes[RightTrigger] > kAxisOn ? kRightTrigger : 0u);
        }
        // L1 + L2 + R1 + R2: the game's own reset.
        [[nodiscard]] bool softReset() const { return (blockers() & kReset) == kReset; }
        [[nodiscard]] std::string blockerNames() const
        {
            static constexpr const char *kNames[ps2_host_gamepads::ButtonCount + 2] = {
                "Cross / A", "Circle / B", "Square / X", "Triangle / Y", "", "", "", "L3", "R3", "L1", "R1", "d-pad up", "d-pad down",
                "d-pad left", "d-pad right", "", "", "", "", "", "", "L2", "R2"};
            std::string names;
            for (int i = 0; i < ps2_host_gamepads::ButtonCount + 2; ++i)
                if (blockers() >> i & 1u)
                    names += (names.empty() ? "" : ", ") + std::string(kNames[i]);
            return names;
        }
        // What of `pad` is left out because it was never at rest, "" = nothing.
        [[nodiscard]] std::string resting(const PadView &pad) const
        {
            static constexpr const char *kNames[] = {"left stick x", "left stick y", "right stick x", "right stick y", "L2", "R2"};
            std::string names;
            for (int a = 0; a < ps2_host_gamepads::AxisCount; ++a)
                if (!(m_live >> a & 1u) && std::abs(pad.axes[a]) > kAxisOn)
                {
                    char value[48];
                    std::snprintf(value, sizeof(value), "%s%s %.2f", names.empty() ? "" : ", ", kNames[a], static_cast<double>(pad.axes[a]));
                    names += value;
                }
            for (int i = 0; i < ps2_host_gamepads::ButtonCount; ++i)
                if (pad.has(i) && !(m_liveButtons >> i & 1u))
                    names += (names.empty() ? "button " : ", button ") + std::to_string(i);
            return names;
        }

    private:
        static constexpr uint32_t kLeftTrigger = 1u << ps2_host_gamepads::ButtonCount, kRightTrigger = kLeftTrigger << 1;
        static constexpr uint32_t kReset = kLeftTrigger | kRightTrigger | 1u << ps2_host_gamepads::LeftShoulder | 1u << ps2_host_gamepads::RightShoulder;

        void stepCombo(int64_t now)
        {
            const bool select = m_view.has(ps2_host_gamepads::Back), start = m_view.has(ps2_host_gamepads::Start);
            m_combo = m_refused = false;
            if (!select && !start)
                m_done = false;
            if (!select || !start)
            {
                m_both = m_clean = false;
                return;
            }
            if (!m_both)
                m_bothAt = now;
            m_both = true;
            const bool blocked = blockers() != 0u;
            if (!blocked && !m_clean)
                m_cleanAt = now;
            m_clean = !blocked;
            if (m_done)
                return;
            m_refused = blocked && now - m_bothAt >= kComboHoldNs;
            m_combo = m_done = m_clean && now - m_cleanAt >= kComboHoldNs;
        }

        [[nodiscard]] uint32_t bits() const
        {
            using namespace ps2_host_gamepads;
            static constexpr struct { Button button; uint32_t bit; } kKeys[] = {
                {DPadUp, kUp}, {DPadDown, kDown}, {DPadLeft, kLeft}, {DPadRight, kRight},
                {South, kAccept}, {East, kBack}, {Back, kSelect}, {ps2_host_gamepads::Start, kStart}};
            uint32_t out = 0u, others = m_view.buttons;
            for (const auto &k : kKeys)
            {
                out |= m_view.has(k.button) ? k.bit : 0u;
                others &= ~(1u << k.button);
            }
            const auto &a = m_view.axes;
            out |= (a[LeftY] < -kAxisOn ? kUp : 0u) | (a[LeftY] > kAxisOn ? kDown : 0u) | (a[LeftX] < -kAxisOn ? kLeft : 0u) |
                   (a[LeftX] > kAxisOn ? kRight : 0u);
            if (others != 0u || std::abs(a[RightX]) > kAxisOn || std::abs(a[RightY]) > kAxisOn || a[LeftTrigger] > kAxisOn ||
                a[RightTrigger] > kAxisOn)
                out |= kOther;
            return out;
        }

        PadView m_view;
        uint32_t m_live = 0u, m_liveButtons = 0u; // axes and buttons seen at rest
        bool m_seen = false, m_both = false, m_clean = false, m_done = false, m_combo = false, m_refused = false;
        int64_t m_since = 0, m_bothAt = 0, m_cleanAt = 0;
    };
}
