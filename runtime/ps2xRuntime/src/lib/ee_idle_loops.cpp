#include "runtime/ee_idle_loops.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ee_scheduler.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>

namespace ps2x::ee_idle
{
    namespace
    {
        enum class Mode
        {
            Off,
            Stats, // count the waits only
            Skip,  // and advance the EE clock to the next event instead of running the loop
        };

        Mode readMode()
        {
            const char *value = std::getenv("PS2X_EE_IDLE");
            if (!value || !*value)
                return Mode::Skip;  // default on since 2026-11-05 (finding 017, the PC run of ee_idle_ab)
            if (std::strcmp(value, "0") == 0)
                return Mode::Off;
            return std::strcmp(value, "stats") == 0 ? Mode::Stats : Mode::Skip;
        }

        const Mode g_mode = readMode();

        // The frame kick's wait for the VIF1 DMA queue (sub_001A4430 of SLUS-21386, 0x1A4508-0x1A4544): loops while the
        // queue's read pointer (gp-0x5AE8) differs from its write pointer (gp-0x5AE4) or the busy count (gp-0x5AF0) is
        // not zero, calling the hook at gp-0x6FE8 (if any) each time. The VIF1 DMA end handler (0x1A37D8) moves them.
        // At the backward branch $s0 was already overwritten by the delay slot, so the state is read from memory.
        // What it waits for is the VBlank: 0x1A37D8 kicks no chain while a flip is pending (gp-0x5B51), which the
        // VBlank start handler (0x1A3D48) clears; the EE scheduler has that event at a fixed EE cycle.
        constexpr uint32_t kKickLoopPc = TOA_A(0x1A4508u);
        constexpr uint32_t kKickLoopWords[] = {
            TOA_A(0x8F83A518u), 0x0000802Du, TOA_A(0x8F82A51Cu), 0x54620005u, 0x24100001u, TOA_A(0x9382A510u), 0x10400003u, TOA_A(0x8F829018u),
            0x24100001u, TOA_A(0x8F829018u), 0x10400003u, 0x0200202Du, 0x0040F809u, 0x0240282Du, 0x1600FFF1u, 0x3C100001u,
        };

