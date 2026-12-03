// update_win.cpp - the Windows parts of the launcher's updates (update_common.cpp has the rest): WinHTTP over HTTPS,
// BCrypt for SHA-256 and the ECDSA P-256 signature check with the public key compiled in (release_key.inc), the
// system's tar.exe, and the file replace.
#include "update_impl.h"
#include <windows.h>
#include <bcrypt.h>
#include <wincrypt.h>
#include <winhttp.h>
#include <cctype>
#include <cstdio>
#include <cwchar>
#include <vector>

#include "release_key.inc"

namespace update::sys
{
    namespace
    {
        struct Host
        {
            std::wstring name;
            INTERNET_PORT port;
            bool secure;
        };

        // Test mode (builds with TOA_UPDATE_TESTING only; a release build has none of it): TOA_UPDATE_SERVER=
        // http://127.0.0.1:<port> answers for both GitHub hosts (plain HTTP, this machine only), and
        // TOA_UPDATE_TEST_KEY=<file> is then the public key signatures are checked with. Without both, only GitHub
        // over HTTPS and the compiled-in key.
        bool testServer([[maybe_unused]] Host &host)
        {
#ifndef TOA_UPDATE_TESTING
            return false;
#else
            const wchar_t *server = _wgetenv(L"TOA_UPDATE_SERVER");
            const wchar_t *key = _wgetenv(L"TOA_UPDATE_TEST_KEY");
            const std::wstring prefix = L"http://127.0.0.1:";
            if (!server || !key || !*key || std::wstring(server).rfind(prefix, 0) != 0)
                return false;
            const int port = _wtoi(server + prefix.size());
            if (port <= 0 || port > 65535)
                return false;
            host = {L"127.0.0.1", static_cast<INTERNET_PORT>(port), false};
            return true;
#endif
        }

        DWORD msLeft(std::chrono::steady_clock::time_point deadline)
        {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
            return left <= 0 ? 0 : static_cast<DWORD>(left > 0x7fffffff ? 0x7fffffff : left);
        }

