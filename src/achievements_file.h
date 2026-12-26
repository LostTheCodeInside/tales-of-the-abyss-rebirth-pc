#pragma once
// Reading and writing achievements.json (achievements_store.h): the lock between two games, the copy, the damaged file.
#include "achievements_store.h"

#include "ps2x/iop/toasave.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace toa::achievements
{
    struct Files
    {
        std::filesystem::path main, copy, damaged, lock;
        explicit Files(const std::filesystem::path &folder)
            : main(folder / "achievements.json"), copy(folder / "achievements.bak.json"),
              damaged(folder / "achievements.damaged.json"), lock(folder / "achievements.lock")
        {
        }
    };

    // Held while one game reads, joins and writes. A game that ended without letting go holds nothing (the system does).
    class FileLock
    {
    public:
        explicit FileLock(const std::filesystem::path &path, std::chrono::milliseconds wait = std::chrono::milliseconds(2000))
        {
            const auto end = std::chrono::steady_clock::now() + wait;
            do
            {
                if (attempt(path))
                    return;
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            } while (std::chrono::steady_clock::now() < end);
        }
        FileLock(const FileLock &) = delete;
        FileLock &operator=(const FileLock &) = delete;
#if defined(_WIN32)
        ~FileLock()
        {
            if (m_file != INVALID_HANDLE_VALUE)
                CloseHandle(m_file);
        }
        [[nodiscard]] bool held() const { return m_file != INVALID_HANDLE_VALUE; }

    private:
        bool attempt(const std::filesystem::path &path)
        {
            m_file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr); // no sharing
            return held();
        }
        HANDLE m_file = INVALID_HANDLE_VALUE;
#else
        ~FileLock()
        {
            if (m_file >= 0)
                ::close(m_file);
        }
        [[nodiscard]] bool held() const { return m_file >= 0; }

    private:
        bool attempt(const std::filesystem::path &path)
        {
            const int file = ::open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
            if (file < 0)
                return false;
            if (::flock(file, LOCK_EX | LOCK_NB) != 0)
            {
                ::close(file);
                return false;
            }
            m_file = file;
            return true;
        }
        int m_file = -1;
#endif
    };

    enum class Read : uint8_t
    {
        Missing,
        Ok,
        Damaged,
        Unknown,    // a newer build's, not understood
        Unreadable, // there, but no access
    };

    inline Read readFile(const std::filesystem::path &path, Data &out, std::string *text = nullptr)
    {
        out = Data{};
        std::error_code ec;
        const auto type = std::filesystem::status(path, ec).type();
        if (type == std::filesystem::file_type::not_found)
            return Read::Missing;
        if (ec || type != std::filesystem::file_type::regular)
            return Read::Unreadable;
        const auto size = std::filesystem::file_size(path, ec);
        if (ec)
            return Read::Unreadable;
        if (size > kMaxFileBytes)
            return Read::Damaged;
        std::string bytes(static_cast<size_t>(size), '\0');
        std::ifstream in(path, std::ios::binary);
        if (!in.read(bytes.data(), static_cast<std::streamsize>(bytes.size())) && size != 0u)
            return Read::Unreadable;
        const Parsed parsed = parse(bytes, out);
        if (parsed != Parsed::Ok)
        {
            out = Data{};
            return parsed == Parsed::Unknown ? Read::Unknown : Read::Damaged;
        }
        if (text)
            *text = std::move(bytes);
        return Read::Ok;
    }

    struct Sync
    {
        bool written = false;  // the file holds everything of `data` now
        bool never = false;    // it must not be written in this run (no access, or a newer build's)
        Data data;             // file and memory joined
        std::string note;      // for the log, once
    };

    // File and memory into one, and back to the disk. Any one thread at a time. copyToo: keep the file as it was as
    // achievements.bak.json first (once per run). write = false: only read (the start of the game).
    inline Sync sync(const Files &files, const Data &mine, bool copyToo, bool write)
    {
        Sync out;
        out.data = mine;
        std::error_code ec;
        if (write)
            std::filesystem::create_directories(files.main.parent_path(), ec);
        // Without a lock (a folder without write access) the file can still be read.
        const FileLock lock(files.lock, write ? std::chrono::milliseconds(2000) : std::chrono::milliseconds(200));
        Data disk;
        std::string text;
        Read read = readFile(files.main, disk, &text);
        if (read == Read::Unreadable || read == Read::Unknown)
        {
            out.never = true;
            out.note = read == Read::Unknown ? "achievements.json is from a newer version: it is left as it is, new ones count for this run only"
                                             : "achievements.json could not be read: it is left as it is, new ones count for this run only";
            return out;
        }
        bool use = read == Read::Ok;
        if (read != Read::Ok)
        {
            const bool copy = readFile(files.copy, disk, nullptr) == Read::Ok;
            if (read == Read::Damaged)
            {
                out.note = copy ? "achievements.json is damaged: the copy from an earlier start is used" : "achievements.json is damaged and there is no copy: it starts again empty";
                if (lock.held())
                {
                    std::string why;
                    if (!ps2x::toasave::renameDurable(files.main, files.damaged, why))
                    {
                        out.never = true; // it cannot be put aside, so it must not be written over
                        out.note += " (" + why + ")";
                    }
                }
            }
            else if (copy)
                out.note = "achievements.json is missing: the copy from an earlier start is used";
            use = copy;
        }
        if (use)
        {
            out.data.root = disk.root;
            join(out.data, disk);
        }
        if (!write || out.never)
            return out;
        if (!lock.held())
        {
            out.note = "achievements.json could not be written (another game holds it, or there is no write access): it is tried again";
            return out;
        }
        const std::string next = format(out.data);
        std::string why;
        if (read == Read::Ok && next == text)
        {
            out.written = true;
            return out;
        }
        if (copyToo && read == Read::Ok &&
            !ps2x::toasave::writeAtomic(files.copy, std::vector<uint8_t>(text.begin(), text.end()), why))
            out.note = "the copy of achievements.json could not be written (" + why + ")";
        out.written = ps2x::toasave::writeAtomic(files.main, std::vector<uint8_t>(next.begin(), next.end()), why);
        if (!out.written)
            out.note = "achievements.json could not be written (" + why + "): it is tried again";
        return out;
    }
}
