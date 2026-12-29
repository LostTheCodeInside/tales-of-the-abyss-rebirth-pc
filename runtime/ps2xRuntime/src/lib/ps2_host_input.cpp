#include "ps2_host_input.h"
#include "runtime/ps2_fast_forward.h"
#include "runtime/ps2_input_options.h"
#include "runtime/ps2_button_icons.h"
#include "runtime/ps2_save_state.h"
#include "ps2_host_backend.h"
#include "ps2_host_gamepads.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace ps2_host_input
{
    namespace
    {
        using ps2x::iop::PadInputState;
        using ps2x::iop::PadPressure;
        namespace PadButton = ps2x::iop::PadButton;

        // Controller bindings in PCSX2's syntax (controls.ini [Pad1]-[Pad8], the [PadN] sections of PCSX2.ini): each
        // PS2 button or stick direction lists "<source>/<element>" bindings, any of which presses it; "a & b" needs
        // both. urban.exe turns the file into PS2X_PAD<n>=1 plus PS2X_PAD<n>_<KEY>=<binding>;<binding>... variables.
        enum class Source
        {
            Keyboard,
            Pointer,
            PadButton,
            PadAxis
        };

        struct Element
        {
            Source source = Source::Keyboard;
            int device = 0;
            int code = 0;
            float sign = 1.0f; // PadAxis: +1 = the positive half (the whole range of a trigger), -1 = the negative half
        };

        using Chord = std::vector<Element>;    // all held ("&")
        using Bindings = std::vector<Chord>;   // any of them

        // Keyboard codes for "Shift"/"Control"/"Alt" (either side, as PCSX2 names them on Windows).
        constexpr int kAnyShift = -1;
        constexpr int kAnyControl = -2;
        constexpr int kAnyAlt = -3;

        constexpr int hk(HostKey key) { return static_cast<int>(key); }

        constexpr std::array<std::pair<std::string_view, int>, 43> kKeyNames{{
            {"escape", hk(HostKey::Escape)}, {"tab", hk(HostKey::Tab)}, {"backspace", hk(HostKey::Backspace)},
            {"return", hk(HostKey::Enter)}, {"enter", hk(HostKey::KpEnter)}, {"insert", hk(HostKey::Insert)},
            {"delete", hk(HostKey::Delete)}, {"pause", hk(HostKey::Pause)}, {"home", hk(HostKey::Home)},
            {"end", hk(HostKey::End)}, {"left", hk(HostKey::Left)}, {"up", hk(HostKey::Up)},
            {"right", hk(HostKey::Right)}, {"down", hk(HostKey::Down)}, {"pageup", hk(HostKey::PageUp)},
            {"pagedown", hk(HostKey::PageDown)}, {"shift", kAnyShift}, {"control", kAnyControl}, {"alt", kAnyAlt},
            {"capslock", hk(HostKey::CapsLock)}, {"space", hk(HostKey::Space)}, {"comma", hk(HostKey::Comma)},
            {"minus", hk(HostKey::Minus)}, {"period", hk(HostKey::Period)}, {"slash", hk(HostKey::Slash)},
            {"semicolon", hk(HostKey::Semicolon)}, {"equal", hk(HostKey::Equal)},
            {"bracketleft", hk(HostKey::LeftBracket)}, {"backslash", hk(HostKey::Backslash)},
            {"bracketright", hk(HostKey::RightBracket)}, {"apostrophe", hk(HostKey::Apostrophe)},
            {"quoteleft", hk(HostKey::Grave)}, {"leftshift", hk(HostKey::LeftShift)},
            {"rightshift", hk(HostKey::RightShift)}, {"leftcontrol", hk(HostKey::LeftControl)},
            {"rightcontrol", hk(HostKey::RightControl)}, {"leftalt", hk(HostKey::LeftAlt)},
            {"rightalt", hk(HostKey::RightAlt)}, {"numlock", hk(HostKey::NumLock)},
            {"scrolllock", hk(HostKey::ScrollLock)}, {"print", hk(HostKey::PrintScreen)}, {"menu", hk(HostKey::Menu)},
            {"keypad+enter", hk(HostKey::KpEnter)},
        }};

        // The keys the Controls page can put on a button, by the names it writes (one per key; the letters, digits, keypad
        // digits and F keys come on top: heldKeys).
        constexpr std::array<std::string_view, 39> kBindableKeys{
            "Escape", "Tab", "Backspace", "Return", "Keypad+Enter", "Insert", "Delete", "Pause", "Home", "End", "Left", "Up",
            "Right", "Down", "PageUp", "PageDown", "LeftShift", "RightShift", "LeftControl", "RightControl", "LeftAlt", "RightAlt",
            "CapsLock", "Space", "Comma", "Minus", "Period", "Slash", "Semicolon", "Equal", "BracketLeft", "Backslash",
            "BracketRight", "Apostrophe", "QuoteLeft", "NumLock", "ScrollLock", "Print", "Menu"};

        // SDL element names as PCSX2 writes them (SDLInputSource), in SDL's button order.
        constexpr std::array<std::string_view, ps2_host_gamepads::ButtonCount> kSdlButtonNames{
            "FaceSouth", "FaceEast", "FaceWest", "FaceNorth", "Back", "Guide", "Start", "LeftStick", "RightStick",
            "LeftShoulder", "RightShoulder", "DPadUp", "DPadDown", "DPadLeft", "DPadRight", "Misc1", "Paddle1",
            "Paddle2", "Paddle3", "Paddle4", "Touchpad"};
        constexpr std::array<std::string_view, ps2_host_gamepads::AxisCount> kSdlAxisNames{
            "LeftX", "LeftY", "RightX", "RightY", "LeftTrigger", "RightTrigger"};

        std::string lowerName(std::string_view text)
        {
            std::string name(text);
            for (char &ch : name)
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            return name;
        }

        std::string_view trimView(std::string_view text)
        {
            while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())))
                text.remove_prefix(1u);
            while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())))
                text.remove_suffix(1u);
            return text;
        }

        std::optional<int> keyCode(std::string_view name)
        {
            const std::string key = lowerName(name);
            if (key.size() == 1u && key[0] >= 'a' && key[0] <= 'z')
                return hk(HostKey::A) + (key[0] - 'a');
            if (key.size() == 1u && key[0] >= '0' && key[0] <= '9')
                return hk(HostKey::Zero) + (key[0] - '0');
            if (key.size() >= 2u && key[0] == 'f' && std::isdigit(static_cast<unsigned char>(key[1])))
            {
                const int number = std::atoi(key.c_str() + 1);
                if (number >= 1 && number <= 12)
                    return hk(HostKey::F1) + number - 1;
            }
            if (key.size() == 8u && key.rfind("keypad+", 0) == 0 && key[7] >= '0' && key[7] <= '9')
                return hk(HostKey::Kp0) + (key[7] - '0');
            for (const auto &[keyName, code] : kKeyNames)
                if (key == keyName)
                    return code;
            return std::nullopt;
        }

        // "Keyboard/W", "Pointer-0/LeftButton", "SDL-0/FaceSouth", "SDL-0/+LeftTrigger", "SDL-1/-LeftY".
        std::optional<Element> parseElement(std::string_view text)
        {
            text = trimView(text);
            const size_t slash = text.find('/');
            if (slash == std::string_view::npos)
                return std::nullopt;
            const std::string source = lowerName(text.substr(0, slash));
            std::string_view name = text.substr(slash + 1u);
            Element element;
            if (source == "keyboard")
            {
                const auto code = keyCode(name);
                if (!code)
                    return std::nullopt;
                element.source = Source::Keyboard;
                element.code = *code;
                return element;
            }
            if (source.rfind("pointer", 0) == 0)
            {
                const std::string button = lowerName(name);
                element.source = Source::Pointer;
                if (button == "leftbutton")
                    element.code = static_cast<int>(HostMouseButton::Left);
                else if (button == "rightbutton")
                    element.code = static_cast<int>(HostMouseButton::Right);
                else if (button == "middlebutton")
                    element.code = static_cast<int>(HostMouseButton::Middle);
                else
                    return std::nullopt;
                return element;
            }
            if (source.rfind("sdl-", 0) != 0)
                return std::nullopt;
            element.device = std::atoi(source.c_str() + 4);
            if (element.device < 0 || element.device >= ps2_host_gamepads::kMaxDevices)
                return std::nullopt;
            if (!name.empty() && (name[0] == '+' || name[0] == '-'))
            {
                element.source = Source::PadAxis;
                element.sign = name[0] == '-' ? -1.0f : 1.0f;
                name.remove_prefix(1u);
                for (size_t i = 0; i < kSdlAxisNames.size(); ++i)
                {
                    if (lowerName(name) == lowerName(kSdlAxisNames[i]))
                    {
                        element.code = static_cast<int>(i);
                        return element;
                    }
                }
                return std::nullopt;
            }
            element.source = Source::PadButton;
            for (size_t i = 0; i < kSdlButtonNames.size(); ++i)
            {
                if (lowerName(name) == lowerName(kSdlButtonNames[i]))
                {
                    element.code = static_cast<int>(i);
                    return element;
                }
            }
            return std::nullopt;
        }

        std::vector<std::string_view> splitList(std::string_view text, char separator)
        {
            std::vector<std::string_view> parts;
            size_t begin = 0u;
            while (begin <= text.size())
            {
                const size_t end = std::min(text.find(separator, begin), text.size());
                if (const std::string_view part = trimView(text.substr(begin, end - begin)); !part.empty())
                    parts.push_back(part);
                begin = end + 1u;
            }
            return parts;
        }

        // PCSX2's [PadN] keys for the 16 digital buttons and the 8 stick directions.
        constexpr std::array<std::pair<std::string_view, uint16_t>, 16> kPadButtonKeys{{
            {"Up", PadButton::Up}, {"Right", PadButton::Right}, {"Down", PadButton::Down}, {"Left", PadButton::Left},
            {"Triangle", PadButton::Triangle}, {"Circle", PadButton::Circle}, {"Cross", PadButton::Cross},
            {"Square", PadButton::Square}, {"Select", PadButton::Select}, {"Start", PadButton::Start},
            {"L1", PadButton::L1}, {"L2", PadButton::L2}, {"R1", PadButton::R1}, {"R2", PadButton::R2},
            {"L3", PadButton::L3}, {"R3", PadButton::R3},
        }};
        enum StickHalf
        {
            LUp,
            LRight,
            LDown,
            LLeft,
            RUp,
            RRight,
            RDown,
            RLeft,
            StickHalfCount
        };
        constexpr std::array<std::string_view, StickHalfCount> kStickKeys{"LUp", "LRight", "LDown", "LLeft",
                                                                          "RUp", "RRight", "RDown", "RLeft"};

        // toa.ini [Game] StickZone = small
        bool smallZoneWanted()
        {
            const char *zone = std::getenv("PS2X_STICK_ZONE");
            return zone != nullptr && lowerName(trimView(zone)) == "small";
        }

        struct PadConfig
        {
            std::array<Bindings, kPadButtonKeys.size()> buttons;
            std::array<Bindings, StickHalfCount> sticks;
            std::vector<int> largeMotor; // devices that play each motor
            std::vector<int> smallMotor;
            bool enabled = true;         // Type = None: no controller on this port/slot
            float deadzone = 0.0f;
            float axisScale = 1.33f;
            bool smallZone = smallZoneWanted(); // the left stick, see smallZone()
            float buttonDeadzone = 0.0f;
            float largeMotorScale = 1.0f;
            float smallMotorScale = 1.0f;
            uint32_t invertL = 0u; // 1 = X, 2 = Y
            uint32_t invertR = 0u;
        };

        // Fills `config` from one [PadN] key (PCSX2's name, any case) and its bindings separated by ';'.
        void applyPadSetting(PadConfig &config, uint32_t pad, std::string_view key, std::string_view value)
        {
            const std::string name = lowerName(key);
            auto number = [&](float fallback)
            {
                char *end = nullptr;
                const std::string text(trimView(value));
                const float parsed = std::strtof(text.c_str(), &end);
                return end != text.c_str() && std::isfinite(parsed) ? parsed : fallback;
            };
            auto bindings = [&]()
            {
                Bindings list;
                for (std::string_view entry : splitList(value, ';'))
                {
                    Chord chord;
                    for (std::string_view part : splitList(entry, '&'))
                    {
                        if (const auto element = parseElement(part))
                            chord.push_back(*element);
                        else
                        {
                            std::cerr << "[input] Pad" << pad + 1u << " " << key << ": unknown binding '" << part << "'" << std::endl;
                            chord.clear();
                            break;
                        }
                    }
                    if (!chord.empty())
                        list.push_back(std::move(chord));
                }
                return list;
            };
            for (size_t i = 0; i < kPadButtonKeys.size(); ++i)
                if (name == lowerName(kPadButtonKeys[i].first))
                    return void(config.buttons[i] = bindings());
            for (size_t i = 0; i < kStickKeys.size(); ++i)
                if (name == lowerName(kStickKeys[i]))
                    return void(config.sticks[i] = bindings());
            if (name == "largemotor" || name == "smallmotor")
            {
                std::vector<int> &devices = name == "largemotor" ? config.largeMotor : config.smallMotor;
                devices.clear();
                for (std::string_view entry : splitList(value, ';'))
                {
                    const std::string text = lowerName(entry);
                    if (text.rfind("sdl-", 0) == 0)
                        devices.push_back(std::atoi(text.c_str() + 4));
                }
            }
            else if (name == "type")
                config.enabled = lowerName(trimView(value)) != "none";
            else if (name == "deadzone")
                config.deadzone = std::clamp(number(0.0f), 0.0f, 0.95f);
            else if (name == "axisscale")
                config.axisScale = std::clamp(number(1.33f), 0.01f, 4.0f);
            else if (name == "buttondeadzone")
                config.buttonDeadzone = std::clamp(number(0.0f), 0.0f, 0.95f);
            else if (name == "largemotorscale")
                config.largeMotorScale = std::max(number(1.0f), 0.0f);
            else if (name == "smallmotorscale")
                config.smallMotorScale = std::max(number(1.0f), 0.0f);
            else if (name == "invertl")
                config.invertL = static_cast<uint32_t>(number(0.0f)) & 3u;
            else if (name == "invertr")
                config.invertR = static_cast<uint32_t>(number(0.0f)) & 3u;
            // Other PCSX2 keys (Analog, PressureModifier, ...) are accepted and ignored.
        }

        // [PadN] from the PS2X_PAD<n>_* variables when urban.exe found the section (PS2X_PAD<n>=1), else the defaults.
        PadConfig loadPadConfig(uint32_t pad)
        {
            PadConfig config;
            const std::string prefix = "PS2X_PAD" + std::to_string(pad + 1u);
            if (!std::getenv(prefix.c_str()))
            {
                for (const auto &[key, value] : defaultPadSettings(pad))
                {
                    // Defaults list a key once per binding; join them like the file's repeated lines.
                    std::string joined;
                    for (const auto &[otherKey, otherValue] : defaultPadSettings(pad))
                        if (otherKey == key)
                            joined += (joined.empty() ? "" : ";") + otherValue;
                    applyPadSetting(config, pad, key, joined);
                }
                return config;
            }
            constexpr std::string_view kSettingKeys[] = {"Type", "Deadzone", "AxisScale", "ButtonDeadzone",
                                                         "LargeMotorScale", "SmallMotorScale", "InvertL", "InvertR",
                                                         "LargeMotor", "SmallMotor"};
            auto read = [&](std::string_view key)
            {
                std::string variable = prefix + "_";
                for (char ch : key)
                    variable += static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
                if (const char *value = std::getenv(variable.c_str()))
                    applyPadSetting(config, pad, key, value);
            };
            for (std::string_view key : kSettingKeys)
                read(key);
            for (const auto &[key, button] : kPadButtonKeys)
                read(key);
            for (std::string_view key : kStickKeys)
                read(key);
            return config;
        }

        // Window thread only (sample(), the settings panel's Controls page): no lock, the game's threads read g_state.
        std::array<PadConfig, kMaxPlayers> &padConfigs()
        {
            static std::array<PadConfig, kMaxPlayers> configs = []
            {
                std::array<PadConfig, kMaxPlayers> list;
                for (uint32_t pad = 0; pad < kMaxPlayers; ++pad)
                    list[pad] = loadPadConfig(pad);
                return list;
            }();
            return configs;
        }

        constexpr std::array<std::pair<PadPressure, uint16_t>, static_cast<size_t>(PadPressure::Count)> kPressureButtons{{
            {PadPressure::Right, PadButton::Right},
            {PadPressure::Left, PadButton::Left},
            {PadPressure::Up, PadButton::Up},
            {PadPressure::Down, PadButton::Down},
            {PadPressure::Triangle, PadButton::Triangle},
            {PadPressure::Circle, PadButton::Circle},
            {PadPressure::Cross, PadButton::Cross},
            {PadPressure::Square, PadButton::Square},
            {PadPressure::L1, PadButton::L1},
            {PadPressure::R1, PadButton::R1},
            {PadPressure::L2, PadButton::L2},
            {PadPressure::R2, PadButton::R2},
        }};

        struct ScriptStep
        {
            double start = 0.0;
            double end = 0.0;
            bool fields = false;
            uint16_t buttons = 0u;
            std::array<uint8_t, 4> axes{0x80u, 0x80u, 0x80u, 0x80u};
        };

        struct AxisName
        {
            std::string_view name;
            size_t axis;
            uint8_t value;
        };

        constexpr std::array<AxisName, 8> kAxisNames{{
            {"lleft", 0u, 0x00u},
            {"lright", 0u, 0xFFu},
            {"lup", 1u, 0x00u},
            {"ldown", 1u, 0xFFu},
            {"rleft", 2u, 0x00u},
            {"rright", 2u, 0xFFu},
            {"rup", 3u, 0x00u},
            {"rdown", 3u, 0xFFu},
        }};

        constexpr std::array<std::pair<std::string_view, uint16_t>, 16> kButtonNames{{
            {"select", PadButton::Select},
            {"l3", PadButton::L3},
            {"r3", PadButton::R3},
            {"start", PadButton::Start},
            {"up", PadButton::Up},
            {"right", PadButton::Right},
            {"down", PadButton::Down},
            {"left", PadButton::Left},
            {"l2", PadButton::L2},
            {"r2", PadButton::R2},
            {"l1", PadButton::L1},
            {"r1", PadButton::R1},
            {"triangle", PadButton::Triangle},
            {"circle", PadButton::Circle},
            {"cross", PadButton::Cross},
            {"square", PadButton::Square},
        }};

        std::vector<std::string_view> split(std::string_view text, char separator)
        {
            std::vector<std::string_view> parts;
            size_t begin = 0u;
            while (begin <= text.size())
            {
                const size_t end = std::min(text.find(separator, begin), text.size());
                parts.push_back(text.substr(begin, end - begin));
                begin = end + 1u;
            }
            return parts;
        }

        std::pair<uint8_t, uint8_t> leftStick(const PadConfig &config, const std::array<float, StickHalfCount> &halves);

        std::optional<ScriptStep> parseStep(std::string_view text)
        {
            constexpr double kDefaultHoldSeconds = 1.0;
            constexpr double kDefaultHoldFields = 10.0;
            const std::vector<std::string_view> fields = split(text, ':');
            if (fields.size() < 2u || fields.size() > 3u)
                return std::nullopt;
            try
            {
                ScriptStep step;
                std::string_view start = fields[0];
                step.fields = !start.empty() && start.back() == 'v';
                if (step.fields)
                    start.remove_suffix(1u);
                step.start = std::stod(std::string(start));
                const double defaultHold = step.fields ? kDefaultHoldFields : kDefaultHoldSeconds;
                step.end = step.start + (fields.size() == 3u ? std::stod(std::string(fields[2])) : defaultHold);
                std::array<float, StickHalfCount> light{};
                for (std::string_view name : split(fields[1], '+'))
                {
                    // "lright@0.3": the stick pushed that far, as from a gamepad.
                    if (const size_t at = name.find('@'); at != std::string_view::npos)
                    {
                        const auto half = std::find_if(kStickKeys.begin(), kStickKeys.begin() + RUp, [&](std::string_view key)
                                                       { return lowerName(key) == name.substr(0, at); });
                        if (half == kStickKeys.begin() + RUp)
                            return std::nullopt;
                        light[static_cast<size_t>(half - kStickKeys.begin())] = std::stof(std::string(name.substr(at + 1u)));
                        std::tie(step.axes[0], step.axes[1]) = leftStick(padConfigs()[0], light);
                        continue;
                    }
                    const auto axis = std::find_if(kAxisNames.begin(), kAxisNames.end(), [&](const AxisName &entry)
                                                   { return entry.name == name; });
                    if (axis != kAxisNames.end())
                    {
                        step.axes[axis->axis] = axis->value;
                        continue;
                    }
                    const auto found = std::find_if(kButtonNames.begin(), kButtonNames.end(), [&](const auto &entry)
                                                    { return entry.first == name; });
                    if (found == kButtonNames.end())
                        return std::nullopt;
                    step.buttons |= found->second;
                }
                return step;
            }
            catch (...)
            {
                return std::nullopt;
            }
        }

        // PS2X_PAD_SCRIPT for player 1, PS2X_PAD_SCRIPT<n> for player n (2..8).
        std::vector<ScriptStep> loadScript(uint32_t player = 0u)
        {
            std::vector<ScriptStep> script;
            const std::string variable = player == 0u ? "PS2X_PAD_SCRIPT" : "PS2X_PAD_SCRIPT" + std::to_string(player + 1u);
            const char *value = std::getenv(variable.c_str());
            if (!value || !*value)
                return script;
            for (std::string_view entry : split(value, ','))
            {
                if (const auto step = parseStep(entry))
                    script.push_back(*step);
                else
                    std::cerr << "[input] ignoring pad script step '" << entry << "'" << std::endl;
            }
            std::cerr << "[input] pad script: " << script.size() << " step(s) for player " << (player + 1u) << std::endl;
            return script;
        }

        struct ScriptedInput
        {
            uint16_t buttons = 0u;
            std::array<uint8_t, 4> axes{0x80u, 0x80u, 0x80u, 0x80u};
            bool active = false;
        };

        // PS2X_PAD_FIFO=<file>: a test driver appends lines while the game runs, each "buttons[:seconds]" with the
        // same names as PS2X_PAD_SCRIPT (default hold 0.3 s). Every new complete line is pressed right away, so the
        // driver can react to what is on screen instead of relying on fixed timings.
        struct FifoPress
        {
            uint16_t buttons = 0u;
            std::array<uint8_t, 4> axes{0x80u, 0x80u, 0x80u, 0x80u};
            std::chrono::steady_clock::time_point end;
        };

        // A test that drives the game through PS2X_PAD_FIFO gets only its own input (padState): a key pressed while
        // the test's window has focus, or a drifting stick, on the machine it runs on would change the run.
        bool padFifoMode()
        {
            static const bool on = [] { const char *v = std::getenv("PS2X_PAD_FIFO"); return v && *v; }();
            return on;
        }

        void pollPadFifo(std::vector<FifoPress> &active)
        {
            static const char *path = std::getenv("PS2X_PAD_FIFO");
            if (!path || !*path)
                return;
            static std::streamoff offset = 0;
            static auto lastCheck = std::chrono::steady_clock::time_point{};
            const auto now = std::chrono::steady_clock::now();
            if (now - lastCheck < std::chrono::milliseconds(30))
                return;
            lastCheck = now;
            std::ifstream file(path, std::ios::binary);
            if (!file)
                return;
            file.seekg(0, std::ios::end);
            const std::streamoff size = file.tellg();
            if (size < offset)
                offset = 0; // the driver truncated the file
            if (size <= offset)
                return;
            std::string chunk(static_cast<size_t>(size - offset), '\0');
            file.seekg(offset);
            file.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
            const size_t lastNewline = chunk.rfind('\n');
            if (lastNewline == std::string::npos)
                return; // wait for a complete line
            offset += static_cast<std::streamoff>(lastNewline + 1u);
            for (std::string_view line : split(std::string_view(chunk).substr(0, lastNewline), '\n'))
            {
                while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
                    line.remove_suffix(1u);
                if (line.empty())
                    continue;
                // "!poke ADDRESS VALUE" (hex): a 32-bit write into EE RAM, for debugging and the warp test tool.
                if (line.substr(0, 6) == "!poke ")
                {
                    unsigned address = 0u, value = 0u;
                    if (std::sscanf(std::string(line).c_str(), "!poke %x %x", &address, &value) == 2)
                        ps2x::savestate::requestPoke(address, value);
                    else
                        std::cerr << "[input] bad pad fifo poke '" << line << "'" << std::endl;
                    continue;
                }
                // "!save" / "!load": quick save state slot, like F5 / F9.
                if (line == "!save" || line == "!load")
                {
                    line == "!save" ? ps2x::savestate::requestQuickSave() : ps2x::savestate::requestQuickLoad();
                    continue;
                }
                const std::string entry = "0:" + std::string(line) + (line.find(':') == std::string_view::npos ? ":0.3" : "");
                if (const auto step = parseStep(entry))
                {
                    FifoPress press;
                    press.buttons = step->buttons;
                    press.axes = step->axes;
                    press.end = now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                          std::chrono::duration<double>(step->end - step->start));
                    active.push_back(press);
                }
                else
                    std::cerr << "[input] ignoring pad fifo line '" << line << "'" << std::endl;
            }
        }

        void applyScript(const std::vector<ScriptStep> &script, double now, uint64_t vsyncTick, ScriptedInput &input)
        {
            for (const ScriptStep &step : script)
            {
                const double clock = step.fields ? static_cast<double>(vsyncTick) : now;
                if (clock >= step.start && clock < step.end)
                {
                    input.buttons |= step.buttons;
                    for (size_t i = 0; i < input.axes.size(); ++i)
                    {
                        if (step.axes[i] != 0x80u)
                        {
                            input.axes[i] = step.axes[i];
                            input.active = true;
                        }
                    }
                }
            }
            input.active = input.active || input.buttons != 0u;
        }

        // PS2X_PAD_SCRIPT for player 1 and its clock: from the game's first pad read (steady ns, 0 = not yet).
        const std::vector<ScriptStep> &playerOneScript()
        {
            static const std::vector<ScriptStep> script = loadScript();
            return script;
        }
        std::atomic<int64_t> g_scriptOriginNs{0};

        int64_t steadyNs()
        {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }

        ScriptedInput scriptedInput(uint64_t vsyncTick)
        {
            const std::vector<ScriptStep> &script = playerOneScript();
            int64_t originNs = g_scriptOriginNs.load(std::memory_order_acquire);
            if (originNs == 0)
            {
                const int64_t now = steadyNs();
                originNs = g_scriptOriginNs.compare_exchange_strong(originNs, now) ? now : originNs;
            }
            static std::vector<FifoPress> fifoPresses;
            ScriptedInput input;
            pollPadFifo(fifoPresses);
            if (!fifoPresses.empty())
            {
                const auto nowTime = std::chrono::steady_clock::now();
                std::erase_if(fifoPresses, [&](const FifoPress &press) { return press.end <= nowTime; });
                for (const FifoPress &press : fifoPresses)
                {
                    input.buttons |= press.buttons;
                    for (size_t i = 0; i < input.axes.size(); ++i)
                    {
                        if (press.axes[i] != 0x80u)
                        {
                            input.axes[i] = press.axes[i];
                            input.active = true; // a stick-only press ("lup:2") counts too
                        }
                    }
                }
            }
            if (script.empty())
            {
                input.active = input.active || input.buttons != 0u;
                return input;
            }
            applyScript(script, static_cast<double>(steadyNs() - originNs) / 1e9, vsyncTick, input);
            return input;
        }

        // Players 2..8's own scripts (tests), on the same clock as player 1's.
        ScriptedInput playerScriptedInput(uint32_t player, uint64_t vsyncTick)
        {
            static const std::array<std::vector<ScriptStep>, kMaxPlayers> scripts = []
            {
                std::array<std::vector<ScriptStep>, kMaxPlayers> loaded;
                for (uint32_t p = 1u; p < kMaxPlayers; ++p)
                    loaded[p] = loadScript(p);
                return loaded;
            }();
            static const auto origin = std::chrono::steady_clock::now();
            ScriptedInput input;
            if (player < kMaxPlayers && !scripts[player].empty())
                applyScript(scripts[player], std::chrono::duration<double>(std::chrono::steady_clock::now() - origin).count(), vsyncTick, input);
            return input;
        }

        std::mutex g_mutex;
        // One state per player (controls.ini [Pad1]-[Pad8]); by default player 1 is the keyboard plus SDL-0, player n
        // SDL-<n-1>.
        std::array<PadInputState, kMaxPlayers> g_state = []
        {
            std::array<PadInputState, kMaxPlayers> state{};
            state[0].connected = true;
            return state;
        }();

        // Multitap ports (bit 0 = controller port 1, bit 1 = port 2), from PS2X_MULTITAP like the IOP's SIO2.
        uint32_t multitapPorts()
        {
            static const uint32_t ports = []
            {
                const char *v = std::getenv("PS2X_MULTITAP");
                const std::string_view text = v ? v : "0";
                return (text.find('1') != std::string_view::npos ? 1u : 0u) | (text.find('2') != std::string_view::npos ? 2u : 0u);
            }();
            return ports;
        }

        // The player behind (port, slot): 1A, 2A, then 2B-2D and 1B-1D for the ports with a multitap (the slots of a port
        // without one are skipped). PCSX2 puts port 1's slots first; here port 2's come first, the ones the game uses for
        // P3/P4, so port 1's multitap only adds players 6-8 (P5-P8 as humans with CoopTool) after the same first five.
        int playerFor(uint32_t port, uint32_t slot)
        {
            if (port >= kPadPorts || slot >= 4u)
                return -1;
            if (slot == 0u)
                return static_cast<int>(port);
            const uint32_t taps = multitapPorts();
            if ((taps & (1u << port)) == 0u)
                return -1;
            int player = 2 + static_cast<int>(slot) - 1;
            if (port == 0u && (taps & 2u) != 0u)
                player += 3;
            return player;
        }

        constexpr uint8_t kAxisNeutral = 0x7Fu;

        uint8_t axisToByte(float value)
        {
            const float clamped = std::clamp(value, -1.0f, 1.0f);
            const float scaled = std::round(static_cast<float>(kAxisNeutral) + clamped * (clamped < 0.0f ? 127.0f : 128.0f));
            return static_cast<uint8_t>(std::clamp(scaled, 0.0f, 255.0f));
        }

        std::atomic<const std::atomic<uint64_t> *> g_fieldCounter{nullptr};
        std::atomic<bool> g_blocked{false}; // the in-game menu has the input
        uint16_t g_hostButtons = 0u;        // window thread: player 1 before the block
        std::atomic<ButtonSource> g_buttonSource{nullptr};
        std::atomic<ButtonFilter> g_buttonFilter{nullptr};

        // Window thread: the bindings changed while the panel was open, and the keys that were down as it closed.
        bool g_bindingsChanged = false;
        std::vector<Element> g_heldAtClose;

        struct FastForwardBindings
        {
            int key = -1;
            std::optional<Element> pad;
            bool toggle = false;
        };
        std::optional<FastForwardBindings> g_fastForward; // resolved once and after a panel rebind

        std::string fastForwardKeySetting()
        {
            const char *env = std::getenv("PS2X_FF_KEY");
            return env && *env ? env : "Backspace";
        }

        // Game bindings win, even one part of a chord or a stick direction on another player.
        std::string_view boundTo(const Element &candidate)
        {
            const auto uses = [&](const Bindings &bindings)
            {
                for (const Chord &chord : bindings)
                    for (const Element &element : chord)
                        if (element.source == candidate.source && element.device == candidate.device && element.code == candidate.code)
                            return true;
                return false;
            };
            for (const PadConfig &config : padConfigs())
            {
                for (size_t i = 0; i < kPadButtonKeys.size(); ++i)
                    if (uses(config.buttons[i]))
                        return kPadButtonKeys[i].first;
                for (size_t i = 0; i < kStickKeys.size(); ++i)
                    if (uses(config.sticks[i]))
                        return kStickKeys[i];
            }
            return {};
        }

        FastForwardBindings fastForwardBindings()
        {
            FastForwardBindings out;
            if (const char *mode = std::getenv("PS2X_FF_MODE"))
                out.toggle = lowerName(trimView(mode)) == "toggle";
            const std::string name = fastForwardKeySetting();
            if (lowerName(name) != "none")
            {
                const auto key = keyCode(name);
                if (!key)
                    std::fprintf(stderr, "[ff] unknown key '%s' (PS2X_FF_KEY); fast-forward has no key\n", name.c_str());
                else if (const auto action = boundTo({Source::Keyboard, 0, *key}); !action.empty())
                    std::fprintf(stderr, "[ff] key %s is bound to %.*s; set [Input] FastForwardKey\n", name.c_str(),
                                 static_cast<int>(action.size()), action.data());
                else
                    out.key = *key;
            }
            if (const char *pad = std::getenv("PS2X_FF_PAD"); pad && *pad)
            {
                // parseElement also accepts axes and non-pad sources. Take just SDL-0..7/<button>, as in the panel.
                const auto text = trimView(pad);
                const auto button = text.find('/') == 5u && text[4] >= '0' && text[4] <= '7' ? parseElement(text) : std::nullopt;
                if (!button || button->source != Source::PadButton)
                    std::fprintf(stderr, "[ff] unknown button '%s' (PS2X_FF_PAD); fast-forward has no button\n", pad);
                else if (const auto action = boundTo(*button); !action.empty())
                    std::fprintf(stderr, "[ff] button %s is bound to %.*s; set [Input] FastForwardPad\n", pad,
                                 static_cast<int>(action.size()), action.data());
                else
                    out.pad = button;
            }
            return out;
        }

        // PS2X_FF_FORCE=1: held all run (tests); =<a>-<b>: held from second a to second b after the first sample.
        ps2x::ff::Input fastForwardInput()
        {
            static const auto start = std::chrono::steady_clock::now();
            static const auto force = []() -> std::pair<double, double>
            {
                const char *value = std::getenv("PS2X_FF_FORCE");
                if (!value || !*value || *value == '0')
                    return {-1.0, -1.0};
                const char *dash = std::strchr(value, '-');
                if (!dash)
                    return {0.0, 1e18};
                return {std::atof(value), std::atof(dash + 1)};
            }();
            if (force.first >= 0.0)
            {
                const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
                return {.keyDown = t >= force.first && t < force.second};
            }

            if (!g_fastForward)
                g_fastForward = fastForwardBindings();
            const auto &binding = *g_fastForward;
            ps2x::ff::Input in;
            in.toggle = binding.toggle;
            in.blocked = g_blocked.load(std::memory_order_relaxed);
            in.focused = hostWindowFocused();
            if (binding.key >= 0)
            {
                const HostKey key = static_cast<HostKey>(binding.key);
                in.keyDown = hostKeyDown(key);
                in.keyPressed = in.toggle && hostKeyPressed(key);
            }
            if (binding.pad)
                in.padId = ps2_host_gamepads::connectionId(binding.pad->device);
            if (in.padId)
                in.buttonDown = ps2_host_gamepads::button(binding.pad->device, static_cast<ps2_host_gamepads::Button>(binding.pad->code));
            return in;
        }

        std::atomic<uint32_t> g_invertRightDefault{0u};
        std::atomic<bool> g_mouseCameraEnabled{false};
        std::atomic<bool> g_mouseStickEnabled{true};
        bool g_mouseLocked = false;
        int g_ignoredMouseButton = -1;
        bool g_skipMouseDelta = false;
        bool g_mouseMoved = false;
        float g_mouseRightX = 0.0f;
        float g_mouseRightY = 0.0f;
        MouseCameraInput g_mouseCameraInput;
        std::chrono::steady_clock::time_point g_mouseInputStart;

        void recordMouseCameraInput(HostVec2 delta, bool active)
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (!active)
            {
                g_mouseCameraInput = {};
                return;
            }
            g_mouseCameraInput.active = true;
            if (delta.x == 0.0f && delta.y == 0.0f)
                return;
            const auto now = std::chrono::steady_clock::now();
            if ((g_mouseCameraInput.x == 0.0f && g_mouseCameraInput.y == 0.0f) ||
                now - g_mouseInputStart > std::chrono::milliseconds(100))
            {
                g_mouseCameraInput.x = 0.0f;
                g_mouseCameraInput.y = 0.0f;
                g_mouseInputStart = now;
            }
            g_mouseCameraInput.x += delta.x;
            g_mouseCameraInput.y += delta.y;
        }

        // 0..1: how far the element is pressed (keys and buttons are 0 or 1).
        float elementValue(const Element &element)
        {
            switch (element.source)
            {
            case Source::Keyboard:
                if (element.code == kAnyShift)
                    return hostKeyDown(HostKey::LeftShift) || hostKeyDown(HostKey::RightShift) ? 1.0f : 0.0f;
                if (element.code == kAnyControl)
                    return hostKeyDown(HostKey::LeftControl) || hostKeyDown(HostKey::RightControl) ? 1.0f : 0.0f;
                if (element.code == kAnyAlt)
                    return hostKeyDown(HostKey::LeftAlt) || hostKeyDown(HostKey::RightAlt) ? 1.0f : 0.0f;
                return hostKeyDown(static_cast<HostKey>(element.code)) ? 1.0f : 0.0f;
            case Source::Pointer:
                // With the mouse camera on, only while the mouse is captured (the click that captures it is skipped).
                if (g_mouseCameraEnabled.load(std::memory_order_relaxed) && (!g_mouseLocked || element.code == g_ignoredMouseButton))
                    return 0.0f;
                return hostWindowFocused() && hostMouseDown(static_cast<HostMouseButton>(element.code)) ? 1.0f : 0.0f;
            case Source::PadButton:
                return ps2_host_gamepads::button(element.device, static_cast<ps2_host_gamepads::Button>(element.code)) ? 1.0f : 0.0f;
            case Source::PadAxis:
                return std::max(0.0f, element.sign * ps2_host_gamepads::axis(element.device, static_cast<ps2_host_gamepads::Axis>(element.code)));
            }
            return 0.0f;
        }

        float bindingsValue(const Bindings &bindings)
        {
            float value = 0.0f;
            for (const Chord &chord : bindings)
            {
                float held = 1.0f;
                for (const Element &element : chord)
                    held = std::min(held, elementValue(element));
                value = std::max(value, held);
            }
            return value;
        }

        // Button icons (btn-icons-1123): the key cap label of a key code (up to 3 characters; 1-4 = arrows), "" if none.
        std::string keyLabel(int code)
        {
            if (code == kAnyShift)
                return "SFT";
            if (code == kAnyControl)
                return "CTL";
            if (code == kAnyAlt)
                return "ALT";
            if (code >= hk(HostKey::A) && code <= hk(HostKey::Z))
                return std::string(1, static_cast<char>('A' + code - hk(HostKey::A)));
            if (code >= hk(HostKey::Zero) && code <= hk(HostKey::Nine))
                return std::string(1, static_cast<char>('0' + code - hk(HostKey::Zero)));
            if (code >= hk(HostKey::F1) && code <= hk(HostKey::F12))
                return "F" + std::to_string(code - hk(HostKey::F1) + 1);
            if (code >= hk(HostKey::Kp0) && code <= hk(HostKey::Kp9))
                return "K" + std::to_string(code - hk(HostKey::Kp0));
            switch (static_cast<HostKey>(code))
            {
            case HostKey::Up: return "\x01";
            case HostKey::Right: return "\x02";
            case HostKey::Down: return "\x03";
            case HostKey::Left: return "\x04";
            case HostKey::Escape: return "ESC";
            case HostKey::Tab: return "TAB";
            case HostKey::Backspace: return "BKS";
            case HostKey::Enter: case HostKey::KpEnter: return "ENT";
            case HostKey::Insert: return "INS";
            case HostKey::Delete: return "DEL";
            case HostKey::Pause: return "PAU";
            case HostKey::Home: return "HOM";
            case HostKey::End: return "END";
            case HostKey::PageUp: return "PGU";
            case HostKey::PageDown: return "PGD";
            case HostKey::CapsLock: return "CAP";
            case HostKey::Space: return "SPC";
            case HostKey::Comma: return ",";
            case HostKey::Minus: return "-";
            case HostKey::Period: return ".";
            case HostKey::Slash: return "/";
            case HostKey::Semicolon: return ";";
            case HostKey::Equal: return "=";
            case HostKey::LeftBracket: return "[";
            case HostKey::Backslash: return "\\";
            case HostKey::RightBracket: return "]";
            case HostKey::Apostrophe: return "'";
            case HostKey::Grave: return "`";
            case HostKey::LeftShift: case HostKey::RightShift: return "SFT";
            case HostKey::LeftControl: case HostKey::RightControl: return "CTL";
            case HostKey::LeftAlt: case HostKey::RightAlt: return "ALT";
            case HostKey::NumLock: return "NUM";
            case HostKey::ScrollLock: return "SCR";
            case HostKey::PrintScreen: return "PRT";
            case HostKey::Menu: return "MNU";
            default: return {};
            }
        }

        // PS button of each icon -> its [Pad1] key name.
        constexpr std::array<std::string_view, ps2x::btnicons::ButtonCount> kIconButtonKeys{
            "Cross", "Circle", "Square", "Triangle", "L1", "R1", "L2", "R2", "L3", "R3", "Select", "Start"};

        // Player 1's key caps: the first binding of each button that is a single key (a chord or a pad button: none).
        template <typename Config>
        void publishKeyLabels(const Config &config)
        {
            for (size_t b = 0; b < kIconButtonKeys.size(); ++b)
            {
                uint32_t packed = 0u;
                for (size_t i = 0; i < kPadButtonKeys.size() && packed == 0u; ++i)
                {
                    if (kPadButtonKeys[i].first != kIconButtonKeys[b])
                        continue;
                    for (const Chord &chord : config.buttons[i])
                    {
                        if (chord.size() != 1u || chord[0].source != Source::Keyboard)
                            continue;
                        const std::string text = keyLabel(chord[0].code);
                        for (size_t k = 0; k < text.size() && k < 3u; ++k)
                            packed |= static_cast<uint32_t>(static_cast<unsigned char>(text[k])) << (8u * k);
                        if (packed != 0u)
                            break;
                    }
                }
                ps2x::btnicons::g_keyLabels[b].store(packed, std::memory_order_relaxed);
            }
            ps2x::btnicons::g_labelsReady.store(true, std::memory_order_release);
        }

        // Auto icons: the device of the element that was pressed last (a button, or a stick past its deadzone).
        // Window thread (sample -> readPort), player 1 only.
        template <typename Config, typename Values, typename Halves>
        void noteLastDevice(const Config &config, const Values &values, const Halves &halves)
        {
            // Test only (TSan / live-switch runs on a host without pads): PS2X_BUTTON_ICONS_TEST_CYCLE=<ms> steps the
            // auto set PS -> Xbox -> keys every <ms>, from this same thread, instead of following the devices.
            static const int cycleMs = []
            {
                const char *v = std::getenv("PS2X_BUTTON_ICONS_TEST_CYCLE");
                return v ? std::max(0, std::atoi(v)) : 0;
            }();
            if (cycleMs > 0)
            {
                using clock = std::chrono::steady_clock;
                static const clock::time_point start = clock::now();
                const auto step = std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - start).count() / cycleMs;
                ps2x::btnicons::g_autoSet.store(static_cast<uint8_t>(step % ps2x::btnicons::SetCount), std::memory_order_relaxed);
                return;
            }
            static uint32_t previous = 0u;
            uint32_t now = 0u;
            for (size_t i = 0; i < values.size(); ++i)
                if (values[i] > std::max(config.buttonDeadzone, 0.5f))
                    now |= 1u << i;
            for (size_t i = 0; i < halves.size(); ++i)
                if (halves[i] > std::max(config.deadzone, 0.5f))
                    now |= 1u << (16u + i);
            const uint32_t pressed = now & ~previous;
            previous = now;
            for (uint32_t bit = 0; bit < 24u && pressed != 0u; ++bit)
            {
                if ((pressed & (1u << bit)) == 0u)
                    continue;
                const Bindings &bindings = bit < 16u ? config.buttons[bit] : config.sticks[bit - 16u];
                for (const Chord &chord : bindings)
                    for (const Element &element : chord)
                    {
                        if (elementValue(element) <= 0.5f)
                            continue;
                        const bool pad = element.source == Source::PadButton || element.source == Source::PadAxis;
                        const ps2x::btnicons::Set set = !pad ? ps2x::btnicons::Keyboard
                                                       : ps2_host_gamepads::isXbox(element.device) ? ps2x::btnicons::Xbox
                                                                                                   : ps2x::btnicons::PlayStation;
                        ps2x::btnicons::g_autoSet.store(set, std::memory_order_relaxed);
                        return;
                    }
            }
        }

        // A pad counts as plugged in when one of its bindings can be pressed: the keyboard and the mouse always, a
        // controller while it is connected.
        bool padPresent(const PadConfig &config)
        {
            if (!config.enabled)
                return false;
            auto present = [](const Bindings &bindings)
            {
                for (const Chord &chord : bindings)
                    for (const Element &element : chord)
                        if (element.source == Source::Keyboard || element.source == Source::Pointer ||
                            ps2_host_gamepads::connected(element.device))
                            return true;
                return false;
            };
            for (const Bindings &bindings : config.buttons)
                if (present(bindings))
                    return true;
            for (const Bindings &bindings : config.sticks)
                if (present(bindings))
                    return true;
            return false;
        }

        float positiveSetting(const char *name, float fallback)
        {
            if (const char *value = std::getenv(name))
            {
                char *end = nullptr;
                const float parsed = std::strtof(value, &end);
                if (end != value && *end == '\0' && std::isfinite(parsed) && parsed > 0.0f)
                    return parsed;
            }
            return fallback;
        }

        float mouseSensitivity()
        {
            static const float sensitivity = positiveSetting("PS2X_MOUSE_SENSITIVITY", 1.0f);
            return sensitivity;
        }

        float mouseVerticalSensitivity()
        {
            static const float sensitivity = positiveSetting("PS2X_MOUSE_VERTICAL_SENSITIVITY", 1.0f);
            return sensitivity;
        }

        HostVec2 mouseStick(HostVec2 desired)
        {
            const float distance = std::hypot(desired.x, desired.y);
            if (distance <= 0.0f)
                return {};
            constexpr float deadzone = 0.4f;
            const float magnitude = deadzone + (1.0f - deadzone) * std::min(distance, 1.0f);
            const float scale = magnitude / distance;
            return {desired.x * scale, desired.y * scale};
        }

        void sampleMouse()
        {
            g_mouseMoved = false;
            if (!g_mouseCameraEnabled.load(std::memory_order_relaxed))
            {
                if (g_mouseLocked)
                    hostCursorEnable();
                g_mouseLocked = false;
                g_ignoredMouseButton = -1;
                recordMouseCameraInput({}, false);
                return;
            }
            if (!hostWindowFocused() || hostKeyPressed(HostKey::Escape))
            {
                if (g_mouseLocked)
                    hostCursorEnable();
                g_mouseLocked = false;
                g_ignoredMouseButton = -1;
                recordMouseCameraInput({}, false);
                return;
            }
            if (!g_mouseLocked)
            {
                int button = -1;
                if (hostMousePressed(HostMouseButton::Left))
                    button = static_cast<int>(HostMouseButton::Left);
                else if (hostMousePressed(HostMouseButton::Right))
                    button = static_cast<int>(HostMouseButton::Right);
                else if (hostMousePressed(HostMouseButton::Middle))
                    button = static_cast<int>(HostMouseButton::Middle);
                if (button != -1)
                {
                    hostCursorDisable();
                    g_mouseLocked = true;
                    g_ignoredMouseButton = button;
                    g_skipMouseDelta = true;
                }
                recordMouseCameraInput({}, g_mouseLocked);
                return;
            }
            if (g_ignoredMouseButton != -1 && !hostMouseDown(static_cast<HostMouseButton>(g_ignoredMouseButton)))
                g_ignoredMouseButton = -1;
            if (g_skipMouseDelta)
            {
                g_skipMouseDelta = false;
                recordMouseCameraInput({}, true);
                return;
            }

            const HostVec2 delta = hostMouseDelta();
            recordMouseCameraInput(delta, true);
            if (!g_mouseStickEnabled.load(std::memory_order_relaxed))
                return;
            const float distance = std::hypot(delta.x, delta.y);
            if (distance <= 0.0f)
                return;
            const float frameTime = std::max(hostFrameTime(), 1.0f / 240.0f);
            const float scale = mouseSensitivity() / (frameTime * 900.0f);
            const HostVec2 stick = mouseStick({delta.x * scale, delta.y * scale * mouseVerticalSensitivity()});
            g_mouseRightX = stick.x;
            g_mouseRightY = stick.y;
            g_mouseMoved = true;
        }

        uint32_t rightStickInvert()
        {
            if (const char *value = std::getenv("PS2X_INVERT_RIGHT_STICK"))
            {
                const std::string_view text(value);
                uint32_t axes = 0u;
                if (text.find_first_of("xX") != std::string_view::npos || text == "1")
                    axes |= kInvertRightX;
                if (text.find_first_of("yY") != std::string_view::npos || text == "1")
                    axes |= kInvertRightY;
                return axes;
            }
            return g_invertRightDefault.load(std::memory_order_relaxed);
        }

        // Full pressure for the pressed buttons (the scripted input has no analog values).
        void applyPressure(PadInputState &state)
        {
            for (const auto &[pressure, button] : kPressureButtons)
                state.pressure[static_cast<size_t>(pressure)] = (state.buttons & button) != 0u ? 0xFFu : 0x00u;
        }

        // A stick from its four directions: radial deadzone, then PCSX2's axis scale (1.33 reaches the corners).
        std::pair<float, float> stick(const PadConfig &config, const std::array<float, StickHalfCount> &halves, size_t up, uint32_t invert)
        {
            float x = halves[up + 1u] - halves[up + 3u]; // right - left
            float y = halves[up + 2u] - halves[up];      // down - up
            const float magnitude = std::hypot(x, y);
            if (magnitude <= config.deadzone || magnitude <= 0.0f)
                return {0.0f, 0.0f};
            if (config.deadzone > 0.0f)
            {
                const float scale = (magnitude - config.deadzone) / (1.0f - config.deadzone) / magnitude;
                x *= scale;
                y *= scale;
            }
            x = std::clamp(x * config.axisScale, -1.0f, 1.0f);
            y = std::clamp(y * config.axisScale, -1.0f, 1.0f);
            return {(invert & 1u) != 0u ? -x : x, (invert & 2u) != 0u ? -y : y};
        }

        // StickZone = small: the bytes for a light push, none from 3/4 of the way on (stick() is past the game's full speed there).
        // The game (sub_00331DB0) takes a push under 55 as none and 55..105 as 0..1, times |cos| and |sin| once more; a town
        // moves from 0.1 on. So 10 % of the way becomes 0.1, 75 % becomes 1, and the direction is bent back against that.
        std::optional<std::pair<uint8_t, uint8_t>> smallZone(float x, float y)
        {
            constexpr float kRest = 0.10f, kFull = 0.75f;
            const float push = std::hypot(x, y);
            if (push >= kFull)
                return std::nullopt;
            if (push < kRest)
                return std::pair{kAxisNeutral, kAxisNeutral};
            const float cosine = std::abs(x) / push, sine = std::abs(y) / push, sum = cosine + sine;
            const float length = (0.1f + 0.9f * (push - kRest) / (kFull - kRest)) * sum;
            // From length 1 on the game takes the direction as it is, at full speed (a little before: the bytes are rounded).
            const bool light = length < 0.98f;
            const float reach = light ? 55.0f + 50.0f * length : 108.0f;
            auto toByte = [&](float value, float part) -> uint8_t
            {
                const float away = std::round(reach * (light ? std::sqrt(part / sum) : part));
                return away == 0.0f ? kAxisNeutral : static_cast<uint8_t>(128.0f + std::copysign(away, value));
            };
            return std::pair{toByte(x, cosine), toByte(y, sine)};
        }

        std::pair<uint8_t, uint8_t> leftStick(const PadConfig &config, const std::array<float, StickHalfCount> &halves)
        {
            // A Deadzone or an AxisScale of the player's own goes first.
            if (config.smallZone && config.deadzone == 0.0f && config.axisScale == 1.33f)
            {
                const float x = halves[LRight] - halves[LLeft], y = halves[LDown] - halves[LUp];
                if (const auto bytes = smallZone((config.invertL & 1u) != 0u ? -x : x, (config.invertL & 2u) != 0u ? -y : y))
                    return *bytes;
            }
            const auto [x, y] = stick(config, halves, LUp, config.invertL);
            return {axisToByte(x), axisToByte(y)};
        }

        // Player n (0-based): controls.ini [Pad<n+1>], plus the mouse as the right stick for player 1 (mouse camera).
        PadInputState readPort(uint32_t player)
        {
            PadInputState state;
            const PadConfig &config = padConfigs()[player];
            // PS2X_FAKE_PADS=<n> (tests): players 1..n count as connected, idle, without a controller behind them.
            static const uint32_t fakePads = []
            { const char *v = std::getenv("PS2X_FAKE_PADS"); return v ? static_cast<uint32_t>(std::max(std::atoi(v), 0)) : 0u; }();
            state.connected = padPresent(config) || player < fakePads;
            if (!state.connected)
                return state;

            std::array<float, kPadButtonKeys.size()> values{};
            for (size_t i = 0; i < kPadButtonKeys.size(); ++i)
            {
                values[i] = bindingsValue(config.buttons[i]);
                if (values[i] > std::max(config.buttonDeadzone, 0.2f))
                    state.buttons |= kPadButtonKeys[i].second;
            }
            for (const auto &[pressure, button] : kPressureButtons)
            {
                for (size_t i = 0; i < kPadButtonKeys.size(); ++i)
                {
                    if (kPadButtonKeys[i].second == button && (state.buttons & button) != 0u)
                        state.pressure[static_cast<size_t>(pressure)] = static_cast<uint8_t>(std::clamp(values[i], 0.0f, 1.0f) * 255.0f + 0.5f);
                }
            }

            std::array<float, StickHalfCount> halves{};
            for (size_t i = 0; i < halves.size(); ++i)
                halves[i] = bindingsValue(config.sticks[i]);
            const uint32_t invertRight = config.invertR | rightStickInvert();
            auto [rightX, rightY] = stick(config, halves, RUp, invertRight);
            if (player == 0u && g_mouseMoved && g_mouseStickEnabled.load(std::memory_order_relaxed))
            {
                rightX = (invertRight & kInvertRightX) != 0u ? -g_mouseRightX : g_mouseRightX;
                rightY = (invertRight & kInvertRightY) != 0u ? -g_mouseRightY : g_mouseRightY;
            }
            if (player == 0u && ps2x::btnicons::mode() == ps2x::btnicons::Auto)
                noteLastDevice(config, values, halves);
            std::tie(state.leftX, state.leftY) = leftStick(config, halves);
            state.rightX = axisToByte(rightX);
            state.rightY = axisToByte(rightY);
            return state;
        }

        // The motors each player's DualShock 2 was told to run (IOP thread), played on the controllers its
        // LargeMotor/SmallMotor bindings name (window thread). small: on/off, as on the pad; large: 0-255.
        std::array<std::atomic<uint16_t>, kMaxPlayers> g_motors{};

        void updateVibration()
        {
            std::array<float, ps2_host_gamepads::kMaxDevices> large{};
            std::array<float, ps2_host_gamepads::kMaxDevices> small{};
            for (uint32_t player = 0; player < kMaxPlayers; ++player)
            {
                const uint16_t motors = g_motors[player].load(std::memory_order_relaxed);
                const PadConfig &config = padConfigs()[player];
                const float largeValue = static_cast<float>(motors >> 8u) / 255.0f * config.largeMotorScale;
                const float smallValue = (motors & 0xFFu) != 0u ? config.smallMotorScale : 0.0f;
                for (int device : config.largeMotor)
                    if (device >= 0 && device < ps2_host_gamepads::kMaxDevices)
                        large[static_cast<size_t>(device)] = std::max(large[static_cast<size_t>(device)], largeValue);
                for (int device : config.smallMotor)
                    if (device >= 0 && device < ps2_host_gamepads::kMaxDevices)
                        small[static_cast<size_t>(device)] = std::max(small[static_cast<size_t>(device)], smallValue);
            }
            for (int device = 0; device < ps2_host_gamepads::kMaxDevices; ++device)
                ps2_host_gamepads::setRumble(device, large[static_cast<size_t>(device)], small[static_cast<size_t>(device)]);
        }
    }

    void setRightStickInvertDefault(uint32_t axes)
    {
        g_invertRightDefault.store(axes, std::memory_order_relaxed);
    }

    void setMouseCameraEnabled(bool enabled)
    {
        g_mouseCameraEnabled.store(enabled, std::memory_order_relaxed);
    }

    void setFieldCounter(const std::atomic<uint64_t> *counter)
    {
        g_fieldCounter.store(counter);
    }

    void sample()
    {
        if (ps2x::btnicons::mode() != ps2x::btnicons::Off && !ps2x::btnicons::g_labelsReady.load(std::memory_order_relaxed))
            publishKeyLabels(padConfigs()[0]);
        ps2_host_gamepads::update();
        updateVibration();
        sampleMouse();
        {
            const std::atomic<uint64_t> *counter = g_fieldCounter.load();
            ps2x::ff::update(fastForwardInput(), counter ? counter->load(std::memory_order_relaxed) : 0u);
        }
        // Only the players that have a (port, slot): 2 without a multitap, 5 with one, 8 with two.
        const uint32_t taps = multitapPorts();
        const uint32_t players = 2u + ((taps & 1u) ? 3u : 0u) + ((taps & 2u) ? 3u : 0u);
        std::array<PadInputState, kMaxPlayers> state{};
        const bool blocked = g_blocked.load(std::memory_order_relaxed);
        for (uint32_t player = 0; player < players; ++player)
        {
            state[player] = readPort(player);
            if (player == 0u)
                g_hostButtons = state[player].buttons;
            if (blocked)
            {
                PadInputState idle;
                idle.connected = state[player].connected;
                state[player] = idle;
            }
        }
        std::lock_guard<std::mutex> lock(g_mutex);
        g_state = state;
    }

    void setMouseStickEnabled(bool enabled)
    {
        g_mouseStickEnabled.store(enabled, std::memory_order_relaxed);
    }

    MouseCameraInput consumeMouseCameraInput()
    {
        MouseCameraInput input;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            input = g_mouseCameraInput;
            g_mouseCameraInput.x = 0.0f;
            g_mouseCameraInput.y = 0.0f;
            if (std::chrono::steady_clock::now() - g_mouseInputStart > std::chrono::milliseconds(100))
            {
                input.x = 0.0f;
                input.y = 0.0f;
            }
        }
        const uint32_t invert = rightStickInvert();
        input.x *= mouseSensitivity() * ((invert & kInvertRightX) != 0u ? -1.0f : 1.0f);
        input.y *= mouseSensitivity() * mouseVerticalSensitivity() * ((invert & kInvertRightY) != 0u ? -1.0f : 1.0f);
        return input;
    }

    void releaseMouse()
    {
        if (g_mouseLocked)
            hostCursorEnable();
        g_mouseLocked = false;
        g_ignoredMouseButton = -1;
        g_mouseMoved = false;
        recordMouseCameraInput({}, false);
    }

    void setBlocked(bool blocked)
    {
        g_blocked.store(blocked, std::memory_order_relaxed);
        if (blocked)
            ps2x::ff::cancelToggle();
    }

    void setButtonSource(ButtonSource source)
    {
        g_buttonSource.store(source);
    }

    void setButtonFilter(ButtonFilter filter)
    {
        g_buttonFilter.store(filter);
    }

    void setVibration(uint32_t port, uint32_t slot, uint8_t smallMotor, uint8_t largeMotor)
    {
        const int player = playerFor(port, slot);
        if (player < 0)
            return;
        const uint16_t motors = static_cast<uint16_t>((largeMotor << 8u) | (smallMotor != 0u ? 1u : 0u));
        const uint16_t previous = g_motors[static_cast<size_t>(player)].exchange(motors, std::memory_order_relaxed);
        static const bool log = [] { const char *v = std::getenv("PS2X_LOG_VIBRATION"); return v && *v && *v != '0'; }();
        if (log && previous != motors)
            std::cerr << "[input] player " << player + 1 << " vibration: small " << unsigned(smallMotor) << " large "
                      << unsigned(largeMotor) << std::endl;
    }

    std::vector<std::pair<std::string, std::string>> defaultPadSettings(uint32_t pad)
    {
        std::vector<std::pair<std::string, std::string>> settings{
            {"Type", "DualShock2"},
            {"InvertL", "0"},
            {"InvertR", "0"},
            {"Deadzone", "0"},
            {"AxisScale", "1.33"},
            {"ButtonDeadzone", "0"},
            {"LargeMotorScale", "1"},
            {"SmallMotorScale", "1"},
        };
        const std::string sdl = "SDL-" + std::to_string(pad) + "/";
        // Player 1 also has the keyboard: face buttons on the arrow keys, left stick on WASD (2026-10-12 defaults).
        const bool keyboard = pad == 0u;
        auto add = [&](const char *key, const char *keyboardBinding, const char *padElement)
        {
            if (keyboard && keyboardBinding)
                settings.emplace_back(key, keyboardBinding);
            settings.emplace_back(key, sdl + padElement);
        };
        add("Up", nullptr, "DPadUp");
        add("Right", nullptr, "DPadRight");
        add("Down", nullptr, "DPadDown");
        add("Left", nullptr, "DPadLeft");
        add("Triangle", "Keyboard/Up", "FaceNorth");
        add("Circle", "Keyboard/Right", "FaceEast");
        add("Cross", "Keyboard/Down", "FaceSouth");
        add("Square", "Keyboard/Left", "FaceWest");
        add("Select", "Keyboard/Tab", "Back");
        add("Start", "Keyboard/Return", "Start");
        add("L1", "Keyboard/Q", "LeftShoulder");
        add("L2", "Keyboard/1", "+LeftTrigger");
        add("R1", "Keyboard/E", "RightShoulder");
        add("R2", "Keyboard/3", "+RightTrigger");
        add("L3", "Keyboard/F", "LeftStick");
        add("R3", "Keyboard/G", "RightStick");
        add("LUp", "Keyboard/W", "-LeftY");
        add("LRight", "Keyboard/D", "+LeftX");
        add("LDown", "Keyboard/S", "+LeftY");
        add("LLeft", "Keyboard/A", "-LeftX");
        add("RUp", nullptr, "-RightY");
        add("RRight", nullptr, "+RightX");
        add("RDown", nullptr, "+RightY");
        add("RLeft", nullptr, "-RightX");
        settings.emplace_back("LargeMotor", sdl + "LargeMotor");
        settings.emplace_back("SmallMotor", sdl + "SmallMotor");
        return settings;
    }

    uint16_t hostButtons() { return g_hostButtons; }

    void setPlayerOneSettings(const std::vector<std::pair<std::string, std::string>> &settings)
    {
        PadConfig config;
        for (const auto &[key, value] : settings)
            applyPadSetting(config, 0u, key, value);
        padConfigs()[0] = std::move(config);
        g_bindingsChanged = true;
        g_fastForward.reset();
        ps2x::ff::cancelToggle();
        if (ps2x::btnicons::g_labelsReady.load(std::memory_order_relaxed))
        {
            publishKeyLabels(padConfigs()[0]);
            ps2x::btnicons::g_labelEpoch.fetch_add(1u, std::memory_order_release);
        }
    }

    std::vector<std::string> heldKeys()
    {
        std::vector<std::string> held;
        const auto add = [&](std::string_view name)
        {
            const auto code = keyCode(name);
            // Also a tap that went down and up between two frames.
            if (code && (hostKeyDown(static_cast<HostKey>(*code)) || hostKeyPressed(static_cast<HostKey>(*code))))
                held.emplace_back(name);
        };
        for (std::string_view name : kBindableKeys)
            add(name);
        for (char ch = 'A'; ch <= 'Z'; ++ch)
            add(std::string(1u, ch));
        for (char ch = '0'; ch <= '9'; ++ch)
        {
            add(std::string(1u, ch));
            add(std::string("Keypad+") + ch);
        }
        for (int number = 1; number <= 12; ++number)
            add("F" + std::to_string(number));
        return held;
    }

    std::vector<std::string> heldPadElements(int device)
    {
        std::vector<std::string> held;
        for (int i = 0; i < ps2_host_gamepads::ButtonCount; ++i)
            if (ps2_host_gamepads::button(device, static_cast<ps2_host_gamepads::Button>(i)))
                held.emplace_back(kSdlButtonNames[static_cast<size_t>(i)]);
        for (int i = 0; i < ps2_host_gamepads::AxisCount; ++i)
        {
            const bool trigger = i == ps2_host_gamepads::LeftTrigger || i == ps2_host_gamepads::RightTrigger;
            const float value = ps2_host_gamepads::axis(device, static_cast<ps2_host_gamepads::Axis>(i));
            if (std::abs(value) > (trigger ? 0.5f : 0.55f) && (!trigger || value > 0.0f))
                held.push_back((value < 0.0f ? "-" : "+") + std::string(kSdlAxisNames[static_cast<size_t>(i)]));
        }
        return held;
    }

    std::vector<ConnectedPad> connectedPads()
    {
        std::vector<ConnectedPad> pads;
        for (const ps2_host_gamepads::DeviceInfo &info : ps2_host_gamepads::devices())
            if (info.device <= 7) // the numbers toa.ini takes
                pads.push_back({info.device, info.name});
        return pads;
    }

    bool windowFocused() { return hostWindowFocused(); }

    std::string fastForwardKeyName() { return fastForwardKeySetting(); }

    void panelClosed()
    {
        g_heldAtClose.clear();
        if (!std::exchange(g_bindingsChanged, false))
            return;
        const auto add = [](const Bindings &bindings)
        {
            for (const Chord &chord : bindings)
                for (const Element &element : chord)
                    if ((element.source == Source::Keyboard || element.source == Source::Pointer) && elementValue(element) > 0.0f)
                        g_heldAtClose.push_back(element);
        };
        std::for_each(padConfigs()[0].buttons.begin(), padConfigs()[0].buttons.end(), add);
        std::for_each(padConfigs()[0].sticks.begin(), padConfigs()[0].sticks.end(), add);
    }

    bool closeKeysHeld()
    {
        std::erase_if(g_heldAtClose, [](const Element &element) { return elementValue(element) <= 0.0f; });
        return !g_heldAtClose.empty();
    }

    uint16_t scriptedButtons()
    {
        // Evaluated from the script's own clock (not the game's last pad read: the game reads no pad while the settings
        // panel holds it). The pad fifo's presses are left out.
        const std::vector<ScriptStep> &script = playerOneScript();
        const int64_t originNs = g_scriptOriginNs.load(std::memory_order_acquire);
        if (script.empty() || originNs == 0)
            return 0u;
        const std::atomic<uint64_t> *counter = g_fieldCounter.load();
        ScriptedInput input;
        applyScript(script, static_cast<double>(steadyNs() - originNs) / 1e9, counter ? counter->load() : 0u, input);
        return input.buttons;
    }

    ps2x::iop::PadInputState padState(uint32_t port, uint32_t slot)
    {
        const int player = playerFor(port, slot);
        if (player < 0)
            return {};
        PadInputState state;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            state = g_state[static_cast<size_t>(player)];
        }
        // A test that drives the game with PS2X_PAD_SCRIPT counts the polls where the host's own devices press
        // something (a button, or a stick past a third of its travel), so a run touched by hand can be left out.
        static const bool scriptRun = [] { const char *v = std::getenv("PS2X_PAD_SCRIPT"); return v && *v; }();
        if (scriptRun && player == 0)
        {
            const auto far = [](uint8_t v) { return v < 0x80u - 0x2Au || v > 0x80u + 0x2Au; };
            if (state.buttons != 0u || far(state.leftX) || far(state.leftY) || far(state.rightX) || far(state.rightY))
            {
                static std::atomic<uint64_t> foreign{0};
                const uint64_t n = foreign.fetch_add(1u, std::memory_order_relaxed) + 1u;
                if (n == 1u || n % 600u == 0u)
                    std::fprintf(stderr, "[input] foreign pad input (not the pad script): %llu poll(s)\n", static_cast<unsigned long long>(n));
            }
        }
        if (padFifoMode())
        {
            // The host's keyboard, mouse and gamepads press nothing; the pads stay plugged in as the host has them.
            const bool connected = state.connected;
            state = PadInputState{};
            state.connected = connected;
        }
        {
            const std::atomic<uint64_t> *counter = g_fieldCounter.load();
            const uint64_t tick = counter ? counter->load() : 0u;
            const ScriptedInput scripted = player == 0 ? scriptedInput(tick) : playerScriptedInput(static_cast<uint32_t>(player), tick);
            if (scripted.active)
            {
                state.connected = true;
                state.buttons |= scripted.buttons;
                if (scripted.axes[0] != 0x80u)
                    state.leftX = scripted.axes[0];
                if (scripted.axes[1] != 0x80u)
                    state.leftY = scripted.axes[1];
                if (scripted.axes[2] != 0x80u)
                    state.rightX = scripted.axes[2];
                if (scripted.axes[3] != 0x80u)
                    state.rightY = scripted.axes[3];
                applyPressure(state);
            }
            const ButtonSource source = g_buttonSource.load(std::memory_order_relaxed);
            if (player == 0 && source && !g_blocked.load(std::memory_order_relaxed))
            {
                if (const uint16_t buttons = source(tick); buttons != 0u)
                {
                    state.connected = true;
                    state.buttons |= buttons;
                    applyPressure(state);
                }
            }
            const ButtonFilter filter = g_buttonFilter.load(std::memory_order_relaxed);
            if (player == 0 && filter)
            {
                if (const uint16_t buttons = filter(state.buttons); buttons != state.buttons)
                {
                    if (buttons & ~state.buttons)
                        state.connected = true;
                    state.buttons = buttons;
                    applyPressure(state);
                }
            }
        }
        return state;
    }
}
