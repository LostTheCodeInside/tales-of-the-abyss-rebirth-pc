#pragma once

#include "runtime/gs/gs_backend.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <vector>

namespace toa::interp
{
class Sink;
class Interpolator;
}

// PCSX2's GS (hardware renderer, pcsx2gs.dll; libpcsx2gs.so on Vulkan on Linux) as the raster back end (docs/GS_PCSX2.md, phase 2). It takes the raw GIF
// stream and the vsyncs, and presents into a child window over the game window on its own (no PresentationFrame).
// Runs inside GSThreadedBackend: every call below happens on the GS thread, except the static ones.
// The default renderer; PS2X_GS_RENDERER=nativo (config.ini [Video] Renderizador=nativo) keeps the port's GS, and
// without the DLL the GPU back end stays.
struct HostNativeWindow; // ps2_host_backend.h

class GSPcsx2Backend final : public GSRasterBackend
{
public:
    // Main thread: true when PS2X_GS_RENDERER asks for it and pcsx2gs.dll (libpcsx2gs.so) loads.
    static bool Requested();
    // Main thread, after the game window exists: creates the child window the GS renders into, inside the host
    // window (ps2_host_backend.h's hostWindowNative(): the HWND on Windows, an X11 window on Linux).
    static void AttachHostWindow(const HostNativeWindow &parent);
    // Main thread, once per host frame: keeps the child window over the parent's client area.
    static void HostTick();
    // The child window exists (the host loop then leaves the screen to it).
    static bool Active();
    // Any thread: the host overlays drawn over the GS image (top: message box with background rgba and fade; bottom:
    // the FPS line). Empty = none.
    static void SetOsd(const char *top, uint32_t topRgba, float topAlpha, const char *bottom);
    // Any thread: the in-game menu (pcsx2gs_api.h set_menu: draw is a Pcsx2GsMenuFn, NULL hides it) and its input
    // (a Pcsx2GsMenuInput).
    static void SetMenu(void *draw, void *user);
    static void SetMenuInput(const void *input);
    // Main thread: hides the GS image while a host UI drawn by raylib (the F1 debugger) is open.
    static void SetHostUiVisible(bool visible);
    static bool HostUiVisible();
    // Any thread: fields presented so far (the F3 counter's "Screen").
    static uint64_t Presents();
    // Any thread: the GPU memory PCSX2's GS device uses (MB) as of its last query; 0 = no source (older library, no
    // budget query). Each call asks the library to query again on its GS thread, at most once a second.
    static uint64_t VramMB();
    // Any thread, every platform: the folder toa runs from (Windows: GetModuleFileNameW; Linux: /proc/self/exe; else the
    // current folder).
    static std::filesystem::path ExeFolder();
    // Any thread, every platform (texpack-native-1208): the texture pack folder, the one lookup for both renderers (the
    // PCSX2 GS's texture_dir, the native renderer's PS2X_NATIVE_TEXTURE_PACK, the dump folder): PS2X_PCSX2_TEXTURE_DIR, else
    // textures/SLUS-21386 in PS2X_DATA_DIR (unset: the exe folder), else the first of the exe folder and up to three folders
    // above it holding textures/SLUS-21386/replacements (a build folder's bin/ in the repository); with none, the data
    // folder's. fromEnv: it came from PS2X_PCSX2_TEXTURE_DIR. The caller checks <folder>/replacements.
    static std::filesystem::path TexturePackFolder(bool *fromEnv = nullptr);

    GSPcsx2Backend();
    ~GSPcsx2Backend() override;

    void Initialize(uint8_t *vram, uint32_t vramSize) override;
    void Reset() override;

    void Submit(const GSPrimitiveBatch &batch) override {}
    void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override {}
    void BeginTransfer(const GSTransferCommand &command) override;
    void UploadImage(const uint8_t *data, uint32_t sizeBytes) override {}

    void Flush() override {}
    void TextureFlush() override {}
    void Sync(GSSyncReason reason) override {}
    PresentationFrame Present(const GSPresentationRequest &request) override { return {}; }

    bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override { return false; }
    uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override;

    uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override { return 0u; }
    void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override {}
    void SnapshotVram(std::vector<uint8_t> &out) const override;
    GSTransferSnapshot GetTransferSnapshot() const override;

    // GS thread: the transfer's area as it is now, outside the GIF stream's own transfer (the async readback cache of
    // GSThreadedBackend refreshes its entries with it). False if the GS is not open.
    bool ReadTransfer(const GSTransferCommand &command, std::vector<uint8_t> &out);

