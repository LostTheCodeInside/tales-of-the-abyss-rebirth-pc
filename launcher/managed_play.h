// RecompLauncher --play <image>. Run under the host's single-instance lock before starting any UI workers.
#pragma once

#include "config.h"
#include "quiver.h"
#include "release.h"
#include "util.h"

#include <algorithm>
#include <atomic>
#ifndef _WIN32
#include <csignal>
#include <sys/types.h>
#endif

namespace toa::recomp
{
#ifndef _WIN32
    // RecompLauncher stops the process it started, this launcher: without this the game would go on alone, and its
    // saves could be copied while it still writes them. The first signal goes on to the game, which closes as from its
    // window (a second one would end it at once, so only one is passed on).
    inline std::atomic<pid_t> stopTarget{0};
    inline std::atomic<bool> stopAsked{false};
    static_assert(std::atomic<pid_t>::is_always_lock_free && std::atomic<bool>::is_always_lock_free);

    inline void passStopTo(pid_t game)
    {
        stopTarget.store(game);
        struct sigaction action{};
        action.sa_handler = [](int) {
            if (const pid_t target = stopTarget.load(); target > 0 && !stopAsked.exchange(true))
                ::kill(target, SIGTERM);
        };
        sigemptyset(&action.sa_mask);
        action.sa_flags = SA_RESTART;
        for (const int signal : {SIGTERM, SIGINT, SIGHUP})
            ::sigaction(signal, &action, nullptr);
    }
#endif

    inline const Release *choose(const fs::path &image, std::string &error)
    {
        auto extension = utf8(image.extension());
        for (char &ch : extension)
            if (ch >= 'A' && ch <= 'Z')
                ch = static_cast<char>(ch + ('a' - 'A'));
        if (extension != ".iso")
        {
            error = "Choose your Tales of the Abyss .iso file in RecompLauncher.";
            return nullptr;
        }
        if (!config::validSetting("Game", "Iso", utf8(image)))
        {
            error = "Use an absolute ISO path of at most 1024 bytes, without quotes or line breaks.";
            return nullptr;
        }
        const DiscInfo disc = inspectDisc(image);
        if (!disc.error.empty())
        {
            error = "Cannot use this disc image. " + disc.error;
            return nullptr;
        }
        const Release *chosen = releaseForSerial(disc.serial);
        if (!chosen)
            error = "Choose " + supportedReleases() + ".";
        return chosen;
    }

    inline std::string prepare(const fs::path &root, const fs::path &image, std::atomic<const Release *> &active,
                               bool (*running)())
    {
        if (root.empty())
            return "Cannot find the game folder.";
        std::string error;
        const Release *chosen = choose(image, error);
        if (!chosen)
            return error;
        // These would override the checked image or redirect the player's files outside the cloud save paths.
        for (const char *name : {"TOA_ISO", "TOA_DISC", "PS2X_DATA_DIR", "PS2X_MEMCARD_DIR"})
            if (const char *value = std::getenv(name); value && *value)
                return std::string("Remove ") + name + " from the launch options and try again.";
        active.store(chosen);
        if (running())
            return "Close the game before starting another copy.";
        const fs::path folder = root / chosen->discFolder;
        if (discFolderState(image, folder, nullptr, {chosen->files, chosen->fileCount}) != DiscFolderState::Current)
        {
            const auto result = extractDiscFiles(image, folder, chosen->files, chosen->fileCount, nullptr, nullptr, true);
            if (!result.ok)
                return "Could not prepare the game's files. " + result.error;
        }
        // Share the normal launcher's UTF-8 setting with standalone starts. Leave all other keys alone.
        const fs::path ini = root / "toa.ini";
        auto loaded = config::load(ini);
        if (!loaded.error.empty())
            return "Cannot read toa.ini. " + loaded.error;
        const std::string path = utf8(image);
        // A rejected duplicate could still be the last Iso line read by the game.
        const bool repair = std::any_of(loaded.rejected.begin(), loaded.rejected.end(),
                                        [](const auto &line) { return line.rfind("Game.Iso=", 0) == 0; });
        if ((repair || loaded.values["Game"]["Iso"] != path) && !config::save(ini, {{"Game", "Iso", path}}, error))
            return "Cannot save the disc image path in toa.ini. " + error;
        return {};
    }
}
