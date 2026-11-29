#include "iop_rpc.h"

#include <cstdio>
#include <cstdlib>

#include "../core/iop_cpu.h"
#include "../core/iop_kernel.h"
#include "../core/iop_memory.h"
#include "../devices/iop_memcard.h"
#include "iop_pad_hle.h"
#include "ps2x/iop/iop_host.h"
#include "ps2x/iop/se_diag.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <vector>

namespace ps2x::iop::detail
{
    extern const IopCpuState *g_iopLogCpu; // iop_emulator.cpp (diagnostics only)

    namespace
    {
        constexpr uint32_t kDefaultServerPriority = 0x40u;

        // Data the SIF sends from IOP RAM: the hardware copies whatever is there, including bytes the IOP code never
        // wrote, such as the unused part of a reply built on a thread's stack (MCSERV's GetInfo reply is 192 bytes, of
        // which it fills a few). IopMemory::ownsRamRange would refuse those.
        bool inIopRam(uint32_t address, size_t size)
        {
            const uint32_t phys = IopMemory::physicalAddress(address);
            return phys <= IopMemory::RamSize && size <= IopMemory::RamSize - phys;
        }
    }

    IopRpcBridge::IopRpcBridge(IopHost &host, IopMemory &memory, IopKernel &kernel) noexcept
        : m_host(host), m_memory(memory), m_kernel(kernel)
    {
    }

    void IopRpcBridge::reset()
    {
        m_servers.clear();
        m_cmdHandlers.clear();
        m_sregs.fill(0u);
        m_nextDmaId = 1u;
        m_sifInitialized = false;
        m_dmaCallback.reset();
    }

