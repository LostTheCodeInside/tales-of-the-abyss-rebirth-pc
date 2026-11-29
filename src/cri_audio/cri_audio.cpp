// TOA_CRI_AUDIO (cri_audio.h). The RNA layer: ADXT reaches CRI's PS2 output code (PS2RNA 1.32, 0x00200018-0x0020205F)
// only through the thin wrappers at 0x001E2170-0x001E2577 (one per RNA function: a jump to PS2RNA's), so they are
// where the PCM path is cut (docs/findings/013-sound-adx.md, "The RNA interface").
#include "cri_audio.h"
#include "rna_native.h"

#include "ps2_runtime.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <string>
#include <utility>

namespace toa::cri_audio
{
    namespace
    {
        // Traced entries: the RNA wrappers, then PS2RNA's per-tick work (to see its cadence).
        struct Entry
        {
            uint32_t address;
            const char *name; // what it reaches (PS2RNA function), or what it is
        };
        constexpr Entry kTraced[] = {
            {0x001E2170u, "rna_ch_query(0x204cc0)"},
            {0x001E21A8u, "rna(0x200ce8)"},
            {0x001E21C0u, "rna(0x200e80) rpc 0x40e"},
            {0x001E21D8u, "rna(0x200ef0) rpc 0x40f"},
            {0x001E21F0u, "rna(0x200f58)"},
            {0x001E2208u, "rna(0x200fa8)"},
            {0x001E2220u, "rna(0x200ff8)"},
            {0x001E2238u, "rna(0x201000)"},
            {0x001E2250u, "rna(0x201090)"},
            {0x001E2268u, "rna(0x201118)"},
            {0x001E2280u, "rna_init(0x200a18)"},
            {0x001E2298u, "rna(0x201140)"},
            {0x001E22B8u, "rna_create(0x201200)"},
            {0x001E22D0u, "rna_destroy(0x2015a0)"},
            {0x001E2308u, "rna(0x201688)"},
            {0x001E2320u, "rna(0x2016d0)"},
            {0x001E2338u, "rna_set_trans_sw(0x201730)"},
            {0x001E2350u, "rna_set_play_sw(0x2017c8)"},
            {0x001E2368u, "rna_get_time(0x201920)"},
            {0x001E2380u, "rna_get_num_data(0x201958)"},
            {0x001E2398u, "rna_get_num_room(0x2019c0)"},
            {0x001E23B0u, "rna_get_stat(not implemented)"},
            {0x001E23E8u, "rna_exec_server(0x201be0)"},
            {0x001E2400u, "rna(0x201c88)"},
            {0x001E2418u, "rna(0x201cd0)"},
            {0x001E2430u, "rna(0x201d00)"},
            {0x001E2448u, "rna(0x201d78)"},
            {0x001E2460u, "rna(0x201db8)"},
            {0x001E2478u, "rna(0x201e08)"},
            {0x001E2490u, "rna(0x201e38)"},
            {0x001E24A8u, "rna(0x201ed0)"},
            {0x001E24C0u, "rna(0x201f00)"},
            {0x001E24D8u, "rna(0x201f30)"},
            {0x001E24F0u, "rna(0x201f68)"},
            {0x001E2508u, "rna(0x201f98)"},
            {0x001E2520u, "rna(0x202058)"},
            {0x001E2548u, "rna(0x2017f8)"},
            {0x001E2560u, "rna(0x201828)"},
            {0x001F9BE8u, "sjrmt_server"},
            {0x001F9878u, "sjrmt_exec(obj)"},
            {0x001FA7C0u, "dtx_server"},
            {0x002006A8u, "ps2rna_dtx_send(cb)"},
            {0x00200648u, "ps2rna_dtx_receive(cb)"},
        };
        constexpr size_t kCount = std::size(kTraced);
        constexpr uint32_t kLoggedCalls = 24u; // per entry, with arguments; after that only counted

        std::array<PS2Runtime::RecompiledFunction, kCount> g_original{};
        std::array<std::atomic<uint64_t>, kCount> g_calls{};
        std::array<uint64_t, kCount> g_reported{};
        std::mutex g_reportMutex;
        auto g_lastReport = std::chrono::steady_clock::now();

        void report()
        {
            std::lock_guard<std::mutex> lock(g_reportMutex);
            const auto now = std::chrono::steady_clock::now();
            if (now - g_lastReport < std::chrono::seconds(10))
                return;
            g_lastReport = now;
            std::string line = "[cri-audio] calls in the last 10 s:";
            for (size_t i = 0; i < kCount; ++i)
            {
                const uint64_t total = g_calls[i].load(std::memory_order_relaxed);
                if (total != g_reported[i])
                    line += " " + std::string(kTraced[i].name) + "=" + std::to_string(total - g_reported[i]);
                g_reported[i] = total;
            }
            std::cerr << line << std::endl;
        }

