// Finding 020 (the black screen after a battle). The battle loader (BTL overlay 0x68DA60) decompresses each enemy
// file into one shared buffer and registers the enemy's SE bank straight from that buffer (sub_00118530 ->
// sub_002D08B0), without waiting for the upload: the sound thread sends the bank in three transfer jobs, one step per
// vblank. Then it starts the next enemy file's CD read and, when that is done, decompresses it over the same buffer.
// On the console the read takes long enough for the three jobs. In the port a read ends at once, so the next file
// lands on the bank two fields later: the third job is built from a header that now holds other data (size
// 0xBABD2FBD), its upload runs through all of SPU2 RAM (the sound breaks), never ends, and the next bank load (the
// field's, after the battle) waits behind it for ever.
//
// The guard gives the game what the console's drive gave it: before sub_00335100 writes a buffer, it waits (the
// game's own vblank wait sub_0032BCE0, one field at a time) until no sound slot still holds a bank inside the range
// it will write. Everything the wait needs is kept in the guest (a frame on the guest stack, ra = the entry as the
// marker), so a state saved during the wait loads and goes on.
//
// That guard only sees the decompressor. The next writer of the buffer need not be one: after the last enemy file of
// formation 32 (the boss fight of 2026-11-10: enemies 0x10D and 0x113, the bank at buffer + 0x8C660) the battle goes on
// to a plain CD read whose data lands on the bank two fields after its registration (CRI's read server sub_001F8BE0 ->
// sceCdRead; job size 0x71EF67D1). So the registration itself is guarded too: the battle loader's call of
// sub_00118530 returns only once the slot is ready, as the field's loader does after its own registrations
// (sub_001185B0: sub_002D07A0 and the same vblank wait). Then nothing the battle does next can reach a bank that is
// still uploading. The in-battle loader (0x68F5A0) registers from a file buffer it keeps, and is left alone.
#include "se_bank_guard.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

