// Small helpers of the launcher: text conversion, file facts, atomic writes, SHA-256 (util.cpp on Windows,
// macos/util_posix.cpp on macOS).
#pragma once

#ifdef _WIN32
#include <windows.h>
#endif

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace fs = std::filesystem;

namespace toa
{
#ifdef _WIN32
#define TOA_SEP "\\" // the path separator in messages
    using SystemError = DWORD;
#else
#define TOA_SEP "/"
    using SystemError = int;
#endif
    std::wstring widen(std::string_view utf8);
    std::string narrow(std::wstring_view wide);
    std::string utf8(const fs::path &path);
    fs::path pathFromUtf8(std::string_view text);
    // Bytes another program wrote (toa.exe's log): kept when they are UTF-8, else read in the ANSI code page.
    std::string bytesToUtf8(std::string_view bytes);
    // The system's message for an error code, without the trailing line break.
    std::string systemMessage(SystemError code);
    // The error of the last failed system call (GetLastError, errno).
    SystemError lastSystemError();
    // True when text is well-formed UTF-8.
    bool validUtf8(std::string_view text);
    // from replaces to (replace) or moves only when to does not exist yet, flushed through to the disk.
    bool moveFile(const fs::path &from, const fs::path &to, bool replace);
    bool deleteFile(const fs::path &path);

    // The folder of this program.
    fs::path exeDirectory();
#ifdef _WIN32
    // A known folder (FOLDERID_LocalAppData, FOLDERID_Desktop); empty when Windows has none.
    fs::path knownFolder(const GUID &id);
#else
    // Shift-JIS bytes to UTF-8, full-width letters made plain, trailing spaces dropped (memory card titles).
    std::string fromShiftJisHalfwidth(std::string_view bytes);
#endif

    struct FileInfo
    {
        bool exists = false;
        bool directory = false;
        uint64_t size = 0;
        int64_t modifiedMs = 0; // Unix time in milliseconds
    };
    FileInfo fileInfo(const fs::path &path);

    // data replaces path in one step: a temporary file next to it, flushed, then renamed over it. A crash in between
    // leaves either the old or the new file, never a part.
    bool writeFileAtomic(const fs::path &path, std::string_view data, std::string &error);
    std::optional<std::string> readFile(const fs::path &path, uint64_t limit, std::string &error);

    // Incremental SHA-256 (CNG).
    class Sha256
    {
    public:
        Sha256();
        ~Sha256();
        Sha256(const Sha256 &) = delete;
        Sha256 &operator=(const Sha256 &) = delete;
        bool ok() const { return m_hash != nullptr; }
        void update(const void *data, size_t size);
        std::string hex(); // finishes the hash
    private:
        void *m_hash = nullptr; // BCRYPT_HASH_HANDLE
    };

    // The SHA-256 of a file, streamed; nullopt (with error) when it cannot be read.
    std::optional<std::string> hashFile(const fs::path &path, std::string &error, uint64_t *size = nullptr);

    // Copies source to target (creating its folder) and checks the copy: the source's hash is taken while it is
    // read, the target is read back and must hash the same. Returns the hash.
    std::optional<std::string> copyVerified(const fs::path &source, const fs::path &target, std::string &error);

    // A plain file or folder name: no separators, no "." or "..", no drive, stream or wildcard syntax, no device name.
    bool validFileName(std::string_view name);
    // directory / name for a validFileName that stays directly inside directory once Windows has normalised it: the
    // page's names go through this before they touch the disk.
    std::optional<fs::path> childPath(const fs::path &directory, std::string_view name);

    // Local time as "2026-11-01_20-31-05" (backup folder names).
    std::string timestampName();
    // Size of every file under a folder.
    uint64_t folderSize(const fs::path &directory, uint64_t *files = nullptr);
}
