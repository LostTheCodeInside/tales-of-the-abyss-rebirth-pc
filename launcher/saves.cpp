#include "saves.h"

#include "config.h"
#include "memcard.h"
#include "util.h"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <string_view>

namespace toa::saves
{
    namespace
    {
        constexpr size_t kMaxFiles = 4096u;
        constexpr const wchar_t *kImportSuffix = L".import-tmp";
        // Save format "toasave": savedata\SLUS-21386\ (src/main.cpp, toasave.h).
        constexpr const char *kSaveDataGame = "SLUS-21386";

        struct Entry
        {
            std::string relative; // "memcards/Mcd001.ps2", forward slashes
            std::string hash;
        };

        bool temporaryName(const fs::path &path)
        {
#ifdef _WIN32
            const std::wstring name = path.filename().native();
            const auto ends = [&](std::wstring_view suffix)
            { return name.size() >= suffix.size() && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0; };
            return ends(L".tmp") || ends(kImportSuffix);
#else
            const std::string name = path.filename().native();
            const auto ends = [&](std::string_view suffix)
            { return name.size() >= suffix.size() && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0; };
            return ends(".tmp") || ends(".import-tmp"); // kImportSuffix
#endif
        }

        bool endsWith(std::string_view name, std::string_view suffix)
        {
            return name.size() >= suffix.size() && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
        }

        // What the toasave store keeps in savedata\SLUS-21386: save-NNN.toasave, system.toasave, dir-<name>.toasave, the
        // .bak of each, save-NNN.json, the picture of each save (.png, .png.bak), the system data kept aside (.parked + its .json) and
        // import.marker (which card files and directories were merged).
        bool saveDataName(const std::string &name)
        {
            return validFileName(name) && (endsWith(name, ".toasave") || endsWith(name, ".toasave.bak") || endsWith(name, ".json") ||
                                           endsWith(name, ".png") || endsWith(name, ".png.bak") || endsWith(name, ".parked") ||
                                           name == "import.marker");
        }

        fs::path saveDataFolder(const fs::path &root)
        {
            return root / L"savedata" / pathFromUtf8(kSaveDataGame);
        }

