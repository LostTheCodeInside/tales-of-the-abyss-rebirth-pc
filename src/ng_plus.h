#pragma once

#include <cstdint>

struct R5900Context;
class PS2Runtime;

// "New Game+" on the title menu - the game's own Grade Shop opens before a new game,
// with a starting Grade. The retail shop adds its clear bonus (+1,500 Grade) itself when it opens, so the Grade put
// in first is the wanted figure minus that bonus; the shop then shows exactly the wanted figure.
namespace toa::ng_plus
{
    // A story flag set when our shop is left: the game came from this New Game+. Saved with the game like every flag.
    inline constexpr uint32_t kOurGameFlag = 0xFF2u;

    // toa.ini [Game] NewGamePlusGrade = shown Grade at the shop (default 10000, 0..9999999); TOA_NGPLUS_GRADE wins.
    [[nodiscard]] uint32_t shopGrade();

    // After the retail New Game reset (sub_00231540): set the internal Grade so the shop shows shopGrade(), and clear
    // the bought-bonus mask (nothing to refund on a fresh game). EE thread.
    void prepareFreshGame(uint8_t *rdram);
    // The mask alone: the retail New Game keeps it, and with it the bonuses of a game played earlier in the same run.
    void clearBought(uint8_t *rdram);
    // Opens the Grade Shop through the menu manager (sub_00340E90(0x638A00, 0x7F)), like the retail script command
    // 0x2E. EE thread, from native code that owns `ctx` for the call.
    void openShop(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    // A menu of the manager is still open (0x638A04 != 0: what the retail title sub-modes wait for).
    [[nodiscard]] bool menuOpen(const uint8_t *rdram);
}
