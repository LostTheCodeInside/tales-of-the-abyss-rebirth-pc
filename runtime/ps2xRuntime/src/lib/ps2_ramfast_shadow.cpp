// ramfast-1210 stage 1: the counters behind RAMFAST_READn / RAMFAST_WRITEn (ps2_ramfast_shadow.h). Empty without
// the compile define PS2X_RAMFAST_SHADOW.
#ifdef PS2X_RAMFAST_SHADOW

#include "ps2_ramfast_shadow.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace ps2x::ramfast
{
    namespace
    {
        constexpr const char *kClassNames[kClasses] = {"?", "SP", "GP", "FN", "BLK", "OTHER"};

        // Thread blocks: a fixed table (never freed, so a thread that ended still counts). Past kMaxThreads every
        // further thread shares the overflow block, whose single-writer rule then no longer holds: its counts may
        // lose increments, which the report says.
        constexpr size_t kMaxThreads = 64;
        std::mutex g_threadsMutex;
        std::array<Counters *, kMaxThreads> g_threads{};
        size_t g_threadCount = 0;
        Counters g_overflowBlock{};
        bool g_overflowUsed = false;

        // Special hits per (pc, class): open addressing, mutex-guarded (a hit is rare; a hit means the class would
        // be wrong to skip the check).
        struct Hit
        {
            uint32_t pc = 0;
            uint8_t cls = 0;
            bool used = false;
            uint32_t firstAddr = 0;
            uint32_t size = 0;
            uint64_t count = 0;
        };
        constexpr size_t kHitSlots = 4096;
        std::mutex g_hitsMutex;
        std::array<Hit, kHitSlots> g_hits{};
        size_t g_hitEntries = 0;
        uint64_t g_hitsDropped = 0; // table full

        std::atomic<uint64_t> g_fields{0};

        // PS2X_RAMFAST_SHADOW_ABORT: "1" = any class, or a comma list of class names (sp,gp,fn,blk,other; any
        // case; an unknown name is reported at start), e.g.
        // "sp,gp" for the stage-2 spgp proof (OTHER, and FN/BLK behind a guard, may hit scratchpad legitimately).
        bool sameIgnoringCase(const char *a, const char *b, size_t n)
        {
            for (size_t i = 0; i < n; ++i)
            {
                const char x = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] - 'A' + 'a') : a[i];
                if (x != b[i])
                    return false;
            }
            return true;
        }

        unsigned envAbortMask(const char *name)
        {
            const char *v = std::getenv(name);
            if (!v || !*v || (v[0] == '0' && v[1] == '\0'))
                return 0u;
            if (v[0] == '1' && v[1] == '\0')
                return (1u << kClasses) - 1u;
            static const char *const kLower[kClasses] = {"unknown", "sp", "gp", "fn", "blk", "other"};
            unsigned mask = 0u;
            const char *p = v;
            while (*p)
            {
                const char *e = p;
                while (*e && *e != ',')
                    ++e;
                const size_t len = static_cast<size_t>(e - p);
                bool known = false;
                for (unsigned k = 0; k < kClasses; ++k)
                {
                    if (std::strlen(kLower[k]) == len && sameIgnoringCase(p, kLower[k], len))
                    {
                        mask |= 1u << k;
                        known = true;
                    }
                }
                if (!known && len > 0)
                    std::fprintf(stderr, "[ramfast] %s: unknown class '%.*s' ignored (sp,gp,fn,blk,other or 1)\n", name,
                                 static_cast<int>(len), p);
                p = *e ? e + 1 : e;
            }
            return mask;
        }

        uint64_t envFields(const char *name, uint64_t fallback)
        {
            const char *v = std::getenv(name);
            if (!v || !*v)
                return fallback;
            char *end = nullptr;
            const unsigned long long n = std::strtoull(v, &end, 10);
            return (end && *end == '\0') ? static_cast<uint64_t>(n) : fallback;
        }

        const unsigned g_abortMask = []
        {
            const unsigned mask = envAbortMask("PS2X_RAMFAST_SHADOW_ABORT");
            std::fprintf(stderr, "[ramfast] shadow build: report every %llu fields, abort on special hit in classes 0x%02X\n",
                         static_cast<unsigned long long>(envFields("PS2X_RAMFAST_SHADOW_EVERY", 600u)), mask);
            return mask;
        }();
        const uint64_t g_every = envFields("PS2X_RAMFAST_SHADOW_EVERY", 600u);

        // The last report at a normal exit (a killed process gives none: the periodic report covers that).
        struct ExitReport
        {
            ~ExitReport() { report("exit"); }
        } g_exitReport;
    }

    Counters *registerThread() noexcept
    {
        std::lock_guard<std::mutex> lock(g_threadsMutex);
        Counters *c = nullptr;
        if (g_threadCount < kMaxThreads)
        {
            c = new (std::nothrow) Counters{};
            if (c)
                g_threads[g_threadCount++] = c;
        }
        if (!c)
        {
            c = &g_overflowBlock;
            g_overflowUsed = true;
        }
        t_counters = c;
        return c;
    }

    void specialHit(uint32_t addr, uint32_t size, unsigned cls, uint32_t pc) noexcept
    {
        Counters *c = t_counters ? t_counters : registerThread();
        bump(c->special[cls < kClasses ? cls : 0u]);
        bool first = false;
        {
            std::lock_guard<std::mutex> lock(g_hitsMutex);
            const uint32_t key = (pc >> 2) * 8u + cls;
            size_t slot = (key * 2654435761u) & (kHitSlots - 1u);
            for (size_t probe = 0; probe < kHitSlots; ++probe, slot = (slot + 1u) & (kHitSlots - 1u))
            {
                Hit &h = g_hits[slot];
                if (!h.used)
                {
                    if (g_hitEntries + 1u >= kHitSlots) // keep one slot free so a lookup always ends
                    {
                        ++g_hitsDropped;
                        break;
                    }
                    h.used = true;
                    h.pc = pc;
                    h.cls = static_cast<uint8_t>(cls);
                    h.firstAddr = addr;
                    h.size = size;
                    h.count = 1u;
                    ++g_hitEntries;
                    first = true;
                    break;
                }
                if (h.pc == pc && h.cls == cls)
                {
                    ++h.count;
                    break;
                }
            }
        }
        (void)first;
        if ((g_abortMask & (1u << (cls < kClasses ? cls : 0u))) != 0u)
        {
            std::fprintf(stderr, "[ramfast] ABORT: special address 0x%08X (%u bytes) at guest pc 0x%08X, class %s "
                                 "(PS2X_RAMFAST_SHADOW_ABORT)\n",
                         addr, size, pc, kClassNames[cls < kClasses ? cls : 0u]);
            report("abort");
            std::fflush(stderr);
            std::abort();
        }
    }

    void onVblank() noexcept
    {
        const uint64_t fields = g_fields.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (g_every != 0u && fields % g_every == 0u)
            report("periodic");
    }

    void report(const char *why) noexcept
    {
        uint64_t access[kClasses] = {}, special[kClasses] = {}, mis[kClasses][kSizeSlots] = {};
        size_t threads = 0;
        bool overflow = false;
        {
            std::lock_guard<std::mutex> lock(g_threadsMutex);
            threads = g_threadCount;
            overflow = g_overflowUsed;
            auto add = [&](const Counters &c)
            {
                for (unsigned k = 0; k < kClasses; ++k)
                {
                    access[k] += c.access[k].load(std::memory_order_relaxed);
                    special[k] += c.special[k].load(std::memory_order_relaxed);
                    for (unsigned s = 0; s < kSizeSlots; ++s)
                        mis[k][s] += c.misaligned[k][s].load(std::memory_order_relaxed);
                }
            };
            for (size_t i = 0; i < g_threadCount; ++i)
                add(*g_threads[i]);
            add(g_overflowBlock);
        }

        // The 4 busiest (pc, class) pairs of each class, and the pair count per class.
        constexpr size_t kTop = 4;
        Hit top[kClasses][kTop] = {};
        size_t topCount[kClasses] = {};
        size_t pairs[kClasses] = {};
        size_t entries = 0;
        uint64_t dropped = 0;
        {
            std::lock_guard<std::mutex> lock(g_hitsMutex);
            entries = g_hitEntries;
            dropped = g_hitsDropped;
            for (const Hit &h : g_hits)
            {
                if (!h.used)
                    continue;
                const unsigned c = h.cls < kClasses ? h.cls : 0u;
                ++pairs[c];
                Hit *t = top[c];
                size_t &count = topCount[c];
                size_t at = count;
                while (at > 0 && t[at - 1].count < h.count)
                    --at;
                if (at >= kTop)
                    continue;
                for (size_t j = std::min<size_t>(count, kTop - 1); j > at; --j)
                    t[j] = t[j - 1];
                t[at] = h;
                if (count < kTop)
                    ++count;
            }
        }

        char line[4096];
        int n = std::snprintf(line, sizeof(line),
                              "[ramfast] fields %llu (%s); accesses per class SP/GP/FN/BLK/OTHER %llu/%llu/%llu/%llu/%llu"
                              " (unknown %llu); special hits per class %llu/%llu/%llu/%llu/%llu (unknown %llu);"
                              " misaligned 2/4/8/16 B",
                              static_cast<unsigned long long>(g_fields.load(std::memory_order_relaxed)), why,
                              static_cast<unsigned long long>(access[1]), static_cast<unsigned long long>(access[2]),
                              static_cast<unsigned long long>(access[3]), static_cast<unsigned long long>(access[4]),
                              static_cast<unsigned long long>(access[5]), static_cast<unsigned long long>(access[0]),
                              static_cast<unsigned long long>(special[1]), static_cast<unsigned long long>(special[2]),
                              static_cast<unsigned long long>(special[3]), static_cast<unsigned long long>(special[4]),
                              static_cast<unsigned long long>(special[5]), static_cast<unsigned long long>(special[0]));
        for (unsigned k = 1; k <= kClasses && n > 0 && static_cast<size_t>(n) < sizeof(line); ++k)
        {
            const unsigned c = k % kClasses; // 1..5 then 0
            n += std::snprintf(line + n, sizeof(line) - static_cast<size_t>(n), " %s %llu/%llu/%llu/%llu",
                               kClassNames[c], static_cast<unsigned long long>(mis[c][0]),
                               static_cast<unsigned long long>(mis[c][1]), static_cast<unsigned long long>(mis[c][2]),
                               static_cast<unsigned long long>(mis[c][3]));
        }
        if (n > 0 && static_cast<size_t>(n) < sizeof(line))
            n += std::snprintf(line + n, sizeof(line) - static_cast<size_t>(n), "; top hit pcs (pc:count@first address)");
        for (unsigned k = 1; k <= kClasses && n > 0 && static_cast<size_t>(n) < sizeof(line); ++k)
        {
            const unsigned c = k % kClasses; // 1..5 then 0
            if (c == 0u && pairs[0] == 0u)
                continue;
            n += std::snprintf(line + n, sizeof(line) - static_cast<size_t>(n), " %s[%zu pairs]", kClassNames[c], pairs[c]);
            for (size_t i = 0; i < topCount[c] && n > 0 && static_cast<size_t>(n) < sizeof(line); ++i)
                n += std::snprintf(line + n, sizeof(line) - static_cast<size_t>(n), " 0x%08X:%llu@0x%08X", top[c][i].pc,
                                   static_cast<unsigned long long>(top[c][i].count), top[c][i].firstAddr);
        }
        if (n > 0 && static_cast<size_t>(n) < sizeof(line))
            std::snprintf(line + n, sizeof(line) - static_cast<size_t>(n),
                          " (%zu pairs%s); threads %zu%s\n", entries, dropped ? ", table full" : "", threads,
                          overflow ? " + shared overflow block (counts may lose increments)" : "");
        std::fputs(line, stderr);
        uint64_t total = 0;
        for (unsigned k = 0; k < kClasses; ++k)
            total += access[k];
        if (total == 0u && g_fields.load(std::memory_order_relaxed) > 0u)
            std::fputs("[ramfast] WARNING: no RAMFAST access counted: the generated code was not built with "
                       "PS2X_RAMFAST_SHADOW or not recompiled with ram_fast = \"shadow\" - these numbers prove nothing\n",
                       stderr);
    }
}

#endif // PS2X_RAMFAST_SHADOW
