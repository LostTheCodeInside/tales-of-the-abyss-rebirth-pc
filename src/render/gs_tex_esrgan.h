#pragma once
// PS2X_NATIVE_TEX_UPSCALE=esrgan: textures scaled 4x by a small neural network, Real-ESRGAN's SRVGGNetCompact with the realesr-animevideov3 weights (BSD-3, licenses/). The weights
// are the port's own blob (models/realesr-animevideov3.toaesr: "TOAESRG1", a float count, float32 in network order), checked
// against a pinned SHA-256 when they are loaded.
//
// The network runs as Vulkan compute (gs_esrgan.hlsl) on a Vulkan device of its own, made by the texture upscaler's worker
// thread the first time it needs it: the worker waits for its own fence, never for the renderer's queue, so no frame waits
// for it. Everything else in this mode is scaled as xbrz2.
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace toa::render
{
    // The blob's SHA-256 and size (models/realesr-animevideov3.toaesr).
    extern const char *const kEsrganWeightsSha256;
    constexpr uint32_t kEsrganFloats = 621424u;
    constexpr uint32_t kEsrganMaxSide = 512u; // the largest texture side the network takes (larger than a run: in tiles)
    constexpr uint32_t kEsrganTile = 128u;    // the largest run (one tile with its halo): bounds GPU memory and one wait
    constexpr uint32_t kEsrganHalo = 18u;     // 18 3x3 convolutions: an output texel depends on the input 18 texels around it
    constexpr uint32_t kEsrganBand = 16u;     // the paced runner's slice: one convolution over at most this many rows

    // The paced runner (esrall-af-1202): with a pace, a run goes as slices (one convolution over at most kEsrganBand rows,
    // each its own submit and fence wait) instead of one submit, so the game's frames never wait behind a long one.
    // `slice(ms)` is called before each slice with its estimated GPU ms and returns once it may run (false: stop; the
    // picture is not scaled, the network stays usable); `spent(ms)` after it with the measured ms (submit to fence: an
    // upper bound of its GPU time).
    struct EsrganPace
    {
        std::function<bool(double)> slice;
        std::function<void(double)> spent;
    };

    // A run of a texture that repeats (the world map's ground, gs_tex_world.h). Bit 0 / 1 of `wrap`: it repeats in U / V, the
    // network then sees kEsrganHalo texels of its other side there instead of nothing, so the copy repeats without a seam. A
    // texture with one alpha everywhere keeps that alpha (no second pass). In tiles of kEsrganBorderTile, so a side of 128 is
    // one run with its border.
    constexpr uint32_t kEsrganBorderTile = kEsrganTile + 2u * kEsrganHalo;
    struct EsrganBorder
    {
        uint8_t wrap = 0;
    };

    class EsrganNet
    {
    public:
        // Reads and checks the weights at `path`, makes the Vulkan device and uploads them. False with `why`: the mode
        // scales as xbrz2 instead (one log line, by the caller).
        // `tile`: the largest run its buffers hold (kEsrganBorderTile when scale4x is called with a border; without the memory for
        // that, kEsrganTile, and such a texture goes in more runs).
        // openDevice(): the network's Vulkan device, made once and kept until the process ends (a full or empty texture cache, a renderer made
        // again and a failed run do not make another; vk/vk_queue_request.h says why). The renderer calls it before it makes its own device.
        // `wanted` false (AI textures off at the start; they cannot be switched on in play): no device, and none later in this run.
        static void openDevice(bool wanted);
        static std::unique_ptr<EsrganNet> create(const std::string &path, std::string &why, uint32_t tile = kEsrganTile);
        ~EsrganNet();
        EsrganNet(const EsrganNet &) = delete;
        EsrganNet &operator=(const EsrganNet &) = delete;

        // `width` x `height` RGBA8 texels (R in the low byte, the GS's alpha: 0x80 = opaque) to 4 width x 4 height. Colour:
        // transparent texels first take the mean colour of their opaque neighbours (four rounds), so no dark rim comes in
        // from them; alpha goes through the network as a grey picture of its own. False: not scaled. A texture with a side
        // over the tile runs in tiles of at most kEsrganTile with kEsrganHalo texels of real neighbours on each inner side,
        // of which only the middle is kept: every texel sees what it sees in one run (zero padding only at the texture's
        // own border), so the result equals one run. `between` (may be empty) runs after each tile's pass (the caller's
        // chance to serve something more urgent on this thread).
        bool scale4x(const uint32_t *texels, uint32_t width, uint32_t height, std::vector<uint32_t> &out,
                     const std::function<void()> &between = {}, const EsrganPace *pace = nullptr, const EsrganBorder *border = nullptr);
        // The last scale4x stopped because its pace said so (not a failure).
        bool paceStopped() const;
        const std::string &device() const;

        struct Impl;

    private:
        explicit EsrganNet(std::unique_ptr<Impl> impl);
        std::unique_ptr<Impl> m_impl;
    };

    // Exposed for the unit check: the colour fill and the float pass of one picture (planar RGB in 0..1, 3 x height x width)
    // through the network.
    void esrganFill(const uint32_t *texels, uint32_t width, uint32_t height, std::vector<float> &rgb);
}
