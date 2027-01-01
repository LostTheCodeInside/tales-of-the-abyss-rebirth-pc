// The host seam's backend table (n3 S2): hostBackendSelect picks raylib or SDL3 once, and every seam function forwards
// to the picked table (one indirect call per query). raylib is the default table, so a runtime that never selects
// behaves as before.
#include "ps2_host_backend_ops.h"
#include "ps2_host_ui.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <utility>
#if !defined(_WIN32) && !defined(PLATFORM_VITA)
#include <signal.h>
#include <unistd.h>
#endif

namespace
{
    // Written only by hostBackendSelect and hostWindowOpen, on the main thread before any other thread starts.
    const HostBackendOps *g_host = &kHostRaylib;
    HostCursorRule g_cursor;   // main thread
    bool g_cursorKept = false; // main thread; a window of ours took the mouse at the last tick
    bool g_cursorKeep = false; // main thread; hostCursorKeep since the last tick
    [[maybe_unused]] bool g_sdl3Picked = false; // SDL3 chosen; hostWindowOpen still falls back if SDL fails

    void selectLine(const char *backend, const char *why)
    {
        std::cerr << "[host-window] " << backend;
        if (why && *why)
            std::cerr << " (" << why << ")";
        std::cerr << std::endl;
    }

#if !defined(_WIN32) && !defined(PLATFORM_VITA)
    // SIGTERM / SIGINT (POSIX): the first one closes the game as the window's close button does (hostWindowShouldClose
    // turns true; the main loop stops, the memory cards commit at exit, the exit lines print); a second one ends the
    // process at once with the default action. The handler only touches lock-free atomics and calls signal + raise
    // (async-signal-safe). Windows keeps its console handling.
    std::atomic<int> g_stopSignal{0};
    constexpr unsigned kStopDeadlineSeconds = 15u;
    static_assert(std::atomic<int>::is_always_lock_free, "the signal handler needs a lock-free atomic");

    void onStopSignal(int sig)
    {
        int none = 0;
        if (!g_stopSignal.compare_exchange_strong(none, sig, std::memory_order_relaxed))
        {
            ::signal(sig, SIG_DFL);
            ::raise(sig);
        }
    }

    void installStopSignals()
    {
        static bool installed = false; // main thread only (hostWindowOpen)
        if (installed)
            return;
        installed = true;
        struct sigaction action{};
        action.sa_handler = onStopSignal;
        sigemptyset(&action.sa_mask);
        action.sa_flags = SA_RESTART; // a blocking call elsewhere carries on instead of failing with EINTR
        for (int sig : {SIGTERM, SIGINT})
            if (::sigaction(sig, &action, nullptr) != 0)
                std::fprintf(stderr, "[host-window] signal %d: no handler (%s), it ends the game at once\n", sig,
                             std::strerror(errno));
    }

    bool stopSignalled()
    {
        const int sig = g_stopSignal.load(std::memory_order_relaxed);
        if (sig == 0)
            return false;
        static std::atomic<bool> told{false};
        if (!told.exchange(true))
        {
            // bounded exit: if the exit path hangs (a game thread that never stops), SIGALRM's default action ends
            // the process; the cards then stay at their last commit, as after SIGKILL
            ::signal(SIGALRM, SIG_DFL);
            ::alarm(kStopDeadlineSeconds);
            std::fprintf(stderr, "[host-window] %s: closing as for the window (a second one ends the game at once; "
                                 "ended anyway after %u s)\n",
                         sig == SIGTERM ? "SIGTERM" : sig == SIGINT ? "SIGINT" : "signal", kStopDeadlineSeconds);
        }
        return true;
    }
#else
    void installStopSignals() {}
    bool stopSignalled() { return false; }
#endif
} // namespace

