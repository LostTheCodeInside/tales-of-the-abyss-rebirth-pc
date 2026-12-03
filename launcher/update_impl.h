// update_impl.h - the updater's parts both systems share (update_common.cpp) and the few each system provides
// (update_win.cpp on Windows): HTTPS, SHA-256, the signature check, tar and the file replace.
#pragma once
#include "update.h"
#include <filesystem>
#include <chrono>
#include <map>
#include <string>
#include <vector>

namespace update
{
    namespace fs = std::filesystem;

    extern const char *const kRepo; // GitHub: where releases are published
    constexpr const char *kSums = "SHA256SUMS.txt";
    constexpr const char *kManifest = "update-manifest.txt";

    // ---- text (update_common.cpp) ----
    std::vector<int> versionParts(const std::string &v); // "v0.12.3" -> {0, 12, 3}; a suffix ("-rc1") is ignored
    std::string withoutV(const std::string &tag);
    std::string jsonField(const std::string &json, const char *key); // a string value of the outermost object
    // the SHA-256 (lowercase hex) SHA256SUMS.txt lists for name ("hash  name" lines), empty if none
    std::string listedHash(const std::string &sums, const std::string &name);
    std::string hex(const unsigned char *bytes, size_t count);
    std::string changelogVersion(const std::string &text); // the newest "## 1.2.3" of a CHANGELOG.md
    // The release's notes in GitHub's JSON ("body", markdown) as plain text: "### " headings, "- " bullets and
    // paragraphs; links keep their text, emphasis, code marks, images and HTML tags go, control and invisible
    // characters too; at most maxBytes of UTF-8, cut at a line. Still untrusted: only ever drawn as text.
    std::string releaseNotes(const std::string &json, size_t maxBytes);

    // ---- the package (update_common.cpp) ----
    // A path a release may replace ("toa.exe", "launcher-ui/js/app.js"): '/' separated, plain names only.
    bool allowed(const std::string &rel);
    // A path in the zip the update leaves out (shadercache/: the game's own cache, never touched).
    bool skipped(const std::string &rel);
    // update-manifest.txt ("<sha256>  <path>" lines) -> path -> hash; false (and why) on any bad line, a path
    // that is not allowed, or a duplicate.
    bool parseManifest(const std::string &text, std::map<std::string, std::string> &files, std::string &error);
    // `tar -tvf` output (bsdtar's ls-like lines, exactly 9 fields: mode links uid gid size month day time-or-year name;
    // allowed names have no spaces) -> the names, one per line, and the unpacked size; false on any other line (a link
    // shows "name -> target" / "name link to target", a name with a space has more fields), a mode that is not a
    // plain file or folder, or a file over the cap.
    bool verboseListing(const std::string &tvf, std::string &names, unsigned long long &bytes, std::string &error);
    // `tar -tf` output: every entry must be the manifest, a listed file, a folder of one, or skipped; false (and
    // the first bad entry) otherwise ("..", absolute, drive, backslash, ':' and the like never pass allowed()).
    bool checkListing(const std::string &listing, const std::map<std::string, std::string> &files, std::string &error);
    // staging after the unpack: exactly the manifest's files (plus the manifest), plain files and folders only, each
    // with its listed SHA-256.
    bool checkStaging(const fs::path &staging, const std::map<std::string, std::string> &files, std::string &error);
    // The installed files under the folders a release owns (launcher-ui/, resources/, licenses/) that the new
    // release no longer has, compared without case (Windows): they go with the swap (kept as .old until committed).
    std::vector<std::string> staleFiles(const fs::path &dir, const std::map<std::string, std::string> &files);
    // One step of the swap, as the journal (update-state/swap.json) records it before the first file moves.
    struct Step
    {
        std::string rel;
        bool had = false;    // a file was there before (it is <rel>.old until the swap is committed)
        bool remove = false; // a stale file: out, no new one
    };
    // The journal: "swapping" with every step before the first rename, "committed" after the last one.
    std::string journalText(const std::string &state, const std::vector<Step> &steps);
    bool parseJournal(const std::string &text, std::string &state, std::vector<Step> &steps);
    // Swaps the staged files in (each old file renamed to .old, then the new one moved in; the launcher last) and
    // the stale ones out, under the journal in work; on any failure every file goes back as it was.
    bool swapIn(const fs::path &dir, const fs::path &work, const std::map<std::string, std::string> &files,
                const std::vector<std::string> &stale, std::string &error);
    // Puts every step of the journal back (newest first); false if a file could not be restored.
    bool undoSteps(const fs::path &dir, const std::vector<Step> &steps);
    // The folders a release writes into (the tree roots and every folder under them) must be plain folders, and
    // everything in them a plain file or folder: no junction, link or other reparse point anywhere.
    bool plainTrees(const fs::path &dir, std::string &error);

    // ---- the system's parts (update_win.cpp) ----
    namespace sys
    {
        // GET https://api.github.com<path> (api) or https://github.com<path>, redirects followed (HTTPS only). The
        // body of a 200 goes to body (at most cap bytes) or, with file, to that file with its SHA-256 (hex) in sha.
        // false when the request failed, timed out or broke off; status = the HTTP status (0 if none).
        // deadline: the whole request (redirects included) ends by then.
        bool get(bool api, const std::string &path, long long cap, int &status, std::string *body,
                 const fs::path *file, std::string *sha, Progress *progress, std::chrono::steady_clock::time_point deadline);
        // sigBase64: the 64-byte ECDSA P-256 signature (r, s) of data's SHA-256, by the compiled-in release key.
        bool signatureOk(const std::string &data, const std::string &sigBase64);
        bool sha256File(const fs::path &file, std::string &sha);
        std::string sha256(const std::string &data);
        // Holds file open for reading with no writer or deleter allowed (Windows share mode) until release().
        void *hold(const fs::path &file);
        void release(void *handle);
        // The system's tar (Windows 10 1803 and later: %SystemRoot%\System32\tar.exe, libarchive): list a zip's
        // entries (`tar -tvf`), or unpack it into dest without the skipped folders.
        // tar.exe ends at the deadline at the latest (its job is killed, so a blocked read returns too).
        bool tarList(const fs::path &zip, std::string &listing, std::string &error, std::chrono::steady_clock::time_point deadline);
        bool tarExtract(const fs::path &zip, const fs::path &dest, std::string &error, std::chrono::steady_clock::time_point deadline);
        // Forces a written file's data to the disk (FlushFileBuffers / fsync) before it is renamed into place.
        bool flush(const fs::path &file);
        // Moves from over to (to may exist), written through to the disk: false if it can't be done.
        bool replace(const fs::path &from, const fs::path &to);
        // The compiled-in release key is a real one (not the all-zero placeholder), or test mode is on.
        bool keyReady();
        // Test mode (a local test server and its own key; builds with TOA_UPDATE_TESTING only) is on.
        bool testMode();
    }
}
