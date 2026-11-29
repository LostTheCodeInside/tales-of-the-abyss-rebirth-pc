#pragma once
// The native movies' sound: a raylib audio stream of its own (48 kHz stereo), mixed with the runtime's SPU2 stream
// by the same device, so SetMasterVolume (PS2X_AUDIO_MUTE) applies to both.
#include <cstdint>

namespace toa::fmv
{
    class Player;

    namespace audio
    {
        constexpr uint32_t kRate = 48000u;
        // Frames the device holds ahead of the samples its callback takes, which it plays after them: about two
        // periods of miniaudio's default 10 ms (WASAPI on Windows; PipeWire on Linux takes more per pull). An estimate,
        // not measured (finding 010, "Open").
        constexpr uint32_t kLatency = 1024u;

        bool available(); // an audio device is open
        // The stream plays `player`'s PCM until detach; one player at a time (false: another one has it).
        bool attach(Player &player);
        void detach(Player &player);
    }
}
