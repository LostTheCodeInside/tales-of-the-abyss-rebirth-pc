#include "party_ai.h"

#include "battle_difficulty.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_save_state.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern const uint32_t g_ps2RecompiledFunctionTableBase_btl;
extern const uint32_t g_ps2RecompiledFunctionTableEnd_btl;
extern PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable_btl[];

// The game lets each of these fighters think once a tick (0x663030): when it stands and its pause is over, it picks an arte
// (0x662160, which asks 0x661760 for one of a kind) and an enemy, and asks for the attack or the cast. We change answers and
// a few fields between those steps, all in the game's RAM, so a save state holds everything:
//
//  think, before    a healer's pause ends when someone it may heal has half their health or less. At 30 % or less the healer
//                   that is free first gets an order for a heal, in the fields the player's own orders use, which also
//                   breaks off a cast. An order of the player replaces ours and is never replaced.
//  pick, after      a heal or a raise goes to somebody nobody else is already healing or raising; a healer keeps TP for a heal;
//                   an attack arte is swapped for one with an element the enemy is weak to, and one the enemy resists is
//                   not used. In a combo the skills Ability Plus (a second base strike) and Super Chain (strikes after an arcane
//                   one) are used, as far as 0x69B310 allows it. An arte that a circle of fonons changes comes first.
//  aim, before      the same choice of element once more, because the enemy is chosen after the arte.
//  think, instead   a few steps into a circle that changes one of its artes, if nobody plays for that circle by hand;
//                   whoever stands in the area of an enemy's spell runs out of it, with the game's own requests. A spell keeps
//                   its place once it has begun; its areas and the ticks to the first hit are in the data the game has read.
//  chain, instead   no next strike of a combo if there is only time left to get out.
//
// The candidates are the artes the character knows and the player left switched on, of the class (spell or strike) the game had
// picked by the Strategy settings. Our picks do not touch the game's random numbers.
namespace toa::party_ai
{
namespace
{
    constexpr uint32_t kThink = TOA_A(0x663030u), kPick = TOA_A(0x661760u), kChain = TOA_A(0x662B30u);
    constexpr uint32_t kAim = TOA_A(0x65A960u), kAimReturn = TOA_A(0x662EA8u); // (fighter, arte): its call with an arte in 0x662D90
    constexpr uint32_t kBattlePtr = TOA_A(0x5D86E0u), kArtePtr = TOA_A(0x5D7BA4u), kItemPtr = TOA_A(0x5D7B70u);

    // the battle (B)
#ifdef TOA_REGION_JP
    constexpr uint32_t kBClock = 0x2244u, kBPhase = 0x2268u, kBStop = 0x227Cu, kBCount = 0x2288u, kBList = 0x228Au, kBMystic = 0x2334u;
    constexpr uint32_t kSpells = 0xC4E6Cu, kSpellSize = 0x24Cu, kSpUse = 0x69u, kFighterSize = 0x2D00u, kLoads = 0xC732Cu;
    constexpr uint32_t kSpLength = 0x66u, kSpStage = 0x68u, kCircles = 0xC89D4u;
#else
    constexpr uint32_t kBClock = 0x224Cu, kBPhase = 0x2270u, kBStop = 0x2284u, kBCount = 0x2290u, kBList = 0x2292u, kBMystic = 0x233Cu;
    constexpr uint32_t kSpells = 0xC4F30u, kSpellSize = 0x250u, kSpUse = 0x6Bu, kFighterSize = 0x2D10u, kLoads = 0xC7430u;
    constexpr uint32_t kSpLength = 0x68u, kSpStage = 0x6Au, kCircles = 0xC8AD8u;
#endif
    constexpr uint32_t kBSeed = 0x2534u, kBCastTimes = 0x5F8u, kFighters = 0x99070u, kFighterCount = 12u, kPartySize = 4u;
    constexpr uint32_t kSpellCount = 16u, kSpCaster = 0xCu, kSpFriend = 0x14u, kSpData = 0x18u, kSpArte = 0x3Cu, kSpPlace = 0x44u, kSpAge = 0x64u;
    constexpr uint32_t kLoadCount = 4u, kLoadSize = 0x238u, kLUse = 0x18u, kLArte = 0x20u, kLCaster = 0x28u; // a cast is done, its spell is read
    constexpr uint32_t kLAreas = 0x230u, kAreaSize = 0xF8u, kAreaMost = 8u, kArAway = 0x38u, kArShape = 0x46u, kArBegin = 0x48u, kArTicks = 0x4Au,
                       kArRadius = 0x4Cu, kArGrowth = 0x58u; // what a spell read hits, one after the other
    // The circles of fonons: a list, its entries in a pool in front of the head. Each points to what the circle holds.
    constexpr uint32_t kCiCount = 32u, kCiSize = 0x20u, kCiData = 8u, kCiKind = 0xDu, kCiPlace = 0x10u, kCiRadius = 0x1Cu, kCdElement = 0x18u,
                       kCdFull = 0x1Bu, kCdTicks = 0x1Cu; // ticks left; below 0: stays
    constexpr uint32_t kBActions = 0x5F4u, kActionSize = 0x1Cu, kActionReach = 0x10u;

    // a fighter
    constexpr uint32_t kFDoes = 4u, kFSave = 0x28u, kFStats = 0x2Cu, kFMore = 0x30u, kFTactics = 0x34u /* aim, artes, style */, kFFriend = 0x3Cu, kFEnemy = 0x40u,
                       kFPerson = 0x48u, kFState = 0x68u, kFRequest = 0x6Au, kFTimer = 0x6Eu, kFItem = 0x224u, kFFlags = 0x246u, kFMode = 0x249u,
                       kFSide = 0x24Au, kFLife = 0x24Bu;
#ifdef TOA_REGION_JP
    constexpr uint32_t kFHeight = 0x27F4u, kFDone = 0x2B2Cu, kFArte = 0x2B34u, kFOrder = 0x2B48u, kFOrderPlace = 0x2B50u, kFOrderPad = 0x2B60u,
                       kFOrderHold = 0x2B64u, kFOrdered = 0x2B6Au, kFBlocked = 0x2B78u, kFPlusUsed = 0x2C4Du, kFWarned = 0x2C4Fu, kFMove = 0x28BCu, kFTurn = 0x28C8u, kFPace = 0x2934u, kFBones = 0x2270u, kFWent = 0x28E4u;
#else
    constexpr uint32_t kFHeight = 0x2804u, kFDone = 0x2B3Cu, kFArte = 0x2B44u, kFOrder = 0x2B58u, kFOrderPlace = 0x2B60u, kFOrderPad = 0x2B70u,
                       kFOrderHold = 0x2B74u, kFOrdered = 0x2B7Au, kFBlocked = 0x2B88u, kFPlusUsed = 0x2C5Du, kFWarned = 0x2C5Fu, kFMove = 0x28CCu, kFTurn = 0x28D8u, kFPace = 0x2944u, kFBones = 0x2280u, kFWent = 0x28F4u /* what it moved in this tick */;
#endif
    constexpr uint32_t kFPlace = kFHeight - 4u;
    // +kFOrderPlace: the action whose place counts, then the place. Ours names an action that does not exist and keeps the tick.
    constexpr uint32_t kOurOrder = 0x50414921u, kFOrderTick = kFOrderPlace + 4u;
    // +kFOrdered: ours, a byte the game leaves unused, so a save state keeps it. The game forgets an order when its cast or strike
    // begins; this says that the player ordered what is running: 0 no, kOrderWaits not begun yet, else the arte.
    constexpr uint8_t kOrderWaits = 0xFFu;
    enum State : uint8_t { Standing = 0u, Runs = 5u, Begins = 8u /* a strike, or the first ticks of a cast */, Casting = 9u, CastBegins = 0x18u, CastHeld = 0x19u };
    enum Does : uint8_t { Free = 1u, Stops = 5u, Acts = 7u /* a strike or a cast */, Walks = 0xEu /* to its enemy */, WalksOff = 0xFu, BacksOff = 0x14u /* slowly, after a combo */ }; // kFDoes
    enum Ask : uint8_t { AskRun = 3u, AskStop = 4u, AskGuard = 10u, AskAttack = 0x20u };                                             // kFRequest

