#include "battle_subs.h"
#include "battle_subs_fade.h"
#include "battle_subs_text.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_save_state.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <utility>
#include <vector>
#include <cstring>
#include <exception>
#include <iterator>
#include <mutex>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

// The text goes into release builds only, like the generated game code: generated/battle_subs_text.inc (toa_jp:
// generated-jp/, what its own voices say, in romaji), a list of string literals. A build without it has no subtitles.
#if defined(TOA_REGION_JP) && TOA_REGION_JP
#if __has_include("../generated-jp/battle_subs_text.inc")
static const char *const kBuiltIn[] = {
#include "../generated-jp/battle_subs_text.inc"
};
#define TOA_BATTLE_SUBS_BUILT_IN 1
#endif
#elif __has_include("../generated/battle_subs_text.inc")
static const char *const kBuiltIn[] = {
#include "../generated/battle_subs_text.inc"
};
#define TOA_BATTLE_SUBS_BUILT_IN 1
#endif

extern const uint32_t g_ps2RecompiledFunctionTableBase_btl;
extern const uint32_t g_ps2RecompiledFunctionTableEnd_btl;
extern PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable_btl[];

void sub_002D96B0_0x2d96b0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_002A6500_0x2a6500(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_002A4680_0x2a4680(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

// subtitles-1217. Every battle voice starts in sub_002D96B0(id, volume, pan, channel), called from one place
// (0x6AC8A0 in 0x6AC760, the speaking actor in $s3). The clip is id & 0x7FFF. With the battle voices off the game does
// not call it, so there is no subtitle either.
//
// The window is the one the battle scripts use for their captions: 0x67B5A0(slot, name, text, position, -1) opens it
// next to the speaker, sub_002A62A0(manager, slot) closes it. The game types its captions letter by letter; a subtitle
// has to be read in the time of the voice, so 0x2A4610 shows the whole line, called until the window says it is done.
// With PS2X_VICTORY_STRIP=0 a victory talk uses the old fixed window instead of the overlay: sub_002A53F0 with the flags
// of the event scripts' windows at a fixed place (no tail), each line of the text centred. The manager keeps up to 12
// windows by number; scripts and the emotion balloons use 0-7, the subtitles 10 and 11 in turn: a new line does not wait for the closing animation of
// the line before. The game copies both strings.
//
// Once per battle step the game updates its windows in 0x67B500. After that call, at most one window call is made by a
// tail jump with the game's own return address: a call that has to wait is resumed by the game's own code, and nothing
// of it is host state. Which line is on screen is host state: after a state load both windows are closed.
//
// A line fades in and out at its full size (battle_subs_fade.h; PS2X_BATTLE_SUBS_FADE=0: the window's own opening and
// closing, which grow and shrink the text). The game's animation is cut to one step, a line that goes stays an open
// window until nothing of it can be seen, and the next line opens in the other window meanwhile. The letters are drawn
// from copies with the colour and the alpha of that moment; the game's own nodes are never written.
namespace toa::battle_subs
{
namespace
{
    constexpr uint32_t kVoice = TOA_A(0x2D96B0u), kVoiceReturn = TOA_A(0x6AC8A8u);
    constexpr uint32_t kUpdate = TOA_A(0x67B500u), kUpdateEnd = TOA_A(0x67B5A0u);  // windows, once per battle step
    constexpr uint32_t kOpen = TOA_A(0x67B5A0u), kClose = TOA_A(0x2A62A0u);
    constexpr uint32_t kOpenFixed = TOA_A(0x2A53F0u);                       // (manager, slot, 0, flags, name, text)
    constexpr uint32_t kFixedFlags = 0x1120080u;                     // a set place, no tail; as 0x67B5A0: no button ends it, no prompt
    constexpr uint32_t kWindowFrom = 0x568u;                         // window: where its opening starts (0x2A1560)
    constexpr uint32_t kWindowPlace = 0x598u;                        // window: x, y of its middle on a 640x480 screen; new: 320, 240
    constexpr uint32_t kHas = TOA_A(0x2A6500u), kHasEnd = TOA_A(0x2A6560u);        // (manager, slot): the window exists
    constexpr uint32_t kWritten = TOA_A(0x2A4680u), kWrittenEnd = TOA_A(0x2A4720u); // (manager, slot): open, and all of the text is there
    constexpr uint32_t kWhole = TOA_A(0x2A4610u);                           // (manager, slot): the whole text at once
    constexpr uint32_t kPlayers = TOA_A(0x615148u);                           // voice channel -> its player (12 bytes each)
    constexpr uint32_t kBattle = TOA_A(0x5D86E0u);                          // pointer to the battle work
#if defined(TOA_REGION_JP) && TOA_REGION_JP
    constexpr uint32_t kManager = 0x1F70u, kPhase = 0x2268u, kCount = 0x2288u, kOrder = 0x228Au;
    constexpr uint32_t kActors = 0x99070u, kActorSize = 0x2D00u;
    constexpr uint32_t kActorName = 0x28u, kActorChar = 0x24Cu, kActorPlace = 0x2850u;
    constexpr uint32_t kActorChannel = 0x2B80u, kActorAsked = 0x2BBCu; // its voice channel; steps since a voice was asked for
    constexpr uint32_t kFightSteps = 0x2244u; // steps of the fight: it stands still in the fight's menu
#else
    constexpr uint32_t kManager = 0x1F70u, kPhase = 0x2270u, kCount = 0x2290u, kOrder = 0x2292u;
    constexpr uint32_t kActors = 0x99070u, kActorSize = 0x2D10u;
    constexpr uint32_t kActorName = 0x28u, kActorChar = 0x24Cu, kActorPlace = 0x2860u;
    constexpr uint32_t kActorChannel = 0x2B90u, kActorAsked = 0x2BCCu; // its voice channel; steps since a voice was asked for
    constexpr uint32_t kFightSteps = 0x224Cu; // steps of the fight: it stands still in the fight's menu
#endif
    constexpr uint32_t kFighting = 2u;                               // the fight's phase
    constexpr uint32_t kSlot = 10u;                                  // and 11
    constexpr uint32_t kLinger = 20u, kShortest = 60u;               // steps (60 per second)
    constexpr uint32_t kScratch = 0x2000u;                           // strings: this far below the stack pointer

    Table g_table;
    PS2Runtime::RecompiledFunction g_update = nullptr;
    bool g_log = false;
    std::atomic<int> g_mode{kMain};   // which lines are shown (any thread); one on screen that is no longer wanted goes as at its end
    std::atomic<bool> g_bound{false}; // there is a text and the game's functions were found

    // EE thread only
    struct Line
    {
        bool on = false, shown = false;
        uint32_t clip = 0u, actor = 0u, begin = 0u, next = 0u, last = 0u, quiet = 0u, shownAt = 0u, seen = 0u, letters = 0u;
    };
    Line g_line;
    uint32_t g_open = 0u, g_close = 0u; // bit 0: window 10, bit 1: window 11; opened by a line / still to be closed
    uint32_t g_typing = 0u;             // the window whose text is to be shown whole; 0: none
    uint32_t g_step = 0u;               // window updates so far, 60 per second; the battle's own counters stop at its end
    uint32_t g_battle = 0u, g_loads = 0u;
    uint32_t g_fightStep = 0u;          // the fight's own step count at the last window update
    uint32_t g_back = 0u, g_sp = 0u;    // of the update that runs: where it returns to; 0: its window calls are done
    float g_artePlace[2] = {320.0f, 340.0f}; // the other lines (Mystic Artes): centred just above the HP / TP row;
    bool g_arteFixed = true;                 // PS2X_BATTLE_SUBS_PLACE=x,y another place, =balloon over the speaker (tests)
    uint32_t g_toPlace = 0u;            // the window that gets g_place at the next step; 0: none
    float g_place[2] = {};              // its place: g_artePlace, or the victory talk's (bottom kept above the results' row)
    // After a fight: the results screen's own message bar starts at y 313 (pictures 12-19), so the victory
    // talk's lowest line ends at y 302, centred; a second line grows upward (place = middle).
    constexpr float kTalkBottom = 302.0f;
    // Text size in the game's 480 lines (15; the game's windows have 18). Its lines are size * 30 / 23 + 1
    // apart (0x33B980): 20 here, 24 in the game's size.
    uint32_t g_textSize = 15u;          // PS2X_BATTLE_SUBS_SIZE
    float lineHeight() { return static_cast<float>(g_textSize * 30u / 23u + 1u); }
    constexpr uint32_t kMenuOpen = TOA_A(0x638A04u);                     // not 0 while a full-screen menu is up: the scene is not drawn (0x215910)
    constexpr uint32_t kDraw = TOA_A(0x2A1560u);                         // draws a window of the fixed-place kind
    uint32_t g_middle = 0u;             // bit per caption window that is a victory talk (in the middle)
    PS2Runtime::RecompiledFunction g_draw = nullptr;
    // Style "plain" (default; PS2X_BATTLE_SUBS_STYLE=game keeps the game's window): a fixed-place caption is drawn without
    // its frame and name plate: the line turns dark and the name text object, drawn over it, carries a white copy of the
    // line 1 unit up-left (the game's text has no outline flag, and a second draw from the draw hook is not safe).
    constexpr uint32_t kFrame = TOA_A(0x2A16E0u);                        // draws the frame pieces (f12, window)
    constexpr uint32_t kPlate = TOA_A(0x2A2F40u);                        // (window): the name's plate, drawn when the window has a name
    constexpr uint32_t kColour = TOA_A(0x2ABCA0u);                       // (text object, RGBA; 0x80 = full)
    constexpr uint32_t kLineText = 0x460u;                        // window: the line's text object
    constexpr uint32_t kWhite = 0xFF808080u, kShade = 0xFF000000u;
    constexpr uint32_t kNameText = 0x3B0u;                        // window: the name's text object (drawn before the line)
    constexpr uint32_t kNamePlace = 0x5BCu;                       // window: x, y of the name (as kWindowPlace)
    constexpr uint32_t kNameSize = 0x5B4u, kLineSize = 0x5B8u;    // window: text sizes the init below builds with
    constexpr uint32_t kInit = TOA_A(0x2A3420u);                         // window init (window, 0, flags, name, text): builds both texts
    uint32_t g_shadowName = 0u;         // the name string of a plain caption being opened: its text is the line (the white copy)
    uint32_t g_paintName = 0u;          // a plain caption window whose white copy (name text) is painted at the next step
    bool g_plain = true;
    uint32_t g_paint = 0u;              // a plain caption window whose line (the shadow) turns dark at the next step
    uint32_t g_fixed = 0u;              // bit per caption window (slot - kSlot) opened at a set place
    constexpr uint32_t kOpenSteps = 0x5D8u, kCloseSteps = 0x5DCu; // window: length of its opening / closing (12 / 4)
    bool g_fadeOn = true;
    Fades g_fades;
    uint32_t g_leaving = 0u;            // bit per caption window that fades out; it closes when nothing of it is seen
    bool fades(uint32_t i) { return g_fadeOn && g_plain && (g_fixed >> i) & 1u; }
    PS2Runtime::RecompiledFunction g_frame = nullptr, g_plate = nullptr, g_init = nullptr;
    // In front of the characters (also after the battle): a caption's glyphs are 2D nodes of the first
    // layer of the 2D list (0x33F630 -> 0x363EF0 -> 0x3687D0); the later layers (Mystic Arte caster and light, effects)
    // drew over them. A fixed-place caption's glyph nodes are skipped in the list and drawn, in the same order, at the
    // entry of the battle's post-2D callback 0x67D310 (mode cb3, right after the whole list): the 2D list's render states,
    // the glyphs, then the callback. Guest calls are chained (each returns to 0x67D310's entry), never nested in a host
    // call. PS2X_BATTLE_SUBS_LATE=0: drawn in the 2D list as before.
    constexpr uint32_t kPost = TOA_A(0x67D310u), kPostEnd = TOA_A(0x67D360u);
    constexpr uint32_t kRenderState = TOA_A(0x5E8C48u);                  // pointer to RW's RenderStateSet (state, value)
    constexpr uint32_t k2dStates[8][2] = {{7, 2}, {6, 0}, {8, 0}, {14, 0}, {10, 5}, {11, 6}, {9, 2}, {12, 1}}; // as 0x33F630
    uint32_t g_postAt = 0u;             // 1 + g_step at the last entry of 0x67D310; 0: not seen
    bool g_lateOn = true;
    constexpr uint32_t kNodeDraw = TOA_A(0x3687D0u);                    // draws one 2D node (a glyph of a text among them)
    constexpr uint32_t kTextLine = 0x3B4u, kTextName = 0x464u;   // window: its line's / name's text object
    constexpr uint32_t kTextFirst = 4u, kGlyphNext = 0x184u;     // text object: its first glyph node; glyph: the next one
    std::vector<uint32_t> g_glyphs;     // the captions' glyph nodes held back from this frame's 2D list, in its order
    // Outline (white + a dark edge all round): a plain caption's dark copy (the name text) is drawn
    // 4 times, 1 unit left / right / up / down of its white glyph, then all white glyphs on top. A glyph node draws its
    // 4 Im2D vertices at node+0x40 (stride 0x40, x / y floats first; 0x3687D0). A copy is drawn from a moved duplicate
    // of the node below the stack (the game's node is never written: a state saved mid-draw keeps it as it was; the
    // game does not lay the vertices out again each frame, probe 12-19).
    constexpr uint32_t kVerts = 0x40u, kVertStride = 0x40u, kNodeSize = 0x188u, kCopyBelow = 0x2000u;
    // Each vertex: x, y first, red, green, blue, alpha as floats 0-255 at +0x20 (0x33EC00, both releases).
    constexpr uint32_t kVertColour = 0x20u, kSystem = TOA_A(0x5D802Cu);
    struct Draw { uint32_t node; float dx, dy; };
    std::vector<Draw> g_draws;          // this chain's draws: the dark copies, then the other glyphs, in list order
    std::vector<std::pair<uint32_t, uint32_t>> g_shadeOf; // (dark glyph, its white glyph), sorted, made with g_mine
    struct Glyph
    {
        uint32_t node = 0u, window = 0u; // window: 0 / 1
        bool dark = false;               // of the name text: the edge
        bool operator<(const Glyph &o) const { return node < o.node; }
    };
    std::vector<Glyph> g_mine;          // the captions' glyph nodes (sorted), made once per frame
#if defined(TOA_REGION_JP) && TOA_REGION_JP
    std::string g_shown[2];                           // the captions' texts, window by window
    std::vector<std::pair<uint32_t, float>> g_shifts; // (glyph, how far right it is drawn), sorted, made with g_mine
#endif
    uint32_t g_mineFrame = 0u;          // 1 + g_step of g_mine
    PS2Runtime::RecompiledFunction g_nodeDrawGame = nullptr;
    uint32_t g_post = 0u, g_postRa = 0u; // chain step at 0x67D310 (0: idle) and its caller's return address
    constexpr uint32_t kPostCaller = TOA_A(0x11A450u); // after the battle frame's call of the mode's cb3 (0x11A448, its only caller)
    uint32_t g_postArgs[4] = {};        // the callback's a0-a3, given back to it after the chain
    bool g_inLate = false;              // the chained glyph draw runs
    PS2Runtime::RecompiledFunction g_postDraw = nullptr;

    bool inRam(uint32_t address, uint32_t size) { return address < PS2_RAM_SIZE && size <= PS2_RAM_SIZE - address; }
    uint32_t load32(const uint8_t *rdram, uint32_t address)
    {
        uint32_t v = 0u;
        address &= 0x1FFFFFFFu;
        if (inRam(address, 4u))
            std::memcpy(&v, rdram + address, 4u);
        return v;
    }

    // What is on screen has to go: a caption fades first, any other window closes at once.
    void leave(uint32_t bits)
    {
        for (uint32_t i = 0u; i < 2u; ++i)
        {
            if ((bits & (1u << i)) == 0u)
                continue;
            if (!fades(i))
            {
                g_close |= 1u << i;
                continue;
            }
            if (g_log)
                std::fprintf(stderr, "[subs] window %u fades out from %.2f at step %u\n", kSlot + i, g_fades.alpha(i, g_step), g_step - g_line.begin);
            g_fades.leave(i, g_step);
            g_leaving |= 1u << i, g_open &= ~(1u << i);
        }
    }

    const char *modeName(int mode) { return mode == kOff ? "off" : mode == kAll ? "on, all" : "on, Mystic Artes and victory"; }
    bool victory(uint32_t clip) { return afterFight(clip); }
    // Which of two lines stays: a victory or boss talk before a Mystic Arte line, that before a battle's opening lines
    // (816-836, 1496-1531), the short two-person talks in it (1594-1634, whose first line can be 231) and the party's
    // chants and arte calls (sections 13 and 14 of each member).
    bool arteCall(uint32_t clip)
    {
        static constexpr uint32_t kCalls[][2] = {{43u, 92u}, {142u, 196u}, {243u, 304u}, {353u, 422u}, {473u, 518u}, {568u, 631u}, {678u, 735u}};
        return std::any_of(std::begin(kCalls), std::end(kCalls), [clip](const uint32_t (&r)[2]) { return clip >= r[0] && clip <= r[1]; });
    }
    uint32_t rank(uint32_t clip)
    {
        if (victory(clip) || (clip >= 1635u && clip <= 1767u))
            return 2u;
        return arteCall(clip) || clip == 231u || (clip >= 816u && clip <= 836u) || (clip >= 1496u && clip <= 1531u) || (clip >= 1594u && clip <= 1634u) ? 0u : 1u;
    }

    // A game function without waits, called to its end. false: it did not get there.
    bool leaf(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, PS2Runtime::RecompiledFunction fn, uint32_t entry,
              uint32_t end, uint32_t a0, uint32_t a1)
    {
        SET_GPR_U32(ctx, 4, a0);
        SET_GPR_U32(ctx, 5, a1);
        SET_GPR_U32(ctx, 31, kUpdate);
        ctx->pc = entry;
        for (uint32_t i = 0u; i < 1024u && ctx->pc >= entry && ctx->pc < end; ++i)
            fn(rdram, ctx, runtime);
        return ctx->pc == kUpdate;
    }

    // What the game's 0x6AC6E0(actor) answers: the voice was just asked for, or its channel's player is not at 0 (stopped),
    // 5 (at the end) or above (an error). Read here: that function ends in a jump table the leaf above cannot follow.
    bool speaks(const uint8_t *rdram, uint32_t actor)
    {
        if (load32(rdram, actor + kActorAsked) != 0u)
            return true;
        uint32_t at = kPlayers + 12u * (load32(rdram, actor + kActorChannel) & 0xFFFFu);
        for (const uint32_t next : {0u, 8u, 4u}) // table -> stream -> output -> ADX player
        {
            if (!inRam(at + next, 4u) || (at = load32(rdram, at + next) & 0x1FFFFFFFu) == 0u)
                return false;
        }
        if (!inRam(at, 4u))
            return false;
        const uint8_t status = rdram[at + 1u];
        return status >= 1u && status <= 4u;
    }

    uint32_t member(const uint8_t *rdram, uint32_t battle, uint32_t character)
    {
        const uint32_t n = rdram[battle + kCount];
        for (uint32_t i = 0u; i < n && i < 4u; ++i)
        {
            const uint32_t actor = battle + kActors + (rdram[battle + kOrder + i] & 7u) * kActorSize;
            if (inRam(actor, kActorSize) && rdram[actor + kActorChar] == character)
                return actor;
        }
        return 0u;
    }

    // Victory cues run on the field clock, independently of the voice channel and the
    // lifetime of a caption window. One lock also makes a rapid Off/On discard pending cues.
    constexpr uint32_t kCurrentMap = TOA_A(0x5D7AE0u); // autosave.cpp
    // The built-in GS has no host panel. Keep its battle windows.
    bool useVictoryStrip()
    {
        const char *strip = std::getenv("PS2X_VICTORY_STRIP");
        const char *renderer = std::getenv("PS2X_GS_RENDERER");
        const std::string_view gs = renderer ? renderer : "";
        return (!strip || std::strcmp(strip, "0") != 0) && (gs == "native-vk" || gs == "native-dx12" || gs == "pcsx2");
    }
    bool g_stripEnabled = false;
    std::mutex g_stripMutex;
    struct Talk
    {
        uint32_t battle = 0, map = 0, loads = 0, clock = 0;
        uint32_t next = 0, last = 0, elapsed = 0;
        uint8_t character = 0;
        bool leaving = false, sawClear = false;
        std::shared_ptr<const victory_faces::Block> faces;
        VictoryStrip strip;
    };
    Talk g_talk;
    std::shared_ptr<const victory_faces::Block> g_faces; // the last one, kept for the next line (g_stripMutex)
    constexpr uint32_t kFaceOwner = TOA_A(0x5D780Cu);    // 0x22FC80's object

    bool victoryVoice(const uint8_t *rdram, uint32_t battle, uint32_t actor, uint32_t clip, uint32_t first, uint32_t last)
    {
        if (!g_stripEnabled)
            return false;
        std::lock_guard<std::mutex> guard(g_stripMutex);
        if (!victory(clip) || first == last || !battle || !inRam(battle, kActors) || !actor || !inRam(actor, kActorSize) ||
            !wanted(g_mode.load(std::memory_order_relaxed), clip))
        {
            if (g_talk.battle)
                g_talk.leaving = true;
            return false;
        }
        if (load32(rdram, kMenuOpen))
        {
            g_talk = {};
            return true;
        }
        const uint32_t loads = ps2x::savestate::loadCount(), map = load32(rdram, kCurrentMap);
        const uint32_t clock = load32(rdram, battle + kFightSteps);
        // Keep the old plate and opacity until the next speaker's first timed cue.
        if (battle != g_talk.battle || loads != g_talk.loads || map != g_talk.map || clock < g_talk.clock)
            g_talk = {};
        g_talk.battle = battle;
        g_talk.loads = loads;
        g_talk.map = map;
        g_talk.clock = clock;
        g_talk.next = first;
        g_talk.last = last;
        g_talk.elapsed = 0;
        g_talk.character = rdram[actor + kActorChar];
        // Copied for every line: the game loads another file with a save or a story change.
        const auto before = g_faces;
        g_talk.faces = g_faces = victory_faces::take(rdram, PS2_RAM_SIZE, kFaceOwner, g_faces);
        if (g_log && (!g_faces || g_faces != before))
            std::fprintf(stderr, "[subs] victory faces: %s %u\n", g_faces ? "file" : "none", g_faces ? g_faces->file : 0u);
        g_talk.leaving = false;
        return true;
    }

    void voice(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kVoice && GPR_U32(ctx, 31) == kVoiceReturn)
        {
            const uint32_t clip = GPR_U32(ctx, 4) & 0x7FFFu, actor = GPR_U32(ctx, 19) & 0x1FFFFFFFu;
            uint32_t first = 0u, last = 0u;
            g_table.find(clip, first, last);
            const uint32_t battle = load32(rdram, kBattle) & 0x1FFFFFFFu;
            if (victoryVoice(rdram, battle, actor, clip, first, last))
            {
                g_line = {};
                leave(g_open);
            }
            // A line that is not wanted counts as a voice without a text: it never takes the place of another speaker's line.
            else if (wanted(g_mode.load(std::memory_order_relaxed), clip) && first != last && battle != 0u && inRam(battle, kActors) && inRam(actor, kActorSize))
            {
                // One caption at a time: the higher rank stays; between equals the newer line wins.
                if (!g_line.on || g_line.actor == actor || rank(clip) >= rank(g_line.clip))
                {
                    g_line = {};
                    g_line.on = true, g_line.clip = clip, g_line.actor = actor;
                    g_line.begin = g_step;
                    g_line.next = first, g_line.last = last;
                    leave(g_open); // what is on screen belongs to the line before
                }
                if (g_log)
                    std::fprintf(stderr, "[subs] clip %u actor %x: %s\n", clip, actor, g_line.clip == clip ? "shown" : "dropped, another line is on");
            }
            else if (g_line.on && g_line.actor == actor) // another voice cut the line off
            {
                if (g_log)
                    std::fprintf(stderr, "[subs] clip %u cut off by %u\n", g_line.clip, clip);
                g_line.on = false, leave(g_open);
            }
        }
        sub_002D96B0_0x2d96b0(rdram, ctx, runtime);
    }

    void copyString(uint8_t *rdram, uint32_t at, const char *text, size_t size, size_t max)
    {
        const size_t n = size < max ? size : max;
        std::memcpy(rdram + at, text, n);
        rdram[at + n] = 0u;
    }

#if defined(TOA_REGION_JP) && TOA_REGION_JP
    // The Japanese font's letters have their own widths too, but its space is 20 units wide (USA: 8). The text stays as it is;
    // tighten() moves the letters when they are drawn.
    std::string centred(const uint8_t *, std::string_view text) { return std::string(text); }
#else
    // A character's width in the game's font (0x380FA0), in the font's own unit.
    float charWidth(const uint8_t *rdram, char ch)
    {
        const uint32_t c = static_cast<uint8_t>(ch);
        uint32_t bits = 0x41B80000u; // 23: what the game takes for a character without a width
        if (c == ' ')
            return 8.0f;
        if (c >= '0' && c <= '9')
            bits = load32(rdram, 0x5BAFA0u + c * 4u);
        else if (c >= 'A' && c <= 'Z')
            bits = load32(rdram, 0x5BAF8Cu + c * 4u);
        else if (c >= 'a' && c <= 'z')
            bits = load32(rdram, 0x5BAF7Cu + c * 4u);
        else
            for (uint32_t at = 0x5BB170u, i = 0u; i < 64u && rdram[at] != 0u; ++i, at += 8u)
                if (rdram[at] == c)
                {
                    bits = load32(rdram, at + 4u);
                    break;
                }
        float w;
        std::memcpy(&w, &bits, 4u);
        return w > 0.0f && w < 64.0f ? w : 23.0f;
    }

    // The window sets every line to the left: spaces before the shorter lines put them in the middle.
    std::string centred(const uint8_t *rdram, std::string_view text)
    {
        const auto each = [&](auto &&fn)
        {
            for (size_t at = 0u; at <= text.size();)
            {
                const size_t end = text.find('\n', at), stop = end == std::string_view::npos ? text.size() : end;
                float w = 0.0f;
                for (const char c : text.substr(at, stop - at))
                    w += charWidth(rdram, c);
                fn(text.substr(at, stop - at), w);
                at = stop + 1u;
            }
        };
        float widest = 0.0f;
        each([&](std::string_view, float w) { widest = w > widest ? w : widest; });
        std::string out;
        each([&](std::string_view line, float w)
             {
                 if (!out.empty())
                     out += '\n';
                 out.append(static_cast<size_t>((widest - w) / 2.0f / charWidth(rdram, ' ') + 0.5f), ' ');
                 out += line;
             });
        return out;
    }

#endif
    // The manager's window of a number, 0 without one: a tree of left, right, parent, number, window.
    uint32_t findWindow(const uint8_t *rdram, uint32_t manager, uint32_t slot)
    {
        manager &= 0x1FFFFFFFu;
        if (!inRam(manager, 0x50u))
            return 0u;
        uint32_t node = load32(rdram, manager + rdram[manager + 8u] * 0x10u + 0x10u);
        for (uint32_t i = 0u; i < 16u && node != 0u; ++i)
        {
            const uint32_t n = load32(rdram, node + 0xCu);
            if (n == slot)
                return load32(rdram, node + 0x10u) & 0x1FFFFFFFu;
            node = load32(rdram, node + (n < slot ? 4u : 0u));
        }
        return 0u;
    }

    // Sets up one window call, or returns false. ra / sp: the update's own.
    bool windowCall(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t sp)
    {
        const uint32_t battle = load32(rdram, kBattle) & 0x1FFFFFFFu;
        if (battle == 0u || !inRam(battle, kActors + 12u * kActorSize))
            return false;
        if (const uint32_t loads = ps2x::savestate::loadCount(); loads != g_loads || battle != g_battle)
        {
            g_close = loads != g_loads ? 3u : 0u;
            if (g_close != 0u || g_battle != 0u)
                g_line = {};
            g_loads = loads, g_battle = battle, g_open = 0u, g_typing = 0u, g_toPlace = 0u, g_middle = 0u, g_fixed = 0u,
            g_paint = 0u, g_paintName = 0u, g_shadowName = 0u, g_leaving = 0u;
            g_fades.reset();
        }
        if (g_line.on && !wanted(g_mode.load(std::memory_order_relaxed), g_line.clip)) // switched in the middle of a line
        {
            if (g_log)
                std::fprintf(stderr, "[subs] clip %u: switched off\n", g_line.clip);
            g_line.on = false, leave(g_open);
        }
        if (!g_line.on && g_close == 0u && g_open == 0u && g_leaving == 0u)
            return false;
        const uint32_t manager = load32(rdram, battle + kManager);
        if (manager == 0u || !inRam(manager & 0x1FFFFFFFu, 0x50u))
            return false;

        const uint32_t step = g_step;
        const Cue *cue = nullptr;
        // Steps in which the caption can be read: not while the fight stands still (its menu; the windows' steps go on there)
        // or a full-screen menu is up. After the fight its count stands still for good.
        const uint32_t fightStep = load32(rdram, battle + kFightSteps);
        if ((fightStep != g_fightStep || load32(rdram, battle + kPhase) != kFighting) && load32(rdram, kMenuOpen) == 0u)
            ++g_line.seen;
        g_fightStep = fightStep;
        if (g_line.on)
        {
            if (speaks(rdram, g_line.actor))
                g_line.quiet = step;
            if (g_line.quiet == 0u)
                g_line.quiet = step;
            if (step - g_line.quiet > kLinger && (!g_line.shown || step - g_line.shownAt >= kShortest))
                g_line.on = false, leave(g_open);
            else if (g_line.next < g_line.last &&
                     uint64_t(step - g_line.begin) * 1000u >= uint64_t(g_table.cues[g_line.next].start) * 60u)
                cue = &g_table.cues[g_line.next];
            else if (g_open != 0u && g_line.shown && overstays(g_line.seen, g_line.letters))
            {
                if (g_log)
                    std::fprintf(stderr, "[subs] clip %u: its caption goes after %u steps, the voice goes on\n", g_line.clip, g_line.seen);
                leave(g_open); // the line stays on until the voice ends: its rank counts, and its next caption still comes
            }
        }
        if (cue)
            leave(g_open);
        for (uint32_t i = 0u; i < 2u; ++i)
            if ((g_leaving >> i) & 1u && g_fades.gone(i, step))
                g_leaving &= ~(1u << i), g_close |= 1u << i;
        const auto exists = [&](uint32_t slot)
        { return !leaf(rdram, ctx, runtime, &sub_002A6500_0x2a6500, kHas, kHasEnd, manager, slot) || GPR_U32(ctx, 2) != 0u; };
        for (uint32_t i = 0u; i < 2u; ++i)
        {
            if ((g_close & (1u << i)) == 0u)
                continue;
            g_close &= ~(1u << i), g_open &= ~(1u << i), g_leaving &= ~(1u << i);
            g_fades.closed(i);
            if (!exists(kSlot + i))
                continue;
            SET_GPR_S32(ctx, 4, static_cast<int32_t>(manager));
            SET_GPR_U32(ctx, 5, kSlot + i);
            ctx->pc = kClose;
            if (g_log)
                std::fprintf(stderr, "[subs] window %u closes at step %u\n", kSlot + i, step - g_line.begin);
            return true;
        }
        if (g_typing != 0u && (g_open & (1u << (g_typing - kSlot))) == 0u)
            g_typing = 0u;
        if (!cue && g_typing != 0u)
        {
            if (!leaf(rdram, ctx, runtime, &sub_002A4680_0x2a4680, kWritten, kWrittenEnd, manager, g_typing))
                return false; // cut short: the next step asks again
            if (GPR_U32(ctx, 2) != 0u)
            {
                if (g_log)
                    std::fprintf(stderr, "[subs] window %u written at step %u\n", g_typing, step - g_line.begin);
                if (g_plain && (g_fixed >> (g_typing - kSlot)) & 1u)
                    g_paint = g_typing;
                g_fades.whole(g_typing - kSlot, step);
                g_typing = 0u;
                return false;
            }
            SET_GPR_S32(ctx, 4, static_cast<int32_t>(manager));
            SET_GPR_U32(ctx, 5, g_typing);
            ctx->pc = kWhole;
            return true;
        }
        if (g_plain && g_paint == 0u && g_paintName == 0u && g_typing == 0u && step % 10u == 0u) // glyphs still fading in kept their colour: paint again
            for (uint32_t i = 0u; i < 2u; ++i)
                if ((g_fixed >> i) & 1u && (g_open >> i) & 1u)
                    g_paint = kSlot + i;
        if (g_paintName != 0u)
        {
            const uint32_t window = findWindow(rdram, manager, g_paintName);
            g_paintName = 0u;
            if (window != 0u && inRam(window, 0x5F0u))
            {
                SET_GPR_U32(ctx, 4, window + kNameText);
                SET_GPR_U32(ctx, 5, kWhite);
                ctx->pc = kColour;
                return true;
            }
        }
        if (g_paint != 0u)
        {
            const uint32_t window = findWindow(rdram, manager, g_paint);
            g_paintName = g_paint;
            g_paint = 0u;
            if (window != 0u && inRam(window, 0x5F0u))
            {
                SET_GPR_U32(ctx, 4, window + kLineText);
                SET_GPR_U32(ctx, 5, kShade);
                ctx->pc = kColour;
                return true;
            }
        }
        if (!cue)
            return false;
        const uint32_t slot = !exists(kSlot) ? kSlot : kSlot + 1u;
        if (slot != kSlot && exists(slot))
        {
            g_fades.room(step); // two lines are still going
            return false; // both still close: the next step looks again
        }
        ++g_line.next;

        uint32_t actor = cue->member ? member(rdram, battle, cue->member) : g_line.actor;
        if (actor == 0u)
            actor = g_line.actor;
        const uint32_t text = sp - kScratch, name = text + 0x110u;
        const uint32_t textAt = text & 0x1FFFFFFFu, nameAt = name & 0x1FFFFFFFu;
        if ((sp >> 28) == 7u || !inRam(textAt, kScratch))
            return false;
        const bool middle = victory(g_line.clip), fixed = middle || g_arteFixed;
        const std::string shown = fixed ? centred(rdram, cue->text) : cue->text;
#if defined(TOA_REGION_JP) && TOA_REGION_JP
        g_shown[slot - kSlot] = shown.substr(0u, kTextMax);
#endif
        copyString(rdram, textAt, shown.data(), shown.size(), kTextMax);
        if (fixed && g_plain)
        {
            copyString(rdram, nameAt, shown.data(), shown.size(), kTextMax); // no name: the line again, as its white copy
            g_shadowName = name;
        }
        else if (!cue->name.empty())
            copyString(rdram, nameAt, cue->name.data(), cue->name.size(), kNameMax);
        else
        {
            const uint32_t from = load32(rdram, actor + kActorName) & 0x1FFFFFFFu;
            size_t n = 0u;
            if (from != 0u && inRam(from, kNameMax + 1u))
                while (n < kNameMax && rdram[from + n] != 0u)
                    ++n;
            copyString(rdram, nameAt, n != 0u ? reinterpret_cast<const char *>(rdram + from) : "", n, kNameMax);
        }
        g_line.shown = true, g_line.shownAt = step, g_line.seen = 0u, g_line.letters = static_cast<uint32_t>(cue->text.size());
        if (g_log)
            std::fprintf(stderr, "[subs] clip %u step %u: %s: %s\n", g_line.clip, step - g_line.begin,
                         reinterpret_cast<const char *>(rdram + nameAt), cue->text.c_str());
        g_open |= 1u << (slot - kSlot), g_typing = slot;
        g_fixed = fixed ? g_fixed | 1u << (slot - kSlot) : g_fixed & ~(1u << (slot - kSlot));
        if (fixed)
        {
            g_toPlace = slot;
            g_place[0] = g_artePlace[0], g_place[1] = g_artePlace[1];
            if (middle)
            {
                const auto end = shown.begin() + static_cast<std::ptrdiff_t>(std::min<size_t>(shown.size(), kTextMax)); // as copyString keeps it
                const float lines = 1.0f + static_cast<float>(std::count(shown.begin(), end, '\n'));
                g_place[0] = 320.0f, g_place[1] = kTalkBottom - lines * lineHeight() / 2.0f;
            }
            g_middle = middle ? g_middle | 1u << (slot - kSlot) : g_middle & ~(1u << (slot - kSlot));
            g_fades.opened(slot - kSlot);
            SET_GPR_S32(ctx, 4, static_cast<int32_t>(manager));
            SET_GPR_U32(ctx, 5, slot);
            SET_GPR_U32(ctx, 6, 0u);
            SET_GPR_U32(ctx, 7, kFixedFlags);
            SET_GPR_S32(ctx, 8, static_cast<int32_t>(name));
            SET_GPR_S32(ctx, 9, static_cast<int32_t>(text));
            ctx->pc = kOpenFixed;
            return true;
        }
        SET_GPR_U32(ctx, 4, slot);
        SET_GPR_S32(ctx, 5, static_cast<int32_t>(name));
        SET_GPR_S32(ctx, 6, static_cast<int32_t>(text));
        SET_GPR_S32(ctx, 7, static_cast<int32_t>(actor + kActorPlace));
        SET_GPR_S32(ctx, 8, -1);
        ctx->pc = kOpen;
        return true;
    }

    // Bound at every address of the game's function: a call in it can leave it half done (a window at a set place does so in
    // each step of some fights), and the game then goes on in its middle. The window calls come after its real end.
    // Which caption window $a0 is: 0 none, else its slot.
    uint32_t captionOf(const uint8_t *rdram, uint32_t window)
    {
        const uint32_t battle = load32(rdram, kBattle) & 0x1FFFFFFFu;
        if (battle == 0u || (g_fixed == 0u && g_middle == 0u))
            return 0u;
        const uint32_t manager = load32(rdram, battle + kManager);
        for (uint32_t i = 0u; i < 2u; ++i)
            if (((g_fixed | g_middle) >> i) & 1u && findWindow(rdram, manager, kSlot + i) == window)
                return kSlot + i;
        return 0u;
    }

    // 0x2A1560 draws a window of the fixed-place kind ($a0): its name, its line, then its frame (0x2A16E0).
    // A menu over the results screen (Details opens the camp menu) covers the middle: the victory talk's window is not
    // drawn while one is open (*(0x638A04) != 0: the game then skips drawing the scene, 0x215910; RAM diff 12-18). The
    // window update goes on, so the line still ends with its voice.
    void draw(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t window = GPR_U32(ctx, 4) & 0x1FFFFFFFu;
        const uint32_t caption = ctx->pc == kDraw && inRam(window, 0x5F0u) ? captionOf(rdram, window) : 0u;
        if (caption == 0u)
            return g_draw(rdram, ctx, runtime);
        const uint32_t back = GPR_U32(ctx, 31);
        if ((g_middle >> (caption - kSlot)) & 1u && load32(rdram, kMenuOpen) != 0u)
        {
            ctx->pc = back;
            return;
        }
        if (g_plain && (g_fixed >> (caption - kSlot)) & 1u) // the white copy (name text) 1 unit up-left of the dark line
        {
            float place[2];
            std::memcpy(place, rdram + window + kWindowPlace, sizeof(place));
            place[0] -= 1.0f, place[1] -= 1.0f;
            std::memcpy(rdram + window + kNamePlace, place, sizeof(place));
        }
        g_draw(rdram, ctx, runtime);
    }

    // A plain caption's white copy is its name text: both are built at the captions' own size.
    void init(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t window = GPR_U32(ctx, 4) & 0x1FFFFFFFu;
        if (g_shadowName != 0u && ctx->pc == kInit && GPR_U32(ctx, 7) == g_shadowName && inRam(window, 0x5F0u))
        {
            std::memcpy(rdram + window + kNameSize, &g_textSize, 4u);
            std::memcpy(rdram + window + kLineSize, &g_textSize, 4u);
            g_shadowName = 0u;
        }
        g_init(rdram, ctx, runtime);
    }

    // The frame and the name plate of a plain caption are not drawn.
    void frame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const bool plate = ctx->pc == kPlate;
        const uint32_t window = GPR_U32(ctx, 4) & 0x1FFFFFFFu;
        if (g_plain && (plate || ctx->pc == kFrame) && inRam(window, 0x5F0u))
        {
            const uint32_t caption = captionOf(rdram, window);
            if (caption != 0u && (g_fixed >> (caption - kSlot)) & 1u)
            {
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
        }
        (plate ? g_plate : g_frame)(rdram, ctx, runtime);
    }

    // A duplicate of a glyph node below the stack pointer (as the strings, kScratch), moved, and with a colour and alpha of
    // its own when `glyph` is given; 0: no room there.
    uint32_t copyOf(uint8_t *rdram, uint32_t sp, uint32_t node, float dx, float dy, const Glyph *glyph)
    {
        if ((sp >> 28) == 7u || (sp & 0x1FFFFFFFu) < kCopyBelow + kNodeSize || !inRam(node, kNodeSize))
            return 0u;
        const uint32_t copy = ((sp & 0x1FFFFFFFu) - kCopyBelow) & ~0xFu;
        if (!inRam(copy, kNodeSize) || (copy < node + kNodeSize && node < copy + kNodeSize)) // never over the node itself
            return 0u;
        std::memmove(rdram + copy, rdram + node, kNodeSize);
        float rgba[4] = {};
        if (glyph)
        {
            // As 0x2ABCA0 hands kWhite and kShade on: 0x80 is full with the flag at *0x5D802C + 0xF9, 0xFF without it.
            const uint32_t system = load32(rdram, kSystem) & 0x1FFFFFFFu;
            const float full = inRam(system, 0x100u) && (rdram[system + 0xF9u] & 2u) != 0u ? 128.0f : 255.0f;
            const float alpha = g_fades.alpha(glyph->window, g_step);
            if (!glyph->dark)
                rgba[0] = rgba[1] = rgba[2] = full;
            rgba[3] = 255.0f * (glyph->dark ? Fades::edge(alpha) : alpha);
        }
        for (uint32_t v = 0u; v < 4u; ++v)
        {
            const uint32_t at = copy + kVerts + v * kVertStride;
            float xy[2];
            std::memcpy(xy, rdram + at, sizeof(xy));
            xy[0] += dx, xy[1] += dy;
            std::memcpy(rdram + at, xy, sizeof(xy));
            if (glyph)
                std::memcpy(rdram + at + kVertColour, rgba, sizeof(rgba));
        }
        return copy;
    }

    // A state load (any EE safe point, also inside the chain): what this process held back belongs to another RAM.
    uint32_t g_chainLoads = 0u;
    void dropOnLoad()
    {
        if (const uint32_t loads = ps2x::savestate::loadCount(); loads != g_chainLoads)
            g_chainLoads = loads, g_post = 0u, g_inLate = false, g_glyphs.clear(), g_mine.clear(), g_mineFrame = 0u,
            g_draws.clear(), g_shadeOf.clear();
    }

    // The game's main loop calls the fourth callback of the mode that runs, and only a battle sets it to 0x67D310. Outside a
    // battle the window lists here are old: a letter or picture of a menu may have got the address of a caption's letter.
    constexpr uint32_t kGame = TOA_A(0x5D7808u), kModeCallback = 0x3A8u;
    bool inBattle(const uint8_t *rdram) { return load32(rdram, (load32(rdram, kGame) & 0x1FFFFFFFu) + kModeCallback) == kPost; }

    bool lateNow() { return g_lateOn && g_fixed != 0u && g_postAt != 0u && g_step + 1u - g_postAt <= 2u; }

#if defined(TOA_REGION_JP) && TOA_REGION_JP
    // Where the letters of a caption go: the words as close as on the USA disc, every line in the middle of the caption. The game sets
    // the lines to the left, and a space has no glyph. white / dark: the line's two texts, glyph for glyph.
    void tighten(const uint8_t *rdram, std::string_view text, const std::vector<uint32_t> &white, const std::vector<uint32_t> &dark)
    {
        constexpr float kUnits = 512.0f / 22.5f, kExcess = 12.0f, kLast = 13.0f; // font units per glyph box, a space's too much, a line's last letter
        const auto x = [&](uint32_t node, uint32_t vertex)
        {
            float v;
            std::memcpy(&v, rdram + node + kVerts + vertex * kVertStride, 4u);
            return v;
        };
        struct Row { size_t first = 0u, count = 0u; float width = 0.0f; };
        std::vector<Row> rows(1u);
        std::vector<float> pull(white.size());
        size_t k = 0u, spaces = 0u;
        for (const char c : text)
        {
            if (c == '\n')
                rows.push_back({k}), spaces = 0u;
            else if (c == ' ')
                ++spaces;
            else if (k < white.size())
            {
                pull[k] = static_cast<float>(spaces) * kExcess;
                ++rows.back().count, ++k;
            }
            else
                return; // not this text
        }
        if (k != white.size() || k == 0u)
            return;
        const float unit = (x(white[0], 2u) - x(white[0], 0u)) / kUnits, left = x(white[0], 0u);
        if (!(unit > 0.0f && unit < 8.0f))
            return;
        float right = left;
        for (Row &row : rows)
            if (row.count != 0u)
            {
                const size_t last = row.first + row.count - 1u;
                const float end = x(white[last], 0u) + kLast * unit;
                right = std::max(right, end), row.width = end - pull[last] * unit - x(white[row.first], 0u);
            }
        for (const Row &row : rows)
            for (size_t i = row.first; i < row.first + row.count; ++i)
            {
                const float dx = (left + right - row.width) / 2.0f - x(white[row.first], 0u) - pull[i] * unit;
                g_shifts.emplace_back(white[i], dx);
                if (dark.size() == white.size())
                    g_shifts.emplace_back(dark[i], dx);
            }
    }
    float shiftOf(uint32_t node)
    {
        const auto it = std::lower_bound(g_shifts.begin(), g_shifts.end(), std::make_pair(node, -1.0e9f));
        return it != g_shifts.end() && it->first == node ? it->second : 0.0f;
    }
#endif

    // The glyph nodes of the fixed-place captions' texts (line and name, the white copy), for this frame.
    const std::vector<Glyph> &mine(const uint8_t *rdram)
    {
        if (g_mineFrame == g_step + 1u)
            return g_mine;
        g_mineFrame = g_step + 1u; // per update step: never older than this frame's windows
        g_mine.clear();
        g_shadeOf.clear();
#if defined(TOA_REGION_JP) && TOA_REGION_JP
        g_shifts.clear();
#endif
        const uint32_t battle = load32(rdram, kBattle) & 0x1FFFFFFFu;
        const uint32_t manager = battle != 0u && inRam(battle, 0x100u) ? load32(rdram, battle + kManager) : 0u;
        for (uint32_t i = 0u; i < 2u && manager != 0u; ++i)
        {
            const uint32_t window = (g_fixed >> i) & 1u ? findWindow(rdram, manager, kSlot + i) & 0x1FFFFFFFu : 0u;
            if (window == 0u || !inRam(window, 0x8D0u))
                continue;
            std::vector<uint32_t> white, dark;
            for (const uint32_t at : {kTextLine, kTextName})
            {
                const uint32_t text = load32(rdram, window + at) & 0x1FFFFFFFu;
                if (text == 0u || !inRam(text, 0x60u))
                    continue;
                uint32_t node = load32(rdram, text + kTextFirst) & 0x1FFFFFFFu;
                for (uint32_t n = 0u; node != 0u && inRam(node, 0x1B0u) && n < 1024u; ++n)
                {
                    g_mine.push_back({node, i, at == kTextName});
                    (at == kTextLine ? white : dark).push_back(node);
                    node = load32(rdram, node + kGlyphNext) & 0x1FFFFFFFu;
                }
            }
            if (g_plain && white.size() == dark.size()) // the dark copy is the same line: glyph for glyph
                for (size_t k = 0u; k < dark.size(); ++k)
                    g_shadeOf.emplace_back(dark[k], white[k]);
#if defined(TOA_REGION_JP) && TOA_REGION_JP
            tighten(rdram, g_shown[i], white, dark);
#endif
        }
#if defined(TOA_REGION_JP) && TOA_REGION_JP
        std::sort(g_shifts.begin(), g_shifts.end());
#endif
        std::sort(g_mine.begin(), g_mine.end());
        std::sort(g_shadeOf.begin(), g_shadeOf.end());
        return g_mine;
    }
    // The caption's glyph this node is, or null.
    const Glyph *glyphOf(const std::vector<Glyph> &set, uint32_t node)
    {
        const auto it = std::lower_bound(set.begin(), set.end(), Glyph{node});
        return it != set.end() && it->node == node ? &*it : nullptr;
    }

    // 0x3687D0 in the 2D list: a caption's glyph is not drawn there but after the whole list (postDraw), in the same order.
    void nodeDraw(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc != kNodeDraw)
            return g_nodeDrawGame(rdram, ctx, runtime);
        if (!inBattle(rdram))
        {
            if (g_fixed != 0u || !g_mine.empty() || !g_glyphs.empty()) // the next battle starts without them
                g_fixed = 0u, g_mine.clear(), g_shadeOf.clear(), g_mineFrame = 0u, g_glyphs.clear();
            return g_nodeDrawGame(rdram, ctx, runtime);
        }
        dropOnLoad();
        const bool late = lateNow();
        if (!g_inLate && (late || (g_fadeOn && g_fixed != 0u)))
        {
            const uint32_t node = GPR_U32(ctx, 4) & 0x1FFFFFFFu;
            if (const Glyph *glyph = glyphOf(mine(rdram), node))
            {
                const bool fading = fades(glyph->window);
                if (fading && g_fades.alpha(glyph->window, g_step) <= 0.0f)
                {
                    ctx->pc = GPR_U32(ctx, 31); // nothing of it is seen
                    return;
                }
                if (late && g_glyphs.size() < 2048u)
                {
                    g_glyphs.push_back(node);
                    ctx->pc = GPR_U32(ctx, 31);
                    return;
                }
#if defined(TOA_REGION_JP) && TOA_REGION_JP
                if (const float dx = shiftOf(node); fading || dx != 0.0f)
                    if (const uint32_t copy = copyOf(rdram, GPR_U32(ctx, 29), node, dx, 0.0f, fading ? glyph : nullptr))
                        SET_GPR_U32(ctx, 4, copy);
#else
                if (fading)
                    if (const uint32_t copy = copyOf(rdram, GPR_U32(ctx, 29), node, 0.0f, 0.0f, glyph))
                        SET_GPR_U32(ctx, 4, copy);
#endif
            }
        }
        g_nodeDrawGame(rdram, ctx, runtime);
    }

    void postDraw(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc != kPost)
            return g_postDraw(rdram, ctx, runtime);
        dropOnLoad();
        const bool chained = GPR_U32(ctx, 31) == kPost; // a chained call came back (else: a call from the game)
        if (!chained)
            g_post = 0u, g_inLate = false; // a call of its own: never a step of an older chain
        else if (g_post == 0u)
            SET_GPR_U32(ctx, 31, g_postRa != 0u ? g_postRa : kPostCaller); // a state saved inside a chain: back to the caller
        if (g_post == 0u)
        {
            g_postAt = g_step + 1u; // the callback runs: glyphs may be held back for it (else drawn in the 2D list)
            if (g_glyphs.empty())
                return g_postDraw(rdram, ctx, runtime);
            g_postRa = GPR_U32(ctx, 31);
            for (uint32_t i = 0u; i < 4u; ++i)
                g_postArgs[i] = GPR_U32(ctx, 4 + i);
            g_post = 1u;
            g_draws.clear();
            std::vector<uint32_t> held(g_glyphs);
            std::sort(held.begin(), held.end());
            std::vector<uint32_t> outlined;
            for (const uint32_t node : g_glyphs) // the dark copies first: no copy's edge over a white glyph drawn before it
            {
                const auto it = std::lower_bound(g_shadeOf.begin(), g_shadeOf.end(), std::make_pair(node, 0u));
                if (it == g_shadeOf.end() || it->first != node || !inRam(it->second, kVerts + 8u) || !inRam(node, kVerts + 8u) ||
                    !std::binary_search(held.begin(), held.end(), it->second)) // its white glyph is drawn in this chain too
                    continue;
                float d[2], w[2];
                std::memcpy(d, rdram + node + kVerts, sizeof(d));
                std::memcpy(w, rdram + it->second + kVerts, sizeof(w));
                const float bx = w[0] - d[0], by = w[1] - d[1]; // to the white glyph's place
                for (const auto &o : {std::make_pair(-1.0f, 0.0f), std::make_pair(1.0f, 0.0f), std::make_pair(0.0f, -1.0f), std::make_pair(0.0f, 1.0f)})
                    g_draws.push_back({node, bx + o.first, by + o.second});
                outlined.push_back(node);
            }
            std::sort(outlined.begin(), outlined.end());
            for (const uint32_t node : g_glyphs) // the rest as they are (a dark glyph without its white one: its plain shadow)
                if (!std::binary_search(outlined.begin(), outlined.end(), node))
                    g_draws.push_back({node, 0.0f, 0.0f});
        }
        const uint32_t step = g_post++, n = static_cast<uint32_t>(g_draws.size());
        SET_GPR_U32(ctx, 31, kPost);
        g_inLate = false;
        if (step <= 8u || step == 9u + n) // the 2D list's render states; after the glyphs: shade mode back, as 0x33F630 ends
        {
            const uint32_t *st = k2dStates[step <= 8u ? step - 1u : 0u];
            SET_GPR_U32(ctx, 4, st[0]);
            SET_GPR_U32(ctx, 5, st[1]);
            ctx->pc = load32(rdram, kRenderState);
            return;
        }
        if (step < 9u + n)
        {
#if defined(TOA_REGION_JP) && TOA_REGION_JP
            Draw d = g_draws[step - 9u];
            d.dx += shiftOf(d.node);
#else
            const Draw &d = g_draws[step - 9u];
#endif
            const Glyph *glyph = glyphOf(g_mine, d.node);
            if (glyph && !fades(glyph->window))
                glyph = nullptr; // in the colours the game's node has
            const uint32_t node = glyph || d.dx != 0.0f || d.dy != 0.0f ? copyOf(rdram, GPR_U32(ctx, 29), d.node, d.dx, d.dy, glyph) : d.node;
            if (node == 0u) // no room for the copy: that copy is left out, the next step comes back here
            {
                ctx->pc = kPost;
                return;
            }
            SET_GPR_U32(ctx, 4, node);
            ctx->pc = kNodeDraw;
            g_inLate = true;
            return;
        }
        SET_GPR_U32(ctx, 31, g_postRa);
        for (uint32_t i = 0u; i < 4u; ++i)
            SET_GPR_U32(ctx, 4 + i, g_postArgs[i]);
        g_post = 0u, g_inLate = false;
        g_glyphs.clear(), g_draws.clear();
        g_postDraw(rdram, ctx, runtime);
    }

    void update(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const bool begins = ctx->pc == kUpdate;
        if (begins)
        {
            ++g_step;
            g_back = GPR_U32(ctx, 31), g_sp = GPR_U32(ctx, 29);
            if (g_post != 0u) // the chain ends in the frame it starts in; left over = a state load in it: start over
                g_post = 0u, g_inLate = false, g_draws.clear();

            if (!g_glyphs.empty() && g_log)
                std::fprintf(stderr, "[subs] %zu held glyph(s) not drawn at step %u (no 0x67D310)\n", g_glyphs.size(), g_step);
            g_glyphs.clear(); // held back in a frame without the callback: not carried over
        }
        if (begins && g_toPlace != 0u) // before its first picture
        {
            const uint32_t battle = load32(rdram, kBattle) & 0x1FFFFFFFu;
            const uint32_t window = battle ? findWindow(rdram, load32(rdram, battle + kManager), g_toPlace) : 0u;
            if (window != 0u && inRam(window, 0x5F0u))
            {
                std::memcpy(rdram + window + kWindowPlace, g_place, sizeof(g_place));
                std::memcpy(rdram + window + kWindowFrom, g_place, sizeof(g_place)); // its opening grows there, not from 320,240
                if (fades(g_toPlace - kSlot)) // full size at once, and gone at once when it has faded out
                {
                    constexpr uint32_t kOneStep = 1u;
                    std::memcpy(rdram + window + kOpenSteps, &kOneStep, 4u);
                    std::memcpy(rdram + window + kCloseSteps, &kOneStep, 4u);
                }
            }
            g_toPlace = 0u;
        }
        g_update(rdram, ctx, runtime);
        if (g_back == 0u || ctx->pc != g_back || GPR_U32(ctx, 29) != g_sp)
            return; // not at its end yet
        const uint32_t back = g_back, sp = g_sp;
        g_back = 0u; // once per step
        __m128i kept[16]; // s0-ra: also right after a game call that did not get to its end
        std::memcpy(kept, &ctx->r[16], sizeof(kept));
        const bool call = windowCall(rdram, ctx, runtime, sp);
        std::memcpy(&ctx->r[16], kept, sizeof(kept));
        if (!call)
            ctx->pc = back;
    }

    PS2Runtime::RecompiledFunction *btlSlot(uint32_t address)
    {
        const uint32_t base = g_ps2RecompiledFunctionTableBase_btl, end = g_ps2RecompiledFunctionTableEnd_btl;
        if (address < base || address >= end || (address & 3u) != 0u)
            return nullptr;
        return &g_ps2RecompiledFunctionTable_btl[(address - base) >> 2];
    }

    // PS2X_BATTLE_SUBS_FILE (writing and testing the text) before the built-in text. Read once, at start.
    std::string source(const char *&from)
    {
        std::string data;
        if (const char *path = std::getenv("PS2X_BATTLE_SUBS_FILE"); path && *path)
        {
            from = "PS2X_BATTLE_SUBS_FILE";
            std::ifstream file(std::filesystem::path(reinterpret_cast<const char8_t *>(path)), std::ios::binary);
            data.resize(kFileMax + 1u);
            file.read(data.data(), static_cast<std::streamsize>(data.size()));
            data.resize(file.gcount() > 0 ? static_cast<size_t>(file.gcount()) : 0u);
            return data;
        }
#ifdef TOA_BATTLE_SUBS_BUILT_IN
        from = "built in";
        for (const char *line : kBuiltIn)
            data += line;
#endif
        return data;
    }
}

