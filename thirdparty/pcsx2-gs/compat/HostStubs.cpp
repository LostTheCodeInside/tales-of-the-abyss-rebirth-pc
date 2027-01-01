// Host/VM functions PCSX2's GS calls, provided by the port instead of the rest of PCSX2 (docs/GS_PCSX2.md, phase 1).
// Most are empty: no OSD, no dumps, no video capture, no texture replacement yet. PCSX2 is GPL-3; so is this file.
#include "pcsx2gs_host.h"
#include "ps2_fps_bar.h"
#include "ps2_save_icon.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>

#include "Config.h"
#include "Counters.h"
#include "GS.h"
#include "GS/GS.h"
#include "GS/GSCapture.h"
#include "GS/GSDump.h"
#include "GS/GSPng.h"
#include "GS/Renderers/HW/GSTextureReplacements.h"
#include "BuildVersion.h"
#include "GSDumpReplayer.h"
#include "Host.h"
#include "ImGui/FullscreenUI.h"
#include "ImGui/ImGuiManager.h"
#include "Memory.h"
#include "MemoryTypes.h"
#include "MTGS.h"
#include "PerformanceMetrics.h"
#include "R5900.h"
#include "VMManager.h"
#include "common/CrashHandler.h"
#include "common/Image.h"
#include "common/StringUtil.h"
#include "imgui.h"
#include "imgui_freetype.h"
#include "imgui_internal.h" // RegisterUserTexture (the settings panel image)
#include "GS/Renderers/Common/GSDevice.h"

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cstdarg>
#include <cmath>
#include <filesystem>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#else
#include <sys/mman.h>
#endif

namespace
{
    WindowInfo g_window;
    double g_verticalFrequency = 59.94;

    // On-screen text (set_osd), drawn by ImGuiManager::RenderOSD on the GS thread.
    std::mutex g_osdMutex;
    std::string g_osdTop;
    std::string g_osdBottom;
    uint32_t g_osdTopRgba = 0;
    float g_osdTopAlpha = 1.0f;
    ImFont *g_osdFont = nullptr;

    std::string g_textureSerial; // SetTextureFolder: the pack folder's name

    // In-game menu (set_menu / menu_input): drawn by RenderOSD on the GS thread, input applied in NewFrame.
    std::mutex g_menuMutex;
    Pcsx2GsMenuFn g_menuDraw = nullptr;
    void *g_menuUser = nullptr;
    Pcsx2GsMenuInput g_menuInput{};
    float g_menuWheel = 0.0f;

    // The port's settings panel (pcsx2gs_set_panel): one RGBA image (straight alpha) over the screen dimmed with one
    // colour, drawn by RenderOSD on the GS thread. The image stays here so that a device reset shows it again.
    std::mutex g_panelMutex;
    std::vector<uint8_t> g_panelRgba;
    uint32_t g_panelWidth = 0, g_panelHeight = 0;
    int32_t g_panelX = 0, g_panelY = 0;
    uint32_t g_panelDim = 0;      // IM_COL32 layout: R in the low byte, alpha in the top one
    uint64_t g_panelVersion = 0;  // +1 at each set_panel
    std::atomic<uint64_t> g_panelPosted{0}; // = g_panelVersion, read without the lock (no panel: one load per present)
    // GS thread only: the ImGui texture that holds the image, the version it holds, textures on their way out.
    ImTextureData *g_panelTexture = nullptr;
    uint64_t g_panelShown = 0;
    std::vector<ImTextureData *> g_panelRetired;