    // its character's record, and the other blocks
    constexpr uint32_t kSHp = 4u, kSTp = 8u, kSMaxHp = 0xCu, kSMaxTp = 0x10u; // kFStats
    constexpr uint32_t kRItem = 0x8Eu, kRList = 0xA8u, kRKnown = 0xACu, kROn = 0xB0u, kRSkills = 0x11Cu, kMagicGuard = 4u, kAbilityPlus = 0x4Cu, kSuperChain = 0x51u;
    constexpr uint32_t kMStatus = 0x58u, kMStatusMore = 0x60u, kMStatusLast = 0x70u, kMResist = 0x38u; // resist: from element 1, below 0 = weak
    constexpr uint32_t kMSpeed = 0x88u, kMSpeedMore = 0xD0u;
    constexpr uint32_t kNoArtes = 0x10u, kNoHeal = 0x40u, kSlow = 0x20000u; // status
    constexpr uint32_t kItemList = 0xCu, kItemSize = 0x3Cu, kIEffects = 0x2Cu, kIPercent = 0x30u, kSavesTp = 0x4000000u;

    // an arte
    constexpr uint32_t kArteSize = 0x3Cu, kArteCount = 255u, kACost = 0x10u, kAElement = 0x12u, kACircle = 0x13u /* the element that changes it */, kAAction = 0x14u, kAChanged = 0x18u, kAFlags = 0x1Cu, kAStatus = 0x24u;
    enum ArteFlag : uint32_t
    {
        Loads = 1u, Base = 4u, Arcane = 0x10u, MysticArte = 0x20u, Spell = 0x80u, Attack = 0x100u, Heal = 0x200u, Support = 0x400u, Raise = 0x800u,
        OnEnemy = 1u << 13, OnFriend = 1u << 14, OnAll = 3u << 21, Changed = 0x2000000u /* by a field of fonons */, StrikeChanges = 0x4000000u,
    };
    // Artes with conditions of their own in 0x661760, or that are more than an attack or a heal: left to the game.
    constexpr uint32_t kSpecial[] = {0x2Cu, 0x2Du, 0x2Eu, 0x2Fu, 0x36u, 0x50u, 0x90u, 0xBCu, 0xC0u, 0xC8u, 0xCEu, 0xEEu};
    // What 0x661760 is asked for.
    enum Want : uint32_t { WantRaise = 2u, WantAttack = 0x10u, WantHeal = 0x20u, WantSupport = 0x40u };

    // the player's Strategy settings (kFTactics)
    enum { TacticAim, TacticArtes, TacticStyle };
    constexpr uint8_t kArtesNever = 7u, kStyleNothing = 1u, kStyleHeal = 5u;

    constexpr int kUrgent = 30;       // % of health
    constexpr int kHeal = 50, kHealStyle = 75; // the game's own bounds
    constexpr uint32_t kAlmostCast = 20u; // ticks left: such a cast is not broken off
    constexpr uint32_t kOrderTicks = 120u;
    constexpr uint32_t kSooner = 60u; // ticks: a heal that is this much later than ours is no help for somebody in danger

    constexpr int kFirstHit = 10;     // ticks from the time the game itself warns the spell's target to the first hit: 10 to 17 with the 12 seen
    constexpr int kStrikeTicks = 45;  // a strike that begins now is over after about so many
    constexpr int kGuardTicks = 10;   // before the hit; the guard itself lasts 60
    constexpr int kMayFall = 35;      // % of health: the hit would probably be the last
    constexpr int kLong = 40;         // ticks: a spell that hits this long hits again and again, which nobody survives who stays
    constexpr float kSway = 10.f, kNearby = 80.f, kArena = 900.f;

    constexpr float kStep = 300.f;        // so far a circle may be away
    constexpr float kEdge = 25.f;         // so far inside its edge
    constexpr float kFromEnemy = 250.f;   // a caster does not go closer to one
    constexpr uint32_t kStepTicks = 60u, kStepAgain = 300u; // it gives up; the time from one step to the next
    constexpr int kLoadTicks = 60;        // from the end of a cast to its change, at most
    constexpr int kTpBound[] = {0, 25, 25, 50, 50, 75, 75, 100}; // by TacticArtes, as 0x662D90 has it: % of TP from which it uses artes

    PS2Runtime::RecompiledFunction g_think = nullptr, g_pick = nullptr, g_aim = nullptr, g_chain = nullptr;

    // --- the game's RAM: every address is cut to it --------------------------------------------------------------------
    uint8_t *g_mem = nullptr;
    template <class T> T get(uint32_t a)
    {
        T v{};
        std::memcpy(&v, g_mem + (a & PS2_RAM_MASK & ~uint32_t{sizeof(T) - 1u}), sizeof v);
        return v;
    }
    template <class T> void put(uint32_t a, T v) { std::memcpy(g_mem + (a & PS2_RAM_MASK & ~uint32_t{sizeof(T) - 1u}), &v, sizeof v); }
    uint32_t rd(uint32_t a) { return get<uint32_t>(a); }
    uint8_t rd8(uint32_t a) { return get<uint8_t>(a); }

    // --- the fight -----------------------------------------------------------------------------------------------------
    uint32_t battle() { return rd(kBattlePtr) & PS2_RAM_MASK; }
    uint32_t fighter(uint32_t i) { return battle() + kFighters + i * kFighterSize; }
    bool isFighter(uint32_t f)
    {
        const uint32_t at = (f & PS2_RAM_MASK) - battle() - kFighters;
        return at < kFighterCount * kFighterSize && at % kFighterSize == 0u;
    }
    uint32_t partyCount() { return std::min<uint32_t>(rd8(battle() + kBCount), kPartySize); }
    uint32_t member(uint32_t i) { return fighter(std::min<uint32_t>(rd8(battle() + kBList + i), kFighterCount - 1u)); }
    bool ours(uint32_t f) { return (rd8(f + kFMode) & 7u) == 2u && (rd8(f + kFSide) & 3u) == 0u; } // played by the computer, on the player's side
    bool alive(uint32_t f) { return rd8(f + kFLife) > 2u; }
    bool standing(uint32_t f) { return rd8(f + kFState) == Standing; }
    bool casting(uint32_t f)
    {
        const uint8_t s = rd8(f + kFState);
        return s == Casting || s == CastBegins || s == CastHeld;
    }
    uint32_t status(uint32_t f, bool all)
    {
        const uint32_t m = rd(f + kFMore);
        return rd(m + kMStatus) | rd(m + kMStatusMore) | (all ? rd(m + kMStatusLast) : 0u);
    }
    int health(uint32_t f) // % as the game has it
    {
        const uint32_t s = rd(f + kFStats);
        const int64_t now = get<int32_t>(s + kSHp), most = get<int32_t>(s + kSMaxHp);
        return most > 0 ? static_cast<int>(now * 100 / most) : 0;
    }
    int tp(uint32_t f) { return get<int32_t>(rd(f + kFStats) + kSTp); }

