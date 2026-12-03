// The native renderer's own present on the SDL3 host window (n3 S4, PS2X_HOST_WINDOW=sdl3 with native-*): the
// window's surface on the device, the fit rectangle, the vsync setting and the PS2X_FRAME_TIMES rows. Runs on the GS
// worker only (NativeBackend), so nothing here is shared with another thread except the host window's area atomics.
#pragma once

#include "render_device.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>

struct HostNativeWindow;
struct PresentationFrame;

namespace toa::render
{
    // n3 S5c: the host UI's overlay mailbox. The main thread (src/host_ui.cpp) hands over each frame's overlay, or
    // nullptr when it draws nothing; the GS worker's presents draw the latest one. Only the latest is kept: an older
    // list is dropped (freed by whichever side drops the last reference, never inside the lock), and neither side waits
    // for the other beyond a pointer swap.
    void overlaySubmit(std::shared_ptr<const OverlayList> list);
    std::shared_ptr<const OverlayList> overlayLatest();

    class NativePresenter
    {
    public:
        explicit NativePresenter(Device &device) : m_device(device) {}
        ~NativePresenter();
        NativePresenter(const NativePresenter &) = delete;
        NativePresenter &operator=(const NativePresenter &) = delete;

        // The window's surface and swapchain objects; false (said once) leaves the main loop presenting.
        bool attach(const HostNativeWindow &window);
        void detach();
        bool attached() const { return m_attached; }
        // One field: `frame` (the merged picture, empty when the CRTC shows nothing) into the window. field = the
        // fields presented so far, for the FRAME_TIMES row; vsyncTick = the request's (its field end: field_age_ms). A minimized or empty window skips (no row). between: an
        // in-between image of PS2X_FRAME_RATE (h1), its row marked new_source = 1 with the field of the real one after it.
        void present(const PresentationFrame &frame, uint64_t field, uint64_t vsyncTick, bool between = false);
        // n3 S4b: the field merged on the GPU (Device::presentMerged) into the window; `merge` gets the window's area,
        // fit and vsync here. Skips as present() does.
        void presentMerged(PresentMerge &merge, uint64_t field, uint64_t vsyncTick, bool between = false);
        // PS2X_FRAME_HASH=1: the rows hash the picture, which the GPU merge does not bring back.
        bool hashing() const { return m_hash; }

    private:
        // The window's area and the fit rectangle in it; false when minimized or empty.
        bool fit(uint32_t &areaWidth, uint32_t &areaHeight, Rect &dst) const;
        void writeRow(const uint8_t *pixels, uint32_t width, uint32_t height, uint64_t field, std::chrono::steady_clock::time_point issued,
                      std::chrono::steady_clock::time_point fieldEnd, std::chrono::steady_clock::time_point started,
                      std::chrono::steady_clock::time_point ended, bool between);

        Device &m_device;
        bool m_attached = false;
        uint32_t m_vsync = 0;
        bool m_failLogged = false;
        // PS2X_FRAME_TIMES (the main loop's file is skipped while the backend presents by itself).
        std::FILE *m_times = nullptr;
        bool m_hash = false; // PS2X_FRAME_HASH=1
        bool m_hadHash = false;
        uint64_t m_lastHash = 0;
        uint32_t m_lastWidth = 0, m_lastHeight = 0;
        std::chrono::steady_clock::time_point m_start{}, m_lastPresent{};
        std::chrono::steady_clock::time_point m_lastShown{}; // the texture network's paced runner (texUpscalePresented)
        void notePresented(std::chrono::steady_clock::time_point ended);
    };
}
