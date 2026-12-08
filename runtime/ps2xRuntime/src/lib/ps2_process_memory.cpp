// The process's resident memory for the FPS bar (ps2_runtime.cpp reads it once per second). Its own file, so the
// platform headers stay out of the runtime's main file.
#include <cstdint>
#include <cstdio>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#else
#include <unistd.h>
#endif

namespace ps2_host_display
{
    // In MB; 0 when it cannot be read (the bar then leaves the field out).
    uint64_t residentMemoryMB()
    {
#if defined(_WIN32)
        PROCESS_MEMORY_COUNTERS counters{};
        counters.cb = sizeof(counters);
        if (!K32GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)))
            return 0u;
        return static_cast<uint64_t>(counters.WorkingSetSize) >> 20u;
#elif defined(__APPLE__)
        mach_task_basic_info_data_t info{};
        mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
        if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS)
            return 0u;
        return static_cast<uint64_t>(info.resident_size) >> 20u;
#else
        unsigned long long total = 0u, resident = 0u;
        if (FILE *f = std::fopen("/proc/self/statm", "r"))
        {
            const int got = std::fscanf(f, "%llu %llu", &total, &resident);
            std::fclose(f);
            const long page = sysconf(_SC_PAGESIZE);
            if (got == 2 && page > 0)
                return (resident * static_cast<unsigned long long>(page)) >> 20u;
        }
        return 0u;
#endif
    }
}
