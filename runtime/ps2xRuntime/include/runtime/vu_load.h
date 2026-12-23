#pragma once
// tat302-1222: how busy the VU thread (PS2X_MTVU) is, for the field60 guard's log lines. Written by the VU thread after each job and by the game
// thread's wait at a field's end; read by anyone. All totals since the start.
#include <atomic>
#include <cstdint>

namespace ps2x::vuload
{
    inline std::atomic<uint64_t> busyNs{0u};   // wall time inside jobs
    inline std::atomic<int64_t> cpu{0};        // the thread's CPU: QueryThreadCycleTime units on Windows, ns elsewhere (render/thread_cpu.h threadCpuMs)
    inline std::atomic<uint64_t> cycles{0u};   // VU1 cycles run (level B's runs with their estimate): the amount of work
    inline std::atomic<uint64_t> settleNs{0u}; // the game thread's waits for the VU / GIF / GS chain at a field's end
}

// slowreal-1223: the same for the GS thread, written by it after every few packets it took.
namespace ps2x::gsload
{
    inline std::atomic<int64_t> cpu{-1}; // the thread's CPU, units as vuload::cpu; -1: no GS thread, or not read yet
}
