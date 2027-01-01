// The disc image check of the Play page: the serial in SYSTEM.CNF (ISO 9660), so a wrong image is caught before
// toa.exe boots it; and the game's files toa.exe needs, extracted from the player's image (no Python needed).
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>

namespace fs = std::filesystem;

namespace toa
{
    constexpr const char *kSerial = TOA_S("SLUS-21386");
    constexpr const char *kBootElf = TOA_S("SLUS_213.86");

    struct DiscInfo
    {
        bool exists = false;
        uint64_t size = 0;
        std::string serial; // "SLUS-21386", from BOOT2 in SYSTEM.CNF; empty when the image could not be read
        std::string volume; // the volume label
        std::string error;  // why the serial is missing
    };
    DiscInfo inspectDisc(const fs::path &image);

    // The folder with the game's files (disc\SLUS_213.86), searched from the program's folder upwards the way
    // toa.exe does (src/main.cpp findRoot). Empty when there is none.
    fs::path findDiscFolder(const fs::path &exeDir);

    // A file toa.exe needs from the disc and the SHA-1 (lower-case hex) it has on the retail disc. sha1Alt, when set, is
    // the one other digest accepted (SLUS_213.86 of an undubbed image made from the USA disc: one word differs, which
    // the recompiled code never reads).
    struct DiscFile
    {
        const char *name;
        const char *sha1;
        const char *sha1Alt = nullptr;
    };
    // True when `hex` is file's retail digest or its accepted other one.
    bool discDigestKnown(const DiscFile &file, const std::string &hex);
    // The 11 files of tools/disc.py extract (its FILES table): SLUS_213.86 is last, so a folder with it is complete.
    extern const DiscFile kRetailFiles[11];

    struct ExtractResult
    {
        bool ok = false;
        bool alreadyThere = false; // outDir already held SLUS_213.86: nothing was read or written
        std::string error;         // names the file or the folder; empty when ok
    };
    // Called before each file: index (0-based), how many there are, the file's name.
    using ExtractProgress = void (*)(void *context, int index, int count, const char *name);

    // Writes `files` from the disc image to outDir the way tools/disc.py extract does: the files in the disc's root
    // folder, else in the ISO 9660 volume inside TO7ROOT.CVM. Each goes to <name>.partial while its SHA-1 is taken;
    // the partial files are renamed only when every digest matches. On any mismatch or read / write error the partial
    // files are removed and no file is written. A folder that already has SLUS_213.86 is left as it is, unless
    // `replace` (a folder from another image, discFolderState Stale): then every file is extracted and checked the same
    // way and the old ones are swapped out only when all of them passed (a failed swap puts them back). A successful
    // extraction writes disc\image.stamp (the image and the ELF it gave).
    ExtractResult extractDiscFiles(const fs::path &image, const fs::path &outDir, const DiscFile *files, size_t count,
                                   ExtractProgress progress = nullptr, void *context = nullptr, bool replace = false);

    // The last entry of files must be the release's boot ELF.
    // Whether the disc folder's files come from `image`. Current: its stamp names this image (path, size, modified
    // time) and the folder's ELF as stamped; without such a stamp, the image's own SLUS_213.86 and the folder's have
    // the same known SHA-1 (the stamp is then written). Stale: another image's ELF, or one of the 11 files missing.
    // Unknown: the image or the folder's ELF cannot be read (nothing to do; the image check reports the image).
    // `why` (optional) gets a short reason for logs: "stamp", "content check, stamp written", "another image's ELF",
    // "a file is missing", "unreadable", "same as the last check".
    enum class DiscFolderState { Current, Stale, Unknown };
    DiscFolderState discFolderState(const fs::path &image, const fs::path &outDir, const char **why = nullptr,
                                    std::span<const DiscFile> files = kRetailFiles);

    // SHA-1 (FIPS 180-4), for the disc files' digests.
    class Sha1
    {
    public:
        Sha1();
        void update(const void *data, size_t size);
        std::string hex(); // finishes the hash
    private:
        void block(const unsigned char *p);
        uint32_t m_h[5];
        unsigned char m_buffer[64];
        uint64_t m_length = 0; // bytes
        size_t m_used = 0;
    };
}
