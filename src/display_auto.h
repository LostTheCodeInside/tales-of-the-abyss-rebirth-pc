#pragma once
// "Auto (monitor)" for [Display] Scale and FrameRate (disp-auto): the internal resolution and the high frame rate that suit a
// monitor, from its pixel height and refresh rate. Header-only and shared by toa.exe (src/main.cpp) and the launcher, so both
// pick the same values. The formulas are plain functions (tested by display_auto_test.cpp); the
// monitor query is per platform (Windows here, macOS through SDL3 in main.cpp, Linux: none).
#include <cstdint>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cwchar>
#include <vector>
#endif

namespace toa::display_auto
{
    // The smallest internal resolution step s (the PS2 picture is 448 lines high) with 448 * s >= the monitor's height in pixels,
    // within 1..6: 720 -> 2, 1080 -> 3, 1440 -> 4, 2160 -> 5. 0 or less (no monitor): 1.
    inline int scaleForHeight(int heightPixels)
    {
        if (heightPixels <= 0)
            return 1;
        int scale = (heightPixels + 447) / 448;
        if (scale < 1)
            scale = 1;
        if (scale > 6)
            scale = 6;
        return scale;
    }

    // The largest of 60 / 120 / 144 / 240 that is at most the refresh rate plus half a hertz (59.94 -> 60, 143.9 -> 144, 144.475 ->
    // 144, 165 -> 144, 360 -> 240). Below 59.5 Hz (or unknown): 60, which is PS2X_FRAME_RATE left unset.
    inline int frameRateForHz(double hz)
    {
        constexpr int kSteps[] = {240, 144, 120, 60};
        if (!(hz > 0.0))
            return 60;
        for (const int step : kSteps)
            if (static_cast<double>(step) <= hz + 0.5)
                return step;
        return 60;
    }

    struct Monitor
    {
        bool ok = false;
        int width = 0;   // pixels
        int height = 0;
        double hz = 0.0; // refresh rate (fractional where the system tells it)
    };

#if defined(_WIN32)
    // The monitor `window` is on (the primary monitor when null): its current mode. The refresh rate comes from the display
    // configuration (a rational: 144.475 Hz stays 144.475); EnumDisplaySettings, which reports an integer that can be the truncated
    // value (119 for 119.88), is the fallback and is read as that integer + 0.5.
    inline Monitor detectMonitor(HWND window = nullptr)
    {
        Monitor result;
        const HMONITOR monitor = window ? MonitorFromWindow(window, MONITOR_DEFAULTTOPRIMARY)
                                        : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFOEXW info{};
        info.cbSize = sizeof(info);
        if (!monitor || !GetMonitorInfoW(monitor, &info))
            return result;
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        if (!EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode) || mode.dmPelsWidth == 0 || mode.dmPelsHeight == 0)
            return result;
        result.width = static_cast<int>(mode.dmPelsWidth);
        result.height = static_cast<int>(mode.dmPelsHeight);
        result.hz = mode.dmDisplayFrequency > 1 ? static_cast<double>(mode.dmDisplayFrequency) + 0.5 : 0.0;
        // The exact rate: the active path whose source is this monitor's GDI device.
        UINT32 pathCount = 0, modeCount = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) == ERROR_SUCCESS && pathCount != 0)
        {
            std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
            std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
            if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr) == ERROR_SUCCESS)
            {
                for (UINT32 i = 0; i < pathCount; ++i)
                {
                    DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
                    source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                    source.header.size = sizeof(source);
                    source.header.adapterId = paths[i].sourceInfo.adapterId;
                    source.header.id = paths[i].sourceInfo.id;
                    if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS)
                        continue;
                    if (wcscmp(source.viewGdiDeviceName, info.szDevice) != 0)
                        continue;
                    const DISPLAYCONFIG_RATIONAL rate = paths[i].targetInfo.refreshRate;
                    if (rate.Denominator != 0u && rate.Numerator != 0u)
                        result.hz = static_cast<double>(rate.Numerator) / static_cast<double>(rate.Denominator);
                    break;
                }
            }
        }
        result.ok = true;
        return result;
    }
#endif

    struct Resolved
    {
        Monitor monitor;
        int scale = 1;      // Display.Scale auto
        int frameRate = 60; // Display.FrameRate auto (60 = PS2X_FRAME_RATE unset)
    };

    inline Resolved resolve(const Monitor &monitor)
    {
        Resolved out;
        out.monitor = monitor;
        if (monitor.ok)
        {
            out.scale = scaleForHeight(monitor.height);
            out.frameRate = frameRateForHz(monitor.hz);
        }
        return out;
    }
} // namespace toa::display_auto
