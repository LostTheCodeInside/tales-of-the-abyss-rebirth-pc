#pragma once
// The size cap of the AI texture cache when the player has not chosen one (toa.ini [Display] NativeTexCacheMB missing or "auto"), from the internal resolution and the room on the
// cache's drive. Header-only and shared by toa.exe (src/main.cpp) and the launcher (cacheInfo), so the settings page lights the size that really applies.
#include <cstdint>
#include <filesystem>
#include <system_error>

namespace toa::tex_cache_size
{
    constexpr uint32_t kSmallMB = 2048u, kMostGB = 64u; // the setting ends at 64 GB
    constexpr uint64_t kSlack = 16ull << 20u;
    constexpr uint64_t kKeepFree = 20ull << 30u; // what a larger default has to leave free on the drive once it is full

    struct Room
    {
        uint64_t held = 0; // bytes the cache folder holds now
        uint64_t free = 0; // bytes free on its drive
        bool known = false; // the drive's answer could be read
    };

    // Scale 1 and 2: 2 GB, 3: 4 GB, 4 and up: 8 GB (all textures of the disc are about 1.1 / 2.3 / 3.9 GB at Scale 2 / 3 / 4, and the preparation stops at 70 / 90 % of the cap).
    // The larger ones only when kKeepFree stays free after the cache has filled up: held + free does not change while it fills, so the answer stays the same meanwhile.
    // Never under what the folder holds, in whole GB: a default must not throw textures away that took hours (another monitor with a lower Scale, a drive that filled up),
    // and it asks for no more room than they have already. A folder at its cap holds a few small files beside the textures, hence kSlack: else the size would grow by 1 GB at every start.
    inline uint32_t defaultMB(int scale, const Room &room)
    {
        uint32_t mb = scale >= 4 ? 8192u : scale == 3 ? 4096u : kSmallMB;
        if (mb > kSmallMB && (!room.known || room.held + room.free < (static_cast<uint64_t>(mb) << 20u) + kKeepFree))
            mb = kSmallMB;
        uint32_t gb = 1u;
        while (gb < kMostGB && room.held > (static_cast<uint64_t>(gb) << 30u) + kSlack)
            ++gb;
        return mb < gb * 1024u ? gb * 1024u : mb;
    }

    // The folder may not exist yet: then the nearest folder above it that does. Never throws.
    inline Room roomOf(const std::filesystem::path &cache)
    {
        namespace fs = std::filesystem;
        Room room;
        std::error_code error;
        for (fs::directory_iterator it(cache, error), end; !error && it != end; it.increment(error))
        {
            std::error_code sizeError;
            if (it->is_regular_file(sizeError) && !sizeError)
                if (const uint64_t size = it->file_size(sizeError); !sizeError)
                    room.held += size;
        }
        fs::path probe = cache;
        while (!probe.empty() && !fs::exists(probe, error) && probe.has_parent_path() && probe.parent_path() != probe)
            probe = probe.parent_path();
        error.clear();
        const fs::space_info space = fs::space(probe.empty() ? fs::path(".") : probe, error);
        room.known = !error;
        room.free = error ? 0u : static_cast<uint64_t>(space.available);
        return room;
    }
}