    // --- artes ---------------------------------------------------------------------------------------------------------
    uint32_t arteAt(uint32_t id) { return rd(kArtePtr) + id * kArteSize; }
    uint32_t idOf(uint32_t arte) // 0: not an entry of the table
    {
        const uint32_t at = (arte & PS2_RAM_MASK) - (rd(kArtePtr) & PS2_RAM_MASK);
        return at < kArteCount * kArteSize && at % kArteSize == 0u ? at / kArteSize : 0u;
    }
    uint32_t flagsOf(uint32_t id) { return rd(arteAt(id) + kAFlags); }
    bool special(uint32_t id) { return std::find(std::begin(kSpecial), std::end(kSpecial), id) != std::end(kSpecial); }
    int costOf(uint32_t f, uint32_t id) // 0x289BC0
    {
        const int cost = rd8(arteAt(id) + kACost);
        const uint32_t item = get<uint16_t>(rd(f + kFSave) + kRItem);
        if (item == 0u)
            return cost;
        const uint32_t entry = rd(rd(kItemPtr) + kItemList) + item * kItemSize;
        return (rd(entry + kIEffects) & kSavesTp) != 0u ? cost - cost * rd8(entry + kIPercent) / 100 : cost;
    }
    uint32_t castTicks(uint32_t id)
    {
        const uint32_t action = rd(arteAt(id) + kAAction);
        return action >= 200u && action < 300u ? get<uint16_t>(rd(battle() + kBCastTimes) + (action - 200u) * 0xCu) : 0u;
    }
    uint32_t castLeft(uint32_t f) { return static_cast<uint32_t>(std::max<int>(get<int16_t>(f + kFTimer), 0)); }
    bool skill(uint32_t f, uint32_t n) { return (rd8(rd(f + kFSave) + kRSkills + n / 8u) >> (n & 7u) & 1u) != 0u; }
    // The artes this fighter knows, the player left on and nothing blocks.
    template <class F> void eachArte(uint32_t f, F &&use)
    {
        const uint32_t save = rd(f + kFSave), list = rd(save + kRList), usable = rd(save + kRKnown) & rd(save + kROn) & ~rd(f + kFBlocked);
        for (uint32_t i = 0u, n = std::min(rd(list), 32u); i < n; ++i)
            if (const uint32_t id = rd(list + 4u + i * 4u); (usable >> i & 1u) != 0u && id != 0u && id < kArteCount && !special(id))
                use(id);
    }
    int resist(uint32_t enemy, uint32_t id) // %, below 0: weak
    {
        const uint32_t element = rd8(arteAt(id) + kAElement);
        return element == 0u || element > 8u ? 0 : get<int32_t>(rd(enemy + kFMore) + kMResist + element * 4u);
    }

    // One of the noted artes, by the game's random state without a throw of its dice.
    struct Choice
    {
        uint32_t id[32], n = 0u;
        void add(uint32_t v)
        {
            if (n < std::size(id))
                id[n++] = v;
        }
        [[nodiscard]] uint32_t pick(uint32_t f) const { return n == 0u ? 0u : id[any(f, 0u) % n]; }
        static uint32_t any(uint32_t f, uint32_t what)
        {
            uint32_t h = (rd(battle() + kBSeed) + (f - battle()) * 31u + what * 0x2545F491u) * 0x9E3779B1u;
            h ^= h >> 15;
            return h * 0x85EBCA77u >> 16;
        }
    };

    // --- healing -------------------------------------------------------------------------------------------------------
    struct Heals
    {
        uint32_t fastest = 0u, fastestAll = 0u;
        int cheapest = 0, dearest = 0; // TP
    };
    bool isHeal(uint32_t id)
    {
        const uint32_t v = flagsOf(id);
        return (v & Heal) != 0u && (v & OnFriend) != 0u && (v & MysticArte) == 0u && !special(id);
    }
    Heals healsOf(uint32_t f, int most) // those that cost at most this
    {
        Heals h;
        eachArte(f, [&](uint32_t id) {
            const int cost = isHeal(id) ? costOf(f, id) : 0;
            if (cost <= 0 || cost > most)
                return;
            h.cheapest = h.cheapest == 0 ? cost : std::min(h.cheapest, cost);
            h.dearest = std::max(h.dearest, cost);
            uint32_t &best = (flagsOf(id) & OnAll) != 0u ? h.fastestAll : h.fastest;
            if (best == 0u || castTicks(id) < castTicks(best) || (castTicks(id) == castTicks(best) && cost < costOf(f, best)))
                best = id;
        });
        return h;
    }
    // A healer does not go below this for anything else: its dearest heal, or a third of all its TP if that is less.
    int reserve(uint32_t f)
    {
        const int dearest = healsOf(f, 9999).dearest;
        return std::min(dearest, get<int32_t>(rd(f + kFStats) + kSMaxTp) / 3);
    }
    // Is somebody other than f on the way to do this (a heal, a raise) for the person, with a cast that ends within so many ticks?
    bool served(uint32_t person, uint32_t f, uint32_t kind, uint32_t within = ~0u)
    {
        const auto does = [&](uint32_t id, uint32_t whom) {
            const uint32_t v = id != 0u && id < kArteCount ? flagsOf(id) : 0u;
            return (v & kind) != 0u && id != 0x36u && ((v & OnAll) != 0u || (whom & PS2_RAM_MASK) == person);
        };
        const uint32_t n = partyCount();
        for (uint32_t i = 0u; i < n; ++i)
        {
            const uint32_t m = member(i);
            if (m == f || !alive(m))
                continue;
            if (const uint32_t order = rd(m + kFOrder); order != 0u && rd(m + kFPerson) != 0u && does(order, rd(m + kFPerson)) && castTicks(order) <= within)
                return true;
            if (casting(m) || rd8(m + kFState) == Begins || (standing(m) && (rd8(m + kFRequest) & AskAttack) != 0u))
                if (const uint32_t id = idOf(rd(m + kFArte)); does(id, rd(m + kFFriend)) && (casting(m) ? castLeft(m) : castTicks(id)) <= within)
                    return true;
        }
        const uint32_t spells = battle() + kSpells;
        for (uint32_t i = 0u; i < kSpellCount; ++i)
            if (const uint32_t s = spells + i * kSpellSize; (rd8(s + kSpUse) & 0x40u) != 0u && isFighter(rd(s + kSpCaster)) &&
                                                            (rd8(rd(s + kSpCaster) + kFSide) & 3u) == 0u && does(idOf(rd(s + kSpArte)), rd(s + kSpFriend)))
                return true;
        // The cast is over, the spell not there yet (about 60 ticks): the caster itself may think again before it is.
        const uint32_t loads = battle() + kLoads;
        for (uint32_t i = 0u; i < kLoadCount; ++i)
            if (const uint32_t l = loads + i * kLoadSize, by = rd(l + kLCaster); (rd8(l + kLUse) & 1u) != 0u && isFighter(by) && (rd8(by + kFSide) & 3u) == 0u &&
                                                                                 does(idOf(rd(l + kLArte)), rd(by + kFFriend)))
                return true;
        return false;
    }
    uint32_t quickest(const Heals &h) { return h.fastest == 0u || (h.fastestAll != 0u && castTicks(h.fastestAll) < castTicks(h.fastest)) ? h.fastestAll : h.fastest; }
    int healBound(uint32_t f) { return rd8(f + kFTactics + TacticStyle) == kStyleHeal ? kHealStyle : kHeal; }
    // The one with the least health at or below the bound whom nobody else is healing; 0: none.
    uint32_t worst(uint32_t f, int bound, uint32_t *others = nullptr)
    {
        uint32_t found = 0u, soon = 0u;
        const uint32_t n = partyCount();
        for (uint32_t i = 0u; i < n; ++i)
        {
            const uint32_t m = member(i);
            const int h = health(m);
            if (!alive(m) || h > bound || (found != 0u && h >= health(found) && !others) || (status(m, false) & kNoHeal) != 0u)
                continue;
            if (h <= kUrgent && soon == 0u)
                soon = castTicks(quickest(healsOf(f, tp(f)))) + kSooner;
            if (served(m, f, Heal, h <= kUrgent ? soon : ~0u))
                continue;
            if (others)
                ++*others;
            if (found == 0u || h < health(found))
                found = m;
        }
        return found;
    }