        std::wstring widen(const std::string &s)
        {
            if (s.empty())
                return L"";
            const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
            std::wstring w(static_cast<size_t>(n), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
            return w;
        }

        struct Sha256
        {
            BCRYPT_ALG_HANDLE alg = nullptr;
            BCRYPT_HASH_HANDLE hash = nullptr;
            bool ok = false;
            Sha256()
            {
                ok = BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 &&
                     BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0;
            }
            ~Sha256()
            {
                if (hash)
                    BCryptDestroyHash(hash);
                if (alg)
                    BCryptCloseAlgorithmProvider(alg, 0);
            }
            bool add(const void *data, size_t size)
            {
                return ok && BCryptHashData(hash, static_cast<PUCHAR>(const_cast<void *>(data)), static_cast<ULONG>(size), 0) == 0;
            }
            bool finish(std::string &out)
            {
                unsigned char digest[32];
                if (!ok || BCryptFinishHash(hash, digest, sizeof digest, 0) != 0)
                    return false;
                out = hex(digest, sizeof digest);
                return true;
            }
        };

        // runs tar.exe with args in dir (at most ms); its output (at most cap bytes) to out when given. tar.exe runs in
        // a job that kills it when the job's handle closes: a launcher that stops or times out leaves no tar behind.
        bool runTar(const std::wstring &args, const fs::path &dir, std::string *out, size_t cap, DWORD ms, std::string &error)
        {
            wchar_t system[MAX_PATH];
            const UINT n = GetSystemDirectoryW(system, MAX_PATH);
            const std::wstring tar = std::wstring(system, n) + L"\\tar.exe";
            if (!n || GetFileAttributesW(tar.c_str()) == INVALID_FILE_ATTRIBUTES)
            {
                error = "Windows has no tar.exe to unpack the update (Windows 10 1803 or later has it)";
                return false;
            }
            std::wstring exe = tar, command = L"\"" + tar + L"\" " + args;
#ifdef TOA_UPDATE_TESTING
            // test hook: a "tar" that never ends and keeps the pipe open (cmd -> ping), for the watchdog
            if (testMode() && _wgetenv(L"TOA_UPDATE_TEST_TAR_HANG"))
            {
                exe = std::wstring(system, n) + L"\\cmd.exe";
                command = L"\"" + exe + L"\" /c \"" + std::wstring(system, n) + L"\\ping.exe\" -n 600 127.0.0.1 >nul";
            }
#endif
            SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
            HANDLE readEnd = nullptr, writeEnd = nullptr;
            if (out && !CreatePipe(&readEnd, &writeEnd, &inherit, 0))
            {
                error = "couldn't start tar.exe";
                return false;
            }
            if (readEnd)
                SetHandleInformation(readEnd, HANDLE_FLAG_INHERIT, 0);
            STARTUPINFOW startup{};
            startup.cb = sizeof startup;
            if (out)
            {
                startup.dwFlags = STARTF_USESTDHANDLES;
                startup.hStdOutput = writeEnd;
                startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
                startup.hStdInput = nullptr;
            }
            HANDLE job = CreateJobObjectW(nullptr, nullptr);
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
            limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            PROCESS_INFORMATION process{};
            const BOOL started = job && SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits) &&
                                 CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, out != nullptr,
                                                CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, dir.c_str(), &startup, &process);
            if (writeEnd)
                CloseHandle(writeEnd);
            if (started && !AssignProcessToJobObject(job, process.hProcess))
            {
                TerminateProcess(process.hProcess, 1);
                CloseHandle(process.hThread);
                CloseHandle(process.hProcess);
                CloseHandle(job);
                if (readEnd)
                    CloseHandle(readEnd);
                error = "couldn't start tar.exe";
                return false;
            }
            if (!started)
            {
                if (job)
                    CloseHandle(job);
                if (readEnd)
                    CloseHandle(readEnd);
                error = "couldn't start tar.exe";
                return false;
            }
            ResumeThread(process.hThread);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
            // the watchdog: at the deadline the job (tar) is killed, its pipe closes and a blocked ReadFile returns
            HANDLE finished = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            struct Watch
            {
                HANDLE finished, job;
                DWORD ms;
            } watch{finished, job, ms};
            HANDLE watchdog = finished ? CreateThread(nullptr, 0, [](void *p) -> DWORD {
                const Watch *w = static_cast<const Watch *>(p);
                if (WaitForSingleObject(w->finished, w->ms) == WAIT_TIMEOUT)
                    TerminateJobObject(w->job, 1);
                return 0;
            }, &watch, 0, nullptr) : nullptr;
            bool tooMuch = false;
            if (out)
            {
                char buffer[65536];
                DWORD got = 0;
                while (ReadFile(readEnd, buffer, sizeof buffer, &got, nullptr) && got)
                {
                    if (out->size() + got > cap)
                    {
                        tooMuch = true;
                        TerminateJobObject(job, 1);
                        break;
                    }
                    out->append(buffer, got);
                }
                CloseHandle(readEnd);
            }
            DWORD code = 1;
            // killed by the watchdog counts as too late, not as tar's own failure
            const bool done = WaitForSingleObject(process.hProcess, msLeft(deadline)) == WAIT_OBJECT_0 &&
                              std::chrono::steady_clock::now() < deadline;
            if (done)
                GetExitCodeProcess(process.hProcess, &code);
            TerminateJobObject(job, 1); // tar and anything it started
            if (watchdog)
            {
                SetEvent(finished);
                WaitForSingleObject(watchdog, INFINITE);
                CloseHandle(watchdog);
            }
            if (finished)
                CloseHandle(finished);
            CloseHandle(process.hThread);
            CloseHandle(process.hProcess);
            CloseHandle(job);
            if (tooMuch)
                error = "the package lists too many files";
            else if (!done)
                error = "unpacking the package took too long";
            else if (code != 0)
                error = "couldn't unpack the package";
            return !tooMuch && done && code == 0;
        }
    }

    bool testMode()
    {
        Host host;
        return testServer(host);
    }

    bool get(bool api, const std::string &path, long long cap, int &status, std::string *body, const fs::path *file,
             std::string *sha, Progress *progress, std::chrono::steady_clock::time_point deadline)
    {
        status = 0;
        if (!msLeft(deadline))
            return false;
        Host host;
        if (!testServer(host))
            host = {api ? L"api.github.com" : L"github.com", INTERNET_DEFAULT_HTTPS_PORT, true};
        bool ok = false;
        HANDLE out = INVALID_HANDLE_VALUE;
        if (file)
        {
            out = CreateFileW(file->c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (out == INVALID_HANDLE_VALUE)
                return false;
        }
        Sha256 hash;
        HINTERNET session = WinHttpOpen(L"TalesOfTheAbyssLauncher", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                        WINHTTP_NO_PROXY_BYPASS, 0);
        if (session)
        {
            // GitHub's asset links redirect to its download host; never from HTTPS to HTTP
            DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
            WinHttpSetOption(session, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof policy);
        }
        HINTERNET connection = session ? WinHttpConnect(session, host.name.c_str(), host.port, 0) : nullptr;
        HINTERNET request = connection ? WinHttpOpenRequest(connection, L"GET", widen(path).c_str(), nullptr, WINHTTP_NO_REFERER,
                                                            WINHTTP_DEFAULT_ACCEPT_TYPES, host.secure ? WINHTTP_FLAG_SECURE : 0)
                                       : nullptr;
        if (request)
        {
            // resolve, connect, send, each read (ms), never past the deadline; the read loop checks it too
            const int step = static_cast<int>(msLeft(deadline) < 30000 ? msLeft(deadline) : 30000) + 1;
            WinHttpSetTimeouts(request, step < 10000 ? step : 10000, step < 10000 ? step : 10000, step < 10000 ? step : 10000, step);
            static const wchar_t apiHeaders[] = L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n";
            const BOOL sent = api ? WinHttpSendRequest(request, apiHeaders, static_cast<DWORD>(-1L), WINHTTP_NO_REQUEST_DATA, 0, 0, 0)
                                  : WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
            if (sent && WinHttpReceiveResponse(request, nullptr))
            {
                DWORD code = 0, size = sizeof code;
                WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &code,
                                    &size, WINHTTP_NO_HEADER_INDEX);
                status = static_cast<int>(code);
                ok = true;
                if (status == 200)
                {
                    DWORD length = 0;
                    size = sizeof length;
                    if (progress && WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                                                        WINHTTP_HEADER_NAME_BY_INDEX, &length, &size, WINHTTP_NO_HEADER_INDEX))
                        progress->total = length;
                    std::vector<char> buffer(65536);
                    long long all = 0;
                    for (;;)
                    {
                        DWORD got = 0;
                        if (!msLeft(deadline))
                        {
                            ok = false; // the whole download took too long (a server that drips)
                            break;
                        }
                        if (!WinHttpReadData(request, buffer.data(), static_cast<DWORD>(buffer.size()), &got))
                        {
                            ok = false; // a timeout or a dropped connection
                            break;
                        }
                        if (!got)
                            break;
                        all += got;
                        if (all > cap)
                        {
                            ok = false;
                            break;
                        }
                        if (body)
                            body->append(buffer.data(), got);
                        else
                        {
                            DWORD wrote = 0;
                            if (!WriteFile(out, buffer.data(), got, &wrote, nullptr) || wrote != got || !hash.add(buffer.data(), got))
                            {
                                ok = false;
                                break;
                            }
                        }
                        if (progress)
                            progress->done = all;
                    }
                }
            }
        }
        if (request)
            WinHttpCloseHandle(request);
        if (connection)
            WinHttpCloseHandle(connection);
        if (session)
            WinHttpCloseHandle(session);
        if (out != INVALID_HANDLE_VALUE)
            CloseHandle(out);
        if (ok && status == 200 && sha && !hash.finish(*sha))
            ok = false;
        return ok;
    }

    bool keyReady()
    {
        if (testMode())
            return true;
        for (size_t i = 8; i < sizeof kReleaseKey; i++) // after "ECS1" and the length: X and Y
            if (kReleaseKey[i])
                return true;
        return false;
    }

    bool signatureOk(const std::string &data, const std::string &sigBase64)
    {
        std::vector<unsigned char> key(kReleaseKey, kReleaseKey + sizeof kReleaseKey);
#ifdef TOA_UPDATE_TESTING
        if (testMode()) // the test key, only with the local test server
        {
            key.clear();
            if (FILE *f = _wfopen(_wgetenv(L"TOA_UPDATE_TEST_KEY"), L"rb"))
            {
                unsigned char blob[72];
                if (std::fread(blob, 1, sizeof blob, f) == sizeof blob)
                    key.assign(blob, blob + sizeof blob);
                std::fclose(f);
            }
            if (key.empty())
                return false;
        }
#endif
        std::string text;
        for (char c : sigBase64)
            if (!std::isspace(static_cast<unsigned char>(c)))
                text += c;
        BYTE signature[96];
        DWORD size = sizeof signature;
        if (text.empty() || text.size() > 128 ||
            !CryptStringToBinaryA(text.c_str(), static_cast<DWORD>(text.size()), CRYPT_STRING_BASE64, signature, &size, nullptr, nullptr) ||
            size != 64)
            return false;
        unsigned char digest[32];
        BCRYPT_ALG_HANDLE sha = nullptr, ecdsa = nullptr;
        BCRYPT_KEY_HANDLE handle = nullptr;
        const bool ok = BCryptOpenAlgorithmProvider(&sha, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 &&
                        BCryptHash(sha, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<char *>(data.data())), static_cast<ULONG>(data.size()),
                                   digest, sizeof digest) == 0 &&
                        BCryptOpenAlgorithmProvider(&ecdsa, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0) == 0 &&
                        BCryptImportKeyPair(ecdsa, nullptr, BCRYPT_ECCPUBLIC_BLOB, &handle, key.data(), static_cast<ULONG>(key.size()), 0) == 0 &&
                        BCryptVerifySignature(handle, nullptr, digest, sizeof digest, signature, 64, 0) == 0;
        if (handle)
            BCryptDestroyKey(handle);
        if (ecdsa)
            BCryptCloseAlgorithmProvider(ecdsa, 0);
        if (sha)
            BCryptCloseAlgorithmProvider(sha, 0);
        return ok;
    }

    bool sha256File(const fs::path &file, std::string &sha)
    {
        HANDLE in = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (in == INVALID_HANDLE_VALUE)
            return false;
        Sha256 hash;
        std::vector<char> buffer(1 << 16);
        DWORD got = 0;
        bool ok = hash.ok;
        while (ok && ReadFile(in, buffer.data(), static_cast<DWORD>(buffer.size()), &got, nullptr) && got)
            ok = hash.add(buffer.data(), got);
        CloseHandle(in);
        return ok && hash.finish(sha);
    }

    std::string sha256(const std::string &data)
    {
        Sha256 hash;
        std::string out;
        if (!hash.add(data.data(), data.size()) || !hash.finish(out))
            return {};
        return out;
    }

    void *hold(const fs::path &file)
    {
        // readers welcome, no writer and no delete or rename while held
        HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        return h == INVALID_HANDLE_VALUE ? nullptr : h;
    }

    void release(void *handle)
    {
        if (handle)
            CloseHandle(static_cast<HANDLE>(handle));
    }

    bool tarList(const fs::path &zip, std::string &listing, std::string &error, std::chrono::steady_clock::time_point deadline)
    {
        listing.clear();
        const DWORD left = msLeft(deadline);
        if (!left)
        {
            error = "checking the package took too long";
            return false;
        }
        return runTar(L"-tvf \"" + zip.wstring() + L"\"", zip.parent_path(), &listing, 4u << 20, left < 120000 ? left : 120000, error);
    }

    bool flush(const fs::path &file)
    {
        HANDLE h = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE)
            return false;
        const bool ok = FlushFileBuffers(h) != 0;
        CloseHandle(h);
        return ok;
    }

    bool tarExtract(const fs::path &zip, const fs::path &dest, std::string &error, std::chrono::steady_clock::time_point deadline)
    {
        const DWORD left = msLeft(deadline);
        if (!left)
        {
            error = "unpacking the package took too long";
            return false;
        }
        // the shader cache is the player's (the game adds to it): never unpacked over theirs
        return runTar(L"-xf \"" + zip.wstring() + L"\" --exclude shadercache -C \"" + dest.wstring() + L"\"", dest, nullptr, 0, left < 600000 ? left : 600000, error);
    }

    bool replace(const fs::path &from, const fs::path &to)
    {
        return MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
    }
}
