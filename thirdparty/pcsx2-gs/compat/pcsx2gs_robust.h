// PS2X_GS_ROBUST=1 (default off): the present / device-lost hardening of the PCSX2 GS library (path3 p22).
//   - an occluded or minimized window skips Present (probed with DXGI_PRESENT_TEST every 250 ms), the GS keeps drawing;
//   - a removed / reset device logs one "[gs] device removed" line and goes through GSreopen; when that fails, or
//     a PCSX2 assert fires, the library calls the port's fatal handler (pcsx2gs_set_fatal_handler: it commits the
//     memory cards and exits) instead of a modal MessageBox.
// Off: PCSX2's own behaviour, unchanged. PS2X_GS_ROBUST_TEST (tests only, needs PS2X_GS_ROBUST=1):
//   occluded = every present reads occluded; lost@<s> = the device reads removed once, <s> seconds after the first
//   present; lost2@<s> = the same twice in a row (the second loss within 15 s: the fatal path).
#pragma once

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <thread>
#ifdef _WIN32
#include <io.h>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace pcsx2gs::robust
{
    // Ends the process with exit code 3 without running the DLLs' static destructors. On Windows ExitProcess (what exit() and
    // _Exit() end in) sends DLL_PROCESS_DETACH to pcsx2gs.dll after a device loss, and its static destructors then
    // dereference a null member (access violation, p22c b15); TerminateProcess skips all of that. Callers flush their
    // output and commit the memory cards before.
    [[noreturn]] inline void HardExit3()
    {
#ifdef _WIN32
        TerminateProcess(GetCurrentProcess(), 3);
#endif
        std::_Exit(3);
    }

    inline bool On()
    {
        static const bool on = [] { const char *v = std::getenv("PS2X_GS_ROBUST"); return v && v[0] == '1' && v[1] == '\0'; }();
        return on;
    }

#ifdef _WIN32
    // Crash report (Windows, knob on): an access violation / illegal instruction in the process writes one "[gs] crash:"
    // block to fd 2 (code, fault address, thread id, up to 24 frames as module+RVA, so the line can be symbolized with
    // the build's pdb) and a minidump gs-crash.dmp (thread info, no heap) in the working directory, then hands over to the filter that was
    // installed before (unhandled exceptions only, so guarded first-chance faults are not reported). Added in p22c after 18-T crashed with neither dump nor log.
    inline std::atomic<LPTOP_LEVEL_EXCEPTION_FILTER> g_prev_filter{nullptr};

    inline LONG WINAPI CrashFilter(EXCEPTION_POINTERS *info)
    {
        static std::atomic<bool> once{false};
        const DWORD code = info && info->ExceptionRecord ? info->ExceptionRecord->ExceptionCode : 0;
        if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION && code != EXCEPTION_STACK_OVERFLOW &&
            code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != EXCEPTION_PRIV_INSTRUCTION)
            return g_prev_filter.load() ? g_prev_filter.load()(info) : EXCEPTION_CONTINUE_SEARCH;
        if (once.exchange(true))
            return g_prev_filter.load() ? g_prev_filter.load()(info) : EXCEPTION_CONTINUE_SEARCH;
        char line[160];
        const auto emit = [&](const char *s) { (void)_write(2, s, static_cast<unsigned>(std::strlen(s))); };
        const auto where = [&](const void *addr, char *out, size_t cap)
        {
            HMODULE mod = nullptr;
            char name[MAX_PATH] = "?";
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   static_cast<LPCSTR>(addr), &mod) && mod)
            {
                GetModuleFileNameA(mod, name, MAX_PATH);
                const char *base = std::strrchr(name, '\\');
                std::snprintf(out, cap, "%s+0x%llx", base ? base + 1 : name,
                              static_cast<unsigned long long>(static_cast<const char *>(addr) - reinterpret_cast<const char *>(mod)));
            }
            else
                std::snprintf(out, cap, "?+%p", addr);
        };
        const EXCEPTION_RECORD *rec = info->ExceptionRecord;
        char at[160];
        where(rec->ExceptionAddress, at, sizeof at);
        std::snprintf(line, sizeof line, "[gs] crash: code 0x%08lX at %s, thread %lu, access %llu addr 0x%llx\n",
                      static_cast<unsigned long>(code), at, static_cast<unsigned long>(GetCurrentThreadId()),
                      rec->NumberParameters > 0 ? static_cast<unsigned long long>(rec->ExceptionInformation[0]) : 0ull,
                      rec->NumberParameters > 1 ? static_cast<unsigned long long>(rec->ExceptionInformation[1]) : 0ull);
        emit(line);
        void *frames[24];
        const USHORT n = RtlCaptureStackBackTrace(0, 24, frames, nullptr);
        for (USHORT i = 0; i < n; ++i)
        {
            where(frames[i], at, sizeof at);
            std::snprintf(line, sizeof line, "[gs] crash:   #%u %s\n", static_cast<unsigned>(i), at);
            emit(line);
        }
        // Dump through dbghelp loaded now (no link change): thread info, no heap, so it stays small.
        if (HMODULE dbg = LoadLibraryA("dbghelp.dll"))
        {
            using DumpFn = BOOL(WINAPI *)(HANDLE, DWORD, HANDLE, DWORD, void *, void *, void *);
            if (const auto dump = reinterpret_cast<DumpFn>(GetProcAddress(dbg, "MiniDumpWriteDump")))
            {
                const HANDLE f = CreateFileA("gs-crash.dmp", GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (f != INVALID_HANDLE_VALUE)
                {
                    struct ExInfo { DWORD thread; EXCEPTION_POINTERS *ptrs; BOOL client; } ex{GetCurrentThreadId(), info, FALSE};
                    const BOOL ok = dump(GetCurrentProcess(), GetCurrentProcessId(), f, 0x1000u /* MiniDumpWithThreadInfo */, &ex, nullptr, nullptr);
                    const DWORD err = ok ? 0 : GetLastError();
                    LARGE_INTEGER size{};
                    if (!GetFileSizeEx(f, &size))
                        size.QuadPart = -1;
                    CloseHandle(f);
                    char res[160];
                    std::snprintf(res, sizeof res, "[gs] crash: minidump gs-crash.dmp %s (MiniDumpWriteDump %s, error %lu, %lld bytes)\n",
                                  ok && size.QuadPart > 0 ? "written" : "NOT written", ok ? "true" : "false", static_cast<unsigned long>(err),
                                  static_cast<long long>(size.QuadPart));
                    emit(res);
                }
            }
        }
        const LPTOP_LEVEL_EXCEPTION_FILTER prev = g_prev_filter.load();
        return prev ? prev(info) : EXCEPTION_CONTINUE_SEARCH;
    }

    inline void InstallCrashReport()
    {
        static std::atomic<bool> done{false};
        if (On() && !done.exchange(true))
            g_prev_filter.store(SetUnhandledExceptionFilter(CrashFilter));
    }
