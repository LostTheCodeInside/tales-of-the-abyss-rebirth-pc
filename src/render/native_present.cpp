#include "native_present.h"
#include "gs_tex_upscale.h"
#include "native_frame_timing.h"

#include "ps2_fps_bar.h"
#include "ps2_host_backend.h"
#include "runtime/gs/gs_threaded_backend.h"
#include "runtime/gs/gs_types.h"
#include "runtime/ps2_display_options.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>

namespace toa::render
{
    namespace
    {
        std::mutex g_overlayMutex;
        std::shared_ptr<const OverlayList> g_overlay; // guarded by g_overlayMutex

        // native-overlay (2026-11-19): the F3 FPS bar drawn on the native renderer's own present, since that
        // renderer presents the host window by itself and the runtime's text never reaches it. The rectangles come
        // from ps2_fps_bar.h (the same bar in every renderer), each one a solid quad over a 2x2 white texture, so it
        // stays sharp with any sampler.
        constexpr uint64_t kFpsTextureId = (uint64_t(1) << 63) | 0x465053u; // far above the host's small ids

        struct FpsOverlayCache
        {
            std::mutex mutex;
            std::shared_ptr<const OverlayList> host, merged; // guarded by mutex
            std::string text;
            uint32_t areaWidth = 0, areaHeight = 0;
            std::shared_ptr<const std::vector<uint8_t>> white;
        };
        FpsOverlayCache g_fps;

        // The FPS bar's VRAM field: the device's own-memory use, asked at a shown present while the bar is on, at most once
        // a second (whichever present thread gets there first).
        std::atomic<int64_t> g_vramAskedNs{0};
        void noteVram(const Device &device, std::chrono::steady_clock::time_point now)
        {
            if (!ps2_host_display::fpsBarVisible())
                return;
            const int64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
            int64_t last = g_vramAskedNs.load(std::memory_order_relaxed);
            if (ns - last < 1000000000 || !g_vramAskedNs.compare_exchange_strong(last, ns, std::memory_order_relaxed))
                return;
            ps2_host_display::noteVramMB(device.localMemoryUsedMB());
        }

        void addRect(OverlayList &list, float x0, float y0, float x1, float y1, uint32_t color)
        {
            const uint32_t base = static_cast<uint32_t>(list.vertices.size()) - list.commands.back().vertexOffset;
            list.vertices.push_back({x0, y0, 0.5f, 0.5f, color});
            list.vertices.push_back({x1, y0, 0.5f, 0.5f, color});
            list.vertices.push_back({x1, y1, 0.5f, 0.5f, color});
            list.vertices.push_back({x0, y1, 0.5f, 0.5f, color});
            for (const uint32_t i : {0u, 1u, 2u, 0u, 2u, 3u})
                list.indices.push_back(static_cast<uint16_t>(base + i));
            list.commands.back().indexCount += 6u;
        }

