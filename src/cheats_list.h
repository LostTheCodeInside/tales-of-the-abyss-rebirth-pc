#pragma once
// Cheat files (cheats-1211), shared by toa.exe (src/cheats.cpp) and the launcher: limits, the built-in list's sections,
// toa.ini [Cheats] lists and the guard for the player's own files. Header only, no runtime parts.

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

namespace toa::cheats
{
// Limits for every .pnach file read here: larger files, longer lines or more patch lines are refused as a whole.
constexpr std::uintmax_t kMaxFileBytes = 256u * 1024u;
constexpr std::size_t kMaxLineChars = 512u;
constexpr std::size_t kMaxPatchLines = 4096u;
constexpr std::size_t kMaxOwnFiles = 32u;
constexpr std::size_t kMaxBuiltinIds = 64u;

// One cheat of builtin.pnach: a "[Group/Name]" section with "// id:", optional "// note:" and "// choice:" lines (cheats
// with the same choice cannot be on together) and its patch lines.
struct Entry
{
    std::string id, group, name, note, choice, patches;
};

namespace fs = std::filesystem;

// The built-in list (cheats-1211): our own normalized copy of the RAM-data codes that passed the in-game test, as
// "[Group/Name]" sections with "// id:", "// note:" and "// choice:" lines. Built into toa.exe and the launcher, so no
// file ships next to them (the launcher's updater only installs files it knows). The list itself is generated into
// src/cheats_builtin.inc.
inline const char *builtinText()
{
    return
#include "cheats_builtin.inc"
        ;
}

inline std::string trim(const std::string &text)
{
    const size_t first = text.find_first_not_of(" \t\r\n");
    const size_t last = text.find_last_not_of(" \t\r\n");
    return first == std::string::npos ? std::string() : text.substr(first, last - first + 1u);
}

inline bool startsWith(const std::string &text, const char *prefix)
{
    return text.compare(0, std::strlen(prefix), prefix) == 0;
}

// An id of builtin.pnach: a-z, 0-9 and "-", 1 to 40 chars.
inline bool validId(const std::string &id)
{
    if (id.empty() || id.size() > 40u)
        return false;
    return std::all_of(id.begin(), id.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; });
}

// "Mine.PNACH" -> "mine.pnach" (ASCII only).
inline std::string lowerAscii(std::string text)
{
    for (char &c : text)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    return text;
}

// A plain base name of a .pnach file: letters, digits, space and ._-()+ only, no leading dot, at most 128 chars. This
// keeps separators, drive letters, "..", and control characters out before the name touches the file system.
inline bool validFileName(const std::string &name)
{
    if (name.size() < 7u || name.size() > 128u || name.front() == '.' || name.front() == ' ' || name.back() == ' ')
        return false;
    // ASCII by value, not std::isalnum: the launcher runs under the desktop's locale, toa.exe under "C".
    const bool chars = std::all_of(name.begin(), name.end(), [](char c)
                                   { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ' ||
                                            c == '.' || c == '_' || c == '-' || c == '(' || c == ')' || c == '+'; });
    if (!chars || name.find("..") != std::string::npos)
        return false;
    std::string suffix = name.substr(name.size() - 6u);
    return lowerAscii(suffix) == ".pnach";
}

// The text of a .pnach file within the limits above; nullopt (and why) when it is missing, too big, binary or has a
// line that breaks a limit.
inline std::optional<std::string> readPnach(const fs::path &path, std::string &why)
{
    std::error_code error;
    const fs::file_status status = fs::status(path, error);
    if (error || !fs::is_regular_file(status))
    {
        why = "not a file";
        return std::nullopt;
    }
    const std::uintmax_t size = fs::file_size(path, error);
    if (error || size > kMaxFileBytes)
    {
        why = error ? "size unknown" : "larger than 256 KB";
        return std::nullopt;
    }
    std::ifstream file(path, std::ios::binary);
    if (!file)
    {
        why = "cannot open";
        return std::nullopt;
    }
    std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    if (text.size() > kMaxFileBytes)
    {
        why = "larger than 256 KB";
        return std::nullopt;
    }
    if (text.find('\0') != std::string::npos)
    {
        why = "not a text file";
        return std::nullopt;
    }
    std::istringstream lines(text);
    std::string line;
    size_t patches = 0u;
    while (std::getline(lines, line))
    {
        if (line.size() > kMaxLineChars)
        {
            why = "a line longer than 512 characters";
            return std::nullopt;
        }
        if (startsWith(trim(line), "patch") && ++patches > kMaxPatchLines)
        {
            why = "more than 4096 patch lines";
            return std::nullopt;
        }
    }
    return text;
}

// builtin.pnach split into its sections; sections without a valid id or a patch line, and repeated ids, are left out.
inline std::vector<Entry> parseBuiltin(const std::string &text)
{
    std::vector<Entry> entries;
    std::set<std::string> ids;
    Entry current;
    bool open = false;
    const auto finish = [&]
    {
        if (open && validId(current.id) && !current.patches.empty() && ids.insert(current.id).second)
            entries.push_back(current);
        current = Entry{};
        open = false;
    };
    std::istringstream lines(text);
    std::string line;
    while (std::getline(lines, line))
    {
        line = trim(line);
        if (line.size() >= 2u && line.front() == '[' && line.back() == ']')
        {
            finish();
            const std::string title = trim(line.substr(1u, line.size() - 2u));
            const size_t slash = title.find('/');
            current.group = slash == std::string::npos ? std::string("Misc") : trim(title.substr(0u, slash));
            current.name = slash == std::string::npos ? title : trim(title.substr(slash + 1u));
            open = !current.name.empty();
            continue;
        }
        if (!open)
            continue;
        if (startsWith(line, "// id:"))
            current.id = trim(line.substr(6u));
        else if (startsWith(line, "// note:"))
            current.note = trim(line.substr(8u));
        else if (startsWith(line, "// choice:"))
            current.choice = trim(line.substr(10u));
        else if (startsWith(line, "patch"))
            current.patches += line + "\n";
    }
    finish();
    return entries;
}

