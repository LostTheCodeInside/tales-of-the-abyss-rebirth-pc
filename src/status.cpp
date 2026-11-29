#include "status.h"

#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <sstream>
#include <string>

namespace toa
{
    namespace
    {
        const char *statusName(EeThreadStatus status)
        {
            switch (status)
            {
            case EeThreadStatus::Running: return "running";
            case EeThreadStatus::Ready: return "ready";
            case EeThreadStatus::Waiting: return "waiting";
            case EeThreadStatus::WaitingSuspended: return "waiting+suspended";
            case EeThreadStatus::Suspended: return "suspended";
            case EeThreadStatus::Dormant: return "dormant";
            }
            return "?";
        }

        const char *waitName(EeWaitReason reason)
        {
            switch (reason)
            {
            case EeWaitReason::None: return "";
            case EeWaitReason::Sleep: return " on sleep";
            case EeWaitReason::Semaphore: return " on sema";
            case EeWaitReason::EventFlag: return " on event flag";
            case EeWaitReason::VSync: return " on vsync";
            case EeWaitReason::External: return " on external";
            case EeWaitReason::Mpeg: return " on mpeg";
            }
            return " on ?";
        }

        // The calls a thread is in, newest first: words on its stack that point just after a jal or jalr (a stale
        // frame or a saved function pointer can show up too). The stack is read while the game runs, so the list is
        // a hint, not a trace. Code is below 8 MB in this game (main executable and overlays).
        std::string callers(PS2Runtime &runtime, uint32_t sp)
        {
            const uint8_t *rdram = runtime.memory().getRDRAM();
            std::ostringstream out;
            int found = 0;
            const uint32_t start = sp & 0x01FFFFF0u;
            for (uint32_t a = start; rdram && a < start + 0x1000u && a + 4u <= PS2_RAM_SIZE && found < 12; a += 4u)
            {
                uint32_t value = 0;
                std::memcpy(&value, rdram + a, sizeof(value));
                if (value < 0x00100008u || value >= 0x00800000u || (value & 3u))
                {
                    continue;
                }
                uint32_t call = 0;
                std::memcpy(&call, rdram + value - 8u, sizeof(call));
                if ((call >> 26) == 3u || ((call >> 26) == 0u && (call & 0x3Fu) == 9u))
                {
                    out << " 0x" << std::hex << value - 8u;
                    ++found;
                }
            }
            return out.str();
        }

        // Return addresses from the top of a stack region down (the first calls the thread made), oldest first.
        std::string outerCallers(PS2Runtime &runtime, uint32_t stack, uint32_t stackSize)
        {
            const uint8_t *rdram = runtime.memory().getRDRAM();
            // The main thread's stack is recorded by its top (SetupThread), the others' by their base.
            const uint32_t base = stack + stackSize > PS2_RAM_SIZE ? stack - stackSize : stack;
            const uint32_t top = std::min<uint32_t>((base + stackSize) & ~15u, PS2_RAM_SIZE);
            const uint32_t bottom = base & 0x01FFFFF0u;
            std::ostringstream out;
            int found = 0;
            for (uint32_t a = top - 4u; rdram && a >= bottom && a < top && found < 10; a -= 4u)
            {
                uint32_t value = 0;
                std::memcpy(&value, rdram + a, sizeof(value));
                if (value < 0x00100008u || value >= 0x00800000u || (value & 3u))
                {
                    continue;
                }
                uint32_t call = 0;
                std::memcpy(&call, rdram + value - 8u, sizeof(call));
                if ((call >> 26) == 3u || ((call >> 26) == 0u && (call & 0x3Fu) == 9u))
                {
                    out << " 0x" << std::hex << value - 8u;
                    ++found;
                }
            }
            return out.str();
        }

        // Only the scheduler's snapshot: it is taken under the scheduler's lock, so reading it from this thread is
        // safe (the IOP and CD debug snapshots read live state without a lock).
        void report(PS2Runtime &runtime)
        {
            const EeKernelSnapshot ee = runtime.eeScheduler().snapshot();
            std::ostringstream out;
            out << "[status] ee cycle " << ee.eeCycle << ", running thread " << ee.runningThreadId << "\n";
            for (const EeThreadSnapshot &thread : ee.threads)
            {
                out << "[status]   thread " << thread.id << ' ' << statusName(thread.status);
                if (thread.waitReason != EeWaitReason::None)
                {
                    out << waitName(thread.waitReason) << ' ' << thread.waitId;
                }
                out << std::hex << " pc=0x" << thread.pc << " ra=0x" << thread.ra << " entry=0x" << thread.entry
                    << " stack=0x" << thread.stack << "+0x" << thread.stackSize << std::dec << " priority "
                    << thread.currentPriority << "\n";
                if (thread.sp != 0u && thread.status != EeThreadStatus::Dormant)
                {
                    out << "[status]     calls (jal sites):" << callers(runtime, thread.sp) << "\n";
                }
                // The outermost calls, from the top of the thread's stack down: the current context can be an
                // interrupt handler running on another stack, but these frames are the thread's own.
                if (thread.stack != 0u && thread.stackSize >= 0x100u && thread.status != EeThreadStatus::Dormant)
                {
                    out << "[status]     outer calls:" << outerCallers(runtime, thread.stack, thread.stackSize) << "\n";
                }
            }
            for (const EeSemaphoreSnapshot &sema : ee.semaphores)
            {
                if (sema.waiters)
                {
                    out << "[status]   sema " << sema.id << " count " << sema.count << "/" << sema.maxCount << ", "
                        << sema.waiters << " waiting\n";
                }
            }
            std::cout << out.str() << std::flush;

            // TOA_STATUS_RAM=<file>: the EE RAM as well, for walking stacks offline (copied while the game runs).
            if (const char *path = std::getenv("TOA_STATUS_RAM"); path && *path && runtime.memory().getRDRAM())
            {
                if (FILE *file = std::fopen(path, "wb"))
                {
                    std::fwrite(runtime.memory().getRDRAM(), 1, PS2_RAM_SIZE, file);
                    std::fclose(file);
                }
            }
        }
    }

    StatusReporter::StatusReporter(PS2Runtime &runtime)
    {
        const char *value = std::getenv("TOA_STATUS");
        const int seconds = value ? std::atoi(value) : 0;
        if (seconds <= 0)
        {
            return;
        }
        m_thread = std::thread([this, &runtime, seconds]
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            while (!m_wake.wait_for(lock, std::chrono::seconds(seconds), [this] { return m_stop; }))
            {
                lock.unlock();
                report(runtime);
                lock.lock();
            }
        });
    }

    StatusReporter::~StatusReporter()
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stop = true;
        }
        m_wake.notify_all();
        if (m_thread.joinable())
        {
            m_thread.join();
        }
    }
}
