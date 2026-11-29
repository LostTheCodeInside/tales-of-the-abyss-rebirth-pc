#pragma once
// The calling thread's CPU time, for the frame rows' qpresent_cpu_ms (n4c-3): a present call whose CPU time is near
// its wall time does driver work, one near 0 waits (a sleep or a block in the driver).
//
//   const int64_t from = threadCpuNow();  ...  const double ms = threadCpuMs(from, threadCpuNow());
//
// Linux / macOS: CLOCK_THREAD_CPUTIME_ID in ns. Windows: QueryThreadCycleTime (TSC cycles while the thread ran),
// turned into ms at the TSC rate measured against steady_clock from the first call on; -1 for the first second
// (the rate not yet known) and on a failed read.

#include <chrono>
#include <cstdint>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <intrin.h>
#else
#include <time.h>
#endif

namespace toa::render
{
    inline int64_t threadCpuNow()
    {
#ifdef _WIN32
        ULONG64 cycles = 0;
        return QueryThreadCycleTime(GetCurrentThread(), &cycles) ? static_cast<int64_t>(cycles) : -1;
#else
        timespec ts{};
        if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0)
            return -1;
        return static_cast<int64_t>(ts.tv_sec) * 1000000000ll + ts.tv_nsec;
#endif
    }

    inline double threadCpuMs(int64_t from, int64_t to)
    {
        if (from < 0 || to < from)
            return -1.0;
#ifdef _WIN32
        struct Origin
        {
            uint64_t tsc;
            std::chrono::steady_clock::time_point at;
        };
        static const Origin origin{__rdtsc(), std::chrono::steady_clock::now()};
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - origin.at).count();
        if (seconds < 1.0)
            return -1.0;
        const double perSecond = static_cast<double>(__rdtsc() - origin.tsc) / seconds;
        return perSecond > 0.0 ? static_cast<double>(to - from) * 1000.0 / perSecond : -1.0;
#else
        return static_cast<double>(to - from) / 1e6;
#endif
    }
}
