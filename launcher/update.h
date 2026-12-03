// update.h - the launcher's updates from GitHub releases: the check, and the signed download and install
// (update_common.cpp, the system's parts in update_win.cpp). Both block: the launcher runs them on a worker thread.
#pragma once
#include <atomic>
#include <filesystem>
#include <string>

namespace update
{
    // The updater's work folder in the game folder (download, unpacked files, the swap journal) and the file that
    // marks it as the updater's own: a folder of that name without it is the player's and never touched.
    constexpr const char *kStateDir = "update-state";
    constexpr const char *kMarker = "toa-update-state";
    // What an install is doing (Phase), and the download's bytes.
    struct Progress
    {
        std::atomic<int> phase{0};
        std::atomic<long long> done{0}, total{0};
        // Gate: the install claims it before it replaces files, the window before it closes; whoever comes second
        // gives way, so the launcher never exits in the middle of the swap.
        std::atomic<int> gate{0};
    };
    enum Phase
    {
        kDownload,
        kCheck,
        kReplace
    };
    enum Gate
    {
        kIdle,
        kClosing,
        kReplacing
    };

    // The latest release's tag ("v0.2.0"; empty when nothing is released yet) and its notes as plain text (UTF-8, at
    // most 4 KB, empty when it has none). false with the reason in error when GitHub could not be asked.
    bool latest(std::string &tag, std::string &notes, std::string &error);
    // Is version a newer than b? ("v0.12.3" vs "0.12.2"; numbers only, a suffix such as "-rc1" is ignored)
    bool newer(const std::string &a, const std::string &b);
    // A tag the launcher accepts: v1.2.3 style, short, plain characters.
    bool validTag(const std::string &tag);

    // Downloads, checks and installs release `tag` over the files in dir: true when the new files are in place
    // (start the new launcher); false with the reason in error, and every file as it was.
    bool install(const std::filesystem::path &dir, const std::string &tag, Progress &progress, std::string &error);
    // At start: deletes what an install left behind (the .old files, the update folder) or, after an install that
    // was cut off, puts the old files back. false while some of it is still in use (the old launcher still closing).
    bool cleanup(const std::filesystem::path &dir);
    // A release key is compiled in (release_key.inc holds a real point; or the test key in a test build). false in a
    // build made before the key exists: the launcher then neither checks nor installs, it points to the release page.
    bool configured();
    // The release page, for installing by hand.
    std::string releasePage();

    // Test log (TOA_UPDATE_LOG=<file>): one line per step. Never a key, a token or a path outside the game folder.
    void log(const char *format, ...);
}
