#include "config.h"
#include "../runtime/ps2xRuntime/include/runtime/ps2_ff_pad.h"
#include "../runtime/ps2xRuntime/include/runtime/ps2_widescreen.h"
#include "update.h"

#include "number.h"
#include "util.h"
#include "../src/cheats_list.h" // the [Cheats] lists, shared with toa.exe

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>

namespace toa::config
{
    namespace
    {
        std::string lower(std::string_view text)
        {
            std::string out(text);
            for (char &ch : out)
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            return out;
        }

        std::string_view trim(std::string_view text)
        {
            while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r'))
                text.remove_prefix(1u);
            while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r'))
                text.remove_suffix(1u);
            return text;
        }

        bool oneOf(std::string_view value, std::initializer_list<std::string_view> allowed)
        {
            return std::find(allowed.begin(), allowed.end(), value) != allowed.end();
        }

        bool numberIn(std::string_view value, double low, double high)
        {
            if (value.empty() || value.size() > 8u)
                return false;
            for (const char ch : value)
                if (!std::isdigit(static_cast<unsigned char>(ch)) && ch != '.')
                    return false;
            const std::optional<double> number = parseNumber(value);
            return number && std::isfinite(*number) && *number >= low && *number <= high;
        }

        // Keyboard names of runtime/ps2xRuntime/src/lib/ps2_host_input.cpp (keyCode), lower case.
        bool knownKey(std::string_view name)
        {
            const std::string key = lower(name);
            if (key.size() == 1u && ((key[0] >= 'a' && key[0] <= 'z') || (key[0] >= '0' && key[0] <= '9')))
                return true;
            if (key.size() >= 2u && key.size() <= 3u && key[0] == 'f')
            {
                const int number = std::atoi(key.c_str() + 1);
                return std::isdigit(static_cast<unsigned char>(key[1])) && number >= 1 && number <= 12 &&
                       std::to_string(number) == key.substr(1);
            }
            if (key.size() == 8u && key.rfind("keypad+", 0) == 0 && key[7] >= '0' && key[7] <= '9')
                return true;
            static constexpr std::array<std::string_view, 43> names{
                "escape", "tab", "backspace", "return", "enter", "insert", "delete", "pause", "home", "end", "left",
                "up", "right", "down", "pageup", "pagedown", "shift", "control", "alt", "capslock", "space", "comma",
                "minus", "period", "slash", "semicolon", "equal", "bracketleft", "backslash", "bracketright",
                "apostrophe", "quoteleft", "leftshift", "rightshift", "leftcontrol", "rightcontrol", "leftalt",
                "rightalt", "numlock", "scrolllock", "print", "menu", "keypad+enter"};
            return std::find(names.begin(), names.end(), key) != names.end();
        }

        // SDL element names as PCSX2 writes them (ps2_host_input.cpp kSdlButtonNames / kSdlAxisNames).
        bool knownPadElement(std::string_view name)
        {
            static constexpr std::array<std::string_view, 6> axes{"LeftX", "LeftY", "RightX", "RightY",
                                                                  "LeftTrigger", "RightTrigger"};
            const auto in = [&](const auto &list) // in any case, as the game takes them
            { return std::any_of(list.begin(), list.end(), [&](std::string_view known) { return lower(known) == lower(name); }); };
            if (in(ps2x::ff::kSdlButtonNames))
                return true;
            if (!name.empty() && (name.front() == '+' || name.front() == '-'))
                name.remove_prefix(1u);
            return in(axes);
        }

        // "<source>/<element>": Keyboard/W, SDL-0/FaceSouth, SDL-1/-LeftY, Pointer-0/LeftButton.
        bool validElement(std::string_view text)
        {
            text = trim(text);
            const size_t slash = text.find('/');
            if (slash == std::string_view::npos || slash + 1u >= text.size())
                return false;
            const std::string source = lower(text.substr(0, slash));
            const std::string_view element = text.substr(slash + 1u);
            const auto device = [&](std::string_view prefix)
            {
                return source.size() == prefix.size() + 1u && std::string_view(source).substr(0, prefix.size()) == prefix &&
                       source.back() >= '0' && source.back() <= '7';
            };
            if (device("sdl-"))
                return knownPadElement(element);
            if (source == "keyboard")
                return knownKey(element);
            if (device("pointer-"))
                return element.size() <= 24u && std::all_of(element.begin(), element.end(), [](char ch)
                                                             { return std::isalnum(static_cast<unsigned char>(ch)) || ch == '+' || ch == '-'; });
            return false;
        }