void fieldTick(const uint8_t *rdram)
{
    std::lock_guard<std::mutex> guard(g_stripMutex);
    Talk &t = g_talk;
    if (!t.battle)
        return;
    const uint32_t game = load32(rdram, kGame) & 0x1FFFFFFFu;
    // Mode 8 (autosave.cpp), battle pointer, and the fight clock (achievements.cpp):
    // a second fight can reuse the same work area without a map change.
    if (t.loads != ps2x::savestate::loadCount() || !game || !inRam(game, 0x3B0u) ||
        (load32(rdram, game + 0x3ACu) & 0xFFFu) != 8u || load32(rdram, kCurrentMap) != t.map ||
        (load32(rdram, kBattle) & 0x1FFFFFFFu) != t.battle || load32(rdram, kMenuOpen) ||
        load32(rdram, t.battle + kPhase) == kFighting || load32(rdram, t.battle + kFightSteps) < t.clock)
    {
        t = {};
        return;
    }
    // Follow the screen fade (l2_switch.cpp, refused) only after a clear picture.
    const bool fading = rdram[t.battle + 0x17FAu] || !(rdram[t.battle + 0x17F8u] & 0x10u);
    if (!fading)
        t.sawClear = true;
    if (t.leaving || (t.sawClear && fading))
    {
        if (t.strip.opacity > 32)
            t.strip.opacity -= 32;
        else
            t = {};
        return;
    }
    while (t.next < t.last && uint64_t(t.elapsed) * 1000 >= uint64_t(g_table.cues[t.next].start) * 60)
    {
        const Cue &cue = g_table.cues[t.next++];
        t.strip.text = &cue.text;
        const uint8_t id = cue.member ? cue.member : cue.name.empty() ? t.character : 0;
        t.strip.character = id >= 1 && id <= 7 ? id : 0;
        t.strip.faces = t.faces;
    }
    if (t.next < t.last)
        ++t.elapsed;
    if (t.strip.text)
        t.strip.opacity = uint8_t((std::min)(255, t.strip.opacity + 32));
}