        // Every save file below root, as relative paths.
        std::vector<std::string> collect(const fs::path &root, std::string &error)
        {
            std::vector<std::string> files;
            std::error_code ec;
            const fs::path cards = root / L"memcards";
            if (fileInfo(cards).directory)
                for (fs::recursive_directory_iterator it(cards, fs::directory_options::skip_permission_denied, ec), end;
                     !ec && it != end; it.increment(ec))
                {
                    std::error_code entryError;
                    if (it.depth() > 3 || !it->is_regular_file(entryError) || temporaryName(it->path()))
                        continue;
                    std::string relative = utf8(fs::relative(it->path(), root, entryError));
                    std::replace(relative.begin(), relative.end(), '\\', '/');
                    if (!entryError)
                        files.push_back(relative);
                }
            if (ec)
                error = "memcards: " + ec.message();
            ec.clear();
            const fs::path savedata = saveDataFolder(root);
            if (fileInfo(savedata).directory)
                for (fs::directory_iterator it(savedata, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end;
                     it.increment(ec))
                {
                    std::error_code entryError;
                    const std::string name = utf8(it->path().filename());
                    if (it->is_regular_file(entryError) && !temporaryName(it->path()) && saveDataName(name))
                        files.push_back(std::string("savedata/") + kSaveDataGame + "/" + name);
                }
            if (ec && error.empty())
                error = "savedata: " + ec.message();
            for (const StateFile &state : listStates(root))
                files.push_back("states/" + state.name);
            if (files.size() > kMaxFiles)
            {
                error = "more than " + std::to_string(kMaxFiles) + " files in memcards" TOA_SEP ", savedata" TOA_SEP " and states" TOA_SEP;
                files.clear();
            }
            return files;
        }

        // A manifest path the launcher would have written: memcards/<up to four names>, savedata/SLUS-21386/<name> or
        // states/<name>.state.
        bool validRelative(const std::string &relative)
        {
            std::vector<std::string> parts;
            size_t start = 0;
            while (start <= relative.size())
            {
                const size_t slash = std::min(relative.find('/', start), relative.size());
                parts.push_back(relative.substr(start, slash - start));
                start = slash + 1u;
            }
            if (parts.size() < 2u)
                return false;
            for (const std::string &part : parts)
                if (!validFileName(part))
                    return false;
            if (parts[0] == "states")
                return parts.size() == 2u && config::validStateName(parts[1]);
            if (parts[0] == "savedata")
                return parts.size() == 3u && parts[1] == kSaveDataGame && saveDataName(parts[2]);
            return parts[0] == "memcards" && parts.size() <= 5u;
        }

        fs::path joined(const fs::path &root, const std::string &relative)
        {
            fs::path path = root;
            size_t start = 0;
            while (start <= relative.size())
            {
                const size_t slash = std::min(relative.find('/', start), relative.size());
                path /= pathFromUtf8(relative.substr(start, slash - start));
                start = slash + 1u;
            }
            return path;
        }

        std::optional<std::vector<Entry>> readManifest(const fs::path &set, std::string &error)
        {
            const auto text = readFile(set / kManifest, 1u << 20, error);
            if (!text)
                return std::nullopt;
            std::vector<Entry> entries;
            size_t start = 0;
            size_t number = 0;
            while (start < text->size())
            {
                size_t end = text->find('\n', start);
                if (end == std::string::npos)
                    end = text->size();
                std::string line = text->substr(start, end - start);
                start = end + 1u;
                ++number;
                if (!line.empty() && line.back() == '\r')
                    line.pop_back();
                if (line.empty())
                    continue;
                // "<64 hex digits>  <path>" (sha256sum; "*" marks binary mode)
                const bool hex = line.size() > 66u && std::all_of(line.begin(), line.begin() + 64, [](char ch)
                                                                   { return std::isxdigit(static_cast<unsigned char>(ch)) && !std::isupper(static_cast<unsigned char>(ch)); });
                if (!hex || line[64] != ' ' || (line[65] != ' ' && line[65] != '*') || !validRelative(line.substr(66)))
                {
                    error = "manifest.sha256 line " + std::to_string(number) + " is not a save file of this port";
                    return std::nullopt;
                }
                entries.push_back({line.substr(66), line.substr(0, 64)});
                if (entries.size() > kMaxFiles)
                {
                    error = "manifest.sha256 lists too many files";
                    return std::nullopt;
                }
            }
            if (entries.empty())
            {
                error = "manifest.sha256 lists no files";
                return std::nullopt;
            }
            return entries;
        }

        void removeTemporaries(const std::vector<fs::path> &temporaries)
        {
            for (const fs::path &path : temporaries)
                deleteFile(path);
        }

        // Copies each file next to its target, checks it, and renames them all into place. A safety backup of the
        // current saves comes first.
        std::optional<RestoreResult> install(const fs::path &root, const fs::path &sourceRoot,
                                             const std::vector<Entry> &entries, std::string &error)
        {
            RestoreResult result;
            std::string collectError;
            if (!collect(root, collectError).empty())
            {
                const auto safety = backup(root, "_before-restore", error);
                if (!safety)
                {
                    error = "the backup of the current saves failed, nothing was changed: " + error;
                    return std::nullopt;
                }
                result.safetyBackup = safety->name;
            }
            std::vector<fs::path> temporaries;
            for (const Entry &entry : entries)
            {
                fs::path temporary = joined(root, entry.relative);
                temporary += kImportSuffix;
                const auto hash = copyVerified(joined(sourceRoot, entry.relative), temporary, error);
                temporaries.push_back(temporary);
                if (!hash || *hash != entry.hash)
                {
                    if (hash)
                        error = entry.relative + " changed while it was copied";
                    removeTemporaries(temporaries);
                    error += "; nothing was changed";
                    return std::nullopt;
                }
            }
            for (size_t i = 0; i < entries.size(); ++i)
            {
                const fs::path target = joined(root, entries[i].relative);
                if (!moveFile(temporaries[i], target, true))
                {
                    error = entries[i].relative + ": " + systemMessage(lastSystemError()) + ". " + std::to_string(i) +
                            " of " + std::to_string(entries.size()) + " files were replaced";
                    if (!result.safetyBackup.empty())
                        error += "; the previous saves are in backups" TOA_SEP + result.safetyBackup;
                    removeTemporaries(std::vector<fs::path>(temporaries.begin() + static_cast<std::ptrdiff_t>(i), temporaries.end()));
                    return std::nullopt;
                }
                ++result.files;
            }
            // A set with savedata\ makes savedata\ what the set says: files of the current savedata\ that the set does not
            // have go (the safety backup above holds them). A set without savedata\ leaves it alone.
            const std::string prefix = std::string("savedata/") + kSaveDataGame + "/";
            if (std::any_of(entries.begin(), entries.end(), [&](const Entry &e) { return e.relative.compare(0, prefix.size(), prefix) == 0; }))
            {
                std::error_code ec;
                std::vector<fs::path> extra;
                for (fs::directory_iterator it(saveDataFolder(root), ec), end; !ec && it != end; it.increment(ec))
                {
                    std::error_code entryError;
                    const std::string name = utf8(it->path().filename());
                    if (!it->is_regular_file(entryError) || temporaryName(it->path()) || !saveDataName(name))
                        continue;
                    if (std::none_of(entries.begin(), entries.end(), [&](const Entry &e) { return e.relative == prefix + name; }))
                        extra.push_back(it->path());
                }
                for (const fs::path &path : extra)
                    if (!deleteFile(path))
                    {
                        error = utf8(path.filename()) + ": " + systemMessage(lastSystemError()) + ". The files of the set are in place";
                        if (!result.safetyBackup.empty())
                            error += "; the previous saves are in backups" TOA_SEP + result.safetyBackup;
                        return std::nullopt;
                    }
            }
            return result;
        }
    }

