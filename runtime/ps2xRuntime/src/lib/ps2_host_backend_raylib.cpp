// raylib backend of the host seam (ps2_host_backend.h): the raylib calls the runtime made itself before n3 S1, moved
// here unchanged; since S2 they sit behind the table kHostRaylib (ps2_host_backend_ops.h), the default one. The keys go
// through one table from our HostKey numbers to raylib's KEY_* values. raylib's audio device stays a plain function:
// it serves either window.
#include "ps2_host_backend_ops.h"

#include "raylib.h"
#include "rlgl.h"

#include <array>
#include <cstddef>
#include <vector>

#if defined(__linux__) && !defined(PLATFORM_VITA)
// GLFW's X11 natives (raylib links GLFW; GetWindowHandle gives the GLFWwindow* on Linux).
extern "C" unsigned long glfwGetX11Window(void *window);
extern "C" void *glfwGetX11Display(void);
extern "C" int glfwGetWindowAttrib(void *window, int attrib);
#endif

namespace
{
    constexpr std::array<int, static_cast<size_t>(HostKey::Count)> kRaylibKeys = {
        KEY_NULL,
        KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I, KEY_J, KEY_K, KEY_L, KEY_M,
        KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R, KEY_S, KEY_T, KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z,
        KEY_ZERO, KEY_ONE, KEY_TWO, KEY_THREE, KEY_FOUR, KEY_FIVE, KEY_SIX, KEY_SEVEN, KEY_EIGHT, KEY_NINE,
        KEY_F1, KEY_F2, KEY_F3, KEY_F4, KEY_F5, KEY_F6, KEY_F7, KEY_F8, KEY_F9, KEY_F10, KEY_F11, KEY_F12,
        KEY_KP_0, KEY_KP_1, KEY_KP_2, KEY_KP_3, KEY_KP_4, KEY_KP_5, KEY_KP_6, KEY_KP_7, KEY_KP_8, KEY_KP_9,
        KEY_ESCAPE, KEY_TAB, KEY_BACKSPACE, KEY_ENTER, KEY_KP_ENTER, KEY_INSERT, KEY_DELETE, KEY_PAUSE, KEY_HOME,
        KEY_END,
        KEY_LEFT, KEY_UP, KEY_RIGHT, KEY_DOWN, KEY_PAGE_UP, KEY_PAGE_DOWN, KEY_CAPS_LOCK, KEY_SPACE,
        KEY_COMMA, KEY_MINUS, KEY_PERIOD, KEY_SLASH, KEY_SEMICOLON, KEY_EQUAL, KEY_LEFT_BRACKET, KEY_BACKSLASH,
        KEY_RIGHT_BRACKET, KEY_APOSTROPHE, KEY_GRAVE,
        KEY_LEFT_SHIFT, KEY_RIGHT_SHIFT, KEY_LEFT_CONTROL, KEY_RIGHT_CONTROL, KEY_LEFT_ALT, KEY_RIGHT_ALT,
        KEY_NUM_LOCK, KEY_SCROLL_LOCK, KEY_PRINT_SCREEN, KEY_KB_MENU,
    };
    static_assert(kRaylibKeys[static_cast<size_t>(HostKey::Menu)] == KEY_KB_MENU, "HostKey table out of step");
    static_assert(kRaylibKeys[static_cast<size_t>(HostKey::Z)] == KEY_Z, "HostKey table out of step");
    static_assert(kRaylibKeys[static_cast<size_t>(HostKey::F12)] == KEY_F12, "HostKey table out of step");
    static_assert(kRaylibKeys[static_cast<size_t>(HostKey::Kp9)] == KEY_KP_9, "HostKey table out of step");
    static_assert(kRaylibKeys[static_cast<size_t>(HostKey::Grave)] == KEY_GRAVE, "HostKey table out of step");

    int raylibKey(HostKey key)
    {
        const size_t index = static_cast<size_t>(key);
        return index < kRaylibKeys.size() ? kRaylibKeys[index] : KEY_NULL;
    }

    int raylibButton(HostMouseButton button)
    {
        switch (button)
        {
        case HostMouseButton::Right:
            return MOUSE_BUTTON_RIGHT;
        case HostMouseButton::Middle:
            return MOUSE_BUTTON_MIDDLE;
        case HostMouseButton::Left:
        default:
            return MOUSE_BUTTON_LEFT;
        }
    }

    Color raylibColor(HostColor color, float alpha)
    {
        Color base = BLACK;
        const uint32_t rgb = static_cast<uint32_t>(color);
        if (hostIsRgb(color))
            base = Color{static_cast<unsigned char>(rgb >> 16u), static_cast<unsigned char>(rgb >> 8u), static_cast<unsigned char>(rgb), 255};
        else switch (color)
        {
        case HostColor::White:
            base = WHITE;
            break;
        case HostColor::RayWhite:
            base = RAYWHITE;
            break;
        case HostColor::Maroon:
            base = MAROON;
            break;
        case HostColor::Black:
        default:
            break;
        }
        return alpha >= 1.0f ? base : Fade(base, alpha);
    }

