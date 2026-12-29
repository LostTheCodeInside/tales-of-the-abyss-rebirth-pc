#pragma once

#include <cstdint>

namespace toa::recomp
{
    inline constexpr char kGame[] = "tales-of-the-abyss-rebirth-pc";

    // Start and stop on the main thread. The channel never reads game memory.
    bool start();
    void stop();
    bool quiet();
    void event(uint8_t row, uint64_t frame, bool earlier);
    void saveLoaded(uint64_t frame);
    enum class Reason { Cheats, Debug, State };
    void casual(Reason reason); // also from the game's thread
}
