// pcsx2gs.dll / libpcsx2gs.so: the C interface of include/pcsx2gs_api.h over PCSX2's GS (docs/GS_PCSX2.md, phase 2).
// DX11 into a Win32 window on Windows; Vulkan into an X11 window elsewhere (docs/LINUX.md).
#include "pcsx2gs_api.h"
#include "pcsx2gs_host.h"
#include "pcsx2gs_robust.h"

#include "Config.h"
#include "GS/GS.h"
#include "GS/Renderers/Common/GSRenderer.h"
#if defined(_WIN32)
#include "GS/Renderers/DX11/GSDevice11.h"
#include <dxgi1_4.h>
#define PCSX2GS_EXPORT extern "C" __declspec(dllexport)
#else
#include "GS/Renderers/Vulkan/GSDeviceVK.h"
#include <X11/Xlib.h>
#define PCSX2GS_EXPORT extern "C" __attribute__((visibility("default")))
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

extern Pcsx2Config EmuConfig;

namespace
{
    // The GS reads its privileged registers (PMODE, DISPFBn, CSR...) from this block, in the PS2 layout.
    alignas(16) u8 g_regs[0x2000] = {};
    bool g_open = false;
    bool g_presentedOnce = false; // a vsync presented since open (pcsx2gs_present_again needs a frame)
    WindowInfo g_window;

#if defined(_WIN32)
    constexpr GSRendererType kRenderer = GSRendererType::DX11;
    constexpr const char *kRendererName = "DX11";
#else
    constexpr GSRendererType kRenderer = GSRendererType::VK;
    constexpr const char *kRendererName = "Vulkan";
    // The X11 connection the Vulkan surface is created on: the library's own, opened on the GS thread, so that it is
    // never shared with the game window's (GLFW, main thread). The window itself is the port's child window (its XID).
    Display *g_display = nullptr;
#endif

    // Tales of the Abyss's entry in PCSX2's GameIndex.yaml (SLUS-21386): halfPixelOffset 5, nativeScaling 2,
    // autoFlush 2, getSkipCount GSC_NamcoGames. PCSX2 applies them through its game database; here they are fixed.
    // (Until 2026-11-09 these were Urban Reign's fixes, SLUS-21209, which drew vertical lines at Scale > 1 in the
    // desert field.)
    void ApplyGameFixes(Pcsx2Config::GSOptions &options)
    {
        options.UserHacks_HalfPixelOffset = GSHalfPixelOffset::NativeWTexOffset;
        options.UserHacks_NativeScaling = GSNativeScaling::Aggressive;
        options.UserHacks_AutoFlush = GSHWAutoFlushLevel::Enabled;
        options.GetSkipCountFunctionId = GSLookupGetSkipCountFunctionId("GSC_NamcoGames");
    }

