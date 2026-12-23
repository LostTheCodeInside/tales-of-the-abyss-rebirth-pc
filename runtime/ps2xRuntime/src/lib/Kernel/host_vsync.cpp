// Host display timing for EeScheduler's vblank lock (PS2X_VSYNC_LOCK, docs/PROGRESS.md §67). Kept out of
// EeScheduler.cpp so <windows.h> stays out of it.
//
// A small thread waits for the vertical blank of the monitor the game window is on (D3DKMTWaitForVerticalBlankEvent,
// per display source) and records when it happened and the measured refresh period. DwmGetCompositionTimingInfo is no
// use with monitors of different rates: on the user's 60 Hz + 75 Hz setup it reports the 75 Hz one.
//
// It also reads the refresh of that monitor's mode (ps2xHostVsyncMode): on a variable refresh display (G-Sync, FreeSync) the vblanks
// follow our own presents, and only the mode tells what the display would do by itself (host_vsync_rules.h).
#include "host_vsync_rules.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <cwchar>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace
{
    std::atomic<void *> g_window{nullptr};
    std::atomic<int64_t> g_lastVblankNs{0};   // steady_clock time since epoch
    std::atomic<int64_t> g_periodNs{0};       // measured refresh period (smoothed)
    std::atomic<bool> g_threadStarted{false};
    std::atomic<double> g_modeHz{0.0};        // refresh of the display's mode (0 = unknown)
    std::atomic<bool> g_modeExact{false};     // from the display configuration, not whole hertz
    std::atomic<uint32_t> g_displaySerial{0}; // another display or another mode: one more

    int64_t steadyNs()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

#if defined(_WIN32)
    // d3dkmthk.h (user-mode subset), resolved from gdi32 at run time.
    using D3DKMT_HANDLE = UINT;
    struct D3DKMT_OPENADAPTERFROMHDC
    {
        HDC hDc;
        D3DKMT_HANDLE hAdapter;
        LUID AdapterLuid;
        UINT VidPnSourceId;
    };
    struct D3DKMT_WAITFORVERTICALBLANKEVENT
    {
        D3DKMT_HANDLE hAdapter;
        D3DKMT_HANDLE hDevice;
        UINT VidPnSourceId;
    };
    struct D3DKMT_CLOSEADAPTER
    {
        D3DKMT_HANDLE hAdapter;
    };
    using OpenAdapterFromHdcFn = LONG(APIENTRY *)(D3DKMT_OPENADAPTERFROMHDC *);
    using WaitForVerticalBlankEventFn = LONG(APIENTRY *)(const D3DKMT_WAITFORVERTICALBLANKEVENT *);
    using CloseAdapterFn = LONG(APIENTRY *)(const D3DKMT_CLOSEADAPTER *);

    // Whole hertz, cut off or rounded (59 or 60 for 59.94); 0 = unknown.
    uint32_t modeWholeHz(const wchar_t *device)
    {
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        return EnumDisplaySettingsW(device, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1 ? mode.dmDisplayFrequency : 0u;
    }

    // The exact refresh of the display's mode from the display configuration; 0 = not there, -1 = duplicated displays with different
    // rates (which of them the vblanks come from is not known).
    double modeExactHz(const wchar_t *device)
    {
        UINT32 pathCount = 0, modeCount = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS || pathCount == 0)
            return 0.0;
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
        if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr) != ERROR_SUCCESS)
            return 0.0;
        double found = 0.0;
        for (UINT32 i = 0; i < pathCount; ++i)
        {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
            source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            source.header.size = sizeof(source);
            source.header.adapterId = paths[i].sourceInfo.adapterId;
            source.header.id = paths[i].sourceInfo.id;
            const DISPLAYCONFIG_RATIONAL rate = paths[i].targetInfo.refreshRate;
            if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS || std::wcscmp(source.viewGdiDeviceName, device) != 0 ||
                rate.Numerator == 0u || rate.Denominator == 0u)
                continue;
            const double hz = static_cast<double>(rate.Numerator) / static_cast<double>(rate.Denominator);
            if (found != 0.0 && std::abs(hz - found) > 0.01)
                return -1.0;
            found = hz;
        }
        return found;
    }

    // Another display, another mode on it, or the same one opened again.
    void publishMode(const wchar_t *device, uint32_t wholeHz)
    {
        const double exact = modeExactHz(device);
        g_modeExact.store(exact > 0.0, std::memory_order_relaxed);
        g_modeHz.store(exact > 0.0 ? exact : exact < 0.0 ? 0.0 : static_cast<double>(wholeHz), std::memory_order_relaxed);
        g_displaySerial.fetch_add(1u, std::memory_order_release);
    }

    void vblankThread()
    {
        SetThreadDescription(GetCurrentThread(), L"VsyncThread");
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
        auto openAdapter = gdi ? reinterpret_cast<OpenAdapterFromHdcFn>(GetProcAddress(gdi, "D3DKMTOpenAdapterFromHdc")) : nullptr;
        auto waitVblank = gdi ? reinterpret_cast<WaitForVerticalBlankEventFn>(GetProcAddress(gdi, "D3DKMTWaitForVerticalBlankEvent")) : nullptr;
        auto closeAdapter = gdi ? reinterpret_cast<CloseAdapterFn>(GetProcAddress(gdi, "D3DKMTCloseAdapter")) : nullptr;
        if (!openAdapter || !waitVblank || !closeAdapter)
        {
            std::fprintf(stderr, "[vsync-lock] D3DKMT vblank API unavailable; not locked\n");
            return;
        }
        HMONITOR monitor = nullptr;
        D3DKMT_OPENADAPTERFROMHDC adapter{};
        bool open = false;
        int64_t previous = 0;
        uint32_t sinceCheck = 0u, sinceMode = 0u;
        wchar_t device[CCHDEVICENAME] = {};
        uint32_t wholeHz = 0u;
        for (;;)
        {
            // Follow the window to whichever monitor it is on (checked about once a second).
            if (!open || ++sinceCheck >= 60u)
            {
                sinceCheck = 0u;
                HWND window = static_cast<HWND>(g_window.load(std::memory_order_acquire));
                HMONITOR current = window ? MonitorFromWindow(window, MONITOR_DEFAULTTOPRIMARY)
                                          : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
                if (current != monitor || !open)
                {
                    if (open)
                    {
                        const D3DKMT_CLOSEADAPTER close{adapter.hAdapter};
                        closeAdapter(&close);
                        open = false;
                    }
                    MONITORINFOEXW info{};
                    info.cbSize = sizeof(info);
                    if (GetMonitorInfoW(current, &info))
                    {
                        // At every opening: a display that dropped out for a moment may come back with another mode.
                        std::copy(std::begin(info.szDevice), std::end(info.szDevice), std::begin(device));
                        wholeHz = modeWholeHz(device);
                        publishMode(device, wholeHz);
                        adapter = {};
                        adapter.hDc = CreateDCW(info.szDevice, nullptr, nullptr, nullptr);
                        if (adapter.hDc)
                        {
                            open = openAdapter(&adapter) >= 0;
                            DeleteDC(adapter.hDc);
                        }
                    }
                    monitor = current;
                    previous = 0;
                    g_periodNs.store(0, std::memory_order_release);
                }
                else if (++sinceMode >= 10u)
                {
                    // Another refresh rate chosen while the game runs (looked at every 600 vblanks): the measurement starts anew.
                    sinceMode = 0u;
                    if (const uint32_t now = modeWholeHz(device); now != 0u && now != wholeHz)
                    {
                        wholeHz = now;
                        publishMode(device, wholeHz);
                        previous = 0;
                        g_periodNs.store(0, std::memory_order_release);
                    }
                }
            }
            if (!open)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }
            const D3DKMT_WAITFORVERTICALBLANKEVENT wait{adapter.hAdapter, 0u, adapter.VidPnSourceId};
            if (waitVblank(&wait) < 0)
            {
                const D3DKMT_CLOSEADAPTER close{adapter.hAdapter};
                closeAdapter(&close);
                open = false;
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }
            const int64_t now = steadyNs();
            g_lastVblankNs.store(now, std::memory_order_release);
            if (previous != 0)
            {
                const int64_t interval = now - previous;
                g_periodNs.store(ps2x::hostvsync::smoothedPeriodNs(g_periodNs.load(std::memory_order_relaxed), interval), std::memory_order_release);
            }
            previous = now;
        }
    }