    // May this fighter think of an arte at all, as 0x663030 and 0x662160 have it? They let an order through regardless.
    bool mayUseArtes(uint32_t f)
    {
        return alive(f) && (rd8(f + kFFlags) & 2u) == 0u && rd8(f + kFItem) == 0u && rd8(f + kFTactics + TacticStyle) != kStyleNothing &&
               rd8(f + kFTactics + TacticArtes) != kArtesNever && (status(f, true) & kNoArtes) == 0u;
    }
    // Does it do what the player ordered? That is never broken off. A cast keeps the mark if the game changes its arte on the way.
    bool ordered(uint32_t f)
    {
        const uint8_t mark = rd8(f + kFOrdered);
        return mark != 0u && rd8(f + kFDoes) == Acts && (casting(f) || mark == kOrderWaits || mark == idOf(rd(f + kFArte)));
    }
    void markOrder(uint32_t f) // once a tick, before anything else
    {
        const uint8_t was = rd8(f + kFOrdered);
        const uint8_t now = rd(f + kFOrder) != 0u ? (rd(f + kFOrderPlace) != kOurOrder ? kOrderWaits : uint8_t{0u})
                            : ordered(f)          ? static_cast<uint8_t>(idOf(rd(f + kFArte)))
                                                  : uint8_t{0u};
        if (now != was)
            put<uint8_t>(f + kFOrdered, now);
    }
    // How soon could it begin a heal? 0 now, 1 after breaking off a cast, 2 after a strike or for a slow heal, 3 not at all.
    int healerRank(uint32_t f)
    {
        if (!ours(f) || !mayUseArtes(f) || rd(f + kFOrder) != 0u || ordered(f))
            return 3;
        const uint32_t quick = quickest(healsOf(f, tp(f)));
        if (quick == 0u)
            return 3;
        if (standing(f))
            return 0;
        if (!casting(f))
            return 2;
        const uint32_t left = castLeft(f), running = flagsOf(idOf(rd(f + kFArte)));
        if ((running & (Raise | MysticArte)) != 0u || (left > 0u && left <= kAlmostCast))
            return 3;
        return (running & Heal) == 0u ? 1 : left > castTicks(quick) + kSooner ? 2 : 3;
    }
    bool firstHealer(uint32_t f)
    {
        const int rank = healerRank(f);
        if (rank == 3)
            return false;
        const uint32_t n = partyCount();
        for (uint32_t i = 0u; i < n; ++i)
            if (const uint32_t m = member(i); m != f)
                if (const int other = healerRank(m); other < rank || (other == rank && m < f))
                    return false;
        return true;
    }
    void dropOrder(uint32_t f)
    {
        put<uint32_t>(f + kFOrder, 0u);
        put<uint32_t>(f + kFPerson, 0u);
        put<uint32_t>(f + kFOrderPlace, 0u);
    }
    void care(uint32_t f) // before it thinks
    {
        const uint32_t b = battle();
        if (const uint32_t order = rd(f + kFOrder); order != 0u)
        {
            if (rd(f + kFOrderPlace) != kOurOrder)
                return; // the player's
            const uint32_t person = rd(f + kFPerson);
            if (!isFighter(person) || !alive(person) || health(person) > healBound(f) || order >= kArteCount || tp(f) < costOf(f, order) || !mayUseArtes(f) ||
                rd(b + kBClock) - rd(f + kFOrderTick) > kOrderTicks)
                dropOrder(f);
            return;
        }
        bool hurt = false;
        const int bound = healBound(f);
        const uint32_t n = partyCount();
        for (uint32_t i = 0u; i < n && !hurt; ++i)
            hurt = alive(member(i)) && health(member(i)) <= bound;
        if (!hurt || rd(b + kBPhase) != 2u || rd(b + kBMystic) != 0u || (rd(b + kBStop) & 0x100u) != 0u || !firstHealer(f))
            return;
        uint32_t urgent = 0u;
        if (const uint32_t person = worst(f, kUrgent, &urgent); person != 0u)
        {
            const Heals h = healsOf(f, tp(f));
            const bool all = h.fastestAll != 0u && (urgent > 1u || h.fastest == 0u);
            put<uint32_t>(f + kFOrder, all ? h.fastestAll : h.fastest);
            put<uint32_t>(f + kFPerson, person);
            put<uint32_t>(f + kFOrderPlace, kOurOrder);
            put<uint32_t>(f + kFOrderTick, rd(b + kBClock));
            put<uint32_t>(f + kFOrderPad, 0u);
            put<uint32_t>(f + kFOrderHold, 0u);
        }
        else if (standing(f) && get<int16_t>(f + kFTimer) > 0 && worst(f, bound) != 0u)
            put<int16_t>(f + kFTimer, 0);
    }

    // --- picks ---------------------------------------------------------------------------------------------------------
    // Can it stand in for a pick of the game? Not a Mystic Arte, nothing a field of fonons made, no strike that needs a free place.
    bool plainAttack(uint32_t id)
    {
        const uint32_t v = flagsOf(id);
        return (v & Attack) != 0u && (v & OnEnemy) != 0u && (v & (MysticArte | Changed)) == 0u && ((v & Spell) != 0u || (v & Loads) == 0u);
    }
    // The game's arte or a better one against this enemy; 0: the enemy resists all there is.
    uint32_t byElement(uint32_t f, uint32_t enemy, uint32_t id, bool combo)
    {
        if (!isFighter(enemy) || (rd8(enemy + kFSide) & 3u) != 1u || special(id) || !plainAttack(id))
            return id;
        const int now = resist(enemy, id);
        if (now < 0)
            return id;
        const uint32_t v = flagsOf(id), tier = v & (Base | Arcane), have = status(f, true);
        const int most = tp(f) - reserve(f);
        Choice weak, weakTier, plain, plainTier;
        eachArte(f, [&](uint32_t other) {
            const uint32_t o = flagsOf(other);
            const bool same = (o & (Base | Arcane)) == tier;
            const int r = resist(enemy, other);
            if (other == id || !plainAttack(other) || ((o ^ v) & Spell) != 0u || r > 0 || (r == 0 && now == 0) || ((v & Spell) == 0u && !same) ||
                costOf(f, other) > most || (combo && (rd(arteAt(other) + kAStatus) & have) != 0u))
                return;
            (r < 0 ? weak : plain).add(other);
            if (same)
                (r < 0 ? weakTier : plainTier).add(other);
        });
        for (const Choice *c : {&weakTier, &weak, &plainTier, &plain})
            if (c->n != 0u)
                return c->pick(f);
        return now > 0 ? 0u : id;
    }
    // Half the width of a fighter as the game's own hit test has it: the widest of the spheres on its bones.
    float bodyOf(uint32_t f)
    {
        uint32_t widest = 0u;
        const uint32_t count = std::min(rd(f + kFBones + 0x280u), 0x50u);
        for (uint32_t i = 0u; i < count; ++i)
            if (const uint32_t v = rd(f + kFBones + 0x140u + i * 4u); (v & 0x300u) != 0u)
                widest = std::max(widest, v & 0xFFu);
        const float body = static_cast<float>(widest) * 10.f * get<float>(rd(f + kFMore) + kMSpeedMore);
        return (body >= 1.f && body <= 150.f ? body : 60.f) + kSway;
    }