    // Pcsx2GsOpenParams::options: "key=value;key=value".
    void ApplyOptions(Pcsx2Config::GSOptions &options, const char *text)
    {
        if (!text)
            return;
        std::string_view rest(text);
        while (!rest.empty())
        {
            const size_t end = rest.find(';');
            const std::string_view item = rest.substr(0, end);
            rest = end == std::string_view::npos ? std::string_view() : rest.substr(end + 1);
            const size_t eq = item.find('=');
            if (eq == std::string_view::npos)
                continue;
            const std::string_view key = item.substr(0, eq);
            const std::string text = std::string(item.substr(eq + 1));
            const int value = std::atoi(text.c_str());
            if (key == "texture_dir")
            {
                // Replacement textures (PNG/DDS in <dir>/replacements), loaded as the game uses them.
                pcsx2gs::SetTextureFolder(text);
                options.LoadTextureReplacements = !text.empty();
                options.LoadTextureReplacementsAsync = true;
                continue;
            }
            if (key == "texture_dump")
            {
                // Off unless given: every replaceable texture the game uses is written once as <dir>/dumps/<name>.png,
                // with the names the replacement loader reads from <dir>/replacements (offline tooling,
                // xbrz-pilot). Shares the folder with texture_dir; the later key wins.
                pcsx2gs::SetTextureFolder(text);
                options.DumpReplaceableTextures = !text.empty();
                continue;
            }
            const auto clampU8 = [](int v, int lo, int hi) { return static_cast<u8>(std::clamp(v, lo, hi)); };
            if (key == "fxaa")
                options.FXAA = value != 0;
            else if (key == "texture_filtering")
                options.TextureFiltering = static_cast<BiFiltering>(std::clamp(value, 0, 3));
            else if (key == "trilinear")
                options.TriFilter = static_cast<TriFiltering>(std::clamp(value, -1, 2));
            else if (key == "anisotropy")
                options.MaxAnisotropy = clampU8(value, 0, 16);
            else if (key == "cas")
                options.CASMode = static_cast<GSCASMode>(std::clamp(value, 0, 2));
            else if (key == "cas_sharpness")
                options.CAS_Sharpness = clampU8(value, 0, 100);
            else if (key == "shadeboost")
                options.ShadeBoost = value != 0;
            else if (key == "brightness")
                options.ShadeBoost_Brightness = clampU8(value, 1, 100);
            else if (key == "contrast")
                options.ShadeBoost_Contrast = clampU8(value, 1, 100);
            else if (key == "saturation")
                options.ShadeBoost_Saturation = clampU8(value, 1, 100);
            else if (key == "gamma")
                options.ShadeBoost_Gamma = clampU8(value, 1, 100);
            else if (key == "tv_shader")
                options.TVShader = clampU8(value, 0, 7);
            else if (key == "present_filter")
                options.LinearPresent = static_cast<GSPostBilinearMode>(std::clamp(value, 0, 2));
            else if (key == "dithering")
                options.Dithering = clampU8(value, 0, 3);
            else if (key == "texture_precache")
                options.PrecacheTextureReplacements = value != 0;
            else if (key == "blending")
                options.AccurateBlendingUnit = static_cast<AccBlendLevel>(std::clamp(value, 0, 5));
        }
    }

    int Open(const Pcsx2GsOpenParams *params)
    {
        pcsx2gs::robust::InstallCrashReport(); // p22c: a crash block + minidump with the knob on
        if (g_open || !params || !params->hwnd)
            return 0;
        g_window = {};
#if defined(_WIN32)
        g_window.type = WindowInfo::Type::Win32;
        g_window.window_handle = params->hwnd;
#else
        if (!g_display)
            g_display = XOpenDisplay(nullptr);
        if (!g_display)
        {
            std::fprintf(stderr, "[pcsx2-gs] cannot open the X11 display\n");
            return 0;
        }
        g_window.type = WindowInfo::Type::X11;
        g_window.display_connection = g_display;
        g_window.window_handle = params->hwnd;
#endif
        g_window.surface_width = std::max(1u, params->width);
        g_window.surface_height = std::max(1u, params->height);
        pcsx2gs::SetRenderWindow(g_window);
        pcsx2gs::SetFolders(params->resources ? params->resources : "", params->cache ? params->cache : "");

        Pcsx2Config::GSOptions options;
        options.Renderer = kRenderer;
        options.UpscaleMultiplier = std::max(1.0f, params->scale);
        options.AspectRatio = params->stretch ? AspectRatioType::Stretch : AspectRatioType::R4_3;
        ApplyGameFixes(options);
        ApplyOptions(options, params->options);
        EmuConfig.GS = options;
        // The presentation reads the current aspect ratio (PCSX2's VMManager copies it from GS.AspectRatio at boot);
        // without it [Video] Stretch=1 still drew 4:3 (PROGRESS §100).
        EmuConfig.CurrentAspectRatio = options.AspectRatio;

        const GSVSyncMode vsync = params->vsync == 1u ? GSVSyncMode::FIFO
                                  : params->vsync == 2u ? GSVSyncMode::Mailbox
                                                        : GSVSyncMode::Disabled;
        if (!GSopen(options, kRenderer, g_regs, vsync, false))
        {
            std::fprintf(stderr, "[pcsx2-gs] GSopen failed\n");
            return 0;
        }
        g_open = true;
        g_presentedOnce = false;
        int w = 0, h = 0;
        GSgetInternalResolution(&w, &h);
        std::fprintf(stderr, "[pcsx2-gs] %s, scale %.0f (%dx%d), window %ux%u, options: %s\n", kRendererName, options.UpscaleMultiplier, w, h,
                     g_window.surface_width, g_window.surface_height, params->options ? params->options : "");
        // The present mode in effect, which GSopen may change from the requested one: exclusive fullscreen turns
        // mailbox into FIFO (DX11), a Vulkan surface without the mode falls back. DX11 windowed: FIFO = Present(1),
        // mailbox = Present(0) into a flip-model chain (the compositor shows the newest image), immediate =
        // Present(0, ALLOW_TEARING).
        const auto modeName = [](GSVSyncMode mode)
        { return mode == GSVSyncMode::FIFO ? "FIFO" : mode == GSVSyncMode::Mailbox ? "Mailbox" : "Immediate"; };
        std::fprintf(stderr, "[pcsx2-gs] present mode in effect: %s (requested %s, PS2X_PCSX2_VSYNC)\n",
                     modeName(g_gs_device ? g_gs_device->GetVSyncMode() : vsync), modeName(vsync));
        return 1;
    }