        // The host's list (or none) with the FPS line added; nullptr when the line does not fit a list.
        std::shared_ptr<const OverlayList> withFpsLine(const std::shared_ptr<const OverlayList> &host, const char *text,
                                                       uint32_t areaWidth, uint32_t areaHeight)
        {
            std::lock_guard<std::mutex> lock(g_fps.mutex);
            if (g_fps.merged && g_fps.host == host && g_fps.text == text && g_fps.areaWidth == areaWidth &&
                g_fps.areaHeight == areaHeight)
                return g_fps.merged;
            auto list = host ? std::make_shared<OverlayList>(*host) : std::make_shared<OverlayList>();
            if (!host || list->displayWidth <= 0.0f || list->displayHeight <= 0.0f)
            {
                list->displayX = list->displayY = 0.0f;
                list->displayWidth = static_cast<float>(areaWidth);
                list->displayHeight = static_cast<float>(areaHeight);
            }
            if (!g_fps.white)
                g_fps.white = std::make_shared<const std::vector<uint8_t>>(16u, uint8_t(255));
            bool known = false;
            for (const OverlayTexture &t : list->textures)
                known = known || t.id == kFpsTextureId;
            if (!known)
                list->textures.push_back({kFpsTextureId, 1u, 2u, 2u, g_fps.white});
            // Pixels -> display units (the list's area stretches over the whole window area).
            const float sx = list->displayWidth / static_cast<float>(areaWidth);
            const float sy = list->displayHeight / static_cast<float>(areaHeight);
            const float ox = list->displayX, oy = list->displayY;
            OverlayCommand command{};
            command.clip[0] = ox;
            command.clip[1] = oy;
            command.clip[2] = ox + list->displayWidth;
            command.clip[3] = oy + list->displayHeight;
            command.texture = kFpsTextureId;
            command.indexOffset = static_cast<uint32_t>(list->indices.size());
            command.vertexOffset = static_cast<uint32_t>(list->vertices.size());
            list->commands.push_back(command);
            // Window pixels -> display units; each edge rounded to the list's own pixel grid by the scale above.
            ps2_fps_bar::layout(text, static_cast<int>(areaWidth), static_cast<int>(areaHeight),
                                [&](int x0, int y0, int x1, int y1, ps2_fps_bar::Kind kind)
                                {
                                    const uint32_t rgb = kind == ps2_fps_bar::Kind::Box ? ps2_fps_bar::kBoxRgb
                                                         : kind == ps2_fps_bar::Kind::Border ? ps2_fps_bar::kBorderRgb
                                                                                             : ps2_fps_bar::kTextRgb;
                                    // 0xRRGGBB -> the list's packed colour (alpha in the top byte, red in the low one)
                                    const uint32_t color = 0xFF000000u | ((rgb & 0xFFu) << 16u) | (rgb & 0xFF00u) | (rgb >> 16u);
                                    addRect(*list, ox + static_cast<float>(x0) * sx, oy + static_cast<float>(y0) * sy,
                                            ox + static_cast<float>(x1) * sx, oy + static_cast<float>(y1) * sy, color);
                                });
            if (list->commands.back().vertexOffset + 65536u < list->vertices.size() + 1u || !overlayValid(*list))
                return host; // over a limit: the host's list as it was
            g_fps.host = host;
            g_fps.text = text;
            g_fps.areaWidth = areaWidth;
            g_fps.areaHeight = areaHeight;
            g_fps.merged = std::move(list);
            return g_fps.merged;
        }

        // The overlay of a present: the host's latest list, with the FPS line while F3 shows it.
        std::shared_ptr<const OverlayList> overlayForPresent(uint32_t areaWidth, uint32_t areaHeight)
        {
            std::shared_ptr<const OverlayList> host = overlayLatest();
            const char *text = ps2_host_display::fpsOverlayText();
            if (!text || !*text || !areaWidth || !areaHeight)
                return host;
            return withFpsLine(host, text, areaWidth, areaHeight);
        }
        int envInt(const char *name, int fallback)
        {
            const char *value = std::getenv(name);
            return value && *value ? std::atoi(value) : fallback;
        }

        // The main loop's PS2X_FRAME_HASH hash (ps2_runtime.cpp), so the image_changed column means the same in both
        // files.
        uint64_t imageHash(const uint8_t *pixels, uint32_t width, uint32_t height)
        {
            const auto mix = [](uint32_t value)
            {
                value ^= value >> 16u;
                value *= 0x7feb352du;
                value ^= value >> 15u;
                value *= 0x846ca68bu;
                return value ^ (value >> 16u);
            };
            uint32_t sum = 0u, hashXor = 0u;
            for (uint32_t i = 0u; i < width * height; ++i)
            {
                uint32_t pixel;
                std::memcpy(&pixel, pixels + static_cast<size_t>(i) * 4u, sizeof(pixel));
                const uint32_t value = mix(pixel ^ mix(i + 1u));
                sum += value;
                hashXor ^= mix(value ^ 0x9e3779b9u);
            }
            return static_cast<uint64_t>(sum) | (static_cast<uint64_t>(hashXor) << 32u);
        }

