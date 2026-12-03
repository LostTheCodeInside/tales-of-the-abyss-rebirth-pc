#include "native_present.h"
#include "gs_tex_upscale.h"

#include "ps2_host_backend.h"
#include "runtime/gs/gs_threaded_backend.h"
#include "runtime/gs/gs_types.h"
#include "runtime/ps2_display_options.h"

#include <algorithm>
#include <atomic>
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

        // native-overlay (2026-11-19): the F3 FPS line drawn on the native renderer's own present, since that
        // renderer presents the host window by itself and the runtime's raylib text never reaches it. A 5x7 bitmap
        // font (bit 4 = left column, ASCII 32..126; glyphs without a row are blank), each lit run one solid quad over
        // a 2x2 white texture, so it stays sharp with any sampler. Placement as the runtime's FpsOverlay::draw.
        const uint8_t kFpsFont[95][7] = {
            {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // ' '
            {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // '!'
            {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // '"'
            {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // '#'
            {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // '$'
            {0x18,0x19,0x02,0x04,0x08,0x13,0x03}, // '%'
            {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // '&'
            {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // "'"
            {0x02,0x04,0x08,0x08,0x08,0x04,0x02}, // '('
            {0x08,0x04,0x02,0x02,0x02,0x04,0x08}, // ')'
            {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // '*'
            {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // '+'
            {0x00,0x00,0x00,0x00,0x0c,0x04,0x08}, // ','
            {0x00,0x00,0x00,0x1f,0x00,0x00,0x00}, // '-'
            {0x00,0x00,0x00,0x00,0x00,0x0c,0x0c}, // '.'
            {0x00,0x01,0x02,0x04,0x08,0x10,0x00}, // '/'
            {0x0e,0x11,0x13,0x15,0x19,0x11,0x0e}, // '0'
            {0x04,0x0c,0x04,0x04,0x04,0x04,0x0e}, // '1'
            {0x0e,0x11,0x01,0x02,0x04,0x08,0x1f}, // '2'
            {0x1e,0x01,0x01,0x0e,0x01,0x01,0x1e}, // '3'
            {0x02,0x06,0x0a,0x12,0x1f,0x02,0x02}, // '4'
            {0x1f,0x10,0x1e,0x01,0x01,0x11,0x0e}, // '5'
            {0x06,0x08,0x10,0x1e,0x11,0x11,0x0e}, // '6'
            {0x1f,0x01,0x02,0x04,0x08,0x08,0x08}, // '7'
            {0x0e,0x11,0x11,0x0e,0x11,0x11,0x0e}, // '8'
            {0x0e,0x11,0x11,0x0f,0x01,0x02,0x0c}, // '9'
            {0x00,0x0c,0x0c,0x00,0x0c,0x0c,0x00}, // ':'
            {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // ';'
            {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // '<'
            {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // '='
            {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // '>'
            {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // '?'
            {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // '@'
            {0x0e,0x11,0x11,0x1f,0x11,0x11,0x11}, // 'A'
            {0x1e,0x11,0x11,0x1e,0x11,0x11,0x1e}, // 'B'
            {0x0e,0x11,0x10,0x10,0x10,0x11,0x0e}, // 'C'
            {0x1c,0x12,0x11,0x11,0x11,0x12,0x1c}, // 'D'
            {0x1f,0x10,0x10,0x1e,0x10,0x10,0x1f}, // 'E'
            {0x1f,0x10,0x10,0x1e,0x10,0x10,0x10}, // 'F'
            {0x0e,0x11,0x10,0x17,0x11,0x11,0x0f}, // 'G'
            {0x11,0x11,0x11,0x1f,0x11,0x11,0x11}, // 'H'
            {0x0e,0x04,0x04,0x04,0x04,0x04,0x0e}, // 'I'
            {0x07,0x02,0x02,0x02,0x02,0x12,0x0c}, // 'J'
            {0x11,0x12,0x14,0x18,0x14,0x12,0x11}, // 'K'
            {0x10,0x10,0x10,0x10,0x10,0x10,0x1f}, // 'L'
            {0x11,0x1b,0x15,0x15,0x11,0x11,0x11}, // 'M'
            {0x11,0x11,0x19,0x15,0x13,0x11,0x11}, // 'N'
            {0x0e,0x11,0x11,0x11,0x11,0x11,0x0e}, // 'O'
            {0x1e,0x11,0x11,0x1e,0x10,0x10,0x10}, // 'P'
            {0x0e,0x11,0x11,0x11,0x15,0x12,0x0d}, // 'Q'
            {0x1e,0x11,0x11,0x1e,0x14,0x12,0x11}, // 'R'
            {0x0f,0x10,0x10,0x0e,0x01,0x01,0x1e}, // 'S'
            {0x1f,0x04,0x04,0x04,0x04,0x04,0x04}, // 'T'
            {0x11,0x11,0x11,0x11,0x11,0x11,0x0e}, // 'U'
            {0x11,0x11,0x11,0x11,0x11,0x0a,0x04}, // 'V'
            {0x11,0x11,0x11,0x15,0x15,0x15,0x0a}, // 'W'
            {0x11,0x11,0x0a,0x04,0x0a,0x11,0x11}, // 'X'
            {0x11,0x11,0x0a,0x04,0x04,0x04,0x04}, // 'Y'
            {0x1f,0x01,0x02,0x04,0x08,0x10,0x1f}, // 'Z'
            {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // '['
            {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // '\\'
            {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // ']'
            {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // '^'
            {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // '_'
            {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // '`'
            {0x00,0x00,0x0e,0x01,0x0f,0x11,0x0f}, // 'a'
            {0x10,0x10,0x16,0x19,0x11,0x11,0x1e}, // 'b'
            {0x00,0x00,0x0e,0x10,0x10,0x11,0x0e}, // 'c'
            {0x01,0x01,0x0d,0x13,0x11,0x11,0x0f}, // 'd'
            {0x00,0x00,0x0e,0x11,0x1f,0x10,0x0e}, // 'e'
            {0x06,0x09,0x08,0x1c,0x08,0x08,0x08}, // 'f'
            {0x00,0x0f,0x11,0x11,0x0f,0x01,0x0e}, // 'g'
            {0x10,0x10,0x16,0x19,0x11,0x11,0x11}, // 'h'
            {0x04,0x00,0x0c,0x04,0x04,0x04,0x0e}, // 'i'
            {0x02,0x00,0x06,0x02,0x02,0x12,0x0c}, // 'j'
            {0x10,0x10,0x12,0x14,0x18,0x14,0x12}, // 'k'
            {0x0c,0x04,0x04,0x04,0x04,0x04,0x0e}, // 'l'
            {0x00,0x00,0x1a,0x15,0x15,0x11,0x11}, // 'm'
            {0x00,0x00,0x16,0x19,0x11,0x11,0x11}, // 'n'
            {0x00,0x00,0x0e,0x11,0x11,0x11,0x0e}, // 'o'
            {0x00,0x00,0x1e,0x11,0x1e,0x10,0x10}, // 'p'
            {0x00,0x00,0x0d,0x13,0x0f,0x01,0x01}, // 'q'
            {0x00,0x00,0x16,0x19,0x10,0x10,0x10}, // 'r'
            {0x00,0x00,0x0e,0x10,0x0e,0x01,0x1e}, // 's'
            {0x08,0x08,0x1c,0x08,0x08,0x09,0x06}, // 't'
            {0x00,0x00,0x11,0x11,0x11,0x13,0x0d}, // 'u'
            {0x00,0x00,0x11,0x11,0x11,0x0a,0x04}, // 'v'
            {0x00,0x00,0x11,0x11,0x15,0x15,0x0a}, // 'w'
            {0x00,0x00,0x11,0x0a,0x04,0x0a,0x11}, // 'x'
            {0x00,0x00,0x11,0x11,0x0f,0x01,0x0e}, // 'y'
            {0x00,0x00,0x1f,0x02,0x04,0x08,0x1f}, // 'z'
            {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // '{'
            {0x04,0x04,0x04,0x04,0x04,0x04,0x04}, // '|'
            {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // '}'
            {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // '~'
        };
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
            const int fontSize = std::max(16, static_cast<int>(areaHeight) / 36);
            const size_t length = std::strlen(text);
            // Glyph size from the font size; smaller when the line would run past the window (the detail line).
            const int fitScale = (static_cast<int>(areaWidth) - 40) / std::max(1, static_cast<int>(length) * 6);
            const int scale = std::max(1, std::min(static_cast<int>(std::lround(fontSize / 8.0)), fitScale));
            const int width = static_cast<int>(length) * 6 * scale - scale;
            const int y = static_cast<int>(areaHeight) - fontSize - 20;
            const int top = y + (fontSize - 7 * scale) / 2;
            OverlayCommand command{};
            command.clip[0] = ox;
            command.clip[1] = oy;
            command.clip[2] = ox + list->displayWidth;
            command.clip[3] = oy + list->displayHeight;
            command.texture = kFpsTextureId;
            command.indexOffset = static_cast<uint32_t>(list->indices.size());
            command.vertexOffset = static_cast<uint32_t>(list->vertices.size());
            list->commands.push_back(command);
            auto px = [&](int v) { return ox + static_cast<float>(v) * sx; };
            auto py = [&](int v) { return oy + static_cast<float>(v) * sy; };
            addRect(*list, px(8), py(y - 6), px(8 + width + 16), py(y - 6 + fontSize + 12), 0x99000000u); // black 0.6
            for (size_t c = 0; c < length; ++c)
            {
                const unsigned char ch = static_cast<unsigned char>(text[c]);
                if (ch < 32u || ch > 126u)
                    continue;
                const int left = 16 + static_cast<int>(c) * 6 * scale;
                for (int row = 0; row < 7; ++row)
                {
                    const uint8_t bits = kFpsFont[ch - 32u][row];
                    for (int col = 0; col < 5;)
                    {
                        if (!(bits & (0x10u >> col)))
                        {
                            ++col;
                            continue;
                        }
                        int end = col + 1;
                        while (end < 5 && (bits & (0x10u >> end)))
                            ++end;
                        addRect(*list, px(left + col * scale), py(top + row * scale), px(left + end * scale),
                                py(top + (row + 1) * scale), 0xFFFFFFFFu);
                        col = end;
                    }
                }
            }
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