    void Close()
    {
        if (!g_open)
            return;
        GSclose();
        g_open = false;
        g_presentedOnce = false;
#if !defined(_WIN32)
        if (g_display)
        {
            XCloseDisplay(g_display);
            g_display = nullptr;
        }
#endif
    }

    void Gif(const uint8_t *data, uint32_t qwc)
    {
        if (g_open && data && qwc)
            GSgifTransfer(data, qwc);
    }

    // PS2X_PRESENT_STATS=<file>: after each present, the swap chain's frame statistics (which present is on screen
    // and since which monitor refresh): what the monitor really showed, which the present times alone cannot tell
    // with mailbox vsync (tools/present_stats.py).
    void WritePresentStats()
    {
#if defined(_WIN32)
        static std::FILE *file = []() -> std::FILE *
        {
            const char *path = std::getenv("PS2X_PRESENT_STATS");
            std::FILE *f = (path && *path) ? std::fopen(path, "w") : nullptr;
            if (f)
                std::fputs("qpc,last_present,shown_present,shown_refresh,sync_refresh,sync_qpc\n", f);
            return f;
        }();
        GSDevice11 *device = file ? GSDevice11::GetInstance() : nullptr;
        IDXGISwapChain1 *swapChain = device ? device->GetSwapChain() : nullptr;
        if (!swapChain)
            return;
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        UINT last = 0;
        swapChain->GetLastPresentCount(&last);
        DXGI_FRAME_STATISTICS stats{};
        if (FAILED(swapChain->GetFrameStatistics(&stats)))
            stats = {};
        std::fprintf(file, "%lld,%u,%u,%u,%u,%lld\n", static_cast<long long>(now.QuadPart), last, stats.PresentCount,
                     stats.PresentRefreshCount, stats.SyncRefreshCount, static_cast<long long>(stats.SyncQPCTime.QuadPart));
#endif
    }

    // The port's FPS bar VRAM field (pcsx2gs_vram_mb): the GPU memory this process uses on the GS device's own memory,
    // queried here on the GS thread while the port keeps asking (bar on), at most once a second. 0 = no source.
    std::atomic<int64_t> g_vramAskedNs{0};
    std::atomic<uint64_t> g_vramMb{0};
    int64_t g_vramQueriedNs = 0;

