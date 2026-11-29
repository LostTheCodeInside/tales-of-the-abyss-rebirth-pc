#include "se_bank_ready.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

void sub_002D07A0_0x2d07a0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

// Finding 022 (no Albiore take-off or landing sound). The game's sound thread (sub_002CFF40) loads a sound bank into
// a slot in steps, one per vblank: 1-12 send the bank's sequences, HD and BD to the IOP and SPU2 RAM, 12 = ready.
// Registering a bank (sub_002D08B0) into a slot that is ready (status 12) only stores the new bank at +0xC; the slot
// stays at 12 until the thread's next step sees the pointer and unloads it (13-16), then loads the new bank (1-12).
// The test sub_002D07A0(id) only looks at the status. The world map's loader (sub_00217380 -> sub_00118680) registers
// MAP_FIELD00.SE2 into slot 3 while it still holds the previous map's bank at 12, does some setup, then waits with
// that test (sub_001185B0) and frees the file buffer (sub_0032BD80) when it says ready. On the console the work
// between the two spans a vblank, so the test sees the slot in its unload. In the port it does not (CD reads end at
// once, finding 009): the test sees the old 12, the buffer is freed and reused, and the upload that follows reads
// other data - the HD arrives as zeros and the BD is never written, so every world map effect plays nothing.
//
// The replacement answers "ready" only when the slot is at 12 and has no bank waiting (+0xC = 0, cleared by the
// thread once the IOP has the bank), which is what the test means. The EE scheduler runs guest threads on one host
// thread, so reading the slot here needs no semaphore.
namespace toa::se_bank_ready
{
namespace
{
    constexpr uint32_t kEntry = 0x2D07A0u;   // ready(a0 = slot id 1-7): 1 when the slot's bank is loaded
    constexpr uint32_t kSlots = 0x608320u;   // 7 sound slots of 0x24 bytes: status in the low 5 bits, bank at +0xC
    constexpr uint32_t kSlotCount = 7u;
    constexpr uint32_t kSlotSize = 0x24u;
    constexpr uint32_t kSlotReady = 12u;
    constexpr uint32_t kMaxCalls = 1200u;    // the loaders ask once a field: 20 s of a pending bank = stuck elsewhere

    bool g_enabled = true;
    uint32_t g_pendingSlot = kSlotCount;
    uint32_t g_pendingBank = 0u;
    uint32_t g_pendingCalls = 0u;
    uint32_t g_logged = 0u;

    void handler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t id = GPR_U32(ctx, 4) & 0xFFu;
        if (!g_enabled || ctx->pc != kEntry || id == 0u || id > kSlotCount) // off, a resume inside, or no slot
        {
            sub_002D07A0_0x2d07a0(rdram, ctx, runtime);
            return;
        }
        const uint32_t slot = kSlots + (id - 1u) * kSlotSize;
        const uint32_t status = READ8(slot) & 0x1Fu;
        const uint32_t bank = READ32(ADD32(slot, 0xCu));
        bool ready = status == kSlotReady && bank == 0u;
        if (status == kSlotReady && bank != 0u)
        {
            if (g_pendingSlot != id - 1u || g_pendingBank != bank)
            {
                g_pendingSlot = id - 1u;
                g_pendingBank = bank;
                g_pendingCalls = 0u;
                if (g_logged < 16u)
                {
                    ++g_logged;
                    std::fprintf(stderr, "[se-ready] sound slot %u is ready with the bank at 0x%08x still to load: "
                                         "not ready yet\n", id, bank);
                }
            }
            if (++g_pendingCalls > kMaxCalls)
            {
                ready = true; // the game's own answer: never hold a loader for ever
                if (g_pendingCalls == kMaxCalls + 1u)
                    std::fprintf(stderr, "[se-ready] sound slot %u: the bank at 0x%08x stayed pending for %u calls, "
                                         "answering ready\n", id, bank, kMaxCalls);
            }
        }
        SET_GPR_U64(ctx, 2, ready ? 1u : 0u);
        ctx->pc = GPR_U32(ctx, 31);
    }
}

void install(PS2Runtime &runtime)
{
    const char *value = std::getenv("TOA_SE_BANK_READY");
    g_enabled = !(value && std::strcmp(value, "0") == 0);
    if (!g_enabled)
        std::fprintf(stderr, "[se-ready] off (TOA_SE_BANK_READY=0)\n");
    if (!runtime.replaceFunction(kEntry, &handler))
        std::fprintf(stderr, "[se-ready] could not bind 0x%x: the world map's sound bank may load from freed memory "
                             "(finding 022)\n", kEntry);
}
}
