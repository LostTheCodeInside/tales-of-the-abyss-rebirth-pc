// Sony SDK functions replaced by the runtime's handlers (HLE): SIF RPC, IOP module loading and heap, file I/O
// and libcdvd. The runtime runs the IOP modules from the disc, but the EE reaches their RPC servers only through
// these handlers, and the CD and file functions are served from the disc image. Where each function is in
// SLUS_213.86: sdk_functions.inc (tools/find_sdk.py). Modelled on the Urban Reign port's hle_bindings.cpp.
#include "hle.h"

#include "ps2_runtime.h"
#include "ps2_runtime_calls.h"
#include "runtime/ee_scheduler.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <iostream>
#include <iterator>
#include <unordered_set>
#include <vector>
#include <string_view>
#include <unordered_map>

namespace toa
{
    namespace
    {
        struct SdkFunction
        {
            uint32_t address;
            std::string_view name;
            std::string_view method;
        };

        constexpr SdkFunction kSdkFunctions[] = {
#define X(address, name, method) {address, #name, method},
#include "sdk_functions.inc"
#undef X
        };

        // TOA_HLE_LOG=1: every call of a replaced function with its arguments, caller and result (the first 20 calls
        // of each function, then every 1000th), to follow the game's start-up.
        class CallLog
        {
        public:
            explicit CallLog(const R5900Context *ctx) : m_entry(ctx->pc), m_ra(getRegU32(ctx, 31)), m_ctx(ctx)
            {
                for (int i = 0; i < 4; ++i)
                {
                    m_args[i] = getRegU32(ctx, 4 + i);
                }
            }

            ~CallLog()
            {
                static const bool enabled = []
                {
                    const char *value = std::getenv("TOA_HLE_LOG");
                    return value && *value == '1';
                }();
                if (!enabled)
                {
                    return;
                }
                static std::atomic<uint32_t> counts[std::size(kSdkFunctions)];
                for (size_t i = 0; i < std::size(kSdkFunctions); ++i)
                {
                    if (kSdkFunctions[i].address != m_entry)
                    {
                        continue;
                    }
                    const uint32_t count = ++counts[i];
                    if (count <= 20 || count % 1000 == 0)
                    {
                        char result[32];
                        if (std::uncaught_exceptions() > m_exceptions)
                        {
                            std::snprintf(result, sizeof(result), "(switched thread)");
                        }
                        else
                        {
                            std::snprintf(result, sizeof(result), "0x%x", getRegU32(m_ctx, 2));
                        }
                        std::printf("[hle] #%u %.*s(0x%x, 0x%x, 0x%x, 0x%x) from 0x%x = %s\n", count,
                                    static_cast<int>(kSdkFunctions[i].name.size()), kSdkFunctions[i].name.data(),
                                    m_args[0], m_args[1], m_args[2], m_args[3], m_ra - 8, result);
                        std::fflush(stdout);
                    }
                    return;
                }
            }

        private:
            uint32_t m_entry;
            uint32_t m_ra;
            uint32_t m_args[4]{};
            const R5900Context *m_ctx;
            int m_exceptions = std::uncaught_exceptions();
        };

        // The recompiler's stub body: return to $ra unless the handler redirects.
        template <PS2Runtime::RecompiledFunction Handler>
        void trampoline(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const CallLog log(ctx);
            ctx->pc = getRegU32(ctx, 31);
            Handler(rdram, ctx, runtime);
        }

        const std::unordered_map<std::string_view, PS2Runtime::RecompiledFunction> &syscallHandlers()
        {
            static const std::unordered_map<std::string_view, PS2Runtime::RecompiledFunction> handlers = {
#define TOA_SYSCALL_ENTRY(name) {#name, &trampoline<&ps2_syscalls::name>},
                PS2_SYSCALL_LIST(TOA_SYSCALL_ENTRY)
#undef TOA_SYSCALL_ENTRY
            };
            return handlers;
        }

        const std::unordered_map<std::string_view, PS2Runtime::RecompiledFunction> &stubHandlers()
        {
            static const std::unordered_map<std::string_view, PS2Runtime::RecompiledFunction> handlers = {
#define TOA_STUB_ENTRY(name) {#name, &trampoline<&ps2_stubs::name>},
                PS2_STUB_LIST(TOA_STUB_ENTRY)
#undef TOA_STUB_ENTRY
            };
            return handlers;
        }

        // sceSifQueryMaxFreeMemSize (Sony's iopheap call 6), which the runtime has no handler for. The CEI library's
        // set-up (0x002C4560) checks that the IOP has 0x7D010 bytes free before it allocates them, and loops forever
        // otherwise.
        void sceSifQueryMaxFreeMemSize(uint8_t *, R5900Context *ctx, PS2Runtime *runtime)
        {
            setReturnU32(ctx, runtime ? EeScheduler::iopMaxFreeMemory(*runtime) : 0u);
        }

        // Copies guest bytes; false when part of the range is not EE memory.
        bool readGuest(const uint8_t *rdram, uint32_t address, uint8_t *destination, uint32_t size)
        {
            for (uint32_t i = 0; i < size; ++i)
            {
                const uint8_t *source = getConstMemPtr(rdram, address + i);
                if (!source)
                {
                    return false;
                }
                destination[i] = *source;
            }
            return true;
        }