        bool validUtf8Text(std::string_view value, size_t limit)
        {
            if (value.size() > limit)
                return false;
            for (const char ch : value)
                if (static_cast<unsigned char>(ch) < 0x20u || ch == '"')
                    return false;
            return validUtf8(value);
        }

        // An absolute Windows path: "X:\..." or "\\server\share\..."; on POSIX one that starts with "/".
        bool validIsoPath(std::string_view value)
        {
            if (!validUtf8Text(value, 1024u) || value.size() < 4u)
                return false;
#ifdef _WIN32
            const bool drive = std::isalpha(static_cast<unsigned char>(value[0])) && value[1] == ':' && value[2] == '\\';
            const bool unc = value[0] == '\\' && value[1] == '\\' && value[2] != '\\';
            return drive || unc;
#else
            return value[0] == '/';
#endif
        }

        const std::vector<std::pair<std::string, std::string>> kPadExtras{
            {"Type", "DualShock2"},  {"InvertL", "0"},         {"InvertR", "0"},
            {"Deadzone", "0"},       {"AxisScale", "1.33"},    {"ButtonDeadzone", "0"},
            {"LargeMotorScale", "1"}, {"SmallMotorScale", "1"}, {"LargeMotor", "SDL-0/LargeMotor"},
            {"SmallMotor", "SDL-0/SmallMotor"}};

        bool validPadSetting(std::string_view key, std::string_view value)
        {
            const auto &buttons = padButtons();
            if (std::find(buttons.begin(), buttons.end(), key) != buttons.end())
                return validBinding(value);
            if (key == "Type")
                return oneOf(value, {"DualShock2", "None"});
            if (key == "InvertL" || key == "InvertR")
                return oneOf(value, {"0", "1", "2", "3"});
            if (key == "Deadzone" || key == "ButtonDeadzone")
                return numberIn(value, 0.0, 1.0);
            if (key == "AxisScale")
                return numberIn(value, 0.0, 3.0);
            if (key == "LargeMotorScale" || key == "SmallMotorScale")
                return numberIn(value, 0.0, 2.0);
            if (key == "LargeMotor" || key == "SmallMotor")
            {
                const std::string motor = std::string("/") + std::string(key);
                return value.empty() || (value.size() == 5u + motor.size() && value.substr(0, 4) == "SDL-" &&
                                         value[4] >= '0' && value[4] <= '7' && value.substr(5) == motor);
            }
            return false;
        }
    }