    int64_t SteadyNs()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    uint64_t QueryVramMb()
    {
        if (!g_gs_device)
            return 0u;
#if defined(_WIN32)
        if (g_gs_device->GetRenderAPI() != RenderAPI::D3D11)
            return 0u;
        ID3D11Device1 *device = GSDevice11::GetInstance()->GetD3DDevice();
        wil::com_ptr_nothrow<IDXGIDevice> dxgi;
        wil::com_ptr_nothrow<IDXGIAdapter> adapter;
        wil::com_ptr_nothrow<IDXGIAdapter3> adapter3;
        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        if (!device || FAILED(device->QueryInterface(IID_PPV_ARGS(dxgi.put()))) || FAILED(dxgi->GetAdapter(adapter.put())) ||
            FAILED(adapter->QueryInterface(IID_PPV_ARGS(adapter3.put()))) ||
            FAILED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
            return 0u;
        return (info.CurrentUsage + (1u << 19)) >> 20;
#else
        if (g_gs_device->GetRenderAPI() != RenderAPI::Vulkan)
            return 0u;
        const GSDeviceVK *device = GSDeviceVK::GetInstance();
        if (!device->GetOptionalExtensions().vk_ext_memory_budget || !device->GetAllocator())
            return 0u;
        // With the extension VMA's heap usage is the driver's (this process's use of each heap).
        const VkPhysicalDeviceMemoryProperties *props = nullptr;
        vmaGetMemoryProperties(device->GetAllocator(), &props);
        VmaBudget budgets[VK_MAX_MEMORY_HEAPS] = {};
        vmaGetHeapBudgets(device->GetAllocator(), budgets);
        uint64_t bytes = 0u;
        for (u32 i = 0; props && i < std::min<u32>(props->memoryHeapCount, VK_MAX_MEMORY_HEAPS); ++i)
            if (props->memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                bytes += budgets[i].usage;
        return (bytes + (1u << 19)) >> 20;
#endif
    }

    void UpdateVram()
    {
        const int64_t now = SteadyNs();
        if (now - g_vramAskedNs.load(std::memory_order_relaxed) > 2000000000 || now - g_vramQueriedNs < 1000000000)
            return;
        g_vramQueriedNs = now;
        g_vramMb.store(QueryVramMb(), std::memory_order_relaxed);
    }

    void Vsync(const Pcsx2GsPrivRegs *regs)
    {
        if (!g_open || !regs)
            return;
        for (u32 i = 0; i < 15u; ++i)
            std::memcpy(g_regs + i * 0x10u, &regs->regset1[i], 8);
        std::memcpy(g_regs + 0x1000, &regs->csr, 8);
        std::memcpy(g_regs + 0x1010, &regs->imr, 8);
        std::memcpy(g_regs + 0x1040, &regs->busdir, 8);
        std::memcpy(g_regs + 0x1080, &regs->siglblid, 8);
        // As PCSX2's MTGS: CSR.FIELD (bit 13) picks the field.
        GSvsync((regs->csr & 0x2000u) ? 0u : 1u, true);
        g_presentedOnce = true;
        WritePresentStats();
        UpdateVram();
    }

    void Reset()
    {
        if (g_open)
            GSreset(false);
    }

    void ReadFifo(uint8_t *dst, uint32_t qwc)
    {
        if (g_open && dst && qwc)
            GSInitAndReadFIFO(dst, qwc);
    }

    void Resize(uint32_t width, uint32_t height)
    {
        if (!g_open || width == 0u || height == 0u)
            return;
        g_window.surface_width = width;
        g_window.surface_height = height;
        pcsx2gs::SetRenderWindow(g_window);
        GSResizeDisplayWindow(width, height, 1.0f);
    }

    void SetScale(float scale)
    {
        if (!g_open)
            return;
        Pcsx2Config::GSOptions options = GSConfig;
        options.UpscaleMultiplier = std::max(1.0f, scale);
        EmuConfig.GS = options;
        GSUpdateConfig(options);
    }

    // As GSState::Defrost: a hardware reset (the HW renderer empties its texture cache and targets), then the memory.
    void LoadVram(const uint8_t *data, uint32_t size)
    {
        if (!g_open || !data || !g_gs_renderer)
            return;
        g_gs_renderer->Reset(true);
        std::memcpy(g_gs_renderer->m_mem.m_vm8, data, std::min<size_t>(size, g_gs_renderer->m_mem.m_vmsize));
    }

    uint32_t SaveVram(uint8_t *dst, uint32_t size)
    {
        if (!g_open || !dst || !g_gs_renderer)
            return 0;
        g_gs_renderer->Flush(GSState::GSFlushReason::SAVESTATE);
        g_gs_renderer->ReadbackTextureCache();
        const uint32_t bytes = std::min<uint32_t>(size, g_gs_renderer->m_mem.m_vmsize);
        std::memcpy(dst, g_gs_renderer->m_mem.m_vm8, bytes);
        return bytes;
    }

    // As GSState::InitReadFIFO, for an arbitrary transfer and leaving m_env/m_tr alone.
    uint32_t ReadLocal(uint8_t *dst, uint32_t size, uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg)
    {
        if (!g_open || !dst || !size || !g_gs_renderer)
            return 0;
        GIFRegBITBLTBUF blit{bitbltbuf};
        GIFRegTRXPOS pos{trxpos};
        GIFRegTRXREG reg{trxreg};
        g_gs_renderer->Flush(GSState::DOWNLOADFIFO);
        const GSVector4i rect(pos.SSAX, pos.SSAY, pos.SSAX + reg.RRW, pos.SSAY + reg.RRH);
        g_gs_renderer->InvalidateLocalMem(blit, rect);
        int x = pos.SSAX, y = pos.SSAY;
        g_gs_renderer->m_mem.ReadImageX(x, y, dst, static_cast<int>(size), blit, pos, reg);
        return size;
    }

    int Snapshot(const char *path)
    {
        u32 width = 0, height = 0;
        std::vector<u32> pixels;
        if (!g_open || !path || !GSSaveSnapshotToMemory(0, 0, false, false, &width, &height, &pixels) || !width || !height)
            return 0;
        std::FILE *file = std::fopen(path, "wb");
        if (!file)
            return 0;
        const u32 rowBytes = (width * 3u + 3u) & ~3u;
        const u32 imageBytes = rowBytes * height;
        u8 header[54] = {'B', 'M'};
        const auto put32 = [&](u32 offset, u32 value) { std::memcpy(header + offset, &value, 4); };
        put32(2, 54u + imageBytes);
        put32(10, 54u);
        put32(14, 40u);
        put32(18, width);
        put32(22, height);
        header[26] = 1;
        header[28] = 24;
        put32(34, imageBytes);
        std::fwrite(header, 1, sizeof(header), file);
        std::vector<u8> row(rowBytes, 0);
        for (u32 y = height; y-- > 0;)
        {
            for (u32 x = 0; x < width; ++x)
            {
                const u32 c = pixels[static_cast<size_t>(y) * width + x];
                row[x * 3 + 0] = static_cast<u8>(c >> 16);
                row[x * 3 + 1] = static_cast<u8>(c >> 8);
                row[x * 3 + 2] = static_cast<u8>(c);
            }
            std::fwrite(row.data(), 1, rowBytes, file);
        }
        std::fclose(file);
        return 1;
    }

    const Pcsx2GsApi g_api = {PCSX2GS_API_VERSION, Open, Close, Gif, Vsync, Reset, ReadFifo, Resize, SetScale, LoadVram, SaveVram, ReadLocal, pcsx2gs::SetOsd, Snapshot, pcsx2gs::SetMenu, pcsx2gs::MenuInput};
}

PCSX2GS_EXPORT const Pcsx2GsApi *pcsx2gs_get_api(uint32_t version)
{
    return version == PCSX2GS_API_VERSION ? &g_api : nullptr;
}

// PS2X_GS_ROBUST (pcsx2gs_robust.h): the port's handler for a GS failure the library cannot recover from (it commits
// the memory cards and exits). Used only with the knob on; exported on its own so that the API table stays the same.
PCSX2GS_EXPORT void pcsx2gs_set_fatal_handler(void (*handler)(const char *message))
{
    pcsx2gs::robust::g_fatal_handler.store(handler);
}

// PS2X_GS_ROBUST: the port's card commit progress (a counter that moves while pages are written), read by the fatal
// watchdog so that it never cuts a commit that is still going (pcsx2gs_robust.h FatalWatchdog). Optional.
PCSX2GS_EXPORT void pcsx2gs_set_fatal_progress(uint64_t (*progress)())
{
    pcsx2gs::robust::g_fatal_progress.store(progress);
}

// The FPS bar's VRAM field: the last queried GPU memory use (MB, 0 = none yet or no source). Any thread; each call
// keeps the GS thread querying (once a second) for two more seconds. Exported on its own so that the API table stays.
PCSX2GS_EXPORT uint64_t pcsx2gs_vram_mb()
{
    g_vramAskedNs.store(SteadyNs(), std::memory_order_relaxed);
    return g_vramMb.load(std::memory_order_relaxed);
}

// The aspect ratio while the game runs (0 = 4:3, 1 = 16:9, 2 = fill the window), read at every present: the port uses
// it to follow the game's own 4:3 / 16:9 option. Exported on its own so that the API table above stays the same.
PCSX2GS_EXPORT void pcsx2gs_set_aspect(uint32_t mode)
{
    EmuConfig.CurrentAspectRatio = mode == 2u ? AspectRatioType::Stretch : mode == 1u ? AspectRatioType::R16_9 : AspectRatioType::R4_3;
}

// Rows left out above and below the picture at every present (in the game's own rows, at any scale), the shape of the
// rest kept: the port's movies, whose frames hold black bars. 0, 0 = the whole picture. GS thread only.
PCSX2GS_EXPORT void pcsx2gs_set_crop(uint32_t top, uint32_t bottom)
{
    GSConfig.Crop[1] = EmuConfig.GS.Crop[1] = static_cast<int>(top);
    GSConfig.Crop[3] = EmuConfig.GS.Crop[3] = static_cast<int>(bottom);
}

// The draws so far (PCSX2's own counter; each vsync's merge counts as one). GS thread only.
PCSX2GS_EXPORT uint64_t pcsx2gs_draws()
{
    return GSState::s_n;
}

// The port's in-game settings panel (overlay-1212): an RGBA image (straight alpha) with its top left at x/y in client
// pixels, over the screen dimmed with dim_rgba (R in the low byte, alpha in the top one); rgba = NULL hides it. Drawn at
// every present from then on; any thread (the data is copied). Exported on its own so that the API table stays the same.
PCSX2GS_EXPORT void pcsx2gs_set_panel(const uint8_t *rgba, uint32_t width, uint32_t height, int32_t x, int32_t y, uint32_t dim_rgba)
{
    pcsx2gs::SetPanel(rgba, width, height, x, y, dim_rgba);
}

// The save icon: a ring of dots bottom right while the port writes a state file (ps2_save_icon.h).
// Any thread; exported on its own so that the API table stays the same.
PCSX2GS_EXPORT void pcsx2gs_set_save_icon(int on)
{
    pcsx2gs::SetSaveIcon(on != 0);
}

// The image shown last presented again, with the current panel and OSD (PCSX2's PresentCurrentFrame): the port's
// settings panel while the game is held makes no vsync. GS thread only, like the table's calls. 1 = presented.
PCSX2GS_EXPORT int pcsx2gs_present_again()
{
    // Nothing yet, no device (lost / being recreated) or a window size the device has not taken yet: no present.
    if (!g_open || !g_presentedOnce || !g_gs_renderer || !g_gs_device || !g_gs_device->GetCurrent() ||
        g_gs_device->GetWindowWidth() != static_cast<int>(g_window.surface_width) ||
        g_gs_device->GetWindowHeight() != static_cast<int>(g_window.surface_height))
        return 0;
    GSPresentCurrentFrame();
    return 1;
}

// A free aspect ratio (width / height, e.g. 64/27 for 21:9 or 32/9) while the game runs, letterboxed or pillarboxed in
// the window; ratio <= 0 goes back to 4:3. The wide view modes (PS2X_WIDESCREEN) use it. Exported on its own, as above.
PCSX2GS_EXPORT void pcsx2gs_set_custom_aspect(float ratio)
{
    const bool on = ratio > 0.f;
    EmuConfig.CurrentCustomAspectRatio = on ? ratio : 0.f;
    EmuConfig.CurrentAspectRatio = on ? AspectRatioType::RAuto4_3_3_2 : AspectRatioType::R4_3;
}
