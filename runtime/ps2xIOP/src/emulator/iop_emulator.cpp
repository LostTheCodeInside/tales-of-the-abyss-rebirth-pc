#include <functional>
#include "iop_emulator.h"
#include <cstdlib>
#include <cstdio>
#include <algorithm>
#include <string>
#include <vector>
#include <unordered_map>
#include "imports/iop_cdvd.h"
#include "devices/iop_sio2.h"
#include "devices/iop_spu2.h"
#include "core/iop_cpu.h"
#include "imports/iop_heaplib.h"
#include "imports/iop_imports.h"
#include "imports/iop_intrman.h"
#include "imports/iop_ioman.h"
#include "core/iop_kernel.h"
#include "imports/iop_loadcore.h"
#include "core/iop_memory.h"
#include "services/iop_module_loader.h"
#include "services/iop_rpc.h"
#include "services/iop_pad_hle.h"
#include "imports/iop_stdio.h"
#include "imports/iop_sysclib.h"
#include "imports/iop_sysmem.h"
#include "imports/iop_timrman.h"
#include "imports/iop_vblank.h"
#include "iop_emulator_const.h"
#include "native/iop_native.h"
#include "native/iop_aot.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#if defined(__linux__)
#include <time.h>
#endif
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <utility>

namespace ps2x::iop::detail
{
    // The CPU state being executed, for diagnostics in device code (e.g. the IOP pc of an SPU2 register write).
    const IopCpuState *g_iopLogCpu = nullptr;
    void spu2DmaProgressAfterLoad(uint64_t clock); // iop_memory.cpp: drops the SPU2 DMA progress view after a load

    namespace
    {
        constexpr uint32_t kRamSize = IopMemory::RamSize;
        constexpr uint32_t kKernelHeapBase = IopMemory::HeapBase;
        constexpr uint32_t kKernelHeapLimit = IopMemory::HeapLimit;
        constexpr uint32_t kCallStackBase = kKernelHeapLimit;
        constexpr uint32_t kCallStackLimit = 0x001FFF00u;
        constexpr uint32_t kCallStackSize = 0x2000u;
        constexpr uint32_t kCallStackCapacity = (kCallStackLimit - kCallStackBase) / kCallStackSize;
        constexpr uint64_t kCdvdCompletionCycles = 128u;
        constexpr uint64_t kSifDmaBaseCycles = 64u;
        constexpr uint64_t kSifDmaBytesPerCycle = 4u;
        constexpr uint64_t kIopBatchCycles = 1024u;
        constexpr uint64_t kServerCallMaxCycles = kIopClockHz * 2u;

        uint32_t physicalAddress(uint32_t address)
        {
            return IopMemory::physicalAddress(address);
        }

        int32_t sign16(uint32_t value)
        {
            return static_cast<int16_t>(value & 0xFFFFu);
        }

        bool iequals(std::string_view lhs, std::string_view rhs)
        {
            if (lhs.size() != rhs.size())
                return false;
            for (size_t i = 0; i < lhs.size(); ++i)
            {
                if (std::tolower(static_cast<unsigned char>(lhs[i])) !=
                    std::tolower(static_cast<unsigned char>(rhs[i])))
                    return false;
            }
            return true;
        }

    }

    class IopEmulator::Impl final : public IopGuestExecutor
    {
    public:
        using CpuState = IopCpuState;

        struct Module
        {
            int id = 0;
            std::string path;
            std::string name;
            uint32_t base = 0;
            uint32_t size = 0;
            uint32_t entry = 0;
            uint32_t gp = 0;
            bool resident = false;

            template <typename Ar>
            void serialize(Ar &ar)
            {
                ps2x::state::fields(ar, id, path, name, base, size, entry, gp, resident);
            }
        };

        struct GuestCallback
        {
            uint32_t function = 0;
            uint32_t gp = 0;
        };

        struct ScheduledGuestCallback
        {
            uint32_t function = 0u;
            uint32_t gp = 0u;
            uint32_t argument = 0u;
            uint32_t argument2 = 0u; // $a1: the handler argument of a SIF command handler
        };

        explicit Impl(IopHost &hostRef)
            : host(hostRef),
              sysmem(host, memory),
              kernel(memory),
              cdvd(host, memory, kernel),
              vblank(kernel),
              rpc(host, memory, kernel),
              sysclib(memory),
              stdio(host, memory),
              heaplib(memory),
              intrman(memory),
              timrman(),
              ioman(memory),
              sio2(host, memory),
              padHle(host, memory),
              cpuCore(memory),
              imports(memory),
              loadcore(memory, imports)
        {
            // The pad HLE (finding 015) sees the RPCs and DMA through the bridge and the pads through the SIO2.
            rpc.setPadHle(&padHle);
            padHle.setDeviceSource(
                [](void *context, uint32_t port, uint32_t slot)
                {
                    const IopSio2 &sio = static_cast<Impl *>(context)->sio2;
                    const IopSio2::LastPoll &poll = sio.lastPoll(port, slot);
                    return IopPadHle::DeviceView{&sio.padAt(port, slot), poll.input, poll.polled};
                },
                this);
            reset();
        }

        void reset()
        {
            memory.reset();
            kernel.reset();
            modules.clear();
            imports.reset();
            rpc.reset();
            cdvd.reset();
            intrman.reset();
            timrman.reset();
            vblank.reset();
            ioman.reset();
            sio2.reset();
            padHle.reset();
            memory.attachSio2(&sio2);
            spu2.reset();
            spu2.setAudioSink([this](std::span<const int16_t> samples) { host.submitAudio(samples); });
            host.resetAudio();
            memory.attachSpu2(&spu2, &totalCycles);
            pendingDmaInterrupts.clear();
            nextDmaDue = 0u;
            pendingGuestCallbacks.clear();
            eeCommandRing = 0u; // the memory reset freed it
            eeCommandNext = 0u;
            nextModuleId = 1;
            moduleCursor = kModuleLoadBase;
            totalCycles = 0;
            totalInstructions = 0;
            eeCycleCarry = 0;
            eeSyncCycle = 0;
            activeCpu = nullptr;
            lastError.clear();
            servicingDmaInterrupts = false;
            servicingGuestCallbacks = false;
            criticalThreadId = 0;
            preemptedThreads.clear();
            callDepth = 0u;
            secrMcCommandHandler = {};
            secrMcDevIdHandler = {};
            checkKelfPathCallback = {};
            resetProfile();
            bindNativeRoutines();
        }

        uint8_t read8(uint32_t address) const
        {
            return memory.read8(address);
        }

        uint16_t read16(uint32_t address) const
        {
            return memory.read16(address);
        }

        uint32_t read32(uint32_t address) const
        {
            return memory.read32(address);
        }

        void write8(uint32_t address, uint8_t value)
        {
            memory.write8(address, value);
            schedulePendingDma();
        }

        void write16(uint32_t address, uint16_t value)
        {
            memory.write16(address, value);
            schedulePendingDma();
        }

        void write32(uint32_t address, uint32_t value)
        {
            memory.write32(address, value);
            schedulePendingDma();
        }

        void schedulePendingDma()
        {
            if (!memory.hasDmaStart())
                return;
            if (const auto dma = memory.takeDmaStart())
            {
                if (dma->delayCycles == IopMemory::kDmaCancelDelay)
                    pendingDmaInterrupts.erase(dma->irq);
                else
                    pendingDmaInterrupts[dma->irq] = totalCycles + dma->delayCycles;
                nextDmaDue = 0u; // rescan on the next service

            }
        }

        bool readRam(uint32_t address, void *destination, size_t size) const
        {
            return memory.readRam(address, destination, size);
        }

        bool writeRam(uint32_t address, const void *source, size_t size)
        {
            return memory.writeRam(address, source, size);
        }

        bool zeroRam(uint32_t address, size_t size)
        {
            return memory.zeroRam(address, size);
        }

        bool isHardwareAddress(uint32_t phys) const
        {
            return memory.isHardwareAddress(phys);
        }

        uint32_t allocate(uint32_t size, uint32_t alignment = 16u, std::optional<uint32_t> fixed = std::nullopt)
        {
            return memory.allocate(size, alignment, fixed);
        }

        bool freeAllocation(uint32_t address)
        {
            return memory.freeAllocation(address);
        }

        void log(LogLevel level, std::string_view text)
        {
            host.log(level, text);
        }

        bool checkInterrupt(CpuState &cpu)
        {
            const uint32_t status = cpu.cop0[12];
            if ((status & 1u) == 0u)
                return false;
            if ((status & 0x2u) != 0u)
                return false;
            const bool pending = memory.interruptControl() != 0u && (memory.interruptStatus() & memory.interruptMask()) != 0u;
            if (!pending)
                return false;
            cpu.cop0[13] |= 0x400u;
            cpuCore.raiseException(cpu, 0u, cpu.pc, false);
            return true;
        }

        enum class ImportDisposition
        {
            Handled,
            JumpToGuest,
            Missing,
        };