        // PS2X_ASPECT (toa.ini [Display] Aspect), read as gs_pcsx2_backend.cpp reads it for PCSX2's GS: "stretch" fills
        // the window, "16:9", anything else 4:3. Unset: the display state as before (4:3). Read once, at the first
        // attach; the fit below reads g_stretch on the GS thread.
        std::atomic<bool> g_stretch{false};
        void applyAspectEnv()
        {
            static std::once_flag once;
            std::call_once(once, []
                           {
                               const char *value = std::getenv("PS2X_ASPECT");
                               if (!value || !*value)
                                   return;
                               const std::string mode(value);
                               const bool stretch = mode == "stretch", wide = mode == "16:9";
                               ps2_host_display::setFitWindow(stretch);
                               if (!stretch)
                                   ps2_host_display::setAspect(wide ? 16.0f / 9.0f : 4.0f / 3.0f);
                               g_stretch.store(stretch, std::memory_order_relaxed);
                               std::fprintf(stderr, "[native] aspect ratio: %s (PS2X_ASPECT)\n",
                                            stretch ? "stretch" : wide ? "16:9" : "4:3"); });
        }
    }

    NativePresenter::~NativePresenter()
    {
        detach();
        if (m_times)
            std::fclose(m_times);
    }

    bool NativePresenter::attach(const HostNativeWindow &window)
    {
        detach();
        applyAspectEnv();
        PresentWindow target;
        if (window.kind == HostNativeWindow::Kind::Win32)
            target.kind = PresentWindow::Kind::Win32;
        else if (window.kind == HostNativeWindow::Kind::X11)
            target.kind = PresentWindow::Kind::X11;
        target.window = window.window;
        target.display = window.display;
        if (window.kind == HostNativeWindow::Kind::Cocoa && window.display)
        {
            target.kind = PresentWindow::Kind::Metal; // macOS: the Metal view's CAMetalLayer
            target.window = window.display;
            target.display = 0;
        }
        if (target.kind == PresentWindow::Kind::Unknown || !m_device.presentSupported() || !m_device.attachPresent(target))
        {
            const std::string error = m_device.error();
            std::fprintf(stderr, "[gs] native: no present on the host window (%s); the main loop presents\n",
                         target.kind == PresentWindow::Kind::Unknown ? "not a Win32, X11 or Metal window"
                         : error.empty()                             ? "the device has no present"
                                                                     : error.c_str());
            return false;
        }
#if defined(_WIN32) || defined(__APPLE__)
        // as GSPcsx2Backend: mailbox (vk_device.cpp falls back to FIFO when the surface offers no mailbox; the swapchain
        // line logs the mode it took)
        constexpr int kDefaultVsync = 2;
#else
        constexpr int kDefaultVsync = 0; // as GSPcsx2Backend: no wait (the compositor shows the latest image)
#endif
        m_vsync = static_cast<uint32_t>(std::clamp(envInt("PS2X_PCSX2_VSYNC", kDefaultVsync), 0, 2));
        if (!m_times)
        {
            if (const char *path = std::getenv("PS2X_FRAME_TIMES"); path && *path)
            {
                m_times = std::fopen(path, "w");
                if (m_times)
                    std::fputs("seconds,field,source_sequence,render_revision,new_source,interval_ms,submit_ms,swap_ms,shared,"
                               "hash_valid,image_hash,image_changed,slot_ms,retire_ms,acquire_ms,queue_ms,qsubmit_ms,qpresent_ms,vsync_age_ms,"
                               "field_age_ms,qpresent_cpu_ms\n",
                               m_times);
                else
                    std::fprintf(stderr, "[gs] native: cannot write frame times: %s\n", path);
            }
            const char *hash = std::getenv("PS2X_FRAME_HASH");
            m_hash = hash && *hash == '1';
            m_start = std::chrono::steady_clock::now();
        }
        m_attached = true;
        std::fprintf(stderr, "[gs] native: presenting on the host window (PS2X_PCSX2_VSYNC=%u)\n", m_vsync);
        return true;
    }

    void NativePresenter::detach()
    {
        if (!m_attached)
            return;
        m_device.detachPresent();
        m_attached = false;
    }

