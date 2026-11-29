#pragma once
// The masked PATH3 FIFO (VIF1 MSKPATH3), one GIF packet (up to its EOP) per entry.
//
// The game masks PATH3, kicks one GIF chain with several texture uploads (CLUT and texture per GIF packet, into GS
// memory the next upload overwrites) and then opens the mask once per texture from its VIF1 list (MSKPATH3 0 followed
// by MSKPATH3 1, the draws using that texture after it). The GIF lets one packet through per such window: PATH3 stops
// at the end of the packet in flight when the mask comes back. So each MSKPATH3 0 releases one packet; releasing the
// whole chain at the first window put every upload before the first draw (title screen map 648: speckled floor,
// black window; finding 011 section 3.21).
//
// Internal to ps2_memory.cpp, ps2_vif1_interpreter.cpp and ps2_save_state.cpp. It adds no member to PS2Memory (that
// header is included by all generated code): the tag walk lives in a side table keyed by the PS2Memory, and the
// functions take the FIFO, the buffer pool and the emit function of the caller.
//
// Threads: the FIFO and the walk are touched only by the thread that runs PATH3 submissions and the VIF1 interpreter:
// the EE thread without PS2X_MTVU, the VU worker with it (both through PS2Memory::processPendingTransfers, GIF items
// before VIF1 items, in queue order). The EE thread touches them otherwise only after asyncvif::sync() (VIF1_FBRST
// write, save and load of a state) or before the worker exists (initialize), when the worker is idle.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ps2x::path3
{
    using Fifo = std::vector<std::vector<uint8_t>>;

    // GIF tag walk over every PATH3 packet (not saved: a loaded state starts at a tag).
    struct Walk
    {
        uint32_t remainingQw = 0u; // data qwords left in the current GIF tag
        bool eop = false;          // the current tag ends its packet
        bool open = false;         // the FIFO's last entry is a packet whose EOP has not been queued yet
        bool windowSeen = false;   // an MSKPATH3 0 let a packet through since the FIFO was last empty
    };

    namespace detail
    {
        // One slot per PS2Memory address ever seen (the game has one). Slots are never freed and their owner never
        // changes, so a slot pointer read from `last` stays valid on every thread without a lock.
        struct Slot
        {
            const void *owner;
            Walk walk;
        };
        inline std::mutex &tableMutex()
        {
            static std::mutex mutex;
            return mutex;
        }
        inline std::unordered_map<const void *, std::unique_ptr<Slot>> &table()
        {
            static std::unordered_map<const void *, std::unique_ptr<Slot>> t;
            return t;
        }
        inline std::atomic<Slot *> &last()
        {
            static std::atomic<Slot *> slot{nullptr};
            return slot;
        }
        inline Walk &walkOfSlow(const void *owner)
        {
            std::lock_guard<std::mutex> lock(tableMutex());
            std::unique_ptr<Slot> &slot = table()[owner];
            if (!slot)
                slot = std::make_unique<Slot>(Slot{owner, Walk{}});
            last().store(slot.get(), std::memory_order_release);
            return slot->walk;
        }
    }

    // Side table: the reference stays valid for the life of the process. Lock-free while one PS2Memory is in use.
    inline Walk &walkOf(const void *owner)
    {
        detail::Slot *slot = detail::last().load(std::memory_order_acquire);
        if (slot && slot->owner == owner)
            return slot->walk;
        return detail::walkOfSlow(owner);
    }

    // Initialize, load and destruction of the PS2Memory: the next walkOf() starts at a tag. Same threads as the walk.
    inline void forget(const void *owner)
    {
        walkOf(owner) = Walk{};
    }

    // PS2X_PATH3_STATS=1: why the native GIF chain fast paths (ps2_memory.cpp) declined a chain, and how PATH3 data
    // went, as "[path3-stats]" lines about every 5 s (cumulative since start).
    namespace stats
    {
        enum Reason : int
        {
            Calls,   // every call (calls - the refusals below - taken = refused by the fast path's later checks)
            Async,   // async VIF (PS2X_MTVU) active: the chain goes to the VU worker
            NoMem,   // no RDRAM or GS memory
            Masked,  // PATH3 masked
            Fifo,    // masked-FIFO packets still waiting for a MSKPATH3 window
            WalkMid, // the tag walk is inside a packet (the last PATH3 data ended without its EOP)
            Arbiter, // GIF arbiter not empty
            Taken,   // the fast path ran the chain
            kReasons
        };
        enum Event : int
        {
            SubmitUnmasked,
            SubmitMasked,
            ReleaseOne,
            ReleaseAll,
            kEvents
        };
        inline bool enabled()
        {
            static const bool on = []
            {
                const char *v = std::getenv("PS2X_PATH3_STATS");
                return v && *v == '1';
            }();
            return on;
        }
        inline std::atomic<uint64_t> &reason(int chain, int r)
        {
            static std::atomic<uint64_t> counters[2][kReasons];
            return counters[chain][r];
        }
        inline std::atomic<uint64_t> &event(int e)
        {
            static std::atomic<uint64_t> counters[kEvents];
            return counters[e];
        }
        inline void report()
        {
            using clock = std::chrono::steady_clock;
            static const clock::time_point start = clock::now();
            static std::atomic<int64_t> nextMs{5000};
            const int64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - start).count();
            int64_t due = nextMs.load(std::memory_order_relaxed);
            if (ms < due || !nextMs.compare_exchange_strong(due, ms + 5000, std::memory_order_relaxed))
                return;
            static const char *const names[kReasons] = {"calls", "async", "nomem", "masked", "fifo", "walk",
                                                         "arbiter", "taken"};
            char line[1024];
            int n = std::snprintf(line, sizeof(line), "[path3-stats] t=%.1f", ms / 1000.0);
            for (int chain = 0; chain < 2; ++chain)
            {
                n += std::snprintf(line + n, sizeof(line) - n, chain ? " | packed" : " | image");
                for (int r = 0; r < kReasons; ++r)
                    n += std::snprintf(line + n, sizeof(line) - n, " %s=%llu", names[r],
                                       static_cast<unsigned long long>(reason(chain, r).load(std::memory_order_relaxed)));
            }
            std::snprintf(line + n, sizeof(line) - n, " | submit unmasked=%llu masked=%llu releaseOne=%llu releaseAll=%llu",
                          static_cast<unsigned long long>(event(SubmitUnmasked).load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(event(SubmitMasked).load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(event(ReleaseOne).load(std::memory_order_relaxed)),
                          static_cast<unsigned long long>(event(ReleaseAll).load(std::memory_order_relaxed)));
            std::fprintf(stderr, "%s\n", line);
        }
        // The clock is read only every 256th counted item (the counters run in the speed matrix too).
        inline void tick()
        {
            static std::atomic<uint32_t> ticks{0u};
            if ((ticks.fetch_add(1u, std::memory_order_relaxed) & 255u) == 0u)
                report();
        }
        // chain 0 = tryProcessNativeGifImageUploadChain, 1 = tryProcessNativeGifPackedChain. Returns `taken`.
        inline bool count(int chain, Reason r)
        {
            if (enabled())
            {
                reason(chain, r).fetch_add(1u, std::memory_order_relaxed);
                tick();
            }
            return r == Taken;
        }
        inline void note(Event e)
        {
            if (enabled())
            {
                event(e).fetch_add(1u, std::memory_order_relaxed);
                tick();
            }
        }
    }

    // Walks `data` (whole qwords), calls onPacketEnd(offset just past the EOP) per packet end. Returns bytes walked.
    template <typename OnPacketEnd>
    uint32_t walk(Walk &w, const uint8_t *data, uint32_t sizeBytes, OnPacketEnd &&onPacketEnd)
    {
        const uint32_t size = sizeBytes & ~15u;
        uint32_t pos = 0u;
        while (pos < size)
        {
            if (w.remainingQw == 0u)
            {
                uint64_t tag;
                std::memcpy(&tag, data + pos, sizeof(tag));
                pos += 16u;
                const uint32_t nloop = static_cast<uint32_t>(tag & 0x7FFFu);
                const uint32_t flg = static_cast<uint32_t>((tag >> 58) & 0x3u);
                const uint32_t nregField = static_cast<uint32_t>((tag >> 60) & 0xFu);
                const uint32_t nreg = nregField != 0u ? nregField : 16u;
                w.eop = ((tag >> 15) & 0x1u) != 0u;
                w.remainingQw = flg == 0u ? nloop * nreg : (flg == 1u ? (nloop * nreg + 1u) / 2u : nloop);
            }
            const uint32_t take = std::min(w.remainingQw, (size - pos) / 16u);
            pos += take * 16u;
            w.remainingQw -= take;
            if (w.remainingQw == 0u && w.eop)
            {
                w.eop = false;
                onPacketEnd(pos);
            }
        }
        return size;
    }

    constexpr size_t kPoolMax = 128u;
    constexpr size_t kPoolBufferMax = 512u * 1024u;

    // Releases the oldest packet: emit(data, size), then the buffer goes back to the bounded pool.
    template <typename Emit>
    void emitFront(Fifo &fifo, Fifo &pool, Emit &&emit)
    {
        std::vector<uint8_t> packet = std::move(fifo.front());
        fifo.erase(fifo.begin());
        if (packet.size() >= 16u)
            emit(packet.data(), static_cast<uint32_t>(packet.size()));
        if (pool.size() < kPoolMax && packet.capacity() <= kPoolBufferMax)
            pool.push_back(std::move(packet));
    }

    // PATH3 data submitted while PATH3 is masked: split into GIF packets, one FIFO entry each.
    template <typename Emit>
    void queue(Fifo &fifo, Fifo &pool, Walk &w, const uint8_t *data, uint32_t sizeBytes, Emit &&emit)
    {
        // Packets the last MSKPATH3 0 windows did not take (the list opened fewer windows than it queued packets) go
        // out ahead of a new chain instead of piling up behind it.
        if (w.windowSeen && !fifo.empty())
        {
            while (!fifo.empty())
                emitFront(fifo, pool, emit);
            w.open = false;
        }
        w.windowSeen = false;
        stats::note(stats::SubmitMasked);
        auto append = [&](uint32_t from, uint32_t to, bool ends)
        {
            if (to <= from)
                return;
            if (!w.open)
            {
                std::vector<uint8_t> buffer;
                if (!pool.empty())
                {
                    buffer = std::move(pool.back());
                    pool.pop_back();
                }
                buffer.clear();
                fifo.push_back(std::move(buffer));
            }
            std::vector<uint8_t> &back = fifo.back();
            back.insert(back.end(), data + from, data + to);
            w.open = !ends;
        };
        uint32_t start = 0u;
        const uint32_t end = walk(w, data, sizeBytes, [&](uint32_t packetEnd)
                                  {
                                      append(start, packetEnd, true);
                                      start = packetEnd;
                                  });
        append(start, end, false);
    }

    // VIF1 MSKPATH3 1 -> 0: lets one packet through. False if the FIFO was empty.
    template <typename Emit>
    bool releaseOne(Fifo &fifo, Fifo &pool, Walk &w, Emit &&emit)
    {
        if (fifo.empty())
            return false;
        stats::note(stats::ReleaseOne);
        if (fifo.size() == 1u)
            w.open = false; // the rest of that packet, if it comes masked, starts a new entry
        emitFront(fifo, pool, emit);
        w.windowSeen = true;
        return true;
    }

    // PATH3 unmasked (or the VIF1 reset): everything goes.
    template <typename Emit>
    void releaseAll(Fifo &fifo, Fifo &pool, Walk &w, Emit &&emit)
    {
        if (!fifo.empty())
            stats::note(stats::ReleaseAll);
        while (!fifo.empty())
            emitFront(fifo, pool, emit);
        w.open = false;
        w.windowSeen = false;
    }
}
