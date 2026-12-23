#include "l2_switch.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_save_state.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern const uint32_t g_ps2RecompiledFunctionTableBase_btl;
extern const uint32_t g_ps2RecompiledFunctionTableEnd_btl;
extern PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable_btl[];

// With the key item Moon Selector the game lets the player change the controlled character from the battle menu
// (0x682350, Start): BTL 0x67C7F0(leader) moves the leader and the members on AI up by one place in the party order
// (B+0x2292) and hands the player's control to the new first member. This file calls the same routine from a
// shortcut: L2 held + D-pad right = next, left = previous (the routine once less than a full round). The item stays the condition; camera and HUD follow by
// themselves, as after the menu.
//
// Hook: the normal battle frame 0x64D7B0, at its entry, so the order changes outside the actors' updates, as with the
// menu. It is not done in a state where the game would not open that menu or would not take the switch there
// (refused()). The menu itself also gives control to a member who is down; the shortcut passes over them.
//
// L2 is free run in the default button setup, and free run (0x663EA0) reads the D-pad's held bits before the left
// stick. So with free run on L2 (role word B+0x22BE) a left / right press made while L2 is already held is hidden from
// the battle until it is released; the left stick, up / down, and a left / right held since before L2 still steer free
// run. With free run on another button nothing is hidden, and L2 keeps its own role from that setup.
//
// The routine and the menu's two follow-up calls have no calls of their own, but their loops hold scheduler
// checkpoints: a cut-off call is entered again at its resume address until it returns. The menu's sound (0x6AD320)
// has calls: it runs as a tail jump with the frame's own address as return address and a0 / ra in a small guest stack
// frame, so nothing of it is host state and a save state in between loads correctly.
namespace toa::l2_switch
{
namespace
{
    constexpr uint32_t kBattlePtr = TOA_A(0x5D86E0u), kGamePtr = TOA_A(0x5D7808u), kPadPtr = TOA_A(0x5D8078u);
    constexpr uint32_t kItem = 0x619u;                                   // g_Game: number of Moon Selectors
    constexpr uint32_t kCtl = 0x249u, kAlive = 0x24Bu;                   // actor: mode / number / controller; > 2 = standing
#ifdef TOA_REGION_JP
    constexpr uint32_t kCount = 0x2288u, kOrder = 0x228Au;               // battle: party size, party order
    constexpr uint32_t kActors = 0x99070u, kActorSize = 0x2D00u;
    constexpr uint32_t kRoleFreeRun = 0x22B6u;
    constexpr uint32_t kHud = 0xC3F5Cu;
    constexpr uint32_t kPhase = 0x2268u, kHold = 0x2270u, kStop = 0x2278u, kLock = 0x227Cu;
    constexpr uint32_t kCutIn = 0x2334u, kMystic = 0x2254u;
#else
    constexpr uint32_t kCount = 0x2290u, kOrder = 0x2292u;               // battle: party size, party order
    constexpr uint32_t kActors = 0x99070u, kActorSize = 0x2D10u;
    constexpr uint32_t kRoleFreeRun = 0x22BEu;
    constexpr uint32_t kHud = 0xC401Cu;
    constexpr uint32_t kPhase = 0x2270u, kHold = 0x2278u, kStop = 0x2280u, kLock = 0x2284u;
    constexpr uint32_t kCutIn = 0x233Cu, kMystic = 0x225Cu;
#endif
    constexpr uint32_t kHeld = 0x38u, kPressed = 0x40u, kRepeat = 0x48u; // pad table entry 0 (controller 1)
    constexpr uint32_t kLeft = 0x8000u, kRight = 0x2000u, kL2 = 0x1u;

    constexpr uint32_t kFrame = TOA_A(0x64D7B0u);
    constexpr uint32_t kRotate = TOA_A(0x67C7F0u), kRotateEnd = TOA_A(0x67CD40u);
    constexpr uint32_t kHudCopy = TOA_A(0x6716E0u), kHudCopyEnd = TOA_A(0x671750u);
    constexpr uint32_t kClearAi = TOA_A(0x65CAD0u), kClearAiEnd = TOA_A(0x65CAE0u);
    constexpr uint32_t kSfx = TOA_A(0x6AD320u);

    PS2Runtime::RecompiledFunction g_frame = nullptr, g_rotate = nullptr, g_hudCopy = nullptr, g_clearAi = nullptr;