        ImportDisposition dispatchImport(const IopImportCall &call, CpuState &cpu)
        {
            const uint32_t a0 = cpu.gpr[4];
            auto setV0 = [&](uint32_t value)
            {
                cpu.gpr[2] = value;
            };

            if (iequals(call.library, "sysmem") && sysmem.dispatchImport(call.ordinal, cpu))
                return ImportDisposition::Handled;

            if (iequals(call.library, "cdvdman") && cdvd.dispatchImport(call.ordinal, cpu))
            {
                if (const auto callback = cdvd.takeCompletionCallback())
                {
                    pendingGuestCallbacks.emplace(
                        totalCycles + kCdvdCompletionCycles,
                        ScheduledGuestCallback{
                            callback->address,
                            callback->gp,
                            callback->reason,
                        });
                }
                return ImportDisposition::Handled;
            }

            if (iequals(call.library, "loadcore") && loadcore.dispatchImport(call.ordinal, cpu))
                return ImportDisposition::Handled;

            if (iequals(call.library, "thbase") || iequals(call.library, "threadman"))
            {
                return kernel.dispatchThreadImport(call.ordinal, cpu, totalCycles)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "thsemap"))
            {
                return kernel.dispatchSemaphoreImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "thevent"))
            {
                return kernel.dispatchEventImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "sifcmd"))
            {
                if (!rpc.dispatchSifCmdImport(call.ordinal, cpu))
                    return ImportDisposition::Missing;
                if (const auto callback = rpc.takeDmaCallback()) // sceSifSendCmdIntr's completion handler
                {
                    pendingGuestCallbacks.emplace(
                        totalCycles + kSifDmaBaseCycles + callback->bytes / kSifDmaBytesPerCycle,
                        ScheduledGuestCallback{callback->function, callback->gp, callback->argument});
                }
                return ImportDisposition::Handled;
            }
            if (iequals(call.library, "intrman") && intrman.dispatchImport(call.ordinal, cpu, *this))
                return ImportDisposition::Handled;
            if (iequals(call.library, "secrman"))
            {
                switch (call.ordinal)
                {
                case 4: // SecrSetMcCommandHandler
                    secrMcCommandHandler = {a0, cpu.gpr[28]};
                    setV0(0);
                    return ImportDisposition::Handled;
                case 5: // SecrSetMcDevIDHandler
                    secrMcDevIdHandler = {a0, cpu.gpr[28]};
                    setV0(0);
                    return ImportDisposition::Handled;
                case 6:
                    setV0(1);
                    return ImportDisposition::Handled;
                default:
                    break;
                }
            }
            if (iequals(call.library, "modload") && call.ordinal == 13u)
            {
                checkKelfPathCallback = {a0, cpu.gpr[28]};
                setV0(0);
                return ImportDisposition::Handled;
            }
            if (iequals(call.library, "ioman") && ioman.dispatchImport(call.ordinal, cpu, *this))
                return ImportDisposition::Handled;
            if (iequals(call.library, "sifman"))
            {
                if (!rpc.dispatchSifManImport(call.ordinal, cpu))
                    return ImportDisposition::Missing;
                if (const auto callback = rpc.takeDmaCallback())
                {
                    pendingGuestCallbacks.emplace(
                        totalCycles + kSifDmaBaseCycles + callback->bytes / kSifDmaBytesPerCycle,
                        ScheduledGuestCallback{callback->function, callback->gp, callback->argument});
                }
                return ImportDisposition::Handled;
            }
            if (iequals(call.library, "vblank") && vblank.dispatchImport(call.ordinal, cpu, totalCycles))
                return ImportDisposition::Handled;
            if (iequals(call.library, "timrman") && timrman.dispatchImport(call.ordinal, cpu, totalCycles))
                return ImportDisposition::Handled;
            if (iequals(call.library, "dmacman"))
            {
                switch (call.ordinal)
                {
                case 28:
                    setV0(sio2.dmaRequest(a0, cpu.gpr[5], cpu.gpr[6], cpu.gpr[7], memory.read32(cpu.gpr[29] + 16u)) ? 1u : 0u);
                    break;
                case 32:
                    (void)sio2.dmaTransfer(a0);
                    setV0(0);
                    break;
                default:
                    setV0(0);
                    break;
                }
                return ImportDisposition::Handled;
            }
            if (iequals(call.library, "stdio") && stdio.dispatchImport(call.ordinal, cpu))
                return ImportDisposition::Handled;
            if (iequals(call.library, "sysclib"))
            {
                return sysclib.dispatchImport(call.ordinal, cpu)
                           ? ImportDisposition::Handled
                           : ImportDisposition::Missing;
            }
            if (iequals(call.library, "heaplib") && heaplib.dispatchImport(call.ordinal, cpu))
                return ImportDisposition::Handled;

            const uint32_t target = imports.resolve(call.library, call.ordinal, call.version);
            if (target != 0u)
            {
                cpu.pc = target;
                cpu.branchPending = false;
                return ImportDisposition::JumpToGuest;
            }

            std::ostringstream out;
            out << "[IOP] unhandled import " << call.library << ':' << call.ordinal
                << " version=0x" << std::hex << call.version << " pc=0x" << cpu.pc;
            log(LogLevel::Warning, out.str());
            setV0(0);
            return ImportDisposition::Missing;
        }

        // PS2X_IOP_TRACE_PC=addr[,addr...] (hex): log a0-a3/ra/sp/cycle each time the IOP reaches one of these pcs.
        static const std::vector<uint32_t> &tracePcList()
        {
            static const std::vector<uint32_t> pcs = []
            {
                std::vector<uint32_t> list;
                if (const char *text = std::getenv("PS2X_IOP_TRACE_PC"))
                {
                    std::string items(text);
                    size_t start = 0;
                    while (start < items.size())
                    {
                        const size_t comma = items.find(',', start);
                        list.push_back(static_cast<uint32_t>(std::stoul(items.substr(start, comma - start), nullptr, 16)));
                        start = comma == std::string::npos ? items.size() : comma + 1;
                    }
                }
                return list;
            }();
            return pcs;
        }

        bool step(CpuState &cpu)
        {
            if (cpu.stopped)
                return false;
            if (cpu.pc == kThreadReturnSentinel || cpu.pc == kCallReturnSentinel)
            {
                cpu.stopped = true;
                return false;
            }
            if (physicalAddress(cpu.pc) >= kRamSize)
            {
                std::ostringstream out;
                out << "[IOP] execution outside RAM pc=0x" << std::hex << cpu.pc;
                log(LogLevel::Error, out.str());
                cpu.stopped = true;
                return false;
            }
            if (checkInterrupt(cpu))
                return true;

            static const std::vector<uint32_t> &tracePcs = tracePcList(); // PS2X_IOP_TRACE_PC
            // PS2X_IOP_PC_HIST=<seconds>: sample the IOP pc every 64 instructions and print the 25 hottest pcs (with the
            // current thread) every <seconds> of IOP time, to find busy loops.
            static const uint64_t histPeriod = []
            {
                const char *value = std::getenv("PS2X_IOP_PC_HIST");
                return value ? static_cast<uint64_t>(std::strtod(value, nullptr) * 36864000.0) : 0ull;
            }();
            if (histPeriod != 0u && (totalInstructions & 63u) == 0u)
            {
                static std::unordered_map<uint64_t, uint32_t> hist;
                static uint64_t nextReport = histPeriod;
                const IopThread *current = kernel.currentThread();
                ++hist[(static_cast<uint64_t>(current ? current->id : 0) << 32) | cpu.pc];
                if (totalCycles >= nextReport)
                {
                    nextReport = totalCycles + histPeriod;
                    std::vector<std::pair<uint32_t, uint64_t>> top;
                    uint64_t total = 0;
                    for (const auto &[key, count] : hist)
                    {
                        top.emplace_back(count, key);
                        total += count;
                    }
                    std::sort(top.rbegin(), top.rend());
                    std::fprintf(stderr, "[iop-pc-hist] %llu samples:", static_cast<unsigned long long>(total));
                    for (size_t i = 0; i < top.size() && i < 25u; ++i)
                        std::fprintf(stderr, " t%u:%06x=%.1f%%", static_cast<uint32_t>(top[i].second >> 32),
                                     static_cast<uint32_t>(top[i].second), 100.0 * top[i].first / total);
                    std::fputc('\n', stderr);
                    // The same samples by module (pc inside a loaded IRX) and by IOP thread.
                    std::map<std::string, uint64_t> byModule;
                    std::map<uint32_t, uint64_t> byThread;
                    for (const auto &[count, key] : top)
                    {
                        const uint32_t pc = static_cast<uint32_t>(key);
                        std::string name = "other";
                        for (const auto &[id, module] : modules)
                            if (pc >= module.base && pc < module.base + module.size)
                                name = module.name;
                        byModule[name] += count;
                        byThread[static_cast<uint32_t>(key >> 32)] += count;
                    }
                    std::fprintf(stderr, "[iop-pc-hist]   by module:");
                    for (const auto &[name, count] : byModule)
                        std::fprintf(stderr, " %s=%.1f%%", name.c_str(), 100.0 * count / total);
                    std::fprintf(stderr, " | by thread:");
                    for (const auto &[thread, count] : byThread)
                        std::fprintf(stderr, " t%u=%.1f%%", thread, 100.0 * count / total);
                    std::fputc('\n', stderr);
                    hist.clear();
                }
            }

            if (!tracePcs.empty() && std::find(tracePcs.begin(), tracePcs.end(), cpu.pc) != tracePcs.end())
                std::fprintf(stderr, "[iop-pc] %06x a0=%08x a1=%08x a2=%08x a3=%08x ra=%06x sp=%06x cycle=%llu\n", cpu.pc, cpu.gpr[4],
                             cpu.gpr[5], cpu.gpr[6], cpu.gpr[7], cpu.gpr[31], cpu.gpr[29], static_cast<unsigned long long>(totalCycles));
            if (profile) [[unlikely]]
                countProfile(cpu.pc);
            if (anyNative)
            {
                const uint32_t phys = physicalAddress(cpu.pc);
                if (((nativeEntries[phys >> 8u] >> ((phys >> 2u) & 63u)) & 1u) != 0u && runNative(cpu, phys))
                    return true;
            }
            // IOP modules compiled ahead of time (native/iop_aot.h); the histogram above needs the interpreter, and a
            // module with a traced pc is not bound (bindAot), so the trace stays exact with the AOT on elsewhere. The
            // profile counts a run at its entry ("aot" lines).
            if (aotRunner.any() && !cpu.branchPending && !cpu.pendingLoad && histPeriod == 0u && aotRunner.owns(cpu.pc))
            {
                const uint32_t entryPc = cpu.pc;
                if (const uint64_t ran = runAot(cpu); ran != 0u)
                {
                    if (profile) [[unlikely]]
                        countProfileAot(entryPc, ran);
                    return !cpu.stopped;
                }
            }

            // Import stubs start with "jr ra"; decode (a search back for the import table) only runs on those.
            const auto import = memory.read32(cpu.pc) == 0x03E00008u ? imports.decode(cpu.pc) : std::nullopt;
            if (import)
            {
                const ImportDisposition disposition = dispatchImport(*import, cpu);
                ++totalInstructions;
                ++totalCycles;
                if (disposition == ImportDisposition::JumpToGuest)
                    return true;
                cpu.pc = cpu.gpr[31];
                cpu.branchPending = false;
                return !cpu.stopped;
            }

            const bool running = cpuCore.executeInstruction(cpu);
            schedulePendingDma();
            ++totalInstructions;
            ++totalCycles;
            return running;
        }

        bool interruptsEnabled() const noexcept
        {
            static const bool honour = [] { const char *v = std::getenv("PS2X_IOP_INTR_MASK"); return !v || *v != '0'; }();
            return !honour || memory.interruptControl() != 0u;
        }

        uint32_t runCpu(CpuState &cpu, uint32_t instructionBudget)
        {
            CpuState *previous = activeCpu;
            activeCpu = &cpu;
            g_iopLogCpu = &cpu;
            const uint64_t start = totalInstructions;
            while (!cpu.stopped && !cpu.yielded && totalInstructions - start < instructionBudget)
            {
                aotStepBudget = instructionBudget - (totalInstructions - start);
                if (!step(cpu))
                    break;
                // Interrupt-context work waits while the thread holds CpuSuspendIntr (I_CTRL = 0), as on the real IOP:
                // the CRI ADX driver's DMA callback edits the same chunk lists as its server thread inside such a
                // section, and running it there lost a chunk and hung the story "Now Loading" (PROGRESS §34).
                if (!interruptsEnabled())
                    continue;
                if (!servicingDmaInterrupts && !pendingDmaInterrupts.empty())
                    servicePendingDmaInterrupts();
                if (!servicingGuestCallbacks && !pendingGuestCallbacks.empty())
                    servicePendingGuestCallbacks();
            }
            activeCpu = previous;
            g_iopLogCpu = previous;
            return static_cast<uint32_t>(totalInstructions - start);
        }

        uint32_t callFunction(uint32_t address,
                              uint32_t a0,
                              uint32_t a1,
                              uint32_t a2,
                              uint32_t a3,
                              uint32_t gp,
                              uint32_t budget = kMaxCallInstructions)
        {
            struct CallDepthGuard
            {
                uint32_t &depth;
                ~CallDepthGuard() { --depth; }
            };

            const uint32_t depth = callDepth++;
            const CallDepthGuard depthGuard{callDepth};
            CpuState cpu{};
            cpu.pc = address;
            cpu.gpr[4] = a0;
            cpu.gpr[5] = a1;
            cpu.gpr[6] = a2;
            cpu.gpr[7] = a3;
            cpu.gpr[28] = gp;
            cpu.gpr[29] = callStackPointer(depth);
            cpu.gpr[31] = kCallReturnSentinel;
            runCpu(cpu, budget);
            return cpu.gpr[2];
        }

        uint32_t callStackPointer(uint32_t depth) const
        {
            if (depth < kCallStackCapacity)
                return kCallStackLimit - depth * kCallStackSize - 32u;
            if (activeCpu && activeCpu->gpr[29] > kCallStackBase + kStackGuardBytes)
                return (activeCpu->gpr[29] - kStackGuardBytes) & ~15u;
            return kCallStackBase - 32u;
        }

        uint32_t executeGuestFunction(uint32_t address,
                                      uint32_t a0,
                                      uint32_t a1,
                                      uint32_t a2,
                                      uint32_t a3,
                                      uint32_t gp) override
        {
            return callFunction(address, a0, a1, a2, a3, gp);
        }

        uint32_t executeServerFunction(uint32_t address,
                                       uint32_t a0,
                                       uint32_t a1,
                                       uint32_t a2,
                                       uint32_t a3,
                                       uint32_t gp,
                                       uint32_t priority) override
        {
            uint32_t result = 0u;
            (void)runServerFunction(address, a0, a1, a2, a3, gp, priority, nullptr, result);
            return result;
        }

        bool executeServerFunctionAsync(uint32_t address,
                                        uint32_t a0,
                                        uint32_t a1,
                                        uint32_t a2,
                                        uint32_t a3,
                                        uint32_t gp,
                                        uint32_t priority,
                                        std::function<void(uint32_t)> later,
                                        uint32_t &result) override
        {
            return runServerFunction(address, a0, a1, a2, a3, gp, priority, &later, result);
        }

        // PS2X_IOP_NOWAIT_DEFER (IopRpcBridge::handleRpc): the server call becomes a ready IOP thread with a pending
        // stack slot of its own, run by the IOP scheduler like a NOWAIT call that blocked (servicePendingServerCalls
        // finishes it). Nothing of it runs on the caller's (EE) thread.
        bool startServerFunctionAsync(uint32_t address,
                                      uint32_t a0,
                                      uint32_t a1,
                                      uint32_t a2,
                                      uint32_t a3,
                                      uint32_t gp,
                                      uint32_t priority,
                                      std::function<void(uint32_t)> later) override
        {
            // Its own rule, not runServerFunction's: the call stack area has 7 slots, and that rule (4 pending slots
            // plus 4 for nesting) never finds one free. A deferred call takes one of the 2 lowest slots and leaves 5
            // for synchronous calls, which nest 1-2 deep in practice.
            constexpr uint32_t kDeferredSlots = 2u;
            static_assert(kDeferredSlots <= kPendingServerSlots);
            if (callDepth != 0u || activeCpu != nullptr || kCallStackCapacity < kDeferredSlots + 5u)
                return false;
            uint32_t pendingSlot = kDeferredSlots;
            for (uint32_t slot = 0u; slot < kDeferredSlots && pendingSlot == kDeferredSlots; ++slot)
            {
                const bool used = std::any_of(pendingServerCalls.begin(), pendingServerCalls.end(),
                                              [slot](const PendingServerCall &call) { return call.slot == slot; });
                if (!used)
                    pendingSlot = slot;
            }
            if (pendingSlot == kDeferredSlots)
                return false; // both busy: the caller runs it synchronously as before
            CpuState cpu{};
            cpu.pc = address;
            cpu.gpr[4] = a0;
            cpu.gpr[5] = a1;
            cpu.gpr[6] = a2;
            cpu.gpr[7] = a3;
            cpu.gpr[28] = gp;
            cpu.gpr[29] = callStackPointer(kCallStackCapacity - 1u - pendingSlot);
            cpu.gpr[31] = kCallReturnSentinel;
            const int id = kernel.createCallThread(cpu, priority);
            pendingServerCalls.push_back(PendingServerCall{id, pendingSlot, std::move(later)});
            return true;
        }

        // Server calls left running (executeServerFunctionAsync): each has a stack slot of its own at the bottom of
        // the call stack area, since depth-0 calls keep reusing the top one.
        struct PendingServerCall
        {
            int threadId = 0;
            uint32_t slot = 0u;
            std::function<void(uint32_t)> done;
        };
        static constexpr uint32_t kPendingServerSlots = 4u;
        std::vector<PendingServerCall> pendingServerCalls;

        void servicePendingServerCalls()
        {
            for (size_t i = 0; i < pendingServerCalls.size();)
            {
                if (!kernel.threadFinished(pendingServerCalls[i].threadId))
                {
                    ++i;
                    continue;
                }
                PendingServerCall call = std::move(pendingServerCalls[i]);
                pendingServerCalls.erase(pendingServerCalls.begin() + static_cast<std::ptrdiff_t>(i));
                IopThread *thread = kernel.findThread(call.threadId);
                const uint32_t result = thread ? thread->cpu.gpr[2] : 0u;
                if (thread)
                    kernel.releaseThread(call.threadId);
                if (call.done)
                    call.done(result);
            }
        }

        // On the IOP an RPC request wakes the server thread, which runs only once no more urgent thread is ready. An EE
        // request stops the IOP wherever its batch ends, often in the middle of a driver thread's work (that thread is
        // then ready, not blocked), and the server function ran at once, ahead of it: CRI's mixer thread (cri_adxi,
        // priority 39) had read an SJ pointer from its input table when RPC 0x409 (server priority 48) destroyed that
        // SJ; the mixer's next access found it invalid (E2004090212), CRI's error handler spun forever and the screen
        // stayed black (docs/findings/005-boot.md, stop 18). Those threads now run first, until they block, for at
        // most one field of IOP time (a thread that never blocks). PS2X_IOP_RPC_NOWAIT=1: the old order.
        void runMoreUrgentThreads(uint32_t priority)
        {
            static const bool noWait = [] { const char *v = std::getenv("PS2X_IOP_RPC_NOWAIT"); return v && *v == '1'; }();
            if (noWait)
                return;
            const uint64_t end = totalCycles + kVblankPeriodCycles;
            while (kernel.bestReadyPriority(totalCycles) < static_cast<int32_t>(priority) && totalCycles < end)
                runCycles(kDefaultSlice);
            static bool warned = false;
            if (totalCycles >= end && !warned)
            {
                warned = true;
                std::ostringstream out;
                out << "[IOP] a thread more urgent than RPC server priority " << priority
                    << " did not block within a field; the server runs anyway";
                log(LogLevel::Warning, out.str());
            }
        }

        bool runServerFunction(uint32_t address,
                               uint32_t a0,
                               uint32_t a1,
                               uint32_t a2,
                               uint32_t a3,
                               uint32_t gp,
                               uint32_t priority,
                               std::function<void(uint32_t)> *later,
                               uint32_t &callResult)
        {
            struct CallDepthGuard
            {
                uint32_t &depth;
                ~CallDepthGuard() { --depth; }
            };

            if (callDepth == 0u && activeCpu == nullptr) // an EE request, not a nested call from IOP code
                runMoreUrgentThreads(priority);
            const uint32_t depth = callDepth++;
            const CallDepthGuard depthGuard{callDepth};
            // A call that may be left running needs a stack nobody else uses: only an EE request (not nested), with a
            // free pending slot.
            uint32_t pendingSlot = kPendingServerSlots;
            if (later && depth == 0u && activeCpu == nullptr && kCallStackCapacity > kPendingServerSlots + 4u)
            {
                for (uint32_t slot = 0u; slot < kPendingServerSlots && pendingSlot == kPendingServerSlots; ++slot)
                {
                    const bool used = std::any_of(pendingServerCalls.begin(), pendingServerCalls.end(),
                                                  [slot](const PendingServerCall &call) { return call.slot == slot; });
                    if (!used)
                        pendingSlot = slot;
                }
            }
            CpuState cpu{};
            cpu.pc = address;
            cpu.gpr[4] = a0;
            cpu.gpr[5] = a1;
            cpu.gpr[6] = a2;
            cpu.gpr[7] = a3;
            cpu.gpr[28] = gp;
            cpu.gpr[29] = pendingSlot < kPendingServerSlots ? callStackPointer(kCallStackCapacity - 1u - pendingSlot)
                                                            : callStackPointer(depth);
            cpu.gpr[31] = kCallReturnSentinel;

            IopThread *const previous = kernel.currentThread();
            const int id = kernel.createCallThread(cpu, priority);
            IopThread *thread = kernel.beginThread(id);
            uint32_t executed = 0u;
            bool blocked = false;
            while (executed < kMaxCallInstructions)
            {
                executed += runCpu(thread->cpu, kMaxCallInstructions - executed);
                if (thread->cpu.stopped || !thread->cpu.yielded)
                    break;
                if (thread->state != IopThreadState::Running)
                {
                    blocked = true;
                    break;
                }
                thread->cpu.yielded = false;
            }
            kernel.setCurrentThread(previous);

            if (blocked && pendingSlot < kPendingServerSlots)
            {
                pendingServerCalls.push_back(PendingServerCall{id, pendingSlot, std::move(*later)});
                callResult = 0u;
                return false;
            }

            if (blocked)
            {
                // A server that keeps the SIO2 busy is working, not deadlocked: formatting a memory card reads two
                // pages of each of the 1024 blocks (~6 s of IOP time) before it writes anything. With the fixed 2 s
                // cap the format RPC returned early ("Formatting complete" with nothing written), the abandoned call
                // kept MCMAN locked and every later card access hung. Each window with SIO2 transfers extends the
                // deadline, up to 120 s.
                const uint64_t blockedStart = totalCycles;
                uint64_t deadline = totalCycles + kServerCallMaxCycles;
                const uint64_t hardDeadline = totalCycles + kServerCallMaxCycles * 60u;
                uint64_t transfers = sio2.stats().transfers;
                for (;;)
                {
                    while (!kernel.threadFinished(id) && totalCycles < deadline)
                        runCycles(kDefaultSlice);
                    if (kernel.threadFinished(id) || sio2.stats().transfers == transfers || totalCycles >= hardDeadline)
                        break;
                    transfers = sio2.stats().transfers;
                    deadline = std::min(hardDeadline, totalCycles + kServerCallMaxCycles);
                }
                // The EE waits for this call without its clock moving, so the IOP time run here is not owed to the EE.
                // Counting it made the IOP stop afterwards until the EE caught up: a memory card save runs ~10 s of
                // IOP time in ~3 s, then PADMAN sat idle for ~10 s (no input after "Save complete").
                if (eeSyncCycle <= blockedStart)
                    eeSyncCycle += totalCycles - blockedStart;
                kernel.setCurrentThread(previous);
                if (!kernel.threadFinished(id))
                {
                    std::ostringstream out;
                    out << "[IOP] RPC server 0x" << std::hex << address << " still blocked after "
                        << std::dec << kServerCallMaxCycles << " cycles";
                    log(LogLevel::Warning, out.str());
                }
            }

            thread = kernel.findThread(id);
            const uint32_t result = thread ? thread->cpu.gpr[2] : 0u;
            if (thread && (thread->cpu.stopped || kernel.threadFinished(id)))
                kernel.releaseThread(id);

            // On the IOP a server that wakes a more urgent thread (SignalSema, WakeupThread...) is preempted before it
            // replies, so that thread consumes the request buffer before the EE can send the next request into it.
            // Let such threads run now (as in the God of War port); without it CRI's DTX/RNA traffic could pick up the
            // next request's data and Urban Reign's story mission load stalled now and then.
            // Off by default (did not fix that stall, 3 of 6 story runs still hung): PS2X_IOP_RPC_SETTLE=1 enables it.
            static const bool settle = [] { const char *v = std::getenv("PS2X_IOP_RPC_SETTLE"); return v && *v == '1'; }();
            if (settle && activeCpu == nullptr) // only for RPCs from the EE, never re-entrantly
            {
                constexpr uint64_t kSettleCycles = 4000000u; // ~0.1 s of IOP time at most
                const uint64_t settleEnd = totalCycles + kSettleCycles;
                while (kernel.bestReadyPriority(totalCycles) < static_cast<int32_t>(priority) && totalCycles < settleEnd)
                    runCycles(kDefaultSlice);
                kernel.setCurrentThread(previous);
            }
            callResult = result;
            return true;
        }

        uint32_t executeGuestFunctionWithBudget(uint32_t address,
                                                uint32_t a0,
                                                uint32_t a1,
                                                uint32_t a2,
                                                uint32_t a3,
                                                uint32_t gp,
                                                uint32_t instructionBudget) override
        {
            return callFunction(address, a0, a1, a2, a3, gp, instructionBudget);
        }

        // Not that good to use exception handling for control flow but will do for now
        void servicePendingDmaInterrupts()
        {
            // Called after every instruction while a DMA is pending (always, with AutoDMA streaming): skip the map
            // scan until the earliest completion is due.
            if (servicingDmaInterrupts || pendingDmaInterrupts.empty() || totalCycles < nextDmaDue)
                return;

            servicingDmaInterrupts = true;

            std::vector<int> completed;
            for (auto it = pendingDmaInterrupts.begin(); it != pendingDmaInterrupts.end();)
            {
                if (it->second > totalCycles)
                {
                    ++it;
                    continue;
                }
                completed.push_back(it->first);
                it = pendingDmaInterrupts.erase(it);
            }
            // Earliest remaining completion; a DMA started by the handlers below resets it to 0 (rescan).
            nextDmaDue = ~0ull;
            for (const auto &[irq, cycle] : pendingDmaInterrupts)
                nextDmaDue = std::min(nextDmaDue, cycle);
            try
            {
                for (const int irq : completed)
                    (void)intrman.dispatchInterrupt(irq, *this);
            }
            catch (...)
            {
                servicingDmaInterrupts = false;
                throw;
            }
            servicingDmaInterrupts = false;
        }

        void servicePendingGuestCallbacks()
        {
            if (servicingGuestCallbacks || pendingGuestCallbacks.empty())
                return;

            std::vector<ScheduledGuestCallback> callbacks;
            for (auto it = pendingGuestCallbacks.begin(); it != pendingGuestCallbacks.end();)
            {
                if (it->first > totalCycles)
                    break;
                callbacks.push_back(it->second);
                it = pendingGuestCallbacks.erase(it);
            }
            if (callbacks.empty())
                return;

            servicingGuestCallbacks = true;
            try
            {
                for (const ScheduledGuestCallback &callback : callbacks)
                {
                    if (callback.function != 0u)
                    {
                        (void)callFunction(callback.function,
                                           callback.argument,
                                           callback.argument2,
                                           0u,
                                           0u,
                                           callback.gp,
                                           100000u);
                    }
                }
            }
            catch (...)
            {
                servicingGuestCallbacks = false;
                throw;
            }
            servicingGuestCallbacks = false;
        }

        // Native routines (native/iop_native.h). nativeEntries has one bit per RAM word that starts a bound routine;
        // step() tests it before every instruction, and only a set bit costs a lookup.
        struct NativeBinding
        {
            const IopNativeRoutine *routine = nullptr;
            uint32_t base = 0u;
            uint32_t firstWord = 0u; // the entry's instruction when bound: other code there now means not this routine
            uint64_t calls = 0u;
            uint64_t instructions = 0u;
            uint64_t declined = 0u;
            uint64_t verified = 0u;
            uint64_t mismatches = 0u;
            uint64_t sinceVerify = 0u;
        };
        static constexpr uint64_t kNativeVerifyMaxInstructions = 4'000'000u;
        std::vector<uint64_t> nativeEntries = std::vector<uint64_t>(kRamSize / 256u);
        std::unordered_map<uint32_t, NativeBinding> nativeBindings; // by physical entry address
        bool anyNative = false;
        uint64_t nextNativeReport = 0u;
        uint64_t nativeInstructions = 0u; // all routines, since the start (bindings are rebuilt at every load)

        static uint64_t nativeVerifyEvery()
        {
            static const uint64_t every = []
            {
                const char *v = std::getenv("PS2X_IOP_NATIVE_VERIFY");
                return v ? static_cast<uint64_t>(std::strtoull(v, nullptr, 10)) : 0ull;
            }();
            return every;
        }

        // After every module load or unload and every state load: bind each routine whose code is where it expects it.
        void bindNativeRoutines()
        {
            std::fill(nativeEntries.begin(), nativeEntries.end(), 0u);
            nativeBindings.clear();
            anyNative = false;
            aotRunner.clear();
            // On by default since they passed in the game (finding 009, 2026-11-02); PS2X_IOP_NATIVE=0 turns them off.
            static const bool enabled = [] { const char *v = std::getenv("PS2X_IOP_NATIVE"); return !v || *v != '0'; }();
            if (!enabled)
                return;
            const std::span<const uint8_t> ram = memory.ram();
            bindAot(ram);
            for (const auto &[id, module] : modules)
            {
                for (const IopNativeRoutine &routine : iopNativeRoutines())
                {
                    const uint64_t entry = static_cast<uint64_t>(module.base) + routine.offset;
                    if (uint64_t{routine.offset} + routine.codeBytes > module.size || entry + routine.codeBytes > ram.size() ||
                        (entry & 3u) != 0u || routine.codeBytes < 4u)
                        continue;
                    if (iopNativeCodeHash(ram.subspan(static_cast<size_t>(entry), routine.codeBytes)) != routine.codeHash)
                        continue;
                    NativeBinding binding;
                    binding.routine = &routine;
                    binding.base = module.base;
                    binding.firstWord = memory.read32(static_cast<uint32_t>(entry));
                    nativeBindings[static_cast<uint32_t>(entry)] = binding;
                    nativeEntries[entry >> 8u] |= 1ull << ((entry >> 2u) & 63u);
                    anyNative = true;
                    std::ostringstream out;
                    out << "[IOP] native routine at 0x" << std::hex << entry << ": " << routine.name << " (" << module.name << ")";
                    log(LogLevel::Info, out.str());
                    // A run of generated code only looks at the routine bitmap where it starts: inside it, the
                    // generated code runs the routine's guest code itself (correct, without the routine's speed).
                    if (aotRunner.owns(static_cast<uint32_t>(entry)))
                        log(LogLevel::Warning, "[IOP] that routine lies inside an AOT module: AOT runs pass it by");
                }
            }
        }

        // ---- mcman's card cache after a state load (i22; on by default, PS2X_STATE_MCMAN_REFRESH=0 turns it off) ----
        // A state holds mcman's cache of card clusters (36 entries of 1 KB, filled from the card file as it was when the state was
        // saved). After the load the card file can be newer (a save made since), and mcman answers from the stale cache: the Load
        // list lacks the save. mcman's own "invalidate the cache of (port, slot)" routine (the card-change path, 0x2c524 at base
        // 0x1cb00) empties the entries with the code's own values (tag -1, port -1, slot -1, no dirty flag), moves the empty
        // entries behind the valid ones in its pointer list and clears the 2052-byte per-slot table; the next access misses and
        // reads the card through mcman's normal path (no card-change detection, no SIO2 traffic from here). This does the same
        // to the loaded IOP RAM, for a module whose code at that place hashes as the routine does (the hash holds the relocated
        // addresses, so another base or build does not match).
        static bool mcmanRefreshEnabled()
        {
            static const bool on = [] { const char *v = std::getenv("PS2X_STATE_MCMAN_REFRESH"); return !(v && v[0] == '0' && !v[1]); }();
            return on;
        }

        void refreshMcmanCaches()
        {
            if (!mcmanRefreshEnabled())
                return;
            constexpr uint32_t kCodeOffset = 0xFA24u;   // 0x2c524 at base 0x1cb00
            constexpr uint32_t kCodeBytes = 412u;       // to the routine's return, 0x2c6c0
            constexpr uint64_t kCodeHash = 0xD40D4326F79A2286ull;
            constexpr uint32_t kCountOffset = 0x13810u; // 0x30310: the number of cache entries
            constexpr uint32_t kEntriesOffset = 0x21520u; // 0x3e020: 16 bytes each: tag (int, -1 = empty), data pointer, port, slot, ., dirty
            constexpr uint32_t kListOffset = 0x21760u;  // 0x3e260: pointers to the entries (valid ones first)
            constexpr uint32_t kTableOffset = 0x217F0u; // 0x3e2f0 + port * 8208 + slot * 2052: 2052 bytes per port and slot
            constexpr uint32_t kEntries = 36u;
            const std::span<const uint8_t> ram = memory.ram();
            for (const auto &[id, module] : modules)
            {
                const uint64_t entry = uint64_t{module.base} + kCodeOffset;
                if (uint64_t{kTableOffset} + 2u * 8208u > module.size || entry + kCodeBytes > ram.size() ||
                    iopNativeCodeHash(ram.subspan(static_cast<size_t>(entry), kCodeBytes)) != kCodeHash)
                    continue;
                const uint32_t base = module.base;
                if (memory.read32(base + kCountOffset) != kEntries)
                {
                    log(LogLevel::Warning, "[IOP] mcman cache refresh: the entry count is not 36: left alone");
                    continue;
                }
                const auto tagOf = [&](uint32_t entryAddress) { return static_cast<int32_t>(memory.read32(entryAddress)); };
                const auto listAt = [&](uint32_t i) { return base + kListOffset + 4u * i; };
                bool pairs[2][4] = {};
                pairs[0][0] = true;
                uint32_t invalidated = 0u;
                uint32_t dirty = 0u;
                for (uint32_t i = 0; i < kEntries; ++i)
                {
                    const uint32_t entryAddress = base + kEntriesOffset + 16u * i;
                    if (tagOf(entryAddress) < 0)
                        continue;
                    const int port = static_cast<int8_t>(memory.read8(entryAddress + 8u));
                    const int slot = static_cast<int8_t>(memory.read8(entryAddress + 9u));
                    if (port < 0 || port > 1 || slot < 0 || slot > 3)
                        continue;
                    pairs[port][slot] = true;
                    dirty += memory.read8(entryAddress + 11u) != 0u ? 1u : 0u;
                    memory.write32(entryAddress, 0xFFFFFFFFu);
                    memory.write8(entryAddress + 8u, 0xFFu);
                    memory.write8(entryAddress + 9u, 0xFFu);
                    memory.write8(entryAddress + 11u, 0u);
                    ++invalidated;
                }
                // The routine's second loop: an empty entry in the list swaps places with the next valid one behind it.
                for (uint32_t i = 0; i + 1u < kEntries; ++i)
                {
                    const uint32_t here = memory.read32(listAt(i));
                    if (tagOf(here) >= 0)
                        continue;
                    uint32_t j = i + 1u;
                    while (j < kEntries && tagOf(memory.read32(listAt(j))) < 0)
                        ++j;
                    if (j == kEntries)
                        continue;
                    const uint32_t there = memory.read32(listAt(j));
                    memory.write32(listAt(i), there);
                    memory.write32(listAt(j), here);
                }
                for (uint32_t port = 0; port < 2u; ++port)
                    for (uint32_t slot = 0; slot < 4u; ++slot)
                        if (pairs[port][slot])
                        {
                            const uint32_t table = base + kTableOffset + port * 8208u + slot * 2052u;
                            for (uint32_t offset = 0; offset < 2052u; offset += 4u)
                                memory.write32(table + offset, 0xFFFFFFFFu);
                            memory.write32(table, 0u);
                        }
                std::ostringstream out;
                out << "[IOP] mcman card cache refreshed after the state load: " << invalidated << " of " << kEntries << " entries emptied";
                if (dirty != 0u)
                    out << " (" << dirty << " dirty entries dropped, as mcman's own routine does)";
                log(LogLevel::Info, out.str());
            }
        }

        // ---- IOP AOT (native/iop_aot.h, docs/findings/014-sound-sdm-spu2.md) ----
        // The generated modules are bound unless PS2X_IOP_AOT=0 (on by default again since 2026-11-05: luke-room-free's
        // 5 s difference was its screenshot falling on a camera cut, finding 009 "IOP thread"); PS2X_IOP_NATIVE=0 turns
        // them off with the routines; PS2X_IOP_AOT_VERIFY=<n> checks every n-th run against the interpreter.
        aot::Runner aotRunner;
        uint64_t aotStepBudget = 1u; // instructions left in runCpu's budget, set before each step()
        struct AotStats
        {
            uint64_t runs = 0u;
            uint64_t instructions = 0u;
            uint64_t verified = 0u;
            uint64_t mismatches = 0u;
            uint64_t unverifiable = 0u; // runs that touched hardware: the interpreter cannot repeat them
            uint64_t nextReport = 0u;
        } aotStats;

        static uint64_t aotVerifyEvery()
        {
            static const uint64_t every = []
            {
                const char *v = std::getenv("PS2X_IOP_AOT_VERIFY");
                return v ? static_cast<uint64_t>(std::strtoull(v, nullptr, 10)) : 0ull;
            }();
            return every;
        }

        static bool aotEnabled()
        {
            static const bool enabled = [] { const char *v = std::getenv("PS2X_IOP_AOT"); return !v || *v != '0'; }();
            return enabled;
        }

        // PS2X_IOP_AOT_ONLY=<name>,<name>...: bind only these generated modules (IOPMOD names; to find one that differs).
        static bool aotModuleWanted(const char *name)
        {
            static const std::vector<std::string> only = []
            {
                std::vector<std::string> names;
                const char *v = std::getenv("PS2X_IOP_AOT_ONLY");
                std::string item;
                for (const char *p = v ? v : ""; ; ++p)
                {
                    if (*p == ',' || *p == '\0')
                    {
                        if (!item.empty())
                            names.push_back(std::exchange(item, {}));
                        if (*p == '\0')
                            break;
                    }
                    else
                        item += *p;
                }
                return names;
            }();
            return only.empty() || std::find(only.begin(), only.end(), name) != only.end();
        }

        void bindAot(std::span<const uint8_t> ram)
        {
            if (!aotEnabled() || aot::modules().empty())
                return;
            for (const auto &[id, module] : modules)
                for (const aot::Module *generated : aot::modules())
                {
                    if (!aotModuleWanted(generated->name) || module.size < generated->textSize ||
                        !aot::matches(*generated, ram, module.base))
                        continue;
                    const std::vector<uint32_t> &traced = tracePcList();
                    const auto inModule = std::find_if(traced.begin(), traced.end(), [&](uint32_t pc)
                                                       { return pc >= module.base && pc - module.base < generated->textSize; });
                    if (inModule != traced.end())
                    {
                        std::ostringstream out;
                        out << "[IOP] AOT module " << generated->name << " at 0x" << std::hex << module.base
                            << " not bound: PS2X_IOP_TRACE_PC traces 0x" << *inModule << " in it";
                        log(LogLevel::Info, out.str());
                        continue;
                    }
                    aotRunner.bind(*generated, module.base);
                    std::ostringstream out;
                    out << "[IOP] AOT module " << generated->name << " at 0x" << std::hex << module.base;
                    log(LogLevel::Info, out.str());
                }
        }

        static void aotAfterHardware(void *context)
        {
            static_cast<Impl *>(context)->schedulePendingDma();
        }

        // Runs generated code from cpu.pc; 0 when it cannot run here (the interpreter takes the instruction). The
        // budget ends where the interpreter would do other work: runCpu's budget, the next DMA completion, pending
        // guest callbacks; hardware and COP0 accesses end the run after their instruction (aot::HardwareAccess).
        uint64_t runAot(CpuState &cpu)
        {
            if (!pendingGuestCallbacks.empty())
                return 0u;
            uint64_t budget = aotStepBudget;
            for (const auto &[irq, due] : pendingDmaInterrupts)
            {
                if (due <= totalCycles)
                    return 0u;
                budget = std::min<uint64_t>(budget, due - totalCycles);
            }
            if (budget == 0u)
                return 0u;
            const uint64_t verifyEvery = aotVerifyEvery();
            const bool verify = verifyEvery != 0u && (aotStats.runs % verifyEvery) == 0u;
            ++aotStats.runs;
            if (!verify)
            {
                bool hardware = false;
                const uint64_t ran = aotRunner.run(cpu, memory, totalCycles, budget, hardware, &Impl::aotAfterHardware, this);
                totalInstructions += ran;
                aotStats.instructions += ran;
                nativeInstructions += ran;
                reportAot();
                return ran;
            }
            // Verify: the generated code, then the interpreter from the same state for as many instructions; the
            // interpreter's result stays. A run that touched hardware cannot be repeated (its device effects happened).
            const CpuState entry = cpu;
            const uint64_t entryCycles = totalCycles;
            const std::span<uint8_t> ram = memory.mutableRam();
            std::vector<uint8_t> entryRam(ram.begin(), ram.end());
            bool hardware = false;
            const uint64_t ran = aotRunner.run(cpu, memory, totalCycles, budget, hardware, &Impl::aotAfterHardware, this);
            totalInstructions += ran;
            aotStats.instructions += ran;
            nativeInstructions += ran;
            if (ran == 0u || hardware || cpu.exception)
            {
                if (ran != 0u)
                    ++aotStats.unverifiable;
                reportAot();
                return ran;
            }
            const CpuState native = cpu;
            std::vector<uint8_t> nativeRam(ram.begin(), ram.end());
            std::copy(entryRam.begin(), entryRam.end(), ram.begin());
            cpu = entry;
            for (uint64_t i = 0u; i < ran; ++i)
            {
                (void)cpuCore.executeInstruction(cpu);
                if (cpu.exception)
                    break;
            }
            ++aotStats.verified;
            std::string differences;
            for (uint32_t r = 1u; r < 32u; ++r)
                if (cpu.gpr[r] != native.gpr[r])
                    differences += " r" + std::to_string(r);
            if (cpu.hi != native.hi || cpu.lo != native.lo)
                differences += " hi/lo";
            if (cpu.pc != native.pc || cpu.branchPending != native.branchPending)
                differences += " pc";
            if (cpu.pendingLoad != native.pendingLoad ||
                (cpu.pendingLoad && (cpu.pendingLoadReg != native.pendingLoadReg || cpu.pendingLoadValue != native.pendingLoadValue)))
                differences += " pending load";
            if (cpu.cop0 != native.cop0 || cpu.exception != native.exception)
                differences += " cop0";
            if (std::memcmp(ram.data(), nativeRam.data(), ram.size()) != 0)
            {
                for (size_t i = 0; i < ram.size(); i += 4u)
                    if (std::memcmp(ram.data() + i, nativeRam.data() + i, 4u) != 0)
                    {
                        std::ostringstream at;
                        at << " RAM 0x" << std::hex << i;
                        differences += at.str();
                        break;
                    }
            }
            if (!differences.empty() && ++aotStats.mismatches <= 10u)
            {
                std::ostringstream out;
                out << "[IOP] AOT verify MISMATCH at pc 0x" << std::hex << entry.pc << " after " << std::dec << ran
                    << " instructions (cycle " << entryCycles << "):" << differences;
                log(LogLevel::Warning, out.str());
            }
            reportAot();
            return ran;
        }

        // A line every 20 s of IOP time (runs, instructions; with PS2X_IOP_AOT_VERIFY the checks).
        void reportAot()
        {
            if (totalCycles < aotStats.nextReport)
                return;
            aotStats.nextReport = totalCycles + kIopClockHz * 20u;
            std::ostringstream out;
            out << "[IOP] AOT: " << aotStats.runs << " runs, " << aotStats.instructions << " instructions, "
                << aotStats.verified << " verified, " << aotStats.mismatches << " differ, " << aotStats.unverifiable
                << " touched hardware"; // "differ", not "mismatch": the test tools count that word as a problem
            log(LogLevel::Info, out.str());
        }

        // Whether an instruction names the register in any of its register fields (rs, rt, rd), or writes ra (jal and
        // the linking branches): an over-approximation of "reads or writes it".
        static bool touchesRegister(uint32_t instruction, uint32_t reg)
        {
            const uint32_t opcode = instruction >> 26u;
            if (reg == 31u && (opcode == 3u || (opcode == 1u && (((instruction >> 16u) & 0x10u) != 0u))))
                return true;
            return ((instruction >> 21u) & 31u) == reg || ((instruction >> 16u) & 31u) == reg || ((instruction >> 11u) & 31u) == reg;
        }

        bool runNative(CpuState &cpu, uint32_t entry)
        {
            const auto it = nativeBindings.find(entry);
            if (it == nativeBindings.end() || cpu.branchPending)
                return false;
            NativeBinding &binding = it->second;
            const uint32_t first = memory.read32(cpu.pc);
            if (first != binding.firstWord)
            {
                ++binding.declined;
                return false;
            }
            if (cpu.pendingLoad)
            {
                // The interpreter commits a load from the caller's delay slot after the function's first instruction;
                // committing it now is the same unless that instruction reads or writes the register.
                if (touchesRegister(first, cpu.pendingLoadReg))
                {
                    ++binding.declined;
                    return false;
                }
                cpu.gpr[cpu.pendingLoadReg] = cpu.pendingLoadValue;
                cpu.pendingLoad = false;
            }
            if (nativeVerifyEvery() != 0u && ++binding.sinceVerify >= nativeVerifyEvery())
            {
                binding.sinceVerify = 0u;
                return verifyNative(cpu, binding);
            }
            if (binding.mismatches != 0u) // a verified call disagreed: the interpreter from then on (verified calls go on)
            {
                ++binding.declined;
                return false;
            }
            IopNativeCall call{cpu, memory, binding.base};
            if (!binding.routine->run(call))
            {
                ++binding.declined;
                return false;
            }
            finishNative(binding, call.instructions);
            return true;
        }

        void finishNative(NativeBinding &binding, uint64_t instructions)
        {
            ++binding.calls;
            binding.instructions += instructions;
            nativeInstructions += instructions;
            totalInstructions += instructions;
            totalCycles += instructions;
            if (profile)
            {
                const IopThread *thread = kernel.currentThread();
                if (thread != profile->lastThread || profile->lastThreadCount == nullptr)
                {
                    profile->lastThread = thread;
                    profile->lastThreadCount = &profile->threadCounts[thread ? thread->id : 0];
                }
                *profile->lastThreadCount += instructions;
            }
            reportNative();
        }

        // PS2X_IOP_NATIVE_VERIFY=<n>: every n-th call of each routine also runs the guest code in the interpreter
        // from the same state (no interrupts in between: the routine runs at once), and the two results are compared:
        // all registers, hi/lo, pc, a load still in its delay slot, the instruction count and the whole RAM. The
        // interpreter's result is kept, so a wrong routine cannot hurt the run; the first differences are logged. The
        // interpreter's run ends where the routine's does: at the return to ra for a function, at the exit (in the
        // entry's segment) for a block. A call the routine declines counts as declined, not as a mismatch.
        bool verifyNative(CpuState &cpu, NativeBinding &binding)
        {
            const IopNativeRoutine &routine = *binding.routine;
            const bool block = routine.exitOffset != 0u;
            const uint32_t exitPc = cpu.pc + (routine.exitOffset - routine.offset);
            const uint32_t returnAddress = cpu.gpr[31];
            const uint32_t entrySp = cpu.gpr[29];
            const CpuState entryCpu = cpu;
            const std::span<uint8_t> ram = memory.mutableRam();
            const std::vector<uint8_t> entryRam(ram.begin(), ram.end());
            uint64_t count = 0u;
            bool returned = false;
            while (count < kNativeVerifyMaxInstructions)
            {
                if (physicalAddress(cpu.pc) >= kRamSize || (memory.read32(cpu.pc) == 0x03E00008u && imports.decode(cpu.pc)))
                    break; // an import call or code outside RAM: not something a routine stands for
                (void)cpuCore.executeInstruction(cpu);
                ++count;
                if (cpu.exception || cpu.stopped)
                    break;
                if (block ? cpu.pc == exitPc && !cpu.branchPending
                          : cpu.pc == returnAddress && !cpu.branchPending && cpu.gpr[29] == entrySp)
                {
                    returned = true;
                    break;
                }
            }
            if (!returned)
            {
                std::copy(entryRam.begin(), entryRam.end(), ram.begin());
                cpu = entryCpu;
                ++binding.declined;
                static bool warned = false;
                if (!warned)
                {
                    warned = true;
                    std::ostringstream out;
                    out << "[IOP] native verify: the guest code of " << binding.routine->name
                        << " did not return cleanly; that call ran in the interpreter";
                    log(LogLevel::Warning, out.str());
                }
                return false;
            }
            const CpuState reference = cpu;
            const std::vector<uint8_t> referenceRam(ram.begin(), ram.end());
            std::copy(entryRam.begin(), entryRam.end(), ram.begin());
            cpu = entryCpu;
            IopNativeCall call{cpu, memory, binding.base};
            const bool handled = binding.routine->run(call);
            std::ostringstream diff;
            if (!handled)
                ++binding.declined;
            else
            {
                if (call.instructions != count)
                    diff << " instructions " << std::dec << call.instructions << " (interpreter " << count << ")";
                for (uint32_t r = 0u; r < 32u; ++r)
                    if (cpu.gpr[r] != reference.gpr[r])
                        diff << " r" << std::dec << r << "=" << std::hex << cpu.gpr[r] << " (" << reference.gpr[r] << ")";
                if (cpu.hi != reference.hi || cpu.lo != reference.lo)
                    diff << " hi/lo=" << std::hex << cpu.hi << '/' << cpu.lo << " (" << reference.hi << '/' << reference.lo << ")";
                if (cpu.pc != reference.pc || cpu.branchPending != reference.branchPending)
                    diff << " pc=" << std::hex << cpu.pc << " (" << reference.pc << ")";
                if (cpu.pendingLoad != reference.pendingLoad ||
                    (cpu.pendingLoad && (cpu.pendingLoadReg != reference.pendingLoadReg || cpu.pendingLoadValue != reference.pendingLoadValue)))
                    diff << " pending load " << cpu.pendingLoad << " r" << std::dec << cpu.pendingLoadReg << " (" << reference.pendingLoad
                         << " r" << reference.pendingLoadReg << ")";
                if (!std::equal(ram.begin(), ram.end(), referenceRam.begin()))
                {
                    int shown = 0;
                    for (size_t a = 0; a < ram.size() && shown < 8; a += 4u)
                    {
                        if (std::memcmp(ram.data() + a, referenceRam.data() + a, 4u) == 0)
                            continue;
                        uint32_t mine = 0u, theirs = 0u;
                        std::memcpy(&mine, ram.data() + a, 4u);
                        std::memcpy(&theirs, referenceRam.data() + a, 4u);
                        diff << " [" << std::hex << a << "]=" << mine << " (" << theirs << ")";
                        ++shown;
                    }
                }
            }
            if (handled)
                ++binding.verified;
            const std::string differences = diff.str();
            if (!differences.empty() && ++binding.mismatches <= 10u)
            {
                std::ostringstream out;
                out << "[IOP] native verify MISMATCH " << binding.routine->name << " call " << std::dec << binding.calls + 1u
                    << " a0=" << std::hex << entryCpu.gpr[4] << " a1=" << entryCpu.gpr[5] << " a2=" << entryCpu.gpr[6]
                    << " a3=" << entryCpu.gpr[7] << ':' << differences << " (native, interpreter in parentheses)";
                if (binding.mismatches == 1u)
                    out << "; the interpreter runs it from now on";
                log(LogLevel::Warning, out.str());
            }
            // Keep the interpreter's result.
            std::copy(referenceRam.begin(), referenceRam.end(), ram.begin());
            cpu = reference;
            finishNative(binding, count);
            return true;
        }

        // With PS2X_IOP_NATIVE_VERIFY: a line every 20 s of IOP time per routine (calls, verified, mismatches, declined).
        void reportNative()
        {
            if (nativeVerifyEvery() == 0u || totalCycles < nextNativeReport)
                return;
            nextNativeReport = totalCycles + kIopClockHz * 20u;
            for (const auto &[entry, b] : nativeBindings)
            {
                std::ostringstream out;
                out << "[IOP] native " << b.routine->name << " at 0x" << std::hex << entry << std::dec << ": " << b.calls
                    << " calls, " << b.instructions << " instructions, " << b.verified << " verified, " << b.mismatches
                    << " mismatches, " << b.declined << " declined";
                log(LogLevel::Info, out.str());
            }
        }

        // PS2X_IOP_PROFILE=<file>: every instruction counted by pc and by IOP thread (PS2X_IOP_PC_HIST samples only
        // the 25 hottest pcs, and its module totals lumped the 11 modules of IRXARC.BIN together: they all came from
        // the same EE buffer, "buffer@0x87b40"). Every PS2X_IOP_PROFILE_SECONDS (default 5) of IOP time the counts
        // since the start or the last state load go to <file> (temp file + rename), with the module and thread
        // tables, for iopprof.py (functions, modules, threads).
        struct Profile
        {
            std::string path;
            uint64_t period = 0u;
            uint64_t nextDump = 0u;
            uint64_t startCycle = 0u;
            uint64_t startInstruction = 0u;
            std::vector<uint64_t> pcCounts = std::vector<uint64_t>(kRamSize / 4u);
            std::map<int, uint64_t> threadCounts;
            const IopThread *lastThread = nullptr;
            uint64_t *lastThreadCount = nullptr;
            std::map<uint32_t, std::pair<uint64_t, uint64_t>> aotEntries; // AOT runs and instructions by entry pc
        };
        std::unique_ptr<Profile> profile = []
        {
            const char *path = std::getenv("PS2X_IOP_PROFILE");
            if (path == nullptr || *path == '\0')
                return std::unique_ptr<Profile>{};
            auto p = std::make_unique<Profile>();
            p->path = path;
            const char *seconds = std::getenv("PS2X_IOP_PROFILE_SECONDS");
            const double s = seconds ? std::strtod(seconds, nullptr) : 5.0;
            p->period = static_cast<uint64_t>((s > 0.0 ? s : 5.0) * static_cast<double>(kIopClockHz));
            p->nextDump = p->period;
            return p;
        }();

        void resetProfile()
        {
            if (!profile)
                return;
            std::fill(profile->pcCounts.begin(), profile->pcCounts.end(), 0u);
            profile->threadCounts.clear();
            profile->aotEntries.clear();
            profile->lastThread = nullptr;
            profile->lastThreadCount = nullptr;
            profile->startCycle = totalCycles;
            profile->startInstruction = totalInstructions;
            profile->nextDump = totalCycles + profile->period;
        }

        void countProfile(uint32_t pc)
        {
            Profile &p = *profile;
            ++p.pcCounts[(physicalAddress(pc) & (kRamSize - 1u)) >> 2u];
            const IopThread *thread = kernel.currentThread();
            if (thread != p.lastThread || p.lastThreadCount == nullptr)
            {
                p.lastThread = thread;
                p.lastThreadCount = &p.threadCounts[thread ? thread->id : 0]; // map nodes stay put
            }
            ++*p.lastThreadCount;
            if (totalCycles >= p.nextDump)
            {
                p.nextDump = totalCycles + p.period;
                writeProfile();
            }
        }

        // An AOT run of `ran` instructions from `pc`: countProfile already counted its first one (at the entry's pc and
        // for the thread), the rest go to the thread and to the entry's "aot" line.
        void countProfileAot(uint32_t pc, uint64_t ran)
        {
            Profile &p = *profile;
            auto &[runs, instructions] = p.aotEntries[physicalAddress(pc) & (kRamSize - 1u)];
            ++runs;
            instructions += ran;
            if (p.lastThreadCount != nullptr)
                *p.lastThreadCount += ran - 1u;
        }

        void writeProfile()
        {
            const Profile &p = *profile;
            const std::string temp = p.path + ".tmp";
            std::FILE *file = std::fopen(temp.c_str(), "wb");
            if (file == nullptr)
            {
                static bool warned = false;
                if (!warned)
                {
                    warned = true;
                    log(LogLevel::Warning, "[IOP] PS2X_IOP_PROFILE: cannot write " + temp);
                }
                return;
            }
            std::fprintf(file, "iop-profile 1\ncycles %llu instructions %llu start-cycle %llu\n",
                         static_cast<unsigned long long>(totalCycles - p.startCycle),
                         static_cast<unsigned long long>(totalInstructions - p.startInstruction),
                         static_cast<unsigned long long>(p.startCycle));
            for (const auto &[id, module] : modules)
                std::fprintf(file, "module %d %06x %06x %s|%s\n", id, module.base, module.size, module.name.c_str(),
                             module.path.c_str());
            for (const auto &[id, count] : p.threadCounts)
            {
                IopThread *thread = id != 0 ? kernel.findThread(id) : nullptr;
                std::fprintf(file, "thread %d %u %06x %llu\n", id, thread ? thread->priority : 0u, thread ? thread->entry : 0u,
                             static_cast<unsigned long long>(count));
            }
            for (const auto &[entry, b] : nativeBindings)
                std::fprintf(file, "native %06x %llu %llu %s\n", entry, static_cast<unsigned long long>(b.calls),
                             static_cast<unsigned long long>(b.instructions), b.routine->name);
            for (const auto &[entry, counts] : p.aotEntries)
                std::fprintf(file, "aot %06x %llu %llu\n", entry, static_cast<unsigned long long>(counts.first),
                             static_cast<unsigned long long>(counts.second));
            for (size_t i = 0; i < p.pcCounts.size(); ++i)
                if (p.pcCounts[i] != 0u)
                    std::fprintf(file, "pc %06zx %llu\n", i * 4u, static_cast<unsigned long long>(p.pcCounts[i]));
            const bool written = std::fclose(file) == 0;
            std::error_code error;
            if (written)
                std::filesystem::rename(temp, p.path, error);
            if (!written || error)
                std::filesystem::remove(temp, error);
        }

        // PS2X_IOP_THREAD_LOG=<seconds>: periodic dump of the IOP threads (diagnosing a starved or blocked driver).
        void logIopThreads()
        {
            static const uint64_t period = []
            {
                const char *value = std::getenv("PS2X_IOP_THREAD_LOG");
                return value ? static_cast<uint64_t>(std::strtoull(value, nullptr, 10)) * 36864000ull : 0ull;
            }();
            if (period == 0u || totalCycles < nextThreadLog)
                return;
            nextThreadLog = totalCycles + period;
            static const char *const kStates[] = {"dormant", "ready", "run", "sleep", "delay", "sema", "evflag", "susp", "dead"};
            std::fprintf(stderr, "[iop-threads] cycle %llu\n", static_cast<unsigned long long>(totalCycles));
            kernel.forEachThread([&](const IopThread &t)
            {
                const unsigned state = static_cast<unsigned>(t.state);
                std::fprintf(stderr, "[iop-threads]   id=%d %-7s prio=%u pc=0x%06x entry=0x%06x wait=%d wake=%llu wakeups=%d\n", t.id,
                             state < 9u ? kStates[state] : "?", t.priority, t.cpu.pc, t.entry, t.waitId,
                             static_cast<unsigned long long>(t.wakeCycle), t.wakeupCount);
            });
        }
        uint64_t nextThreadLog = 0u;

        // The IOP kernel does not time-slice: a thread keeps the CPU until it blocks or a more urgent thread becomes
        // ready, and a thread displaced that way resumes before the other ready threads of its priority. The runtime
        // ends a slice every kDefaultSlice instructions and then took the lowest thread id among the most urgent ones,
        // so CRI's ADX server thread (13) cut into its mixer thread (46, the same priority 39) 90 times in two minutes
        // of a battle, in the middle of the mixer's pass over its SJ table (docs/findings/005-boot.md, stop 18).
        // preemptedThreads: threads whose slice ended while they could still run, the most recent last.
        // PS2X_IOP_TIMESLICE=1: the old round robin.
        void notePreempted(int id)
        {
            std::erase(preemptedThreads, id);
            preemptedThreads.push_back(id);
        }

        IopThread *beginNextThread()
        {
            static const bool roundRobin = [] { const char *v = std::getenv("PS2X_IOP_TIMESLICE"); return v && *v == '1'; }();
            const int32_t best = kernel.bestReadyPriority(totalCycles);
            while (!roundRobin && !preemptedThreads.empty())
            {
                const IopThread *thread = kernel.findThread(preemptedThreads.back());
                if (thread != nullptr && thread->state == IopThreadState::Ready)
                {
                    if (static_cast<int32_t>(thread->priority) <= best)
                        return kernel.beginThread(thread->id);
                    break; // a more urgent thread runs first
                }
                preemptedThreads.pop_back(); // it blocked, ended or was deleted since
            }
            return kernel.beginNextReady(totalCycles);
        }

        // PS2X_IOP_HOST_TIME=<seconds>: every <seconds> of IOP time one line with the host time runCycles took (the
        // threads, interrupt work, SPU2) per IOP second, and the share of the instructions native routines ran: native
        // routines on against PS2X_IOP_NATIVE=0 on any host. The IOP runs on the EE thread (EeScheduler hands it its
        // cycles), so this is game-thread time. Linux: the thread's CPU time (other processes' load does not count;
        // about 120 ns a reading, two a call); elsewhere wall time, so measure on a quiet machine.
        static uint64_t hostTimePeriod()
        {
            static const uint64_t period = []
            {
                const char *v = std::getenv("PS2X_IOP_HOST_TIME");
                return v ? static_cast<uint64_t>(std::strtoull(v, nullptr, 10)) * kIopClockHz : 0ull;
            }();
            return period;
        }

