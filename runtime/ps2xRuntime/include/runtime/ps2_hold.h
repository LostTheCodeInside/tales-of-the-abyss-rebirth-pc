#pragma once
// The in-game settings panel's pause (overlay-1212): the EE parks at its save-state safe point (EeScheduler::
// serviceStateRequests: the IOP batch joined, VU / GIF drained, no handler, DMA end, GIF packet, GS SIGNAL stall or IOP
// RPC in flight) and stays there until the hold is released. Game time stops with it (no vblank, the field counter
// stands); on release the scheduler's host deadlines move by the time parked, so no field is caught up. The sound device
// pulls nothing while parked (ps2_audio_sink::setHold). Clocks that must not see the pause (field60's guard) subtract
// pausedNs().
#include <atomic>
#include <chrono>
#include <cstdint>

namespace ps2x::hold
{
    // Any thread: ask the EE to park at its next safe point (on) or let it go (off).
    void request(bool on) noexcept;
    [[nodiscard]] bool requested() noexcept;
    // The EE is parked now.
    [[nodiscard]] bool held() noexcept;
    // Steady-clock nanoseconds spent parked since start, the running hold included (monotonic).
    [[nodiscard]] int64_t pausedNs() noexcept;
    // steady_clock::now() minus pausedNs(): a clock that stands still while the game is held.
    [[nodiscard]] std::chrono::steady_clock::time_point gameNow() noexcept;
    // EE thread, at the safe point: parks while the hold is requested and `stop` is not set; the time parked.
    std::chrono::nanoseconds park(const std::atomic<bool> &stop, uint64_t field);
    // The EE at each field's state request check: 2 s after a release one line with the fields run since (a catch-up
    // burst would show above the field rate).
    void afterRelease(uint64_t field) noexcept;
    // A state loaded (the save-state code): the clock of PS2X_PANEL_SCRIPT starts here.
    void noteStateLoaded() noexcept;

    // The panel's host side (main loop, once per host frame, after ps2_host_input::sample). The runtime gathers the
    // keyboard and every controller into one set of bits, blocks the game's pads while the panel says it is open and,
    // after it closes, until every key and button of the set is let go (so a close never reaches the game).
    enum PanelBit : uint32_t
    {
        kUp = 1u << 0, kDown = 1u << 1, kLeft = 1u << 2, kRight = 1u << 3, // d-pad, left stick, arrow keys
        kAccept = 1u << 4,                                                  // pad South (x), Enter, Space
        kBack = 1u << 5,                                                    // pad East (o), Escape
        kKey = 1u << 6,                                                     // F1 without Shift
        kSelect = 1u << 7, kStart = 1u << 8,                                // pad Back (SELECT / View), Start (START / Menu)
        kOther = 1u << 9,                                                   // any other pad button, stick or trigger
    };
    struct PanelInput
    {
        uint32_t down = 0u;    // held now
        uint32_t pressed = 0u; // went down since the last frame
        bool combo = false;    // SELECT + START, nothing else, held for a second on one controller (once per hold)
        bool borderless = false; // actual window state on the host thread
    };
    struct PanelResult
    {
        bool open = false; // the panel is up (game pads blocked, F5 / F9 refused)
        int fps = -1;      // the FPS bar: -1 as it is, 0 off, 1 on
        bool moves = false; // something on it moves (the boot notice's save icon): about 60 host frames a second while held
        int borderless = -1; // absolute target, -1 leaves F11 in control
    };
    using PanelTick = PanelResult (*)(const PanelInput &input, bool fpsVisible);
    void setPanelTick(PanelTick tick) noexcept; // before the game loop starts (main.cpp)
    // F6, the dialogue log's key: presses since the start (main loop counts, the EE reads).
    inline std::atomic<uint32_t> logKeyPresses{0u};
    PanelResult panelFrame(bool fpsVisible);     // the main loop; nothing happens without a registered tick
}