    // The switch: wanted (the panel, any thread) and in force (EE thread). The one in force follows the wanted one only
    // at the start of a battle: the first battle frame after a field with no battle (battle pointer 0, seen by
    // fieldTick), or after a state load (sq-markers-070). A battle menu keeps the battle pointer: no change there.
    std::atomic<bool> g_want{false};
    std::atomic<bool> g_bound{false}; // the wrapper is in the battle table
    bool g_active = false;
    bool g_outside = true;   // EE thread: a field without a battle since the last battle frame
    uint32_t g_latchLoads = 0u; // state loads seen by the last battle frame (the switch's latch)

    // EE thread only
    uint32_t g_hidden = 0u; // D-pad bits taken by the shortcut and still held
    uint32_t g_loads = 0u;  // state loads seen: a loaded state starts with nothing hidden
    uint32_t g_switches = 0u;
    uint32_t g_refusedLogged = 0u;

    bool inRam(uint32_t address, uint32_t size) { return address < PS2_RAM_SIZE && size <= PS2_RAM_SIZE - address; }
    uint32_t load32(const uint8_t *rdram, uint32_t address)
    {
        uint32_t v = 0u;
        if (inRam(address, 4u))
            std::memcpy(&v, rdram + address, 4u);
        return v;
    }
    uint32_t load16(const uint8_t *rdram, uint32_t address)
    {
        uint16_t v = 0u;
        if (inRam(address, 2u))
            std::memcpy(&v, rdram + address, 2u);
        return v;
    }
    void store32(uint8_t *rdram, uint32_t address, uint32_t v)
    {
        if (inRam(address, 4u))
            std::memcpy(rdram + address, &v, 4u);
    }

    uint32_t actorAt(const uint8_t *rdram, uint32_t battle, uint32_t place)
    {
        return battle + kActors + rdram[battle + kOrder + place] * kActorSize;
    }

    // The members the routine moves: the leader (place 0), then the members on AI in party order. Members played on
    // another controller are left out, as in the routine.
    struct Ring
    {
        uint32_t actor[8];
        uint32_t size = 0u;
    };
    Ring ring(const uint8_t *rdram, uint32_t battle)
    {
        Ring r;
        const uint32_t count = rdram[battle + kCount];
        if (count < 2u || count > 8u)
            return r;
        for (uint32_t i = 0u; i < count; ++i)
        {
            const uint32_t actor = actorAt(rdram, battle, i);
            if (!inRam(actor, kActorSize))
                return Ring{};
            if (i == 0u || (rdram[actor + kCtl] & 7u) == 2u)
                r.actor[r.size++] = actor;
        }
        return r;
    }

    // Number of routine calls that bring the next / previous standing member to the front; 0 = there is none.
    uint32_t stepsTo(const uint8_t *rdram, const Ring &r, bool next)
    {
        for (uint32_t i = 1u; i < r.size; ++i)
        {
            const uint32_t step = next ? i : r.size - i;
            if (rdram[r.actor[step] + kAlive] > 2u)
                return step;
        }
        return 0u;
    }

    bool anyStanding(const uint8_t *rdram, uint32_t battle, uint32_t side)
    {
        const uint32_t count = rdram[battle + kCount + side];
        for (uint32_t i = 0u; i < count && i < 8u; ++i)
        {
            const uint32_t number = rdram[battle + kOrder + side * 8u + i] + side * 4u;
            const uint32_t actor = battle + kActors + number * kActorSize;
            if (inRam(actor, kActorSize) && rdram[actor + kAlive] > 2u)
                return true;
        }
        return false;
    }

    // Why the game would not open the battle menu now (0x64D7B0) or would not take the switch in it (0x682350).
    const char *refused(const uint8_t *rdram, uint32_t battle)
    {
        if (load32(rdram, battle + kPhase) != 2u || (load32(rdram, battle + kStop) & 1u) != 0u)
            return "the fight is not running";
        if (!anyStanding(rdram, battle, 0u) || !anyStanding(rdram, battle, 1u))
            return "the fight is over";
        if ((load32(rdram, battle + kHold) & 0x1Fu) != 0u) // pause, menu, target view, escape
            return "the battle is held";
        if (rdram[battle + 0x17FAu] != 0u || (rdram[battle + 0x17F8u] & 0x10u) == 0u)
            return "screen fade";
        if (load32(rdram, battle + kCutIn) != 0u || load32(rdram, battle + kMystic) != 0u)
            return "cut-in or mystic arte";
        return nullptr;
    }

