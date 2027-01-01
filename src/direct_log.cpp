// A direct launch can have no console at all. Capture both C and C++ output at the
// descriptor level. A separate reader drains the pipe even if the game crashes.
// Never compete with the launcher (it pipes both streams) or a user's redirects.
#include "direct_log.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif
#include "../launcher/util.h"
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>

namespace
{
#ifdef _WIN32
    bool unused(DWORD stream)
    {
        const HANDLE h = GetStdHandle(stream);
        DWORD mode;
        return !h || h == INVALID_HANDLE_VALUE ||
               (GetFileType(h) == FILE_TYPE_CHAR && !GetConsoleMode(h, &mode)); // NUL
    }

    int readBytes(int fd, char *p, int n) { return _read(fd, p, n); }
    int writeBytes(int fd, const char *p, int n) { return _write(fd, p, n); }
    long seekTo(int fd, long pos) { return _lseek(fd, pos, SEEK_SET); }
    bool shorten(int fd, long pos) { return _chsize_s(fd, pos) == 0; }
#else
    // Steam pipes the output of every game into its own log, where players never find it.
    // toa_launcher started from Steam hands the same environment down, but reads the pipe itself.
    bool steamPipe()
    {
        const char *id = std::getenv("SteamGameId");
        if (!id || !*id)
            return false;
        char path[48], name[32]{};
        std::snprintf(path, sizeof(path), "/proc/%d/comm", int(getppid()));
        const int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            return false;
        const ssize_t n = read(fd, name, sizeof(name) - 1);
        close(fd);
        return n > 0 && std::strncmp(name, "toa_launcher", 12) != 0;
    }

    bool unused(int fd)
    {
        struct stat info{}, sink{};
        if (fstat(fd, &info) != 0)
            return errno == EBADF;
        if ((S_ISFIFO(info.st_mode) || S_ISSOCK(info.st_mode)) && steamPipe())
            return true;
        return S_ISCHR(info.st_mode) && stat("/dev/null", &sink) == 0 && info.st_rdev == sink.st_rdev;
    }

    int readBytes(int fd, char *p, int n) { return int(read(fd, p, n)); }
    int writeBytes(int fd, const char *p, int n) { return int(write(fd, p, n)); }
    long seekTo(int fd, long pos) { return lseek(fd, pos, SEEK_SET); }
    bool shorten(int fd, long pos) { return ftruncate(fd, pos) == 0; }
#endif

    bool writeAll(int fd, const char *p, int n)
    {
        while (n > 0)
        {
            const int done = writeBytes(fd, p, n);
            if (done < 0 && errno == EINTR)
                continue;
            if (done <= 0)
                return false;
            p += done;
            n -= done;
        }
        return true;
    }

    // Keep the recent half on overflow so a late crash still leaves its final lines.
    // Only unbuffered system calls in the reader, also safe after fork.
    constexpr long limit = 16L << 20;
    bool compact(int fd, long &length)
    {
        char buf[16384];
        long dst = 0;
        for (long src = limit / 2; src < length;)
        {
            if (seekTo(fd, src) < 0)
                return false;
            const int n = readBytes(fd, buf, sizeof(buf));
            if (n <= 0 || seekTo(fd, dst) < 0 || !writeAll(fd, buf, n))
                return false;
            dst += n;
            src += n;
        }
        length = dst;
        return shorten(fd, dst);
    }

    void drain(int input, int output)
    {
        char buf[16384];
        long length = 0;
        bool ok = true;
        for (;;)
        {
            const int n = readBytes(input, buf, sizeof(buf));
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                return;
            if (!ok)
                continue; // disk full: keep draining so the game never gets a broken pipe
            if (length + n > limit)
                ok = compact(output, length);
            ok = ok && writeAll(output, buf, n);
            length += n;
        }
    }

    // Create a fresh file before moving the previous log. Never truncate a link.
    int newLog()
    {
        const fs::path dir = toa::exeDirectory();
        if (dir.empty())
            return -1;
        const fs::path logs = dir / "logs", last = logs / "last_run.log", previous = logs / "previous_run.log";
        std::error_code ec;
        fs::create_directory(logs, ec);
        if (ec || !fs::is_directory(fs::symlink_status(logs, ec)))
            return -1;
        const auto status = fs::symlink_status(last, ec);
        if (!fs::is_regular_file(status) && status.type() != fs::file_type::not_found)
            return -1;
#ifdef _WIN32
        const auto temp = logs / (".run-" + std::to_string(GetCurrentProcessId()));
        const HANDLE file = CreateFileW(temp.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                        nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE)
            return -1;
        const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(file), _O_RDWR | _O_BINARY);
        if (fd < 0)
        {
            CloseHandle(file);
            fs::remove(temp, ec);
            return -1;
        }
#else
        const auto temp = logs / (".run-" + std::to_string(getpid()));
        const int fd = open(temp.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0)
            return -1;
#endif
        ec.clear();
        if (fs::is_regular_file(status))
            fs::rename(last, previous, ec);
        if (!ec)
            fs::rename(temp, last, ec);
        if (!ec)
            return fd;
#ifdef _WIN32
        _close(fd);
#else
        close(fd);
#endif
        fs::remove(temp, ec);
        return -1;
    }