HostWindowBackend hostBackendSelect(const HostBackendRequest &request)
{
    g_host = &kHostRaylib;
    g_sdl3Picked = false;
    const char *value = std::getenv("PS2X_HOST_WINDOW");
    if (!value || !*value || std::strcmp(value, "raylib") == 0)
    {
        selectLine("raylib", nullptr);
        return HostWindowBackend::Raylib;
    }
    if (std::strcmp(value, "sdl3") != 0)
    {
        std::cerr << "[host-window] raylib (unknown PS2X_HOST_WINDOW=" << value << "; use raylib or sdl3)" << std::endl;
        return HostWindowBackend::Raylib;
    }
#if !defined(PS2X_HAS_SDL3) || defined(PLATFORM_VITA)
    (void)request;
    selectLine("raylib", "sdl3 asked for, but this build has no SDL3 (PS2X_ENABLE_SDL_INPUT=OFF)");
    return HostWindowBackend::Raylib;
#else
    if (!request.pcsx2Gs && !request.nativePresent)
    {
        selectLine("raylib", "sdl3 needs PCSX2's GS or the native renderer's Vulkan present (PS2X_GS_RENDERER=pcsx2 or native-vk); this renderer presents through raylib");
        return HostWindowBackend::Raylib;
    }
    if (request.hostPresent)
    {
        selectLine("raylib", "sdl3 asked for, but PS2X_HOST_PRESENT=1 needs raylib's present");
        return HostWindowBackend::Raylib;
    }
    g_sdl3Picked = true;
    return HostWindowBackend::Sdl3; // the line follows from hostWindowOpen, once the window is open or has failed
#endif
}

#if !defined(PS2X_HAS_SDL3) || defined(PLATFORM_VITA)
HostPresentArea hostWindowPresentArea() { return {}; }
float hostDisplayRefreshHz() { return 0.0f; }
#endif

HostWindowBackend hostBackendActive()
{
#if defined(PS2X_HAS_SDL3) && !defined(PLATFORM_VITA)
    if (g_host == &kHostSdl3)
        return HostWindowBackend::Sdl3;
#endif
    return HostWindowBackend::Raylib;
}

void hostWindowOpen(const HostWindowConfig &config)
{
    installStopSignals();
#if defined(PS2X_HAS_SDL3) && !defined(PLATFORM_VITA)
    if (g_sdl3Picked && !config.bare)
    {
        g_sdl3Picked = false;
        if (kHostSdl3.windowOpen(config))
        {
            g_host = &kHostSdl3;
            selectLine("sdl3", nullptr);
            return;
        }
        selectLine("raylib", "sdl3 could not open the window (see the line above)");
    }
#endif
    g_host = &kHostRaylib;
    kHostRaylib.windowOpen(config);
}

void hostWindowClose()
{
    hostCursorRelease();
    g_host->windowClose();
}
bool hostWindowReady() { return g_host->windowReady(); }
bool hostWindowShouldClose() { return stopSignalled() || g_host->windowShouldClose(); }
void hostWindowPollEvents() { g_host->windowPollEvents(); }
bool hostWindowMinimized() { return g_host->windowMinimized(); }
bool hostWindowMaximized() { return g_host->windowMaximized(); }
bool hostWindowFocused() { return g_host->windowFocused(); }
void hostWindowMaximize() { g_host->windowMaximize(); }
bool hostWindowBorderless() { return g_host->windowBorderless(); }
void hostWindowToggleBorderless() { g_host->windowToggleBorderless(); }
int hostWindowWidth() { return g_host->windowWidth(); }
int hostWindowHeight() { return g_host->windowHeight(); }
bool hostWindowSetIcon(const HostIconImage *images, int count) { return g_host->windowSetIcon(images, count); }
HostNativeWindow hostWindowNative() { return g_host->windowNative(); }
void hostSetTargetFps(int fps) { g_host->setTargetFps(fps); }
void hostWaitSeconds(double seconds) { g_host->waitSeconds(seconds); }
float hostFrameTime() { return g_host->frameTime(); }