    const std::vector<Setting> &settings()
    {
        static const std::vector<Setting> list{
            {"Game", "Iso", ""},
            {"Game", "FastLoad", "1"}, // on by default since 2026-11-14 (no row in the page: toa.ini still takes a hand-written 0)
            {"Game", "SkipIntro", "0"}, // 1: skip the boot logos, and the opening movie when the card holds a save
            {"Game", "Autosave", "on"},       // on | off: a game save into slot 50 after map changes (toa.exe: TOA_AUTOSAVE). No row in the page: toa.ini takes a hand-written off
            {"Game", "AutosaveIcon", "1"}, // 0: no save icon while the game autosaves, which goes on (toa.exe: TOA_AUTOSAVE_ICON)
            {"Game", "BattleSubs", "1"}, // subtitles for the battle voices: 0 off, 1 Mystic Artes and victory, 2 all (toa.exe: PS2X_BATTLE_SUBS)
            {"Game", "NewGamePlusGrade", "10000"}, // Grade the New Game+ shop shows (0-9999999). No row in the page
            {"Game", "ExtraArtes", "0"}, // 1: a second page of artes and shortcuts (toa.exe: PS2X_EXTRA_ARTES; on only when "1")
            {"Game", "AutoText", "1"}, // dialogue goes on by itself (toa.exe: TOA_AUTO_TEXT); in the game's Config page only, no launcher row
            {"Game", "Encounters", "1"}, // 0: enemies on the map start no battle (toa.exe: TOA_ENCOUNTERS); in the game's Config page only, no launcher row
            {"Game", "SmallMap", "1"}, // 0: no small map in towns and dungeons (toa.exe: PS2X_SMALL_MAP); in the game's Config, no launcher row
            {"Game", "BattleRetry", "1"}, // 0: a lost battle goes to the disc's Game Over (toa.exe: PS2X_BATTLE_RETRY); no launcher row
            {"Game", "L2Switch", "0"}, // L2 + D-pad changes the character in battle (toa.exe: PS2X_L2_SWITCH): 1 previous / next, 2 one direction per character
            {"Game", "StickZone", "original"}, // original | small: how far the left stick goes before the game takes it (toa.exe: PS2X_STICK_ZONE). Not in [Pad1]: one line there would unbind every button
            {"Game", "Field60", "1"}, // towns, dungeons and the world map at 60 game ticks (toa.exe: PS2X_FIELD_60=2): on by default, only 0 turns it off
            {"Game", "SideQuestMarkers", "missable"}, // off | missable | all: side-quest toasts and the panel's Side quests tab (toa.exe: PS2X_SIDEQUEST_MARKERS; no launcher row)
            {"Game", "StoryMarker", "on"},            // on | off: the star on the world map where the main quest goes on (toa.exe: PS2X_STORY_MARKER; no launcher row)
            {"Game", "SaveFormat", "toasave"}, // toasave (default since 2026-11-17): one file per save in savedata/SLUS-21386 (+ json); card: memcards/Mcd001.ps2. No row in the page: toa.ini still takes a hand-written card
            {"Display", "Scale", "auto"}, // auto = from the monitor (default since disp-auto); an explicit 1-8 in toa.ini stays
            {"Display", "FrameRate", "auto"}, // default auto since 0.5.0: 60 | 120 (in-between frames on any monitor) | auto (from the monitor: 60 / 120 / 144 / 240)
            {"Display", "Aspect", "4:3"},
            {"Display", "Widescreen", "off"}, // off | 16:10 | 16:9 | 21:9 | 43:18 (3440x1440) | 32:9: wider view to the sides (toa.exe: PS2X_WIDESCREEN; the game sets the present ratio to it)
            {"Display", "Vsync", "2"},
            {"Display", "FXAA", "1"},
            {"Display", "Anisotropy", "0"},
            {"Display", "NativeAnisotropy", "0"},  // the Native (Vulkan) renderer's own anisotropic filter, off by default (its edge smoothing is always on; Display.FXAA is PCSX2 GS's)
            {"Display", "NativeHdText", "0"},       // Native (Vulkan): sharp text edges, off by default
            {"Display", "NativeTexFilter", "off"},  // Native (Vulkan): off | cubic (bicubic magnification), off by default
            {"Display", "NativeTexUpscale", "off"}, // Native (Vulkan): off | xbrz2 | hybrid2 (textures scaled 2x) | esrgan (almost every texture, by a network; the launcher bakes them ahead), off by default
            {"Display", "PrebakeBackground", "1"},   // esrgan, Windows: the bake goes on after the launcher closes (toa.exe --prebake-textures --background, a tray icon)
            {"Display", "NativeTexCacheMB", "auto"}, // esrgan: the texture cache's size cap in MB (toa.exe sets PS2X_NATIVE_TEX_CACHE_MB from it; the environment wins); auto: by Scale and the drive's room (src/tex_cache_size.h)
            {"Display", "PrebakeWhilePlaying", "1"}, // esrgan: the game bakes missing textures with spare GPU time (toa.exe: on unless "0")
            {"Display", "NativeHdIcons", "1"},      // Native (Vulkan): button icons from the port's own HD art above 1x; on by default (btn-hd-1130; toa.exe: on unless "0")
            {"Display", "NativePresentSharp", "1"}, // Native (Vulkan): the window present shrinks the picture with Lanczos-3; on by default (sharp-default-1128, macOS too; toa.exe: on unless "0")
            {"Display", "TexturePack", "1"},        // PCSX2 GS: HD texture packs from textures/SLUS-21386/replacements; on by default (toa.exe sets PS2X_PCSX2_TEXTURES from it; the environment wins)
            {"Display", "TexturePrecache", "0"},    // PCSX2 GS: load the whole pack at start (PS2X_PCSX2_TEXTURE_PRECACHE)
            {"Display", "TextureDump", "0"},        // PCSX2 GS: write each texture to textures/SLUS-21386/dumps, for pack makers (PS2X_PCSX2_TEXTURE_DUMP)
            {"Display", "FpsCounter", "0"},
            {"Display", "Renderer", "native-vk"}, // the default (renderer-default-1128); pcsx2 / builtin only when toa.ini says so
            {"Display", "Fullscreen", "0"}, // old key: still read by toa.exe as borderless when Mode is absent; the page writes Mode
            {"Display", "Mode", "windowed"},
            {"Audio", "Mute", "0"},
            // HD audio (the page's "Audio quality"): HD = Interp=sinc16 + AdxResample=sinc, Original = gauss + off.
            {"Audio", "Interp", "sinc16"},
            {"Audio", "AdxResample", "sinc"},
            // Volume per class, 0-100 (toa: PS2X_AUDIO_VOL_*; audio-vol-1214). 100 = the sound as without the setting.
            {"Audio", "MusicVolume", "100"},
            {"Audio", "EffectsVolume", "100"},
            {"Audio", "VoiceVolume", "100"},
            {"Audio", "MovieVolume", "100"},
            {"Input", "FastForwardMode", "hold"},
            {"Input", "FastForwardKey", "Backspace"},
            {"Input", "FastForwardPad", ""},
            {"Input", "MouseCamera", "0"}, // the mouse turns the world map's camera (toa: PS2X_MOUSE_CAMERA, PS2X_MOUSE_SPEED)
            {"Input", "MouseSpeed", "50"},
            {"Input", "ButtonIcons", "playstation"}, // button icons: playstation (the game's own) | auto (last device used) | xbox | keyboard
            {"Cheats", "Builtin", ""}, // ids of cheats/builtin.pnach, comma separated (src/cheats.cpp; cheats-1211)
            {"Cheats", "Files", ""}, TOA_CHEATS_JP_KEYS // the player's .pnach files in <data folder>/cheats, ';' separated
            {"Cheats", "ExpMultiplier", "1"}, // 1 | 2 | 4 | 8 | 16: battle rewards times N (src/mult_cheats.h)
            {"Cheats", "GaldMultiplier", "1"},
            {"Cheats", "ArteUsageMultiplier", "1"},
            {"Cheats", "ExpMultiplierJP", "1"},
            {"Cheats", "GaldMultiplierJP", "1"},
            {"Cheats", "ArteUsageMultiplierJP", "1"},
            {"Cheats", "NoEncounters", "0"}, // old: now [Game] Encounters, which toa.exe sets from it once
            {"Cheats", "NoEncountersJP", "0"},
            {"Launcher", "Theme", "system"},
            {"Launcher", "Resume", "0"},
            {"Launcher", "State", "quick.state"},
            {"Launcher", "FastLoadDefaultOn", "0"}, // 1: the one-time FastLoad=0 -> 1 migration ran (launcher.cpp)
            {"Launcher", "CheckUpdates", "1"},      // 1: ask GitHub for a newer release when the launcher opens (update.h)
            {"Launcher", "SkipUpdate", ""},         // a release tag the player chose to skip (the pop-up's "Skip this version")
            {"Launcher", "PrebakePaused", "0"},     // 1: the player paused the AI texture bake (launcher.cpp); it stays paused
        };
        return list;
    }