    bool NativePresenter::fit(uint32_t &areaWidth, uint32_t &areaHeight, Rect &dst) const
    {
        const HostPresentArea area = hostWindowPresentArea();
        if (area.minimized || area.width <= 0 || area.height <= 0)
            return false; // no acquire, no present (the field still counts)
        // The fit of the main loop's DrawTexturePro (ps2_runtime.cpp): the display aspect (the window's own with
        // [Display] FitWindow), centred, the rest black. Stretch (PS2X_ASPECT): the whole area, its size now.
        const float aspect = g_stretch.load(std::memory_order_relaxed) ? 0.0f : ps2_host_display::aspect();
        float dstW = static_cast<float>(area.width), dstH = static_cast<float>(area.height);
        if (aspect > 0.0f)
        {
            dstH = dstW / aspect;
            if (dstH > static_cast<float>(area.height))
            {
                dstH = static_cast<float>(area.height);
                dstW = dstH * aspect;
            }
        }
        areaWidth = static_cast<uint32_t>(area.width);
        areaHeight = static_cast<uint32_t>(area.height);
        const int32_t x0 = static_cast<int32_t>(std::lround((static_cast<float>(area.width) - dstW) * 0.5f));
        const int32_t y0 = static_cast<int32_t>(std::lround((static_cast<float>(area.height) - dstH) * 0.5f));
        dst = {x0, y0, std::min(area.width, x0 + static_cast<int32_t>(std::lround(dstW))),
               std::min(area.height, y0 + static_cast<int32_t>(std::lround(dstH)))};
        return true;
    }

    void overlaySubmit(std::shared_ptr<const OverlayList> list)
    {
        {
            std::lock_guard<std::mutex> lock(g_overlayMutex);
            g_overlay.swap(list);
        }
        // `list` now holds the dropped one; its last reference (if this is it) goes here, outside the lock.
    }

    std::shared_ptr<const OverlayList> overlayLatest()
    {
        std::lock_guard<std::mutex> lock(g_overlayMutex);
        return g_overlay;
    }

    void NativePresenter::present(const PresentationFrame &frame, uint64_t field, uint64_t vsyncTick, bool between)
    {
        if (!m_attached || !frame || frame.pixels.size() < static_cast<size_t>(frame.width) * frame.height * 4u)
            return; // nothing shown: the window keeps its last image
        PresentFrame out;
        if (!fit(out.areaWidth, out.areaHeight, out.dst))
            return;
        out.rgba = frame.pixels.data();
        out.width = frame.width;
        out.height = frame.height;
        out.vsync = m_vsync;
        const std::shared_ptr<const OverlayList> overlay = overlayForPresent(out.areaWidth, out.areaHeight); // held over the present
        out.overlay = overlay.get();
        // Read before the present: a field the EE ends while it runs belongs to the next one.
        const auto issued = GSThreadedBackend::LastVSyncIssued();
        const auto fieldEnd = GSThreadedBackend::FieldEnd(vsyncTick);
        const auto started = std::chrono::steady_clock::now();
        const PresentResult result = m_device.present(out);
        const auto ended = std::chrono::steady_clock::now();
        if (result == PresentResult::Failed)
        {
            // The window stays as it is; the game goes on (a lost device fails the renderer on its next submit).
            if (!m_failLogged)
                std::fprintf(stderr, "[gs] native: present failed (%s); later failures are not logged\n", m_device.error().c_str());
            m_failLogged = true;
            return;
        }
        if (result == PresentResult::Shown)
        {
            ps2_host_display::noteSelfPresent();
            if (const NativeGpuTiming &g = nativeGpuTiming(); g.state.load(std::memory_order_relaxed) == 1)
                ps2_host_display::noteGpuTime(g.ns.load(std::memory_order_relaxed)); // the FPS bar's GPU field
            noteVram(m_device, ended);
            notePresented(ended);
        }
        if (result == PresentResult::Shown)
            writeRow(frame.pixels.data(), frame.width, frame.height, field, issued, fieldEnd, started, ended, between);
    }