    // --- circles of fonons -----------------------------------------------------------------------------------------------
    struct Ring
    {
        float x, z, radius;
        uint32_t element;
        int ticks; // left; below 0: stays
        bool good; // it changes artes, and nobody plays for it by hand
        bool holds(float px, float pz) const { return std::hypot(px - x, pz - z) <= radius; }
    };
    struct Rings
    {
        Ring all[kCiCount];
        uint32_t n = 0u;
        const Ring *at(float x, float z) const // the first one counts, as in 0x69ECB0
        {
            for (uint32_t i = 0u; i < n; ++i)
                if (all[i].holds(x, z))
                    return all[i].good ? &all[i] : nullptr;
            return nullptr;
        }
    };
    // Does somebody play by hand who stands in it or is on the way to it?
    bool taken(const Ring &r)
    {
        const uint32_t n = partyCount();
        for (uint32_t i = 0u; i < n; ++i)
        {
            const uint32_t m = member(i);
            if ((rd8(m + kFMode) & 7u) >= 2u || !alive(m))
                continue;
            const float dx = r.x - get<float>(m + kFPlace), dz = r.z - get<float>(m + kFPlace + 8u), away = std::hypot(dx, dz);
            if (!(away > r.radius + kEdge))
                return true;
            const float ux = get<float>(m + kFWent), uz = get<float>(m + kFWent + 8u), pace = std::hypot(ux, uz);
            if (rd8(m + kFDoes) != Acts && pace > 1.f && away < r.radius + 2.f * kStep && (dx * ux + dz * uz) > 0.f &&
                std::fabs(dx * uz - dz * ux) <= (r.radius + kEdge) * pace)
                return true;
        }
        return false;
    }
    Rings rings()
    {
        Rings r;
        const uint32_t b = battle(), head = b + kCircles, pool = head - kCiCount * kCiSize;
        if (rd(b + kBPhase) != 2u || rd(b + kBMystic) != 0u)
            return r;
        for (uint32_t c = rd(head) & PS2_RAM_MASK, k = 0u; k < kCiCount && c - pool < kCiCount * kCiSize && (c - pool) % kCiSize == 0u; c = rd(c) & PS2_RAM_MASK, ++k)
        {
            const uint32_t data = rd(c + kCiData);
            Ring v{get<float>(c + kCiPlace), get<float>(c + kCiPlace + 8u), get<float>(c + kCiRadius), rd8(data + kCdElement), get<int32_t>(data + kCdTicks), false};
            if (rd8(c + kCiKind) != 2u || !(std::fabs(v.x) < 4000.f && std::fabs(v.z) < 4000.f && v.radius > 0.f && v.radius < 4000.f))
                continue;
            v.good = rd8(data + kCdFull) != 0u && v.ticks != 0 && !taken(v);
            r.all[r.n++] = v;
        }
        return r;
    }
    // What the arte turns into in a circle of this element, 0: it does not (0x67B8E0; 5 is for 3 and 4, 6 for 1 and 2).
    uint32_t changed(uint32_t id, uint32_t element)
    {
        const uint32_t arte = arteAt(id), want = rd8(arte + kACircle), into = rd(arte + kAChanged);
        if (into == 0u || into >= kArteCount || want == 0u || (rd(arte + kAFlags) & (Spell | StrikeChanges)) == 0u || (flagsOf(into) & Attack) == 0u)
            return 0u;
        return element == want || (element == 5u && (want == 3u || want == 4u)) || (element == 6u && (want == 1u || want == 2u)) ? into : 0u;
    }
    struct Spot
    {
        float x, z;
    };
    Spot placeOf(uint32_t f) { return {get<float>(f + kFPlace), get<float>(f + kFPlace + 8u)}; }
    // Where a strike begins if he sets out from here: he walks up to its reach, measured from body to body.
    Spot strikesAt(uint32_t f, uint32_t enemy, uint32_t id, Spot from)
    {
        const Spot e = placeOf(enemy);
        const float dx = e.x - from.x, dz = e.z - from.z, away = std::hypot(dx, dz);
        const float reach = get<float>(rd(rd(battle() + kBActions) + rd(arteAt(id) + kAAction) * kActionSize + kActionReach) + 0x10u);
        const float walk = away - (reach >= 0.f && reach < 4000.f ? reach : 0.f) - bodyOf(f) - bodyOf(enemy) + 2.f * kSway;
        if (!(walk > 0.f && away > 1.f))
            return from;
        return {from.x + dx / away * walk, from.z + dz / away * walk};
    }
    bool mayLoad() // a changed strike needs one of the first three places to load its picture
    {
        for (uint32_t i = 0u; i + 1u < kLoadCount; ++i)
            if ((rd8(battle() + kLoads + i * kLoadSize + kLUse) & 1u) == 0u)
                return true;
        return false;
    }
    // Would this arte change if he used it from here against this enemy? -1 no, else 1, or 2 if the enemy is weak to it.
    int gains(const Rings &r, uint32_t f, uint32_t enemy, uint32_t id, Spot from, bool walks)
    {
        const bool spell = (flagsOf(id) & Spell) != 0u;
        const Spot at = spell || !walks ? from : strikesAt(f, enemy, id, from);
        const Ring *c = r.at(at.x, at.z);
        uint32_t into = c ? changed(id, c->element) : 0u;
        if (into == 0u && spell && resist(enemy, id) <= 0) // or in the circle its enemy stands in, when the cast is over
        {
            const Spot e = placeOf(enemy);
            c = r.at(e.x, e.z);
            into = c && (c->ticks < 0 || c->ticks > static_cast<int>(castTicks(id)) + kLoadTicks) ? changed(id, c->element) : 0u;
        }
        return into == 0u || resist(enemy, into) > 0 ? -1 : resist(enemy, into) < 0 ? 2 : 1;
    }
    // An arte of this class that a circle changes now; 0: none.
    uint32_t byCircle(uint32_t f, uint32_t enemy, uint32_t spell, uint32_t kinds, bool combo, uint32_t running = 0u)
    {
        const Rings r = rings();
        if (r.n == 0u || !isFighter(enemy) || (rd8(enemy + kFSide) & 3u) != 1u || (spell == 0u && !mayLoad()))
            return 0u;
        const uint32_t have = status(f, true);
        const int most = tp(f) - reserve(f);
        const Spot here = placeOf(f);
        Choice weak, plain;
        eachArte(f, [&](uint32_t id) {
            const uint32_t v = flagsOf(id);
            if (id == running || !plainAttack(id) || (v & Spell) != spell || (combo && ((v & kinds) == 0u || (rd(arteAt(id) + kAStatus) & have) != 0u)) || costOf(f, id) > most)
                return;
            if (const int g = gains(r, f, enemy, id, here, !combo); g > 0)
                (g > 1 ? weak : plain).add(id);
        });
        return weak.n != 0u ? weak.pick(f) : plain.pick(f);
    }