    const std::vector<std::string> &padButtons()
    {
        static const std::vector<std::string> keys{"Up",     "Right",  "Down",  "Left",  "Triangle", "Circle",
                                                   "Cross",  "Square", "Select", "Start", "L1",       "L2",
                                                   "R1",     "R2",     "L3",    "R3",    "LUp",      "LRight",
                                                   "LDown",  "LLeft",  "RUp",   "RRight", "RDown",   "RLeft"};
        return keys;
    }

    const std::vector<std::pair<std::string, std::string>> &padDefaults()
    {
        static const std::vector<std::pair<std::string, std::string>> defaults = []
        {
            // runtime/ps2xRuntime/src/lib/ps2_host_input.cpp defaultPadSettings(0): the keyboard and SDL pad 0.
            std::vector<std::pair<std::string, std::string>> list{
                {"Up", "SDL-0/DPadUp"},
                {"Right", "SDL-0/DPadRight"},
                {"Down", "SDL-0/DPadDown"},
                {"Left", "SDL-0/DPadLeft"},
                {"Triangle", "Keyboard/Up;SDL-0/FaceNorth"},
                {"Circle", "Keyboard/Right;SDL-0/FaceEast"},
                {"Cross", "Keyboard/Down;SDL-0/FaceSouth"},
                {"Square", "Keyboard/Left;SDL-0/FaceWest"},
                {"Select", "Keyboard/Tab;SDL-0/Back"},
                {"Start", "Keyboard/Return;SDL-0/Start"},
                {"L1", "Keyboard/Q;SDL-0/LeftShoulder"},
                {"L2", "Keyboard/1;SDL-0/+LeftTrigger"},
                {"R1", "Keyboard/E;SDL-0/RightShoulder"},
                {"R2", "Keyboard/3;SDL-0/+RightTrigger"},
                {"L3", "Keyboard/F;SDL-0/LeftStick"},
                {"R3", "Keyboard/G;SDL-0/RightStick"},
                {"LUp", "Keyboard/W;SDL-0/-LeftY"},
                {"LRight", "Keyboard/D;SDL-0/+LeftX"},
                {"LDown", "Keyboard/S;SDL-0/+LeftY"},
                {"LLeft", "Keyboard/A;SDL-0/-LeftX"},
                {"RUp", "SDL-0/-RightY"},
                {"RRight", "SDL-0/+RightX"},
                {"RDown", "SDL-0/+RightY"},
                {"RLeft", "SDL-0/-RightX"},
            };
            list.insert(list.end(), kPadExtras.begin(), kPadExtras.end());
            return list;
        }();
        return defaults;
    }

