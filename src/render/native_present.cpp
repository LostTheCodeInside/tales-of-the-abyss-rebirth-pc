#include "native_present.h"
#include "gs_tex_upscale.h"
#include "native_frame_timing.h"
#include "warp_show_link.h"

#include "ps2_fps_bar.h"
#include "ps2_save_icon.h"
#include "ps2_host_backend.h"
#include "runtime/gs/gs_threaded_backend.h"
#include "runtime/gs/gs_types.h"
#include "runtime/gs/present_stats.h" // logOn(): PS2X_PRESENT_LOG
#include "runtime/ps2_display_options.h"
#include "runtime/ps2_widescreen.h"
#include "runtime/ps2_save_state.h"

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

        // The save icon (ps2_save_icon.h) over the list, while a state file is written. It moves, so it is
        // built for each present (some thousand small rectangles) and not kept.
        constexpr uint64_t kSaveIconTextureId = (uint64_t(1) << 63) | 0x534156u;
        std::shared_ptr<const OverlayList> withSaveIcon(const std::shared_ptr<const OverlayList> &host, uint32_t areaWidth,
                                                        uint32_t areaHeight)
        {
            static const std::shared_ptr<const std::vector<uint8_t>> white = std::make_shared<const std::vector<uint8_t>>(16u, uint8_t(255));
            static const auto start = std::chrono::steady_clock::now();
            auto list = host ? std::make_shared<OverlayList>(*host) : std::make_shared<OverlayList>();
            if (!host || list->displayWidth <= 0.0f || list->displayHeight <= 0.0f)
            {
                list->displayX = list->displayY = 0.0f;
                list->displayWidth = static_cast<float>(areaWidth);
                list->displayHeight = static_cast<float>(areaHeight);
            }
            bool known = false;
            for (const OverlayTexture &t : list->textures)
                known = known || t.id == kSaveIconTextureId;
            if (!known)
                list->textures.push_back({kSaveIconTextureId, 1u, 2u, 2u, white});
            const float sx = list->displayWidth / static_cast<float>(areaWidth);
            const float sy = list->displayHeight / static_cast<float>(areaHeight);
            const float ox = list->displayX, oy = list->displayY;
            OverlayCommand command{};
            command.clip[0] = ox;
            command.clip[1] = oy;
            command.clip[2] = ox + list->displayWidth;
            command.clip[3] = oy + list->displayHeight;
            command.texture = kSaveIconTextureId;
            command.indexOffset = static_cast<uint32_t>(list->indices.size());
            command.vertexOffset = static_cast<uint32_t>(list->vertices.size());
            list->commands.push_back(command);
            const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            ps2_save_icon::Clear clear = ps2_save_icon::nativeClear(areaWidth, areaHeight);
            std::string message;
            float messageAlpha = 0.0f;
            if (ps2x::savestate::overlayMessage(message, messageAlpha)) // the save state's message, top left (ps2_runtime.cpp)
                if (const int bottom = 28 + std::max(18, static_cast<int>(areaHeight) / 30); clear.bottom < bottom)
                    clear = {bottom, 0};
            ps2_save_icon::layout(static_cast<int>(areaWidth), static_cast<int>(areaHeight), seconds,
                                  [&](int x0, int y0, int x1, int y1, uint32_t rgb, float alpha)
                                  {
                                      const uint32_t a = static_cast<uint32_t>(std::lround(std::clamp(alpha, 0.0f, 1.0f) * 255.0f));
                                      const uint32_t color = (a << 24u) | ((rgb & 0xFFu) << 16u) | (rgb & 0xFF00u) | ((rgb >> 16u) & 0xFFu);
                                      addRect(*list, ox + static_cast<float>(x0) * sx, oy + static_cast<float>(y0) * sy,
                                              ox + static_cast<float>(x1) * sx, oy + static_cast<float>(y1) * sy, color);
                                  },
                                  clear);
            if (list->commands.back().vertexOffset + 65536u < list->vertices.size() + 1u || !overlayValid(*list))
                return host;
            return list;
        }

        // overlay-1212: the settings panel's list and the area the presents report while it is on.
        // The small map (area_map.h) has the same, under the panel's.
        struct Layer
        {
            std::atomic<bool> on{false};
            std::atomic<uint64_t> area{0}; // width << 32 | height of the last present while on
            std::mutex mutex;
            std::shared_ptr<const OverlayList> list;         // guarded by mutex
            std::shared_ptr<const OverlayList> host, merged; // the cached merge (guarded by mutex)
            std::shared_ptr<const OverlayList> used;
        };
        Layer g_panelLayer, g_mapLayer;

        // host + panel: the panel's commands appended, its pixel coordinates mapped into the host's display units.
        std::shared_ptr<const OverlayList> withLayer(Layer &layer, const std::shared_ptr<const OverlayList> &host, uint32_t areaWidth,
                                                     uint32_t areaHeight)
        {
            std::lock_guard<std::mutex> lock(layer.mutex);
            const std::shared_ptr<const OverlayList> panel = layer.list;
            if (!panel || panel->commands.empty())
                return host;
            if (layer.merged && layer.host == host && layer.used == panel)
                return layer.merged;
            if (!host)
            {
                layer.host = host;
                layer.used = panel;
                layer.merged = panel;
                return panel;
            }
            auto list = std::make_shared<OverlayList>(*host);
            if (list->displayWidth <= 0.0f || list->displayHeight <= 0.0f)
            {
                list->displayX = list->displayY = 0.0f;
                list->displayWidth = static_cast<float>(areaWidth);
                list->displayHeight = static_cast<float>(areaHeight);
            }
            const float sx = list->displayWidth / std::max(1.0f, panel->displayWidth);
            const float sy = list->displayHeight / std::max(1.0f, panel->displayHeight);
            const float ox = list->displayX, oy = list->displayY;
            const uint32_t vbase = static_cast<uint32_t>(list->vertices.size());
            const uint32_t ibase = static_cast<uint32_t>(list->indices.size());
            for (OverlayVertex v : panel->vertices)
            {
                v.x = ox + (v.x - panel->displayX) * sx;
                v.y = oy + (v.y - panel->displayY) * sy;
                list->vertices.push_back(v);
            }
            list->indices.insert(list->indices.end(), panel->indices.begin(), panel->indices.end());
            for (OverlayCommand command : panel->commands)
            {
                command.clip[0] = ox + (command.clip[0] - panel->displayX) * sx;
                command.clip[1] = oy + (command.clip[1] - panel->displayY) * sy;
                command.clip[2] = ox + (command.clip[2] - panel->displayX) * sx;
                command.clip[3] = oy + (command.clip[3] - panel->displayY) * sy;
                command.indexOffset += ibase;
                command.vertexOffset += vbase;
                list->commands.push_back(command);
            }
            for (const OverlayTexture &texture : panel->textures)
            {
                bool known = false;
                for (const OverlayTexture &t : list->textures)
                    known = known || t.id == texture.id;
                if (!known)
                    list->textures.push_back(texture);
            }
            if (!overlayValid(*list))
                return host;
            layer.host = host;
            layer.used = panel;
            layer.merged = std::move(list);
            return layer.merged;
        }

        void layerSet(Layer &layer, bool on)
        {
            if (!on)
            {
                std::shared_ptr<const OverlayList> a, b, c, d; // released outside the lock
                {
                    std::lock_guard<std::mutex> lock(layer.mutex);
                    a.swap(layer.list);
                    b.swap(layer.host);
                    c.swap(layer.merged);
                    d.swap(layer.used);
                }
                layer.area.store(0, std::memory_order_relaxed);
            }
            layer.on.store(on, std::memory_order_relaxed);
        }

        bool layerArea(const Layer &layer, uint32_t &width, uint32_t &height)
        {
            const uint64_t area = layer.area.load(std::memory_order_relaxed);
            width = static_cast<uint32_t>(area >> 32);
            height = static_cast<uint32_t>(area);
            return width && height;
        }

        // The overlay of a present: the host's latest list, the settings panel while it is up, and the FPS line while
        // F3 shows it.
        std::shared_ptr<const OverlayList> overlayForPresent(uint32_t areaWidth, uint32_t areaHeight)
        {
            std::shared_ptr<const OverlayList> host = overlayLatest();
            presentCarriesPanel() = false;
            warpShowPostedViaThread() = false;
            if (g_mapLayer.on.load(std::memory_order_relaxed) && areaWidth && areaHeight)
            {
                g_mapLayer.area.store((uint64_t(areaWidth) << 32) | areaHeight, std::memory_order_relaxed);
                host = withLayer(g_mapLayer, host, areaWidth, areaHeight);
            }
            if (g_panelLayer.on.load(std::memory_order_relaxed) && areaWidth && areaHeight)
            {
                g_panelLayer.area.store((uint64_t(areaWidth) << 32) | areaHeight, std::memory_order_relaxed);
                const std::shared_ptr<const OverlayList> before = host;
                host = withLayer(g_panelLayer, host, areaWidth, areaHeight);
                presentCarriesPanel() = host != before; // the panel's list went in
            }
            const char *text = ps2_host_display::fpsOverlayText();
            if (text && *text && areaWidth && areaHeight)
                host = withFpsLine(host, text, areaWidth, areaHeight);
            if (areaWidth && areaHeight && ps2x::savestate::saveIconVisible())
                host = withSaveIcon(host, areaWidth, areaHeight);
            return host;
        }

        // play-hang-1221: after a present that took its overlay from overlayForPresent on this thread. A present posted to the show
        // thread is only counted there, when its present call is done.
        void notePanelShown(PresentResult result)
        {
            if (result == PresentResult::Shown && presentCarriesPanel() && !warpShowPostedViaThread())
                panelShownPresents().fetch_add(1, std::memory_order_relaxed);
            presentCarriesPanel() = false;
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
        // the window, wide modes use their own ratio, anything else 4:3. Unset keeps 4:3. Read once at first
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
                               const bool stretch = mode == "stretch";
                               const float wide = ps2_widescreen::ratio(mode); // 16:9 and the wide view's modes
                               const char *name = wide > 0.0f ? value : "4:3";
                               const float ratio = wide > 0.0f ? wide : ps2_widescreen::kGameRatio;
                               ps2_host_display::setFitWindow(stretch);
                               if (!stretch)
                                   ps2_host_display::setAspect(ratio);
                               g_stretch.store(stretch, std::memory_order_relaxed);
                               std::fprintf(stderr, "[native] aspect ratio: %s (PS2X_ASPECT)\n", stretch ? "stretch" : name); });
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
        // A movie keeps its own shape under every aspect choice but stretch.
        const float aspect = g_stretch.load(std::memory_order_relaxed) ? 0.0f : m_movieAspect > 0.0f ? m_movieAspect : ps2_host_display::aspect();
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

    void panelSet(bool on) { layerSet(g_panelLayer, on); }

    void panelSubmit(std::shared_ptr<const OverlayList> list)
    {
        std::lock_guard<std::mutex> lock(g_panelLayer.mutex);
        g_panelLayer.list.swap(list);
    }

    void mapSet(bool on) { layerSet(g_mapLayer, on); }

    void mapSubmit(std::shared_ptr<const OverlayList> list)
    {
        std::lock_guard<std::mutex> lock(g_mapLayer.mutex);
        g_mapLayer.list.swap(list);
    }

    bool mapArea(uint32_t &width, uint32_t &height) { return layerArea(g_mapLayer, width, height); }

    uint64_t panelShownCount()
    {
        // PS2X_PANEL_TEST_UNSEEN=1 (test): as if no present with the panel ever reached the screen
        static const bool unseen = envInt("PS2X_PANEL_TEST_UNSEEN", 0) != 0;
        return unseen ? 0u : panelShownPresents().load(std::memory_order_relaxed);
    }

    bool panelArea(uint32_t &width, uint32_t &height)
    {
        return layerArea(g_panelLayer, width, height);
    }

    bool NativePresenter::representLast()
    {
        if (!m_attached)
            return false;
        if (m_haveMerge)
        {
            if (!m_lastWarp)
                return false; // a plain merge: the back end merges it again (gpuPresent), its targets resolved anew
            PresentMerge merge = m_lastMerge;
            merge.readback = nullptr;
            merge.warp = 2; // the newest picture of the warp's ring itself (the circuits are not read)
            merge.warpT = 1.0f;
            if (!fit(merge.areaWidth, merge.areaHeight, merge.dst))
                return false;
            merge.vsync = m_vsync;
            const std::shared_ptr<const OverlayList> overlay = overlayForPresent(merge.areaWidth, merge.areaHeight);
            merge.overlay = overlay.get();
            const PresentResult result = m_device.presentMerged(merge);
            notePanelShown(result);
            if (result == PresentResult::Shown)
                ps2_host_display::noteSelfPresent();
            return result != PresentResult::Failed;
        }
        if (m_lastPixels.empty())
            return false;
        PresentFrame out;
        if (!fit(out.areaWidth, out.areaHeight, out.dst))
            return false;
        out.rgba = m_lastPixels.data();
        out.width = m_lastPixW;
        out.height = m_lastPixH;
        out.vsync = m_vsync;
        const std::shared_ptr<const OverlayList> overlay = overlayForPresent(out.areaWidth, out.areaHeight);
        out.overlay = overlay.get();
        const PresentResult result = m_device.present(out);
        notePanelShown(result);
        if (result == PresentResult::Shown)
            ps2_host_display::noteSelfPresent();
        return result != PresentResult::Failed;
    }

    void NativePresenter::present(const PresentationFrame &frame, uint64_t field, uint64_t vsyncTick, bool between)
    {
        if (!m_attached || !frame || frame.pixels.size() < static_cast<size_t>(frame.width) * frame.height * 4u)
            return; // nothing shown: the window keeps its last image
        // A movie: only the rows that hold its picture.
        const ps2_movie_view::Rows movie = movieRows(vsyncTick, frame.width, frame.height);
        const bool cut = movie.count && movie.count < ps2_movie_view::kFrameRows && frame.height == ps2_movie_view::kFrameRows &&
                         movie.top + movie.count <= frame.height;
        const uint32_t rows = cut ? movie.count : frame.height;
        const uint8_t *const pixels = frame.pixels.data() + (cut ? static_cast<size_t>(movie.top) * frame.width * 4u : 0u);
        m_movieAspect = movie.count ? ps2_movie_view::aspect(cut ? rows : ps2_movie_view::kFrameRows) : 0.0f;
        PresentFrame out;
        if (!fit(out.areaWidth, out.areaHeight, out.dst))
            return;
        out.rgba = pixels;
        out.width = frame.width;
        out.height = rows;
        out.vsync = m_vsync;
        // overlay-1212: the CPU path shows this picture; a re-present while the EE is held takes it (the CPU path is the
        // fall-back: the copy costs only there)
        m_haveMerge = false;
        m_lastPixels.assign(pixels, pixels + size_t(frame.width) * rows * 4u);
        m_lastPixW = frame.width;
        m_lastPixH = rows;
        const std::shared_ptr<const OverlayList> overlay = overlayForPresent(out.areaWidth, out.areaHeight); // held over the present
        out.overlay = overlay.get();
        // Read before the present: a field the EE ends while it runs belongs to the next one.
        const auto issued = GSThreadedBackend::LastVSyncIssued();
        const auto fieldEnd = GSThreadedBackend::FieldEnd(vsyncTick);
        const auto started = std::chrono::steady_clock::now();
        const PresentResult result = m_device.present(out);
        notePanelShown(result);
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
        // A movie's picture in its own shape; a show of the warp's ring (2) has the shape its pictures were kept with.
        if (merge.warp != 2)
            m_movieAspect = m_movieNow.count == 0u ? 0.0f
                                                   : ps2_movie_view::aspect(merge.height == m_movieNow.count * (merge.movieUpscale ? 2u : merge.scale) ? m_movieNow.count
                                                                                                                          : ps2_movie_view::kFrameRows);
        if (!m_attached || !merge.width || !merge.height || !fit(merge.areaWidth, merge.areaHeight, merge.dst))
        {
            if (merge.warp == 2)
                warpShowSkips().fetch_add(1, std::memory_order_relaxed); // boss-delay-1217: a show that is not shown (minimised window)
            return;
        }
        merge.vsync = m_vsync;
        // overlay-1212: what a re-present needs while the EE is held (a plain copy; the circuits' targets stand still then)
        if (merge.warp == 2)
            m_lastWarp = true;
        else
        {
            m_lastMerge = merge;
            m_lastMerge.readback = nullptr;
            m_lastMerge.overlay = nullptr;
            for (MergeCircuit &circuit : m_lastMerge.circuits)
                circuit.source = nullptr; // never kept: a target may be dropped before a re-present
            m_haveMerge = true;
            if (!m_lastPixels.empty())
                std::vector<uint8_t>().swap(m_lastPixels);
            m_lastWarp = merge.warp == 1 ? m_lastWarp : false;
        }
        const std::shared_ptr<const OverlayList> overlay = overlayForPresent(merge.areaWidth, merge.areaHeight); // held over the present
        merge.overlay = overlay.get();
        // Read before the present: a field the EE ends while it runs belongs to the next one.
        const auto issued = GSThreadedBackend::LastVSyncIssued();
        const auto fieldEnd = GSThreadedBackend::FieldEnd(vsyncTick);
        const auto started = std::chrono::steady_clock::now();
        toa::render::warpShowPostedViaThread() = false; // fps-cap-1214 D3: set by the device when it posts to the show thread
        const PresentResult result = m_device.presentMerged(merge);
        notePanelShown(result);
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
            // fps-cap-1214 D3 (PS2X_PRESENT_COUNT_SHOWN, default 1): a show posted to the presenter thread is counted when that thread
            // presents it, not here (posts come in bursts at the end of each real frame). Both counts in the side build's log line.
            const bool posted = toa::render::warpShowPostedViaThread();
            if (posted)
            {
                const uint64_t n = toa::render::warpShowPostCount().fetch_add(1, std::memory_order_relaxed) + 1u;
                if ((n % 1200u == 0u || n == 30u) && ps2x::present_stats::logOn()) // also once early (short runs)
                    std::fprintf(stderr, "[gs] native counter: %llu warp shows posted, %llu presented by the show thread (FPS counter counts the %s; PS2X_PRESENT_COUNT_SHOWN)\n",
                                 static_cast<unsigned long long>(n), static_cast<unsigned long long>(toa::render::warpShowShownCount().load(std::memory_order_relaxed)),
                                 toa::render::presentCountShown() ? "presents" : "posts");
            }
            if (!(posted && toa::render::presentCountShown()))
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
        // While the Vulkan device's show thread runs (PS2X_FRAME_RATE_WARP_SHOWTHREAD, above 60), a "shown" present here is only the
        // hand-off of the job: the show thread presents it later, paced, and feeds the budget with its real intervals
        // (texUpscalePresentedShow). Timing the hand-offs gave bursty gaps, a median near 0 and a late hold on almost every
        // present, so the network never got a slice at 144 (pace144-1212).
        if (!warpShowThreadActive().load(std::memory_order_relaxed))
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
