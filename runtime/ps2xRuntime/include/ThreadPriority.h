#pragma once

#include <atomic>
#include <cstdio>
#include <cstdlib>

#if defined(__APPLE__)
#include <pthread/qos.h>
#endif

#if defined(_WIN32)
#ifndef WINAPI
#define WINAPI __stdcall
#endif

extern "C"
{
    __declspec(dllimport) void *WINAPI GetCurrentThread(void);
    __declspec(dllimport) int WINAPI SetThreadPriority(void *hThread, int nPriority);
    __declspec(dllimport) int WINAPI GetThreadPriority(void *hThread);
}
#endif

namespace ThreadPriority
{
    enum class Level
    {
        AboveNormal = 1,
        Highest = 2
    };

    // PS2X_THREAD_PRIO=0 (or the older PS2X_THREAD_PRIORITY=0) leaves every thread at its default priority.
    inline bool Enabled()
    {
        static const bool enabled = []
        {
            const char *value = std::getenv("PS2X_THREAD_PRIO");
            const char *older = std::getenv("PS2X_THREAD_PRIORITY");
            return !(value && *value == '0') && !(older && *older == '0');
        }();
        return enabled;
    }

    enum class Slot
    {
        Ee = 0,
        Mtvu,
        Gs,
        Audio,
        Count
    };

    constexpr int kUnset = 0x7ffffff0;

    inline std::atomic<int> *Values()
    {
        static std::atomic<int> values[static_cast<int>(Slot::Count)] = {kUnset, kUnset, kUnset, kUnset};
        return values;
    }

    // Only SetThreadPriority, never the process class, MMCSS, TIME_CRITICAL or an affinity. A failure warns once and
    // the thread keeps running at its priority. `slot` records what GetThreadPriority reads back for the "[prio]"
    // line (PrintOnce).
    inline void RaiseCurrentThread(Level level, Slot slot)
    {
        if (!Enabled())
            return;
#if defined(_WIN32)
        if (!::SetThreadPriority(::GetCurrentThread(), static_cast<int>(level)))
        {
            static std::atomic<bool> warned{false};
            if (!warned.exchange(true))
                std::fprintf(stderr, "[prio] warning: SetThreadPriority failed (slot %d); threads keep their priority\n",
                             static_cast<int>(slot));
            return;
        }
        Values()[static_cast<int>(slot)].store(::GetThreadPriority(::GetCurrentThread()), std::memory_order_relaxed);
#elif defined(__APPLE__)
        // macOS: a QoS class instead of a priority; USER_INTERACTIVE keeps the thread on the performance cores.
        (void)level;
        if (pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0) != 0)
        {
            static std::atomic<bool> warned{false};
            if (!warned.exchange(true))
                std::fprintf(stderr, "[prio] warning: pthread_set_qos_class_self_np failed (slot %d); threads keep their QoS\n",
                             static_cast<int>(slot));
        }
#else
        (void)level;
        (void)slot;
#endif
    }

    inline void RaiseCurrentThread(Level level)
    {
        if (!Enabled())
            return;
#if defined(_WIN32)
        ::SetThreadPriority(::GetCurrentThread(), static_cast<int>(level));
#elif defined(__APPLE__)
        (void)level;
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#else
        (void)level;
#endif
    }

    // One log line per run, called by the audio thread a few seconds after it starts (the EE, MTVU and GS threads
    // are up by then; "-" is a thread that was not started or not raised). Windows only.
    inline void PrintOnce()
    {
#if defined(_WIN32)
        static std::atomic<bool> printed{false};
        if (!Enabled() || printed.exchange(true))
            return;
        char text[4][16];
        for (int i = 0; i < 4; ++i)
        {
            const int value = Values()[i].load(std::memory_order_relaxed);
            if (value == kUnset)
                std::snprintf(text[i], sizeof text[i], "-");
            else
                std::snprintf(text[i], sizeof text[i], "%d", value);
        }
        std::fprintf(stderr, "[prio] on ee=%s mtvu=%s gs=%s audio=%s\n", text[0], text[1], text[2], text[3]);
#endif
    }
}
