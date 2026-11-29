// CRI_ADX_Driver's mixer arithmetic (ps2x/iop/cri_mixer.h). Offsets are from the driver's base (0x51000 here).
#include "ps2x/iop/cri_mixer.h"

#include <algorithm>
#include <atomic>

namespace ps2x::iop::cri
{
    namespace
    {
        // The driver's tables at +0xD310 (pan) and +0xD38C (balance), 31 words each, indexed by value + 15.
        constexpr int kPan[31] = {255, 254, 253, 251, 249, 246, 242, 238, 232, 227, 220, 213, 206, 198, 189, 180,
                                  170, 160, 149, 138, 127, 115, 103, 91,  78,  65,  53,  39,  26,  13,  0};
        constexpr int kBalance[31] = {255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
                                      238, 221, 204, 187, 170, 153, 136, 119, 102, 85,  68,  51,  34,  17,  0};

        int clamp15(int value) { return std::clamp(value, -15, 15); }
    }

    namespace
    {
        std::atomic<bool> g_driverIdle{false};
    }

    void setDriverIdle(bool idle) noexcept { g_driverIdle.store(idle, std::memory_order_release); }
    bool driverIdle() noexcept { return g_driverIdle.load(std::memory_order_acquire); }

    int voiceVolume(int tableValue) { return std::clamp(tableValue, 0, kMaxVolume); }

    int slotScale(int volume, int pan, int balance, int outputChannel)
    {
        // 0x537e4: left takes the tables at pan + 15 and balance + 15, right at 15 - pan and 15 - balance. The driver
        // divides V * pan * balance * 10 by 65025 (a multiply by 0x81018203, high word, >> 15: exact for these
        // values), then rounds the one decimal half up.
        const int p = clamp15(pan), b = clamp15(balance);
        const int panEntry = outputChannel == 0 ? kPan[p + 15] : kPan[15 - p];
        const int balanceEntry = outputChannel == 0 ? kBalance[b + 15] : kBalance[15 - b];
        const uint32_t product = static_cast<uint32_t>(volume * panEntry * balanceEntry * 10);
        const int tenths = static_cast<int>(product / 65025u);
        const int scale = tenths / 10 + (tenths % 10 >= 5 ? 1 : 0);
        return std::clamp(scale, 0, kMaxVolume); // 0x56274
    }

    void RateConverter::configure(uint32_t inputRate, uint32_t outputRate)
    {
        m_inputRate = inputRate;
        m_previous = m_phase = m_held = 0;
        m_holding = false;
        m_mapped = true;
        if (inputRate == 0u || outputRate == 0u || inputRate == outputRate)
        {
            m_kind = Kind::Copy;
            return;
        }
        if (outputRate == 2u * inputRate)
        {
            m_kind = Kind::Double; // 0x5a6ac: the first call gives the held 0 first
            m_holding = true;
            return;
        }
        m_kind = Kind::Linear;
        m_mapped = inputRate < outputRate && outputRate != 3u * inputRate && outputRate != 4u * inputRate &&
                   2u * outputRate != 3u * inputRate;
        // 0x5a8a8: halve both until neither is above 0x8000, then the Q15 step.
        uint32_t in = inputRate, out = outputRate;
        while (in > 0x8000u || out > 0x8000u)
        {
            in >>= 1u;
            out >>= 1u;
        }
        m_step = out != 0u ? static_cast<int32_t>((in << 15u) / out) : 0;
    }

    size_t RateConverter::run(const int16_t *input, size_t count, int16_t *out, size_t room, size_t &consumed)
    {
        size_t made = 0, used = 0;
        switch (m_kind)
        {
        case Kind::Copy:
            made = used = std::min(count, room);
            std::copy(input, input + made, out);
            break;
        case Kind::Double: // 0x5b3bc: (previous + x) >> 1, then x
            while (made < room)
            {
                if (m_holding)
                {
                    out[made++] = static_cast<int16_t>(m_held);
                    m_holding = false;
                    continue;
                }
                if (used == count)
                    break;
                const int32_t x = input[used++];
                out[made++] = static_cast<int16_t>((m_previous + x) >> 1);
                m_previous = m_held = x;
                m_holding = true;
            }
            break;
        case Kind::Linear: // 0x5bca8: previous + ((x - previous) * phase >> 15); x is taken once the phase wraps
            while (made < room && used < count)
            {
                const int32_t x = input[used];
                out[made++] = static_cast<int16_t>((((x - m_previous) * m_phase) >> 15) + m_previous);
                m_phase += m_step;
                if (m_phase > 0x7FFF)
                {
                    m_phase -= 0x8000;
                    m_previous = x;
                    ++used;
                }
            }
            break;
        }
        consumed = used;
        return made;
    }

    void mixChannel(const int16_t *const *inputs, const int *scales, size_t count, int16_t *out)
    {
        // 0x540a4: the first input sets the 32-bit mix buffer, every further one adds: sample * scale >> 8 (0x549e0,
        // 0x555f8; the paths for 0x80 and 0x40 shift instead, the same values), except that a scale of 255 takes the
        // sample as it is (0x54390) and 0 adds nothing; then each sum is saturated (0x55a5c, bounds 0x7fff, -0x7fff).
        int32_t mix[kPassSamples] = {};
        for (size_t i = 0; i < count; ++i)
        {
            const int scale = scales[i];
            if (scale == 0)
                continue;
            for (size_t k = 0; k < kPassSamples; ++k)
                mix[k] += scale == kMaxVolume ? int32_t(inputs[i][k]) : (int32_t(inputs[i][k]) * scale) >> 8;
        }
        for (size_t k = 0; k < kPassSamples; ++k)
            out[k] = static_cast<int16_t>(std::clamp(mix[k], -0x7FFF, 0x7FFF));
    }
}