    uint32_t IopRpcBridge::setDma(uint32_t descriptorAddress, uint32_t descriptorCount, uint32_t &bytes)
    {
        constexpr uint32_t kDescriptorSize = 16u;
        constexpr uint32_t kMaxDescriptors = 32u;
        bytes = 0u;
        static const bool logDma = []
        {
            const char *value = std::getenv("PS2X_SIF_DMA_LOG");
            return value && *value && *value != '0';
        }();
        // A transfer the IOP code asked for but that is not made: the EE never sees the data.
        const auto refuse = [&](const char *reason, uint32_t source, uint32_t destination, uint32_t size)
        {
            if (logDma)
                std::fprintf(stderr, "[sif-dma] refused (%s): descriptors 0x%06x x%u, iop 0x%08x -> ee 0x%08x size=%u\n",
                             reason, descriptorAddress, descriptorCount, source, destination, size);
            return 0u;
        };
        if (descriptorAddress == 0u || descriptorCount == 0u || descriptorCount > kMaxDescriptors)
            return refuse("descriptor count", 0u, 0u, 0u);

        struct PendingTransfer
        {
            uint32_t source = 0u;
            uint32_t destination = 0u;
            uint32_t size = 0u;
        };

        std::array<uint32_t, kMaxDescriptors * 4u> descriptorWords{};
        const size_t descriptorBytes = static_cast<size_t>(descriptorCount) * kDescriptorSize;
        if (!m_memory.readRam(descriptorAddress, descriptorWords.data(), descriptorBytes))
            return refuse("descriptors outside IOP RAM", 0u, 0u, 0u);

        std::array<PendingTransfer, kMaxDescriptors> pending{};
        uint32_t pendingCount = 0u;
        uint32_t largestTransfer = 0u;
        for (uint32_t i = 0u; i < descriptorCount; ++i)
        {
            const uint32_t source = descriptorWords[i * 4u + 0u];
            const uint32_t destination = descriptorWords[i * 4u + 1u];
            const int32_t signedSize = static_cast<int32_t>(descriptorWords[i * 4u + 2u]);
            if (signedSize <= 0)
                continue;

            const uint32_t size = static_cast<uint32_t>(signedSize);
            if (!inIopRam(source, size))
                return refuse("source outside IOP RAM", source, destination, size);
            pending[pendingCount++] = {source, destination, size};
            largestTransfer = std::max(largestTransfer, size);
            if (logDma)
            {
                // PS2X_SIF_DMA_LOG=1 logs every IOP->EE sceSifSetDma; =2 adds the first 128 bytes.
                char line[512];
                int len = std::snprintf(line, sizeof(line), "[sif-dma] iop 0x%06x -> ee 0x%08x size=%u", source, destination, size);
                static const bool withData = std::getenv("PS2X_SIF_DMA_LOG")[0] == '2';
                for (uint32_t b = 0u; withData && b < std::min<uint32_t>(size, 128u) && len < 500; ++b)
                    len += std::snprintf(line + len, sizeof(line) - len, "%s%02x", (b % 16u) == 0u ? " |" : " ", m_memory.read8(source + b));
                std::fprintf(stderr, "%s\n", line);
            }
        }

        std::vector<uint8_t> scratch(largestTransfer);
        for (uint32_t i = 0u; i < pendingCount; ++i)
        {
            if (!m_host.readGuest(pending[i].destination, scratch.data(), pending[i].size))
                return refuse("destination outside EE RAM", pending[i].source, pending[i].destination, pending[i].size);
        }

        for (uint32_t i = 0u; i < pendingCount; ++i)
        {
            const PendingTransfer &transfer = pending[i];
            if (!m_memory.readRam(transfer.source, scratch.data(), transfer.size) ||
                !m_host.writeGuest(transfer.destination, scratch.data(), transfer.size))
                return refuse("copy", transfer.source, transfer.destination, transfer.size);
            bytes += transfer.size;
            // [se-diag]: the SE transfer reply the EE's sound code reads (EE 0x5FE000, progress at +0xC, finding 020)
            if (transfer.destination == 0x5FE000u && transfer.size >= 0x14u)
            {
                const uint32_t progress = scratch[0xC] | (scratch[0xD] << 8) | (scratch[0xE] << 16) | (static_cast<uint32_t>(scratch[0xF]) << 24);
                if (progress > diag::kProgressLimit)
                    diag::fire("SE reply progress", progress, g_iopLogCpu ? g_iopLogCpu->pc : 0u, g_iopLogCpu ? g_iopLogCpu->gpr[31] : 0u,
                               transfer.source, transfer.destination);
            }
            bytes += transfer.size;
            if (m_padHle)
                m_padHle->observeDma(transfer.source, transfer.destination, transfer.size);
        }

        const uint32_t dmaId = m_nextDmaId++;
        if (m_nextDmaId == 0u || m_nextDmaId > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
            m_nextDmaId = 1u;
        return dmaId;
    }

    std::optional<IopRpcBridge::DmaCallback> IopRpcBridge::takeDmaCallback() noexcept
    {
        std::optional<DmaCallback> result = m_dmaCallback;
        m_dmaCallback.reset();
        return result;
    }

    std::optional<IopRpcBridge::CmdHandler> IopRpcBridge::cmdHandler(uint32_t cid) const
    {
        const auto it = m_cmdHandlers.find(cid);
        if (it == m_cmdHandlers.end() || it->second.function == 0u)
            return std::nullopt;
        return it->second;
    }

    bool IopRpcBridge::dispatchSifManImport(uint16_t ordinal, IopCpuState &cpu)
    {
        const auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };
        switch (ordinal)
        {
        case 4: // sceSifDma2Init
        case 5: // sceSifInit
            m_sifInitialized = true;
            setV0(0u);
            return true;
        case 7: // sceSifSetDma
        {
            uint32_t bytes = 0u;
            setV0(setDma(cpu.gpr[4], cpu.gpr[5], bytes));
            return true;
        }
        case 8: // sceSifDmaStat
            setV0(0xFFFFFFFFu);
            return true;
        case 29: // sceSifCheckInit
            setV0(m_sifInitialized ? 1u : 0u);
            return true;
        case 32:
        {
            uint32_t bytes = 0u;
            const uint32_t dmaId = setDma(cpu.gpr[4], cpu.gpr[5], bytes);
            if (dmaId != 0u && cpu.gpr[6] != 0u)
                m_dmaCallback = DmaCallback{cpu.gpr[6], cpu.gpr[7], cpu.gpr[28], bytes};
            setV0(dmaId);
            return true;
        }
        default:
            setV0(0u);
            return true;
        }
    }

