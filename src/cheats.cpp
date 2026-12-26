#include "cheats.h"
#include "cheats_list.h"
#include "mult_cheats.h"

#include "ps2_runtime.h"
#include "runtime/ps2_pnach.h"

#include <cstdio>
#include <cstdlib>

namespace fs = std::filesystem;

namespace toa::cheats
{
namespace
{
std::string joined(const std::vector<std::string> &items)
{
    std::string text;
    for (const std::string &item : items)
        text += (text.empty() ? "" : ", ") + item;
    return text.empty() ? std::string("none") : text;
}

// The path as the runtime's std::ifstream(std::string) opens it, when that names the same file (always on Linux and macOS;
// on Windows only when every character exists in the system code page).
std::optional<std::string> narrowPath(const fs::path &path)
{
    try
    {
        std::string narrow = path.string();
        if (fs::path(narrow) == path)
            return narrow;
    }
    catch (const std::exception &)
    {
    }
    return std::nullopt;
}

// PS2X_PNACH as the runtime reads it: ';' list, a pair of quotes around one path is dropped.
std::vector<std::string> environmentFiles(const char *value)
{
    std::vector<std::string> files;
    std::stringstream list(value);
    std::string path;
    while (std::getline(list, path, ';'))
    {
        path = trim(path);
        if (path.size() >= 2u && path.front() == '"' && path.back() == '"')
            path = path.substr(1u, path.size() - 2u);
        if (!path.empty())
            { TOA_CHEATS_ENV_GUARD(path) files.push_back(path); }
    }
    return files;
}
}

namespace
{
    bool g_anyOn = false;
}

bool anyOn() { return g_anyOn; }

void install(PS2Runtime &runtime, const Section *section, const fs::path &dataDir)
{
    namespace pnach = ps2x::pnach;
    if (const char *env = std::getenv("PS2X_PNACH"); env && *env)
    {
        // Tests and benchmarks: the runtime's own reader, exactly as before; "none" or "0" = no patches at all.
        if (std::strcmp(env, "none") == 0 || std::strcmp(env, "0") == 0)
        {
            std::fprintf(stderr, "[cheats] off (PS2X_PNACH=%s)\n", env);
            return;
        }
        const std::vector<std::string> files = environmentFiles(env);
        TOA_CHEATS_ENV_SET(files) const size_t count = pnach::loadFromEnvironment();
        pnach::watch([files] { return TOA_CHEATS_ENV_RELOAD(files); });
        pnach::applyOnce(runtime.memory().getRDRAM());
        g_anyOn = count != 0u;
        std::fprintf(stderr, "[cheats] PS2X_PNACH: %zu file(s), %zu patch lines (toa.ini [Cheats] not used)\n", files.size(), count);
        return;
    }
    if (!section)
        return;
    g_anyOn = installMultipliers(runtime, *section); // not patches: on their own, also with both lists empty
    g_anyOn = installNoEncounters(runtime, *section) || g_anyOn;
    const auto value = [section](const char *key)
    {
        const auto it = section->find(key);
        return it == section->end() ? std::string() : it->second;
    };
    // Each entry on its own: a bad one is dropped (and named in the log), the rest of the list still counts. A value
    // the launcher would not keep at all (over 8 KB, control characters; config.cpp) is not used either.
    const std::string builtinValue = value(TOA_S("Builtin"));
    const std::string filesValue = value(TOA_S("Files"));
    const bool builtinOk = validCheatsValue(builtinValue);
    const bool filesOk = validCheatsValue(filesValue);
    if (!builtinOk)
        std::fprintf(stderr, "[cheats] toa.ini [Cheats] Builtin is over 8 KB or has control characters: not used\n");
    if (!filesOk)
        std::fprintf(stderr, "[cheats] toa.ini [Cheats] Files is over 8 KB or has control characters: not used\n");
    std::vector<std::string> ids, ignored;
    for (const std::string &id : builtinOk ? splitList(builtinValue) : std::vector<std::string>())
    {
        if (!validId(id))
            ignored.push_back(id.substr(0, 48) + " (not an id)");
        else if (ids.size() >= kMaxBuiltinIds)
            ignored.push_back(id + " (more than 64 ids)");
        else
            ids.push_back(id);
    }
    const std::vector<std::string> names = filesOk ? splitList(filesValue) : std::vector<std::string>();
    if (ids.empty() && names.empty() && ignored.empty())
        return;

    std::vector<std::string> on, refused;
    bool grouped = false; // a group was added: the runtime runs the boot lines at the next vblank
    if (!ids.empty())
    {
        const std::vector<Entry> entries = parseBuiltin(builtinText());
        for (const Entry *entry : chosen(entries, ids, ignored))
            if (pnach::addGroup(entry->id, entry->patches, true) >= 0)
            {
                on.push_back(entry->id);
                grouped = true;
            }
    }

    const fs::path folder = dataDir / "cheats";
    std::vector<std::string> accepted, reloadable;
    for (const std::string &name : names)
    {
        if (accepted.size() >= kMaxOwnFiles)
        {
            refused.push_back(name.substr(0, 128) + " (more than 32 files)");
            continue;
        }
        std::string why;
        const std::optional<fs::path> path = ownFile(folder, name, why);
        if (path)
            why = fileProblem(*path);
        if (!path || !why.empty())
        {
            refused.push_back(name.substr(0, 128) + " (" + why + ")");
            continue;
        }
        // One file once, also when toa.ini names it twice (in other cases too on Windows and macOS).
        if (std::any_of(accepted.begin(), accepted.end(), [&](const std::string &a) { return sameFileName(a, name); }))
            continue;
        const std::optional<std::string> text = readPnach(*path, why);
        if (!text)
        {
            refused.push_back(name + " (" + why + ")");
            continue;
        }
        accepted.push_back(name);
        if (narrowPath(*path))
            reloadable.push_back(name);
        else if (pnach::addGroup("file " + name, *text, true) >= 0) // read here; no live reload for this file
            grouped = true;
        else
        {
            accepted.pop_back();
            refused.push_back(name + " (no patch line)");
        }
    }
    for (const std::string &name : reloadable)
        pnach::loadFile(*narrowPath(folder / fs::path(name)));
    if (!reloadable.empty())
    {
        // Edits to the files (and F4) reload them; the guard runs again each time, so a file that grows past the
        // limit or turns into a link drops out.
        pnach::watch([folder, reloadable]
        {
            std::vector<std::string> files;
            for (const std::string &name : reloadable)
            {
                std::string why;
                if (const std::optional<fs::path> path = ownFile(folder, name, why))
                    if (const std::optional<std::string> narrow = narrowPath(*path))
                        files.push_back(*narrow);
            }
            return files;
        });
    }
    // A group (addGroup) makes the runtime run the boot lines (patch=0 / 2) of the whole list at the next vblank; without
    // one, run them here once. Never both: increment and XOR lines would apply twice.
    if (!grouped)
        pnach::applyOnce(runtime.memory().getRDRAM());
    g_anyOn = g_anyOn || !on.empty() || !accepted.empty();
    std::fprintf(stderr, "[cheats] built-in: %s; files: %s\n", joined(on).c_str(), joined(accepted).c_str());
    if (!ignored.empty())
        std::fprintf(stderr, "[cheats] ignored ids (not an id, unknown, or a second pick of one choice): %s\n", joined(ignored).c_str());
    if (!refused.empty())
        std::fprintf(stderr, "[cheats] refused: %s\n", joined(refused).c_str());
}
}