        // Where one of the loop's own loads reads: its offset from $gp, the low half of its word. The offsets differ between
        // the releases (the ones above are the USA's), and the words are compared with the game's code before any use.
        constexpr uint32_t gpOffset(size_t word)
        {
            return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(kKickLoopWords[word] & 0xFFFFu)));
        }
        constexpr uint32_t kQueueRead = gpOffset(0), kQueueWrite = gpOffset(2), kBusyCount = gpOffset(5), kHook = gpOffset(7);

        uint32_t read32(const uint8_t *rdram, uint32_t address)
        {
            uint32_t value = 0u;
            std::memcpy(&value, rdram + (address & (PS2_RAM_SIZE - 1u) & ~3u), sizeof(value));
            return value;
        }

        uint8_t read8(const uint8_t *rdram, uint32_t address)
        {
            return rdram[address & (PS2_RAM_SIZE - 1u)];
        }

        struct Stats
        {
            int codeMatches = -1; // the loop's code checked at the first visit
            bool open = false;    // a wait in progress
            uint64_t start = 0u;  // EE cycle of its first checkpoint
            uint64_t last = 0u;   // EE cycle of its latest checkpoint
            uint64_t waits = 0u;
            uint64_t checkpoints = 0u;
            uint64_t totalCycles = 0u;
            uint64_t maxCycles = 0u;
            uint64_t queueBusy = 0u; // checkpoints with read != write pointer
            uint64_t countBusy = 0u; // checkpoints with the busy count set
            uint64_t withHook = 0u;  // checkpoints with a hook to call
            uint64_t skipped = 0u;   // EE cycles the skip advanced
            uint64_t nextReport = 0u;
            uint64_t reportStart = 0u;
        };
        Stats g_stats;

        // A wait ends when no checkpoint of the loop came for this many cycles (they come every few hundred).
        constexpr uint64_t kWaitGapCycles = 16384u;
        constexpr uint64_t kReportCycles = 294912000u * 5u; // about 5 s of EE time

        void closeWait()
        {
            if (!g_stats.open)
                return;
            const uint64_t cycles = g_stats.last - g_stats.start;
            ++g_stats.waits;
            g_stats.totalCycles += cycles;
            if (cycles > g_stats.maxCycles)
                g_stats.maxCycles = cycles;
            g_stats.open = false;
        }

        void report(uint64_t now)
        {
            if (g_stats.nextReport == 0u)
            {
                g_stats.nextReport = now + kReportCycles;
                g_stats.reportStart = now;
                return;
            }
            if (now < g_stats.nextReport)
                return;
            const double span = static_cast<double>(now - g_stats.reportStart);
            const double checkpoints = g_stats.checkpoints ? static_cast<double>(g_stats.checkpoints) : 1.0;
            std::fprintf(stderr,
                         "[ee-idle] frame kick wait: %llu waits, %.0f cycles each (max %llu), %.1f%% of EE time; "
                         "%llu checkpoints: queue %.0f%%, busy count %.0f%%, hook %.0f%%; %.1f%% skipped\n",
                         static_cast<unsigned long long>(g_stats.waits),
                         g_stats.waits ? static_cast<double>(g_stats.totalCycles) / static_cast<double>(g_stats.waits) : 0.0,
                         static_cast<unsigned long long>(g_stats.maxCycles),
                         span > 0.0 ? 100.0 * static_cast<double>(g_stats.totalCycles) / span : 0.0,
                         static_cast<unsigned long long>(g_stats.checkpoints),
                         100.0 * static_cast<double>(g_stats.queueBusy) / checkpoints,
                         100.0 * static_cast<double>(g_stats.countBusy) / checkpoints,
                         100.0 * static_cast<double>(g_stats.withHook) / checkpoints,
                         span > 0.0 ? 100.0 * static_cast<double>(g_stats.skipped) / span : 0.0);
            const int codeMatches = g_stats.codeMatches;
            g_stats = Stats{};
            g_stats.codeMatches = codeMatches;
            g_stats.nextReport = now + kReportCycles;
            g_stats.reportStart = now;
        }
    }

    const bool g_enabled = g_mode != Mode::Off;

    void atCheckpoint(PS2Runtime &runtime) noexcept
    {
        EeScheduler &ee = runtime.eeScheduler();
        const uint64_t now = ee.currentCycle();
        if (g_stats.open && now - g_stats.last > kWaitGapCycles)
            closeWait();
        report(now);
        R5900Context *ctx = ee.currentContext();
        if (!ctx || ctx->pc != kKickLoopPc)
            return;
        const uint8_t *rdram = ee.rdram();
        if (g_stats.codeMatches < 0)
        {
            g_stats.codeMatches = 1;
            for (size_t i = 0; i < std::size(kKickLoopWords); ++i)
                if (read32(rdram, kKickLoopPc + 4u * static_cast<uint32_t>(i)) != kKickLoopWords[i])
                    g_stats.codeMatches = 0;
            std::fprintf(stderr, "[ee-idle] frame kick wait at 0x%x: %s\n", kKickLoopPc,
                         g_stats.codeMatches ? "watched" : "other code there, left alone");
        }
        if (!g_stats.codeMatches)
            return;
        const uint32_t gp = GPR_U32(ctx, 28);
        const bool queue = read32(rdram, gp + kQueueRead) != read32(rdram, gp + kQueueWrite);
        const bool count = read8(rdram, gp + kBusyCount) != 0u;
        const bool hook = read32(rdram, gp + kHook) != 0u;
        if (!queue && !count)
            return; // the loop ends at its next test
        ++g_stats.checkpoints;
        g_stats.queueBusy += queue ? 1u : 0u;
        g_stats.countBusy += count ? 1u : 0u;
        g_stats.withHook += hook ? 1u : 0u;
        if (!g_stats.open)
        {
            g_stats.open = true;
            g_stats.start = now;
        }
        // Skip: the clock goes to the next scheduled event (or stops at an event posted from another thread), timers
        // and the IOP advancing with it, as the loop would have taken it there 32 cycles a turn. A hook would have to
        // be called each turn, so a wait with one runs as before. skipIdleCycles declines inside an interrupt, with
        // guest invocations queued or with a thread of the same or higher priority ready.
        if (g_mode == Mode::Skip && !hook)
            g_stats.skipped += ee.skipIdleCycles();
        g_stats.last = ee.currentCycle();
    }
}