    bool IopRpcBridge::dispatchSifCmdImport(uint16_t ordinal, IopCpuState &cpu)
    {
        const auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };
        switch (ordinal)
        {
        case 10: // sceSifAddCmdHandler(cid, function, data): kept for the commands the EE sends (sendEeCommand)
            m_cmdHandlers[cpu.gpr[4]] = CmdHandler{cpu.gpr[5], cpu.gpr[6], cpu.gpr[28]};
            setV0(0);
            return true;
        case 11: // sceSifRemoveCmdHandler(cid)
            m_cmdHandlers.erase(cpu.gpr[4]);
            setV0(0);
            return true;
        case 6: // sceSifGetSreg(index)
            setV0(m_sregs[cpu.gpr[4] % m_sregs.size()]);
            return true;
        case 7: // sceSifSetSreg(index, value): returns the old value
        {
            uint32_t &sreg = m_sregs[cpu.gpr[4] % m_sregs.size()];
            setV0(sreg);
            sreg = cpu.gpr[5];
            return true;
        }
        case 4: // InitCmd
        case 5:
        case 8:
        case 9:
        case 14: // InitRpc
            setV0(0);
            return true;
        // IOP-to-EE RPC is not emulated: the EE's servers live in the game's own libsif data (its sceSifRegisterRpc
        // runs as recompiled code), out of the runtime's sight. Tales of the Abyss binds one at memory card start-up
        // (mcman, 0x80000400) and never calls it; sdr_driver's bind loop (0x80000704) is not started (finding 008).
        // A bind leaves the client without a server, as on a PS2 whose EE has not registered it, and a call is
        // dropped; each says so once.
        case 15: // sceSifBindRpc(client, sid, mode)
        case 16: // sceSifCallRpc(client, fno, mode, send, send size, receive, receive size, end function, argument)
        {
            static std::unordered_map<uint32_t, uint32_t> clientServers; // client -> EE server id, for the call line
            static std::unordered_map<uint64_t, bool> reported;
            const uint32_t client = cpu.gpr[4];
            const bool bind = ordinal == 15;
            if (bind)
            {
                clientServers[client] = cpu.gpr[5];
                if (inIopRam(client, 0x28u))
                {
                    m_memory.write32(client + 0x10u, 0u); // command
                    m_memory.write32(client + 0x24u, 0u); // server
                }
            }
            const auto server = clientServers.find(client);
            const uint32_t sid = server != clientServers.end() ? server->second : 0u;
            const uint64_t key = (static_cast<uint64_t>(sid) << 32) | (bind ? 0xFFFFFFFFu : cpu.gpr[5]);
            if (reported.emplace(key, true).second)
            {
                if (bind)
                    std::fprintf(stderr, "[iop-rpc] IOP 0x%x binds EE server 0x%x: IOP-to-EE RPC is not emulated, the "
                                 "client stays unbound\n", cpu.gpr[31], sid);
                else // "unhandled": the test tools' problem pattern, so a run that reaches a call shows it
                    std::fprintf(stderr, "[iop-rpc] IOP 0x%x calls EE server 0x%x function %u: unhandled, dropped "
                                 "(IOP-to-EE RPC is not emulated)\n", cpu.gpr[31], sid, cpu.gpr[5]);
            }
            setV0(0);
            return true;
        }
        case 12: // sceSifSendCmd(cid, packet, size, extra source, extra destination, extra size)
        case 13: // isceSifSendCmd
        case 28: // sceSifSendCmdIntr: the same, then completion(argument) once the transfer is done (7th and 8th)
        case 29: // isceSifSendCmdIntr
        {
            constexpr uint32_t kHeaderSize = 16u;
            constexpr uint32_t kMaxPacketSize = 112u;
            const uint32_t commandId = cpu.gpr[4];
            const uint32_t packetAddress = cpu.gpr[5];
            const uint32_t packetSize = cpu.gpr[6];
            const uint32_t extraSource = cpu.gpr[7];
            const uint32_t stackPointer = cpu.gpr[29];
            const uint32_t extraDestination = m_memory.read32(stackPointer + 16u);
            const int32_t signedExtraSize = static_cast<int32_t>(m_memory.read32(stackPointer + 20u));
            // PS2X_SIF_CMD_LOG=1: which IOP code sends each command id (once per id and caller).
            static const bool logCommands = [] { const char *v = std::getenv("PS2X_SIF_CMD_LOG"); return v && *v == '1'; }();
            if (logCommands)
            {
                static std::unordered_map<uint64_t, bool> seen;
                if (seen.emplace((static_cast<uint64_t>(commandId) << 32) | cpu.gpr[31], true).second)
                    std::fprintf(stderr, "[sif-cmd] IOP cid=0x%x size=%u extra=%d from IOP 0x%x\n", commandId, packetSize,
                                 signedExtraSize, cpu.gpr[31]);
            }

            if (packetAddress == 0u || packetSize < kHeaderSize || packetSize > kMaxPacketSize ||
                !inIopRam(packetAddress, packetSize))
            {
                setV0(0u);
                return true;
            }

            std::array<uint8_t, kMaxPacketSize> packet{};
            if (!m_memory.readRam(packetAddress, packet.data(), packetSize))
            {
                setV0(0u);
                return true;
            }

            uint32_t extraSize = 0u;
            if (signedExtraSize > 0)
            {
                extraSize = static_cast<uint32_t>(signedExtraSize);
                if (extraSource == 0u || extraDestination == 0u ||
                    !inIopRam(extraSource, extraSize) ||
                    !m_host.writeGuest(extraDestination, m_memory.ram().data() + IopMemory::physicalAddress(extraSource), extraSize))
                {
                    setV0(0u);
                    return true;
                }
            }

            const uint32_t sizeWord = packetSize | (extraSize << 8u);
            std::memcpy(packet.data() + 0u, &sizeWord, sizeof(sizeWord));
            std::memcpy(packet.data() + 4u, &extraDestination, sizeof(extraDestination));
            std::memcpy(packet.data() + 8u, &commandId, sizeof(commandId));

            if (!m_host.sendSifCommand(commandId, packet.data(), packetSize))
            {
                // A command without an EE handler is still a completed DMA on  real hardware. Only malformed packets fail above.
            }

            const uint32_t dmaId = m_nextDmaId++;
            if (m_nextDmaId == 0u || m_nextDmaId > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
                m_nextDmaId = 1u;
            // Was a stub returning 0 (failed): padman's per-frame notice (cid 0x80000019, in its interrupt-driven pad
            // mode) took its error path, and CeiLib's send wrapper retries a failed send forever. The handler is
            // scheduled like sceSifSetDmaIntr's (the emulator takes it after the import).
            const uint32_t completion = ordinal >= 28u ? m_memory.read32(stackPointer + 24u) : 0u;
            if (completion != 0u)
                m_dmaCallback =
                    DmaCallback{completion, m_memory.read32(stackPointer + 28u), cpu.gpr[28], packetSize + extraSize};
            setV0(dmaId);
            return true;
        }
        case 17: // sceSifRegisterRpc
        {
            RpcServer server;
            server.serverData = cpu.gpr[4];
            server.sid = cpu.gpr[5];
            server.function = cpu.gpr[6];
            server.gp = cpu.gpr[28];
            server.buffer = cpu.gpr[7];
            const uint32_t stackPointer = cpu.gpr[29];
            server.callback = m_memory.read32(stackPointer + 16u);
            server.callbackBuffer = m_memory.read32(stackPointer + 20u);
            server.queue = m_memory.read32(stackPointer + 24u);
            m_servers[server.sid] = server;
            if (server.serverData != 0u)
            {
                m_memory.write32(server.serverData + 0x20u, server.sid);
                m_memory.write32(server.serverData + 0x28u, server.function);
                m_memory.write32(server.serverData + 0x2Cu, server.buffer);
            }
            setV0(server.serverData);
            return true;
        }
        case 18:
            setV0(0);
            return true;
        case 19: // SetRpcQueue
            if (cpu.gpr[4] != 0u && m_memory.ownsRamRange(cpu.gpr[4], 4u))
                m_memory.write32(cpu.gpr[4], cpu.gpr[5]);
            setV0(cpu.gpr[4]);
            return true;
        case 20:
        case 21:
            setV0(0);
            return true;
        case 22: // RpcLoop
            m_kernel.sleepCurrent(cpu);
            setV0(0);
            return true;
        case 23: // sceSifGetOtherData(rd, eeSource, iopDest, size, mode): the IOP pulls data from EE memory
        {
            // MCSERV gets the data of a memory card write this way (libmc sends only the unaligned head and tail in the
            // RPC). This was a stub: every save got the stale IOP buffer, zeros or the icon.sys written just before,
            // and the game reported its saves as corrupted.
            const uint32_t source = cpu.gpr[5];
            const uint32_t dest = cpu.gpr[6];
            const uint32_t size = cpu.gpr[7];
            int32_t result = 0;
            if (size != 0u)
            {
                std::vector<uint8_t> data(size);
                if (!m_host.readGuest(source, data.data(), data.size()) || !m_memory.writeRam(dest, data.data(), data.size()))
                    result = -1;
            }
            setV0(static_cast<uint32_t>(result));
            return true;
        }
        case 24: // RemoveRpc
        {
            const uint32_t serverData = cpu.gpr[4];
            for (auto server = m_servers.begin(); server != m_servers.end(); ++server)
            {
                if (server->second.serverData == serverData)
                {
                    m_servers.erase(server);
                    break;
                }
            }
            setV0(0);
            return true;
        }
        case 25:
        case 26:
        case 27:
            setV0(0);
            return true;
        default:
            return false;
        }
    }