#ifdef _WIN32
    // Only the read end and the log are inherited. In particular, a copy of the
    // write end here would prevent EOF after a crash.
    bool reader(int input, int output)
    {
        wchar_t exe[32768];
        const DWORD n = GetModuleFileNameW(nullptr, exe, 32768);
        if (!n || n >= 32768)
            return false;
        HANDLE handles[] = {reinterpret_cast<HANDLE>(_get_osfhandle(input)), reinterpret_cast<HANDLE>(_get_osfhandle(output))};
        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        auto *attrs = static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(HeapAlloc(GetProcessHeap(), 0, bytes));
        if (!attrs)
            return false;
        bool started = false;
        if (InitializeProcThreadAttributeList(attrs, 1, 0, &bytes))
        {
            STARTUPINFOEXW si{};
            si.StartupInfo.cb = sizeof(si);
            si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
            si.StartupInfo.hStdInput = handles[0];
            si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = handles[1];
            si.lpAttributeList = attrs;
            PROCESS_INFORMATION pi{};
            wchar_t command[] = L"toa --direct-log-reader";
            if (SetHandleInformation(handles[0], HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) &&
                SetHandleInformation(handles[1], HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) &&
                UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, sizeof(handles), nullptr, nullptr) &&
                CreateProcessW(exe, command, nullptr, nullptr, TRUE, CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                               nullptr, nullptr, &si.StartupInfo, &pi))
            {
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
                started = true;
            }
            DeleteProcThreadAttributeList(attrs);
        }
        HeapFree(GetProcessHeap(), 0, attrs);
        return started;
    }
#endif
}

void toa::startDirectLog(int argc, char **argv) noexcept
try
{
#ifdef _WIN32
    if (argc == 2 && std::strcmp(argv[1], "--direct-log-reader") == 0 &&
        GetFileType(GetStdHandle(STD_INPUT_HANDLE)) == FILE_TYPE_PIPE &&
        GetFileType(GetStdHandle(STD_OUTPUT_HANDLE)) == FILE_TYPE_DISK)
    {
        _setmode(0, _O_BINARY);
        _setmode(1, _O_BINARY);
        drain(0, 1);
        std::_Exit(0);
    }
    DWORD consoleMode;
    if (GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &consoleMode) ||
        !unused(STD_OUTPUT_HANDLE) || !unused(STD_ERROR_HANDLE))
        return;
#else
    (void)argc;
    (void)argv;
    if (isatty(0) || !unused(1) || !unused(2))
        return;
#endif
    if (std::getenv("RL_SESSION"))
        return;
#ifdef _WIN32
    // The CRT gives a stream with no console descriptor -2. Reopen before _dup2.
    FILE *sink;
    if (freopen_s(&sink, "NUL", "w", stdout) || freopen_s(&sink, "NUL", "w", stderr))
        return;
#else
    // Reserve missing stdio descriptors so neither pipe end nor the file can alias them.
    for (int i = 0; i <= 2; ++i)
        if (fcntl(i, F_GETFD) < 0 && open("/dev/null", O_RDWR) != i)
            return;
#endif
    const int file = newLog();
    if (file < 0)
        return;
    int ends[2];
#ifdef _WIN32
    if (_pipe(ends, 65536, _O_BINARY | _O_NOINHERIT) == 0)
    {
        if (reader(ends[0], file))
        {
            for (FILE *stream : {stdout, stderr})
            {
                const int fd = _fileno(stream);
                if (_dup2(ends[1], fd) == 0)
                    SetHandleInformation(reinterpret_cast<HANDLE>(_get_osfhandle(fd)), HANDLE_FLAG_INHERIT, 0);
            }
        }
        _close(ends[0]);
        _close(ends[1]);
    }
    _close(file);
#else
    if (pipe(ends) == 0)
    {
        const pid_t pid = fork();
        if (pid == 0)
        {
            close(ends[1]);
            close(0);
            close(1);
            close(2);
            drain(ends[0], file);
            _exit(0);
        }
        if (pid > 0)
        {
            for (int fd : {1, 2})
                if (dup2(ends[1], fd) >= 0)
                    fcntl(fd, F_SETFD, FD_CLOEXEC);
        }
        close(ends[0]);
        close(ends[1]);
    }
    close(file);
#endif
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
}
catch (...)
{
    // Logging must never prevent startup.
}