    Texture2D raylibTexture(const HostLegacyTexture &tex)
    {
        Texture2D texture{};
        texture.id = tex.id;
        texture.width = tex.width;
        texture.height = tex.height;
        texture.mipmaps = 1;
        texture.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
        return texture;
    }

    bool rayWindowOpen(const HostWindowConfig &config)
    {
        if (config.bare)
        {
            InitWindow(config.width, config.height, config.title);
            return true;
        }
        unsigned int flags = 0u;
        if (config.resizable)
            flags |= FLAG_WINDOW_RESIZABLE;
        if (config.alwaysRun)
            flags |= FLAG_WINDOW_ALWAYS_RUN;
        if (config.vsync)
            flags |= FLAG_VSYNC_HINT;
        SetConfigFlags(flags);
        InitWindow(config.width, config.height, config.title);
        SetExitKey(KEY_NULL);
        return true;
    }

    // raylib copies each image into GLFW's icon list (PLATFORM_DESKTOP): the title bar and taskbar on Windows, _NET_WM_ICON
    // on X11. GLFW has no window icons on macOS (glfwSetWindowIcon only reports FEATURE_UNAVAILABLE), so no call there.
    bool raySetWindowIcon(const HostIconImage *images, int count)
    {
    #if !defined(PLATFORM_VITA) && !defined(__APPLE__)
        if (!images || count < 1 || !IsWindowReady())
            return false;
        std::vector<Image> list;
        for (int i = 0; i < count; ++i)
        {
            if (images[i].size < 1 || !images[i].rgba)
                continue;
            Image image{};
            image.data = const_cast<uint8_t *>(images[i].rgba); // read only by SetWindowIcons
            image.width = image.height = images[i].size;
            image.mipmaps = 1;
            image.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
            list.push_back(image);
        }
        if (list.empty())
            return false;
        SetWindowIcons(list.data(), static_cast<int>(list.size()));
        return true;
    #else
        (void)images;
        (void)count;
        return false;
    #endif
    }

    void rayWindowClose() { CloseWindow(); }
    bool rayWindowReady() { return IsWindowReady(); }
    bool rayWindowShouldClose() { return WindowShouldClose(); }
    void rayWindowPollEvents() { PollInputEvents(); }
    bool rayWindowMinimized() { return IsWindowMinimized(); }
    bool rayWindowMaximized() { return IsWindowMaximized(); }
    bool rayWindowFocused() { return IsWindowFocused(); }
    void rayWindowMaximize() { MaximizeWindow(); }
    bool rayWindowBorderless() { return IsWindowState(FLAG_BORDERLESS_WINDOWED_MODE); }
    void rayWindowToggleBorderless() { ToggleBorderlessWindowed(); }
    int rayWindowWidth() { return GetScreenWidth(); }
    int rayWindowHeight() { return GetScreenHeight(); }

    HostNativeWindow rayWindowNative()
    {
        HostNativeWindow native{};
    #if defined(PLATFORM_VITA)
        return native;
    #else
        if (!IsWindowReady())
            return native;
        void *const handle = GetWindowHandle();
        if (!handle)
            return native;
    #if defined(_WIN32)
        native.kind = HostNativeWindow::Kind::Win32;
        native.window = reinterpret_cast<uintptr_t>(handle);
    #elif defined(__APPLE__)
        native.kind = HostNativeWindow::Kind::Cocoa;
        native.window = reinterpret_cast<uintptr_t>(handle);
    #elif defined(__linux__)
        native.kind = HostNativeWindow::Kind::X11;
        native.window = static_cast<uint64_t>(glfwGetX11Window(handle));
        native.display = reinterpret_cast<uintptr_t>(glfwGetX11Display());
    #endif
        return native;
    #endif
    }

    void raySetTargetFps(int fps) { SetTargetFPS(fps); }
    void rayWaitSeconds(double seconds) { WaitTime(seconds); }
    float rayFrameTime() { return GetFrameTime(); }

    bool rayKeyDown(HostKey key) { return IsKeyDown(raylibKey(key)); }
    bool rayKeyPressed(HostKey key) { return IsKeyPressed(raylibKey(key)); }
    bool rayMouseDown(HostMouseButton button) { return IsMouseButtonDown(raylibButton(button)); }
    bool rayMousePressed(HostMouseButton button) { return IsMouseButtonPressed(raylibButton(button)); }

    HostVec2 rayMouseDelta()
    {
        const Vector2 delta = GetMouseDelta();
        return {delta.x, delta.y};
    }

    HostVec2 rayMousePosition()
    {
        const Vector2 position = GetMousePosition();
        return {position.x, position.y};
    }

    float rayMouseWheel() { return GetMouseWheelMove(); }
    bool g_cursorCaptured = false; // rayCursorDisable's state (raylib tells hidden and captured not apart)
    void rayCursorEnable()
    {
        EnableCursor();
        g_cursorCaptured = false;
    }
    void rayCursorDisable()
    {
        DisableCursor();
        g_cursorCaptured = true;
    }

