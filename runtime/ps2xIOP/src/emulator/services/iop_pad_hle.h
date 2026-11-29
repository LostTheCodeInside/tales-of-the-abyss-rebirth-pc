#pragma once

#include "ps2x/iop/iop_host.h"
#include "ps2x/iop/iop_types.h"
#include "ps2x/state_io.h"
#include "../devices/iop_dualshock2.h"

#include <array>
#include <type_traits>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace ps2x::iop::detail
{
    class IopMemory;

    // The game's pad modules in host code (finding 015): padman 0x422 and multitap_manager 0x310 of IRXARC.BIN.
    // By default (PS2X_IOP_HLE_PAD unset or 1) loads both IRX without starting them, serves their RPCs (0x80000100,
    // 0x80000101, 0x80000900) and writes padman's pad frames and multitap_manager's connection buffer into EE RAM every
    // vblank, as the modules do; a state saved with them running is taken over at the next vblank. =shadow keeps the
    // modules running and checks every frame, connection buffer and RPC reply the HLE produces against theirs
    // ("mismatch" lines, a summary every 20 s). 0: the modules run alone.
    //
    // The model is padman's own: per open port and slot a padState with its task threads (update, query, set main
    // mode, actuator alignment, button info, vref), one SIO2 command per vblank to the same VirtualDualShock2 model
    // the emulated SIO2 uses, and the main loop's order (transfers, responses, DMA of all frames, then the next
    // commands).
    class IopPadHle
    {
    public:
        enum class Mode : uint8_t
        {
            Off,
            Shadow,
            On,
        };

        // A transfer to the pad at a port and multitap slot: the input it read and the device state after it.
        struct DeviceView
        {
            const VirtualDualShock2 *device = nullptr;
            PadInputState input{};
            bool polled = false;
        };

        IopPadHle(IopHost &host, IopMemory &memory) noexcept;

        [[nodiscard]] Mode mode() const noexcept { return m_mode; }
        // The HLE serves the pads (the modules do not run): a state saved now needs its section.
        [[nodiscard]] bool active() const noexcept { return m_active; }
        void reset();

        // Module loads. replacesModule: this IRX is padman 0x422 or multitap_manager 0x310 and the HLE serves it
        // (On): load it, but do not start it. noteModule: remember where they are (shadow, takeover).
        [[nodiscard]] bool replacesModule(std::string_view name, uint32_t base, uint32_t size) const;
        void noteModule(std::string_view name, uint32_t base, uint32_t size, bool started);

        // EE RPCs. On: servesSid/handleRpc answer them. Shadow: observeRpcRequest before the module's server runs,
        // observeRpcReply with the receive data it produced.
        [[nodiscard]] bool servesSid(uint32_t sid) const noexcept;
        [[nodiscard]] RpcResult handleRpc(const RpcRequest &request);
        void observeRpcRequest(const RpcRequest &request);
        void observeRpcReply(uint32_t sid, std::span<const uint8_t> reply);

        // IOP->EE DMA (shadow): padman's frames and multitap_manager's buffer, compared with the HLE's.
        void observeDma(uint32_t source, uint32_t destination, uint32_t size);

        // Vblank edges (from the IOP clock, as IopVblank counts them).
        void serviceDue(uint64_t currentCycle);
        [[nodiscard]] uint64_t nextEventCycle(uint64_t fallback) const noexcept;

        // Takeover of a state saved with the modules running (On): the module ranges whose threads, RPC servers and
        // vblank handlers the emulator must remove now; empty when there is nothing to do.
        struct Retire
        {
            uint32_t base = 0u;
            uint32_t size = 0u;
        };
        // Asked at padman's DMA (its tasks wait, no SIO2 transfer runs) in a frame that does not wake
        // multitap_manager, so stopping them leaves no SIO2 transfer half done.
        [[nodiscard]] std::array<Retire, 2> takeRetire() noexcept;

        // The emulated SIO2's pads (shadow: the input each poll read; takeover: the device state to continue from).
        using DeviceSource = DeviceView (*)(void *context, uint32_t port, uint32_t slot);
        void setDeviceSource(DeviceSource source, void *context) noexcept
        {
            m_deviceSource = source;
            m_deviceContext = context;
        }

        // A state loaded: whether it had the HLE's section, and the restored IOP clock.
        void afterLoad(bool hadSection, uint64_t currentCycle);

        template <typename Ar>
        void serialize(Ar &ar)
        {
            ps2x::state::fields(ar, m_active, m_initialized, m_counter, m_lastEdge, m_slots, m_padServer,
                                m_padExtServer, m_mtap, m_debugLevel, m_interruptMode);
        }

    private:
        static constexpr uint32_t kPorts = 2u;
        static constexpr uint32_t kSlotsPerPort = 4u;

        // padman's tasks (padState+432 currentTask, +434 runTask).
        enum Task : uint16_t
        {
            TaskNone = 0,
            TaskUpdate = 1,
            TaskQuery = 2,
            TaskClose = 3,
            TaskMainMode = 4,
            TaskActAlign = 5,
            TaskButtonInfo = 6,
            TaskVref = 7,
        };

        // Where a task thread waits for its next command (its program counter, in effect).
        enum Step : uint8_t
        {
            StepIdle = 0,
            StepUpdateRead,      // update: ReadData
            StepQuerySupported,  // query: PadIsSupported until a pad answers
            StepQueryEnter,      // EnterConfigMode (10 tries)
            StepQueryModel,
            StepQueryMainMode,   // a pad found after a disconnect, not in its first mode: back to mode 0
            StepQueryAct,
            StepQueryComb,
            StepQueryMode,
            StepQueryAlign,
            StepQueryMask,
            StepQueryExit,
            StepQuerySupported2, // PadIsSupported once more, then the update task
            StepTaskEnter,       // set main mode / act align / button info / vref: EnterConfigMode
            StepTaskCommand,     // SetMainMode / SetActAlign / SetButtonInfo
            StepTaskVref,        // VrefParam 0-11
            StepTaskExit,
        };

        // padman's padState fields that reach the EE or drive the tasks (offsets in padState).
        struct Slot
        {
            bool open = false;
            bool synced = false;         // shadow/takeover: the model follows the module (adopted or from the open)
            bool active = false;         // a command was prepared in the last setup (pdSetActive)
            bool queryPrologue = false;  // a query thread started in the response phase, its prologue not run yet
            uint8_t step = StepIdle;
            uint8_t tries = 0u;          // a task loop's i
            uint8_t index = 0u;          // count / val of the act, comb, mode and vref loops
            uint8_t queryId = 0xFFu;     // the query thread's local modeCurId
            uint32_t updateErrors = 0u;  // the update thread's res
            uint8_t modeConfig = 0u;     // 192
            uint8_t modeCurId = 0u;      // 193
            uint8_t model = 0u;          // 194
            uint8_t numModes = 0u;       // 195
            uint8_t modeCurOffs = 0u;    // 196
            uint8_t numActuators = 0u;   // 197
            uint8_t numActComb = 0u;     // 198
            uint8_t disconnected = 0u;   // 199
            std::array<uint8_t, 16> actData{};    // 200
            std::array<uint8_t, 16> combData{};   // 216
            std::array<uint8_t, 8> modeTable{};   // 232
            std::array<uint8_t, 4> buttonInfo{};  // 240
            std::array<uint8_t, 4> buttonMask{};  // 244
            std::array<uint8_t, 12> modeParam{};  // 248
            uint16_t valC6 = 0u;                  // 262
            std::array<uint8_t, 32> inbuffer{};   // 264
            std::array<uint8_t, 32> outbuffer{};  // 296
            std::array<uint8_t, 32> buttonStatus{}; // 328
            uint16_t buttonDataReady = 0u;        // 360
            uint8_t mainMode = 0u;                // 362
            uint8_t lock = 0u;                    // 363
            std::array<uint8_t, 8> actDirect{};   // 364
            uint16_t actDirectSize = 0u;          // 372
            std::array<uint8_t, 6> actAlign{};    // 374
            uint16_t state = 0u;                  // 380
            uint16_t reqState = 0u;               // 382
            uint16_t padA = 0u;                   // explicit padding: state files copy a Slot's bytes (no uninitialised padding)
            uint32_t frame = 0u;                  // 384
            uint32_t padArea = 0u;                // 388
            uint32_t findPadRetries = 0u;         // 392
            uint16_t currentTask = TaskNone;      // 432
            uint16_t runTask = TaskNone;          // 434
            uint32_t stat70bit = 0u;              // 440
            std::array<uint8_t, 128> eeFrame{};   // 0: ee_pdata, what the DMA sends
            uint32_t commandSize = 0u;            // the prepared command (inbuffer), 0: none on the wire
            VirtualDualShock2 device{};           // On: the pad itself; shadow: a copy fed the polls' input
            uint8_t reportedMode = 0u;            // On: "[SIO2] pad N mode" lines, as the SIO2 logs them
            uint8_t smallMotor = 0u;              // On: vibration last sent to the host
            uint8_t largeMotor = 0u;
            uint8_t padB = 0u;                    // explicit padding (tail)
        };
        static_assert(sizeof(Slot) == 376u && std::has_unique_object_representations_v<Slot>, "Slot is copied into state files byte for byte: no padding");

        // multitap_manager 0x310: per port (0-1 controllers, 2-3 memory cards) whether the EE opened it, whether a
        // multitap answers and how many slots; the connection buffer it sends to the EE after each update.
        struct Multitap
        {
            bool synced = false;
            std::array<uint8_t, 3> pad{};         // explicit padding (state files copy these bytes)
            uint32_t counter = 0u;                // +0x1a88
            std::array<uint32_t, 4> open{};       // +0x1ac0
            std::array<uint32_t, 4> connected{};  // +0x1ad0
            std::array<uint32_t, 4> slots{};      // +0x1ae0
            uint32_t eeBuffer = 0u;               // +0x1d84
            std::array<uint8_t, 128> buffer{};    // +0x1d90
            std::array<uint8_t, 128> server{};    // RPC server buffer (+0x1e70)
        };
        static_assert(std::has_unique_object_representations_v<Multitap>, "Multitap is copied into state files byte for byte: no padding");

        struct Module
        {
            uint32_t base = 0u;
            uint32_t size = 0u;
            bool started = false;
        };

        // Expected output of the shadow model, compared with the module's when it arrives.
        struct Expected
        {
            bool valid = false;
            std::array<uint8_t, 128> bytes{};
        };

        Slot &slot(uint32_t port, uint32_t slot) noexcept { return m_slots[port * kSlotsPerPort + slot]; }
        [[nodiscard]] static uint32_t portOf(size_t index) noexcept { return static_cast<uint32_t>(index / kSlotsPerPort); }
        [[nodiscard]] static uint32_t slotOf(size_t index) noexcept { return static_cast<uint32_t>(index % kSlotsPerPort); }
        [[nodiscard]] bool multitapPresent(uint32_t port) const noexcept;
        [[nodiscard]] bool slotReachable(uint32_t port, uint32_t slot) const noexcept;

        // padman's main loop, one iteration per vblank: responses to the commands prepared last time, the DMA, then
        // the next commands (padman: transfers after VblankStart, response phase, DmaSendEE, loop top).
        void iterate();
        void followPadman(bool atFrame);
        void respond();
        void sendFrames();
        void setup();
        void prepare(size_t index);
        void afterResponse(size_t index, bool ok, const std::array<uint8_t, 32> &out);
        void runQueryPrologue(Slot &s);
        void finishTask(Slot &s);

        // padman's command builders and SIO2 transfer, one per vblank and slot.
        void commandReadData(Slot &s);
        void commandSupported(Slot &s);
        void commandEnterConfig(Slot &s, uint8_t id);
        void commandConfig(Slot &s, uint8_t opcode, std::span<const uint8_t> arguments, uint8_t fill);
        [[nodiscard]] bool transfer(size_t index, std::array<uint8_t, 32> &out);
        [[nodiscard]] static bool supportedId(uint8_t id) noexcept;
        [[nodiscard]] static uint32_t pollSize(uint8_t id) noexcept;

        void buildFrame(Slot &s);
        [[nodiscard]] uint32_t buttonData(Slot &s);

        // RPCs (padman's functions; results as its server stores them).
        void padCommand(std::array<uint8_t, 128> &buffer);
        void mtapCommand(uint32_t function, std::array<uint8_t, 128> &buffer);
        void openSlot(uint32_t port, uint32_t slotIndex, uint32_t padArea);
        [[nodiscard]] uint32_t setActDirect(Slot &s, std::span<uint8_t> act);
        [[nodiscard]] uint32_t padStateAddress(size_t index) const noexcept;
        void takeActRecord(size_t index);
        [[nodiscard]] uint32_t closeSlot(uint32_t port, uint32_t slotIndex);
        void mtapUpdate();
        [[nodiscard]] uint32_t mtapCheck(uint32_t port) const noexcept;

        // Adoption of the modules' state from IOP RAM (shadow start, takeover).
        [[nodiscard]] bool adopt(bool requireSettled);
        [[nodiscard]] bool adoptSlot(size_t index, uint32_t padState, bool requireSettled);
        void adoptMultitap();

        void writeEe(uint32_t address, std::span<const uint8_t> bytes);
        // false (and a "mismatch" line for the first ten) when the HLE's bytes differ from the module's.
        bool compare(const char *what, uint32_t port, uint32_t slotIndex, std::span<const uint8_t> hle,
                     std::span<const uint8_t> module, uint32_t frame);
        void report(bool force);
        void log(LogLevel level, const std::string &message) const;

        IopHost &m_host;
        IopMemory &m_memory;
        Mode m_mode = Mode::Off;
        bool m_active = false;       // On: the HLE serves the pads (after a takeover or a boot without the modules)
        bool m_initialized = false;  // padman's INIT: its main loop runs every vblank
        uint32_t m_counter = 0u;     // padman's main loop counter (+0x8304): multitap update every 3rd iteration
        uint64_t m_lastEdge = 0u;    // vblank start edges serviced
        bool m_pendingTakeover = false;
        bool m_pendingAdopt = false;
        std::array<Slot, kPorts * kSlotsPerPort> m_slots{};
        std::array<uint8_t, 128> m_padServer{};     // padman's RPC buffers
        std::array<uint8_t, 128> m_padExtServer{};
        Multitap m_mtap{};
        uint32_t m_debugLevel = 0u;      // padman +0x8ff8 (RPC 0x14)
        uint32_t m_interruptMode = 0u;   // padman +0x929c (RPC 0x18): frames announced by SIF command 0x80000019
        Module m_padman{};
        Module m_multitap{};
        std::array<Retire, 2> m_retire{};
        DeviceSource m_deviceSource = nullptr;
        void *m_deviceContext = nullptr;

        // Shadow bookkeeping.
        std::array<Expected, kPorts * kSlotsPerPort * 2u> m_expectedFrames{};  // per slot and buffer half
        Expected m_expectedMtap{};
        std::array<uint8_t, 128> m_expectedReply{};
        bool m_expectedReplyValid = false;
        uint32_t m_expectedReplySid = 0u;
        uint64_t m_checkedFrames = 0u;
        uint64_t m_checkedBuffers = 0u;
        uint64_t m_checkedReplies = 0u;
        uint64_t m_differences = 0u;
        uint32_t m_loggedDifferences = 0u;
        uint64_t m_nextReportEdge = 0u;
    };
}