#if defined(__linux__)
        static constexpr const char *kHostTimeKind = "thread CPU time";
#else
        static constexpr const char *kHostTimeKind = "wall time";
#endif
        static uint64_t hostTimeNs() noexcept
        {
#if defined(__linux__)
            timespec now{};
            clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now);
            return static_cast<uint64_t>(now.tv_sec) * 1'000'000'000ull + static_cast<uint64_t>(now.tv_nsec);
#else
            return static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
#endif
        }

        struct HostTime
        {
            bool running = false; // inside an outermost runCycles
            bool started = false;
            uint64_t startCycle = 0u;
            uint64_t startInstructions = 0u;
            uint64_t startNative = 0u;
            uint64_t busyNs = 0u;
        };
        HostTime hostTime;

        void runCycles(uint64_t cycles) noexcept
        {
            if (hostTimePeriod() == 0u || hostTime.running)
            {
                runCyclesUntimed(cycles);
                return;
            }
            hostTime.running = true;
            const uint64_t start = hostTimeNs();
            runCyclesUntimed(cycles);
            hostTime.busyNs += hostTimeNs() - start;
            hostTime.running = false;
            if (!hostTime.started || totalCycles < hostTime.startCycle)
            {
                hostTime = {};
                hostTime.started = true;
                hostTime.startCycle = totalCycles;
                hostTime.startInstructions = totalInstructions;
                hostTime.startNative = nativeInstructions;
                return;
            }
            const uint64_t cyclesRun = totalCycles - hostTime.startCycle;
            if (cyclesRun < hostTimePeriod())
                return;
            const double seconds = static_cast<double>(cyclesRun) / kIopClockHz;
            const double busyMs = static_cast<double>(hostTime.busyNs) / 1e6;
            const uint64_t instructions = totalInstructions - hostTime.startInstructions;
            const uint64_t native = nativeInstructions - hostTime.startNative;
            char line[256];
            std::snprintf(line, sizeof(line),
                          "[IOP] host time: %.1f ms per IOP second (%.1f%% of a core at full speed, %s) over %.0f s; %.2f M "
                          "instructions per IOP second, %.1f%% of them native",
                          busyMs / seconds, busyMs / seconds / 10.0, kHostTimeKind, seconds, instructions / seconds / 1e6,
                          instructions != 0u ? 100.0 * static_cast<double>(native) / static_cast<double>(instructions) : 0.0);
            log(LogLevel::Info, line);
            hostTime.busyNs = 0u;
            hostTime.startCycle = totalCycles;
            hostTime.startInstructions = totalInstructions;
            hostTime.startNative = nativeInstructions;
        }

        void runCyclesUntimed(uint64_t cycles) noexcept
        {
            try
            {
                const uint64_t target = totalCycles + cycles;
                while (totalCycles < target)
                {
                    // A thread whose timeslice ended inside CpuSuspendIntr keeps the CPU: no interrupt work and no
                    // thread switch until it re-enables interrupts or blocks.
                    IopThread *next = nullptr;
                    if (criticalThreadId != 0)
                    {
                        const IopThread *held = kernel.findThread(criticalThreadId);
                        if (!interruptsEnabled() && held && held->state == IopThreadState::Ready)
                            next = kernel.beginThread(criticalThreadId);
                        criticalThreadId = 0;
                    }
                    if (next == nullptr)
                    {
                        servicePendingDmaInterrupts();
                        servicePendingGuestCallbacks();
                        if (!pendingServerCalls.empty())
                            servicePendingServerCalls();
                        timrman.serviceDue(totalCycles, *this);
                        vblank.serviceDue(totalCycles, *this);
                        padHle.serviceDue(totalCycles);
                        retirePadModules();
                        logIopThreads();
                        next = beginNextThread();
                    }
                    if (!next)
                    {
                        uint64_t nextWake = kernel.nextWakeCycle(target);
                        for (const auto &[irq, completionCycle] : pendingDmaInterrupts)
                            nextWake = std::min(nextWake, completionCycle);
                        if (!pendingGuestCallbacks.empty())
                            nextWake = std::min(nextWake, pendingGuestCallbacks.begin()->first);
                        nextWake = timrman.nextEventCycle(nextWake);
                        nextWake = vblank.nextEventCycle(nextWake);
                        nextWake = padHle.nextEventCycle(nextWake);
                        totalCycles = std::max(totalCycles + 1u, std::min(target, nextWake));
                        continue;
                    }
                    std::erase(preemptedThreads, next->id);
                    const uint64_t before = totalCycles;
                    runCpu(next->cpu, static_cast<uint32_t>(std::min<uint64_t>(kDefaultSlice, target - totalCycles)));
                    const int ranId = next->id;
                    const bool yielded = next->cpu.yielded;
                    kernel.endTimeslice(*next, kThreadReturnSentinel);
                    if (const IopThread *ran = kernel.findThread(ranId); ran && ran->state == IopThreadState::Ready)
                    {
                        if (!interruptsEnabled())
                            criticalThreadId = ranId;
                        // A yield with nothing more urgent ready is RotateThreadReadyQueue: behind its peers.
                        else if (!yielded || kernel.bestReadyPriority(totalCycles) < static_cast<int32_t>(ran->priority))
                            notePreempted(ranId);
                    }
                    if (totalCycles == before)
                        ++totalCycles;
                }
                spu2.advanceTo(totalCycles);
            }
            catch (...)
            {
                // Runtime scheduling must never throw through EeScheduler::accountCycles().
            }
        }

        uint32_t runModuleStart(uint32_t entry, uint32_t argc, uint32_t argv, uint32_t gp)
        {
            const int id = kernel.createModuleStartThread(entry, gp, argc, argv, kModuleStartPriority, kModuleStartStackSize);
            if (id == 0)
                return callFunction(entry, argc, argv, 0u, 0u, gp);
            const uint64_t deadline = totalCycles + kModuleStartMaxCycles;
            while (!kernel.threadFinished(id) && totalCycles < deadline)
                runCycles(kDefaultSlice);
            if (!kernel.threadFinished(id))
            {
                std::ostringstream out;
                out << "[IOP] module_start at 0x" << std::hex << entry << " did not return; its thread keeps running";
                log(LogLevel::Warning, out.str());
                return 0u;
            }
            return kernel.releaseModuleStartThread(id);
        }

        ModuleLoadResult loadImage(std::string path, std::span<const uint8_t> image, const void *arguments, uint32_t argumentSize)
        {
            ModuleLoadResult result{true, -1, -1};
            const IopImageLoadResult loaded = IopModuleLoader::load(image, memory, moduleCursor);
            moduleCursor = loaded.nextModuleCursor;
            if (!loaded)
            {
                if (loaded.error == IopImageLoadError::InvalidElf)
                    log(LogLevel::Error, "[IOP] rejected invalid/non-MIPS IRX ELF");
                else if (loaded.error == IopImageLoadError::ArenaExhausted)
                    log(LogLevel::Error, "[IOP] module arena exhausted");
                return result;
            }
            if (!loaded.relocationsComplete)
                log(LogLevel::Warning, "[IOP] one or more IRX relocations were unsupported");

            Module module;
            module.id = nextModuleId++;
            module.path = std::move(path);
            const size_t slash = module.path.find_last_of("/\\:");
            module.name = slash == std::string::npos ? module.path : module.path.substr(slash + 1u);
            // A module from an EE buffer is named after the buffer, the same for every IRX of IRXARC.BIN: use the
            // IRX's own name (the path keeps the buffer).
            if (module.path.starts_with("buffer@") && !loaded.name.empty())
                module.name = loaded.name;
            module.base = loaded.base;
            module.size = loaded.size;
            module.entry = loaded.entry;
            module.gp = loaded.gp;

            uint32_t args = 0u;
            if (arguments && argumentSize)
            {
                args = allocate(argumentSize + 1u, 16u);
                if (args)
                {
                    writeRam(args, arguments, argumentSize);
                    write8(args + argumentSize, 0u);
                }
            }
            // PS2X_IOP_HLE_PAD=1: padman and multitap_manager are loaded (the memory layout stays) but not started.
            const bool replaced = padHle.replacesModule(module.name, module.base, module.size);
            const uint32_t startResult = replaced ? 0u : runModuleStart(module.entry, argumentSize, args, module.gp);
            padHle.noteModule(module.name, module.base, module.size, !replaced);
            if (args)
                freeAllocation(args);
            module.resident = startResult == 0u || startResult == 2u;
            result.moduleId = module.id;
            result.startResult = static_cast<int32_t>(startResult);
            modules[module.id] = std::move(module);
            bindNativeRoutines();

            std::ostringstream out;
            out << "[IOP] loaded IRX id=" << result.moduleId << ' ' << modules[result.moduleId].name
                << " entry=0x" << std::hex << modules[result.moduleId].entry
                << " base=0x" << modules[result.moduleId].base << " size=0x" << modules[result.moduleId].size
                << " start=" << std::dec << result.startResult;
            log(LogLevel::Info, out.str());
            return result;
        }

        ModuleLoadResult loadModule(std::string_view path, const void *arguments, uint32_t argumentSize)
        {
            std::vector<uint8_t> image;
            if (!IopModuleLoader::readWholeHostFile(host, path, image))
            {
                log(LogLevel::Warning, std::string("[IOP] failed to open IRX '") + std::string(path) + "'");
                return {true, -1, -1};
            }
            return loadImage(std::string(path), image, arguments, argumentSize);
        }

        ModuleLoadResult loadModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
        {
            std::vector<uint8_t> image;
            const bool fromIopRam = IopModuleLoader::readElf([this](uint32_t address, void *destination, size_t size)
                                                             { return memory.readRam(address, destination, size); },
                                                             guestAddress, image);
            if (!fromIopRam && !IopModuleLoader::readElfFromGuest(host, guestAddress, image))
                return {true, -1, -1};
            std::ostringstream tag;
            tag << "buffer@0x" << std::hex << guestAddress;
            return loadImage(tag.str(), image, arguments, argumentSize);
        }

        // A SIF command from the EE: like the IOP's SIF DMA interrupt, the packet goes to the command buffer and the
        // handler the module registered for its id runs with it (handler(packet, data)). The buffer is a ring of
        // slots in IOP memory, so a packet stays put until its handler has run.
        bool deliverEeCommand(uint32_t commandId, const void *packet, size_t packetSize)
        {
            constexpr uint32_t kSlotBytes = 128u;
            constexpr uint32_t kSlots = 16u;
            constexpr uint32_t kSifCmdSetSreg = 0x80000001u; // system command: header, index, value
            if (commandId == kSifCmdSetSreg)
            {
                uint32_t sreg[2];
                if (packetSize < 24u)
                    return false;
                std::memcpy(sreg, static_cast<const uint8_t *>(packet) + 16u, sizeof(sreg));
                rpc.setSreg(sreg[0], sreg[1]);
                return true;
            }
            const auto handler = rpc.cmdHandler(commandId);
            if (!handler || packetSize == 0u || packetSize > kSlotBytes)
                return false;
            if (eeCommandRing == 0u)
            {
                eeCommandRing = memory.allocate(kSlotBytes * kSlots, 16u);
                if (eeCommandRing == 0u)
                    return false;
            }
            const uint32_t slot = eeCommandRing + (eeCommandNext++ % kSlots) * kSlotBytes;
            if (!memory.writeRam(slot, packet, packetSize))
                return false;
            pendingGuestCallbacks.emplace(totalCycles,
                                          ScheduledGuestCallback{handler->function, handler->gp, slot, handler->data});
            static const bool logCommands = [] { const char *v = std::getenv("PS2X_SIF_CMD_LOG"); return v && *v == '1'; }();
            if (logCommands)
                std::fprintf(stderr, "[sif-cmd] EE cid=0x%x size=%zu -> IOP handler 0x%x(0x%x, 0x%x)\n", commandId,
                             packetSize, handler->function, slot, handler->data);
            return true;
        }

        bool stopModule(int32_t moduleId, int32_t *result)
        {
            auto it = modules.find(moduleId);
            if (it == modules.end())
                return false;
            // A removable IRX normally exposes a stop entry through module metadata. We do not guess it; terminate owned execution and release the image cleanly.
            kernel.terminateThreadsInRange(it->second.base, it->second.size);
            rpc.removeServersInRange(it->second.base, it->second.size);
            imports.eraseRange(it->second.base, it->second.size);
            modules.erase(it);
            bindNativeRoutines();
            kernel.cleanupDeadThreads();
            if (result)
                *result = 0;
            return true;
        }

        // A state saved with padman and multitap_manager running, taken over by the pad HLE: their threads, RPC
        // servers and vblank handlers go (the images stay, as with PS2X_IOP_HLE_PAD=1 from the boot).
        void retirePadModules()
        {
            bool retired = false;
            for (const IopPadHle::Retire &range : padHle.takeRetire())
            {
                if (range.size == 0u)
                    continue;
                kernel.terminateThreadsInRange(range.base, range.size);
                rpc.removeServersInRange(range.base, range.size);
                vblank.removeHandlersInRange(range.base, range.size);
                retired = true;
            }
            if (retired)
                kernel.cleanupDeadThreads();
        }

        void accountEeCycles()
        {
            eeCycleCarry -= static_cast<int64_t>((totalCycles - eeSyncCycle) * 8u);
            eeSyncCycle = totalCycles;
        }

        template <typename Ar>
        void serialize(Ar &ar)
        {
            using namespace ps2x::state;
            if constexpr (!Ar::kLoading)
                accountEeCycles();
            ar.section(fourcc("IOPE"));
            fields(ar, modules, pendingDmaInterrupts, pendingGuestCallbacks, nextModuleId, moduleCursor, totalCycles, totalInstructions,
                   eeCycleCarry, secrMcCommandHandler, secrMcDevIdHandler, checkKelfPathCallback);
            nextDmaDue = 0u;
            ar.section(fourcc("IMEM"));
            memory.serialize(ar);
            if constexpr (Ar::kLoading)
                spu2DmaProgressAfterLoad(totalCycles);
            ar.section(fourcc("IKRN"));
            kernel.serialize(ar);
            ar.section(fourcc("ICDV"));
            if constexpr (Ar::kLoading)
                cdvd.loadState(ar);
            else
                cdvd.saveState(ar);
            ar.section(fourcc("IRPC"));
            rpc.serialize(ar);
            ar.section(fourcc("IINT"));
            intrman.serialize(ar);
            timrman.serialize(ar);
            ioman.serialize(ar);
            ar.section(fourcc("ISIO"));
            sio2.serialize(ar);
            // Multitap slots and pads B-D (optional: states saved before the multitap have no IMTP section).
            if constexpr (Ar::kLoading)
            {
                if (ar.nextSectionIs(fourcc("IMTP")))
                {
                    ar.section(fourcc("IMTP"));
                    sio2.serializeMultitap(ar);
                }
            }
            else
            {
                ar.section(fourcc("IMTP"));
                sio2.serializeMultitap(ar);
            }
            ar.section(fourcc("ISPU"));
            spu2.serialize(ar);
            ar.section(fourcc("IIMP"));
            imports.serialize(ar);
            // The vblank edges are counted from the IOP time of the last one serviced. It was not saved: after a load
            // the restored totalCycles was behind it and no vblank handler ran until the IOP caught up with the time of
            // the load, so PADMAN (it polls the pads from such a handler) stopped for as long as the game had run since
            // the state's point (input back after ~20 s, or never). States saved before this have no IVBL section.
            if constexpr (Ar::kLoading)
            {
                if (ar.nextSectionIs(fourcc("IVBL")))
                {
                    ar.section(fourcc("IVBL"));
                    vblank.serialize(ar);
                }
                else
                    vblank.resyncAfterLoad(totalCycles);
            }
            else
            {
                ar.section(fourcc("IVBL"));
                vblank.serialize(ar);
            }
            // The pad HLE (finding 015), only while it serves the pads: states without it have padman running in them.
            bool padSection = false;
            if constexpr (Ar::kLoading)
            {
                if (ar.nextSectionIs(fourcc("IPAD")))
                {
                    ar.section(fourcc("IPAD"));
                    padHle.serialize(ar);
                    padSection = true;
                }
            }
            else if (padHle.active())
            {
                ar.section(fourcc("IPAD"));
                padHle.serialize(ar);
            }
            (void)padSection;
            if constexpr (Ar::kLoading)
            {
                for (const auto &[id, module] : modules)
                    padHle.noteModule(module.name, module.base, module.size, true);
                padHle.afterLoad(padSection, totalCycles);
                eeSyncCycle = totalCycles;
                pendingServerCalls.clear(); // a state is never saved with one (save blocker); threads come from the file
                host.resetAudio();
                activeCpu = nullptr;
                servicingDmaInterrupts = false;
                servicingGuestCallbacks = false;
                callDepth = 0u;
                preemptedThreads.clear(); // not saved: after a load the first slice goes to the lowest id, as before
                hostTime.started = false; // PS2X_IOP_HOST_TIME: a new window from the loaded clock on
                nextNativeReport = 0u;
                resetProfile();
                bindNativeRoutines();
                refreshMcmanCaches();
            }
        }

        IopHost &host;
        IopMemory memory;
        IopSysmem sysmem;
        IopKernel kernel;
        IopCdvd cdvd;
        IopVblank vblank;
        IopRpcBridge rpc;
        IopSysclib sysclib;
        IopStdio stdio;
        IopHeaplib heaplib;
        IopIntrman intrman;
        IopTimrman timrman;
        IopIoman ioman;
        IopSio2 sio2;
        IopPadHle padHle;
        IopSpu2 spu2;
        IopCpuCore cpuCore;
        IopImportRegistry imports;
        IopLoadcore loadcore;
        std::map<int, Module> modules;
        std::map<int, uint64_t> pendingDmaInterrupts;
        uint64_t nextDmaDue = 0u; // earliest completion cycle in pendingDmaInterrupts (0 = rescan)
        std::multimap<uint64_t, ScheduledGuestCallback> pendingGuestCallbacks;
        uint32_t eeCommandRing = 0u; // deliverEeCommand
        uint32_t eeCommandNext = 0u;
        uint32_t nextModuleId = 1;
        uint32_t moduleCursor = kModuleLoadBase;
        uint64_t totalCycles = 0;
        uint64_t totalInstructions = 0;
        int64_t eeCycleCarry = 0;
        uint64_t eeSyncCycle = 0;
        CpuState *activeCpu = nullptr;
        std::string lastError;
        bool servicingDmaInterrupts = false;
        bool servicingGuestCallbacks = false;
        int criticalThreadId = 0; // thread preempted by a slice end inside CpuSuspendIntr; it runs next (runCycles)
        std::vector<int> preemptedThreads; // beginNextThread
        uint32_t callDepth = 0u;
        GuestCallback secrMcCommandHandler;
        GuestCallback secrMcDevIdHandler;
        GuestCallback checkKelfPathCallback;
    };

    IopEmulator::IopEmulator(IopHost &host)
        : m_impl(std::make_unique<Impl>(host))
    {
    }

    IopEmulator::~IopEmulator() = default;

    void IopEmulator::reset()
    {
        m_impl->reset();
    }

    ModuleLoadResult IopEmulator::loadModule(std::string_view path, const void *arguments, uint32_t argumentSize)
    {
        return m_impl->loadModule(path, arguments, argumentSize);
    }

    ModuleLoadResult IopEmulator::loadModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
    {
        return m_impl->loadModuleBuffer(guestAddress, arguments, argumentSize);
    }

    bool IopEmulator::stopModule(int32_t moduleId, int32_t *result)
    {
        return m_impl->stopModule(moduleId, result);
    }

    void IopEmulator::runEeCycles(uint64_t eeCycles) noexcept
    {
        m_impl->accountEeCycles();
        m_impl->eeCycleCarry += static_cast<int64_t>(eeCycles);
        if (m_impl->eeCycleCarry < static_cast<int64_t>(kIopBatchCycles * 8u))
            return;
        m_impl->runCycles(static_cast<uint64_t>(m_impl->eeCycleCarry) / 8u);
        m_impl->accountEeCycles();
    }

    RpcResult IopEmulator::handleRpc(const RpcRequest &request)
    {
        return m_impl->rpc.handleRpc(request, *m_impl);
    }

    bool IopEmulator::hasPendingRpc() const noexcept
    {
        return !m_impl->pendingServerCalls.empty();
    }

    bool IopEmulator::hasRpcServer(uint32_t sid) const noexcept
    {
        return m_impl->rpc.hasServer(sid);
    }

    void IopEmulator::onSifTransfer(const SifTransfer &transfer)
    {
        m_impl->rpc.onSifTransfer(transfer);
    }

    uint32_t IopEmulator::allocateMemory(uint32_t size, uint32_t alignment)
    {
        return m_impl->memory.allocate(size, alignment);
    }

    uint32_t IopEmulator::maxFreeMemory() const
    {
        return m_impl->memory.maxFreeMemory();
    }

    bool IopEmulator::sendEeSifCommand(uint32_t commandId, const void *packet, size_t packetSize)
    {
        return m_impl->deliverEeCommand(commandId, packet, packetSize);
    }

    void IopEmulator::setSoundInputSource(uint32_t core, std::function<size_t(int16_t *frames, size_t count)> source)
    {
        m_impl->spu2.setInputSource(core, std::move(source));
    }

    bool IopEmulator::freeMemory(uint32_t address)
    {
        return m_impl->memory.freeAllocation(address);
    }

    bool IopEmulator::readMemory(uint32_t address, void *destination, size_t size) const
    {
        return isMemoryRange(address, size) &&
               m_impl->memory.readRam(address, destination, size);
    }

    bool IopEmulator::writeMemory(uint32_t address, const void *source, size_t size)
    {
        return isMemoryRange(address, size) &&
               m_impl->memory.writeRam(address, source, size);
    }

    bool IopEmulator::zeroMemory(uint32_t address, size_t size)
    {
        return isMemoryRange(address, size) &&
               m_impl->memory.zeroRam(address, size);
    }

    bool IopEmulator::isMemoryRange(uint32_t address, size_t size) const
    {
        const bool physicalSegment = address < IopMemory::RamSize;
        const bool cachedSegment = address >= 0x80000000u && address < 0x80200000u;
        const bool uncachedSegment = address >= 0xA0000000u && address < 0xA0200000u;
        if (!physicalSegment && !cachedSegment && !uncachedSegment)
            return false;
        const uint32_t physical = IopMemory::physicalAddress(address);
        return physical <= IopMemory::RamSize && size <= IopMemory::RamSize - physical;
    }

    uint64_t IopEmulator::eeCyclesUntilBatch() const noexcept
    {
        const int64_t threshold = static_cast<int64_t>(kIopBatchCycles * 8u);
        return m_impl->eeCycleCarry < threshold ? static_cast<uint64_t>(threshold - m_impl->eeCycleCarry) : 0u;
    }

    uint64_t IopEmulator::cycles() const noexcept
    {
        return m_impl->totalCycles;
    }

    uint64_t IopEmulator::instructions() const noexcept
    {
        return m_impl->totalInstructions;
    }

    uint32_t IopEmulator::loadedModuleCount() const noexcept
    {
        return static_cast<uint32_t>(m_impl->modules.size());
    }

    uint32_t IopEmulator::threadCount() const noexcept
    {
        return static_cast<uint32_t>(m_impl->kernel.threadCount());
    }

    std::vector<std::string> IopEmulator::describeThreads() const
    {
        return m_impl->kernel.describeThreads();
    }

    uint32_t IopEmulator::rpcServerCount() const noexcept
    {
        return static_cast<uint32_t>(m_impl->rpc.serverCount());
    }

    void IopEmulator::saveState(ps2x::state::Writer &out)
    {
        m_impl->serialize(out);
    }

    void IopEmulator::loadState(ps2x::state::Reader &in)
    {
        m_impl->serialize(in);
    }
}
