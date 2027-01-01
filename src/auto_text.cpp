#include "auto_text.h"

#include "cutscene_skip.h"
#include "extras_menu.h"
#include "guest_run.h"
#include "option_rows.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_save_state.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>

// How it hangs together (SLUS-21386 addresses).
//
// 0x2A3560 runs for a message whose text is complete, once per update: it turns the page or closes the window when X or L2 is
// pressed, or when the clock of the window (+0x3A4, 60 a second also with 60 updates) has reached the number at 0x5D7C10. That
// is the game's own auto-advance, which only its scripts set. When a page is due we lend it the number 1 for one call: the
// window then goes on the way it does by itself, without a button press that something else could see. A choice is another
// function (0x29DE20 and two more) and never comes here.
namespace toa::auto_text
{
using namespace extras_menu::page;
namespace
{
    namespace gr = guest_run;

    constexpr uint32_t kWait = TOA_A(0x2A3560u), kPlate = TOA_A(0x2A2F40u), kResume = kPlate + 4u;
    constexpr uint32_t kAskWait1 = TOA_A(0x29DE20u), kAskWait2 = TOA_A(0x29D400u), kAskWait3 = TOA_A(0x29C780u); // the choices' own
    constexpr uint32_t kNumber = TOA_A(0x5D7C10u);
    constexpr uint32_t kWindows = TOA_A(0x5E55F0u), kGame = TOA_A(0x5D7808u), kSystem = TOA_A(0x5D802Cu);
    constexpr uint32_t kMenuOpen = TOA_A(0x638A04u);

    // a window
    constexpr uint32_t kWAlone = 0x558u, kWState = 0x3A0u, kWClock = 0x3A4u, kWClass = 0x5E4u;
    constexpr uint32_t kWBody = 0x460u, kBString = 8u, kBMore = 0xD4u, kBNext = 0xD8u; // its text: the string, a page follows, where
    constexpr uint32_t kFlagScript = 0x20000u /* only its script closes it */, kFlagTimed = 0x40000u /* closes by its own clock */;
    constexpr uint8_t kWriting = 2u; // kWState while its text appears

#ifdef TOA_REGION_JP
    constexpr bool kSjis = true;
#else
    constexpr bool kSjis = false;
#endif

    // EE thread only
    PS2Runtime::RecompiledFunction g_wait = nullptr, g_plate = nullptr;
    struct Seen
    {
        uint32_t window = 0u, from = 0u, next = 0u; // `next`: where the page after this one begins, 0: this is the last one
        float reading = 0.0f;
        Page page;
    };
    std::array<Seen, 4> g_seen; // more messages than one can stand at a time
    uint32_t g_turn = 0u, g_loads = 0u;
    uint32_t g_spoken = 0u; // the window whose page had a voice while its text was still being written

    bool inRam(uint32_t a, uint32_t size) { return a != 0u && (a & 3u) == 0u && (a & 0x1FFFFFFFu) < PS2_RAM_SIZE - size; }
    uint32_t mode()
    {
        const uint32_t game = rd(kGame);
        return game != 0u ? rd(game + 0x3ACu) & 0xFFFu : 0u;
    }
    bool walking() { return mode() == 6u || mode() == 9u; } // towns and dungeons, the world map
    bool covered() { return rd(kMenuOpen) != 0u || extras_menu::logOpen(); }

    // A choice stands on the screen: the windows are in a map by number (left, right, parent, number, window), a layer has one each.
    bool choiceOpen()
    {
        const uint32_t list = kWindows + rd8(kWindows + 8u) * 0x10u, end = list + 0x10u;
        uint32_t node = rd(list + 0x18u);
        for (uint32_t i = 0u; i < 16u && node != 0u && node != end; ++i)
        {
            const uint32_t w = rd(node + 0x10u);
            if (inRam(w, 0x600u) && rd8(w + kWState) != 5u)
                if (const uint32_t wait = rd(rd(w + kWClass) + 8u); wait == kAskWait1 || wait == kAskWait2 || wait == kAskWait3)
                    return true;
            uint32_t next = rd(node + 4u);
            if (next != 0u)
                for (uint32_t left = rd(next), n = 0u; left != 0u && n < 32u; left = rd(next), ++n)
                    next = left;
            else
            {
                uint32_t up = rd(node + 8u) & ~1u;
                for (uint32_t n = 0u; n < 32u && node != rd(up); ++n)
                    node = up, up = rd(node + 8u) & ~1u;
                next = up;
            }
            node = next;
        }
        return false;
    }

