// The player's files next to toa.exe: memcards\ (Mcd001.ps2, Mcd002.ps2 and the older folder cards) and
// states\*.state. A backup set is a copy of them with manifest.sha256 (sha256sum's format); every copy is read back
// and checked, and a restore checks the whole set before it changes anything.
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace toa::saves
{
    constexpr const char *kManifest = "manifest.sha256";

    struct SetInfo
    {
        std::string name;
        uint64_t files = 0;
        uint64_t bytes = 0;
        int64_t createdMs = 0;
    };

    struct StateFile
    {
        std::string name;
        uint64_t bytes = 0;
        int64_t modifiedMs = 0;
    };

    // states\*.state, newest first.
    std::vector<StateFile> listStates(const fs::path &root);
    // The backup sets in backups\, newest first.
    std::vector<SetInfo> listBackups(const fs::path &root);
    // A backup folder's name as backups\ uses it ("2026-11-01_20-31-05", with a "_before-restore" ending).
    bool validBackupName(const std::string &name);

    // sf3: system data kept aside next to savedata\SLUS-21386\system.toasave (toasave.h: parked files). The names a swap may take.
    bool isParkedSystemName(const std::string &name);
    // The parked file becomes system.toasave; the file it replaces is kept as system-before-swap-<UTC stamp>.parked (= `kept`), so the
    // swap is undone by swapping again. Two renames; the second failing puts the first back. The caller makes sure the game is closed.
    bool swapSystem(const fs::path &root, const std::string &parked, std::string &kept, std::string &error);

    // Copies root's saves into target (a folder that must not exist yet) with its manifest.
    std::optional<SetInfo> createSet(const fs::path &root, const fs::path &target, std::string &error);
    // createSet into backups\<time>[suffix].
    std::optional<SetInfo> backup(const fs::path &root, const std::string &suffix, std::string &error);

    struct RestoreResult
    {
        uint64_t files = 0;
        std::string safetyBackup; // the backup of the files it replaced, when there were any
    };
    // Puts a set (a backup or an export, the folder with manifest.sha256) back into root.
    std::optional<RestoreResult> restoreSet(const fs::path &root, const fs::path &set, std::string &error);
}
