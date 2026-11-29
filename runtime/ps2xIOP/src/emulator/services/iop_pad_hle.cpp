#include "iop_pad_hle.h"

#include "../core/iop_memory.h"
#include "../iop_emulator_const.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <string>

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kPadSid = 0x80000100u;
        constexpr uint32_t kPadExtSid = 0x80000101u;
        constexpr uint32_t kMtapSid = 0x80000900u;

        // padman 0x422 (IRXARC.BIN): module-relative addresses of its data.
        constexpr std::string_view kPadmanName = "padman";
        constexpr uint32_t kPadmanSize = 0x9F00u;
        constexpr uint32_t kPadmanVersion = 0x8FF4u;    // u16 0x422 (RPC 18)
        constexpr uint32_t kPadmanRpcTable = 0x8230u;   // command 1's case: base + 0x7910
        constexpr uint32_t kPadmanStates = 0x8440u;     // padState[2][4], 0x1C4 bytes each
        constexpr uint32_t kPadmanStateSize = 0x1C4u;
        constexpr uint32_t kPadmanPortStride = 0x710u;
        constexpr uint32_t kPadmanOpenSlots = 0x9260u;  // u32[2]
        constexpr uint32_t kPadmanCounter = 0x8304u;    // main loop iterations
        constexpr uint32_t kPadmanInitFlag = 0x9288u;
        constexpr uint32_t kPadmanDebug = 0x8FF8u;
        constexpr uint32_t kPadmanInterruptMode = 0x929Cu;
        constexpr uint32_t kPadmanServer = 0x9DA0u;     // RPC buffers (sid 0x80000100, 0x80000101)
        constexpr uint32_t kPadmanExtServer = 0x9E80u;

        // multitap_manager 0x310.
        constexpr std::string_view kMtapName = "multitap_manager";
        constexpr uint32_t kMtapSize = 0x1F00u;
        constexpr uint32_t kMtapVersion = 0x1A84u;      // u16 0x310 (RPC 5)
        constexpr uint32_t kMtapRpcTable = 0x1A20u;     // function 1's case: base + 0x1390
        constexpr uint32_t kMtapCounter = 0x1A88u;
        constexpr uint32_t kMtapOpen = 0x1AC0u;
        constexpr uint32_t kMtapConnected = 0x1AD0u;
        constexpr uint32_t kMtapSlots = 0x1AE0u;
        constexpr uint32_t kMtapEeBuffer = 0x1D84u;
        constexpr uint32_t kMtapBuffer = 0x1D90u;
        constexpr uint32_t kMtapServer = 0x1E70u;

        std::string hex(uint32_t value)
        {
            char text[16];
            std::snprintf(text, sizeof text, "%x", value);
            return text;
        }

        constexpr uint8_t kIdConfig = 0xF3u;
        constexpr uint16_t kStateDisconnected = 0u;
        constexpr uint16_t kStateFindCtp1 = 2u;
        constexpr uint16_t kStateExecCmd = 5u;
        constexpr uint16_t kStateStable = 6u;
        constexpr uint16_t kStateError = 7u;
        constexpr uint16_t kReqComplete = 0u;
        constexpr uint16_t kReqFailed = 1u;
        constexpr uint16_t kReqBusy = 2u;
        constexpr uint8_t kModeConfigQuery = 1u;
        constexpr uint8_t kModeConfigReady = 2u;
        constexpr uint32_t kUnreachableError = 10u; // pdGetError of a multitap slot without a multitap
        constexpr uint64_t kReportEdges = 1200u;    // a shadow summary every 20 s
        constexpr uint32_t kLoggedDifferences = 10u;

        uint32_t get32(std::span<const uint8_t> bytes, size_t offset)
        {
            uint32_t value = 0u;
            std::memcpy(&value, bytes.data() + offset, sizeof(value));
            return value;
        }

        void put32(std::span<uint8_t> bytes, size_t offset, uint32_t value)
        {
            std::memcpy(bytes.data() + offset, &value, sizeof(value));
        }

        void put16(std::span<uint8_t> bytes, size_t offset, uint16_t value)
        {
            std::memcpy(bytes.data() + offset, &value, sizeof(value));
        }

        IopPadHle::Mode modeFromEnvironment()
        {
            // On by default since it passed in the game (finding 015, 2026-11-02); 0 runs the modules instead.
            const char *value = std::getenv("PS2X_IOP_HLE_PAD");
            if (!value || !*value)
                return IopPadHle::Mode::On;
            if (std::strcmp(value, "0") == 0)
                return IopPadHle::Mode::Off;
            if (std::strcmp(value, "shadow") == 0 || std::strcmp(value, "2") == 0)
                return IopPadHle::Mode::Shadow;
            return IopPadHle::Mode::On;
        }

        // PS2X_MULTITAP as the SIO2 reads it: 1 = controller port 1, 2 = port 2, 12 = both.
        uint32_t multitapPortsFromEnvironment()
        {
            const char *multitap = std::getenv("PS2X_MULTITAP");
            const std::string ports = multitap ? multitap : "0";
            return (ports.find('1') != std::string::npos ? 1u : 0u) | (ports.find('2') != std::string::npos ? 2u : 0u);
        }

        const char *frameField(size_t offset)
        {
            if (offset < 0x20u)
                return "data";
            if (offset < 0x28u)
                return "actDirect";
            if (offset < 0x2Eu)
                return "actAlign";
            if (offset < 0x30u)
                return "actAlign/state";
            if (offset < 0x40u)
                return "actData";
            if (offset < 0x50u)
                return "combData";
            if (offset < 0x58u)
                return "modeTable";
            static constexpr const char *kTail[] = {
                "frame", "frame", "frame", "frame", "findPadRetries", "findPadRetries", "findPadRetries", "findPadRetries",
                "length", "length", "length", "length", "modeConfig", "modeCurId", "model", "buttonDataReady",
                "numModes", "modeCurOffs", "numActuators", "numActComb", "valC6", "mode", "lock", "actDirectSize",
                "state", "reqState", "currentTask", "runTask", "stat70bit"};
            if (offset < 0x75u)
                return kTail[offset - 0x58u];
            if (offset < 0x79u)
                return "buttonInfo";
            if (offset < 0x7Du)
                return "buttonMask";
            return "tail";
        }
    }

    IopPadHle::IopPadHle(IopHost &host, IopMemory &memory) noexcept
        : m_host(host), m_memory(memory)
    {
    }

    void IopPadHle::reset()
    {
        m_mode = modeFromEnvironment();
        m_active = false;
        m_initialized = false;
        m_counter = 0u;
        m_lastEdge = 0u;
        m_pendingTakeover = false;
        m_pendingAdopt = false;
        m_slots = {};
        m_padServer = {};
        m_padExtServer = {};
        m_mtap = {};
        m_mtap.slots.fill(1u);
        m_debugLevel = 0u;
        m_interruptMode = 0u;
        m_padman = {};
        m_multitap = {};
        m_retire = {};
        m_expectedFrames = {};
        m_expectedMtap = {};
        m_expectedReplyValid = false;
        m_checkedFrames = m_checkedBuffers = m_checkedReplies = m_differences = 0u;
        m_loggedDifferences = 0u;
        m_nextReportEdge = 0u;
        for (Slot &s : m_slots)
            s.synced = true; // a boot: the model starts with the module
        m_mtap.synced = true;
    }

    void IopPadHle::log(LogLevel level, const std::string &message) const
    {
        m_host.log(level, message);
    }

    bool IopPadHle::multitapPresent(uint32_t port) const noexcept
    {
        static const uint32_t ports = multitapPortsFromEnvironment();
        return (ports & (1u << (port & 1u))) != 0u;
    }

    bool IopPadHle::slotReachable(uint32_t port, uint32_t slotIndex) const noexcept
    {
        return slotIndex == 0u || multitapPresent(port);
    }

    // ---- modules ----------------------------------------------------------------------------------------------------

    bool IopPadHle::replacesModule(std::string_view name, uint32_t base, uint32_t size) const
    {
        if (m_mode != Mode::On)
            return false;
        if (name == kPadmanName && size == kPadmanSize)
        {
            const uint32_t version = m_memory.read16(base + kPadmanVersion);
            const uint32_t table = m_memory.read32(base + kPadmanRpcTable);
            // The version word is written by padman's start (module bss), so it is 0 in a module not yet started:
            // the relocated RPC table pointer identifies the image, the version only when it is there.
            const bool ok = (version == 0x422u || version == 0u) && table == base + 0x7910u;
            if (!ok)
                log(LogLevel::Warning, "[pad-hle] padman at 0x" + hex(base) + " is not the expected 0x422 (version 0x" + hex(version) +
                                           ", rpc table 0x" + hex(table) + "): the module runs");
            return ok;
        }
        if (name == kMtapName && size == kMtapSize)
        {
            const uint32_t version = m_memory.read16(base + kMtapVersion);
            const uint32_t table = m_memory.read32(base + kMtapRpcTable + 4u);
            const bool ok = version == 0x310u && table == base + 0x1390u;
            if (!ok)
                log(LogLevel::Warning, "[pad-hle] multitap_manager at 0x" + hex(base) + " is not the expected 0x310 (version 0x" + hex(version) +
                                           ", rpc table 0x" + hex(table) + "): the module runs");
            return ok;
        }
        return false;
    }

    void IopPadHle::noteModule(std::string_view name, uint32_t base, uint32_t size, bool started)
    {
        Module *module = name == kPadmanName && size == kPadmanSize ? &m_padman
                         : name == kMtapName && size == kMtapSize   ? &m_multitap
                                                                    : nullptr;
        if (!module)
            return;
        *module = Module{base, size, started};
        if (m_mode == Mode::On && !started && module == &m_padman)
        {
            m_active = true;
            log(LogLevel::Info, "[pad-hle] padman 0x422 and multitap_manager 0x310 served by the HLE (PS2X_IOP_HLE_PAD=0 runs them)");
        }
        if (m_mode == Mode::Shadow && module == &m_padman)
            log(LogLevel::Info, "[pad-hle] shadow: padman's frames, multitap_manager's buffer and their RPC replies are checked");
    }

    void IopPadHle::afterLoad(bool hadSection, uint64_t currentCycle)
    {
        if (!hadSection)
            m_lastEdge = currentCycle / kVblankPeriodCycles;
        m_expectedFrames = {};
        m_expectedMtap = {};
        m_expectedReplyValid = false;
        if (hadSection && m_active)
        {
            // Saved with the HLE serving the pads: the modules never ran in this state, so the HLE has to go on,
            // whatever PS2X_IOP_HLE_PAD says now.
            if (m_mode != Mode::On)
                log(LogLevel::Warning, "[pad-hle] this state was saved with the pad HLE on: the HLE keeps serving the pads");
            m_mode = Mode::On;
            m_padman.started = m_multitap.started = false;
            return;
        }
        m_active = false;
        if (m_padman.base == 0u)
            return;
        m_padman.started = m_multitap.started = true;
        for (Slot &s : m_slots)
            s.synced = false;
        m_mtap.synced = false;
        if (m_mode == Mode::On)
        {
            m_pendingTakeover = true;
            log(LogLevel::Info, "[pad-hle] state with padman running: the HLE takes over at its next frame");
        }
        else if (m_mode == Mode::Shadow)
            m_pendingAdopt = true;
    }

    std::array<IopPadHle::Retire, 2> IopPadHle::takeRetire() noexcept
    {
        std::array<Retire, 2> retire = m_retire;
        m_retire = {};
        return retire;
    }

    // ---- adoption -------------------------------------------------------------------------------------------------

    bool IopPadHle::adoptSlot(size_t index, uint32_t padState, bool requireSettled)
    {
        Slot &s = m_slots[index];
        const auto r8 = [&](uint32_t offset) { return m_memory.read8(padState + offset); };
        const auto r16 = [&](uint32_t offset) { return m_memory.read16(padState + offset); };
        const auto r32 = [&](uint32_t offset) { return m_memory.read32(padState + offset); };
        const uint16_t currentTask = r16(432u);
        const uint16_t runTask = r16(434u);
        const uint16_t state = r16(380u);
        // Settled: the update thread at its loop top (not after errors: their sum is the thread's own), or the query
        // thread polling a slot without a pad. Anything else is in the middle of a task.
        const bool update = currentTask == TaskUpdate && state != kStateError;
        const bool searching = currentTask == TaskQuery && state == kStateDisconnected;
        if (requireSettled && (runTask != TaskNone || (!update && !searching)))
            return false;
        Slot adopted{};
        adopted.open = true;
        adopted.synced = true;
        adopted.step = update ? StepUpdateRead : StepQuerySupported;
        adopted.queryId = 0xFFu;
        adopted.modeConfig = r8(192u);
        adopted.modeCurId = r8(193u);
        adopted.model = r8(194u);
        adopted.numModes = r8(195u);
        adopted.modeCurOffs = r8(196u);
        adopted.numActuators = r8(197u);
        adopted.numActComb = r8(198u);
        adopted.disconnected = r8(199u);
        (void)m_memory.readRam(padState + 200u, adopted.actData.data(), adopted.actData.size());
        (void)m_memory.readRam(padState + 216u, adopted.combData.data(), adopted.combData.size());
        (void)m_memory.readRam(padState + 232u, adopted.modeTable.data(), adopted.modeTable.size());
        (void)m_memory.readRam(padState + 240u, adopted.buttonInfo.data(), adopted.buttonInfo.size());
        (void)m_memory.readRam(padState + 244u, adopted.buttonMask.data(), adopted.buttonMask.size());
        (void)m_memory.readRam(padState + 248u, adopted.modeParam.data(), adopted.modeParam.size());
        adopted.valC6 = r16(262u);
        (void)m_memory.readRam(padState + 264u, adopted.inbuffer.data(), adopted.inbuffer.size());
        (void)m_memory.readRam(padState + 296u, adopted.outbuffer.data(), adopted.outbuffer.size());
        (void)m_memory.readRam(padState + 328u, adopted.buttonStatus.data(), adopted.buttonStatus.size());
        adopted.buttonDataReady = r16(360u);
        adopted.mainMode = r8(362u);
        adopted.lock = r8(363u);
        (void)m_memory.readRam(padState + 364u, adopted.actDirect.data(), adopted.actDirect.size());
        adopted.actDirectSize = r16(372u);
        (void)m_memory.readRam(padState + 374u, adopted.actAlign.data(), adopted.actAlign.size());
        adopted.state = state;
        adopted.reqState = r16(382u);
        adopted.frame = r32(384u);
        adopted.padArea = r32(388u);
        adopted.findPadRetries = r32(392u);
        adopted.currentTask = currentTask;
        adopted.runTask = runTask;
        adopted.stat70bit = r32(440u);
        (void)m_memory.readRam(padState, adopted.eeFrame.data(), adopted.eeFrame.size());
        if (m_deviceSource)
        {
            const DeviceView view = m_deviceSource(m_deviceContext, portOf(index), slotOf(index));
            if (view.device)
                adopted.device = *view.device;
        }
        adopted.reportedMode = adopted.device.modeId();
        adopted.smallMotor = adopted.device.smallMotor();
        adopted.largeMotor = adopted.device.largeMotor();
        s = adopted;
        return true;
    }

    void IopPadHle::adoptMultitap()
    {
        const uint32_t base = m_multitap.base;
        if (base == 0u)
            return;
        m_mtap.counter = m_memory.read32(base + kMtapCounter);
        for (uint32_t p = 0u; p < 4u; ++p)
        {
            m_mtap.open[p] = m_memory.read32(base + kMtapOpen + 4u * p);
            m_mtap.connected[p] = m_memory.read32(base + kMtapConnected + 4u * p);
            m_mtap.slots[p] = m_memory.read32(base + kMtapSlots + 4u * p);
        }
        m_mtap.eeBuffer = m_memory.read32(base + kMtapEeBuffer);
        (void)m_memory.readRam(base + kMtapBuffer, m_mtap.buffer.data(), m_mtap.buffer.size());
        (void)m_memory.readRam(base + kMtapServer, m_mtap.server.data(), m_mtap.server.size());
        m_mtap.synced = true;
    }

    bool IopPadHle::adopt(bool requireSettled)
    {
        const uint32_t base = m_padman.base;
        if (base == 0u)
            return false;
        std::array<Slot, kPorts * kSlotsPerPort> before = m_slots;
        for (size_t i = 0; i < m_slots.size(); ++i)
        {
            const uint32_t port = portOf(i);
            const uint32_t slotIndex = slotOf(i);
            const bool open = ((m_memory.read32(base + kPadmanOpenSlots + 4u * port) >> slotIndex) & 1u) != 0u;
            if (!open)
            {
                m_slots[i] = Slot{};
                m_slots[i].synced = true;
                continue;
            }
            const uint32_t padState = base + kPadmanStates + port * kPadmanPortStride + slotIndex * kPadmanStateSize;
            if (!adoptSlot(i, padState, requireSettled))
            {
                m_slots = before;
                return false;
            }
            // Adopted at padman's DMA: the batch's other frames are already built (its ee_pdata), they are this
            // iteration's and not the model's to predict.
            const uint32_t frame = get32(m_slots[i].eeFrame, 0x58u);
            m_expectedFrames[i * 2u + (frame & 1u)] = Expected{true, m_slots[i].eeFrame};
        }
        m_initialized = m_memory.read32(base + kPadmanInitFlag) == 1u;
        m_counter = m_memory.read32(base + kPadmanCounter);
        m_debugLevel = m_memory.read32(base + kPadmanDebug);
        m_interruptMode = m_memory.read32(base + kPadmanInterruptMode);
        (void)m_memory.readRam(base + kPadmanServer, m_padServer.data(), m_padServer.size());
        (void)m_memory.readRam(base + kPadmanExtServer, m_padExtServer.data(), m_padExtServer.size());
        adoptMultitap();
        return true;
    }

    // ---- RPC ------------------------------------------------------------------------------------------------------

    bool IopPadHle::servesSid(uint32_t sid) const noexcept
    {
        return m_mode == Mode::On && m_active && (sid == kPadSid || sid == kPadExtSid || sid == kMtapSid);
    }

    RpcResult IopPadHle::handleRpc(const RpcRequest &request)
    {
        std::array<uint8_t, 128> &server = request.sid == kMtapSid  ? m_mtap.server
                                           : request.sid == kPadSid ? m_padServer
                                                                    : m_padExtServer;
        const uint32_t sendSize = std::min<uint32_t>(request.send.size, static_cast<uint32_t>(server.size()));
        if (sendSize != 0u)
            (void)m_host.readGuest(request.send.address, server.data(), sendSize);
        if (request.sid == kPadSid)
            padCommand(server);
        else if (request.sid == kMtapSid)
            mtapCommand(request.function, server);
        if (request.receive.address != 0u && request.receive.size != 0u)
        {
            const uint32_t copySize = std::min<uint32_t>(request.receive.size, static_cast<uint32_t>(server.size()));
            (void)m_host.writeGuest(request.receive.address, server.data(), copySize);
            if (copySize < request.receive.size)
                (void)m_host.zeroGuest(request.receive.address + copySize, request.receive.size - copySize);
        }
        RpcResult result{};
        result.handled = true;
        result.resultAddress = request.receive.address;
        result.serverDispatchPolicy = ServerDispatchPolicy::Suppress;
        result.signalNowaitCompletion = true;
        result.signalCompletion = true;
        return result;
    }

    void IopPadHle::observeRpcRequest(const RpcRequest &request)
    {
        if (m_mode != Mode::Shadow || (request.sid != kPadSid && request.sid != kPadExtSid && request.sid != kMtapSid))
            return;
        m_expectedReplyValid = false;
        if (m_pendingAdopt)
            return;
        std::array<uint8_t, 128> &server = request.sid == kMtapSid  ? m_mtap.server
                                           : request.sid == kPadSid ? m_padServer
                                                                    : m_padExtServer;
        const uint32_t sendSize = std::min<uint32_t>(request.send.size, static_cast<uint32_t>(server.size()));
        if (sendSize != 0u)
            (void)m_host.readGuest(request.send.address, server.data(), sendSize);
        if (request.sid == kPadSid)
            padCommand(server);
        else if (request.sid == kMtapSid)
            mtapCommand(request.function, server);
        m_expectedReply = server;
        m_expectedReplySid = request.sid;
        m_expectedReplyValid = true;
    }

    void IopPadHle::observeRpcReply(uint32_t sid, std::span<const uint8_t> reply)
    {
        if (m_mode != Mode::Shadow || !m_expectedReplyValid || sid != m_expectedReplySid)
            return;
        m_expectedReplyValid = false;
        const size_t size = std::min(reply.size(), m_expectedReply.size());
        ++m_checkedReplies;
        const uint32_t command = get32(m_expectedReply, 0u);
        compare(sid == kMtapSid ? "multitap RPC reply" : "pad RPC reply", command, 0u,
                std::span<const uint8_t>(m_expectedReply.data(), size), reply.first(size), 0u);
    }

    void IopPadHle::padCommand(std::array<uint8_t, 128> &buffer)
    {
        const auto word = [&](size_t index) { return get32(buffer, index * 4u); };
        const auto set = [&](size_t index, uint32_t value) { put32(buffer, index * 4u, value); };
        const uint32_t command = word(0u);
        const uint32_t port = word(1u);
        const uint32_t slotIndex = word(2u);
        const bool valid = port < kPorts && slotIndex < kSlotsPerPort;
        Slot *s = valid ? &slot(port, slotIndex) : nullptr;
        const bool update = s && s->currentTask == TaskUpdate;
        const bool ready = update && s->modeConfig >= kModeConfigReady;
        switch (command)
        {
        case 1: // OPEN(port, slot, pad area) -> [3]; [5] = the padState's +0x80 (interrupt-mode actuator records)
        {
            if (!valid)
            {
                set(3u, 0u);
                break;
            }
            set(5u, m_padman.base + kPadmanStates + port * kPadmanPortStride + slotIndex * kPadmanStateSize + 0x80u);
            if (s->open)
            {
                set(3u, 0u);
                break;
            }
            openSlot(port, slotIndex, word(4u));
            set(3u, 1u);
            break;
        }
        case 3: // INFO_ACT(port, slot, act, val) -> [5]
        {
            uint32_t result = 0u;
            if (update)
            {
                const int32_t act = static_cast<int32_t>(word(3u));
                const uint32_t val = word(4u);
                if (s->modeConfig < kModeConfigReady)
                    result = 0xFFFFFFFFu;
                else if (act == -1)
                    result = s->numActuators;
                else if (act >= 0 && act < s->numActuators && val >= 1u && val <= 4u)
                    result = s->actData[static_cast<size_t>(act) * 4u + val - 1u];
                else
                    result = 0xFFFFFFFFu;
            }
            set(5u, result);
            break;
        }
        case 4: // INFO_COMB(port, slot, list, offset) -> [5]
        {
            uint32_t result = 0u;
            if (update)
            {
                const int32_t list = static_cast<int32_t>(word(3u));
                const int32_t offset = static_cast<int32_t>(word(4u));
                if (s->modeConfig < kModeConfigReady)
                    result = 0xFFFFFFFFu;
                else if (list == -1)
                    result = s->numActComb;
                else if (list >= 0 && list < s->numActComb && offset >= -1 && offset <= 2)
                    result = s->combData[static_cast<size_t>(list) * 4u + static_cast<size_t>(offset + 1)];
                else
                    result = 0xFFFFFFFFu;
            }
            set(5u, result);
            break;
        }
        case 5: // INFO_MODE(port, slot, term, offset) -> [5]
        {
            uint32_t result = 0u;
            if (update && s->reqState != kReqBusy)
            {
                const uint32_t term = word(3u);
                const uint32_t offset = word(4u);
                const auto mode = [&](uint32_t index)
                { return static_cast<uint32_t>(s->modeTable[index * 2u] | (s->modeTable[index * 2u + 1u] << 8u)); };
                switch (term)
                {
                case 1:
                    result = s->modeCurId != kIdConfig ? (kIdConfig >> 4u) : 0u;
                    break;
                case 2:
                    result = s->modeConfig == kModeConfigQuery ? 0u : mode(s->modeCurOffs & 3u);
                    break;
                case 3:
                    result = s->modeConfig == kModeConfigQuery ? 0u : s->modeCurOffs;
                    break;
                case 4:
                    if (s->modeConfig == kModeConfigQuery)
                        result = 0u;
                    else if (offset == 0xFFFFFFFFu)
                        result = s->numModes;
                    else
                        result = offset < s->numModes ? mode(offset) : 0u;
                    break;
                default:
                    result = 0xFFFFFFFFu;
                    break;
                }
            }
            set(5u, result);
            break;
        }
        case 6: // SET_MMODE(port, slot, mode, lock) -> [5]
        {
            uint32_t result = 0u;
            if (ready && word(3u) < s->numModes && s->reqState != kReqBusy)
            {
                s->mainMode = static_cast<uint8_t>(word(3u));
                s->lock = static_cast<uint8_t>(word(4u));
                s->runTask = TaskMainMode;
                s->reqState = kReqBusy;
                result = 1u;
            }
            set(5u, result);
            break;
        }
        case 7: // SET_ACTDIR(port, slot, 6 bytes at [3]) -> [5]; the power check may clear bytes of the buffer
            set(5u, s ? setActDirect(*s, std::span<uint8_t>(buffer.data() + 12u, 6u)) : 0u);
            break;
        case 8: // SET_ACTALIGN(port, slot, 6 bytes at [3]) -> [5]
        {
            uint32_t result = 0u;
            if (ready && s->reqState != kReqBusy)
            {
                std::copy_n(buffer.begin() + 12, 6, s->actAlign.begin());
                s->reqState = kReqBusy;
                s->runTask = TaskActAlign;
                result = 1u;
            }
            set(5u, result);
            break;
        }
        case 9: // GET_BTNMASK(port, slot) -> [3]
            set(3u, ready && s->model >= 2u ? get32(s->buttonMask, 0u) : 0u);
            break;
        case 10: // SET_BTNINFO(port, slot, info) -> [4]
        {
            uint32_t result = 0u;
            if (ready && s->model >= 2u && s->reqState != kReqBusy)
            {
                put32(s->buttonInfo, 0u, (word(3u) << 6u) | 0x3Fu);
                std::fill_n(s->modeParam.begin(), 11, uint8_t{2u});
                s->reqState = kReqBusy;
                s->runTask = TaskButtonInfo;
                result = 1u;
            }
            set(4u, result);
            break;
        }
        case 11: // SET_VREF(port, slot, 12 bytes at [3]) -> [7]
        {
            uint32_t result = 0u;
            if (ready && s->model >= 2u && s->reqState != kReqBusy)
            {
                std::copy_n(buffer.begin() + 12, 12, s->modeParam.begin());
                s->runTask = TaskVref;
                s->reqState = kReqBusy;
                result = 1u;
            }
            set(7u, result);
            break;
        }
        case 12: // GET_PORTMAX -> [3]
            set(3u, kPorts);
            break;
        case 13: // GET_SLOTMAX(port) -> [3]: the multitap's slot count (sio2man asks multitap_manager)
            set(3u, port < 2u ? m_mtap.slots[port] : 1u);
            break;
        case 14: // CLOSE(port, slot, wait) -> [3]
            set(3u, valid ? closeSlot(port, slotIndex) : 0u);
            break;
        case 15: // END -> [3]
            for (size_t i = 0; i < m_slots.size(); ++i)
                if (m_slots[i].open)
                    (void)closeSlot(portOf(i), slotOf(i));
            m_initialized = false;
            set(3u, 1u);
            break;
        case 16: // INIT -> [3]: the main loop starts (its first loop top runs at once)
            if (m_initialized)
                for (size_t i = 0; i < m_slots.size(); ++i)
                    if (m_slots[i].open)
                        (void)closeSlot(portOf(i), slotOf(i));
            m_initialized = true;
            m_debugLevel = 1u;
            ++m_counter;
            if (m_counter % 3u == 0u)
                mtapUpdate();
            set(3u, 1u);
            break;
        case 18: // GET_MODVER -> [3]
            set(3u, 0x422u);
            break;
        case 19:
            break;
        case 20: // debug output level -> [2]
            m_debugLevel = port;
            set(2u, 1u);
            break;
        case 24: // interrupt mode (frames announced to the EE by SIF command 0x80000019) -> [2]
            if (port != 0u && m_interruptMode == 0u)
                log(LogLevel::Warning, "[pad-hle] the game asked for padman's interrupt mode: unhandled, frames go by plain DMA");
            m_interruptMode = port;
            set(2u, 1u);
            break;
        default:
            break;
        }
    }

    // padSetActDirect (0x447C): motor values for the next polls, when the update task runs. Over 60 units of
    // current (actData[3] of each motor running) a motor is left off (CheckAirDirectTotal), in the caller's bytes.
    uint32_t IopPadHle::setActDirect(Slot &s, std::span<uint8_t> act)
    {
        if (s.currentTask != TaskUpdate)
            return 0u;
        uint32_t total = 0u;
        if (s.open && s.modeCurId != 0u)
        {
            for (uint32_t i = 0u; i < s.actDirectSize && i < 6u; ++i)
                if (s.actAlign[i] != 0xFFu && s.actDirect[i] != 0u)
                    total += s.actData[(s.actAlign[i] & 3u) * 4u + 3u];
        }
        for (uint32_t i = 0u; i < 6u; ++i)
        {
            const uint32_t a = s.actAlign[i];
            if (a == 0xFFu || a >= 6u || act[a] == 0u)
                continue;
            total += s.actData[(a & 3u) * 4u + 3u];
            if (total >= 0x3Du)
                act[a] = 0u;
        }
        std::copy(act.begin(), act.end(), s.actDirect.begin());
        s.actDirectSize = 6u;
        return 1u;
    }

    uint32_t IopPadHle::padStateAddress(size_t index) const noexcept
    {
        return m_padman.base + kPadmanStates + portOf(index) * kPadmanPortStride + slotOf(index) * kPadmanStateSize;
    }

    // The update thread's loop top (padman 0x0): libpad's scePadSetActDirect writes a 32-byte record into the IOP at
    // the address OPEN returned (padState + 0x80, two records, the newer by its counter at +0; +4 set while it is
    // new; the motors at +12). On: the HLE takes it and clears +4, as padman does; shadow: padman clears it.
    void IopPadHle::takeActRecord(size_t index)
    {
        if (m_padman.base == 0u)
            return;
        const uint32_t records = padStateAddress(index) + 0x80u;
        const uint32_t record = records + (m_memory.read32(records) < m_memory.read32(records + 32u) ? 32u : 0u);
        if (m_memory.read32(record + 4u) == 0u)
            return;
        std::array<uint8_t, 6> act{};
        (void)m_memory.readRam(record + 12u, act.data(), act.size());
        (void)setActDirect(m_slots[index], act);
        if (m_mode == Mode::On && m_active)
        {
            (void)m_memory.writeRam(record + 12u, act.data(), act.size());
            m_memory.write32(record + 4u, 0u);
        }
    }

    void IopPadHle::openSlot(uint32_t port, uint32_t slotIndex, uint32_t padArea)
    {
        Slot &s = slot(port, slotIndex);
        s.open = true;
        s.synced = true;
        s.state = kStateExecCmd;
        s.modeCurId = 0u;
        s.reqState = kReqComplete;
        s.frame = 0u;
        s.padArea = padArea;
        s.buttonDataReady = 0u;
        s.actDirectSize = 0u;
        s.valC6 = 0u;
        s.runTask = TaskNone;
        s.disconnected = 1u;
        s.stat70bit = 0u;
        s.active = false;
        s.queryPrologue = false;
        s.updateErrors = 0u;
        // The update thread starts and waits for its first command.
        s.currentTask = TaskUpdate;
        s.step = StepUpdateRead;
    }

    uint32_t IopPadHle::closeSlot(uint32_t port, uint32_t slotIndex)
    {
        Slot &s = slot(port, slotIndex);
        if (!s.open || s.reqState == kReqBusy)
            return 0u;
        s.open = false;
        s.active = false;
        s.queryPrologue = false;
        s.currentTask = TaskNone;
        s.runTask = TaskNone;
        s.reqState = kReqComplete;
        s.step = StepIdle;
        return 1u;
    }

    void IopPadHle::mtapCommand(uint32_t function, std::array<uint8_t, 128> &buffer)
    {
        const auto word = [&](size_t index) { return get32(buffer, index * 4u); };
        const auto set = [&](size_t index, uint32_t value) { put32(buffer, index * 4u, value); };
        switch (function)
        {
        case 1: // PORT_OPEN(port) -> [1]
        {
            const uint32_t port = word(0u);
            if (port >= 4u)
            {
                set(1u, 0u);
                break;
            }
            m_mtap.open[port] = 1u;
            const uint32_t slots = mtapCheck(port);
            m_mtap.connected[port] = slots != 0u ? 1u : 0u;
            m_mtap.slots[port] = slots != 0u ? slots : 1u;
            set(1u, 1u);
            break;
        }
        case 2: // PORT_CLOSE(port) -> [1]
        {
            const uint32_t port = word(0u) & 3u;
            m_mtap.open[port] = 0u;
            m_mtap.connected[port] = 0u;
            set(1u, 1u);
            break;
        }
        case 3: // GET_CONNECTION(port) -> [1]
            set(1u, m_mtap.connected[word(0u) & 3u]);
            break;
        case 4: // thread priorities (9-123): accepted, the HLE has no threads
            set(2u, word(0u) - 9u < 0x73u && word(1u) - 9u < 0x73u ? 1u : 0u);
            break;
        case 5: // version -> [0]
            set(0u, 0x310u);
            break;
        case 6: // EE buffer for the connection state -> [0]
            m_mtap.eeBuffer = word(1u);
            set(0u, 1u);
            break;
        default:
            break;
        }
    }

    // A multitap on the port (0-1 controllers, 2-3 memory card ports of the same sockets): its slot count, 0 without.
    uint32_t IopPadHle::mtapCheck(uint32_t port) const noexcept
    {
        return multitapPresent(port & 1u) ? 4u : 0u;
    }

    // multitap_manager's thread, woken by padman's main loop every third iteration: refresh the open ports and send
    // the connection buffer to the EE.
    void IopPadHle::mtapUpdate()
    {
        for (uint32_t port = 0u; port < 4u; ++port)
        {
            if (m_mtap.open[port] != 1u)
                continue;
            const uint32_t slots = mtapCheck(port);
            m_mtap.connected[port] = slots != 0u ? 1u : 0u;
            m_mtap.slots[port] = slots != 0u ? slots : 1u;
        }
        if (m_mtap.eeBuffer == 0u)
            return;
        ++m_mtap.counter;
        put32(m_mtap.buffer, 0u, m_mtap.counter);
        put32(m_mtap.buffer, 4u, 1u);
        for (uint32_t port = 0u; port < 4u; ++port)
        {
            put32(m_mtap.buffer, 8u + 4u * port, m_mtap.open[port]);
            put32(m_mtap.buffer, 24u + 4u * port, m_mtap.connected[port]);
            put32(m_mtap.buffer, 40u + 4u * port, m_mtap.slots[port]);
        }
        if (m_mode == Mode::On && m_active)
            writeEe(m_mtap.eeBuffer, m_mtap.buffer);
        else if (m_mode == Mode::Shadow && m_mtap.synced)
        {
            m_expectedMtap.valid = true;
            m_expectedMtap.bytes = m_mtap.buffer;
        }
    }

    // ---- padman's main loop ---------------------------------------------------------------------------------------

    void IopPadHle::iterate()
    {
        if (!m_initialized)
            return;
        respond();
        sendFrames();
        setup();
    }

    // Transfers of the commands prepared in the last setup and what each task thread does with the answer, slot by
    // slot as padman's main loop hands them over (EF_PAD_TRANSFER_DONE, then it waits for EF_TASK_DONE).
    void IopPadHle::respond()
    {
        for (size_t i = 0; i < m_slots.size(); ++i)
        {
            Slot &s = m_slots[i];
            if (!s.open || !s.active)
                continue;
            // The main thread blocks on this slot: query threads started for earlier slots run their prologue now.
            for (size_t j = 0; j < i; ++j)
                if (m_slots[j].queryPrologue)
                    runQueryPrologue(m_slots[j]);
            std::array<uint8_t, 32> out{};
            const bool ok = transfer(i, out);
            afterResponse(i, ok, out);
        }
    }

    void IopPadHle::sendFrames()
    {
        for (size_t i = 0; i < m_slots.size(); ++i)
        {
            Slot &s = m_slots[i];
            if (!s.open)
                continue;
            const uint32_t frame = s.frame;
            buildFrame(s);
            const uint32_t half = frame & 1u;
            if (m_mode == Mode::On && m_active)
                writeEe(s.padArea + half * 0x80u, s.eeFrame);
            else if (m_mode == Mode::Shadow && s.synced)
            {
                Expected &expected = m_expectedFrames[i * 2u + half];
                expected.valid = true;
                expected.bytes = s.eeFrame;
            }
        }
    }

    // Top of padman's main loop and its per-slot pass: the multitap update every third iteration, the task asked for
    // by an RPC, then each task prepares its next command (EF_PAD_TRANSFER_START).
    void IopPadHle::setup()
    {
        ++m_counter;
        if (m_counter % 3u == 0u)
            mtapUpdate();
        for (Slot &s : m_slots)
            if (s.queryPrologue)
                runQueryPrologue(s);
        for (size_t i = 0; i < m_slots.size(); ++i)
        {
            Slot &s = m_slots[i];
            s.active = false;
            if (!s.open)
                continue;
            s.stat70bit = 0u;
            if (s.runTask != TaskNone)
            {
                if (s.runTask == TaskClose)
                {
                    s.currentTask = TaskClose;
                    s.runTask = TaskNone;
                    s.reqState = kReqBusy;
                }
                else if (s.currentTask == TaskUpdate)
                {
                    s.currentTask = s.runTask;
                    s.runTask = TaskNone;
                    s.reqState = kReqBusy;
                    // The task thread starts: its prologue, then its first command.
                    s.buttonDataReady = 0u;
                    s.state = kStateExecCmd;
                    s.step = StepTaskEnter;
                    s.tries = 0u;
                    s.index = 0u;
                }
                else
                {
                    s.runTask = TaskNone;
                    s.reqState = kReqFailed;
                }
            }
            switch (s.currentTask)
            {
            case TaskUpdate:
                prepare(i);
                break;
            case TaskQuery:
            case TaskMainMode:
            case TaskActAlign:
            case TaskButtonInfo:
            case TaskVref:
                s.buttonDataReady = 0u;
                prepare(i);
                break;
            case TaskClose:
                s.buttonDataReady = 0u;
                s.currentTask = TaskNone;
                s.reqState = kReqComplete;
                s.open = false;
                s.step = StepIdle;
                break;
            default:
                break;
            }
        }
    }

    void IopPadHle::runQueryPrologue(Slot &s)
    {
        s.queryPrologue = false;
        s.modeCurId = 0u;
        s.modeConfig = 0u;
        s.model = 0u;
        s.numModes = 0u;
        s.numActuators = 0u;
        s.numActComb = 0u;
        s.buttonDataReady = 0u;
        s.actDirectSize = 0u;
        s.findPadRetries = 0u;
        s.buttonInfo = {};
        s.buttonMask = {};
        s.actAlign = {0x00u, 0x01u, 0xFFu, 0xFFu, 0xFFu, 0xFFu};
        std::fill_n(s.actDirect.begin(), 6, uint8_t{0u});
        s.step = StepQuerySupported;
        s.tries = 0u;
        s.index = 0u;
        s.queryId = 0xFFu;
    }

    void IopPadHle::finishTask(Slot &s)
    {
        s.currentTask = TaskUpdate;
        s.step = StepUpdateRead;
        s.tries = 0u;
        s.index = 0u;
    }

    void IopPadHle::prepare(size_t index)
    {
        Slot &s = m_slots[index];
        static constexpr std::array<uint8_t, 6> kQueryFill{0x5Au, 0x5Au, 0x5Au, 0x5Au, 0x5Au, 0x5Au};
        switch (s.step)
        {
        case StepUpdateRead:
            takeActRecord(index);
            commandReadData(s);
            break;
        case StepQuerySupported:
        case StepQuerySupported2:
            commandSupported(s);
            break;
        case StepQueryEnter:
            commandEnterConfig(s, s.queryId);
            break;
        case StepTaskEnter:
            commandEnterConfig(s, s.modeCurId);
            break;
        case StepQueryModel:
            commandConfig(s, 0x45u, kQueryFill, 0x5Au);
            break;
        case StepQueryMainMode:
        case StepTaskCommand:
            if (s.step == StepTaskCommand && s.currentTask == TaskActAlign)
                commandConfig(s, 0x4Du, s.actAlign, 0x00u);
            else if (s.step == StepTaskCommand && s.currentTask == TaskButtonInfo)
            {
                const std::array<uint8_t, 6> info{s.buttonInfo[0], s.buttonInfo[1], s.buttonInfo[2], s.buttonInfo[3], 0u, 0u};
                commandConfig(s, 0x4Fu, info, 0x00u);
            }
            else
            {
                const std::array<uint8_t, 6> mode{s.mainMode, s.lock, 0u, 0u, 0u, 0u};
                commandConfig(s, 0x44u, mode, 0x00u);
            }
            break;
        case StepQueryAct:
        case StepQueryComb:
        case StepQueryMode:
        {
            const uint8_t opcode = s.step == StepQueryAct ? 0x46u : s.step == StepQueryComb ? 0x47u : 0x4Cu;
            const std::array<uint8_t, 6> arguments{s.index, 0x5Au, 0x5Au, 0x5Au, 0x5Au, 0x5Au};
            commandConfig(s, opcode, arguments, 0x5Au);
            break;
        }
        case StepQueryAlign:
            commandConfig(s, 0x4Du, s.actAlign, 0x00u);
            break;
        case StepQueryMask:
            commandConfig(s, 0x41u, kQueryFill, 0x5Au);
            break;
        case StepTaskVref:
        {
            const std::array<uint8_t, 6> vref{s.index, s.modeParam[s.index % 12u], 0u, 0u, 0u, 0u};
            commandConfig(s, 0x40u, vref, 0x00u);
            break;
        }
        case StepQueryExit:
        case StepTaskExit:
        {
            const std::array<uint8_t, 6> exitConfig{0x00u, 0x5Au, 0x5Au, 0x5Au, 0x5Au, 0x5Au};
            commandConfig(s, 0x43u, exitConfig, 0x5Au);
            break;
        }
        default:
            return;
        }
        s.active = true;
    }

    // The task thread after the transfer (padman's command functions return, then the thread's loop logic).
    void IopPadHle::afterResponse(size_t index, bool ok, const std::array<uint8_t, 32> &out)
    {
        Slot &s = m_slots[index];
        const bool config = ok && out[1] == kIdConfig;
        // A command that failed 10 times: the thread gives up and the update task takes over.
        const auto retry = [&](auto &&onGiveUp)
        {
            if (++s.tries >= 10u)
            {
                onGiveUp();
                finishTask(s);
            }
        };
        const auto giveUpModeCurId = [&] { s.modeCurId = 0u; };
        const auto giveUpFailed = [&] { s.reqState = kReqFailed; };
        switch (s.step)
        {
        case StepUpdateRead:
            if (ok)
            {
                s.updateErrors = 0u;
                if (out[2] != 0x5Au || out[1] != s.modeCurId || out[1] == kIdConfig)
                {
                    s.buttonDataReady = 0u;
                    s.state = kStateExecCmd;
                    s.currentTask = TaskQuery;
                    s.queryPrologue = true;
                    s.step = StepQuerySupported;
                }
                else
                {
                    s.buttonStatus = out;
                    s.buttonDataReady = 1u;
                    s.state = s.modeConfig == kModeConfigQuery ? kStateFindCtp1 : kStateStable;
                    if (s.reqState == kReqBusy && s.runTask == TaskNone)
                        s.reqState = kReqComplete;
                }
            }
            else
            {
                s.buttonDataReady = 0u;
                s.state = kStateError;
                ++s.findPadRetries;
                s.updateErrors += kUnreachableError;
                if (s.updateErrors >= 10u)
                {
                    s.updateErrors = 0u;
                    s.currentTask = TaskQuery;
                    s.queryPrologue = true;
                    s.step = StepQuerySupported;
                }
            }
            break;
        case StepQuerySupported:
        {
            const bool supported = ok && out[1] != 0u && supportedId(out[1]);
            if (supported)
                s.modeCurId = out[1];
            if (supported && s.modeCurId != 0xFFu)
            {
                s.queryId = s.modeCurId;
                s.modeCurId = 0u;
                s.state = kStateExecCmd;
                if (s.disconnected != 0u)
                    s.actAlign.fill(0xFFu);
                s.step = StepQueryEnter;
                s.tries = 0u;
            }
            else
            {
                s.state = kStateDisconnected;
                s.disconnected = 1u;
            }
            break;
        }
        case StepQueryEnter:
            if (ok)
            {
                s.modeConfig = kModeConfigReady;
                s.step = StepQueryModel;
                s.tries = 0u;
            }
            else if (++s.tries >= 10u)
            {
                s.modeConfig = kModeConfigQuery;
                s.modeCurId = s.queryId;
                finishTask(s);
            }
            break;
        case StepQueryModel:
            if (config)
            {
                s.numActuators = std::min<uint8_t>(out[6], 4u);
                s.model = out[3];
                s.numModes = std::min<uint8_t>(out[4], 4u);
                s.modeCurOffs = out[5];
                s.numActComb = std::min<uint8_t>(out[7], 4u);
                s.tries = 0u;
                s.index = 0u;
                if (s.disconnected == 1u && s.modeCurOffs != 0u)
                {
                    s.mainMode = 0u;
                    s.lock = 0u;
                    s.step = StepQueryMainMode;
                }
                else
                    s.step = s.numActuators ? StepQueryAct : s.numActComb ? StepQueryComb : s.numModes ? StepQueryMode : StepQueryAlign;
            }
            else
                retry(giveUpModeCurId);
            break;
        case StepQueryMainMode:
            if (config)
            {
                s.modeCurId = 0u;
                s.disconnected = 0u;
                finishTask(s);
            }
            else
                retry(giveUpFailed);
            break;
        case StepQueryAct:
        case StepQueryComb:
        case StepQueryMode:
            if (config)
            {
                const size_t item = s.index;
                if (s.step == StepQueryAct)
                    std::copy_n(out.begin() + 5, 4, s.actData.begin() + static_cast<std::ptrdiff_t>(item * 4u));
                else if (s.step == StepQueryComb)
                    std::copy_n(out.begin() + 5, 4, s.combData.begin() + static_cast<std::ptrdiff_t>(item * 4u));
                else
                    put16(s.modeTable, item * 2u, static_cast<uint16_t>((out[5] << 8u) | out[6]));
                s.tries = 0u;
                ++s.index;
                const uint8_t count = s.step == StepQueryAct ? s.numActuators : s.step == StepQueryComb ? s.numActComb : s.numModes;
                if (s.index >= count)
                {
                    s.index = 0u;
                    if (s.step == StepQueryAct)
                        s.step = s.numActComb ? StepQueryComb : s.numModes ? StepQueryMode : StepQueryAlign;
                    else if (s.step == StepQueryComb)
                        s.step = s.numModes ? StepQueryMode : StepQueryAlign;
                    else
                        s.step = StepQueryAlign;
                }
            }
            else
                retry(giveUpModeCurId);
            break;
        case StepQueryAlign:
            if (config)
            {
                s.tries = 0u;
                s.step = s.modeConfig == kModeConfigReady && (s.model & 2u) != 0u ? StepQueryMask : StepQueryExit;
            }
            else
                retry(giveUpFailed);
            break;
        case StepQueryMask:
            if (ok)
            {
                if (out[8] == 0x5Au)
                    std::copy_n(out.begin() + 3, 4, s.buttonMask.begin());
                else
                    s.buttonMask = {};
                s.tries = 0u;
                s.step = StepQueryExit;
            }
            else
                retry(giveUpModeCurId);
            break;
        case StepQueryExit:
            if (ok)
            {
                s.tries = 0u;
                s.step = StepQuerySupported2;
            }
            else
                retry(giveUpModeCurId);
            break;
        case StepQuerySupported2:
        {
            const bool supported = ok && out[1] != 0u && supportedId(out[1]);
            if (supported)
            {
                const uint8_t id = out[1];
                s.state = kStateExecCmd;
                s.disconnected = 0u;
                s.modeCurId = id;
                finishTask(s);
            }
            else
                retry(giveUpModeCurId);
            break;
        }
        case StepTaskEnter:
            if (ok)
            {
                s.tries = 0u;
                s.index = 0u;
                s.step = s.currentTask == TaskVref ? StepTaskVref : StepTaskCommand;
            }
            else
                retry(giveUpFailed);
            break;
        case StepTaskCommand:
            if (config)
            {
                s.tries = 0u;
                s.index = 0u;
                s.step = s.currentTask == TaskButtonInfo ? StepTaskVref : StepTaskExit;
            }
            else
                retry(giveUpFailed);
            break;
        case StepTaskVref:
            if (config)
            {
                s.tries = 0u;
                if (++s.index >= 12u)
                {
                    s.index = 0u;
                    s.step = StepTaskExit;
                }
            }
            else
                retry(giveUpFailed);
            break;
        case StepTaskExit:
            if (ok)
            {
                if (s.currentTask == TaskButtonInfo)
                    s.valC6 = 1u;
                finishTask(s);
            }
            else
                retry(giveUpFailed);
            break;
        default:
            break;
        }
    }

    // ---- commands -------------------------------------------------------------------------------------------------

    // padman's per-type tables: a pad of id 0xTN answers 3 + 2N bytes; id 0 (nothing found yet) sends nothing.
    uint32_t IopPadHle::pollSize(uint8_t id) noexcept
    {
        if (!supportedId(id))
            return 0u;
        return 3u + 2u * (id & 0x0Fu);
    }

    bool IopPadHle::supportedId(uint8_t id) noexcept
    {
        // Types padman has command tables for: mouse 1, negcon 2, Konami gun 3, digital 4, joystick 5, Namco gun 6,
        // analog 7, jogcon E, config F.
        switch (id >> 4u)
        {
        case 0x1u:
        case 0x2u:
        case 0x3u:
        case 0x4u:
        case 0x5u:
        case 0x6u:
        case 0x7u:
        case 0xEu:
        case 0xFu:
            return id != 0u;
        default:
            return false;
        }
    }

    void IopPadHle::commandReadData(Slot &s)
    {
        s.inbuffer = {};
        s.outbuffer = {};
        s.commandSize = pollSize(s.modeCurId);
        if (s.commandSize == 0u)
            return;
        s.inbuffer[0] = 0x01u;
        s.inbuffer[1] = 0x42u;
        if ((s.modeCurId >> 4u) == 0xFu)
            std::fill_n(s.inbuffer.begin() + 3, 6, uint8_t{0x5Au});
        // padman 0x422 (0xE80): a motor byte for each aligned slot, 0 where the alignment is 0xFF (freepad sends 0xFF).
        for (uint32_t i = 0u; i < s.actDirectSize && i < 6u; ++i)
            s.inbuffer[i + 3u] = s.actAlign[i] == 0xFFu ? uint8_t{0u} : s.actDirect[i];
    }

    void IopPadHle::commandSupported(Slot &s)
    {
        s.inbuffer[0] = 0x01u;
        s.inbuffer[1] = 0x42u;
        s.inbuffer[2] = 0x00u;
        s.inbuffer[3] = 0x00u;
        s.inbuffer[4] = 0x00u;
        s.commandSize = 5u;
    }

    void IopPadHle::commandEnterConfig(Slot &s, uint8_t id)
    {
        s.commandSize = (id >> 4u) == 0xFu ? 9u : pollSize(id);
        if (s.commandSize == 0u)
            return;
        std::fill(s.inbuffer.begin(), s.inbuffer.begin() + 15, uint8_t{0u});
        s.inbuffer[0] = 0x01u;
        s.inbuffer[1] = 0x43u;
        s.inbuffer[3] = 0x01u;
        if ((id >> 4u) == 0xFu)
            std::fill_n(s.inbuffer.begin() + 4, 5, uint8_t{0x5Au});
    }

    void IopPadHle::commandConfig(Slot &s, uint8_t opcode, std::span<const uint8_t> arguments, uint8_t fill)
    {
        (void)fill;
        s.inbuffer[0] = 0x01u;
        s.inbuffer[1] = opcode;
        s.inbuffer[2] = 0x00u;
        for (size_t i = 0; i < 6u; ++i)
            s.inbuffer[3u + i] = i < arguments.size() ? arguments[i] : uint8_t{0u};
        s.commandSize = 9u;
    }

    // One SIO2 command to the pad, as the emulated SIO2 does it: an unplugged pad answers nothing (0xFF bytes, no
    // error), a multitap slot without a multitap is an error.
    bool IopPadHle::transfer(size_t index, std::array<uint8_t, 32> &out)
    {
        Slot &s = m_slots[index];
        const uint32_t port = portOf(index);
        const uint32_t slotIndex = slotOf(index);
        out = s.outbuffer;
        if (!slotReachable(port, slotIndex))
            return false;
        if (s.commandSize == 0u)
            return true;
        PadInputState input{};
        bool connected = false;
        if (m_mode == Mode::On)
            connected = m_host.readPadSlot(port, slotIndex, input) && input.connected;
        else if (m_deviceSource)
        {
            const DeviceView view = m_deviceSource(m_deviceContext, port, slotIndex);
            input = view.input;
            connected = view.polled && view.input.connected;
        }
        const size_t size = std::min<size_t>(s.commandSize, out.size());
        std::array<uint8_t, 32> response{};
        response.fill(0xFFu);
        if (!connected)
        {
            s.device.reset();
            s.reportedMode = 0u;
        }
        else
            (void)s.device.transfer(std::span<const uint8_t>(s.inbuffer.data(), size), std::span<uint8_t>(response.data(), size), input);
        std::copy_n(response.begin(), size, out.begin());
        s.outbuffer = out;
        // PS2X_PAD_HLE_TRACE=<n>: the first n commands of the HLE with the pad's answer.
        static uint32_t traceLeft = []
        {
            const char *value = std::getenv("PS2X_PAD_HLE_TRACE");
            return value ? static_cast<uint32_t>(std::strtoul(value, nullptr, 10)) : 0u;
        }();
        if (traceLeft != 0u)
        {
            --traceLeft;
            std::ostringstream line;
            line << "[pad-hle] pad " << port << " slot " << slotIndex << (connected ? "" : " (no pad)") << " in=";
            for (size_t i = 0; i < size; ++i)
                line << ' ' << std::hex << static_cast<uint32_t>(s.inbuffer[i]);
            line << " out=";
            for (size_t i = 0; i < size; ++i)
                line << ' ' << std::hex << static_cast<uint32_t>(out[i]);
            log(LogLevel::Info, line.str());
        }
        if (m_mode == Mode::On && connected)
        {
            const uint8_t mode = s.device.modeId();
            if (mode != s.reportedMode)
            {
                std::ostringstream message;
                message << "[SIO2] pad " << port;
                if (slotIndex != 0u)
                    message << static_cast<char>('A' + slotIndex);
                message << " mode 0x" << std::hex << static_cast<uint32_t>(mode);
                log(LogLevel::Info, message.str());
                s.reportedMode = mode;
            }
            if (s.device.smallMotor() != s.smallMotor || s.device.largeMotor() != s.largeMotor)
            {
                s.smallMotor = s.device.smallMotor();
                s.largeMotor = s.device.largeMotor();
                m_host.padVibrationSlot(port, slotIndex, s.smallMotor, s.largeMotor);
            }
        }
        return true;
    }

    // ---- frames ---------------------------------------------------------------------------------------------------

    // padman's DmaSendEE for one slot: the padState fields into ee_pdata, the frame counter after it.
    void IopPadHle::buildFrame(Slot &s)
    {
        std::array<uint8_t, 128> &f = s.eeFrame;
        put32(f, 0x58u, s.frame);
        ++s.frame;
        put32(f, 0x5Cu, s.findPadRetries);
        f[0x64] = s.modeConfig;
        f[0x65] = s.modeCurId;
        f[0x66] = s.model;
        f[0x67] = static_cast<uint8_t>(s.buttonDataReady);
        f[0x68] = s.numModes;
        f[0x69] = s.modeCurOffs;
        f[0x6A] = s.numActuators;
        f[0x6B] = s.numActComb;
        f[0x6C] = static_cast<uint8_t>(s.valC6);
        f[0x6D] = s.mainMode;
        f[0x6E] = s.lock;
        f[0x6F] = static_cast<uint8_t>(s.actDirectSize);
        f[0x70] = static_cast<uint8_t>(s.state);
        f[0x71] = static_cast<uint8_t>(s.reqState);
        f[0x72] = static_cast<uint8_t>(s.currentTask);
        f[0x73] = static_cast<uint8_t>(s.runTask);
        f[0x74] = static_cast<uint8_t>(s.stat70bit);
        std::copy(s.actDirect.begin(), s.actDirect.end(), f.begin() + 0x20);
        // ee_actAlignData is 6 bytes; padman copies 8, the last two are the state.
        std::copy(s.actAlign.begin(), s.actAlign.end(), f.begin() + 0x28);
        put16(f, 0x2Eu, s.state);
        std::copy(s.actData.begin(), s.actData.end(), f.begin() + 0x30);
        std::copy(s.combData.begin(), s.combData.end(), f.begin() + 0x40);
        std::copy(s.modeTable.begin(), s.modeTable.end(), f.begin() + 0x50);
        std::copy(s.buttonInfo.begin(), s.buttonInfo.end(), f.begin() + 0x75);
        std::copy(s.buttonMask.begin(), s.buttonMask.end(), f.begin() + 0x79);
        put32(f, 0x60u, s.buttonDataReady == 1u ? buttonData(s) : 0u);
    }

    // padman's button data for the EE (0x3D48): the pad's answer from byte 3, the mode id in byte 1; pressure bytes
    // of a DualShock 2 at least 1 while their button is down and 0 when it is up.
    uint32_t IopPadHle::buttonData(Slot &s)
    {
        uint8_t *data = s.eeFrame.data();
        data[0] = 0u;
        data[1] = s.modeCurId;
        data[31] = s.buttonStatus[2];
        for (size_t i = 2; i < 31; ++i)
            data[i] = s.buttonStatus[i + 1u];
        if (s.modeCurId == 0x12u)
        {
            data[2] = 0xFFu;
            data[3] = 0xFFu;
            data[4] = 0u;
            data[5] = 0u;
        }
        if (s.modeCurId == 0x79u)
        {
            const uint32_t pressed = ~((static_cast<uint32_t>(data[2]) << 8u) | data[3]);
            static constexpr std::array<std::pair<uint32_t, size_t>, 12> kPressure{{
                {0x2000u, 8u}, {0x8000u, 9u}, {0x1000u, 10u}, {0x4000u, 11u}, {0x0010u, 12u}, {0x0020u, 13u},
                {0x0040u, 14u}, {0x0080u, 15u}, {0x0004u, 16u}, {0x0008u, 17u}, {0x0001u, 18u}, {0x0002u, 19u},
            }};
            for (const auto &[bit, byte] : kPressure)
            {
                if ((pressed & bit) != 0u)
                {
                    if (data[byte] == 0u)
                        data[byte] = 1u;
                }
                else
                    data[byte] = 0u;
            }
        }
        return 32u;
    }

    void IopPadHle::writeEe(uint32_t address, std::span<const uint8_t> bytes)
    {
        if (address != 0u)
            (void)m_host.writeGuest(address, bytes.data(), bytes.size());
    }

    // ---- vblank and shadow ----------------------------------------------------------------------------------------

    void IopPadHle::serviceDue(uint64_t currentCycle)
    {
        if (m_mode == Mode::Off)
            return;
        const uint64_t edge = currentCycle / kVblankPeriodCycles;
        if (edge <= m_lastEdge)
            return;
        m_lastEdge = edge;
        if (m_mode == Mode::On)
        {
            if (m_active)
                iterate();
            return;
        }
        // Shadow: padman's iterations without a frame (no open slot) show only in its loop counter.
        if (!m_pendingAdopt)
            followPadman(false);
        if (edge >= m_nextReportEdge)
        {
            if (m_nextReportEdge != 0u)
                report(false);
            m_nextReportEdge = edge + kReportEdges;
        }
    }

    // Shadow: padman's main loop counter (+0x8304) goes up at each loop top, right after an iteration's DMA. The HLE's
    // counter after its iteration n is n + 1, so it runs every iteration padman has finished (counter below
    // padman's) and, at one of padman's frames (its DMA, before the loop top), that iteration too. Following the
    // counter rather than the vblank keeps the two in step when the IOP is busy and an iteration ends after the
    // next vblank.
    void IopPadHle::followPadman(bool atFrame)
    {
        if (!m_initialized || m_padman.base == 0u)
            return;
        const uint32_t padmanCounter = m_memory.read32(m_padman.base + kPadmanCounter);
        for (int guard = 0; guard < 8 && (m_counter < padmanCounter || (atFrame && m_counter == padmanCounter)); ++guard)
            iterate();
    }

    uint64_t IopPadHle::nextEventCycle(uint64_t fallback) const noexcept
    {
        if (m_mode == Mode::Off || (m_mode == Mode::On && !m_active))
            return fallback;
        return std::min(fallback, (m_lastEdge + 1u) * kVblankPeriodCycles);
    }

    void IopPadHle::observeDma(uint32_t source, uint32_t destination, uint32_t size)
    {
        if (m_mode == Mode::Off || m_padman.base == 0u || size != 128u)
            return;
        const bool fromPadman = source >= m_padman.base && source < m_padman.base + m_padman.size;
        const bool fromMtap = m_multitap.base != 0u && source >= m_multitap.base && source < m_multitap.base + m_multitap.size;
        if (!fromPadman && !fromMtap)
            return;
        if (m_pendingAdopt || m_pendingTakeover)
        {
            // Adopt at padman's DMA (its tasks wait, no SIO2 transfer runs), and for a takeover only when its main
            // loop's next top does not wake multitap_manager (it would start SIO2 transfers before it is stopped).
            if (!fromPadman)
                return;
            const uint32_t counter = m_memory.read32(m_padman.base + kPadmanCounter);
            if (m_pendingTakeover && (counter + 1u) % 3u == 0u)
                return;
            if (!adopt(true))
                return;
            setup();
            if (m_pendingTakeover)
            {
                m_pendingTakeover = false;
                m_active = true;
                m_retire = {Retire{m_padman.base, m_padman.size}, Retire{m_multitap.base, m_multitap.size}};
                m_padman.started = m_multitap.started = false;
                log(LogLevel::Info, "[pad-hle] took over from padman and multitap_manager; the HLE serves the pads from now on");
            }
            m_pendingAdopt = false;
            return;
        }
        if (m_mode != Mode::Shadow)
            return;
        std::array<uint8_t, 128> bytes{};
        (void)m_memory.readRam(source, bytes.data(), bytes.size());
        // A frame: padman's iteration ends with this DMA; the multitap buffer comes after its loop top.
        followPadman(fromPadman);
        if (fromMtap)
        {
            ++m_checkedBuffers;
            bool same = true;
            if (m_expectedMtap.valid)
                same = compare("multitap buffer", 0u, 0u, m_expectedMtap.bytes, bytes, get32(bytes, 0u));
            else if (m_mtap.synced)
                same = compare("multitap buffer (HLE sent none)", 0u, 0u, std::array<uint8_t, 128>{}, bytes, get32(bytes, 0u));
            m_expectedMtap.valid = false;
            if (!m_mtap.synced || !same)
                adoptMultitap(); // continue from multitap_manager's own state
            return;
        }
        for (size_t i = 0; i < m_slots.size(); ++i)
        {
            const Slot &s = m_slots[i];
            if (s.padArea == 0u || (destination != s.padArea && destination != s.padArea + 0x80u))
                continue;
            Expected &expected = m_expectedFrames[i * 2u + (destination == s.padArea ? 0u : 1u)];
            const uint32_t frame = get32(bytes, 0x58u);
            if (!s.synced)
                break;
            ++m_checkedFrames;
            if (expected.valid)
            {
                if (!compare("frame", portOf(i), slotOf(i), expected.bytes, bytes, frame))
                {
                    // Continue from padman's own state, so one difference is reported once.
                    const uint32_t padState = source;
                    if (!adoptSlot(i, padState, true))
                        m_slots[i].synced = false;
                    else
                    {
                        prepare(i);
                        m_slots[i].active = m_slots[i].currentTask != TaskNone;
                    }
                }
            }
            else
                compare("frame (HLE sent none)", portOf(i), slotOf(i), std::array<uint8_t, 128>{}, bytes, frame);
            expected.valid = false;
            return;
        }
        // A frame for a slot the model has no area for (opened before the model followed).
        const uint32_t padStateOffset = source - m_padman.base - kPadmanStates;
        const uint32_t port = padStateOffset / kPadmanPortStride;
        const uint32_t slotIndex = (padStateOffset % kPadmanPortStride) / kPadmanStateSize;
        if (port < kPorts && slotIndex < kSlotsPerPort && !slot(port, slotIndex).synced &&
            adoptSlot(port * kSlotsPerPort + slotIndex, source, true))
        {
            prepare(port * kSlotsPerPort + slotIndex);
            log(LogLevel::Info, "[pad-hle] shadow: following pad " + std::to_string(port) + " slot " + std::to_string(slotIndex));
        }
    }

    bool IopPadHle::compare(const char *what, uint32_t port, uint32_t slotIndex, std::span<const uint8_t> hle,
                            std::span<const uint8_t> module, uint32_t frame)
    {
        const size_t size = std::min(hle.size(), module.size());
        size_t first = size;
        for (size_t i = 0; i < size; ++i)
            if (hle[i] != module[i])
            {
                first = i;
                break;
            }
        if (first == size)
            return true;
        ++m_differences;
        if (m_loggedDifferences >= kLoggedDifferences)
            return false;
        ++m_loggedDifferences;
        std::ostringstream line;
        line << "[pad-hle] shadow mismatch: " << what;
        if (std::string_view(what).starts_with("frame"))
            line << " of pad " << port << " slot " << slotIndex << " frame " << frame << " at 0x" << std::hex << first
                 << " (" << frameField(first) << ")";
        else
            line << " (command/port " << std::dec << port << ") at 0x" << std::hex << first;
        line << ": HLE";
        const size_t from = first & ~size_t{3u};
        const size_t to = std::min(size, from + 16u);
        for (size_t i = from; i < to; ++i)
            line << ' ' << std::setfill('0') << std::setw(2) << static_cast<uint32_t>(hle[i]);
        line << " | module";
        for (size_t i = from; i < to; ++i)
            line << ' ' << std::setfill('0') << std::setw(2) << static_cast<uint32_t>(module[i]);
        log(LogLevel::Warning, line.str());
        return false;
    }

    void IopPadHle::report(bool force)
    {
        (void)force;
        std::ostringstream line;
        line << "[pad-hle] shadow: " << m_checkedFrames << " frames, " << m_checkedBuffers << " multitap buffers, "
             << m_checkedReplies << " RPC replies checked, " << m_differences << " differences";
        log(LogLevel::Info, line.str());
    }
}
