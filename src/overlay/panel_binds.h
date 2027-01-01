#pragma once

// The Controls tab of the Port panel (controls-panel-1226): player 1's bindings (toa.ini [Pad1]) as plain functions,
// unit-tested on their own. The rules, names and labels are the launcher's (launcher/ui/js/controls.js, input.js): one
// key or button on one action, a used one moves.

#include <algorithm>
#include <array>
#include <cctype>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace toa::overlay::panel_binds
{
    using Settings = std::map<std::string, std::string>; // [Pad1]: key -> value

    enum Cell : int
    {
        Pad = 0,
        Keyboard = 1
    };

    struct Action
    {
        const char *key;   // the [Pad1] key
        const char *label; // the row
        const char *name;  // in a sentence
    };
    // The launcher's order.
    inline constexpr std::array<Action, 24> kActions{{
        {"Cross", "\xE2\x9C\x95  Cross", "Cross"},
        {"Circle", "\xE2\x97\x8B  Circle", "Circle"},
        {"Square", "\xE2\x96\xA1  Square", "Square"},
        {"Triangle", "\xE2\x96\xB3  Triangle", "Triangle"},
        {"Up", "D-pad up", "D-pad up"},
        {"Down", "D-pad down", "D-pad down"},
        {"Left", "D-pad left", "D-pad left"},
        {"Right", "D-pad right", "D-pad right"},
        {"L1", "L1", "L1"},
        {"L2", "L2", "L2"},
        {"R1", "R1", "R1"},
        {"R2", "R2", "R2"},
        {"Select", "Select", "Select"},
        {"Start", "Start", "Start"},
        {"L3", "L3 (press left stick)", "L3"},
        {"R3", "R3 (press right stick)", "R3"},
        {"LUp", "Left stick up", "Left stick up"},
        {"LDown", "Left stick down", "Left stick down"},
        {"LLeft", "Left stick left", "Left stick left"},
        {"LRight", "Left stick right", "Left stick right"},
        {"RUp", "Right stick up", "Right stick up"},
        {"RDown", "Right stick down", "Right stick down"},
        {"RLeft", "Right stick left", "Right stick left"},
        {"RRight", "Right stick right", "Right stick right"},
    }};

    inline std::string lower(std::string_view text)
    {
        std::string out(text);
        for (char &ch : out)
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return out;
    }
    inline bool same(std::string_view a, std::string_view b) { return lower(a) == lower(b); }

    // One action: its keys (a mouse button is one of them, by its whole binding), its controls on a gamepad, and what the
    // page does not change (chords).
    struct Binding
    {
        std::vector<std::string> keys, pad, other;
        int device = 0;
        bool operator==(const Binding &) const = default;
    };
    using Bindings = std::array<Binding, kActions.size()>;

    // The mouse buttons, as the launcher writes them and input::heldKeys names them.
    struct MouseButton
    {
        const char *binding, *label;
    };
    inline constexpr std::array<MouseButton, 3> kMouseButtons{{{"Pointer-0/LeftButton", "Left mouse button"},
                                                               {"Pointer-0/RightButton", "Right mouse button"},
                                                               {"Pointer-0/MiddleButton", "Middle mouse button"}}};
    inline const MouseButton *mouseButton(std::string_view text)
    {
        for (const MouseButton &button : kMouseButtons)
            if (same(text, button.binding))
                return &button;
        return nullptr;
    }

    inline Binding parse(std::string_view text)
    {
        Binding b;
        size_t at = 0;
        while (at <= text.size())
        {
            const size_t end = std::min(text.find(';', at), text.size());
            std::string_view part = text.substr(at, end - at);
            at = end + 1u;
            while (!part.empty() && std::isspace(static_cast<unsigned char>(part.front())))
                part.remove_prefix(1u);
            while (!part.empty() && std::isspace(static_cast<unsigned char>(part.back())))
                part.remove_suffix(1u);
            if (part.empty())
                continue;
            const std::string low = lower(part);
            if (part.find('&') != std::string_view::npos)
                b.other.emplace_back(part);
            else if (low.size() > 9u && low.rfind("keyboard/", 0) == 0)
                b.keys.emplace_back(part.substr(9u));
            else if (const MouseButton *button = mouseButton(part))
                b.keys.emplace_back(button->binding);
            else if (low.size() > 6u && low.rfind("sdl-", 0) == 0 && low[4] >= '0' && low[4] <= '7' && low[5] == '/')
            {
                b.device = low[4] - '0';
                b.pad.emplace_back(part.substr(6u));
            }
            else
                b.other.emplace_back(part);
        }
        return b;
    }

    inline std::string format(const Binding &b)
    {
        std::string out;
        const auto add = [&](const std::string &part) { out += (out.empty() ? "" : ";") + part; };
        for (const std::string &key : b.keys)
            add(mouseButton(key) ? key : "Keyboard/" + key);
        for (const std::string &element : b.pad)
            add("SDL-" + std::to_string(b.device) + "/" + element);
        for (const std::string &part : b.other)
            add(part);
        return out;
    }

    // A missing key = not set, as the game and the launcher read a file that has the section.
    inline Bindings load(const Settings &settings)
    {
        Bindings all;
        for (size_t i = 0; i < kActions.size(); ++i)
            if (const auto found = settings.find(kActions[i].key); found != settings.end())
                all[i] = parse(found->second);
        return all;
    }

    // Puts a key or a gamepad control on an action; the actions that had it lose it: their indexes.
    inline std::vector<size_t> assign(Bindings &all, size_t action, Cell cell, const std::string &value, int device)
    {
        std::vector<size_t> moved;
        for (size_t i = 0; i < all.size(); ++i)
        {
            if (i == action)
                continue;
            std::vector<std::string> &list = cell == Pad ? all[i].pad : all[i].keys;
            if (std::erase_if(list, [&](const std::string &item) { return same(item, value); }) != 0u)
                moved.push_back(i);
        }
        (cell == Pad ? all[action].pad : all[action].keys) = {value};
        if (cell == Pad)
            all[action].device = device;
        return moved;
    }

    // The first of `held` that was not down when the waiting began ("" = none); what is let go meanwhile counts again.
    inline std::string fresh(const std::vector<std::string> &held, std::vector<std::string> &before)
    {
        const auto in = [](const std::vector<std::string> &list, const std::string &item)
        { return std::find(list.begin(), list.end(), item) != list.end(); };
        for (const std::string &item : held)
            if (!in(before, item))
                return item;
        std::erase_if(before, [&](const std::string &item) { return !in(held, item); });
        return {};
    }

    // The key a waiting keyboard cell takes ("" = none yet). Shift, Ctrl and Alt count when they are let go: Alt+Tab leaves
    // the window, and AltGr comes as Ctrl and Alt. A key pressed with Alt is the system's (Alt+Tab, Alt+Enter), not a choice.
    inline bool modifierKey(std::string_view key)
    {
        return same(key, "LeftShift") || same(key, "RightShift") || same(key, "LeftControl") || same(key, "RightControl") ||
               same(key, "LeftAlt") || same(key, "RightAlt");
    }
    inline std::string chosenKey(const std::vector<std::string> &held, std::vector<std::string> &before, std::string &modifier)
    {
        const auto in = [](const std::vector<std::string> &list, std::string_view item)
        { return std::find(list.begin(), list.end(), item) != list.end(); };
        const bool alt = in(held, "LeftAlt") || in(held, "RightAlt");
        for (const std::string &item : held)
            if (!in(before, item) && !modifierKey(item))
            {
                modifier.clear();
                if (!alt)
                    return item;
                before = held;
                return {};
            }
        std::erase_if(before, [&](const std::string &item) { return !in(held, item); });
        if (!modifier.empty() && !in(held, modifier))
        {
            std::string key;
            std::swap(key, modifier);
            return key;
        }
        for (const std::string &item : held)
            if (!in(before, item) && (modifier.empty() || item == "RightAlt"))
                modifier = item;
        return {};
    }

    // `value` with every SDL-<n>/ on gamepad `device` (no gamepad of the bindings is there, another one is).
    inline std::string onPad(std::string value, int device)
    {
        for (size_t at = 0; at + 5u < value.size(); ++at)
            if (same(std::string_view(value).substr(at, 4), "sdl-") && std::isdigit(static_cast<unsigned char>(value[at + 4u])) && value[at + 5u] == '/')
                value[at + 4u] = static_cast<char>('0' + device);
        return value;
    }

    // Keys the game window keeps for itself: why ("" = the key is free).
    inline const char *reserved(std::string_view key)
    {
        static constexpr struct { const char *key, *why; } kKeys[] = {
            {"F1", "F1 opens the port settings"}, {"F2", "F2 opens the in-game menu"}, {"F3", "F3 shows the frame rate"},
            {"F4", "F4 reloads the patch files"}, {"F5", "F5 is the quick save"},      {"F6", "F6 opens the dialogue log"},
            {"F8", "F8 writes a test capture"},   {"F9", "F9 is the quick load"},      {"F11", "F11 switches full screen"}};
        for (const auto &k : kKeys)
            if (same(key, k.key))
                return k.why;
        return "";
    }

    inline std::string keyLabel(const std::string &name)
    {
        static constexpr struct { const char *name, *label; } kLabels[] = {
            {"Up", "\xE2\x86\x91"}, {"Down", "\xE2\x86\x93"}, {"Left", "\xE2\x86\x90"}, {"Right", "\xE2\x86\x92"},
            {"Return", "Enter"}, {"Keypad+Enter", "Num Enter"}, {"LeftShift", "Left Shift"}, {"RightShift", "Right Shift"},
            {"LeftControl", "Left Ctrl"}, {"RightControl", "Right Ctrl"}, {"LeftAlt", "Left Alt"}, {"RightAlt", "Right Alt"},
            {"Control", "Ctrl"}, {"CapsLock", "Caps Lock"}, {"PageUp", "Page Up"}, {"PageDown", "Page Down"}, {"Comma", ","},
            {"Minus", "-"}, {"Period", "."}, {"Slash", "/"}, {"Semicolon", ";"}, {"Equal", "="}, {"BracketLeft", "["},
            {"Backslash", "\\"}, {"BracketRight", "]"}, {"Apostrophe", "'"}, {"QuoteLeft", "`"}, {"Escape", "Esc"},
            {"NumLock", "Num Lock"}, {"ScrollLock", "Scroll Lock"}, {"Print", "Print Screen"}};
        if (const MouseButton *button = mouseButton(name))
            return button->label;
        for (const auto &k : kLabels)
            if (same(name, k.name))
                return k.label;
        if (name.size() == 8u && same(std::string_view(name).substr(0, 7), "keypad+") && std::isdigit(static_cast<unsigned char>(name[7])))
            return "Num " + name.substr(7);
        if (name.size() == 1u)
            return std::string(1u, static_cast<char>(std::toupper(static_cast<unsigned char>(name[0]))));
        return name;
    }

    // Sony pads get the PlayStation shapes, all others A B X Y.
    inline bool sonyPad(std::string_view name)
    {
        const std::string low = lower(name);
        if (low.find("xbox") != std::string::npos)
            return false;
        for (const char *word : {"playstation", "dualsense", "dualshock", "wireless controller", "ps3", "ps4", "ps5"})
            if (low.find(word) != std::string::npos)
                return true;
        return false;
    }

    inline std::string padLabel(const std::string &element, bool sony)
    {
        static constexpr struct { const char *name, *xbox, *sony; } kLabels[] = {
            {"FaceSouth", "A", "\xE2\x9C\x95"}, {"FaceEast", "B", "\xE2\x97\x8B"}, {"FaceWest", "X", "\xE2\x96\xA1"},
            {"FaceNorth", "Y", "\xE2\x96\xB3"}, {"Back", "View", "Share"}, {"Start", "Menu", "Options"}, {"Guide", "Xbox", "PS"},
            {"LeftShoulder", "LB", "L1"}, {"RightShoulder", "RB", "R1"}, {"LeftTrigger", "LT", "L2"}, {"RightTrigger", "RT", "R2"},
            {"LeftStick", "LS", "L3"}, {"RightStick", "RS", "R3"},
            {"DPadUp", "D-pad \xE2\x86\x91", nullptr}, {"DPadDown", "D-pad \xE2\x86\x93", nullptr},
            {"DPadLeft", "D-pad \xE2\x86\x90", nullptr}, {"DPadRight", "D-pad \xE2\x86\x92", nullptr},
            {"-LeftX", "L stick \xE2\x86\x90", nullptr}, {"+LeftX", "L stick \xE2\x86\x92", nullptr},
            {"-LeftY", "L stick \xE2\x86\x91", nullptr}, {"+LeftY", "L stick \xE2\x86\x93", nullptr},
            {"-RightX", "R stick \xE2\x86\x90", nullptr}, {"+RightX", "R stick \xE2\x86\x92", nullptr},
            {"-RightY", "R stick \xE2\x86\x91", nullptr}, {"+RightY", "R stick \xE2\x86\x93", nullptr},
            {"Paddle1", "P1", nullptr}, {"Paddle2", "P2", nullptr}, {"Paddle3", "P3", nullptr}, {"Paddle4", "P4", nullptr},
            {"Misc1", "Capture", nullptr}};
        const bool trigger = same(element, "+LeftTrigger") || same(element, "+RightTrigger");
        const std::string name = trigger ? element.substr(1) : element;
        for (const auto &k : kLabels)
            if (same(name, k.name))
                return sony && k.sony ? k.sony : k.xbox;
        return element;
    }

    inline std::string cellText(const Binding &b, Cell cell, bool sony)
    {
        std::string out;
        const auto add = [&](const std::string &part) { out += (out.empty() ? "" : " / ") + part; };
        if (cell == Pad)
            for (const std::string &item : b.pad)
                add(padLabel(item, sony));
        else
        {
            for (const std::string &item : b.keys)
                add(keyLabel(item));
            for (const std::string &item : b.other) // the launcher shows these beside the keys
                add(item);
        }
        return out.empty() ? "Not set" : out;
    }
    inline bool cellEmpty(const Binding &b, Cell cell) { return cell == Pad ? b.pad.empty() : b.keys.empty() && b.other.empty(); }

    // What the line under the list says after a change.
    inline std::string changeText(const Bindings &now, size_t action, Cell cell, const std::string &label, const std::vector<size_t> &moved,
                                  bool tookFastForward)
    {
        const std::string to = kActions[action].name;
        if (moved.empty())
            return to + ": " + label + "." + (tookFastForward ? " Fast-forward has no key now." : "");
        std::string from;
        for (const size_t i : moved)
            from += (from.empty() ? "" : ", ") + std::string(kActions[i].name);
        std::string text = label + " moved from " + from + " to " + to + ".";
        if (moved.size() == 1u && (cell == Pad ? now[moved[0]].pad.empty() : now[moved[0]].keys.empty()))
            text += " " + from + " has no " + (cell == Pad ? "gamepad button" : "key") + " now.";
        return text;
    }
}