    bool validBinding(std::string_view value)
    {
        if (value.size() > 512u)
            return false;
        value = trim(value);
        if (value.empty())
            return true;
        size_t start = 0;
        while (start <= value.size())
        {
            const size_t end = std::min(value.find(';', start), value.size());
            std::string_view binding = trim(value.substr(start, end - start));
            if (binding.empty())
                return false;
            size_t part = 0;
            while (part <= binding.size())
            {
                const size_t amp = std::min(binding.find('&', part), binding.size());
                if (!validElement(binding.substr(part, amp - part)))
                    return false;
                part = amp + 1u;
            }
            start = end + 1u;
        }
        return true;
    }

    bool validStateName(std::string_view name)
    {
        if (name.size() < 7u || name.size() > 64u || name.front() == '.' || name.substr(name.size() - 6u) != ".state")
            return false;
        return std::all_of(name.begin(), name.end(), [](char ch)
                           { return std::isalnum(static_cast<unsigned char>(ch)) || ch == '_' || ch == '-' || ch == '.' || ch == ' '; });
    }

    bool validSetting(std::string_view section, std::string_view key, std::string_view value)
    {
        if (section == "Pad1")
            return validPadSetting(key, value);
        if (section == "Game" && key == "Iso")
            return value.empty() || validIsoPath(value);
        if (section == "Game" && (key == "FastLoad" || key == "SkipIntro" || key == "ExtraArtes" || key == "Field60" || key == "AutosaveIcon" || key == "AutoText" ||
                                  key == "Encounters" || key == "BattleRetry" || key == "SmallMap"))
            return oneOf(value, {"0", "1"});
        if (section == "Game" && key == "L2Switch")
            return oneOf(value, {"0", "1", "2"});
        if (section == "Game" && key == "StickZone")
            return oneOf(value, {"original", "small"});
        if (section == "Game" && key == "SideQuestMarkers")
            return oneOf(value, {"off", "missable", "all"});
        if (section == "Game" && key == "SaveFormat")
            return oneOf(value, {"card", "toasave"});
        if (section == "Game" && key == "BattleSubs")
            return oneOf(value, {"0", "1", "2"});
        if (section == "Game" && (key == "Autosave" || key == "StoryMarker"))
            return oneOf(value, {"on", "off"});
        if (section == "Game" && key == "NewGamePlusGrade")
            return !value.empty() && value.size() <= 7u &&
                   std::all_of(value.begin(), value.end(), [](char ch) { return ch >= '0' && ch <= '9'; });
        if (section == "Display")
        {
            if (key == "Scale")
                return oneOf(value, {"auto", "1", "2", "3", "4", "5", "6", "7", "8"}); // auto: from the monitor (src/display_auto.h)
            if (key == "FrameRate")
                return oneOf(value, {"60", "120", "auto"});
            if (key == "Aspect")
                return oneOf(value, {"4:3", "16:9", "stretch"});
            if (key == "Widescreen")
                return value == "off" || ps2_widescreen::ratio(value) > 0.0f;
            if (key == "Vsync")
                return oneOf(value, {"0", "1", "2"});
            if (key == "Anisotropy" || key == "NativeAnisotropy")
                return oneOf(value, {"0", "2", "4", "8", "16"});
            if (key == "NativeTexFilter")
                return oneOf(value, {"off", "cubic"});
            if (key == "NativeTexUpscale")
                return oneOf(value, {"off", "xbrz2", "hybrid2", "esrgan"});
            if (key == "NativeTexCacheMB") // auto, or a whole number of MB, 1024..65536 (the page offers whole GB, 1..64)
            {
                if (value == "auto")
                    return true;
                if (value.empty() || value.size() > 5 || value[0] == '0' || value.find_first_not_of("0123456789") != std::string::npos)
                    return false;
                const int mb = std::stoi(std::string(value));
                return mb >= 1024 && mb <= 65536;
            }
            if (key == "Renderer")
                return oneOf(value, {"pcsx2", "native-vk", "builtin"});
            if (key == "Mode")
                return oneOf(value, {"windowed", "borderless", "exclusive"});
            if (key == "FXAA" || key == "NativeHdText" || key == "NativeHdIcons" || key == "NativePresentSharp" || key == "FpsCounter" || key == "Fullscreen" ||
                key == "PrebakeBackground" || key == "PrebakeWhilePlaying" || key == "TexturePack" || key == "TexturePrecache" || key == "TextureDump")
                return oneOf(value, {"0", "1"});
            return false;
        }
        if (section == "Audio" && key == "Mute")
            return oneOf(value, {"0", "1"});
        if (section == "Audio" && (key == "MusicVolume" || key == "EffectsVolume" || key == "VoiceVolume" || key == "MovieVolume"))
        {
            // a whole number 0..100 without leading zeros (what toa.exe takes; the page moves in steps of 5)
            if (value.empty() || value.size() > 3 || (value.size() > 1 && value[0] == '0') ||
                value.find_first_not_of("0123456789") != std::string::npos)
                return false;
            return std::stoi(std::string(value)) <= 100;
        }
        // Every value toa.exe takes (snd_engine.cpp, adx_hd_upsampler.h), so a hand-written one is kept, not rejected.
        if (section == "Audio" && key == "Interp")
            return oneOf(value, {"gauss", "hermite", "sinc", "sinc8", "sinc16"});
        if (section == "Audio" && key == "AdxResample")
            return oneOf(value, {"sinc", "off", "linear"});
        if (section == "Cheats" && (key == "Builtin" || key == "Files" TOA_CHEATS_JP_KEY_OK(key)))
            return cheats::validCheatsValue(std::string(value)); // entries are checked one by one (src/cheats.cpp, the page)
        if (section == "Cheats" && (key == "ExpMultiplier" || key == "GaldMultiplier" || key == "ArteUsageMultiplier" ||
                                    key == "ExpMultiplierJP" || key == "GaldMultiplierJP" || key == "ArteUsageMultiplierJP"))
            return cheats::validMultiplier(std::string(value));
        if (section == "Cheats" && (key == "NoEncounters" || key == "NoEncountersJP"))
            return oneOf(value, {"0", "1"});
        if (section == "Input" && key == "FastForwardMode")
            return oneOf(lower(value), {"hold", "toggle"});
        if (section == "Input" && key == "FastForwardKey")
            return value.empty() || lower(value) == "none" || knownKey(value);
        if (section == "Input" && key == "FastForwardPad")
            return value.empty() || ps2x::ff::parsePad(trim(value)).has_value();
        if (section == "Input" && key == "MouseCamera")
            return oneOf(value, {"0", "1"});
        if (section == "Input" && key == "MouseSpeed") // 5..100 (ps2_input_options.h)
            return value == "100" || (!value.empty() && value.size() <= 2u && value[0] != '0' && value.find_first_not_of("0123456789") == std::string::npos &&
                                      (value.size() == 2u || value[0] >= '5'));
        if (section == "Input" && key == "ButtonIcons")
            return oneOf(value, {"playstation", "auto", "xbox", "keyboard"});
        if (section == "Launcher")
        {
            if (key == "Theme")
                return oneOf(value, {"system", "light", "dark", "abyss", "score"});
            if (key == "Resume" || key == "FastLoadDefaultOn" || key == "CheckUpdates" || key == "PrebakePaused")
                return oneOf(value, {"0", "1"});
            if (key == "State")
                return validStateName(value);
            if (key == "SkipUpdate")
#ifndef _WIN32
                return value.empty(); // the macOS and Linux launchers have no updater (update_common.cpp is not in their builds)
#else
                return value.empty() || update::validTag(std::string(value));
#endif
        }
        return false;
    }

