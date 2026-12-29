#include "endroll_text.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

void sub_002B0600_0x2b0600(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // the staff roll's step, once per picture

// The staff roll's step copies every line of its text (toaend_us.txt / toaend_jp.txt) to a buffer in the roll's object, up to
// the line end and without a look at the end of the text or of the buffer. The discs' own text ends with line ends. A text
// whose last line has none (an edited disc) made it copy the zeros behind the text over the rest of the object: the text's
// place, the step counters and the function tables of the two black bars. No names were shown then, and at the end of the
// movie the game jumped to 0.
//
// The cure: before the first step the text gets the line end it lacks, and a line longer than the buffer is cut there.
namespace toa::endroll_text
{
namespace
{
    constexpr uint32_t kStep = TOA_A(0x2B0600u); // 0x2B0600(roll)
#ifdef TOA_REGION_JP
    constexpr uint32_t kSteps = 0x10B4u, kTextSize = 0x10E0u, kText = 0x10E4u; // 16 lines at a time instead of 32
#else
    constexpr uint32_t kSteps = 0x1C54u, kTextSize = 0x1C80u, kText = 0x1C84u;
#endif
    constexpr uint32_t kLineMax = 515u; // the buffer has 516 bytes, one of them for the 0

    uint32_t word(const uint8_t *rdram, uint32_t at)
    {
        uint32_t value;
        std::memcpy(&value, rdram + at, 4u);
        return value;
    }

    void endLines(uint8_t *text, uint32_t size)
    {
        uint32_t line = 0u, at = 0u;
        bool changed = false;
        for (; at < size - 2u && text[at] != 0u; ++at)
        {
            if (text[at] != '\n' && at - line >= kLineMax)
            {
                text[at] = '\n';
                changed = true;
            }
            if (text[at] == '\n')
                line = at + 1u;
        }
        if (at != line || text[at] != 0u)
        {
            text[at] = '\n';
            changed = true;
        }
        if (changed)
        {
            std::fprintf(stderr, "[endroll] the staff roll's text lacked a line end\n");
            text[at + 1u] = 0u;
        }
    }

    void step(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t roll = GPR_U32(ctx, 4) & 0x1FFFFFFFu;
        if (roll < PS2_RAM_SIZE - kText - 4u && word(rdram, roll + kSteps) == 0u)
        {
            const uint32_t text = word(rdram, roll + kText) & 0x1FFFFFFFu, size = word(rdram, roll + kTextSize);
            if (text != 0u && text < PS2_RAM_SIZE && size > 2u && size <= PS2_RAM_SIZE - text)
                endLines(rdram + text, size);
        }
        sub_002B0600_0x2b0600(rdram, ctx, runtime);
    }
}

void install(PS2Runtime &runtime)
{
    if (!runtime.replaceFunction(kStep, &step))
        std::fprintf(stderr, "[endroll] could not bind 0x%x: a staff roll text without a last line end stops the game\n", kStep);
}
}