    bool WantsRawGif() const override { return true; }
    void RawGif(const uint8_t *data, uint32_t sizeBytes) override;
    void VSync(const GSVSyncRegs &regs) override;
    void GsReset() override;
    // GS thread, before VSync: when the game thread ended that field (PS2X_FRAME_TIMES vsync_age_ms).
    void NoteVSyncIssued(std::chrono::steady_clock::time_point issued) { m_vsyncIssued = issued; }

    // PS2X_FRAME_RATE (docs/findings/021-high-fps.md): presents a second, 60 (default: the stream goes to the GS as it
    // came) or 120 (in-between images before each new game frame, src/render/interp). Any thread; read once.
    static uint32_t FrameRate();
    // GSThreadedBackend, at start: true while the game thread waits for the GS thread (or the GS thread is 2 fields
    // behind); ends a present hold and skips in-between images.
    void SetWaitProbe(std::function<bool()> probe) { m_waitProbe = std::move(probe); }
    bool SetFrameRateWaitProbe(std::function<bool()> probe) override
    {
        if (FrameRate() <= 60u)
            return false;
        SetWaitProbe(std::move(probe));
        return true;
    }

private:
    struct InterpSink;
    bool EnsureOpen();
    void WriteFrameTime(std::chrono::steady_clock::time_point presentStart, bool flipped, bool between = false);
    // PS2X_FRAME_RATE=120: the module's vsyncs. InterpVSync returns false when fast-forward skipped the real present.
    bool InterpVSync(const GSVSyncRegs &regs);
    void InterpPresent(const GSVSyncRegs &regs, bool between);
    void InterpPass(bool between);
    void InterpRestart(); // flush what is held and start over (state load, GS reset)
    void InterpFlush() const;

    bool m_open = false;
    bool m_failed = false;
    GSTransferCommand m_download{};
    uint32_t m_downloadLeft = 0u; // bytes of the current local -> host transfer not read yet
    uint32_t m_width = 0u, m_height = 0u;
    std::vector<uint8_t> m_pendingVram; // local memory to load once the GS is open
    uint32_t m_vramSize = 4u * 1024u * 1024u;
    uint64_t m_fields = 0u;              // vsyncs presented
    uint64_t m_gifBytes = 0u;
    uint64_t m_gifBytesAtPresent = 0u;
    uint64_t m_gifBytesAtFlip = 0u;       // PS2X_FRAME_TIMES: at the present of the game's last flip
    uint32_t m_presentsSinceFlip = 8u;
    uint64_t m_flipsAtPresent = ~0ull;    // asyncvif::displayFlipCount() at the previous present
    uint32_t m_flipCredit = 0u;           // flips not counted yet (at most 2)
    std::chrono::steady_clock::time_point m_lastPresent{};
    std::chrono::steady_clock::time_point m_ffLastPresent{}; // fast-forward: the last present that was not skipped
    std::chrono::steady_clock::time_point m_vsyncIssued{};

    // PS2X_FRAME_RATE=120 (GS thread only).
    std::unique_ptr<toa::interp::Sink> m_interpSink;
    std::unique_ptr<toa::interp::Interpolator> m_interp;
    std::function<bool()> m_waitProbe;
    std::chrono::steady_clock::time_point m_nextSlot{};   // earliest next present
    std::chrono::steady_clock::time_point m_passStart{};  // the pass being sent (cost check)
    std::chrono::steady_clock::time_point m_realStart{};  // the real pass of this vsync (PS2X_FRAME_TIMES submit_ms)
    double m_passEma = 0.0, m_realEma = 0.0;              // ms, in-between and real pass
    int32_t m_slotCredit = 2;                             // presents this vsync may still make (+2 per vsync)
    uint32_t m_fieldsSinceFrame = 1u;                     // vsyncs since a game frame was last shown
    bool m_frameShown = false;                            // this vsync showed a game frame (its real pass ran)
    bool m_realPresented = false;
    bool m_realFfSkipped = false;
    uint32_t m_betweenShots = 0u; // PS2X_FRAME_RATE_SNAPSHOTS (tests): in-between images written for this vsync
    struct InterpLog
    {
        uint32_t frames = 0u, interpolated = 0u, skipCost = 0u, skipMatch = 0u, cut = 0u, passthrough = 0u;
        uint32_t holdCut = 0u, creditSkip = 0u, passes = 0u;
        uint32_t presents = 0u, fields = 0u; // all presents (in-between and real) over the fields of these frames
        const char *why[8] = {};              // passthrough reasons (the module's FrameStats::why) and their counts
        uint32_t whyCount[8] = {};
        double passMs = 0.0, passMaxMs = 0.0, realMs = 0.0;
        uint32_t matchCount = 0u;
        float matchMs[600] = {};
    } m_ilog;
};