    // The talk's voice: the player's own state byte, 1 and 2 before it sounds, 3 and 4 while it does, 5 at its end.
    Voice voice()
    {
        const uint32_t system = rd(kSystem);
        uint32_t a = system != 0u ? rd(system + 0x11Cu) : 0u;
        for (const uint32_t next : {8u, 4u})
        {
            if (!inRam(a, 0x10u))
                return Voice::None;
            a = rd(a + next);
        }
        if (!inRam(a, 4u))
            return Voice::None;
        const uint8_t s = rd8(a + 1u);
        return s == 1u || s == 2u ? Voice::Loading : s == 3u || s == 4u ? Voice::Playing : Voice::None;
    }

    void measure(Seen &s, uint32_t w)
    {
        const uint32_t string = rd(w + kWBody + kBString), next = rd(w + kWBody + kBMore) != 0u ? rd(w + kWBody + kBNext) : 0u;
        s.next = next > string && next - string < 1024u ? next - string : 0u;
        const auto at = [string](uint32_t i) { return rd8(string + i); };
        s.reading = readingTime(inRam(string & ~3u, 1024u) ? letters(at, s.from, s.next != 0u ? s.next : 1024u, kSjis) : 0u, kSjis);
    }
    // One look at a message whose text is complete: is it time to go on?
    bool due(uint32_t w)
    {
        if (g_loads != ps2x::savestate::loadCount())
        {
            g_loads = ps2x::savestate::loadCount();
            g_seen = {};
        }
        const uint32_t flags = rd(w + kWAlone);
        if (rd(kNumber) != 0u || (flags & (kFlagScript | kFlagTimed)) != 0u || !walking())
            return false;
        const float t = rdF(w + kWClock);
        auto s = std::find_if(g_seen.begin(), g_seen.end(), [w](const Seen &e) { return e.window == w; });
        const bool known = s != g_seen.end();
        if (!known)
            s = g_seen.begin() + (g_turn++ % g_seen.size());
        if (!known || s->page.turned(t))
        {
            const uint32_t from = known ? s->next : 0u;
            *s = {w, from, 0u, 0.0f, {}};
            s->page.voiced = std::exchange(g_spoken, 0u) == w;
            s->page.hold = t; // 0, or a state loaded in the middle: half a second to look at it
            measure(*s, w);
        }
        const bool held = !options::on(options::AutoText) || covered() || cutscene_skip::skipping();
        return s->page.due(t, voice(), held, s->reading) && !choiceOpen();
    }

    constexpr uint32_t kFrameSize = 0x60u;
    enum Kind : uint32_t { kRunNext = 1u };

    void build(Run &run)
    {
        const uint32_t f = run.frame, w = rd(f + gr::kArg);
        if (rd(f + gr::kKind) != kRunNext)
            return;
        run.steps.push_back([=] {
            wr(kNumber, 1u);
            return call(kWait, {w});
        });
        run.steps.push_back([] {
            wr(kNumber, 0u);
            return Call{};
        });
    }
    gr::Runner g_run{kResume, 0x4F545541u /* "AUTO" */, kFrameSize, &build, "auto-text"};

    // --- the wrappers -------------------------------------------------------------------------------------------------
    void resumeHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) { g_run.resumed(rdram, ctx, runtime); }

    void waitHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (const uint32_t w = GPR_U32(ctx, 4); g_run.entered(ctx, kWait) && due(w))
            g_run.start(rdram, ctx, runtime, kRunNext, {w});
        else
            g_wait(rdram, ctx, runtime);
    }
    void plateHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t w = GPR_U32(ctx, 4);
        if (g_run.entered(ctx, kPlate) && rd8(w + kWState) == kWriting && voice() != Voice::None)
            g_spoken = w;
        g_plate(rdram, ctx, runtime);
    }
}

void install(PS2Runtime &runtime)
{
    // Bound also when the switch is off: it can be turned on at any time.
    if (runtime.hasFunction(kResume) || !runtime.hasFunction(kWait) || !runtime.hasFunction(kPlate) ||
        !runtime.replaceFunction(kResume, &resumeHandler))
    {
        std::fprintf(stderr, "[auto-text] the game code is not the expected one: off\n");
        return;
    }
    g_ram = runtime.memory().getRDRAM();
    g_wait = runtime.lookupFunction(kWait), g_plate = runtime.lookupFunction(kPlate);
    const bool wait = runtime.replaceFunction(kWait, &waitHandler), plate = runtime.replaceFunction(kPlate, &plateHandler);
    if (!wait || !plate)
        std::fprintf(stderr, "[auto-text] NOT fully bound\n");
}
}
