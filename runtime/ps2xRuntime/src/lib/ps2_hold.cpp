#include "runtime/ps2_hold.h"

#include "runtime/ps2_audio_sink.h"
#include "runtime/ps2_game_menu.h"
#include "ps2_host_backend.h"
#include "ps2_host_gamepads.h"
#include "ps2_host_input.h"
#include "ps2_panel_pads.h"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace ps2x::hold
{
    namespace
    {
        std::mutex g_mutex;
        std::condition_variable g_wake;
        std::atomic<bool> g_requested{false};
        std::atomic<bool> g_held{false};
        std::mutex g_clockMutex;  // the two below change together
        int64_t g_totalNs = 0;    // finished holds
        int64_t g_sinceNs = 0;    // start of the running hold (steady ns), 0 = none
        std::atomic<int64_t> g_releaseNs{0};      // the last release (steady ns) until afterRelease's line, 0 = none
        std::atomic<uint64_t> g_releaseField{0};
        std::atomic<int64_t> g_loadedNs{0};       // the last state load (PS2X_PANEL_SCRIPT's clock)

        int64_t nowNs() noexcept
        {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
                .count();
        }
    }

    void request(bool on) noexcept
    {
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_requested.store(on, std::memory_order_release);
        }
        g_wake.notify_all();
    }

    bool requested() noexcept { return g_requested.load(std::memory_order_acquire); }

    bool held() noexcept { return g_held.load(std::memory_order_acquire); }

    int64_t pausedNs() noexcept
    {
        std::lock_guard<std::mutex> lock(g_clockMutex);
        return g_totalNs + (g_sinceNs ? std::max<int64_t>(0, nowNs() - g_sinceNs) : 0);
    }

    std::chrono::steady_clock::time_point gameNow() noexcept
    {
        return std::chrono::steady_clock::now() - std::chrono::nanoseconds(pausedNs());
    }

    std::chrono::nanoseconds park(const std::atomic<bool> &stop, uint64_t field)
    {
        const int64_t start = nowNs();
        {
            std::lock_guard<std::mutex> lock(g_clockMutex);
            g_sinceNs = start;
        }
        g_held.store(true, std::memory_order_release);
        ps2_audio_sink::setHold(true);
        std::fprintf(stderr, "[hold] parked at field %llu\n", static_cast<unsigned long long>(field));
        {
            std::unique_lock<std::mutex> lock(g_mutex);
            while (g_requested.load(std::memory_order_acquire) && !stop.load(std::memory_order_acquire))
                g_wake.wait_for(lock, std::chrono::milliseconds(50));
        }
        int64_t parked = 0;
        {
            std::lock_guard<std::mutex> lock(g_clockMutex);
            parked = std::max<int64_t>(0, nowNs() - start);
            g_totalNs += parked;
            g_sinceNs = 0;
        }
        g_held.store(false, std::memory_order_release);
        ps2_audio_sink::setHold(false);
        std::fprintf(stderr, "[hold] released after %.1f s at field %llu\n", static_cast<double>(parked) / 1e9,
                     static_cast<unsigned long long>(field));
        g_releaseField.store(field, std::memory_order_relaxed);
        g_releaseNs.store(nowNs(), std::memory_order_release);
        return std::chrono::nanoseconds(parked);
    }

    void afterRelease(uint64_t field) noexcept
    {
        const int64_t since = g_releaseNs.load(std::memory_order_acquire);
        if (since == 0)
            return;
        const int64_t now = nowNs();
        if (now - since < 2000000000)
            return;
        g_releaseNs.store(0, std::memory_order_relaxed);
        const uint64_t from = g_releaseField.load(std::memory_order_relaxed);
        const double secs = static_cast<double>(now - since) / 1e9;
        std::fprintf(stderr, "[hold] after the release: %llu fields in %.2f s (%.1f/s)\n",
                     static_cast<unsigned long long>(field - from), secs, static_cast<double>(field - from) / secs);
    }

    void noteStateLoaded() noexcept { g_loadedNs.store(nowNs(), std::memory_order_release); }

    namespace
    {
        std::atomic<PanelTick> g_tick{nullptr};
        uint32_t g_lastDown = 0u;     // main thread
        bool g_blockedByPanel = false; // main thread
        bool g_wasOpen = false;        // main thread
        uint32_t g_downAtClose = 0u;   // main thread: the panel's keys still down since it closed

        uint32_t keyboard()
        {
            uint32_t bits = 0u;
            // Down now, or pressed since the last pump: a tap whose key-up came in the same pump (macOS System Events,
            // a fast tap) leaves only the press latch, and the panel would never see it.
            const auto held = [](HostKey key) { return hostKeyDown(key) || hostKeyPressed(key); };
            const bool shift = hostKeyDown(HostKey::LeftShift) || hostKeyDown(HostKey::RightShift);
            if (held(HostKey::F1) && !shift)
                bits |= kKey;
            if (held(HostKey::Up))
                bits |= kUp;
            if (held(HostKey::Down))
                bits |= kDown;
            if (held(HostKey::Left))
                bits |= kLeft;
            if (held(HostKey::Right))
                bits |= kRight;
            if (held(HostKey::Enter) || held(HostKey::KpEnter) || held(HostKey::Space))
                bits |= kAccept;
            if (held(HostKey::Escape))
                bits |= kBack;
            return bits;
        }
    }

    namespace
    {
        // PS2X_PANEL_SCRIPT=secs:key,... (test runs): keys pressed for the panel, the clock from the last state load (nothing
        // before one). Keys: f1 up down left right accept back select start. Each step is pressed for one main-loop frame
        // and let go for the next, in order, at the first frame at or after its time (a slow frame delays a step, never
        // drops it). An optional third field (hold, seconds) keeps it down that long instead (the pad combo's hold).
        struct ScriptKey
        {
            double start = 0.0, hold = 0.0;
            uint32_t bits = 0u;
        };

        std::vector<ScriptKey> loadPanelScript()
        {
            std::vector<ScriptKey> keys;
            const char *v = std::getenv("PS2X_PANEL_SCRIPT");
            if (!v || !*v)
                return keys;
            static const struct { const char *name; uint32_t bit; } kNames[] = {
                {"f1", kKey}, {"up", kUp}, {"down", kDown}, {"left", kLeft}, {"right", kRight}, {"accept", kAccept},
                {"back", kBack}, {"select", kSelect}, {"start", kStart}};
            std::string all(v);
            size_t pos = 0;
            while (pos <= all.size())
            {
                const size_t comma = std::min(all.find(',', pos), all.size());
                const std::string item = all.substr(pos, comma - pos);
                pos = comma + 1;
                if (item.empty())
                    continue;
                double at = 0.0, hold = 0.0;
                char name[16] = {};
                const int n = std::sscanf(item.c_str(), "%lf:%15[a-z0-9]:%lf", &at, name, &hold);
                uint32_t bit = 0u;
                for (const auto &k : kNames)
                    if (n >= 2 && std::strcmp(name, k.name) == 0)
                        bit = k.bit;
                if (!bit || at < 0.0 || hold < 0.0 || hold > 60.0)
                {
                    std::fprintf(stderr, "[panel] script: bad step '%s' (ignored)\n", item.c_str());
                    continue;
                }
                keys.push_back({at, n == 3 ? hold : 0.0, bit});
            }
            std::stable_sort(keys.begin(), keys.end(), [](const ScriptKey &a, const ScriptKey &b) { return a.start < b.start; });
            std::fprintf(stderr, "[panel] script: %zu step(s) from the state load\n", keys.size());
            return keys;
        }

        uint32_t scriptBits()
        {
            static const std::vector<ScriptKey> script = loadPanelScript();
            static size_t next = 0;           // main thread
            static bool released = true;      // the frame after a press is a release frame
            static uint32_t holding = 0u;
            static int64_t holdUntil = 0;
            uint32_t bits = 0u;
            const int64_t loaded = g_loadedNs.load(std::memory_order_acquire);
            if (script.empty() || loaded == 0)
                return bits;
            static int64_t clockOf = 0; // a later state load starts the script again
            if (loaded != clockOf)
            {
                clockOf = loaded;
                next = 0;
                holding = 0u;
                released = true;
            }
            const int64_t now = nowNs();
            if (holding)
            {
                if (now < holdUntil)
                    return bits | holding;
                holding = 0u;
                released = false; // one release frame after a hold too
            }
            if (!released)
            {
                released = true;
                return bits;
            }
            const double t = static_cast<double>(now - loaded) / 1e9;
            if (next < script.size() && t >= script[next].start)
            {
                const ScriptKey &k = script[next++];
                if (k.hold > 0.0)
                {
                    holding = k.bits;
                    holdUntil = now + static_cast<int64_t>(k.hold * 1e9);
                }
                else
                    released = false;
                bits |= k.bits;
            }
            return bits;
        }
    }

    namespace
    {
        // Every controller, then player 1 as the game's own controls give it (a SELECT or START put elsewhere on the Controls page, the
        // keyboard's Tab + Enter; for SELECT + START only), then PS2X_PAD_SCRIPT and PS2X_PANEL_SCRIPT (test runs).
        constexpr int kDevices = ps2_host_gamepads::kMaxDevices, kControls = kDevices, kScript = kDevices + 1;
        std::array<PanelPad, kDevices + 2> g_pads; // main thread

        PadView readPad(int device)
        {
            using namespace ps2_host_gamepads;
            PadView view;
            for (int b = 0; b < ButtonCount; ++b)
                if (button(device, static_cast<Button>(b)))
                    view.buttons |= 1u << b;
            for (int a = 0; a < AxisCount; ++a)
                view.axes[static_cast<size_t>(a)] = axis(device, static_cast<Axis>(a));
            return view;
        }

        std::string padName(int pad)
        {
            for (const ps2_host_gamepads::DeviceInfo &info : ps2_host_gamepads::devices())
                if (info.device == pad)
                    return "SDL-" + std::to_string(pad) + " " + info.name;
            return pad == kScript ? "the test script" : "player 1's controls";
        }

        // Once, 3 s after the first frame (controllers are found after the panel's own ready line).
        void sayPads(int64_t now)
        {
            static const int64_t first = now;
            static bool said = false;
            if (said || now - first < 3'000'000'000)
                return;
            said = true;
            std::string line;
            const auto devices = ps2_host_gamepads::devices();
            for (const auto &info : devices)
            {
                const std::string rest = g_pads[static_cast<size_t>(info.device)].resting(readPad(info.device));
                line += (line.empty() ? ": " : "; ") + padName(info.device) + (rest.empty() ? "" : " (never at rest, left out: " + rest + ")");
            }
            std::fprintf(stderr, "[panel] controllers: %zu%s\n", devices.size(), line.c_str());
        }

        // Every pad's bits; `combo`: SELECT + START were held for a second on one of them.
        uint32_t gatherPads(uint32_t script, bool &combo)
        {
            const int64_t now = nowNs();
            uint32_t bits = 0u;
            for (int device = 0; device < kDevices; ++device)
            {
                PanelPad &pad = g_pads[static_cast<size_t>(device)];
                if (ps2_host_gamepads::connected(device))
                    bits |= pad.step(readPad(device), now);
                else
                    pad.disconnected();
            }
            g_pads[kControls].step(padViewOf(ps2_host_input::hostButtons()), now);
            PadView scripted = padViewOf(ps2_host_input::scriptedButtons());
            scripted.buttons |= (script & kSelect ? 1u << ps2_host_gamepads::Back : 0u) | (script & kStart ? 1u << ps2_host_gamepads::Start : 0u);
            bits |= g_pads[kScript].step(scripted, now);
            static bool saidRefused = false;
            for (size_t i = 0; i < g_pads.size(); ++i)
            {
                combo = combo || g_pads[i].combo();
                if (!saidRefused && g_pads[i].refused() && !g_pads[i].softReset())
                {
                    saidRefused = true;
                    std::fprintf(stderr, "[panel] SELECT + START held on %s, not opened: %s also down\n", padName(static_cast<int>(i)).c_str(),
                                 g_pads[i].blockerNames().c_str());
                }
            }
            sayPads(now);
            return bits;
        }
    }

    void setPanelTick(PanelTick tick) noexcept { g_tick.store(tick, std::memory_order_release); }

    PanelResult panelFrame(bool fpsVisible)
    {
        const PanelTick tick = g_tick.load(std::memory_order_acquire);
        if (!tick)
            return {};
        PanelInput input;
        const uint32_t script = scriptBits();
        input.down = keyboard() | script;
        input.down |= gatherPads(script, input.combo);
        input.pressed = input.down & ~g_lastDown;
        g_lastDown = input.down;
#if !defined(PLATFORM_VITA)
        if (g_wasOpen || (input.pressed & kKey) || input.combo)
            input.borderless = hostWindowBorderless();
#endif
        const PanelResult result = tick(input, fpsVisible);
        // Blocked while open; after a close, until what was down as it closed is let go (the key or button that closed it
        // included; after a change on the Controls tab also the game's keys, any key can be one). A press after the close counts.
        if (result.open)
            g_downAtClose = 0u;
        else if (g_wasOpen)
        {
            g_downAtClose = input.down;
            ps2_host_input::panelClosed();
        }
        g_downAtClose &= input.down;
        const bool keysHeld = !result.open && ps2_host_input::closeKeysHeld();
        const bool block = result.open || g_downAtClose != 0u || keysHeld;
        if (result.open && !g_wasOpen)
            for (PanelPad &pad : g_pads)
                pad.panelOpened();
        g_wasOpen = result.open;
        if (block != g_blockedByPanel && !ps2x::menu::isOpen())
        {
            ps2_host_input::setBlocked(block);
            g_blockedByPanel = block;
        }
        return result;
    }
}