    namespace
    {
        std::vector<std::string> splitLines(std::string_view text)
        {
            if (text.size() >= 3u && text.substr(0, 3) == "\xEF\xBB\xBF") // a UTF-8 mark (Notepad): toa.exe would not read the first line
                text.remove_prefix(3u);
            std::vector<std::string> lines;
            size_t start = 0;
            while (start < text.size())
            {
                size_t end = text.find('\n', start);
                if (end == std::string_view::npos)
                    end = text.size();
                std::string line(text.substr(start, end - start));
                if (!line.empty() && line.back() == '\r')
                    line.pop_back();
                lines.push_back(std::move(line));
                start = end + 1u;
            }
            return lines;
        }

        // The section a "[Name]" line opens (trimmed like src/main.cpp readIni), else empty.
        std::string sectionOf(std::string_view line)
        {
            line = trim(line);
            if (line.size() < 2u || line.front() != '[' || line.back() != ']')
                return {};
            return std::string(trim(line.substr(1u, line.size() - 2u)));
        }

        // The key of a "Key=Value" line, else empty (comments, blank lines).
        std::string keyOf(std::string_view line)
        {
            line = trim(line);
            if (line.empty() || line[0] == ';' || line[0] == '#')
                return {};
            const size_t equals = line.find('=');
            return equals == std::string_view::npos ? std::string() : std::string(trim(line.substr(0, equals)));
        }