    void NativePresenter::presentMerged(PresentMerge &merge, uint64_t field, uint64_t vsyncTick, bool between)
    {
        if (!m_attached || !merge.width || !merge.height || !fit(merge.areaWidth, merge.areaHeight, merge.dst))
            return;
        merge.vsync = m_vsync;
        const std::shared_ptr<const OverlayList> overlay = overlayForPresent(merge.areaWidth, merge.areaHeight); // held over the present
        merge.overlay = overlay.get();
        // Read before the present: a field the EE ends while it runs belongs to the next one.
        const auto issued = GSThreadedBackend::LastVSyncIssued();
        const auto fieldEnd = GSThreadedBackend::FieldEnd(vsyncTick);
        const auto started = std::chrono::steady_clock::now();
        const PresentResult result = m_device.presentMerged(merge);
        const auto ended = std::chrono::steady_clock::now();
        if (result == PresentResult::Failed)
        {
            if (!m_failLogged)
                std::fprintf(stderr, "[gs] native: present failed (%s); later failures are not logged\n", m_device.error().c_str());
            m_failLogged = true;
            return;
        }
        if (result == PresentResult::Shown)
        {
            ps2_host_display::noteSelfPresent();
            if (const NativeGpuTiming &g = nativeGpuTiming(); g.state.load(std::memory_order_relaxed) == 1)
                ps2_host_display::noteGpuTime(g.ns.load(std::memory_order_relaxed)); // the FPS bar's GPU field
            noteVram(m_device, ended);
            notePresented(ended);
        }
        if (result == PresentResult::Shown)
            writeRow(nullptr, merge.width, merge.height, field, issued, fieldEnd, started, ended, between);
    }

    void NativePresenter::notePresented(std::chrono::steady_clock::time_point ended)
    {
        // Every shown present (not only with PS2X_FRAME_TIMES): the interval feeds the texture network's frame budget.
        const double interval = m_lastShown.time_since_epoch().count() ? std::chrono::duration<double, std::milli>(ended - m_lastShown).count() : 0.0;
        m_lastShown = ended;
        texUpscalePresented(interval);
    }

    void NativePresenter::writeRow(const uint8_t *pixels, uint32_t width, uint32_t height, uint64_t field,
                                   std::chrono::steady_clock::time_point issued, std::chrono::steady_clock::time_point fieldEnd,
                                   std::chrono::steady_clock::time_point started, std::chrono::steady_clock::time_point ended, bool between)
    {
        if (!m_times)
            return;
        const double seconds = std::chrono::duration<double>(ended - m_start).count();
        const double interval = m_lastPresent.time_since_epoch().count() ? std::chrono::duration<double, std::milli>(ended - m_lastPresent).count() : 0.0;
        const double swap = std::chrono::duration<double, std::milli>(ended - started).count();
        m_lastPresent = ended;
        uint64_t hash = 0;
        int changed = -1;
        if (m_hash && pixels)
        {
            hash = imageHash(pixels, width, height);
            changed = (!m_hadHash || hash != m_lastHash || width != m_lastWidth || height != m_lastHeight) ? 1 : 0;
            m_hadHash = true;
            m_lastHash = hash;
            m_lastWidth = width;
            m_lastHeight = height;
        }
        const Device::PresentPhases ph = m_device.presentPhases();
        // The game thread's last field end before this present (read just before it started) -> its start; -1 before the
        // first.
        // new_source: -1 a field's present, 1 an in-between image (PS2X_FRAME_RATE, h1; pacecheck counts it as a pass).
        const double vsyncAge = issued.time_since_epoch().count() ? std::chrono::duration<double, std::milli>(started - issued).count() : -1.0;
        // field_age_ms: the presented field's own end (its request's vsync tick) -> the present's start; -1 when that
        // field's end is no longer kept (over 16 fields back) or not yet written. Differs from vsync_age_ms when the EE
        // ended a later field before this present started (the GS thread a field or more behind).
        // qpresent_cpu_ms: the present thread's CPU time inside the queue present (vkQueuePresentKHR / IDXGISwapChain
        // Present): near qpresent_ms = driver work, near 0 = a wait; -1 where not measured.
        const double fieldAge = fieldEnd.time_since_epoch().count() ? std::chrono::duration<double, std::milli>(started - fieldEnd).count() : -1.0;
        std::fprintf(m_times, "%.6f,%llu,%llu,0,%d,%.4f,%.4f,%.4f,0,%d,%llu,%d,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f\n", seconds,
                     static_cast<unsigned long long>(field), static_cast<unsigned long long>(field), between ? 1 : -1, interval, ph.submit, swap,
                     m_hash && pixels ? 1 : 0, static_cast<unsigned long long>(hash), changed, ph.slot, ph.retire, ph.acquire, ph.queue, ph.queueSubmit,
                     ph.queuePresent, vsyncAge, fieldAge, ph.queuePresentCpu);
    }
}
