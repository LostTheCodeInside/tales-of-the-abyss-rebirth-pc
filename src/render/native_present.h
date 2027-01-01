// The native renderer's own present on the SDL3 host window (n3 S4, PS2X_HOST_WINDOW=sdl3 with native-*): the
// window's surface on the device, the fit rectangle, the vsync setting and the PS2X_FRAME_TIMES rows. Runs on the GS
// worker only (NativeBackend), so nothing here is shared with another thread except the host window's area atomics.
#pragma once

#include "render_device.h"
#include "runtime/ps2_movie_view.h"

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
    // The in-game settings panel (overlay-1212), main thread. While on, every present notes its window area and draws the
    // panel's list (display = that area in pixels) over the host's, under the FPS line. Off (the default) costs a
    // present one relaxed load and changes nothing.
    void panelSet(bool on);
    void panelSubmit(std::shared_ptr<const OverlayList> list);
    bool panelArea(uint32_t &width, uint32_t &height); // the last present's area since panelSet(true); false: none yet
    // The small map of towns and dungeons, the same way under the panel's list; main thread.
    void mapSet(bool on);
    void mapSubmit(std::shared_ptr<const OverlayList> list);
    bool mapArea(uint32_t &width, uint32_t &height);
    // play-hang-1221: presents so far that carried the panel's list and were Shown (a submit is seen once this moves past it).
    uint64_t panelShownCount();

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
        // GS thread, the EE held: the last picture again with the current overlay (no timing row, no texture budget):
        // the warp ring's newest picture when the last one shown was the warp's, else the CPU path's last picture.
        // False when the last picture was a plain GPU merge (the back end merges it again from its targets).
        bool representLast();
        // blink-1222: the last present came from the warp's ring: its newest picture is the one on the screen.
        bool lastFromRing() const { return m_haveMerge && m_lastWarp; }
        // PS2X_FRAME_HASH=1: the rows hash the picture, which the GPU merge does not bring back.
        bool hashing() const { return m_hash; }
        // The rows of a movie that plays now (count 0: none). The back end merges only these (presentMerged's height
        // then is theirs); the CPU path's picture is cut in present(). width x height: the picture's (a stopped movie's
        // rows stay while it keeps a movie frame's layout and nothing new is drawn, ps2_movie_view::Reader).
        ps2_movie_view::Rows movieRows(uint64_t vsyncTick, uint32_t width, uint32_t height) { return m_movieNow = m_movie.read(vsyncTick, width, height, m_draws); }
        // The renderer's draw count so far, noted by the back end before each picture (movieRows).
        void noteDraws(uint64_t draws) { m_draws = draws; }

    private:
        // The window's area and the fit rectangle in it; false when minimized or empty.
        bool fit(uint32_t &areaWidth, uint32_t &areaHeight, Rect &dst) const;
        void writeRow(const uint8_t *pixels, uint32_t width, uint32_t height, uint64_t field, std::chrono::steady_clock::time_point issued,
                      std::chrono::steady_clock::time_point fieldEnd, std::chrono::steady_clock::time_point started,
                      std::chrono::steady_clock::time_point ended, bool between);

        Device &m_device;
        ps2_movie_view::Reader m_movie;
        ps2_movie_view::Rows m_movieNow; // movieRows() of the picture being presented
        uint64_t m_draws = 0;            // noteDraws()
        float m_movieAspect = 0.0f; // the shape of the movie picture last presented or kept for the warp; 0: the game's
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
        // The last GPU merge's geometry (circuits cleared: their targets may be gone by a re-present) and whether the
        // last shown picture was the warp's (warp 2); the CPU path's last picture.
        PresentMerge m_lastMerge{};
        bool m_haveMerge = false, m_lastWarp = false;
        std::vector<uint8_t> m_lastPixels;
        uint32_t m_lastPixW = 0, m_lastPixH = 0;
    };
}