        // The game takes [Pad1] keys in any case ("cross="): the same key by its own name. Other sections: exact.
        std::string keyIn(const std::string &section, std::string key)
        {
            if (section == "Pad1")
                for (const auto &entry : padDefaults())
                    if (lower(entry.first) == lower(key))
                        return entry.first;
            return key;
        }
    }

    Loaded load(const fs::path &path)
    {
        Loaded loaded;
        if (!fileInfo(path).exists)
            return loaded;
        loaded.exists = true;
        std::string error;
        const auto text = readFile(path, 1u << 20, error);
        if (!text)
        {
            loaded.error = error;
            return loaded;
        }
        std::string section;
        for (const std::string &line : splitLines(*text))
        {
            if (const std::string name = sectionOf(line); !name.empty())
            {
                section = name;
                continue;
            }
            const std::string key = keyIn(section, keyOf(line));
            if (key.empty() || section.empty())
                continue;
            const std::string_view rest = trim(std::string_view(line).substr(line.find('=') + 1u));
            const bool known = section == "Pad1"
                                   ? std::any_of(padDefaults().begin(), padDefaults().end(),
                                                 [&](const auto &entry) { return entry.first == key; })
                                   : std::any_of(settings().begin(), settings().end(), [&](const Setting &setting)
                                                 { return section == setting.section && key == setting.key; });
            if (!known)
                continue;
            if (validSetting(section, key, rest))
                loaded.values[section][key] = std::string(rest);
            else
                loaded.rejected.push_back(section + "." + key + "=" + std::string(rest.substr(0, 80)));
        }
        return loaded;
    }

