// The SDL3 host window's ImGui layer (n3 S5b, ps2_host_ui.h): Dear ImGui on the main thread, drawn by the native
// renderer's overlay pass (n3 S5c, render_device.h OverlayList). Built with the debug UI (PS2X_ENABLE_DEBUG_UI) and
// the native renderer; main.cpp registers the hooks before the runtime starts.
//
// - The ImGui context is made on the first draw of an armed legacy frame, on the SDL3 window (imgui_impl_sdl3); it
//   writes no imgui.ini and opens no gamepad (ps2_host_gamepads owns them).
// - A legacy frame that draws nothing starts no ImGui frame and hands the renderer no overlay (nullptr), so the
//   present is the same as with no UI at all.
// - At the frame's end ImGui's draw data is copied into an OverlayList (vertices, 16-bit indices, commands, and every
//   live texture) and handed to the GS worker through the native present mailbox; the worker never touches ImGui.
// - Textures (ImGuiBackendFlags_RendererHasTextures): the host keeps a copy of each texture's pixels, replaced as a
//   whole on each change (copy on write: a list on its way keeps the old copy); an ImTextureData is marked done only
//   after its pixels are copied. The ids and versions never repeat in a process, so a device's copy keyed by id is
//   never mistaken for a new texture's.
// - SDL events reach ImGui only while the last frame had an ImGui frame (nothing else empties ImGui's input queue).
// Main thread only.

#include "ps2_host_cursor.h"
#include "ps2_host_ui.h"
#include "render/native_present.h"
#include "render/render_device.h"

#include <SDL3/SDL.h>
#include <backends/imgui_impl_sdl3.h>
#include <imgui.h>

