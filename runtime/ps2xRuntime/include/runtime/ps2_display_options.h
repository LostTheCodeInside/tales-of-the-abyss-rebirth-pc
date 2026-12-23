#pragma once

#include <cstdint>
#include <vector>

namespace ps2_host_display
{
    void setAspect(float aspect);
    float aspect();
    // An upper bound for aspect() while > 0 (skits at 16:9 under a wider wide view, the boot logos at 4:3), 0 = none. aspectCap() for the
    // presenters that keep their own ratio (the PCSX2 GS library).
    void setAspectCap(float cap);
    float aspectCap();
    void setFitWindow(bool enabled);
    void setStartMaximized(bool enabled);
    // Borderless fullscreen at start (like F11): the old [Display] Fullscreen=1.
    void setStartFullscreen(bool enabled);
    // [Display] Mode: how the game window starts and what F11 switches to from a window (windowed: F11 goes to borderless).
    // Exclusive asks for DXGI exclusive full screen at the desktop's current mode; where that is not available (today:
    // always, see ps2_runtime.cpp exclusiveFullscreenNote) the window is borderless and the log says so once.
    enum class ScreenMode { Windowed, Borderless, Exclusive };
    void setScreenMode(ScreenMode mode);
    // Game frames for the FPS overlay (F3): the port calls this once per iteration of the game's main loop.
    void noteGameFrame();
    // A line shown on screen (top left) until replaced or cleared with an empty string, e.g. "capturing profile".
    void setOverlayNote(const char *text);
    // The FPS overlay's latest once-per-second line ("Jogo N FPS | Tela N | Velocidade N% | pior quadro N ms"), and
    // a counter that changes each time it is refreshed.
    const char *fpsLine(unsigned &serial);
    // native-overlay (2026-11-19): the native renderer presenting on the host window by itself (n3 S4) counts each
    // image it shows here (GS worker); the FPS overlay counts these as that renderer's presents.
    void noteSelfPresent();
    // The FPS overlay's line while F3 shows it, else nullptr: for that renderer, which draws the line on its own
    // present. The copy is the calling thread's, valid until its next call.
    const char *fpsOverlayText();
    // The native renderer's GPU time so far (the sum of its timed submissions, ns), told at its presents while its
    // GPU timestamps are on; the FPS bar then shows the GPU ms per shown image. Never called: no GPU field.
    void noteGpuTime(uint64_t totalNs);
    // The FPS bar's VRAM field: true while F3 shows the bar (the renderer then asks its device at most once a second);
    // noteVramMB tells the GPU memory this process uses (MB; 0 = no source, the field is left out).
    bool fpsBarVisible();
    void noteVramMB(uint64_t mb);

    // One record per real present (after the swap): host time (steady_clock, seconds since its epoch), the emulated
    // field (vsync tick), the GS image sequence shown (a new image or the previous one again) and the game-frame count.
    struct PresentRecord
    {
        double hostSeconds;
        uint64_t field;
        uint64_t imageSequence;
        uint64_t gameFrames;
    };
    // Copies the records made at or after `sinceHostSeconds` (a ring of the last 65536) into `out`.
    void copyPresents(double sinceHostSeconds, std::vector<PresentRecord> &out);
}