#endif
}

// The game window, so the vblank thread follows the monitor it is on (ps2_runtime.cpp, after InitWindow).
void ps2xHostVsyncSetWindow(void *window) noexcept
{
    g_window.store(window, std::memory_order_release);
}

// The refresh of the display's mode in Hz (0 = unknown) and whether it is exact; the return value changes with the display and its mode.
uint32_t ps2xHostVsyncMode(double &hz, bool &exact) noexcept
{
    const uint32_t serial = g_displaySerial.load(std::memory_order_acquire);
    hz = g_modeHz.load(std::memory_order_relaxed);
    exact = g_modeExact.load(std::memory_order_relaxed);
    return serial;
}

// Keeps the display and the system awake while the game window is open, like PCSX2's "inhibit screensaver". Gamepad
// input does not reset Windows' idle timer, so without this the display turns off after the power plan's timeout and
// every present then stalls for 0.2-0.5 s. This is a request for the calling thread only and changes no power setting,
// so call it from the window thread, which lives as long as the window. Windows only; a no-op elsewhere.
void ps2xHostKeepDisplayAwake(bool on) noexcept
{
#if defined(_WIN32)
    const EXECUTION_STATE flags = on ? (ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED) : ES_CONTINUOUS;
    if (SetThreadExecutionState(flags) == 0 && on)
        std::fprintf(stderr, "[display] SetThreadExecutionState failed: the display may turn off while only a gamepad is used\n");
#else
    (void)on;
#endif
}

// The last vblank of the game window's monitor and its refresh period, on the steady_clock time base. Returns false
// while there is no recent measurement (thread starting, monitor switch, no D3DKMT).
bool ps2xHostVsync(std::chrono::steady_clock::time_point &lastVblank, std::chrono::nanoseconds &period) noexcept
{
#if defined(_WIN32)
    if (!g_threadStarted.exchange(true))
        std::thread(vblankThread).detach();
    const int64_t last = g_lastVblankNs.load(std::memory_order_acquire);
    const int64_t periodNs = g_periodNs.load(std::memory_order_acquire);
    if (last == 0 || periodNs == 0 || steadyNs() - last > 100000000)
        return false;
    lastVblank = std::chrono::steady_clock::time_point(std::chrono::nanoseconds(last));
    period = std::chrono::nanoseconds(periodNs);
    // PS2X_VSYNC_TEST_MULTIPLY=<n> (tests): report an n times faster display (60 Hz -> 120/240 Hz) with vblanks between
    // the real ones, to exercise the lock's multiple-of-60 path on a 60 Hz monitor.
    static const int64_t multiply = []
    {
        const char *value = std::getenv("PS2X_VSYNC_TEST_MULTIPLY");
        return value ? std::max<int64_t>(1, std::atoll(value)) : 1;
    }();
    if (multiply > 1)
    {
        period = std::chrono::nanoseconds(periodNs / multiply);
        lastVblank += period * ((steadyNs() - last) / period.count());
    }
    return true;
#else
    (void)lastVblank;
    (void)period;
    return false;
#endif
}