#else
    inline void InstallCrashReport() {}
#endif

    enum class Fault { None, Occluded, Lost, Lost2 };
    struct TestFault
    {
        Fault kind = Fault::None;
        double at = 0.0; // seconds after the first present (Lost, Lost2)
    };

    inline const TestFault &Test()
    {
        static const TestFault test = []
        {
            TestFault t;
            const char *v = std::getenv("PS2X_GS_ROBUST_TEST");
            if (!On() || !v || !*v)
                return t;
            char *end = nullptr;
            if (std::strcmp(v, "occluded") == 0)
                t.kind = Fault::Occluded;
            else if (std::strncmp(v, "lost@", 5) == 0 || std::strncmp(v, "lost2@", 6) == 0)
            {
                const bool twice = v[4] == '2';
                const double s = std::strtod(v + (twice ? 6 : 5), &end);
                if (end && *end == '\0' && s >= 0.0 && s <= 86400.0)
                {
                    t.kind = twice ? Fault::Lost2 : Fault::Lost;
                    t.at = s;
                }
            }
            std::fprintf(stderr, "[gs] PS2X_GS_ROBUST_TEST=%s: %s\n", v,
                         t.kind == Fault::None ? "not understood (occluded | lost@<s> | lost2@<s>), ignored" : "test fault armed");
            return t;
        }();
        return test;
    }

    // Test: called at each present; true once (twice in a row for lost2) when the injected loss is due.
    inline bool TestLostDue()
    {
        static int fired = 0;
        const TestFault &t = Test();
        if (t.kind != Fault::Lost && t.kind != Fault::Lost2)
            return false;
        static const std::chrono::steady_clock::time_point first_present = std::chrono::steady_clock::now();
        const int limit = t.kind == Fault::Lost2 ? 2 : 1;
        if (fired >= limit || std::chrono::steady_clock::now() - first_present < std::chrono::duration<double>(t.at))
            return false;
        ++fired;
        return true;
    }

    typedef void (*FatalHandler)(const char *message);
    typedef uint64_t (*FatalProgress)();
    inline std::atomic<FatalHandler> g_fatal_handler{nullptr};
    inline std::atomic<FatalProgress> g_fatal_progress{nullptr}; // the port's card commit progress (pages written), or null
    inline std::atomic<bool> g_fatal{false};

    // One line to fd 2 without stdio (no FILE lock a hung thread could hold), from a helper thread so that a blocked
    // stderr (a full pipe) cannot stop the exit: the caller waits for it at most 500 ms.
    [[noreturn]] inline void RawLineThenExit3(const char *line)
    {
        std::atomic<bool> *done = new std::atomic<bool>(false); // leaked on purpose: the process ends right after
        try
        {
            std::thread([line, done] {
                const size_t n = std::strlen(line);
#ifdef _WIN32
                (void)_write(2, line, static_cast<unsigned>(n));
#else
                (void)!::write(2, line, n);
#endif
                done->store(true);
            }).detach();
            for (int i = 0; i < 50 && !done->load(); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        catch (...)
        {
        }
        HardExit3();
    }

    // The watchdog around the port's handler: exit 3 when the card commit made no progress for 10 s (the port's
    // progress counter did not move; without a counter the 10 s run from the handler's start), and at 60 s in any case.
    inline void FatalWatchdog()
    {
        using clock = std::chrono::steady_clock;
        const FatalProgress progress = g_fatal_progress.load();
        const clock::time_point start = clock::now();
        clock::time_point moved = start;
        uint64_t last = progress ? progress() : 0u;
        for (;;)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            const clock::time_point now = clock::now();
            if (now - start >= std::chrono::seconds(60))
                RawLineThenExit3("[gs] fatal: the card commit did not finish within 60 s; exit 3\n");
            const uint64_t p = progress ? progress() : 0u;
            if (p != last)
            {
                last = p;
                moved = now;
            }
            else if (now - moved >= std::chrono::seconds(10))
                RawLineThenExit3("[gs] fatal: the card commit did not return and made no progress for 10 s; exit 3\n");
        }
    }

    // Never returns. One "[gs] fatal: ..." line, then the port's handler (memory cards committed, then exit); without
    // a handler (an older port) the process ends here. The watchdog (FatalWatchdog, started before anything that can
    // block) ends the process with exit 3 when the handler hangs. A second caller (another thread) waits at most 65 s
    // (past the watchdog's 60 s cap) for the first one's exit, then exits 3 itself: no path can hang the process.
    [[noreturn]] inline void Fatal(const char *message)
    {
        if (!g_fatal.exchange(true))
        {
            const FatalHandler handler = g_fatal_handler.load();
            if (handler)
            {
                try
                {
                    std::thread(FatalWatchdog).detach();
                }
                catch (...)
                {
                    // No thread for the watchdog: run the handler unguarded rather than skip the card commit.
                }
            }
            std::fprintf(stderr, "[gs] fatal: %s\n", message ? message : "(no message)");
            std::fflush(stderr);
            if (handler)
                handler(message ? message : "");
            HardExit3();
        }
        for (int i = 0; i < 65; ++i)
            std::this_thread::sleep_for(std::chrono::seconds(1));
        RawLineThenExit3("[gs] fatal: a second fatal waited 65 s for the first one's exit; exit 3\n");
    }
}
