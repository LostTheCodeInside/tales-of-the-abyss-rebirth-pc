#pragma once
// The arithmetic of CRI_ADX_Driver's mixer (cri_adxi, CRI's IOP audio driver in Tales of the Abyss; docs/findings/
// 013-sound-adx.md), shared by the IOP layer's checks of the driver (PS2X_IOP_CRI_VERIFY) and the native path that
// replaces the driver (src/cri_audio, TOA_CRI_AUDIO=native). Everything here gives the driver's results bit for bit.
#include <cstddef>
#include <cstdint>

namespace ps2x::iop::cri
{
    inline constexpr size_t kPassSamples = 256u; // one mixer pass (0x540a4) per output channel
    inline constexpr int kMaxVolume = 255;       // a voice's volume V and a slot's scale, 0..255 (the pass shifts by 8)

    // A voice's volume V from the EE's table entry (the table at EE 0x0052D590 maps 0.1 dB of attenuation to 0..256):
    // the driver clamps it to 0..255 (0x53998).
    int voiceVolume(int tableValue);

    // The scale of one output channel (0 left, 1 right) of a voice channel's mixer slot (0x537e4, then the clamp of
    // 0x56274): V times the pan and balance tables' entries (pan and balance -15..15) over 255 * 255, rounded half up.
    int slotScale(int volume, int pan, int balance, int outputChannel);

    // The driver's sample-rate converter between a voice channel's mirror and its mixer ring (set up by 0x5a650,
    // run before every mixer pass by 0x56f4c): the same output stream as the driver for 1:1 (0x5b2cc), 1:2 (0x5b3bc:
    // the midpoint, then the sample; the stream starts with one 0) and any other upsampling ratio (0x5bca8: linear,
    // a Q15 phase stepping by (in << 15) / out after both rates are halved to 0x8000 or less). Ratios 1:3, 1:4, 2:3
    // and downsampling have their own driver routines, not mapped: they run as the general upsampler (mapped() false).
    class RateConverter
    {
    public:
        void configure(uint32_t inputRate, uint32_t outputRate = 48000u);
        bool mapped() const { return m_mapped; }
        uint32_t inputRate() const { return m_inputRate; }
        // Up to <room> samples out of <input> (count samples); <consumed> says how many inputs it took.
        size_t run(const int16_t *input, size_t count, int16_t *out, size_t room, size_t &consumed);

    private:
        enum class Kind { Copy, Double, Linear } m_kind = Kind::Copy;
        uint32_t m_inputRate = 48000u;
        bool m_mapped = true;
        int32_t m_step = 0, m_phase = 0, m_previous = 0, m_held = 0;
        bool m_holding = false;
    };

    // TOA_CRI_AUDIO=native has the mix on the SPU2 itself: the driver's mixer passes (MixerExec 0x55ddc) are then
    // skipped by a native routine (cri_adx_mixer.cpp), as nobody hears their output. IOP RAM is not changed, so a
    // state saved meanwhile loads on CRI's own path as well.
    void setDriverIdle(bool idle) noexcept;

    // PS2X_CRI_REALTIME (src/cri_audio): the SPU2's gain from core 0's ADMA input (the CRI mix) to the output on the dry
    // path, per side (1.0 = unity; negative = an inverted phase), from the native engine's last render (admaGainKnown:
    // false until the first render); and whether the game also routes that input into reverb (that part is not on the
    // real-time path).
    float admaOutputGain(uint32_t side) noexcept;
    bool admaGainKnown() noexcept;
    bool admaReverbRouted() noexcept;
    // A cutscene skip runs (src/cutscene_skip.cpp): the native sound engine steps its voices without their samples.
    void setQuietMix(bool on) noexcept;
    // audio-a: ADMA transfers the IOP started on a core since boot (nonZero: those whose data was not all zero). With the
    // native CRI mix as core 0's input these transfers are not heard; non-zero ones on core 0 would be another sound.
    uint64_t admaTransfers(uint32_t core, bool nonZero) noexcept;
    uint64_t admaDistinctCore0() noexcept; // distinct contents among core 0's non-zero transfers (4096 at most)
    [[nodiscard]] bool driverIdle() noexcept;

    // One output channel of a pass: the sum of each input's samples times its scale, shifted right by 8 (arithmetic,
    // per term; a scale of 255 adds the samples as they are), saturated to -0x7fff..0x7fff; no input gives silence.
    // inputs[i] holds kPassSamples samples.
    void mixChannel(const int16_t *const *inputs, const int *scales, size_t count, int16_t *out);
}
