// The pad HLE (finding 015) on its own: RPCs and vblanks in, the frames it writes into EE RAM checked against what
// padman 0x422 sent in the game (the boot trace of 2026-11-02: PS2X_SIF_DMA_LOG=2, PS2X_PAD_TRACE).
#include "emulator/core/iop_memory.h"
#include "emulator/iop_emulator_const.h"
#include "emulator/services/iop_pad_hle.h"
#include "ps2x/iop/iop_host.h"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace
{
    using namespace ps2x::iop;
    using namespace ps2x::iop::detail;

    constexpr uint32_t kPadmanBase = 0x12C00u;
    constexpr uint32_t kMtapBase = 0x10D00u;
    constexpr uint32_t kRpcBuffer = 0x100000u; // EE addresses of the test
    constexpr uint32_t kPadArea0 = 0x617380u;
    constexpr uint32_t kPadArea1 = 0x617480u;
    constexpr uint32_t kMtapBuffer = 0x5F27C0u;

    class EeHost final : public IopHost
    {
    public:
        EeHost() : ram(32u * 1024u * 1024u) {}
        bool readGuest(uint32_t address, void *destination, size_t size) const override
        {
            if (address + size > ram.size())
                return false;
            std::memcpy(destination, ram.data() + address, size);
            return true;
        }
        bool writeGuest(uint32_t address, const void *source, size_t size) override
        {
            if (address + size > ram.size())
                return false;
            std::memcpy(ram.data() + address, source, size);
            return true;
        }
        bool zeroGuest(uint32_t address, size_t size) override
        {
            if (address + size > ram.size())
                return false;
            std::memset(ram.data() + address, 0, size);
            return true;
        }
        bool normalizeGuestAddress(uint32_t, uint32_t &) const override { return false; }
        uint32_t allocateIopHandle(IopHandleKind) override { return 1u; }
        uint32_t allocateGuest(uint32_t, uint32_t) override { return 0u; }
        void freeGuest(uint32_t) override {}
        void audioCommand(uint32_t, uint32_t, GuestBuffer, GuestBuffer) override {}
        std::string hostPath(HostPathKind) const override { return {}; }
        std::string translateGuestPath(std::string_view path) const override { return std::string(path); }
        uint64_t openHostFile(std::string_view) override { return 0u; }
        bool hostFileSize(uint64_t, uint64_t &) const override { return false; }
        bool readHostFile(uint64_t, uint64_t, void *, size_t, size_t &) override { return false; }
        void closeHostFile(uint64_t) override {}
        int32_t memoryCard(const MemoryCardRequest &) override { return 0; }
        bool hasGuestFunction(uint32_t) const override { return false; }
        bool invokeGuestFunction(uint64_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t *) override { return false; }
        void log(LogLevel, std::string_view message) override { lines.emplace_back(message); }
        bool readPad(uint32_t port, PadInputState &state) override
        {
            state = PadInputState{};
            if (port != 0u)
                return false;
            state.connected = true;
            state.buttons = buttons;
            state.rightX = state.rightY = state.leftX = state.leftY = 0x7Fu;
            return true;
        }

        std::vector<uint8_t> ram;
        std::vector<std::string> lines;
        uint16_t buttons = 0u;
    };

    struct Rig
    {
        EeHost host;
        IopMemory memory;
        IopPadHle hle{host, memory};
        uint64_t cycle = 0u;

        Rig()
        {
            memory.reset();
            // What the HLE checks to call the modules its own (version and a relocated jump table entry).
            memory.write32(kPadmanBase + 0x8FF4u, 0x422u);
            memory.write32(kPadmanBase + 0x8230u, kPadmanBase + 0x7910u);
            memory.write32(kMtapBase + 0x1A84u, 0x310u);
            memory.write32(kMtapBase + 0x1A24u, kMtapBase + 0x1390u);
            hle.reset();
            hle.noteModule("multitap_manager", kMtapBase, 0x1F00u, !hle.replacesModule("multitap_manager", kMtapBase, 0x1F00u));
            hle.noteModule("padman", kPadmanBase, 0x9F00u, !hle.replacesModule("padman", kPadmanBase, 0x9F00u));
        }

        std::array<uint32_t, 32> rpc(uint32_t sid, uint32_t function, std::array<uint32_t, 32> words)
        {
            std::memcpy(host.ram.data() + kRpcBuffer, words.data(), sizeof(words));
            RpcRequest request{};
            request.sid = sid;
            request.function = function;
            request.send = GuestBuffer{kRpcBuffer, 128u};
            request.receive = GuestBuffer{kRpcBuffer, 128u};
            (void)hle.handleRpc(request);
            std::memcpy(words.data(), host.ram.data() + kRpcBuffer, sizeof(words));
            return words;
        }

        void vblank()
        {
            cycle += kVblankPeriodCycles;
            hle.serviceDue(cycle);
        }

        // The newer of a slot's two frames (libpad reads the one with the larger frame number).
        std::array<uint8_t, 128> frame(uint32_t area) const
        {
            std::array<uint8_t, 128> a{}, b{};
            std::memcpy(a.data(), host.ram.data() + area, 128u);
            std::memcpy(b.data(), host.ram.data() + area + 128u, 128u);
            uint32_t fa = 0u, fb = 0u;
            std::memcpy(&fa, a.data() + 0x58u, 4u);
            std::memcpy(&fb, b.data() + 0x58u, 4u);
            return fb > fa ? b : a;
        }
    };

    bool expect(bool condition, std::string_view message)
    {
        if (!condition)
            std::cerr << "FAIL: " << message << '\n';
        return condition;
    }

    uint32_t frameNumber(const std::array<uint8_t, 128> &f)
    {
        uint32_t value = 0u;
        std::memcpy(&value, f.data() + 0x58u, 4u);
        return value;
    }

    // From INIT and the four OPENs to a stable digital pad, then the analog mode the game sets: the frames padman
    // sent, field by field (state 0x70, task 0x72, modeConfig 0x64, modeCurId 0x65, align 0x28).
    bool testOpenToStable()
    {
        bool ok = true;
        Rig rig;
        ok &= expect(rig.hle.servesSid(0x80000100u), "the HLE serves padman's RPC");
        ok &= expect(rig.rpc(0x80000100u, 1u, {18u})[3] == 0x422u, "GET_MODVER answers 0x422");
        (void)rig.rpc(0x80000900u, 6u, {1u, kMtapBuffer});
        ok &= expect(rig.rpc(0x80000100u, 1u, {16u})[3] == 1u, "INIT answers 1");
        (void)rig.rpc(0x80000900u, 1u, {1u});
        const auto open = rig.rpc(0x80000100u, 1u, {1u, 0u, 0u, 0u, kPadArea0});
        ok &= expect(open[3] == 1u && open[5] == kPadmanBase + 0x8440u + 0x80u, "OPEN(0, 0) answers 1 and padState+0x80");
        ok &= expect(rig.rpc(0x80000100u, 1u, {1u, 0u, 0u, 0u, kPadArea0})[3] == 0u, "a second OPEN(0, 0) answers 0");
        (void)rig.rpc(0x80000100u, 1u, {1u, 1u, 0u, 0u, kPadArea1});
        (void)rig.rpc(0x80000100u, 1u, {1u, 1u, 1u, 0u, kPadArea1 + 0x100u});
        (void)rig.rpc(0x80000100u, 1u, {1u, 1u, 2u, 0u, kPadArea1 + 0x200u});

        std::vector<std::array<uint8_t, 128>> port0, slot12;
        for (int i = 0; i < 16; ++i)
        {
            rig.vblank();
            port0.push_back(rig.frame(kPadArea0));
            slot12.push_back(rig.frame(kPadArea1 + 0x200u));
        }
        const auto &f = port0;
        ok &= expect(frameNumber(f[0]) == 0u && f[0][0x70] == 5u && f[0][0x72] == 1u, "f0: EXECCMD, update task");
        ok &= expect(f[1][0x72] == 2u && f[1][0x28] == 0x00u && f[1][0x29] == 0x01u && f[1][0x2A] == 0xFFu,
                     "f1: query task, its prologue's alignment 00 01 ff ...");
        ok &= expect(f[2][0x28] == 0xFFu && f[2][0x29] == 0xFFu && f[2][0x70] == 5u, "f2: pad found, alignment all ff");
        ok &= expect(f[3][0x64] == 2u, "f3: config mode entered");
        ok &= expect(f[4][0x66] == 3u && f[4][0x68] == 2u && f[4][0x6A] == 2u && f[4][0x6B] == 1u, "f4: model 3, 2 modes, 2 motors, 1 combination");
        ok &= expect(f[6][0x30] == 0x01u && f[6][0x33] == 0x0Au && f[6][0x37] == 0x14u, "f6: both motors queried");
        ok &= expect(f[9][0x50] == 0x04u && f[9][0x52] == 0x07u, "f9: mode table 4, 7");
        ok &= expect(f[13][0x72] == 1u && f[13][0x65] == 0x41u && f[13][0x70] == 5u, "f13: back to update, id 0x41");
        ok &= expect(f[14][0x70] == 6u && f[14][0x67] == 1u && f[14][0x01] == 0x41u && f[14][0x02] == 0xFFu,
                     "f14: STABLE, button data 00 41 ff ff");
        // A multitap slot without a multitap: error at f1 (retries 1, the query's prologue only after the DMA),
        // then DISCONNECTED.
        ok &= expect(slot12[1][0x70] == 7u && slot12[1][0x5C] == 1u && slot12[1][0x28] == 0x00u, "slot 1C f1: ERROR, retries 1");
        ok &= expect(slot12[2][0x70] == 0u && slot12[2][0x28] == 0x00u && slot12[2][0x29] == 0x01u, "slot 1C f2: DISCONNECTED");

        // The game's SET_MMODE(analog, locked): the next frame shows the task asked for, then it runs, the pad is
        // queried again and comes back as 0x73.
        const auto mode = rig.rpc(0x80000100u, 1u, {6u, 0u, 0u, 1u, 3u});
        ok &= expect(mode[5] == 1u, "SET_MMODE answers 1");
        rig.vblank();
        auto g = rig.frame(kPadArea0);
        ok &= expect(g[0x73] == 4u && g[0x71] == 2u && g[0x72] == 1u, "SET_MMODE: runTask 4, BUSY");
        bool stableAnalog = false;
        for (int i = 0; i < 24 && !stableAnalog; ++i)
        {
            rig.vblank();
            g = rig.frame(kPadArea0);
            stableAnalog = g[0x70] == 6u && g[0x65] == 0x73u;
        }
        ok &= expect(stableAnalog && g[0x6D] == 1u && g[0x6E] == 3u && g[0x71] == 0u, "analog, locked, request complete");
        ok &= expect(g[0x79] == 0xFFu && g[0x7A] == 0xFFu && g[0x7B] == 0x03u, "button mask ff ff 03 in bytes 0x79");

        // Buttons reach the frame (active low), and the multitap buffer went out with its counter.
        rig.host.buttons = PadButton::Cross;
        rig.vblank();
        rig.vblank();
        g = rig.frame(kPadArea0);
        ok &= expect(g[0x03] == static_cast<uint8_t>(~(PadButton::Cross >> 8u)), "Cross pressed in data[3]");
        uint32_t counter = 0u, open1 = 0u;
        std::memcpy(&counter, rig.host.ram.data() + kMtapBuffer, 4u);
        std::memcpy(&open1, rig.host.ram.data() + kMtapBuffer + 12u, 4u);
        ok &= expect(counter != 0u && open1 == 1u, "multitap buffer: counter and port 1 open");
        return ok;
    }
}

int main()
{
#ifdef _WIN32
    _putenv_s("PS2X_IOP_HLE_PAD", "1");
#else
    setenv("PS2X_IOP_HLE_PAD", "1", 1);
#endif
    bool ok = true;
    ok &= testOpenToStable();
    std::cout << (ok ? "pad HLE tests passed" : "pad HLE tests FAILED") << std::endl;
    return ok ? 0 : 1;
}