#include <cfloat>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace
{
    using toa::render::OverlayCommand;
    using toa::render::OverlayList;
    using toa::render::OverlayTexture;
    using toa::render::OverlayVertex;

    static_assert(sizeof(ImDrawIdx) == 2, "OverlayList indices are 16-bit");
    static_assert(sizeof(ImDrawVert) == sizeof(OverlayVertex) && offsetof(ImDrawVert, pos) == offsetof(OverlayVertex, x) &&
                      offsetof(ImDrawVert, uv) == offsetof(OverlayVertex, u) &&
                      offsetof(ImDrawVert, col) == offsetof(OverlayVertex, color),
                  "OverlayVertex must match ImDrawVert");

    struct Mirror
    {
        uint64_t version = 0;
        uint32_t width = 0, height = 0;
        std::shared_ptr<const std::vector<uint8_t>> rgba;
    };

    // The SDL hints imgui_impl_sdl3's init sets globally; they are put back right after it, so the window keeps the
    // input behaviour it has without the UI.
    const char *const kImplHints[] = {SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, SDL_HINT_MOUSE_AUTO_CAPTURE,
                                      "SDL_BORDERLESS_WINDOWED_STYLE"};

    struct State
    {
        ImGuiContext *context = nullptr;
        SDL_Window *window = nullptr;
        bool failed = false;      // the context could not be made: no ImGui layer for the rest of the run
        bool legacyFrame = false; // between beginFrame and endFrame
        bool inFrame = false;     // an ImGui frame is open
        bool hadFrame = false;    // the last legacy frame had an ImGui frame
        bool submitted = false;   // the mailbox holds a list of ours
        bool wantKeyboard = false, wantMouse = false;
        std::unordered_map<uint64_t, Mirror> textures;
    };
    State g;
    uint64_t g_nextId = 1;      // never reset (see the top)
    uint64_t g_nextVersion = 1; // never reset

    void submitNone()
    {
        if (g.submitted)
        {
            toa::render::overlaySubmit(nullptr);
            g.submitted = false;
        }
    }

    void shutdown()
    {
        if (!g.context)
            return;
        ImGui::SetCurrentContext(g.context);
        if (g.inFrame)
            ImGui::EndFrame();
        ImGui_ImplSDL3_Shutdown();
        for (ImTextureData *tex : ImGui::GetPlatformIO().Textures)
            if (tex->RefCount == 1)
            {
                tex->SetTexID(ImTextureID_Invalid);
                tex->SetStatus(ImTextureStatus_Destroyed);
            }
        ImGuiIO &io = ImGui::GetIO();
        io.BackendRendererName = nullptr;
        io.BackendFlags &= ~(ImGuiBackendFlags_RendererHasVtxOffset | ImGuiBackendFlags_RendererHasTextures);
        ImGui::DestroyContext(g.context);
        submitNone();
        const bool failed = g.failed, legacyFrame = g.legacyFrame;
        g = State{};
        g.failed = failed;
        g.legacyFrame = legacyFrame;
    }

    bool ensureContext()
    {
        SDL_Window *window = static_cast<SDL_Window *>(hostSdlWindow());
        if (g.context && g.window != window)
            shutdown();
        if (g.context)
        {
            ImGui::SetCurrentContext(g.context);
            return true;
        }
        if (g.failed || !window)
            return false;

        IMGUI_CHECKVERSION();
        ImGuiContext *previous = ImGui::GetCurrentContext();
        g.context = ImGui::CreateContext();
        ImGui::SetCurrentContext(g.context);
        ImGuiIO &io = ImGui::GetIO();
        io.IniFilename = nullptr; // no imgui.ini next to the game
        io.LogFilename = nullptr;
        io.BackendRendererName = "toa_native_overlay";
        io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset | ImGuiBackendFlags_RendererHasTextures;
        io.Fonts->TexMaxWidth = static_cast<int>(toa::render::kOverlayMaxTextureSide);
        io.Fonts->TexMaxHeight = static_cast<int>(toa::render::kOverlayMaxTextureSide);
        // As rlImGuiSetup(true) on raylib's window: the dark style and ImGui's own 13 px font.
        ImGui::StyleColorsDark();
        ImFontConfig font;
        font.SizePixels = 13.0f;
        font.PixelSnapH = true;
        io.Fonts->AddFontDefault(&font);

        std::string saved[3];
        bool had[3];
        for (int i = 0; i < 3; ++i)
        {
            const char *v = SDL_GetHint(kImplHints[i]);
            had[i] = v != nullptr;
            saved[i] = v ? v : "";
        }
        const bool ok = ImGui_ImplSDL3_InitForOther(window);
        for (int i = 0; i < 3; ++i)
        {
            if (had[i])
                SDL_SetHint(kImplHints[i], saved[i].c_str());
            else
                SDL_ResetHint(kImplHints[i]);
        }
        if (!ok)
        {
            std::cerr << "[host-ui] imgui_impl_sdl3 init failed; no ImGui layer on the SDL3 window" << std::endl;
            io.BackendRendererName = nullptr;
            io.BackendFlags &= ~(ImGuiBackendFlags_RendererHasVtxOffset | ImGuiBackendFlags_RendererHasTextures);
            ImGui::DestroyContext(g.context);
            ImGui::SetCurrentContext(previous);
            g.context = nullptr;
            g.failed = true;
            return false;
        }
        ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_Manual, nullptr, 0);
        g.window = window;
        return true;
    }

    // ImGui's texture requests, answered on the main thread: the pixels are copied first, then the status is set.
    void syncTextures()
    {
        for (ImTextureData *tex : ImGui::GetPlatformIO().Textures)
        {
            switch (tex->Status)
            {
            case ImTextureStatus_WantCreate:
            case ImTextureStatus_WantUpdates:
            {
                uint64_t id = static_cast<uint64_t>(tex->TexID);
                if (tex->Status == ImTextureStatus_WantCreate || id == 0u || !g.textures.count(id))
                {
                    g.textures.erase(id);
                    id = g_nextId++;
                    tex->SetTexID(static_cast<ImTextureID>(id));
                }
                const uint32_t w = static_cast<uint32_t>(tex->Width), h = static_cast<uint32_t>(tex->Height);
                auto rgba = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(w) * h * 4u);
                if (tex->Pixels && tex->Format == ImTextureFormat_RGBA32)
                    std::memcpy(rgba->data(), tex->Pixels, rgba->size());
                else if (tex->Pixels && tex->Format == ImTextureFormat_Alpha8)
                    for (size_t i = 0, n = static_cast<size_t>(w) * h; i < n; ++i)
                    {
                        uint8_t *p = &(*rgba)[i * 4u];
                        p[0] = p[1] = p[2] = 255u;
                        p[3] = tex->Pixels[i];
                    }
                Mirror &m = g.textures[id];
                m.version = g_nextVersion++;
                m.width = w;
                m.height = h;
                m.rgba = std::move(rgba);
                tex->SetStatus(ImTextureStatus_OK);
                break;
            }
            case ImTextureStatus_WantDestroy:
                // Not used by this frame (ImGui counts UnusedFrames > 0); lists already on their way keep their copy.
                g.textures.erase(static_cast<uint64_t>(tex->TexID));
                tex->SetTexID(ImTextureID_Invalid);
                tex->SetStatus(ImTextureStatus_Destroyed);
                break;
            default:
                break;
            }
        }
    }

    // The overlay of the frame just rendered, or nullptr when it draws nothing.
    std::shared_ptr<OverlayList> buildList(const ImDrawData &dd)
    {
        if (dd.TotalIdxCount <= 0 || dd.DisplaySize.x < 1.0f || dd.DisplaySize.y < 1.0f)
            return nullptr;
        auto list = std::make_shared<OverlayList>();
        list->displayX = dd.DisplayPos.x;
        list->displayY = dd.DisplayPos.y;
        list->displayWidth = dd.DisplaySize.x;
        list->displayHeight = dd.DisplaySize.y;
        list->vertices.reserve(static_cast<size_t>(dd.TotalVtxCount));
        list->indices.reserve(static_cast<size_t>(dd.TotalIdxCount));
        size_t textureBytes = 0;
        for (const auto &[id, m] : g.textures)
        {
            // A texture over the limits is left out; the commands that use it are dropped below.
            if (m.width > toa::render::kOverlayMaxTextureSide || m.height > toa::render::kOverlayMaxTextureSide ||
                list->textures.size() >= toa::render::kOverlayMaxTextures ||
                textureBytes + m.rgba->size() > toa::render::kOverlayMaxTextureBytes)
                continue;
            textureBytes += m.rgba->size();
            list->textures.push_back(OverlayTexture{id, m.version, m.width, m.height, m.rgba});
        }
        const auto listed = [&](uint64_t id)
        {
            for (const OverlayTexture &t : list->textures)
                if (t.id == id)
                    return true;
            return false;
        };
        for (const ImDrawList *cl : dd.CmdLists)
        {
            const size_t vtxBase = list->vertices.size(), idxBase = list->indices.size();
            // The limits cut at a draw list's end.
            if (vtxBase + static_cast<size_t>(cl->VtxBuffer.Size) > toa::render::kOverlayMaxVertices ||
                idxBase + static_cast<size_t>(cl->IdxBuffer.Size) > toa::render::kOverlayMaxIndices)
                break;
            list->vertices.resize(vtxBase + static_cast<size_t>(cl->VtxBuffer.Size));
            if (cl->VtxBuffer.Size > 0)
                std::memcpy(&list->vertices[vtxBase], cl->VtxBuffer.Data,
                            static_cast<size_t>(cl->VtxBuffer.Size) * sizeof(ImDrawVert));
            list->indices.insert(list->indices.end(), cl->IdxBuffer.Data, cl->IdxBuffer.Data + cl->IdxBuffer.Size);
            for (const ImDrawCmd &cmd : cl->CmdBuffer)
            {
                // No user callbacks: nothing of ours adds one (ImDrawCallback_ResetRenderState has nothing to reset).
                if (cmd.UserCallback || cmd.ElemCount == 0u)
                    continue;
                if (cmd.ClipRect.z <= cmd.ClipRect.x || cmd.ClipRect.w <= cmd.ClipRect.y)
                    continue;
                if (static_cast<size_t>(cmd.IdxOffset) + cmd.ElemCount > static_cast<size_t>(cl->IdxBuffer.Size) ||
                    cmd.VtxOffset > static_cast<unsigned>(cl->VtxBuffer.Size))
                    continue;
                const uint64_t texture = static_cast<uint64_t>(cmd.GetTexID());
                if (!listed(texture) || list->commands.size() >= toa::render::kOverlayMaxCommands)
                    continue;
                OverlayCommand c;
                c.clip[0] = cmd.ClipRect.x;
                c.clip[1] = cmd.ClipRect.y;
                c.clip[2] = cmd.ClipRect.z;
                c.clip[3] = cmd.ClipRect.w;
                c.texture = texture;
                c.indexOffset = static_cast<uint32_t>(idxBase + cmd.IdxOffset);
                c.indexCount = cmd.ElemCount;
                c.vertexOffset = static_cast<uint32_t>(vtxBase + cmd.VtxOffset);
                list->commands.push_back(c);
            }
        }
        if (list->commands.empty() || !toa::render::overlayValid(*list))
            return nullptr;
        return list;
    }

    ImU32 hostColor(HostColor color, float alpha)
    {
        // raylib's colours and Fade (ps2_host_backend_raylib.cpp raylibColor).
        int r = 0, gr = 0, b = 0;
        const uint32_t rgb = static_cast<uint32_t>(color);
        if (hostIsRgb(color))
        {
            r = (rgb >> 16u) & 0xFFu;
            gr = (rgb >> 8u) & 0xFFu;
            b = rgb & 0xFFu;
        }
        else switch (color)
        {
        case HostColor::White:
            r = gr = b = 255;
            break;
        case HostColor::RayWhite:
            r = gr = b = 245;
            break;
        case HostColor::Maroon:
            r = 190;
            gr = 33;
            b = 55;
            break;
        case HostColor::Black:
        default:
            break;
        }
        int a = 255;
        if (!(alpha >= 1.0f))
            a = static_cast<int>(255.0f * (alpha > 0.0f ? alpha : 0.0f));
        return IM_COL32(r, gr, b, a);
    }

    // ---- the hooks ----

    void uiEvent(const void *sdlEvent)
    {
        if (!g.context || !g.hadFrame || !sdlEvent)
            return;
        ImGui::SetCurrentContext(g.context);
        ImGui_ImplSDL3_ProcessEvent(static_cast<const SDL_Event *>(sdlEvent));
    }

    void uiBeginFrame()
    {
        g.legacyFrame = true;
    }

    bool uiNeedFrame()
    {
        if (!g.legacyFrame)
            return false;
        if (g.inFrame)
            return true;
        if (!ensureContext())
            return false;
        if (!g.hadFrame)
        {
            // Events were not passed on since the last ImGui frame: forget the keys and buttons held then, and take
            // the pointer from SDL.
            ImGuiIO &io = ImGui::GetIO();
            io.ClearInputKeys();
            io.ClearInputMouse();
            if (SDL_GetMouseFocus() == g.window)
            {
                float x = 0.0f, y = 0.0f;
                SDL_GetMouseState(&x, &y);
                io.AddMousePosEvent(x, y);
            }
        }
        // The back end shows the pointer and sets its shape at every frame: not while the pointer rule hides it.
        if (hostCursorHidden())
            ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
        else
            ImGui::GetIO().ConfigFlags &= ~ImGuiConfigFlags_NoMouseCursorChange;
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();
        g.inFrame = true;
        return true;
    }

    void uiEndFrame()
    {
        g.legacyFrame = false;
        if (!g.inFrame)
        {
            // The pointer shape ImGui set last (a resize arrow, a text bar) would otherwise stay.
            if (g.hadFrame && g.window && !SDL_GetWindowRelativeMouseMode(g.window))
                SDL_SetCursor(SDL_GetDefaultCursor());
            g.hadFrame = false;
            g.wantKeyboard = g.wantMouse = false;
            submitNone();
            return;
        }
        ImGui::SetCurrentContext(g.context);
        ImGui::Render();
        g.inFrame = false;
        g.hadFrame = true;
        const ImGuiIO &io = ImGui::GetIO();
        g.wantKeyboard = io.WantCaptureKeyboard;
        g.wantMouse = io.WantCaptureMouse;
        syncTextures();
        const ImDrawData *dd = ImGui::GetDrawData();
        std::shared_ptr<OverlayList> list = dd ? buildList(*dd) : nullptr;
        if (!list)
        {
            submitNone();
            return;
        }
        toa::render::overlaySubmit(std::move(list));
        g.submitted = true;
    }

    int uiMeasureText(const char *text, int fontSize)
    {
        if (!text || fontSize <= 0 || !uiNeedFrame())
            return 0;
        const ImVec2 size = ImGui::GetFont()->CalcTextSizeA(static_cast<float>(fontSize), FLT_MAX, 0.0f, text);
        return static_cast<int>(size.x);
    }

    void uiDrawRect(int x, int y, int width, int height, HostColor color, float alpha)
    {
        if (width <= 0 || height <= 0 || !uiNeedFrame())
            return;
        ImGui::GetForegroundDrawList()->AddRectFilled(ImVec2(static_cast<float>(x), static_cast<float>(y)),
                                                      ImVec2(static_cast<float>(x) + static_cast<float>(width),
                                                             static_cast<float>(y) + static_cast<float>(height)),
                                                      hostColor(color, alpha));
    }

    void uiDrawText(const char *text, int x, int y, int fontSize, HostColor color, float alpha)
    {
        if (!text || !*text || fontSize <= 0 || !uiNeedFrame())
            return;
        ImGui::GetForegroundDrawList()->AddText(ImGui::GetFont(), static_cast<float>(fontSize),
                                                ImVec2(static_cast<float>(x), static_cast<float>(y)),
                                                hostColor(color, alpha), text);
    }

    bool uiWantKeyboard()
    {
        return g.wantKeyboard;
    }

    bool uiWantMouse()
    {
        return g.wantMouse;
    }

    void uiWindowClosing()
    {
        shutdown();
    }

    const HostUiHooks kHooks = {uiEvent,   uiBeginFrame, uiEndFrame,     uiNeedFrame, uiMeasureText, uiDrawRect,
                                uiDrawText, uiWantKeyboard, uiWantMouse, uiWindowClosing};
} // namespace

void toaHostUiInstall()
{
    // Not on raylib's window: ImGui is rlImGui's there (ps2_debug_panel.cpp), and hostSdlWindow() stays nullptr.
    hostUiSetHooks(&kHooks);
}