    int UiBeginWindow(const char *title, int *open, float width, float height)
    {
        // Text and window follow the window's size (sized for ~900 lines; never larger than the screen).
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        const float scale = std::clamp(display.y / 900.0f, 0.7f, 1.8f);
        ImGui::GetStyle().FontScaleMain = scale;
        width = std::min(width * scale, display.x - 24.0f);
        height = std::min(height * scale, display.y - 24.0f);
        ImGui::SetNextWindowSize(ImVec2(width, height), ImGuiCond_Appearing);
        ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        bool keep = open ? *open != 0 : true;
        const bool visible = ImGui::Begin(title, open ? &keep : nullptr, ImGuiWindowFlags_NoCollapse);
        if (open)
            *open = keep ? 1 : 0;
        return visible ? 1 : 0;
    }
    void UiEndWindow() { ImGui::End(); }
    int UiBeginTabBar(const char *id) { return ImGui::BeginTabBar(id) ? 1 : 0; }
    void UiEndTabBar() { ImGui::EndTabBar(); }
    int UiBeginTab(const char *label) { return ImGui::BeginTabItem(label) ? 1 : 0; }
    void UiEndTab() { ImGui::EndTabItem(); }
    void UiText(const char *text) { ImGui::TextUnformatted(text ? text : ""); }
    void UiTextWrapped(const char *text) { ImGui::TextWrapped("%s", text ? text : ""); }
    void UiTextDisabled(const char *text) { ImGui::TextDisabled("%s", text ? text : ""); }
    void UiTextColored(uint32_t rgba, const char *text)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(rgba));
        ImGui::TextUnformatted(text ? text : "");
        ImGui::PopStyleColor();
    }
    void UiHeading(const char *text)
    {
        ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.35f);
        ImGui::TextUnformatted(text ? text : "");
        ImGui::PopFont();
    }
    int UiCheckbox(const char *label, int *value)
    {
        bool checked = value && *value != 0;
        const bool changed = ImGui::Checkbox(label, &checked);
        if (value)
            *value = checked ? 1 : 0;
        return changed ? 1 : 0;
    }
    int UiButton(const char *label) { return ImGui::Button(label) ? 1 : 0; }
    void UiSameLine() { ImGui::SameLine(); }
    void UiSeparator() { ImGui::Separator(); }
    void UiSpacing() { ImGui::Spacing(); }
    int UiBeginChild(const char *id, float width, float height)
    {
        return ImGui::BeginChild(id, ImVec2(width, height), ImGuiChildFlags_Borders) ? 1 : 0;
    }
    void UiEndChild() { ImGui::EndChild(); }
    void UiPushId(int id) { ImGui::PushID(id); }
    void UiPopId() { ImGui::PopID(); }
    int UiCombo(const char *label, int *current, const char *const *items, int count)
    {
        int value = current ? *current : 0;
        const bool changed = ImGui::Combo(label, &value, items, count);
        if (current)
            *current = value;
        return changed ? 1 : 0;
    }
    int UiRadio(const char *label, int active) { return ImGui::RadioButton(label, active != 0) ? 1 : 0; }
    int UiSmallButton(const char *label) { return ImGui::SmallButton(label) ? 1 : 0; }
    void UiSeparatorText(const char *text) { ImGui::SeparatorText(text ? text : ""); }
    void UiIndent() { ImGui::Indent(); }
    void UiUnindent() { ImGui::Unindent(); }
    void UiSetNextWidth(float width)
    {
        if (width > 0.0f)
            ImGui::SetNextItemWidth(width * ImGui::GetStyle().FontScaleMain);
    }
    void UiBeginDisabled(int disabled) { ImGui::BeginDisabled(disabled != 0); }
    void UiEndDisabled() { ImGui::EndDisabled(); }

    const Pcsx2GsUi g_ui = {2u, UiBeginWindow, UiEndWindow, UiBeginTabBar, UiEndTabBar, UiBeginTab, UiEndTab, UiText,
                            UiTextWrapped, UiTextDisabled, UiTextColored, UiHeading, UiCheckbox, UiButton, UiSameLine,
                            UiSeparator, UiSpacing, UiBeginChild, UiEndChild, UiPushId, UiPopId, UiCombo, UiRadio,
                            UiSmallButton, UiSeparatorText, UiIndent, UiUnindent, UiSetNextWidth, UiBeginDisabled,
                            UiEndDisabled};

    // The menu's look: ImGui's dark style with the launcher's red.
    void ApplyMenuStyle()
    {
        ImGui::StyleColorsDark();
        ImGuiStyle &style = ImGui::GetStyle();
        style.WindowRounding = 4.0f;
        style.FrameRounding = 3.0f;
        style.TabRounding = 3.0f;
        style.WindowPadding = ImVec2(16.0f, 14.0f);
        style.ItemSpacing = ImVec2(10.0f, 8.0f);
        ImVec4 *colors = style.Colors;
        const ImVec4 red(0.79f, 0.12f, 0.09f, 1.0f), redHot(0.89f, 0.20f, 0.16f, 1.0f), redDark(0.45f, 0.07f, 0.05f, 1.0f);
        colors[ImGuiCol_WindowBg] = ImVec4(0.07f, 0.07f, 0.08f, 0.94f);
        colors[ImGuiCol_TitleBg] = colors[ImGuiCol_TitleBgCollapsed] = ImVec4(0.12f, 0.06f, 0.05f, 1.0f);
        colors[ImGuiCol_TitleBgActive] = redDark;
        colors[ImGuiCol_Tab] = ImVec4(0.18f, 0.10f, 0.09f, 1.0f);
        colors[ImGuiCol_TabHovered] = redHot;
        colors[ImGuiCol_TabSelected] = red;
        colors[ImGuiCol_Button] = ImVec4(0.30f, 0.31f, 0.33f, 1.0f);
        colors[ImGuiCol_ButtonHovered] = redHot;
        colors[ImGuiCol_ButtonActive] = red;
        colors[ImGuiCol_CheckMark] = redHot;
        colors[ImGuiCol_FrameBg] = ImVec4(0.14f, 0.14f, 0.16f, 1.0f);
        colors[ImGuiCol_FrameBgHovered] = ImVec4(0.24f, 0.12f, 0.11f, 1.0f);
        colors[ImGuiCol_Header] = ImVec4(0.30f, 0.09f, 0.07f, 1.0f);
        colors[ImGuiCol_HeaderHovered] = redHot;
        colors[ImGuiCol_NavCursor] = ImVec4(0.91f, 0.75f, 0.16f, 1.0f);
    }

    // The latest menu input as ImGui events (ImGui drops the ones that repeat the current state).
    void ApplyMenuInput()
    {
        Pcsx2GsMenuInput input;
        float wheel;
        bool active;
        {
            std::lock_guard<std::mutex> lock(g_menuMutex);
            input = g_menuInput;
            wheel = g_menuWheel;
            g_menuWheel = 0.0f;
            active = g_menuDraw != nullptr;
        }
        ImGuiIO &io = ImGui::GetIO();
        if (!active)
            input = Pcsx2GsMenuInput{-FLT_MAX, -FLT_MAX};
        io.AddMousePosEvent(input.mouse_x, input.mouse_y);
        for (int button = 0; button < 3; ++button)
            io.AddMouseButtonEvent(button, (input.mouse_buttons >> button) & 1u);
        if (wheel != 0.0f)
            io.AddMouseWheelEvent(0.0f, wheel);
        const auto key = [&](ImGuiKey imguiKey, uint32_t bits, uint32_t bit) { io.AddKeyEvent(imguiKey, (bits & bit) != 0u); };
        key(ImGuiKey_UpArrow, input.keys, PCSX2GS_KEY_UP);
        key(ImGuiKey_DownArrow, input.keys, PCSX2GS_KEY_DOWN);
        key(ImGuiKey_LeftArrow, input.keys, PCSX2GS_KEY_LEFT);
        key(ImGuiKey_RightArrow, input.keys, PCSX2GS_KEY_RIGHT);
        key(ImGuiKey_Enter, input.keys, PCSX2GS_KEY_ENTER);
        key(ImGuiKey_Space, input.keys, PCSX2GS_KEY_SPACE);
        key(ImGuiKey_Escape, input.keys, PCSX2GS_KEY_ESCAPE);
        key(ImGuiKey_Tab, input.keys, PCSX2GS_KEY_TAB);
        key(ImGuiMod_Shift, input.keys, PCSX2GS_KEY_SHIFT);
        key(ImGuiMod_Ctrl, input.keys, PCSX2GS_KEY_CTRL);
        key(ImGuiKey_GamepadDpadUp, input.pad, PCSX2GS_PAD_UP);
        key(ImGuiKey_GamepadDpadDown, input.pad, PCSX2GS_PAD_DOWN);
        key(ImGuiKey_GamepadDpadLeft, input.pad, PCSX2GS_PAD_LEFT);
        key(ImGuiKey_GamepadDpadRight, input.pad, PCSX2GS_PAD_RIGHT);
        key(ImGuiKey_GamepadFaceDown, input.pad, PCSX2GS_PAD_ACCEPT);
        key(ImGuiKey_GamepadFaceRight, input.pad, PCSX2GS_PAD_BACK);
        key(ImGuiKey_GamepadL1, input.pad, PCSX2GS_PAD_L1);
        key(ImGuiKey_GamepadR1, input.pad, PCSX2GS_PAD_R1);
    }
}