void sub_00335100_0x335100(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_00118530_0x118530(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

namespace toa::se_bank_guard
{
namespace
{
    constexpr uint32_t kEntry = 0x335100u;     // decompress(a0 = output, a1 = packed file: type, packed size, size)
    constexpr uint32_t kVblankWait = 0x32BCE0u; // returns at the next vblank (uses a0, a1, v1)
    constexpr uint32_t kSlots = 0x608320u;      // 7 sound slots of 0x24 bytes: status in the low 5 bits, bank at +0xC
    constexpr uint32_t kSlotCount = 7u;
    constexpr uint32_t kSlotSize = 0x24u;
    constexpr uint32_t kFrame = 0x30u;          // ra, a0-a3 (64 bits each), the fields waited so far
    constexpr uint32_t kMaxFields = 600u;       // 10 s: an upload that takes longer is stuck for another reason
    constexpr uint32_t kRamSize = 0x02000000u;
    constexpr uint32_t kBankMagic = 0x32455369u; // "iSE2"
    constexpr uint32_t kRegister = 0x118530u;        // register(a0 = slot or 0, a1 = bank): the slot's number
    constexpr uint32_t kLoaderReturn = 0x68DED8u;    // the battle loader's (BTL 0x68DA60) call of it returns here
    constexpr uint32_t kOverlayId = 0x64B884u;       // 1 while the BTL overlay is loaded (warp-test's OVERLAY_ID)
    constexpr uint32_t kRegisterFrame = 0x20u;       // ra, v0 (64 bits each), slot, fields waited, bank
    constexpr uint32_t kSlotReady = 12u;

    bool g_enabled = true; // TOA_SE_BANK_GUARD=0: no new wait (a wait a loaded state is in still ends properly)

    uint32_t physical(uint32_t address) { return address & 0x1FFFFFFFu; }

    uint32_t read32(const uint8_t *rdram, uint32_t address)
    {
        const uint32_t phys = physical(address);
        uint32_t value = 0u;
        if (phys <= kRamSize - 4u)
            std::memcpy(&value, rdram + phys, sizeof(value));
        return value;
    }

    // The slot whose bank (still to be read by the sound thread: its pointer is cleared once the upload is done)
    // overlaps [first, first + size); kSlotCount when there is none.
    uint32_t pendingBank(const uint8_t *rdram, uint32_t first, uint32_t size, uint32_t &bank)
    {
        const uint64_t begin = physical(first);
        const uint64_t end = begin + size;
        for (uint32_t slot = 0u; slot < kSlotCount; ++slot)
        {
            const uint32_t object = read32(rdram, kSlots + slot * kSlotSize + 0xCu);
            if (object == 0u)
                continue;
            const uint64_t objectBegin = physical(object);
            // The bank's size from its header while that is intact; its header alone otherwise.
            uint64_t objectSize = 0x40u;
            if (read32(rdram, object) == kBankMagic)
            {
                const uint32_t stated = read32(rdram, object + 4u);
                if (stated >= 0x40u && stated <= kRamSize)
                    objectSize = stated;
            }
            if (objectBegin < end && begin < objectBegin + objectSize)
            {
                bank = object;
                return slot;
            }
        }
        return kSlotCount;
    }

    void handler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc != kEntry) [[unlikely]] // a resume inside the function
        {
            sub_00335100_0x335100(rdram, ctx, runtime);
            return;
        }
        uint32_t waited = 0u;
        if (GPR_U32(ctx, 31) == kEntry) // back from a vblank wait: take the call's registers from the frame
        {
            const uint32_t sp = GPR_U32(ctx, 29);
            SET_GPR_U64(ctx, 31, READ64(ADD32(sp, 0x00u)));
            SET_GPR_U64(ctx, 4, READ64(ADD32(sp, 0x08u)));
            SET_GPR_U64(ctx, 5, READ64(ADD32(sp, 0x10u)));
            SET_GPR_U64(ctx, 6, READ64(ADD32(sp, 0x18u)));
            SET_GPR_U64(ctx, 7, READ64(ADD32(sp, 0x20u)));
            waited = READ32(ADD32(sp, 0x28u));
            SET_GPR_U32(ctx, 29, ADD32(sp, kFrame));
        }
        const uint32_t output = GPR_U32(ctx, 4);
        const uint32_t packed = GPR_U32(ctx, 5);
        // The packed file's header: type (0 stored, 1 and 3 compressed), packed size, size (unaligned).
        uint32_t size = static_cast<uint32_t>(READ8(ADD32(packed, 5u))) | (static_cast<uint32_t>(READ8(ADD32(packed, 6u))) << 8) |
                        (static_cast<uint32_t>(READ8(ADD32(packed, 7u))) << 16) | (static_cast<uint32_t>(READ8(ADD32(packed, 8u))) << 24);
        if (size == 0u || size > kRamSize)
            size = kRamSize; // not a size: every bank above the output counts
        uint32_t bank = 0u;
        const uint32_t slot = pendingBank(rdram, output, size, bank);
        static uint32_t logged = 0u;
        if (g_enabled && slot != kSlotCount && waited < kMaxFields)
        {
            if (waited == 0u && logged < 8u)
            {
                ++logged;
                std::fprintf(stderr, "[se-guard] decompress into 0x%08x (0x%x bytes) waits: sound slot %u is still uploading the bank at "
                                     "0x%08x (status %u)\n", output, size, slot, bank, READ8(kSlots + slot * kSlotSize) & 0x1Fu);
            }
            const uint32_t sp = ADD32(GPR_U32(ctx, 29), 0u - kFrame);
            WRITE64(ADD32(sp, 0x00u), GPR_U64(ctx, 31));
            WRITE64(ADD32(sp, 0x08u), GPR_U64(ctx, 4));
            WRITE64(ADD32(sp, 0x10u), GPR_U64(ctx, 5));
            WRITE64(ADD32(sp, 0x18u), GPR_U64(ctx, 6));
            WRITE64(ADD32(sp, 0x20u), GPR_U64(ctx, 7));
            WRITE32(ADD32(sp, 0x28u), waited + 1u);
            SET_GPR_U32(ctx, 29, sp);
            SET_GPR_U32(ctx, 31, kEntry);
            // A jump, as the game's tail calls: the host stack unwinds and the wait runs from the dispatcher; its
            // "jr ra" comes back to this handler.
            (void)runtime->dispatchGuestBranch(rdram, ctx, kVblankWait, kEntry, 0u, PS2Runtime::GuestBranchKind::DirectJump, "J");
            return;
        }
        if (g_enabled && slot != kSlotCount)
        {
            std::fprintf(stderr, "[se-guard] gave up after %u fields: sound slot %u still holds the bank at 0x%08x; decompressing into "
                                 "0x%08x over it\n", waited, slot, bank, output);
        }
        else if (waited != 0u && logged <= 8u)
        {
            std::fprintf(stderr, "[se-guard] decompress into 0x%08x goes on after %u field(s)\n", output, waited);
        }
        ctx->pc = kEntry;
        sub_00335100_0x335100(rdram, ctx, runtime);
    }
}

namespace
{
    // The slot that holds this bank; kSlotCount when none does (the sound is off, or the upload is over).
    uint32_t slotOfBank(const uint8_t *rdram, uint32_t bank)
    {
        for (uint32_t slot = 0u; slot < kSlotCount; ++slot)
        {
            if (bank != 0u && read32(rdram, kSlots + slot * kSlotSize + 0xCu) == bank)
                return slot;
        }
        return kSlotCount;
    }

    void registerHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc != kRegister) [[unlikely]] // a resume inside the function
        {
            sub_00118530_0x118530(rdram, ctx, runtime);
            return;
        }
        if (GPR_U32(ctx, 31) != kRegister) // a call
        {
            if (!g_enabled || GPR_U32(ctx, 31) != kLoaderReturn || read32(rdram, kOverlayId) != 1u)
            {
                sub_00118530_0x118530(rdram, ctx, runtime);
                return;
            }
            // The game's function runs with its return at this entry: the frame keeps the caller's.
            const uint32_t sp = ADD32(GPR_U32(ctx, 29), 0u - kRegisterFrame);
            WRITE64(ADD32(sp, 0x00u), GPR_U64(ctx, 31));
            WRITE64(ADD32(sp, 0x08u), 0u);
            WRITE32(ADD32(sp, 0x10u), kSlotCount);
            WRITE32(ADD32(sp, 0x14u), 0u);
            WRITE32(ADD32(sp, 0x18u), GPR_U32(ctx, 5));
            SET_GPR_U32(ctx, 29, sp);
            SET_GPR_U32(ctx, 31, kRegister);
            sub_00118530_0x118530(rdram, ctx, runtime);
            if (ctx->pc != kRegister || GPR_U32(ctx, 31) != kRegister)
                return; // it gave the processor away inside: its return comes here through the dispatcher
        }
        // Back from the registration (fields waited 0: v0 is its result) or from a vblank wait.
        const uint32_t sp = GPR_U32(ctx, 29);
        const uint32_t waited = READ32(ADD32(sp, 0x14u));
        const uint32_t bank = READ32(ADD32(sp, 0x18u));
        if (waited == 0u)
        {
            WRITE64(ADD32(sp, 0x08u), GPR_U64(ctx, 2));
            WRITE32(ADD32(sp, 0x10u), slotOfBank(rdram, bank));
        }
        const uint32_t slot = READ32(ADD32(sp, 0x10u));
        const uint32_t status = slot < kSlotCount ? (READ8(kSlots + slot * kSlotSize) & 0x1Fu) : kSlotReady;
        // A slot still at 12 with a bank waiting at +0xC is the old bank's 12 (the thread has not started the new
        // upload yet, finding 022): it is not ready either.
        const bool uploading = status != 0u && (status != kSlotReady ||
                                                (slot < kSlotCount && READ32(kSlots + slot * kSlotSize + 0xCu) != 0u));
        static uint32_t logged = 0u;
        if (g_enabled && uploading && waited < kMaxFields)
        {
            if (waited == 0u && logged < 16u)
            {
                ++logged;
                std::fprintf(stderr, "[se-guard] battle loader waits for sound slot %u: the bank at 0x%08x uploads from the "
                                     "shared buffer\n", slot, bank);
            }
            WRITE32(ADD32(sp, 0x14u), waited + 1u);
            SET_GPR_U32(ctx, 31, kRegister);
            (void)runtime->dispatchGuestBranch(rdram, ctx, kVblankWait, kRegister, 0u, PS2Runtime::GuestBranchKind::DirectJump,
                                               "J");
            return;
        }
        if (g_enabled && uploading)
            std::fprintf(stderr, "[se-guard] gave up after %u fields: sound slot %u (status %u) still uploads the bank at "
                                 "0x%08x\n", waited, slot, status, bank);
        else if (waited != 0u && logged <= 16u)
            std::fprintf(stderr, "[se-guard] battle loader goes on after %u field(s): sound slot %u is ready\n", waited,
                         slot);
        SET_GPR_U64(ctx, 2, READ64(ADD32(sp, 0x08u)));
        SET_GPR_U64(ctx, 31, READ64(ADD32(sp, 0x00u)));
        SET_GPR_U32(ctx, 29, ADD32(sp, kRegisterFrame));
        ctx->pc = GPR_U32(ctx, 31);
    }
}

void install(PS2Runtime &runtime)
{
    const char *value = std::getenv("TOA_SE_BANK_GUARD");
    g_enabled = !(value && std::strcmp(value, "0") == 0);
    if (!g_enabled)
        std::fprintf(stderr, "[se-guard] off (TOA_SE_BANK_GUARD=0)\n");
    // Bound in both cases: a state saved during a wait returns to the entry with the call's registers in the frame.
    if (!runtime.replaceFunction(kEntry, &handler))
        std::fprintf(stderr, "[se-guard] could not bind 0x%x: sound banks are not guarded (finding 020)\n", kEntry);
    if (!runtime.replaceFunction(kRegister, &registerHandler))
        std::fprintf(stderr, "[se-guard] could not bind 0x%x: the battle loader does not wait for its sound banks "
                             "(finding 020)\n", kRegister);
}
}
