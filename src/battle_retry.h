#pragma once
// "Battle lost": Retry, Load Game or Title Screen, over the scene of a lost fight that would lead to the Game Over screen.
// Retry starts the same fight again with everything as it was when it began. PS2X_BATTLE_RETRY=0 (toa.ini [Game]
// BattleRetry): the disc's own Game Over.
class PS2Runtime;

namespace toa::battle_retry
{
    void install(PS2Runtime &runtime); // main.cpp, before the game starts

    // The choice card, for the overlay (main thread, once per host frame). `canShow`: this renderer shows cards.
    struct Ui
    {
        bool open = false;
        int selected = 0; // Retry, Load Game, Title Screen
    };
    [[nodiscard]] Ui frame(bool canShow);

    // For the achievements. running(): from the choice until the fight begins again, its lost try still in memory (any thread).
    // takeRetried(): a retry was chosen since the last call (main thread).
    [[nodiscard]] bool running();
    [[nodiscard]] bool takeRetried();

    // For the save states: why none can be made right now (nullptr: nothing in the way), the game's thread.
    [[nodiscard]] const char *stateBlocked();
}