    // --- combos --------------------------------------------------------------------------------------------------------
    // The next strike with an arte. `next`: the game's pick, which is a base one first, an arcane one after it, and then nothing.
    // 0x69B310 lets a base one follow a base one once with Ability Plus, and anything but an arcane one follow an arcane one with
    // Super Chain: so base-base-arcane, base-arcane-base, arcane-base-base with both, arcane-base with Super Chain alone.
    uint32_t inCombo(uint32_t f, uint32_t enemy, uint32_t next)
    {
        const uint32_t running = idOf(rd(f + kFArte)), v = running != 0u ? flagsOf(running) : 0u, done = get<uint16_t>(f + kFDone) & 0xF0u;
        const bool first = done == 0u, hadBase = (done & 0x10u) != 0u, hadArcane = (done & 0x20u) != 0u;
        if ((done & 0xC0u) != 0u || get<float>(f + kFHeight) > 0.1f || !isFighter(enemy) || (rd8(enemy + kFSide) & 3u) != 1u ||
            (!first && ((v & (hadArcane ? Base | Arcane : Base)) == 0u || (v & (Spell | Changed | MysticArte)) != 0u)))
            return next;
        const bool super = skill(f, kSuperChain), plus = skill(f, kAbilityPlus) && rd8(f + kFPlusUsed) == 0u;
        const bool base = (!hadBase || plus) && (!hadArcane || super), arcane = !hadArcane;
        if (const uint32_t id = byCircle(f, enemy, 0u, (base ? Base : 0u) | (arcane ? Arcane : 0u), true, first ? 0u : running); id != 0u)
            return id;
        const uint32_t any = Choice::any(f, 1u + done);
        uint32_t kind = 0u; // the game's own
        if (first)
            kind = super && next != 0u && plainAttack(next) && any % (plus ? 3u : 2u) == 0u ? uint32_t{Arcane} : 0u;
        else if (hadBase && base)
            kind = !hadArcane && super && next != 0u && any % 2u == 0u ? 0u : uint32_t{Base};
        if (kind == 0u)
            return next;
        const uint32_t have = status(f, true);
        const int most = tp(f) - reserve(f) - (next != 0u ? costOf(f, next) : 0);
        Choice weak, plain;
        eachArte(f, [&](uint32_t id) {
            const uint32_t o = flagsOf(id);
            if ((!first && id == running) || !plainAttack(id) || (o & kind) == 0u || (o & Spell) != 0u || resist(enemy, id) > 0 || costOf(f, id) > most ||
                (rd(arteAt(id) + kAStatus) & have) != 0u)
                return;
            (resist(enemy, id) < 0 ? weak : plain).add(id);
        });
        const uint32_t mine = weak.n != 0u ? weak.pick(f) : plain.pick(f);
        return mine != 0u ? mine : next;
    }
    uint32_t forFriend(uint32_t f, uint32_t want, uint32_t id) // heal or raise
    {
        const uint32_t kind = (want & WantRaise) != 0u ? Raise : Heal;
        if (kind == Raise)
        {
            bool alone = true;
            uint32_t free = 0u;
            const uint32_t n = partyCount(), first = rd(f + kFFriend) & PS2_RAM_MASK;
            for (uint32_t i = 0u; i < n; ++i)
            {
                const uint32_t m = member(i);
                alone = alone && (m == f || !alive(m));
                if (rd8(m + kFLife) == 2u && (free == 0u || m == first) && !served(m, f, Raise))
                    free = m;
            }
            // Not with the last TP while others still stand: whoever gets up would fall again unhealed.
            if (free == 0u || (!alone && tp(f) - costOf(f, id) < healsOf(f, 9999).cheapest))
                return 0u;
            put<uint32_t>(f + kFFriend, free);
            return id;
        }
        uint32_t hurt = 0u;
        const uint32_t person = worst(f, healBound(f), &hurt);
        if (person == 0u)
            return 0u;
        put<uint32_t>(f + kFFriend, person);
        // The slow heals leave the one who needs it, and the healer, without help for too long.
        const Heals h = healsOf(f, tp(f));
        const uint32_t quick = hurt > 1u && h.fastestAll != 0u ? h.fastestAll : h.fastest;
        return quick != 0u && isHeal(id) && castTicks(id) * 2u > castTicks(quick) * 3u ? quick : id;
    }
    uint32_t better(uint32_t f, uint32_t enemy, uint32_t want, bool combo, uint32_t id)
    {
        if ((want & WantAttack) != 0u)
        {
            if (combo)
            {
                if (const uint32_t mine = inCombo(f, enemy, id); mine != id)
                    return mine;
            }
            else if (id != 0u && plainAttack(id) && !special(id))
                if (const uint32_t mine = byCircle(f, enemy, flagsOf(id) & Spell, 0u, false); mine != 0u)
                    return mine;
            if (id != 0u)
                id = byElement(f, enemy, id, combo);
        }
        if (id == 0u || special(id))
            return id;
        if ((want & (WantRaise | WantHeal)) != 0u)
            return forFriend(f, want, id);
        if ((want & (WantAttack | WantSupport)) != 0u && tp(f) - costOf(f, id) < reserve(f))
            return 0u;
        return id;
    }

