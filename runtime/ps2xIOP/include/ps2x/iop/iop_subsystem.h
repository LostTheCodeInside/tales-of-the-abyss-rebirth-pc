#pragma once

#include "ps2x/iop/iop_host.h"
#include "ps2x/iop/iop_types.h"
#include "ps2x/state_io.h"

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ps2x::iop
{
    class IopSubsystem
    {
    public:
        explicit IopSubsystem(IopHost &host);
        ~IopSubsystem();

        IopSubsystem(const IopSubsystem &) = delete;
        IopSubsystem &operator=(const IopSubsystem &) = delete;
        IopSubsystem(IopSubsystem &&) noexcept;
        IopSubsystem &operator=(IopSubsystem &&) noexcept;

        // The subsystem the runtime made (the last one constructed, while it lives); null before that. For game code
        // that has no PS2Runtime accessor to it (src/cri_audio's setSoundInputSource).
        [[nodiscard]] static IopSubsystem *current() noexcept;
        // ns the EE thread spun (not slept) waiting for IOP batches since start, all subsystems (field60's predictor).
        [[nodiscard]] static uint64_t eeJoinSpinNs() noexcept;
        // The EE's whole wait on the IOP join (spin and sleeps), ns since start; timing only.
        [[nodiscard]] static uint64_t eeJoinWaitNs() noexcept;

        void reset();

        [[nodiscard]] ModuleLoadResult loadModule(std::string_view path, const void *arguments = nullptr, uint32_t argumentSize = 0);
        [[nodiscard]] ModuleLoadResult loadModuleBuffer(uint32_t guestAddress, const void *arguments = nullptr, uint32_t argumentSize = 0);
        [[nodiscard]] bool stopModule(int32_t moduleId, int32_t *result = nullptr);
        void runEeCycles(uint64_t eeCycles) noexcept;

        [[nodiscard]] RpcAbi selectRpcAbi(const RpcAbiRequest &request) const;
        [[nodiscard]] bool canBindRpc(uint32_t sid) const noexcept;
        [[nodiscard]] RpcResult handleRpc(const RpcRequest &request);
        void onSifTransfer(const SifTransfer &transfer);

        // Physical IOP RAM access shared by the emulator, SIF DMA, and HLE services. Addresses are IOP addresses.
        [[nodiscard]] uint32_t allocateMemory(uint32_t size, uint32_t alignment = 16u);
        [[nodiscard]] bool freeMemory(uint32_t address);
        // What the IOP's sysmem reports as QueryMaxFreeMemSize.
        [[nodiscard]] uint32_t maxFreeMemory();
        // A SIF command from the EE to the handler an IOP module registered (sceSifAddCmdHandler); false when none.
        [[nodiscard]] bool sendEeSifCommand(uint32_t commandId, const void *packet, size_t packetSize);
        // Host PCM in place of an SPU2 core's ADMA input (docs/findings/014-sound-sdm-spu2.md): 48 kHz stereo s16, the
        // source fills up to `count` interleaved left/right frames and returns how many; pulled a block at a time on the
        // thread that runs the IOP, as the SPU2 mixes (BVOL, MMIX and reverb apply as to ADMA). Empty: back to ADMA.
        void setSoundInputSource(uint32_t core, std::function<size_t(int16_t *frames, size_t count)> source);
        [[nodiscard]] bool readMemory(uint32_t address, void *destination, size_t size) const;
        [[nodiscard]] bool writeMemory(uint32_t address, const void *source, size_t size);
        [[nodiscard]] bool zeroMemory(uint32_t address, size_t size);
        [[nodiscard]] bool isMemoryRange(uint32_t address, size_t size) const;

        [[nodiscard]] DebugSnapshot debugSnapshot() const;

        // Runs the IOP up to the EE's time and delivers the effects its worker thread deferred (EE memory writes, SIF
        // commands). A save state calls it before it looks for a safe point and serializes the EE, so those effects
        // are part of the EE state that gets saved.
        void flushPendingWork();
        // A NOWAIT RPC is still running on the IOP (memory card operation); states are not saved meanwhile.
        [[nodiscard]] bool hasPendingRpc();
        void saveState(ps2x::state::Writer &out);
        void loadState(ps2x::state::Reader &in);

    private:
        class Impl;
        std::unique_ptr<Impl> m_impl;
    };
}
