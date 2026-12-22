#pragma once

#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>

namespace toa::logs
{
    // Called on the reader thread after the exit footer and before the next game can start.
    // Keep the launcher's last/previous files intact even on read-only or full disks.
    inline bool archive(const std::filesystem::path &directory)
    {
        namespace fs = std::filesystem;
        const auto now = std::chrono::system_clock::now();
        const auto seconds = std::chrono::floor<std::chrono::seconds>(now);
        const auto stamp = std::chrono::system_clock::to_time_t(seconds);
        std::tm local{};
#ifdef _WIN32
        if (localtime_s(&local, &stamp) != 0)
#else
        if (!localtime_r(&stamp, &local))
#endif
            return false;
        char date[32];
        if (!std::strftime(date, sizeof(date), "%Y%m%d-%H%M%S", &local))
            return false;
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - seconds).count();
        const auto source = directory / "last_run.log";
        for (unsigned retry = 0; retry < 10; ++retry)
        {
            char name[64];
            std::snprintf(name, sizeof(name), "%s-%03d-%u-abyss.log", date, static_cast<int>(ms), retry);
            std::error_code ec;
            if (fs::copy_file(source, directory / name, fs::copy_options::none, ec))
                return true;
            if (ec != std::errc::file_exists)
                return false;
        }
        return false;
    }
}