    bool leaf(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, PS2Runtime::RecompiledFunction fn, uint32_t entry,
              uint32_t end, uint32_t a0)
    {
        SET_GPR_U32(ctx, 4, a0);
        SET_GPR_U32(ctx, 31, kFrame);
        ctx->pc = entry;
        for (uint32_t i = 0u; i < 1024u && ctx->pc >= entry && ctx->pc < end; ++i)
            fn(rdram, ctx, runtime);
        return ctx->pc == kFrame;
    }

    // true: switched
    bool switchTo(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t battle, uint32_t steps, uint32_t wanted)
    {
        for (uint32_t i = 0u; i < steps; ++i)
            if (!leaf(rdram, ctx, runtime, g_rotate, kRotate, kRotateEnd, actorAt(rdram, battle, 0u)) || GPR_U32(ctx, 2) == 0u)
                break;
        const uint32_t now = actorAt(rdram, battle, 0u);
        (void)leaf(rdram, ctx, runtime, g_hudCopy, kHudCopy, kHudCopyEnd, battle + kHud);
        if ((rdram[now + kCtl] & 7u) < 2u)
            (void)leaf(rdram, ctx, runtime, g_clearAi, kClearAi, kClearAiEnd, now);
        if (const uint32_t n = ++g_switches; n <= 8u || (n & (n - 1u)) == 0u || now != wanted)
            std::fprintf(stderr, "[l2-switch] switch %u: party member %u is in front%s\n", n,
                         static_cast<unsigned>(rdram[battle + kOrder]), now != wanted ? " (not the one wanted)" : "");
        return true;
    }

    // Reads the pad of controller 1 and hides the shortcut's bits; true when a switch was made.
    bool shortcut(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (const uint32_t loads = ps2x::savestate::loadCount(); loads != g_loads)
            g_loads = loads, g_hidden = 0u;
        const uint32_t battle = load32(rdram, kBattlePtr) & 0x1FFFFFFFu, game = load32(rdram, kGamePtr) & 0x1FFFFFFFu;
        const uint32_t pad = load32(rdram, kPadPtr) & 0x1FFFFFFFu;
        if (battle == 0u || game == 0u || pad == 0u || !inRam(battle, kHud) || !inRam(game, kItem + 1u) || !inRam(pad, 0x7Cu))
            return false;

        const uint32_t held = load32(rdram, pad + kHeld);
        g_hidden &= held; // released: back to normal
        const uint32_t pressed = load32(rdram, pad + kPressed) & (kLeft | kRight) & ~g_hidden;
        uint32_t steps = 0u, wanted = 0u;
        if (pressed != 0u && (held & kL2) != 0u)
        {
            const Ring r = ring(rdram, battle);
            const char *why = nullptr;
            // Not available at all: the press stays what it is in the game.
            if (rdram[game + kItem] == 0u)
                why = "no Moon Selector";
            else if ((load32(rdram, battle + kLock) & 0x60u) != 0u) // the fight's script locks the menu or the switch
                why = "locked in this fight";
            else if (r.size < 2u || (rdram[r.actor[0] + kCtl] >> 6) != 0u)
                why = "nobody to switch to";
            else
            {
                if ((load16(rdram, battle + kRoleFreeRun) & kL2) != 0u)
                    g_hidden |= pressed;
                why = refused(rdram, battle);
                if (!why && pressed != (kLeft | kRight) && (steps = stepsTo(rdram, r, pressed == kRight)) != 0u)
                    wanted = r.actor[steps];
            }
            if (why && g_refusedLogged < 16u)
                ++g_refusedLogged, std::fprintf(stderr, "[l2-switch] no switch: %s\n", why);
        }
        if (g_hidden != 0u)
            for (const uint32_t word : {kHeld, kPressed, kRepeat})
                store32(rdram, pad + word, load32(rdram, pad + word) & ~g_hidden);
        return steps != 0u && switchTo(rdram, ctx, runtime, battle, steps, wanted);
    }