        template <size_t I>
        void traced(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint64_t n = g_calls[I].fetch_add(1u, std::memory_order_relaxed);
            const bool logged = n < kLoggedCalls;
            if (logged)
            {
                char text[256];
                std::snprintf(text, sizeof text, "[cri-audio] %s #%llu a0=%08x a1=%08x a2=%08x a3=%08x ra=%08x",
                              kTraced[I].name, static_cast<unsigned long long>(n), getRegU32(ctx, 4), getRegU32(ctx, 5),
                              getRegU32(ctx, 6), getRegU32(ctx, 7), getRegU32(ctx, 31));
                std::cerr << text << std::endl;
            }
            report();
            g_original[I](rdram, ctx, runtime);
            // Reached only when the original returned here (the scheduler may also resume it later through the
            // function table, past this frame): its result, for the logged calls.
            if (logged)
            {
                char text[160];
                std::snprintf(text, sizeof text, "[cri-audio] %s #%llu -> v0=%08x", kTraced[I].name,
                              static_cast<unsigned long long>(n), getRegU32(ctx, 2));
                std::cerr << text << std::endl;
            }
        }

        template <size_t... I>
        constexpr std::array<PS2Runtime::RecompiledFunction, kCount> wrappers(std::index_sequence<I...>)
        {
            return {&traced<I>...};
        }

        PS2Runtime::RecompiledFunction *slot(uint32_t address)
        {
            if (address < g_ps2RecompiledFunctionTableBase || (address & 3u) != 0u)
                return nullptr;
            const uint32_t index = (address - g_ps2RecompiledFunctionTableBase) >> 2u;
            if (index >= g_ps2RecompiledFunctionTableSlotCount || !g_ps2RecompiledFunctionTable[index])
                return nullptr;
            return &g_ps2RecompiledFunctionTable[index];
        }
    }

    // rna_native.cpp: PS2X_CRI_EARLY_START's wrappers of PS2RNA's level setters (nothing when the knob is unset).
    void installEarlyLevelHooks(PS2Runtime::RecompiledFunction *(*slot)(uint32_t));

    void install()
    {
        // The native path is the default since the PC's listening test (finding 013); TOA_CRI_AUDIO=cri is CRI's own.
        const char *mode = std::getenv("TOA_CRI_AUDIO");
        const std::string value = mode && *mode ? mode : "native";
        if (value == "cri")
        {
            std::cerr << "[cri-audio] TOA_CRI_AUDIO=cri: CRI's own path (CRI_ADX_Driver on the IOP)" << std::endl;
            return;
        }
        if (value == "native")
        {
            // PS2RNA's functions that move data or report the mirrors; its setters only store fields, which the host
            // mixer reads, and its other functions stay CRI's.
            struct Native
            {
                uint32_t address;
                PS2Runtime::RecompiledFunction function;
            };
            constexpr Native kNative[] = {
                {0x00201BE0u, nativeExecServer},
                {0x00201958u, nativeGetNumData},
                {0x002019C0u, nativeGetNumRoom},
                {0x00201730u, nativeSetTransSw},
            };
            for (const Native &n : kNative)
                if (!slot(n.address))
                {
                    std::cerr << "[cri-audio] no recompiled function at 0x" << std::hex << n.address << std::dec
                              << ": CRI's own path" << std::endl;
                    return;
                }
            for (const Native &n : kNative)
                *slot(n.address) = n.function;
            installEarlyLevelHooks(&slot); // PS2X_CRI_EARLY_START only (rna_native.cpp)
            startInterimOutput();
            std::cerr << "[cri-audio] native: CRI's music and voices mixed on the host, without CRI_ADX_Driver" << std::endl;
            return;
        }
        if (value != "trace")
        {
            std::cerr << "[cri-audio] TOA_CRI_AUDIO=" << value << " is not a mode (native, cri, trace): CRI's own path" << std::endl;
            return;
        }
        constexpr auto kWrappers = wrappers(std::make_index_sequence<kCount>());
        size_t installed = 0;
        for (size_t i = 0; i < kCount; ++i)
        {
            PS2Runtime::RecompiledFunction *entry = slot(kTraced[i].address);
            if (!entry)
            {
                std::cerr << "[cri-audio] no recompiled function at 0x" << std::hex << kTraced[i].address << std::dec
                          << " (" << kTraced[i].name << "): not traced" << std::endl;
                continue;
            }
            g_original[i] = *entry;
            *entry = kWrappers[i];
            ++installed;
        }
        std::cerr << "[cri-audio] trace: " << installed << " of " << kCount << " RNA entries wrapped" << std::endl;
    }
}
