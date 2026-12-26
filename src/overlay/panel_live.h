#pragma once

// The Audio and Game tabs of the Port panel (sq-markers-070): what toa.ini holds and what the panel shows, as plain
// functions (unit-tested on their own). The keys and values are the launcher's (launcher/config.cpp validSetting).

#include <cerrno>
#include <cstdlib>
#include <string>
#include <string_view>

namespace toa::overlay::panel_live
{
    // Audio: [Audio] MusicVolume / EffectsVolume / VoiceVolume / MovieVolume, 0-100 (ps2x::audio_volume classes Music, Effects,
    // Voice, Movie).
    inline constexpr int kAudioCount = 4;
    inline constexpr const char *kAudioKeys[kAudioCount] = {"MusicVolume", "EffectsVolume", "VoiceVolume", "MovieVolume"};
    inline constexpr const char *kAudioLabels[kAudioCount] = {"Music", "Sound effects", "Voices", "Movies"};
    inline constexpr const char *kAudioHints[kAudioCount] = {"Background music and short fanfares", "Footsteps, attacks, menus",
                                                             "Spoken lines in scenes, skits and battles",
                                                             "Sound of the animated cutscenes"};
    inline constexpr int kVolumeStep = 5;

    // toa.exe's reading of a volume (audio_volume.h loadFromEnv): a whole number 0..100, anything else 100.
    inline int parseVolume(const char *text)
    {
        if (text == nullptr || *text == '\0')
            return 100;
        char *end = nullptr;
        errno = 0;
        const long v = std::strtol(text, &end, 10);
        if (errno != 0 || end == text || *end != '\0' || v < 0 || v > 100)
            return 100;
        return static_cast<int>(v);
    }

    // One step left / right on the 5 grid (a hand-written 83 goes to 85 / 80), held in 0..100.
    inline int volumeStep(int value, int delta)
    {
        if (delta > 0)
            value = (value / kVolumeStep + 1) * kVolumeStep;
        else if (delta < 0)
            value = ((value + kVolumeStep - 1) / kVolumeStep - 1) * kVolumeStep;
        return value < 0 ? 0 : value > 100 ? 100 : value;
    }

    // The launcher's form: digits without leading zeros.
    inline std::string volumeValue(int value) { return std::to_string(value < 0 ? 0 : value > 100 ? 100 : value); }

    // Game: on / off switches, in the mockup's order.
    enum Game : int
    {
        Autosave = 0,   // live: off at once, on from the next map change (autosave.cpp setLive)
        L2Switch = 1,   // live: from the next battle (l2_switch.cpp setLive)
        TitleMenu = 2,  // live: from the next title screen (title_menu.cpp setLive)
        ExtraArtes = 3, // next start
        SkipIntro = 4,  // next start
        BattleSubs = 5, // live: 0 off, 1 Mystic Artes and victory, 2 all (battle_subs.cpp setLive)
        AutosaveIcon = 6, // live: the save icon while an autosave writes (autosave.cpp setIcon)
        kGameCount = 7
    };
    struct GameItem
    {
        const char *key, *on, *off; // toa.ini [Game] key and its two values
        bool onWhenAbsent;          // toa.exe's default
        bool onlyOne;               // on only when the value is "1" (else: on unless "0" / "off")
        bool live;
        const char *env;            // the variable main.cpp fills from the key (the environment wins)
        const char *label, *hint;
    };
    inline constexpr GameItem kGame[kGameCount] = {
        {"Autosave", "on", "off", true, false, true, "TOA_AUTOSAVE", "Autosave", "Saves to slot 50 after a map change"},
        {"L2Switch", "1", "0", false, true, true, "PS2X_L2_SWITCH", "Quick character switch", "In battle: L2 + left / right on the D-pad"},
        {"TitleMenu", "on", "off", true, false, true, "TOA_TITLE_MENU", "Title menu extras", "Continue and New Game+ on the title screen"},
        {"ExtraArtes", "1", "0", false, true, false, "PS2X_EXTRA_ARTES", "Second artes page", "L1 in battle opens more artes"},
        {"SkipIntro", "1", "0", false, true, false, "PS2X_SKIP_INTRO", "Skip intro", "Skips the logos at start-up"},
        {"BattleSubs", "1", "0", true, false, true, "PS2X_BATTLE_SUBS", "Battle subtitles", "Text for victory talks, Mystic Artes and more"},
        {"AutosaveIcon", "1", "0", true, false, true, "TOA_AUTOSAVE_ICON", "Autosave icon", "Off only hides the icon, autosave goes on"},
    };
    // The rows the Game tab shows, in order (row -> item). Autosave is not shown (default ON): toa.ini
    // Autosave=off and TOA_AUTOSAVE still work; the panel never changes it, so the save on close never writes it.
    // TitleMenu is not shown either and always on: main.cpp does not read the key.
    inline constexpr int kGameShown[] = {L2Switch, BattleSubs, AutosaveIcon, ExtraArtes, SkipIntro};
    inline constexpr int kGameShownCount = int(sizeof(kGameShown) / sizeof(kGameShown[0]));
    inline constexpr int gameItemOfRow(int row) { return row >= 0 && row < kGameShownCount ? kGameShown[row] : -1; }
    inline constexpr const char *kNextStart = "applies on next start";

    // toa.exe's reading of a [Game] value (or of its environment variable); nullptr / "" = absent.
    inline bool gameOn(int item, const char *value)
    {
        const GameItem &g = kGame[item];
        if (value == nullptr || *value == '\0')
            return g.onWhenAbsent;
        const std::string_view v(value);
        if (g.onlyOne)
            return v == "1";
        return !(v == "0" || (v == "off" && item != AutosaveIcon)); // AutosaveIcon: 0 is off, anything else on
    }

    // The choices of a Game row: Off / On, and the quick switch's second way (l2-direct-1224).
    inline constexpr int gameChoices(int item) { return item == L2Switch || item == BattleSubs ? 3 : 2; }
    inline int gameChoice(int item, const char *value)
    {
        return (item == L2Switch || item == BattleSubs) && value != nullptr && std::string_view(value) == "2" ? 2 : gameOn(item, value) ? 1 : 0;
    }
    inline const char *gameValue(int item, int choice)
    {
        return choice == 2 && (item == L2Switch || item == BattleSubs) ? "2" : choice != 0 ? kGame[item].on : kGame[item].off;
    }
    inline const char *gameChoiceLabel(int item, int choice)
    {
        constexpr const char *kSwitch[] = {"Off", "Previous / next", "One direction each"};
        constexpr const char *kSubs[] = {"Off", "Mystic Artes and victory", "All"};
        return item == L2Switch ? kSwitch[choice] : item == BattleSubs ? kSubs[choice] : choice != 0 ? "On" : "Off";
    }
    inline const char *gameHint(int item, int choice)
    {
        if (item == BattleSubs)
            return choice == 2 ? "Text for every battle voice that has one" : choice == 1 ? "Text for these battle voices only" : "Text for battle voices";
        return item == L2Switch && choice == 2 ? "L2 + up, right, down, left: 1st to 4th" : kGame[item].hint;
    }
}
