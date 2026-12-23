#pragma once
// Skit player (skitplayer-1222, GitHub issue 11): the skits the player has already seen, and a replay of one of them
// from the field or the world map. The game starts it itself (what the Skit Theater in Keterburg does); afterwards the
// few values a replay moves (counters of the skit conditions, the skit prompt's list) are put back, so that watching a
// skit again has no effect on the ones still to come. Titles are the game's own, read from its RAM.
// Nothing runs while no replay is asked for, apart from one compare per frame.
#include <cstdint>
#include <vector>

class PS2Runtime;

namespace toa::skit_player
{
    void install(PS2Runtime &runtime);

    // EE thread: the seen skits' numbers in the game's order, how many the game can show, and the guest address of a skit's
    // title (the game's bytes: CP932, plain ASCII on the USA disc).
    [[nodiscard]] std::vector<uint16_t> seenIds(uint32_t &total);
    [[nodiscard]] uint32_t titleAddress(uint16_t id);

    enum class Block : uint8_t
    {
        None,
        NoGame,  // title screen, loading
        Busy,    // battle, event, another skit, a talk
        NotHere, // the place where the game itself shows no skits
    };
    [[nodiscard]] Block blocked(); // any thread; an open camp menu does not count

    // EE thread: replay a skit that was seen. It starts at the next frame with free control (the camp menu closed). It is
    // dropped after five seconds without one, on another map, when a menu opens again or a save state is loaded.
    // false: not a seen skit, or a replay is running or waiting.
    bool request(uint16_t id);
    [[nodiscard]] bool running();
}