void pcsx2gs::SetMenu(Pcsx2GsMenuFn draw, void *user)
{
    std::lock_guard<std::mutex> lock(g_menuMutex);
    g_menuDraw = draw;
    g_menuUser = user;
}

void pcsx2gs::MenuInput(const Pcsx2GsMenuInput *input)
{
    if (!input)
        return;
    std::lock_guard<std::mutex> lock(g_menuMutex);
    g_menuWheel += input->wheel;
    g_menuInput = *input;
}

namespace
{
    std::atomic<bool> g_saveIcon{false};
    const std::chrono::steady_clock::time_point g_saveIconClock = std::chrono::steady_clock::now();
}

void pcsx2gs::SetSaveIcon(bool on)
{
    g_saveIcon.store(on, std::memory_order_relaxed);
}

void pcsx2gs::SetOsd(const char *top, uint32_t topRgba, float topAlpha, const char *bottom)
{
    std::lock_guard<std::mutex> lock(g_osdMutex);
    g_osdTop = top ? top : "";
    g_osdBottom = bottom ? bottom : "";
    g_osdTopRgba = topRgba;
    g_osdTopAlpha = std::clamp(topAlpha, 0.0f, 1.0f);
}

void pcsx2gs::SetPanel(const uint8_t *rgba, uint32_t width, uint32_t height, int32_t x, int32_t y, uint32_t dimRgba)
{
    constexpr uint32_t kMaxSide = 8192u; // the panel is a few hundred pixels; anything past this is a caller error
    const bool show = rgba && width && height && width <= kMaxSide && height <= kMaxSide;
    std::lock_guard<std::mutex> lock(g_panelMutex);
    if (show)
        g_panelRgba.assign(rgba, rgba + static_cast<size_t>(width) * height * 4u);
    else
        std::vector<uint8_t>().swap(g_panelRgba);
    g_panelWidth = show ? width : 0u;
    g_panelHeight = show ? height : 0u;
    g_panelX = x;
    g_panelY = y;
    g_panelDim = dimRgba;
    g_panelPosted.store(++g_panelVersion, std::memory_order_release);
}

