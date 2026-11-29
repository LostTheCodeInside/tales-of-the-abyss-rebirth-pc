#pragma once
// [se-diag] (B3.3.1 diag build): catches the garbage "SE transfer progress" of the B3.1 black-screen hang (finding 020).
// The EE's sound code keeps a high-water mark of the bytes the IOP reports for the running SPU2 bank transfer
// (EE 0x5D7D08, reply record 0x5FE000, progress at +0xC); a value far above any bank (hangs: 0x2daac000, 0x18984000)
// freezes the transfer queue. Fires once per process: log line, the last 64 SPU2 DMAs, and a state saved at the next
// frame boundary into diag/ (never the user's quick slot or the memory card). The game's behaviour is not changed.
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <thread>

namespace ps2x::iop::diag
{
    struct XferEvent
    {
        uint64_t micros = 0u;
        uint32_t core = 0u, start = 0u, bytes = 0u, pc = 0u, ra = 0u, thread = 0u;
    };

    inline constexpr uint32_t kRing = 64u;       // power of two
    inline constexpr uint32_t kProgressLimit = 0x01000000u; // banks are < 2 MB; seen garbage >= 0x18984000

    struct State
    {
        std::array<XferEvent, kRing> ring{};
        std::atomic<uint32_t> head{0u};
        std::atomic<bool> fired{false};
        std::atomic<bool> savePending{false};
    };

    inline State &state()
    {
        static State s;
        return s;
    }

    inline uint64_t nowMicros()
    {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    inline uint32_t threadId()
    {
        return static_cast<uint32_t>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
    }

    // One SPU2 DMA into SPU2 RAM (the IOP thread). Lock-free: the index is atomic, the slot is written without a lock
    // (a dump that races a write may show one torn entry; it is a diagnostic).
    inline void noteXfer(uint32_t core, uint32_t start, uint32_t bytes, uint32_t pc, uint32_t ra)
    {
        State &s = state();
        XferEvent &e = s.ring[s.head.fetch_add(1u, std::memory_order_relaxed) & (kRing - 1u)];
        e = XferEvent{nowMicros(), core, start, bytes, pc, ra, threadId()};
    }

    // Once per process: log, dump the ring (oldest first) and ask for a state save at the next frame boundary.
    inline bool fire(const char *what, uint32_t value, uint32_t pc, uint32_t ra, uint32_t a, uint32_t b)
    {
        State &s = state();
        if (s.fired.exchange(true, std::memory_order_acq_rel))
            return false;
        std::fprintf(stderr, "[se-diag] %s: value 0x%08x pc=0x%06x ra=0x%06x a=0x%08x b=0x%08x host thread %08x t=%llu us\n", what,
                     value, pc, ra, a, b, threadId(), static_cast<unsigned long long>(nowMicros()));
        const uint32_t end = s.head.load(std::memory_order_relaxed);
        const uint32_t first = end > kRing ? end - kRing : 0u;
        for (uint32_t i = first; i < end; ++i)
        {
            const XferEvent &e = s.ring[i & (kRing - 1u)];
            std::fprintf(stderr, "[se-diag]   spu2 dma #%u t=%llu us core %u spu2 halfword 0x%05x %u bytes iop pc=0x%06x ra=0x%06x thread %08x\n", i,
                         static_cast<unsigned long long>(e.micros), e.core, e.start, e.bytes, e.pc, e.ra, e.thread);
        }
        std::fflush(stderr);
        s.savePending.store(true, std::memory_order_release);
        return true;
    }

    // The EE thread, at a frame boundary: true once after fire().
    inline bool takeSaveRequest()
    {
        return state().savePending.exchange(false, std::memory_order_acq_rel);
    }
}