    std::vector<StateFile> listStates(const fs::path &root)
    {
        std::vector<StateFile> states;
        std::error_code ec;
        for (fs::directory_iterator it(root / L"states", ec), end; !ec && it != end; it.increment(ec))
        {
            const std::string name = utf8(it->path().filename());
            if (!config::validStateName(name))
                continue;
            const FileInfo info = fileInfo(it->path());
            if (info.exists && !info.directory)
                states.push_back({name, info.size, info.modifiedMs});
        }
        std::sort(states.begin(), states.end(), [](const StateFile &a, const StateFile &b) { return a.modifiedMs > b.modifiedMs; });
        return states;
    }

    bool validBackupName(const std::string &name)
    {
        // 2026-11-01_20-31-05 plus an optional "_before-restore" (lower case and '-').
        if (name.size() < 19u || name.size() > 48u)
            return false;
        for (size_t i = 0; i < 19u; ++i)
        {
            const bool separator = i == 4u || i == 7u || i == 13u || i == 16u;
            if (i == 10u ? name[i] != '_' : separator ? name[i] != '-' : !std::isdigit(static_cast<unsigned char>(name[i])))
                return false;
        }
        if (name.size() == 19u)
            return true;
        return name[19] == '_' && std::all_of(name.begin() + 20, name.end(), [](char ch) { return (ch >= 'a' && ch <= 'z') || ch == '-' || std::isdigit(static_cast<unsigned char>(ch)); });
    }

    std::vector<SetInfo> listBackups(const fs::path &root)
    {
        std::vector<SetInfo> sets;
        std::error_code ec;
        for (fs::directory_iterator it(root / L"backups", ec), end; !ec && it != end && sets.size() < 200u; it.increment(ec))
        {
            const std::string name = utf8(it->path().filename());
            if (!validBackupName(name) || !fileInfo(it->path() / kManifest).exists)
                continue;
            std::string error;
            const auto entries = readManifest(it->path(), error);
            if (!entries)
                continue;
            SetInfo info;
            info.name = name;
            info.createdMs = fileInfo(it->path() / kManifest).modifiedMs;
            for (const Entry &entry : *entries)
            {
                info.bytes += fileInfo(joined(it->path(), entry.relative)).size;
                ++info.files;
            }
            sets.push_back(std::move(info));
        }
        std::sort(sets.begin(), sets.end(), [](const SetInfo &a, const SetInfo &b) { return a.name > b.name; });
        return sets;
    }

    std::optional<SetInfo> createSet(const fs::path &root, const fs::path &target, std::string &error)
    {
        if (fileInfo(target).exists)
        {
            error = utf8(target) + " already exists";
            return std::nullopt;
        }
        const std::vector<std::string> files = collect(root, error);
        if (files.empty())
        {
            if (error.empty())
                error = "there are no saves yet (memcards" TOA_SEP ", savedata" TOA_SEP " and states" TOA_SEP " are empty)";
            return std::nullopt;
        }
        fs::path staging = target;
        staging += L".partial";
        std::error_code ec;
        fs::remove_all(staging, ec); // what an interrupted run of this function left
        SetInfo info;
        info.name = utf8(target.filename());
        std::string manifest;
        for (const std::string &relative : files)
        {
            const auto hash = copyVerified(joined(root, relative), joined(staging, relative), error);
            if (!hash)
            {
                fs::remove_all(staging, ec);
                return std::nullopt;
            }
            manifest += *hash + "  " + relative + "\n";
            info.bytes += fileInfo(joined(staging, relative)).size;
            ++info.files;
        }
        if (!writeFileAtomic(staging / kManifest, manifest, error))
        {
            fs::remove_all(staging, ec);
            return std::nullopt;
        }
        if (!moveFile(staging, target, false))
        {
            error = utf8(target) + ": " + systemMessage(lastSystemError());
            fs::remove_all(staging, ec);
            return std::nullopt;
        }
        info.createdMs = fileInfo(target / kManifest).modifiedMs;
        return info;
    }