namespace
{
    // ImGui destroys a texture over the next frames (the device may still use it); it is unregistered once gone.
    void RetirePanelTexture()
    {
        if (!g_panelTexture)
            return;
        g_panelTexture->WantDestroyNextFrame = true;
        g_panelRetired.push_back(g_panelTexture);
        g_panelTexture = nullptr;
    }

    void SweepPanelTextures()
    {
        for (size_t i = 0; i < g_panelRetired.size();)
        {
            ImTextureData *texture = g_panelRetired[i];
            if (texture->Status != ImTextureStatus_Destroyed)
            {
                ++i;
                continue;
            }
            ImGui::UnregisterUserTexture(texture);
            IM_DELETE(texture);
            g_panelRetired.erase(g_panelRetired.begin() + static_cast<std::ptrdiff_t>(i));
        }
    }

    // GS thread, inside RenderOSD: brings the texture up to the last set_panel and draws it on top of everything.
    void DrawPanel()
    {
        if (!g_panelTexture && g_panelRetired.empty() && g_panelPosted.load(std::memory_order_acquire) == g_panelShown)
            return; // no panel (the usual case)
        SweepPanelTextures();
        uint32_t width, height, dim;
        int32_t x, y;
        {
            std::lock_guard<std::mutex> lock(g_panelMutex);
            width = g_panelWidth;
            height = g_panelHeight;
            x = g_panelX;
            y = g_panelY;
            dim = g_panelDim;
            if (g_panelVersion != g_panelShown)
            {
                g_panelShown = g_panelVersion;
                if (g_panelTexture && (!width || g_panelTexture->Width != static_cast<int>(width) ||
                                       g_panelTexture->Height != static_cast<int>(height)))
                    RetirePanelTexture();
                if (width)
                {
                    if (!g_panelTexture)
                    {
                        g_panelTexture = IM_NEW(ImTextureData)();
                        g_panelTexture->Create(ImTextureFormat_RGBA32, static_cast<int>(width), static_cast<int>(height));
                        ImGui::RegisterUserTexture(g_panelTexture);
                    }
                    else if (g_panelTexture->Status == ImTextureStatus_OK || g_panelTexture->Status == ImTextureStatus_WantUpdates)
                    {
                        g_panelTexture->UpdateRect = {0, 0, static_cast<unsigned short>(width), static_cast<unsigned short>(height)};
                        g_panelTexture->UsedRect = g_panelTexture->UpdateRect;
                        g_panelTexture->Status = ImTextureStatus_WantUpdates;
                    }
                    std::memcpy(g_panelTexture->Pixels, g_panelRgba.data(), g_panelRgba.size());
                }
            }
        }
        if (!g_panelTexture || !width)
            return;
        ImDrawList *list = ImGui::GetForegroundDrawList();
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        if (dim >> 24u)
            list->AddRectFilled(ImVec2(0.0f, 0.0f), display, dim);
        // Inside the back buffer: an image from an older window size keeps its top left on screen (ImGui clips the rest).
        const float maxX = std::max(0.0f, display.x - static_cast<float>(width));
        const float maxY = std::max(0.0f, display.y - static_cast<float>(height));
        const ImVec2 at(std::clamp(static_cast<float>(x), 0.0f, maxX), std::clamp(static_cast<float>(y), 0.0f, maxY));
        list->AddImage(g_panelTexture->GetTexRef(), at, ImVec2(at.x + static_cast<float>(width), at.y + static_cast<float>(height)));
    }