    HostCursorFacts rayCursorFacts()
    {
        HostCursorFacts facts;
        const Vector2 delta = GetMouseDelta();
        facts.active = delta.x != 0.0f || delta.y != 0.0f;
        for (int button : {MOUSE_BUTTON_LEFT, MOUSE_BUTTON_RIGHT, MOUSE_BUTTON_MIDDLE})
            facts.active = facts.active || IsMouseButtonPressed(button) || IsMouseButtonReleased(button);
        facts.over = IsCursorOnScreen();
#if defined(__linux__) && !defined(PLATFORM_VITA)
        // X11: a click with PCSX2's GS child window under the pointer reads as the pointer leaving (GLFW takes the leave
        // event for the child too). Then the server is asked where the pointer is.
        constexpr int kGlfwHovered = 0x0002000B; // GLFW_HOVERED
        if (!facts.over)
            if (void *const window = GetWindowHandle())
                facts.over = glfwGetWindowAttrib(window, kGlfwHovered) != 0;
#endif
        facts.captured = g_cursorCaptured;
        return facts;
    }

    void rayCursorShow(bool shown)
    {
        if (shown)
            ShowCursor();
        else
            HideCursor();
    }

    void rayLegacyUploadFrame(HostLegacyTexture &tex, const uint8_t *rgba, uint32_t width, uint32_t height)
    {
        if (tex.id == 0u || static_cast<uint32_t>(tex.width) != width || static_cast<uint32_t>(tex.height) != height)
        {
            if (tex.id != 0u)
                UnloadTexture(raylibTexture(tex));
            Image image = GenImageColor(static_cast<int>(width), static_cast<int>(height), BLACK);
            const Texture2D texture = LoadTextureFromImage(image);
            UnloadImage(image);
            SetTextureFilter(texture, TEXTURE_FILTER_BILINEAR);
            tex.id = texture.id;
            tex.width = texture.width;
            tex.height = texture.height;
        }
        UpdateTexture(raylibTexture(tex), rgba);
    }

    void rayLegacyUnloadTexture(HostLegacyTexture &tex)
    {
        if (tex.id != 0u)
            UnloadTexture(raylibTexture(tex));
        tex = {};
    }

    void rayLegacyBeginFrame()
    {
        BeginDrawing();
        ClearBackground(BLACK);
    }

    void rayLegacyEndFrame() { EndDrawing(); }

    void rayLegacyDrawTexture(const HostLegacyTexture &tex, float srcWidth, float srcHeight, float dstX, float dstY,
                               float dstWidth, float dstHeight)
    {
        DrawTexturePro(raylibTexture(tex), Rectangle{0.0f, 0.0f, srcWidth, srcHeight},
                       Rectangle{dstX, dstY, dstWidth, dstHeight}, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
    }

    int rayLegacyMeasureText(const char *text, int fontSize) { return MeasureText(text, fontSize); }

    void rayLegacyDrawRect(int x, int y, int width, int height, HostColor color, float alpha)
    {
        DrawRectangle(x, y, width, height, raylibColor(color, alpha));
    }

    void rayLegacyDrawText(const char *text, int x, int y, int fontSize, HostColor color, float alpha)
    {
        DrawText(text, x, y, fontSize, raylibColor(color, alpha));
    }

    void rayLegacySaveScreenshot(const char *path)
    {
        rlDrawRenderBatchActive();
        Image image = LoadImageFromScreen();
        ExportImage(image, path);
        UnloadImage(image);
    }
} // namespace

const HostBackendOps kHostRaylib = {
    "raylib",
    rayWindowOpen,
    rayWindowClose,
    rayWindowReady,
    rayWindowShouldClose,
    rayWindowPollEvents,
    rayWindowMinimized,
    rayWindowMaximized,
    rayWindowFocused,
    rayWindowMaximize,
    rayWindowBorderless,
    rayWindowToggleBorderless,
    rayWindowWidth,
    rayWindowHeight,
    rayWindowNative,
    raySetWindowIcon,
    raySetTargetFps,
    rayWaitSeconds,
    rayFrameTime,
    rayKeyDown,
    rayKeyPressed,
    rayMouseDown,
    rayMousePressed,
    rayMouseDelta,
    rayMousePosition,
    rayMouseWheel,
    rayCursorEnable,
    rayCursorDisable,
    rayCursorFacts,
    rayCursorShow,
    rayLegacyUploadFrame,
    rayLegacyUnloadTexture,
    rayLegacyBeginFrame,
    rayLegacyEndFrame,
    rayLegacyDrawTexture,
    rayLegacyMeasureText,
    rayLegacyDrawRect,
    rayLegacyDrawText,
    rayLegacySaveScreenshot,
};

void hostAudioDeviceInit() { InitAudioDevice(); }
bool hostAudioDeviceReady() { return IsAudioDeviceReady(); }
void hostAudioDeviceClose() { CloseAudioDevice(); }