    std::optional<SetInfo> backup(const fs::path &root, const std::string &suffix, std::string &error)
    {
        std::string name = timestampName() + suffix;
        fs::path target = root / L"backups" / pathFromUtf8(name);
        // Two backups in the same second (a restore right after a backup) get a counter.
        for (int i = 2; fileInfo(target).exists && i < 100; ++i)
            target = root / L"backups" / pathFromUtf8(name + "-" + std::to_string(i));
        return createSet(root, target, error);
    }

    std::optional<RestoreResult> restoreSet(const fs::path &root, const fs::path &set, std::string &error)
    {
        const auto entries = readManifest(set, error);
        if (!entries)
            return std::nullopt;
        // Phase 1: the whole set must match its manifest before anything is written.
        for (const Entry &entry : *entries)
        {
            const auto hash = hashFile(joined(set, entry.relative), error);
            if (!hash)
                return std::nullopt;
            if (*hash != entry.hash)
            {
                error = entry.relative + " does not match manifest.sha256: the set is damaged, nothing was changed";
                return std::nullopt;
            }
        }
        return install(root, set, *entries, error);
    }

    bool isParkedSystemName(const std::string &name)
    {
        const auto has = [&](std::string_view prefix)
        { return name.size() > prefix.size() + 7u && name.compare(0, prefix.size(), prefix) == 0; };
        if (!(has("system-card-") || has("system-before-swap-")) || !endsWith(name, ".parked") || name.size() > 80u || name.find("..") != std::string::npos)
            return false;
        return std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isalnum(c) || c == '-' || c == '.' || c == '_'; });
    }

    bool swapSystem(const fs::path &root, const std::string &parked, std::string &kept, std::string &error)
    {
        kept.clear();
        if (!isParkedSystemName(parked))
        {
            error = "That is not a kept-aside system file.";
            return false;
        }
        const fs::path folder = saveDataFolder(root);
        const fs::path from = folder / pathFromUtf8(parked);
        const fs::path active = folder / L"system.toasave";
        std::string why;
        const auto bytes = readFile(from, 1u << 20, why);
        if (!bytes || bytes->size() < 64u || bytes->compare(0, 8, std::string("TOASAVE\0", 8)) != 0)
        {
            error = parked + " is not a save file (" + (why.empty() ? "no TOASAVE header" : why) + ").";
            return false;
        }
        std::error_code ec;
        fs::path away;
        if (fs::exists(active, ec))
        {
            std::time_t now = std::time(nullptr);
            std::tm utc{};
#ifdef _WIN32
            gmtime_s(&utc, &now);
#else
            gmtime_r(&now, &utc);
#endif
            char stamp[32];
            std::strftime(stamp, sizeof(stamp), "%Y%m%dT%H%M%SZ", &utc);
            const std::string base = std::string("system-before-swap-") + stamp;
            kept = base + ".parked";
            for (int n = 2; n < 100 && fs::exists(folder / pathFromUtf8(kept), ec); ++n)
                kept = base + "-" + std::to_string(n) + ".parked";
            away = folder / pathFromUtf8(kept);
            if (fs::exists(away, ec))
            {
                error = kept + " exists already: try again in a second.";
                kept.clear();
                return false;
            }
            fs::rename(active, away, ec);
            if (ec)
            {
                error = "Could not move system.toasave aside: " + ec.message();
                kept.clear();
                return false;
            }
        }
        fs::rename(from, active, ec);
        if (ec)
        {
            error = "Could not put " + parked + " in use: " + ec.message();
            if (!away.empty())
            {
                std::error_code back;
                fs::rename(away, active, back);
            }
            kept.clear();
            return false;
        }
        return true;
    }
}