    void frame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kFrame && GPR_U32(ctx, 31) == kFrame) // back from the sound: the frame's own a0, ra and sp
        {
            const uint32_t sp = GPR_U32(ctx, 29), at = sp & 0x1FFFFFFFu;
            SET_GPR_S32(ctx, 4, static_cast<int32_t>(load32(rdram, at)));
            SET_GPR_S32(ctx, 31, static_cast<int32_t>(load32(rdram, at + 4u)));
            SET_GPR_S32(ctx, 29, static_cast<int32_t>(sp + 0x20u));
        }
        else if (ctx->pc == kFrame)
        {
            const uint32_t loads = ps2x::savestate::loadCount();
            if (g_outside || loads != g_latchLoads) // a new battle (or a loaded state): take the switch now
            {
                const bool want = g_want.load(std::memory_order_acquire);
                if (want != g_active)
                {
                    g_active = want;
                    g_hidden = 0u;
                    std::fprintf(stderr, "[l2-switch] %s from this battle\n", want ? "on" : "off");
                }
                else
                    std::fprintf(stderr, "[l2-switch] battle start (%s)\n", want ? "on" : "off"); // once a battle
            }
            g_outside = false;
            g_latchLoads = loads;
            if (!g_active)
            {
                g_frame(rdram, ctx, runtime);
                return;
            }
            const __m128i a0 = ctx->r[4], ra = ctx->r[31];
            const bool switched = shortcut(rdram, ctx, runtime);
            ctx->r[4] = a0, ctx->r[31] = ra;
            ctx->pc = kFrame;
            const uint32_t sp = GPR_U32(ctx, 29) - 0x20u, at = sp & 0x1FFFFFFFu;
            if (switched && inRam(at, 0x20u))
            {
                store32(rdram, at, GPR_U32(ctx, 4));
                store32(rdram, at + 4u, GPR_U32(ctx, 31));
                SET_GPR_S32(ctx, 29, static_cast<int32_t>(sp));
                SET_GPR_U32(ctx, 4, 5u); // the menu's sound for the switch
                SET_GPR_U32(ctx, 31, kFrame);
                ctx->pc = kSfx;
                return; // a tail jump: the dispatcher runs it and comes back here
            }
        }
        g_frame(rdram, ctx, runtime);
    }

    PS2Runtime::RecompiledFunction *btlSlot(uint32_t address)
    {
        const uint32_t base = g_ps2RecompiledFunctionTableBase_btl, end = g_ps2RecompiledFunctionTableEnd_btl;
        if (address < base || address >= end || (address & 3u) != 0u)
            return nullptr;
        return &g_ps2RecompiledFunctionTable_btl[(address - base) >> 2];
    }
}

void fieldTick(const uint8_t *rdram)
{
    if (load32(rdram, kBattlePtr) == 0u)
        g_outside = true;
}

void install(PS2Runtime &)
{
    const char *value = std::getenv("PS2X_L2_SWITCH");
    const bool on = value && std::strcmp(value, "1") == 0;
    g_want.store(on, std::memory_order_release);
    g_active = on;
    // Bound also when off (the panel can turn it on for the next battle); off, the wrapper only calls the frame.
    PS2Runtime::RecompiledFunction *slot = btlSlot(kFrame), *rotate = btlSlot(kRotate), *hud = btlSlot(kHudCopy),
                                   *clear = btlSlot(kClearAi), *sfx = btlSlot(kSfx);
    if (!slot || !*slot || *slot == &frame || !rotate || !*rotate || !hud || !*hud || !clear || !*clear || !sfx || !*sfx)
    {
        std::fprintf(stderr, "[l2-switch] off: a battle function is missing from the table\n");
        return;
    }
    g_rotate = *rotate, g_hudCopy = *hud, g_clearAi = *clear, g_frame = *slot;
    *slot = &frame;
    g_bound.store(true, std::memory_order_release);
    if (!on)
        return;
    std::fprintf(stderr, "[l2-switch] on: in battle, L2 + D-pad left / right plays as the previous / next "
                         "character (needs the Moon Selector)\n");
}

void setLive(bool on)
{
    g_want.store(on, std::memory_order_release);
    std::fprintf(stderr, "[l2-switch] live: %s from the next battle%s\n", on ? "on" : "off",
                 g_bound.load(std::memory_order_acquire) ? "" : " (not bound: no effect)");
}

bool available() { return g_bound.load(std::memory_order_acquire); }
}