    // Before the ImGui context goes (device close or reset): the device textures back, the ImGui ones freed. The image
    // itself stays, so the next device draws it again.
    void ShutdownPanel()
    {
        RetirePanelTexture();
        for (ImTextureData *texture : g_panelRetired)
        {
            if (auto *gsTexture = static_cast<GSTexture *>(texture->BackendUserData); gsTexture && g_gs_device)
                g_gs_device->Recycle(gsTexture);
            texture->BackendUserData = nullptr;
            texture->SetTexID(ImTextureID_Invalid);
            texture->Status = ImTextureStatus_Destroyed;
            ImGui::UnregisterUserTexture(texture);
            IM_DELETE(texture);
        }
        g_panelRetired.clear();
        g_panelShown = 0;
    }
}

void pcsx2gs::SetRenderWindow(const WindowInfo &window)
{
    g_window = window;
}

void pcsx2gs::SetFolders(const std::string &resources, const std::string &cache)
{
    EmuFolders::Resources = resources;
    EmuFolders::Cache = cache;
}

void pcsx2gs::SetTextureFolder(const std::string &folder)
{
    std::filesystem::path path(folder);
    while (!path.empty() && !path.has_filename())
        path = path.parent_path();
    if (path.filename() == "replacements")
        path = path.parent_path();
    EmuFolders::Textures = path.parent_path().string();
    g_textureSerial = path.filename().string();
}

void pcsx2gs::SetVerticalFrequency(double hz)
{
    g_verticalFrequency = hz;
}

// --- configuration and emulator state the GS reads ---
// BuildVersion.cpp of PCSX2 comes from its git checkout (svnrev.h); the Vulkan device reports this version to the
// driver. The PCSX2 commit thirdparty/pcsx2 was copied from (thirdparty/README.md).
namespace BuildVersion
{
    const char *GitTag = "2954ebe";
    bool GitTaggedCommit = false;
    int GitTagHi = 0;
    int GitTagMid = 0;
    int GitTagLo = 0;
    const char *GitRev = "2954ebe";
    const char *GitHash = "2954ebe6965669219f1bbd256e958fbd8f83a85d";
    const char *GitDate = "2026-10-11";
}

Pcsx2Config EmuConfig;
bool FMVstarted = false;
alignas(16) cpuRegistersPack _cpuRegistersPack;
alignas(__pagealignsize) u8 eeHw[Ps2MemSize::Hardware];

namespace EmuFolders
{
    std::string Cache;
    std::string Logs;
    std::string Resources;
    std::string Snapshots;
    std::string Textures;
    std::string Videos;
}

Pcsx2Config::Pcsx2Config()
{
    bitset = 0;
}

Pcsx2Config::PadOptions::PadOptions()
{
    bitset = 0;
}

double GetVerticalFrequency()
{
    return g_verticalFrequency;
}

const char *ReportVideoMode()
{
    return "NTSC";
}

const char *ReportInterlaceMode()
{
    return "Progressive";
}