        // _sceSifSendCmd(cid, mode, packet, size, extra source, extra destination, extra size): the libsif sender
        // behind sceSifSendCmd and isceSifSendCmd. The game's copy sends the packet by SIF DMA to the IOP command
        // buffer that its sceSifInitCmd learns from the IOP; that never ran (sceSifInitRpc is replaced), so the
        // commands the CEI library sends to CEI.IRX went to IOP address 0. Here the packet goes to the handler the IOP
        // module registered for the id. Like a SIF DMA, the send succeeds even when no module handles the id.
        void sifSendCmd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t commandId = getRegU32(ctx, 4);
            const uint32_t packet = getRegU32(ctx, 6);
            const uint32_t size = getRegU32(ctx, 7);
            const uint32_t extraSource = getRegU32(ctx, 8);
            const uint32_t extraDestination = getRegU32(ctx, 9);
            const uint32_t extraSize = getRegU32(ctx, 10);
            uint8_t bytes[112];
            if (!runtime || size < 16u || size > sizeof(bytes) || !readGuest(rdram, packet, bytes, size))
            {
                setReturnU32(ctx, 0u);
                return;
            }
            // The header as libsif fills it in: packet and extra data sizes, where the extra data goes, the id.
            const uint32_t sizes = (size & 0xFFu) | (extraSize << 8);
            std::memcpy(bytes + 0, &sizes, 4);
            std::memcpy(bytes + 4, &extraDestination, 4);
            std::memcpy(bytes + 8, &commandId, 4);
            if (uint8_t *header = getMemPtr(rdram, packet))
            {
                std::memcpy(header, bytes, 12);
            }
            if (extraSize != 0u && extraSource != 0u && extraDestination != 0u)
            {
                std::vector<uint8_t> extra(extraSize);
                if (!readGuest(rdram, extraSource, extra.data(), extraSize) ||
                    !runtime->writeIopMemory(extraDestination, extra.data(), extra.size()))
                {
                    setReturnU32(ctx, 0u);
                    return;
                }
            }
            static uint32_t nextId = 1;
            if (!EeScheduler::sendIopSifCommand(*runtime, commandId, bytes, size))
            {
                static std::unordered_set<uint32_t> reported;
                if (reported.insert(commandId).second)
                {
                    std::cerr << "HLE: SIF command 0x" << std::hex << commandId << std::dec
                              << " from the EE has no IOP handler; dropped" << std::endl;
                }
            }
            setReturnU32(ctx, nextId++);
        }

        // Handlers of this port, for functions the runtime does not serve.
        const std::unordered_map<std::string_view, PS2Runtime::RecompiledFunction> &ownHandlers()
        {
            static const std::unordered_map<std::string_view, PS2Runtime::RecompiledFunction> handlers = {
                {"sceSifQueryMaxFreeMemSize", &trampoline<&sceSifQueryMaxFreeMemSize>},
                {"_sceSifSendCmd", &trampoline<&sifSendCmd>},
            };
            return handlers;
        }

        // This port's handlers first, then the recompiler's resolution order: the syscall list, then the stubs.
        PS2Runtime::RecompiledFunction resolveHandler(std::string_view name)
        {
            if (const auto own = ownHandlers().find(name); own != ownHandlers().end())
            {
                return own->second;
            }
            if (const std::string_view syscall = ps2_runtime_calls::resolveSyscallName(name); !syscall.empty())
            {
                return syscallHandlers().at(syscall);
            }
            if (const std::string_view stub = ps2_runtime_calls::resolveStubName(name); !stub.empty())
            {
                return stubHandlers().at(stub);
            }
            return nullptr;
        }

        // TOA_HLE_SKIP=name,name: leave those functions to the recompiled game code.
        bool skipped(std::string_view name)
        {
            const char *list = std::getenv("TOA_HLE_SKIP");
            std::string_view rest = list ? list : "";
            while (!rest.empty())
            {
                const size_t comma = rest.find(',');
                if (rest.substr(0, comma) == name)
                {
                    return true;
                }
                rest = comma == std::string_view::npos ? std::string_view() : rest.substr(comma + 1);
            }
            return false;
        }
    }

    void installHle(PS2Runtime &runtime)
    {
        size_t bound = 0;
        for (const SdkFunction &function : kSdkFunctions)
        {
            if (skipped(function.name))
            {
                std::cout << "HLE: " << function.name << " skipped (TOA_HLE_SKIP)\n";
                continue;
            }
            const PS2Runtime::RecompiledFunction handler = resolveHandler(function.name);
            if (!handler)
            {
                std::cerr << "HLE: no runtime handler for " << function.name << "\n";
                continue;
            }
            if (runtime.replaceFunction(function.address, handler))
            {
                ++bound;
            }
            else
            {
                std::cerr << "HLE: could not replace " << function.name << " at 0x" << std::hex << function.address
                          << std::dec << "\n";
            }
        }
        std::cout << "HLE: " << bound << " of " << std::size(kSdkFunctions) << " SDK functions bound" << std::endl;
    }
}
