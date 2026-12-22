#pragma once

#include "runtime/gs/gs_types.h"

#include <cstdint>
#include <functional>
#include <vector>

struct HostNativeWindow; // ps2_host_backend.h

// Privileged registers at a vsync, PS2 map order (PMODE ... BGCOLOR at 0x12000000 + 0x10 * i), then CSR, IMR, BUSDIR,
// SIGLBLID. Same layout as pcsx2gs_api.h's Pcsx2GsPrivRegs.
struct GSVSyncRegs
{
    uint64_t regset1[15]{};
    uint64_t csr = 0;
    uint64_t imr = 0;
    uint64_t busdir = 0;
    uint64_t siglblid = 0;
};

class GSRasterBackend
{
public:
    virtual ~GSRasterBackend() = default;

    virtual void Initialize(uint8_t *vram, uint32_t vramSize) = 0;
    virtual void Reset() = 0;

    virtual void Submit(const GSPrimitiveBatch &batch) = 0;
    virtual void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) = 0;

    virtual void BeginTransfer(const GSTransferCommand &command) = 0;
    virtual void UploadImage(const uint8_t *data, uint32_t sizeBytes) = 0;

    virtual void Flush() = 0;
    virtual void TextureFlush() = 0;
    virtual void Sync(GSSyncReason reason) = 0;
    virtual PresentationFrame Present(const GSPresentationRequest &request) = 0;

    virtual bool ClearFramebuffer(const GSContext &context, uint32_t rgba) = 0;
    virtual uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) = 0;

    virtual uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const = 0;
    virtual void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) = 0;
    virtual void SnapshotVram(std::vector<uint8_t> &out) const = 0;
    virtual GSTransferSnapshot GetTransferSnapshot() const = 0;

    // Back ends that take the GIF stream itself (PCSX2's GS, gs_pcsx2_backend.cpp) instead of the decoded primitives:
    // the front end still parses the stream (SIGNAL/FINISH/LABEL, transfers) but sends no draws, CLUT loads or image
    // data, and passes the bytes it consumed, the vsyncs and GS resets here.
    // gscost-1219 lever 1 (PS2X_GS_TAG_BATCH, default on, =0 off): the primitives of one PACKED vertex-only GIF tag in one call. They share
    // one GSDrawState (a vertex-only tag cannot change it); vertices holds vertexCount per primitive, in order. The default
    // gives each primitive to Submit as a batch of its own (same order, same bytes); a back end may take them faster.
    virtual bool WantsSpans() const { return false; }
    virtual void SubmitSpan(const GSDrawState &state, const GSVertex *vertices, uint32_t primitives, uint8_t vertexCount)
    {
        GSPrimitiveBatch batch{};
        batch.state = state;
        batch.vertexCount = vertexCount;
        for (uint32_t p = 0; p < primitives; ++p)
        {
            for (uint8_t i = 0; i < vertexCount; ++i)
                batch.vertices[i] = vertices[p * vertexCount + i];
            Submit(batch);
        }
    }
    virtual bool WantsRawGif() const { return false; }
    virtual void RawGif(const uint8_t *data, uint32_t sizeBytes) {}
    virtual void VSync(const GSVSyncRegs &regs) {}
    virtual void GsReset() {}

    // Back ends that put the picture on the host window themselves (the native renderer under PS2X_HOST_WINDOW=sdl3,
    // n3 S4): CanPresent says the device can, AttachPresentWindow makes the window's surface (the GS thread, once,
    // after the window opened), DetachPresentWindow drops it (before the window closes). While PresentsItself,
    // Present draws the frame on the window and returns no pixels, and the threaded back end does not wait for it.
    virtual bool CanPresent() const { return false; }
    virtual bool AttachPresentWindow(const HostNativeWindow & /*window*/) { return false; }
    virtual void DetachPresentWindow() {}
    virtual bool PresentsItself() const { return false; }
    // While PresentsItself, presents are queued behind the draws: this returns once the previous one is done. The
    // caller then reads the display registers and calls Present with no draw queued in between (GS's state lock), so
    // the present shows the frame buffer DISPFB names as it is at the present's place in the queue. A request read
    // before the wait is stale by then: the game has flipped and draws into the buffer the request still names.
    virtual void WaitPresentSlot() {}
    // While PresentsItself: true when WaitPresentSlot would return at once (PS2X_NATIVE_PRESENT_AT_VSYNC: the EE
    // thread queues the present only then and never waits for the GS thread).
    virtual bool PresentSlotFree() { return true; }
    // PS2X_FRAME_RATE above 60 (finding 021): a raw GIF back end that makes in-between images takes the threaded
    // back end's probe (true while the game thread waits for the GS thread, or the GS thread is 2 fields behind; ends
    // a present hold and skips in-between images) and returns true; the threaded back end then queues up to 128
    // chunks. The default: no in-between images.
    virtual bool SetFrameRateWaitProbe(std::function<bool()> /*probe*/) { return false; }
    // With the wait probe: the fields the game thread has ended past the one the GS thread is on (the vsyncs queued
    // behind it; called on the GS thread). The native renderer's 60 path skips a field's present while it is above 0,
    // as the knob-off present skips fields behind WaitPresentSlot (h1 decision B).
    virtual void SetFrameRateBehindProbe(std::function<uint64_t()> /*probe*/) {}
};