    std::vector<Update> fastLoadMigration(const Loaded &ini)
    {
        const auto value = [&](const char *section, const char *key) -> std::string
        {
            const auto s = ini.values.find(section);
            if (s == ini.values.end())
                return {};
            const auto k = s->second.find(key);
            return k == s->second.end() ? std::string() : k->second;
        };
        if (value("Launcher", "FastLoadDefaultOn") == "1")
            return {};
        std::vector<Update> updates;
        if (value("Game", "FastLoad") == "0")
            updates.push_back({"Game", "FastLoad", "1"});
        updates.push_back({"Launcher", "FastLoadDefaultOn", "1"});
        return updates;
    }

    bool save(const fs::path &path, const std::vector<Update> &updates, std::string &error)
    {
        for (const Update &update : updates)
            if (!validSetting(update.section, update.key, update.value))
            {
                error = "not allowed in toa.ini: " + update.section + "." + update.key + "=" + update.value.substr(0, 80);
                return false;
            }
        std::vector<std::string> lines;
        if (fileInfo(path).exists)
        {
            const auto text = readFile(path, 1u << 20, error);
            if (!text)
                return false;
            lines = splitLines(*text);
        }
        else
        {
#ifdef _WIN32
            lines = {"; Tales of the Abyss (PC port): settings for toa.exe, written by toa_launcher.exe.",
                     "; toa.exe reads this file when it starts. An environment variable of the same setting wins."};
#else
            lines = {"; Tales of the Abyss (PC port): settings for toa, written by the Tales of the Abyss launcher.",
                     "; toa reads this file when it starts. An environment variable of the same setting wins."};
#endif
        }
        for (const Update &update : updates)
        {
            size_t header = lines.size();
            for (size_t i = 0; i < lines.size(); ++i)
                if (sectionOf(lines[i]) == update.section)
                {
                    header = i;
                    break;
                }
            const std::string entry = update.key + "=" + update.value;
            if (header == lines.size())
            {
                if (!lines.empty() && !trim(lines.back()).empty())
                    lines.emplace_back();
                lines.push_back("[" + update.section + "]");
                lines.push_back(entry);
                continue;
            }
            size_t end = header + 1u;
            while (end < lines.size() && sectionOf(lines[end]).empty())
                ++end;
            bool replaced = false;
            size_t lastContent = header;
            for (size_t i = header + 1u; i < end;)
            {
                if (keyIn(update.section, keyOf(lines[i])) == update.key)
                {
                    if (!replaced)
                    {
                        lines[i] = entry;
                        replaced = true;
                        lastContent = i;
                        ++i;
                    }
                    else
                    {
                        // A second line with the key: toa.exe would take the last one, so it goes.
                        lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(i));
                        --end;
                    }
                    continue;
                }
                if (!trim(lines[i]).empty())
                    lastContent = i;
                ++i;
            }
            if (!replaced)
            {
                lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(lastContent + 1u), entry);
                ++end;
            }
            // A hand-made toa.ini can have the section twice. toa.exe (and load() above) take the last line of a
            // key, so the key goes from every later section of the same name: the line written here is the one read.
            bool same = false;
            for (size_t i = end; i < lines.size();)
            {
                if (const std::string name = sectionOf(lines[i]); !name.empty())
                    same = name == update.section;
                else if (same && keyIn(update.section, keyOf(lines[i])) == update.key)
                {
                    lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(i));
                    continue;
                }
                ++i;
            }
        }
        std::string text;
        for (const std::string &line : lines)
            text += line + "\r\n";
        return writeFileAtomic(path, text, error);
    }
}