    // --- the spells of the enemy ---------------------------------------------------------------------------------------
    struct Danger
    {
        float x, z, first, most; // the place, how far it reaches at the first hit and later
        int hit, over;           // ticks from now: the first hit, the end
        bool square;             // the game tests a square along the axes, else a circle
        float away(float px, float pz) const { return square ? std::max(std::fabs(px - x), std::fabs(pz - z)) : std::hypot(px - x, pz - z); }
        // From (px, pz) straight on along (ux, uz): how far to where it reaches no more.
        float out(float px, float pz, float ux, float uz, float reach) const
        {
            const float dx = px - x, dz = pz - z, along = dx * ux + dz * uz;
            if (away(px, pz) >= reach)
                return 0.f;
            if (!square)
                return std::sqrt(along * along - dx * dx - dz * dz + reach * reach) - along;
            const auto side = [reach](float at, float way) { return std::fabs(way) < 0.01f ? 1.e6f : (reach - (way > 0.f ? at : -at)) / std::fabs(way); };
            return std::min(side(dx, ux), side(dz, uz));
        }
    };
    template <class F> void eachDanger(F &&use)
    {
        const uint32_t spells = battle() + kSpells, loads = battle() + kLoads;
        for (uint32_t i = 0u; i < kSpellCount; ++i)
        {
            const uint32_t s = spells + i * kSpellSize;
            if ((rd8(s + kSpUse) & 0x40u) == 0u || rd8(s + kSpStage) != 1u)
                continue;
            const uint32_t by = rd(s + kSpCaster), id = idOf(rd(s + kSpArte)), data = (rd(s + kSpData) & PS2_RAM_MASK) - loads;
            if (!isFighter(by) || (rd8(by + kFSide) & 3u) != 1u || id == 0u || (flagsOf(id) & Attack) == 0u || data >= kLoadCount * kLoadSize ||
                data % kLoadSize != 0u)
                continue;
            Danger d{get<float>(s + kSpPlace), get<float>(s + kSpPlace + 8u), 0.f, 0.f, 0, 0, false};
            const uint32_t areas = rd(loads + data + kLAreas), action = rd(arteAt(id) + kAAction);
            int lasts = 0;
            for (uint32_t k = 0u; k < kAreaMost && areas != 0u; ++k)
            {
                const uint32_t a = areas + k * kAreaSize;
                const int begin = get<uint16_t>(a + kArBegin), ticks = get<uint16_t>(a + kArTicks);
                const float radius = get<float>(a + kArRadius) + std::hypot(get<float>(a + kArAway), get<float>(a + kArAway + 8u));
                const float grown = radius + std::max(get<float>(a + kArGrowth), 0.f) * static_cast<float>(ticks);
                if (rd8(a + kArShape) > 1u || ticks == 0 || ticks > 600 || begin > 600 || !(radius >= 1.f && radius <= 2000.f) || !(grown <= 4000.f))
                    break; // the end of the list has no mark
                d.first = std::max(d.first, radius);
                d.most = std::max(d.most, grown);
                d.square = d.square || rd8(a + kArShape) == 0u;
                lasts += begin + ticks;
            }
            if (lasts == 0 || action < 200u || action >= 300u || !(std::fabs(d.x) < 4000.f && std::fabs(d.z) < 4000.f))
                continue;
            const int age = get<int16_t>(s + kSpAge);
            d.hit = get<uint16_t>(rd(battle() + kBCastTimes) + (action - 200u) * 0xCu + 8u) + kFirstHit - age;
            d.over = std::min(get<int16_t>(s + kSpLength) - age, d.hit + lasts);
            if (d.over > 0)
                use(d);
        }
    }
    struct Escape
    {
        bool inside = false, possible = false; // stands in an area; can be out of it in time
        int time = 0, need = 0;                // ticks: to the first hit (0: it hits already), to get out
        float x = 0.f, z = 0.f;                // the way
        bool waits = false;                    // outside, but its enemy stands in an area
        int over = 0;
        int lasts = 0;                         // how long it hits: the long ones hit every 10 ticks or so
    };
    Escape escape(uint32_t f)
    {
        Escape e;
        Danger all[4];
        uint32_t n = 0u;
        const float x = get<float>(f + kFPlace), z = get<float>(f + kFPlace + 8u);
        const uint32_t enemy = isFighter(rd(f + kFEnemy)) ? rd(f + kFEnemy) & PS2_RAM_MASK : 0u;
        const float body = bodyOf(f);
        float early = 0.f; // the first hit reaches less far than the last
        int ends = 0;
        eachDanger([&](const Danger &d) {
            const float at = d.away(x, z), reach = d.most + body;
            if (at < reach)
            {
                const int time = std::max(d.hit, 0);
                if (!e.inside || time < e.time)
                    e.time = time, early = time > 0 ? d.most - d.first : 0.f, ends = d.over, e.lasts = d.over - d.hit;
                e.inside = true;
            }
            else if (at < reach + kNearby && enemy != 0u && d.away(get<float>(enemy + kFPlace), get<float>(enemy + kFPlace + 8u)) < reach)
                e.waits = d.hit <= kStrikeTicks || e.waits, e.over = std::max(e.over, d.over);
            if (n < std::size(all))
                all[n++] = d;
        });
        if (!e.inside)
            return e;
        const uint32_t more = rd(f + kFMore);
        const float speed = get<float>(more + kMSpeed) * get<float>(more + kMSpeedMore) * get<float>(f + kFPace) * ((status(f, true) & kSlow) != 0u ? 0.5f : 1.f);
        if (!(speed > 1.f && speed < 100.f))
            return e;
        float best = 1.e9f;
        for (int k = 0; k < 16; ++k) // straight ahead, 16 directions: the shortest way that ends outside of all of them and in the arena
        {
            const float angle = static_cast<float>(k) * 0.392699082f, ux = std::cos(angle), uz = std::sin(angle);
            float length = 0.f;
            for (uint32_t pass = 0u; pass < n; ++pass)
                for (uint32_t i = 0u; i < n; ++i)
                    if (const float more = all[i].out(x + ux * length, z + uz * length, ux, uz, all[i].most + body + 5.f); more > 0.f)
                        length += more + 0.01f;
            const float score = length + (std::hypot(x + ux * length, z + uz * length) > kArena ? 2000.f : 0.f);
            if (score < best)
                best = score, e.x = ux, e.z = uz, e.need = static_cast<int>(length / speed) + 1;
        }
        e.possible = best < 2000.f && (e.time > 0 ? static_cast<float>(e.need) - early / speed <= static_cast<float>(e.time) : e.need < ends);
        return e;
    }
    bool mayMove(uint32_t f) // the game lets it think, and nobody told it something else
    {
        const uint32_t b = battle();
        return alive(f) && rd(b + kBPhase) == 2u && rd(b + kBMystic) == 0u && (rd(b + kBStop) & 0x100u) == 0u && (rd8(f + kFFlags) & 2u) == 0u &&
               rd8(f + kFItem) == 0u && rd(f + kFOrder) == 0u && rd8(f + kFTactics + TacticStyle) != kStyleNothing;
    }
    bool knowsSpells(uint32_t f)
    {
        bool found = false;
        eachArte(f, [&](uint32_t id) { found = found || (flagsOf(id) & Spell) != 0u; });
        return found;
    }
    // The game ends a cast by itself, without cost, when an order for another arte comes. This one is taken back on the next tick.
    bool breakOff(uint32_t f, uint32_t running)
    {
        uint32_t other = 0u;
        eachArte(f, [&](uint32_t id) { other = other == 0u && id != running ? id : other; });
        if (other == 0u)
            return false;
        put<uint32_t>(f + kFOrder, other);
        put<uint32_t>(f + kFPerson, 0u);
        put<uint32_t>(f + kFOrderPlace, kOurOrder);
        put<uint32_t>(f + kFOrderTick, rd(battle() + kBClock));
        put<uint32_t>(f + kFOrderPad, 0u);
        put<uint32_t>(f + kFOrderHold, 0u);
        put<uint8_t>(f + kFRequest, 0u);
        return true;
    }
    // Is this cast a raise, or a heal for somebody who needs it now?
    bool saves(uint32_t f, uint32_t running)
    {
        const uint32_t v = flagsOf(running);
        if ((v & Raise) != 0u || (v & Heal) == 0u)
            return (v & Raise) != 0u;
        const uint32_t n = partyCount(), whom = rd(f + kFFriend) & PS2_RAM_MASK;
        for (uint32_t i = 0u; i < n; ++i)
            if (const uint32_t m = member(i); alive(m) && health(m) <= kUrgent && ((v & OnAll) != 0u || m == whom))
                return true;
        return false;
    }
    void go(uint32_t f, float x, float z, uint8_t ask)
    {
        for (const uint32_t at : {kFMove, kFTurn})
        {
            put<float>(f + at, x);
            put<float>(f + at + 4u, 0.f);
            put<float>(f + at + 8u, z);
        }
        put<uint8_t>(f + kFRequest, ask);
    }
    bool avoid(uint32_t f) // true: told what to do, the game must not think for it in this tick
    {
        if (rd(f + kFOrder) != 0u && rd(f + kFOrderPlace) == kOurOrder && rd(f + kFPerson) == 0u)
            dropOrder(f); // of breakOff
        const uint8_t does = rd8(f + kFDoes);
        const bool casts = does == Acts && casting(f);
        if ((!casts && does != Free && does != Stops && does != Walks && does != WalksOff && does != BacksOff) || !mayMove(f) || (casts && ordered(f)))
            return false;
        const Escape e = escape(f);
        const bool guards = !e.possible && e.time > 0 && e.time <= kGuardTicks && skill(f, kMagicGuard);
        if (!e.inside)
        {
            if (e.waits && standing(f) && does == Free && get<int16_t>(f + kFTimer) < 2 && !knowsSpells(f))
                put<int16_t>(f + kFTimer, static_cast<int16_t>(std::min(e.over, 15)));
            return false;
        }
        if (casts)
        {
            const uint32_t running = idOf(rd(f + kFArte));
            const int left = static_cast<int>(castLeft(f));
            if (running == 0u || (flagsOf(running) & MysticArte) != 0u)
                return false;
            // A hit takes health and does not end the cast, unless he falls. So a heal or raise that is needed now goes on as long
            // as he will probably live to finish it.
            const bool falls = health(f) <= kMayFall || e.lasts >= kLong, late = left > e.time;
            if (saves(f, running) ? !falls || !late : !late && !(falls && e.possible && left + e.need > e.time))
                return false;
            if (e.possible)
                return breakOff(f, running);
            if (!guards || !late)
                return false;
            put<uint8_t>(f + kFRequest, AskGuard);
            return true;
        }
        if (!e.possible)
        {
            if (!guards || does != Free)
                return false;
            put<uint8_t>(f + kFRequest, AskGuard);
            return true;
        }
        if (e.time > e.need + kStrikeTicks && !knowsSpells(f))
            return false; // time for a strike
        if (does == BacksOff)
        {
            put<int16_t>(f + kFTimer, 0); // the game ends it by itself then
            return false;
        }
        go(f, e.x, e.z, does == Walks || does == WalksOff ? AskStop : AskRun);
        return true;
    }
    // A few steps into a circle that changes one of its artes, before it picks one. True: told to run.
    bool toCircle(uint32_t f)
    {
        const uint8_t state = rd8(f + kFState);
        if (rd8(f + kFDoes) != Free || (state != Standing && state != Runs))
            return false;
        const Rings r = rings();
        if (r.n == 0u)
            return false;
        const uint32_t enemy = rd(f + kFEnemy) & PS2_RAM_MASK, since = rd(battle() + kBClock) - rd(f + kFOrderTick);
        const int most = get<int32_t>(rd(f + kFStats) + kSMaxTp);
        if (since > (state == Runs ? kStepTicks : ~0u) || (state == Standing && since < kStepAgain) || !mayMove(f) || !mayUseArtes(f) || !isFighter(enemy) ||
            !alive(enemy) || (rd8(enemy + kFSide) & 3u) != 1u || most <= 0 || static_cast<int64_t>(tp(f)) * 100 / most < kTpBound[rd8(f + kFTactics + TacticArtes) & 7u])
            return false;
        const bool caster = knowsSpells(f);
        if (!caster && !mayLoad())
            return false;
        const int spare = tp(f) - reserve(f);
        const Spot here = placeOf(f), foe = placeOf(enemy);
        const auto works = [&](const Rings &in, Spot from) {
            bool found = false;
            eachArte(f, [&](uint32_t id) {
                found = found || (plainAttack(id) && ((flagsOf(id) & Spell) != 0u) == caster && costOf(f, id) <= spare && gains(in, f, enemy, id, from, true) > 0);
            });
            return found;
        };
        Rings now = r;
        for (uint32_t i = 0u; i < now.n && state == Runs; ++i) // once on the way, not only just over the edge
            now.all[i].radius -= 0.6f * kEdge;
        if (works(now, here))
            return false;
        const uint32_t n = partyCount();
        const bool heals = healsOf(f, tp(f)).cheapest != 0;
        bool raises = false;
        eachArte(f, [&](uint32_t id) { raises = raises || ((flagsOf(id) & Raise) != 0u && costOf(f, id) <= tp(f)); });
        for (uint32_t i = 0u; i < n; ++i) // somebody waits for it
            if (const uint32_t m = member(i); (heals && alive(m) && health(m) <= healBound(f)) || (raises && rd8(m + kFLife) == 2u))
                return false;
        const float body = bodyOf(f), touch = body + bodyOf(enemy);
        float best = kStep;
        Spot way{};
        for (uint32_t i = 0u; i < r.n; ++i)
        {
            const Ring &c = r.all[i];
            const float inner = c.radius - kEdge;
            if (!c.good || inner <= 0.f || (c.ticks > 0 && c.ticks < static_cast<int>(kStepTicks)))
                continue;
            const auto inside = [&](Spot p) { // the nearest place in it
                const float dx = p.x - c.x, dz = p.z - c.z, away = std::hypot(dx, dz);
                return away <= inner ? p : Spot{c.x + dx / away * inner, c.z + dz / away * inner};
            };
            for (const Spot to : {inside(here), Spot{c.x, c.z}, inside(foe)})
            {
                const float away = std::hypot(to.x - here.x, to.z - here.z);
                if (!(away > 1.f && away < best) || std::hypot(to.x, to.z) > kArena || (!caster && std::hypot(to.x - foe.x, to.z - foe.z) < touch) || !works(r, to))
                    continue;
                bool safe = true;
                eachDanger([&](const Danger &d) { safe = safe && d.away(to.x, to.z) >= d.most + body; });
                for (uint32_t k = 0u; k < kFighterCount && caster && safe; ++k)
                    if (const uint32_t e = fighter(k); (rd8(e + kFSide) & 3u) == 1u && alive(e))
                        safe = std::hypot(to.x - get<float>(e + kFPlace), to.z - get<float>(e + kFPlace + 8u)) >= kFromEnemy;
                if (safe)
                    best = away, way = {(to.x - here.x) / away, (to.z - here.z) / away};
            }
        }
        if (!(best < kStep))
            return false;
        if (state == Standing)
            put<uint32_t>(f + kFOrderTick, rd(battle() + kBClock));
        go(f, way.x, way.z, AskRun);
        return true;
    }
    bool mustLeave(uint32_t f) // in a combo: is there no time for one more strike?
    {
        if (!mayMove(f))
            return false;
        const Escape e = escape(f);
        return e.inside && e.possible && e.time <= e.need + kStrikeTicks;
    }

