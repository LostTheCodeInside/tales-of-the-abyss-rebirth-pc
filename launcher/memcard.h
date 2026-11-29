// What a memory card image (memcards\Mcd001.ps2: 8 MB, 528-byte pages with ECC, the layout of the runtime and
// PCSX2) holds: the saves in its root folder with their titles from icon.sys; and the format of a blank card.
#pragma once

#include <cstdint>
#include <ctime>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace toa
{
    constexpr uint64_t kCardImageSize = 16384u * 528u; // 8,650,752 bytes

    struct CardSave
    {
        std::string folder;   // "BASLUS-21386..."
        std::string title;    // icon.sys, first line
        std::string subtitle; // icon.sys, second line
        std::string modified; // ISO 8601 in Japan time, the PS2 clock's: "2026-11-01T19:59:00+09:00"
        uint64_t bytes = 0;
    };

    struct CardInfo
    {
        bool formatted = false;
        bool blank = false; // never formatted (all 0xFF): the game reports no memory card
        uint64_t freeBytes = 0;
        uint64_t capacityBytes = 0; // the clusters saves can use
        std::vector<CardSave> saves;
        std::string error; // the image is neither blank nor a readable card
    };
    CardInfo readCard(const fs::path &image);

    // A formatted, empty card (what a format leaves: superblock, indirect FAT, FAT and a root folder with "." and ".."),
    // byte for byte what tools/mcformat.py writes for the same time. `now` is the folders' creation time.
    std::vector<unsigned char> formattedCardImage(const std::tm &now);
    // Formats `image` when it is blank (all 0xFF, kCardImageSize bytes: nothing to lose); a card holding anything else is
    // refused. The new image goes to a temporary file that is renamed over it; on an error the card is left as it was.
    bool formatBlankCard(const fs::path &image, std::string &error);
}
