// quiver.h - a copy of the game that the Quiver launcher installed and keeps up to date. Quiver writes .quiver-version
// (the installed release) into the folder it installed the game in, and replaces the files itself on an update. Such a
// copy leaves updates to Quiver: the launcher's own check and install stay off (two updaters would fight over the same
// files), and the Tools page says so, with the release page.
#pragma once

#include <cstdlib>
#include <filesystem>
#include <string_view>
#include <system_error>

namespace toa::recomp
{
    inline bool managed()
    {
        const char *value = std::getenv("RECOMPLAUNCHER");
        return value && std::string_view(value) == "1";
    }
}

namespace toa::quiver
{
    constexpr const char *kVersionFile = ".quiver-version";
    // update::releasePage() on Windows; the hosts without the updater need it too (the unit test keeps them equal).
    constexpr const char *kReleasePage = "https://github.com/LostTheCodeInside/tales-of-the-abyss-rebirth-pc/releases/latest";

    // installDir: the folder that holds toa_launcher(.exe), or the macOS app. A folder of that name is not the file.
    inline bool manages(const std::filesystem::path &installDir)
    {
        std::error_code ec;
        return !installDir.empty() && std::filesystem::is_regular_file(installDir / kVersionFile, ec);
    }
}