    // --- the hooks -----------------------------------------------------------------------------------------------------
    bool active(uint8_t *rdram, uint32_t f)
    {
        if (battle_difficulty::level() < battle_difficulty::Unknown)
            return false;
        g_mem = rdram;
        return isFighter(f) && ours(f);
    }
    void think(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (const uint32_t f = GPR_U32(ctx, 4) & PS2_RAM_MASK; ctx->pc == kThink && active(rdram, f))
        {
            markOrder(f);
            bool told = avoid(f);
            if (!told)
            {
                care(f);
                told = toCircle(f);
            }
            if (told)
            {
                if (const uint8_t warned = rd8(f + kFWarned); warned != 0u) // which it counts down first of all
                    put<uint8_t>(f + kFWarned, warned - 1u);
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
        }
        g_think(rdram, ctx, runtime);
    }
    // How does the combo go on (fighter)? With our order in hand it ends here, the heal comes first; so it does if it is time to run.
    void chain(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (const uint32_t f = GPR_U32(ctx, 4) & PS2_RAM_MASK; ctx->pc == kChain && active(rdram, f) && ((rd(f + kFOrder) != 0u && rd(f + kFOrderPlace) == kOurOrder) || mustLeave(f)))
        {
            SET_GPR_U32(ctx, 2, 0u);
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }
        g_chain(rdram, ctx, runtime);
    }
    // (fighter, who it is for, what, the arte of an order, in a combo) -> arte. The scheduler may leave it half-way and go on later
    // from one of its inner entries: the question is kept until the answer is there.
    struct Question
    {
        uint32_t f = 0u, whom = 0u, want = 0u, back = 0u, stack = 0u, loads = 0u; // loads: a save state loaded since then takes it back
        bool combo = false;
    };
    Question g_asked; // the game thread's
    void pick(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kPick)
        {
            const uint32_t f = GPR_U32(ctx, 4) & PS2_RAM_MASK;
            g_asked = {};
            if (GPR_U32(ctx, 7) == 0u && active(rdram, f))
                g_asked = {f, GPR_U32(ctx, 5) & PS2_RAM_MASK, GPR_U32(ctx, 6), GPR_U32(ctx, 31), GPR_U32(ctx, 29), ps2x::savestate::loadCount(), GPR_U32(ctx, 8) != 0u};
        }
        g_pick(rdram, ctx, runtime);
        if (g_asked.loads != ps2x::savestate::loadCount())
            g_asked = {};
        if (g_asked.f == 0u || ctx->pc != g_asked.back || GPR_U32(ctx, 29) != g_asked.stack)
            return;
        const Question q = g_asked;
        g_asked = {};
        const uint32_t id = GPR_U32(ctx, 2);
        if (id >= kArteCount || !active(rdram, q.f))
            return;
        if (const uint32_t now = better(q.f, q.whom, q.want, q.combo, id); now != id)
            SET_GPR_U32(ctx, 2, now);
    }
    // In 0x662D90, the enemy now chosen: $a1 and $s0 hold the arte.
    void aim(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t f = GPR_U32(ctx, 4) & PS2_RAM_MASK, arte = GPR_U32(ctx, 5);
        if (ctx->pc == kAim && GPR_U32(ctx, 31) == kAimReturn && arte == GPR_U32(ctx, 16) && active(rdram, f) && rd(f + kFOrder) == 0u)
            if (const uint32_t id = idOf(arte); id != 0u)
            {
                const uint32_t enemy = rd(f + kFEnemy) & PS2_RAM_MASK;
                uint32_t now = plainAttack(id) && !special(id) ? byCircle(f, enemy, flagsOf(id) & Spell, 0u, false) : 0u;
                if (now == 0u)
                    now = byElement(f, enemy, id, false);
                if (now != 0u && now != id)
                {
                    SET_GPR_U32(ctx, 5, arteAt(now));
                    SET_GPR_U32(ctx, 16, arteAt(now));
                }
            }
        g_aim(rdram, ctx, runtime);
    }

    PS2Runtime::RecompiledFunction *slot(uint32_t a)
    {
        const uint32_t base = g_ps2RecompiledFunctionTableBase_btl;
        return a < base || a >= g_ps2RecompiledFunctionTableEnd_btl ? nullptr : &g_ps2RecompiledFunctionTable_btl[(a - base) >> 2];
    }
}

void install()
{
    const char *value = std::getenv("PS2X_PARTY_AI");
    if ((value && std::strcmp(value, "0") == 0) || g_think)
        return;
    PS2Runtime::RecompiledFunction *const slots[] = {slot(kThink), slot(kPick), slot(kAim), slot(kChain)};
    for (const auto *s : slots)
        if (!s || !*s)
        {
            std::fprintf(stderr, "[party-ai] a function of the battle is missing: off\n");
            return;
        }
    g_think = *slots[0];
    g_pick = *slots[1];
    g_aim = *slots[2];
    g_chain = *slots[3];
    *slots[0] = &think;
    for (auto *s = slots[1]; s < &g_ps2RecompiledFunctionTable_btl[(g_ps2RecompiledFunctionTableEnd_btl - g_ps2RecompiledFunctionTableBase_btl) >> 2] && (!*s || *s == g_pick); ++s)
        if (*s)
            *s = &pick; // and its inner entries, where it goes on after a break
    *slots[2] = &aim;
    *slots[3] = &chain;
    std::fprintf(stderr, "[party-ai] on: allies decide better on Unknown and Chaos\n");
}
}