// "a,b;c" -> {"a","b","c"} (trimmed, empty parts dropped).
inline std::vector<std::string> splitList(const std::string &text)
{
    std::vector<std::string> items;
    std::string item;
    for (const char c : text + ",")
    {
        if (c == ',' || c == ';')
        {
            item = trim(item);
            if (!item.empty())
                items.push_back(item);
            item.clear();
        }
        else
            item += c;
    }
    return items;
}

// <folder>/<name> when name is a plain .pnach base name and the file is a regular file (not a link) inside folder
// within kMaxFileBytes; nullopt (and why) otherwise.
inline std::optional<fs::path> ownFile(const fs::path &folder, const std::string &name, std::string &why)
{
    if (!validFileName(name))
    {
        why = "not a plain .pnach file name";
        return std::nullopt;
    }
    const fs::path path = folder / fs::path(name);
    std::error_code error;
    const fs::file_status link = fs::symlink_status(path, error);
    if (error || !fs::is_regular_file(link)) // a link (even to a file inside the folder) is refused
    {
        why = "not a file in the cheats folder";
        return std::nullopt;
    }
    const fs::path base = fs::weakly_canonical(folder, error);
    const fs::path real = error ? fs::path() : fs::weakly_canonical(path, error);
    if (error || real.parent_path() != base)
    {
        why = "outside the cheats folder";
        return std::nullopt;
    }
    const std::uintmax_t size = fs::file_size(path, error);
    if (error || size > kMaxFileBytes)
    {
        why = "larger than 256 KB";
        return std::nullopt;
    }
    return path;
}

// The built-in cheats to turn on: known ids only, each choice once (the first named wins), in the file's order.
inline std::vector<const Entry *> chosen(const std::vector<Entry> &entries, const std::vector<std::string> &ids,
                                  std::vector<std::string> &ignored)
{
    std::set<std::string> choices;
    std::vector<const Entry *> out;
    for (const std::string &id : ids)
        if (std::none_of(entries.begin(), entries.end(), [&](const Entry &e) { return e.id == id; }))
            ignored.push_back(id);
    // The first id named in toa.ini wins a choice; then the file's order.
    std::set<std::string> taken;
    for (const std::string &id : ids)
    {
        const auto it = std::find_if(entries.begin(), entries.end(), [&](const Entry &e) { return e.id == id; });
        if (it == entries.end() || taken.count(id))
            continue;
        if (!it->choice.empty() && !choices.insert(it->choice).second)
        {
            ignored.push_back(id);
            continue;
        }
        taken.insert(id);
    }
    for (const Entry &entry : entries)
        if (taken.count(entry.id))
            out.push_back(&entry);
    return out;
}

// Why toa.exe would not load this own file (readPnach's limits, or no patch line); empty when it would.
inline std::string fileProblem(const fs::path &path)
{
    std::string why;
    const std::optional<std::string> text = readPnach(path, why);
    if (!text)
        return why;
    std::istringstream lines(*text);
    std::string line;
    while (std::getline(lines, line))
        if (startsWith(trim(line), "patch"))
            return std::string();
    return "no patch line"; // only comments or headers (a word "patch" in a comment does not count)
}

// Two names for one file: on Windows and macOS (file names ignore case) "Mine.pnach" is "mine.pnach"; on Linux not.
inline bool sameFileName(const std::string &a, const std::string &b)
{
#if defined(_WIN32) || defined(__APPLE__)
    return lowerAscii(a) == lowerAscii(b);
#else
    return a == b;
#endif
}

// toa.ini [Cheats] Builtin / Files as a whole: at most 8 KB of printable text. The entries are checked one by one where
// they are used (validId, ownFile): a bad entry is dropped with a log line and the rest of the list still counts, and
// the launcher's page shows such an entry as unusable.
inline bool validCheatsValue(const std::string &value)
{
    return value.size() <= 8192u && std::none_of(value.begin(), value.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20u || c == 0x7f; });
}

// The player's .pnach files in folder that ownFile accepts, sorted by name; the first 200 of at most 4096 entries looked
// at (a missing folder: none).
inline std::vector<std::string> listOwnFiles(const fs::path &folder)
{
    std::vector<std::string> names;
    std::error_code error;
    size_t seen = 0;
    for (fs::directory_iterator it(folder, error), end; !error && it != end && ++seen <= 4096u; it.increment(error))
    {
        std::string name;
        try
        {
            name = it->path().filename().string();
        }
        catch (const std::exception &) // a name outside the system code page (Windows): not a plain name anyway
        {
            continue;
        }
        std::string why;
        if (ownFile(folder, name, why))
            names.push_back(name);
    }
    std::sort(names.begin(), names.end());
    if (names.size() > 200u)
        names.resize(200u);
    return names;
}
}