VictoryStrip victoryStrip()
{
    std::lock_guard<std::mutex> guard(g_stripMutex);
    return g_talk.loads == ps2x::savestate::loadCount() ? g_talk.strip : VictoryStrip{};
}

void install(PS2Runtime &runtime)
{
    // Bound when switched off too: the panel can turn it on, and a state saved with a line on screen gets its window closed.
    g_stripEnabled = useVictoryStrip();
    const int mode = modeOf(std::getenv("PS2X_BATTLE_SUBS"));
    g_mode.store(mode, std::memory_order_relaxed);
    const char *from = "";
    try
    {
        g_table = parse(source(from));
    }
    catch (const std::exception &e)
    {
        std::fprintf(stderr, "[subs] off: the text could not be read (%s)\n", e.what());
        g_table = {};
        return;
    }
    if (g_table.bad)
        std::fprintf(stderr, "[subs] %u bad line(s) left out, the first is line %u\n", g_table.bad, g_table.firstBad);
    if (g_table.cues.empty())
        return; // no text: nothing bound
    PS2Runtime::RecompiledFunction *slot = btlSlot(kUpdate);
    g_draw = runtime.lookupFunction(kDraw);
    g_frame = runtime.lookupFunction(kFrame);
    g_init = runtime.lookupFunction(kInit);
    g_plate = runtime.lookupFunction(kPlate);
    if (const char *style = std::getenv("PS2X_BATTLE_SUBS_STYLE"); style && std::strcmp(style, "game") == 0)
        g_plain = false;
    if (!slot || !*slot || *slot == &update || !g_draw || g_draw == &draw || !g_frame || g_frame == &frame || !g_init || g_init == &init ||
        !g_plate || g_plate == &frame ||
        !runtime.replaceFunction(kVoice, &voice) || !runtime.replaceFunction(kDraw, &draw) ||
        !runtime.replaceFunction(kFrame, &frame) || !runtime.replaceFunction(kInit, &init) ||
        !runtime.replaceFunction(kPlate, &frame))
    {
        std::fprintf(stderr, "[subs] off: a battle function is missing from the table\n");
        return;
    }
    if (const char *place = std::getenv("PS2X_BATTLE_SUBS_PLACE"))
    {
        float xy[2] = {};
        if (std::strcmp(place, "balloon") == 0)
            g_arteFixed = false;
        else if (std::sscanf(place, "%f,%f", &xy[0], &xy[1]) == 2 && xy[0] >= 0.0f && xy[0] <= 640.0f && xy[1] >= 0.0f && xy[1] <= 480.0f)
            g_artePlace[0] = xy[0], g_artePlace[1] = xy[1];
    }
    if (const char *size = std::getenv("PS2X_BATTLE_SUBS_SIZE"); size && std::atoi(size) >= 10 && std::atoi(size) <= 30)
        g_textSize = static_cast<uint32_t>(std::atoi(size));
    if (const char *late = std::getenv("PS2X_BATTLE_SUBS_LATE"); late && std::strcmp(late, "0") == 0)
        g_lateOn = false;
    if (const char *fade = std::getenv("PS2X_BATTLE_SUBS_FADE"); (fade && std::strcmp(fade, "0") == 0) || !g_plain)
        g_fadeOn = false;
    if (g_lateOn || g_fadeOn)
    {
        g_nodeDrawGame = runtime.lookupFunction(kNodeDraw);
        if (!g_nodeDrawGame || g_nodeDrawGame == &nodeDraw || !runtime.replaceFunction(kNodeDraw, &nodeDraw))
            g_lateOn = g_fadeOn = false;
    }
    if (g_lateOn)
    {
        PS2Runtime::RecompiledFunction *post = btlSlot(kPost);
        if (!post || !*post || *post == &postDraw)
            g_lateOn = false;
        else
        {
            g_postDraw = *post;
            for (uint32_t at = kPost; at < kPostEnd; at += 4u)
                if (PS2Runtime::RecompiledFunction *entry = btlSlot(at); entry && *entry == g_postDraw)
                    *entry = &postDraw;
        }
    }
    g_update = *slot;
    for (uint32_t at = kUpdate; at < kUpdateEnd; at += 4u)
        if (PS2Runtime::RecompiledFunction *entry = btlSlot(at); entry && *entry == g_update)
            *entry = &update;
    const char *log = std::getenv("PS2X_BATTLE_SUBS_LOG");
    g_log = log && std::strcmp(log, "1") == 0;
    g_bound.store(true, std::memory_order_release);
    std::fprintf(stderr, "[subs] %s: %zu line(s), %s\n", modeName(mode), g_table.cues.size(), from);
}

void setLive(int mode)
{
    {
        std::lock_guard<std::mutex> guard(g_stripMutex);
        if (mode == kOff)
            g_talk = {};
        g_mode.store(mode, std::memory_order_relaxed);
    }
    std::fprintf(stderr, "[subs] live: %s%s\n", modeName(mode), available() ? "" : " (no text: no effect)");
}

bool available() { return g_bound.load(std::memory_order_acquire); }
}