// The software renderer's JIT code lives in PCSX2's code reservation; here only that part (64 MB) exists.
u8 *SysMemory::GetCodePtr(size_t offset)
{
#if defined(_WIN32)
    static u8 *base = static_cast<u8 *>(
        VirtualAlloc(nullptr, HostMemoryMap::SWrecSize, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
#else
    static u8 *base = []
    {
        void *memory = mmap(nullptr, HostMemoryMap::SWrecSize, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        return memory == MAP_FAILED ? nullptr : static_cast<u8 *>(memory);
    }();
#endif
    if (!base || offset < HostMemoryMap::SWrecOffset || offset > HostMemoryMap::SWrecOffset + HostMemoryMap::SWrecSize)
        return nullptr;
    return base + (offset - HostMemoryMap::SWrecOffset);
}

// --- Host ---
std::string_view Host::TranslateToStringView(const std::string_view context, const std::string_view msg)
{
    return msg;
}

std::string Host::TranslateToString(const std::string_view context, const std::string_view msg)
{
    return std::string(msg);
}

void Host::AddKeyedOSDMessage(std::string key, std::string message, float duration)
{
    std::fprintf(stderr, "[pcsx2-gs] %s\n", message.c_str());
}

void Host::AddIconOSDMessage(std::string key, const char *icon, const std::string_view message, float duration)
{
    std::fprintf(stderr, "[pcsx2-gs] %.*s\n", static_cast<int>(message.size()), message.data());
}

void Host::ReportErrorAsync(const std::string_view title, const std::string_view message)
{
    std::fprintf(stderr, "[pcsx2-gs] %.*s: %.*s\n", static_cast<int>(title.size()), title.data(), static_cast<int>(message.size()),
                 message.data());
}

// As PCSX2's pcsx2/Host.cpp (the Vulkan device reports errors through it).
void Host::ReportFormattedErrorAsync(const std::string_view title, const char *format, ...)
{
    std::va_list ap;
    va_start(ap, format);
    std::string message(StringUtil::StdStringFromFormatV(format, ap));
    va_end(ap);
    ReportErrorAsync(title, message);
}

void Host::RunOnCPUThread(std::function<void()> function, bool block)
{
    function();
}

bool Host::GetBaseBoolSettingValue(const char *section, const char *key, bool default_value)
{
    return default_value;
}

std::string Host::GetStringSettingValue(const char *section, const char *key, const char *default_value)
{
    return default_value ? default_value : "";
}

std::optional<WindowInfo> Host::AcquireRenderWindow(bool recreate_window)
{
    return g_window;
}

void Host::BeginPresentFrame()
{
}

void Host::ReleaseRenderWindow()
{
}

bool Host::IsFullscreen()
{
    return false;
}

void Host::SetFullscreen(bool enabled)
{
}

// --- VM / GS thread ---
bool VMManager::HasValidVM()
{
    return true;
}

// The texture replacement folder is <EmuFolders::Textures>/<serial>/replacements; with SetTextureFolder the serial is
// the name of the folder given (a pack folder named anything, e.g. kept beside PCSX2's own).
std::string VMManager::GetDiscSerial()
{
    return g_textureSerial.empty() ? std::string("SLUS-21209") : g_textureSerial;
}

std::string VMManager::GetTitle(bool prefer_en)
{
    return "Urban Reign";
}

u32 VMManager::GetDiscCRC()
{
    return 0u;
}

const std::vector<u32> &VMManager::Internal::GetSoftwareRendererProcessorList()
{
    static const std::vector<u32> none;
    return none;
}

void MTGS::WaitGS(bool syncRegs, bool weakWait, bool isMTVU)
{
}

void MTGS::RunOnGSThread(AsyncCallType func)
{
    func();
}

void MTGS::ApplySettings()
{
}

void MTGS::ToggleSoftwareRendering()
{
}

bool GSDumpReplayer::IsReplayingDump()
{
    return false;
}

bool GSDumpReplayer::IsRunner()
{
    return false;
}

void GSDumpReplayer::RenderUI()
{
}

void GSDumpReplayer::UpdateGSStats()
{
}

void CrashHandler::WriteDumpForCaller()
{
}

// --- performance metrics ---
void PerformanceMetrics::Update(bool gs_register_write, bool fb_blit, bool is_skipping_present)
{
}

void PerformanceMetrics::OnGPUPresent(float gpu_time, u64 vs_invocations, u64 ps_invocations)
{
}

void PerformanceMetrics::SetGSSWThreadCount(u32 count)
{
}

void PerformanceMetrics::SetGSSWThread(u32 index, Threading::ThreadHandle thread)
{
}

PerformanceMetrics::InternalFPSMethod PerformanceMetrics::GetInternalFPSMethod()
{
    return InternalFPSMethod::None;
}

void PerformanceMetrics::StartSavingMetrics(u32 seconds)
{
}

bool PerformanceMetrics::IsSavingMetrics()
{
    return false;
}

void PerformanceMetrics::DumpSavedMetrics()
{
}

// --- ImGui: the devices draw ImGui's lists at every present, so a context and a frame must exist. No OSD yet: the
// lists stay empty (ImGuiManager.cpp of PCSX2 also loads its fonts, styles and the OSD, left out here).
bool ImGuiManager::Initialize()
{
    if (!ImGui::GetCurrentContext())
    {
        ImGui::CreateContext();
        ImGuiIO &io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset | ImGuiBackendFlags_RendererHasTextures |
                           ImGuiBackendFlags_HasGamepad;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
        ApplyMenuStyle();
        io.DisplayFramebufferScale = ImVec2(1, 1);
        // The OSD font: PCSX2's Roboto when resources/fonts has it, else ImGui's built-in one.
        const std::string roboto = EmuFolders::Resources + "/fonts/Roboto-Regular.ttf";
        std::error_code error;
        g_osdFont = std::filesystem::exists(roboto, error) ? io.Fonts->AddFontFromFileTTF(roboto.c_str(), 20.0f) : nullptr;
        if (!g_osdFont)
            g_osdFont = io.Fonts->AddFontDefault();
    }
    WindowResized();
    NewFrame();
    return true;
}

void ImGuiManager::Shutdown(bool clear_state)
{
    if (ImGui::GetCurrentContext())
    {
        ShutdownPanel();
        ImGui::DestroyContext();
    }
}

void ImGuiManager::WindowResized()
{
    if (ImGui::GetCurrentContext())
        ImGui::GetIO().DisplaySize = ImVec2(static_cast<float>(std::max(1u, g_window.surface_width)),
                                            static_cast<float>(std::max(1u, g_window.surface_height)));
}

void ImGuiManager::RequestScaleUpdate()
{
}

void ImGuiManager::ReloadFonts()
{
}

void ImGuiManager::NewFrame()
{
    ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
    ApplyMenuInput();
    ImGui::NewFrame();
}

void ImGuiManager::SkipFrame()
{
    ImGui::EndFrame();
    NewFrame();
}

// The port's overlays (the host loop draws them with raylib under its own GS): a message box at the top left
// (save-state messages, notes) and the F3 FPS line at the bottom left, sized like the raylib ones.
void ImGuiManager::RenderOSD()
{
    Pcsx2GsMenuFn menu;
    void *menuUser;
    {
        std::lock_guard<std::mutex> lock(g_menuMutex);
        menu = g_menuDraw;
        menuUser = g_menuUser;
    }
    if (menu)
        menu(&g_ui, menuUser);

    std::string top, bottom;
    uint32_t topRgba;
    float topAlpha;
    {
        std::lock_guard<std::mutex> lock(g_osdMutex);
        top = g_osdTop;
        bottom = g_osdBottom;
        topRgba = g_osdTopRgba;
        topAlpha = g_osdTopAlpha;
    }
    if (!(top.empty() || topAlpha <= 0.0f) || !bottom.empty())
    {
        ImDrawList *list = ImGui::GetForegroundDrawList();
        ImFont *font = g_osdFont ? g_osdFont : ImGui::GetFont();
        const float height = ImGui::GetIO().DisplaySize.y;
        const float size = std::max(16.0f, std::floor(height / 36.0f));
        const auto box = [&](const std::string &text, float x, float y, ImU32 background, ImU32 foreground)
        {
            const ImVec2 extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text.c_str());
            list->AddRectFilled(ImVec2(x - 8.0f, y - 6.0f), ImVec2(x + extent.x + 8.0f, y + extent.y + 6.0f), background);
            list->AddText(font, size, ImVec2(x, y), foreground, text.c_str());
        };
        if (!top.empty() && topAlpha > 0.0f)
        {
            const auto channel = [&](int shift) { return static_cast<int>((topRgba >> shift) & 0xFFu); };
            const int alpha = static_cast<int>(channel(24) * topAlpha);
            box(top, 24.0f, 20.0f, IM_COL32(channel(0), channel(8), channel(16), alpha),
                IM_COL32(255, 255, 255, static_cast<int>(255 * topAlpha)));
        }
        // The FPS bar: the shared layout's rectangles (ps2_fps_bar.h), the same pixels as in the other renderers.
        if (!bottom.empty())
            ps2_fps_bar::layout(bottom.c_str(), static_cast<int>(ImGui::GetIO().DisplaySize.x), static_cast<int>(height),
                                [&](int x0, int y0, int x1, int y1, ps2_fps_bar::Kind kind)
                                {
                                    const uint32_t rgb = kind == ps2_fps_bar::Kind::Box ? ps2_fps_bar::kBoxRgb
                                                         : kind == ps2_fps_bar::Kind::Border ? ps2_fps_bar::kBorderRgb
                                                                                             : ps2_fps_bar::kTextRgb;
                                    list->AddRectFilled(ImVec2(static_cast<float>(x0), static_cast<float>(y0)),
                                                        ImVec2(static_cast<float>(x1), static_cast<float>(y1)),
                                                        IM_COL32(rgb >> 16u, (rgb >> 8u) & 0xFFu, rgb & 0xFFu, 255));
                                });
    }
    // The save icon (ps2_save_icon.h): the same rectangles as the other renderers, top left; under the message box or
    // the port's panel image (a quest or achievement card) while one sits in its place.
    if (g_saveIcon.load(std::memory_order_relaxed))
    {
        ps2_save_icon::Clear clear;
        {
            std::lock_guard<std::mutex> lock(g_panelMutex);
            // only a card: a low image near the top (not the settings panel, the notice or the skip ring)
            const ImVec2 display = ImGui::GetIO().DisplaySize;
            const int64_t bottom = int64_t(g_panelY) + g_panelHeight;
            if (g_panelWidth && g_panelHeight && g_panelY > 0 && g_panelHeight * 5.0f <= display.y && bottom * 3 <= int64_t(display.y))
                clear = {static_cast<int>(bottom), g_panelX};
        }
        {
            std::lock_guard<std::mutex> lock(g_osdMutex);
            const float height = ImGui::GetIO().DisplaySize.y;
            const int box = static_cast<int>(26.0f + std::max(16.0f, std::floor(height / 36.0f))); // RenderOSD's box, above
            if (!g_osdTop.empty() && g_osdTopAlpha > 0.0f && clear.bottom < box)
                clear = {box, 0};
        }
        ImDrawList *list = ImGui::GetForegroundDrawList();
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_saveIconClock).count();
        ps2_save_icon::layout(static_cast<int>(ImGui::GetIO().DisplaySize.x), static_cast<int>(ImGui::GetIO().DisplaySize.y), seconds,
                              [&](int x0, int y0, int x1, int y1, uint32_t rgb, float alpha)
                              {
                                  list->AddRectFilled(ImVec2(static_cast<float>(x0), static_cast<float>(y0)),
                                                      ImVec2(static_cast<float>(x1), static_cast<float>(y1)),
                                                      IM_COL32(rgb >> 16u, (rgb >> 8u) & 0xFFu, rgb & 0xFFu,
                                                               static_cast<int>(std::lround(std::clamp(alpha, 0.0f, 1.0f) * 255.0f))));
                              },
                              clear);
    }
    DrawPanel(); // the settings panel over everything, the FPS bar included
}

void FullscreenUI::Render()
{
}

const ImFontLoader *ImGuiFreeType::GetFontLoader()
{
    return nullptr;
}

// --- GS dumps, video capture, PNG snapshots (left out) ---
std::unique_ptr<GSDumpBase> GSDumpBase::CreateUncompressedDump(const std::string &fn, const std::string &serial, u32 crc, u32 screenshot_width,
                                                               u32 screenshot_height, const u32 *screenshot_pixels, const freezeData &fd,
                                                               const GSPrivRegSet *regs)
{
    return nullptr;
}

std::unique_ptr<GSDumpBase> GSDumpBase::CreateXzDump(const std::string &fn, const std::string &serial, u32 crc, u32 screenshot_width,
                                                     u32 screenshot_height, const u32 *screenshot_pixels, const freezeData &fd,
                                                     const GSPrivRegSet *regs)
{
    return nullptr;
}

std::unique_ptr<GSDumpBase> GSDumpBase::CreateZstDump(const std::string &fn, const std::string &serial, u32 crc, u32 screenshot_width,
                                                      u32 screenshot_height, const u32 *screenshot_pixels, const freezeData &fd,
                                                      const GSPrivRegSet *regs)
{
    return nullptr;
}

void GSDumpBase::ReadFIFO(u32 size)
{
}

void GSDumpBase::Transfer(int index, const u8 *mem, size_t size)
{
}

bool GSDumpBase::VSync(int field, bool last, const GSPrivRegSet *regs)
{
    return false;
}

bool GSCapture::BeginCapture(float fps, GSVector2i recommendedResolution, float aspect, std::string filename)
{
    return false;
}

bool GSCapture::DeliverVideoFrame(GSTexture *stex)
{
    return false;
}

void GSCapture::EndCapture()
{
}

bool GSCapture::IsCapturing()
{
    return false;
}

bool GSCapture::IsCapturingVideo()
{
    return false;
}

GSVector2i GSCapture::GetSize()
{
    return GSVector2i(0, 0);
}

std::string GSCapture::GetNextCaptureFileName()
{
    return {};
}

void GSCapture::Flush()
{
}

bool GSPng::Save(GSPng::Format fmt, const std::string &file, const u8 *image, int w, int h, int pitch, int compression, bool rb_swapped)
{
    return false;
}

RGBA8Image::RGBA8Image() = default;

RGBA8Image::RGBA8Image(RGBA8Image &&move)
    : Image(move)
{
}

bool RGBA8Image::SaveToFile(const char *filename, u8 quality) const
{
    return false;
}