bool hostKeyDown(HostKey key) { return g_host->keyDown(key); }
bool hostKeyPressed(HostKey key) { return g_host->keyPressed(key); }
bool hostMouseDown(HostMouseButton button) { return g_host->mouseDown(button); }
bool hostMousePressed(HostMouseButton button) { return g_host->mousePressed(button); }
HostVec2 hostMouseDelta() { return g_host->mouseDelta(); }
HostVec2 hostMousePosition() { return g_host->mousePosition(); }
float hostMouseWheel() { return g_host->mouseWheel(); }
void hostCursorEnable() { g_host->cursorEnable(); }
void hostCursorDisable() { g_host->cursorDisable(); }

void hostCursorTick(bool keepVisible)
{
    if (!g_host->windowReady())
        return;
    HostCursorFacts facts = g_host->cursorFacts();
    facts.focused = g_host->windowFocused();
    g_cursorKept = std::exchange(g_cursorKeep, false);
    facts.keep = keepVisible || g_cursorKept;
    const uint64_t now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                   std::chrono::steady_clock::now().time_since_epoch())
                                                   .count());
    const bool was = g_cursor.hidden();
    if (const bool hidden = g_cursor.update(now, facts); hidden != was)
        g_host->cursorShow(!hidden);
}

void hostCursorRelease()
{
    if (g_cursor.hidden())
        g_host->cursorShow(true);
    g_cursor.reset();
}

void hostCursorKeep() { g_cursorKeep = true; }
bool hostCursorKept() { return g_cursorKept; }
bool hostCursorHidden() { return g_cursor.hidden(); }

void hostLegacyUploadFrame(HostLegacyTexture &tex, const uint8_t *rgba, uint32_t width, uint32_t height)
{
    g_host->legacyUploadFrame(tex, rgba, width, height);
}
void hostLegacyUnloadTexture(HostLegacyTexture &tex) { g_host->legacyUnloadTexture(tex); }
void hostLegacyBeginFrame() { g_host->legacyBeginFrame(); }
void hostLegacyEndFrame() { g_host->legacyEndFrame(); }
void hostLegacyDrawTexture(const HostLegacyTexture &tex, float srcWidth, float srcHeight, float dstX, float dstY,
                           float dstWidth, float dstHeight)
{
    g_host->legacyDrawTexture(tex, srcWidth, srcHeight, dstX, dstY, dstWidth, dstHeight);
}
int hostLegacyMeasureText(const char *text, int fontSize) { return g_host->legacyMeasureText(text, fontSize); }
void hostLegacyDrawRect(int x, int y, int width, int height, HostColor color, float alpha)
{
    g_host->legacyDrawRect(x, y, width, height, color, alpha);
}
void hostLegacyDrawText(const char *text, int x, int y, int fontSize, HostColor color, float alpha)
{
    g_host->legacyDrawText(text, x, y, fontSize, color, alpha);
}
void hostLegacySaveScreenshot(const char *path) { g_host->legacySaveScreenshot(path); }

namespace
{
    std::atomic<const HostUiHooks *> g_hostUi{nullptr};
    std::atomic<bool> g_hostUiArmed{false};
} // namespace

void hostUiSetHooks(const HostUiHooks *hooks) { g_hostUi.store(hooks, std::memory_order_release); }
const HostUiHooks *hostUiRegisteredHooks() { return g_hostUi.load(std::memory_order_acquire); }
void hostUiArm(bool armed) { g_hostUiArmed.store(armed, std::memory_order_release); }
const HostUiHooks *hostUiHooks()
{
    return g_hostUiArmed.load(std::memory_order_acquire) ? g_hostUi.load(std::memory_order_acquire) : nullptr;
}
void *hostSdlWindow()
{
#if defined(PS2X_HAS_SDL3) && !defined(PLATFORM_VITA)
    if (g_host == &kHostSdl3)
        return sdl3HostWindow();
#endif
    return nullptr;
}