    RpcResult IopRpcBridge::handleRpc(const RpcRequest &request, IopGuestExecutor &executor)
    {
        RpcResult result{};
        if (m_padHle && m_padHle->servesSid(request.sid))
            return m_padHle->handleRpc(request);
        const auto serverIt = m_servers.find(request.sid);
        if (serverIt == m_servers.end() || serverIt->second.function == 0u)
            return result;

        RpcServer &server = serverIt->second;
        if (m_padHle)
            m_padHle->observeRpcRequest(request);
        if (request.send.size != 0u && server.buffer != 0u)
        {
            const uint32_t copySize = std::min<uint32_t>(request.send.size, IopMemory::RamSize - std::min(server.buffer, IopMemory::RamSize));
            if (copySize != 0u)
            {
                std::vector<uint8_t> payload(copySize);
                if (m_host.readGuest(request.send.address, payload.data(), payload.size()))
                    (void)m_memory.writeRam(server.buffer, payload.data(), payload.size());
            }
        }

        uint32_t priority = kDefaultServerPriority;
        if (server.queue != 0u && m_memory.ownsRamRange(server.queue, 4u))
            priority = m_kernel.threadPriority(static_cast<int>(m_memory.read32(server.queue)), kDefaultServerPriority);
        const uint32_t serverBuffer = server.buffer;
        auto copyReceive = [this, receive = request.receive, serverBuffer, sid = request.sid](uint32_t returnPointer)
        {
            // A card command's result (libmc's RPC to mcserv) reaches the EE only after its writes are on the disk.
            if (sid == kMemoryCardServerSid)
                commitMemoryCards("rpc", sid);
            if (returnPointer == 0u)
                returnPointer = serverBuffer;
            if (receive.address == 0u || receive.size == 0u || returnPointer == 0u)
                return;
            const uint32_t physical = IopMemory::physicalAddress(returnPointer);
            if (physical >= IopMemory::RamSize)
                return;
            const uint32_t copySize = std::min<uint32_t>(receive.size, IopMemory::RamSize - physical);
            (void)m_host.writeGuest(receive.address, m_memory.ram().data() + physical, copySize);
            if (m_padHle)
                m_padHle->observeRpcReply(sid, std::span<const uint8_t>(m_memory.ram().data() + physical, copySize));
            if (copySize < receive.size)
                (void)m_host.zeroGuest(receive.address + copySize, receive.size - copySize);
        };

        // NOWAIT calls (libmc: every memory card operation) may outlive the request: a card write or format takes
        // seconds of IOP time. Running them to the end here froze the EE meanwhile; the IOP then ran ahead of it,
        // the music stream starved and came back distorted and too loud, and input stopped (PROGRESS §55).
        if ((request.mode & 0x01u) != 0u && request.callToken != 0u)
        {
            uint32_t returnPointer = 0u;
            const uint64_t token = request.callToken;
            // PS2X_IOP_NOWAIT_DEFER (default on): the EE does not wait for a NOWAIT call, so the server need not run
            // inside it. On the PS2 the IOP serves it in parallel. Urban Reign's per-frame sound call (sid 0x81000201,
            // ~1 ms of interpreted IOP each) ran on the game thread: 6.3% of it with 8 fighters (PROGRESS §66).
            static const bool defer = [] { const char *v = std::getenv("PS2X_IOP_NOWAIT_DEFER"); return !(v && *v == '0'); }();
            if (defer && executor.startServerFunctionAsync(server.function, request.function, server.buffer, request.send.size,
                                                           0u, server.gp, priority,
                                                           [this, copyReceive, token](uint32_t later)
                                                           {
                                                               copyReceive(later);
                                                               m_host.completeRpc(token);
                                                           }))
            {
                result.handled = true;
                result.pending = true;
                result.resultAddress = request.receive.address;
                result.serverDispatchPolicy = ServerDispatchPolicy::Suppress;
                return result;
            }
            const bool finished = executor.executeServerFunctionAsync(
                server.function, request.function, server.buffer, request.send.size, 0u, server.gp, priority,
                [this, copyReceive, token](uint32_t later)
                {
                    copyReceive(later);
                    m_host.completeRpc(token);
                },
                returnPointer);
            if (!finished)
            {
                result.handled = true;
                result.pending = true;
                result.resultAddress = request.receive.address;
                result.serverDispatchPolicy = ServerDispatchPolicy::Suppress;
                return result;
            }
            copyReceive(returnPointer);
        }
        else
        {
            copyReceive(executor.executeServerFunction(server.function,
                                                       request.function,
                                                       server.buffer,
                                                       request.send.size,
                                                       0u,
                                                       server.gp,
                                                       priority));
        }

        result.handled = true;
        result.resultAddress = request.receive.address;
        result.serverDispatchPolicy = ServerDispatchPolicy::Suppress;
        result.signalNowaitCompletion = true;
        result.signalCompletion = true;
        return result;
    }

    void IopRpcBridge::onSifTransfer(const SifTransfer &transfer)
    {
        // The EE SIF transport owns the actual directional memory movement.
        // Services still receive both phases through IopSubsystem, but mirroring
        // IOP bytes through an equal-numbered EE address would alias two distinct
        // PS2 address spaces and can overwrite live game data.
        (void)transfer;
    }

    void IopRpcBridge::removeServersInRange(uint32_t base, uint32_t size)
    {
        for (auto server = m_servers.begin(); server != m_servers.end();)
        {
            const uint32_t function = IopMemory::physicalAddress(server->second.function);
            if (function >= base && function < base + size)
                server = m_servers.erase(server);
            else
                ++server;
        }
    }

    bool IopRpcBridge::hasServer(uint32_t sid) const noexcept
    {
        const auto server = m_servers.find(sid);
        return (server != m_servers.end() && server->second.function != 0u) || (m_padHle && m_padHle->servesSid(sid));
    }
}
