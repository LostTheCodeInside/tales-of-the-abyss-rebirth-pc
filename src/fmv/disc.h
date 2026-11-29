#pragma once
// A file inside one of the disc's CRI CVM archives, read straight from the user's disc image: a CVM holds a plain
// ISO9660 image at +0x1800 with every file in its root (docs/findings/001).
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace toa::fmv
{
    struct DiscFile
    {
        uint64_t offset = 0; // bytes from the start of the disc image
        uint64_t size = 0;
    };

    // Finds `name` (case-insensitive, without the ";1" version) in the root of the archive `cvm`, itself in the root
    // of `image`. On failure returns false and says why in `error`.
    bool findCvmFile(const std::filesystem::path &image, std::string_view cvm, std::string_view name, DiscFile &file,
                     std::string &error);
}
