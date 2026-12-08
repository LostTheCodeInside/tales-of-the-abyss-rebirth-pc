// Texture pack import of the launcher: copies the .png / .dds files of a .zip or a folder into
// textures/SLUS-21386/replacements, keeping subfolders. Portable (Windows, Linux, macOS); the zip reader is our own
// (stored and deflate entries, ZIP64), so no archive tool or library is needed.
//
// Safety: an entry with "..", an absolute path, a drive, a device name or a control character refuses the whole zip;
// links (zip symlink entries, links in a folder) are skipped, never followed; only .png and .dds are taken; sizes are
// capped; every file is written to a staging folder and checked (size, and CRC-32 for zip entries) before anything
// in replacements changes. Then two rename phases: every file the pack replaces moves to .import-tmp/old, then the new
// files move in; any failure moves everything back, so replacements is either all old or all new. A move the OS
// refuses for a moment (antivirus, an indexer holding the file) is retried 5 times, 100 ms apart. A journal in the
// staging folder lets recover() finish the undo after a crash or a killed launcher.
#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace toa::texpack
{
    constexpr uint64_t kMaxFileBytes = 512ull << 20;  // one texture
    constexpr uint64_t kMaxTotalBytes = 32ull << 30;  // one import
    constexpr size_t kMaxFiles = 200000;              // texture files in one import
    constexpr size_t kMaxZipEntries = 1000000;        // all entries of a zip, textures or not
    constexpr uint64_t kSpareBytes = 256ull << 20;    // free space kept beside the import

    struct Entry
    {
        std::string rel;           // destination below replacements, '/'-separated, checked
        fs::path source;           // folder import: the file
        uint64_t size = 0;         // bytes the file has (zip: uncompressed)
        uint64_t compressed = 0;   // zip only
        uint64_t localOffset = 0;  // zip only: offset of the local header
        uint32_t crc = 0;          // zip only
        uint16_t method = 0;       // zip only: 0 stored, 8 deflate
    };

    struct Plan
    {
        bool zip = false;
        fs::path source;
        std::string name;          // the zip's or folder's name, for the page
        std::vector<Entry> entries;
        uint64_t bytes = 0;        // sum of entries' sizes
        size_t skipped = 0;        // files left out: not .png / .dds, or links
        size_t replace = 0;        // entries whose destination exists already
    };

    struct Result
    {
        size_t copied = 0;         // files now in replacements from this import
        size_t replaced = 0;       // of those, files that replaced one with the same name
    };

    // Shared with the page while run() works (any thread may read it); cancel stops the copy between files and inside
    // a file (staging only: once the renames start the import finishes or rolls back).
    struct Progress
    {
        std::atomic<uint64_t> files{0}, filesTotal{0}, bytes{0}, bytesTotal{0};
        std::atomic<bool> cancel{false};
        std::atomic<bool> placing{false}; // staging done, the renames run: cancel no longer applies
    };

    // Reads source (a .zip when zip, else a folder) and checks it; texRoot is textures/SLUS-21386 (replacements sits
    // inside it). Writes nothing. False with a message for the page when the source is refused.
    bool scan(const fs::path &source, bool zip, const fs::path &texRoot, Plan &plan, std::string &error);

    // Copies plan's files: textures/SLUS-21386/.import-tmp/new first (each file checked), then the two rename phases
    // (see the top). On false nothing in replacements changed, unless error says some old files could not be moved
    // back: they then stay in .import-tmp/old and recover() retries at the next launcher start.
    bool run(const Plan &plan, const fs::path &texRoot, Result &result, std::string &error, Progress *progress = nullptr);

    // At launcher start (nothing else writing the textures folder): undoes an import a crash left between its renames
    // (journal present), then deletes .import-tmp. note gets a line for the log when something was done; false when
    // old files could not be moved back (.import-tmp is kept then).
    bool recover(const fs::path &texRoot, std::string &note);

    // An interrupted import's .import-tmp is still there (recover() could not finish, or an import runs now).
    bool interrupted(const fs::path &texRoot);

    // The player's way out when recover() cannot finish (a damaged journal, a file that stays locked): puts back what
    // it can (journal undo when readable, then every old/<rel> whose place is empty), moves the old files that still
    // cannot go back to textures/SLUS-21386/import-leftovers*, then deletes .import-tmp. message is for the page; false
    // keeps .import-tmp (nothing is ever deleted that has no copy in place).
    bool discard(const fs::path &texRoot, std::string &message);

    // Replacement pictures (.png / .dds, any depth) in folder, at most 200000 entries looked at; cached for 30 s per
    // folder unless fresh. forgetCount() makes the next call walk again (after an import or Open folder).
    struct Count
    {
        uint64_t files = 0;
        bool capped = false;
    };
    Count countFiles(const fs::path &folder, bool fresh = false);
    void forgetCount();

    // The checked relative path (exposed for the unit test): splits on '/' and '\\', false for "..", ".", empty
    // parts, a leading separator, a drive, a device name or a part validFileName refuses.
    bool cleanRelative(std::string_view raw, std::vector<std::string> &parts);
}
