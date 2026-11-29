#pragma once

#include "ps2x/iop/iop_host.h"
#include "ps2x/iop/iop_types.h"
#include "ps2x/state_io.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ps2x::iop::detail
{
    class IopEmulator
    {
    public:
        explicit IopEmulator(IopHost &host);
        ~IopEmulator();

        IopEmulator(const IopEmulator &) = delete;
        IopEmulator &operator=(const IopEmulator &) = delete;

        void reset();
        [[nodiscard]] ModuleLoadResult loadModule(std::string_view path, const void *arguments, uint32_t argumentSize);
        [[nodiscard]] ModuleLoadResult loadModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize);
        [[nodiscard]] bool stopModule(int32_t moduleId, int32_t *result);
        void runEeCycles(uint64_t eeCycles) noexcept;
        [[nodiscard]] uint64_t eeCyclesUntilBatch() const noexcept;
        [[nodiscard]] RpcResult handleRpc(const RpcRequest &request);
        [[nodiscard]] bool hasRpcServer(uint32_t sid) const noexcept;
        [[nodiscard]] bool hasPendingRpc() const noexcept;
        void onSifTransfer(const SifTransfer &transfer);

        [[nodiscard]] uint32_t allocateMemory(uint32_t size, uint32_t alignment = 16u);
        [[nodiscard]] bool freeMemory(uint32_t address);
        [[nodiscard]] uint32_t maxFreeMemory() const;
        [[nodiscard]] bool sendEeSifCommand(uint32_t commandId, const void *packet, size_t packetSize);
        // Host PCM in place of an SPU2 core's ADMA input (docs/findings/014-sound-sdm-spu2.md): 48 kHz stereo s16, the
        // source fills up to `count` interleaved left/right frames and returns how many; pulled a block at a time on the
        // thread that runs the IOP, as the SPU2 mixes (BVOL, MMIX and reverb apply as to ADMA). Empty: back to ADMA.
        void setSoundInputSource(uint32_t core, std::function<size_t(int16_t *frames, size_t count)> source);
        [[nodiscard]] bool readMemory(uint32_t address, void *destination, size_t size) const;
        [[nodiscard]] bool writeMemory(uint32_t address, const void *source, size_t size);
        [[nodiscard]] bool zeroMemory(uint32_t address, size_t size);
        [[nodiscard]] bool isMemoryRange(uint32_t address, size_t size) const;

        [[nodiscard]] uint64_t cycles() const noexcept;
        [[nodiscard]] uint64_t instructions() const noexcept;
        [[nodiscard]] uint32_t loadedModuleCount() const noexcept;
        [[nodiscard]] uint32_t threadCount() const noexcept;
        [[nodiscard]] std::vector<std::string> describeThreads() const;
        [[nodiscard]] uint32_t rpcServerCount() const noexcept;

        void saveState(ps2x::state::Writer &out);
        void loadState(ps2x::state::Reader &in);

    private:
        class Impl;
        std::unique_ptr<Impl> m_impl;
    };
}
