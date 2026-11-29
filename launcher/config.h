// toa.ini (src/main.cpp applySettings): the settings the launcher may write, as an allowlist of sections, keys and
// values, and an update that keeps the rest of the file (comments, keys it does not know) as it is.
#pragma once

#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace toa::config
{
    struct Setting
    {
        const char *section;
        const char *key;
        const char *fallback; // what toa.exe does without the key
    };
    // [Game], [Display], [Audio] and [Launcher] (the launcher's own: theme, resume from a state).
    const std::vector<Setting> &settings();

    // The 24 [Pad1] buttons and stick directions, in the page's order.
    const std::vector<std::string> &padButtons();
    // Every [Pad1] key with its default: the buttons (runtime defaultPadSettings, joined with ';') and the pad's
    // other keys (Type, Deadzone, the motors). With [Pad1] present toa.exe takes every binding from the file.
    const std::vector<std::pair<std::string, std::string>> &padDefaults();

    bool validSetting(std::string_view section, std::string_view key, std::string_view value);
    // "Keyboard/Down;SDL-0/FaceSouth": bindings in PCSX2's syntax with the names the runtime knows. Empty: unbound.
    bool validBinding(std::string_view value);
    // A save state's file name in states\ ("quick.state").
    bool validStateName(std::string_view name);

    using Sections = std::map<std::string, std::map<std::string, std::string>>;
    struct Loaded
    {
        bool exists = false;
        Sections values;                   // the known keys with valid values
        std::vector<std::string> rejected; // "Display.Scale=99": known keys with values outside the allowlist
        std::string error;                 // the file exists but could not be read
    };
    Loaded load(const fs::path &path);

    struct Update
    {
        std::string section;
        std::string key;
        std::string value;
    };
    // Sets each key in its section (replacing it where it is, adding it, or adding the section), checked against the
    // allowlist, and writes the file atomically.
    bool save(const fs::path &path, const std::vector<Update> &updates, std::string &error);

    // Fast loading is on by default since 2026-11-14, and the old launcher wrote FastLoad=0 as its default. Once (until
    // [Launcher] FastLoadDefaultOn=1 is in the file) an explicit [Game] FastLoad=0 becomes 1; the marker is written
    // either way, so a 0 written by hand afterwards stays. The updates to add to the launcher's first save (none after).
    std::vector<Update> fastLoadMigration(const Loaded &ini);
}
