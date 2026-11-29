#include "audio_out.h"

#include "player.h"

#include "raylib.h"
#include "runtime/ps2_audio_sink.h"

#include <cstring>
#include <mutex>

namespace toa::fmv::audio
{
    namespace
    {
        // raylib calls the stream's callback on its mixer thread, holding its own lock, without a user pointer. The
        // owner is swapped under g_ownerMutex, which the callback takes; raylib's functions are never called with
        // g_ownerMutex held (that order would deadlock against the mixer).
        std::mutex g_ownerMutex;
        Player *g_owner = nullptr;

        std::mutex g_streamMutex; // the stream's set-up, on the game thread
        AudioStream g_stream{};
        bool g_loaded = false;

        void callback(void *buffer, unsigned int frames)
        {
            std::lock_guard<std::mutex> lock(g_ownerMutex);
            if (g_owner)
                g_owner->readAudio(static_cast<int16_t *>(buffer), frames);
            else
                std::memset(buffer, 0, size_t(frames) * 4u);
        }

        // PS2X_AUDIO_LOWLAT: the movie's audio is a pull source of ps2_audio_sink's device (raylib has none then). The
        // sink adds the sources, so the buffer may already hold the game's sound: readAudio writes it, the sink adds
        // it into a zeroed scratch buffer (see ps2_audio_sink_impl.h) for every source after the first.
        void sinkPull(void *, int16_t *out, uint32_t frames)
        {
            callback(out, frames);
        }
        int g_sinkSource = -1;
    }

    bool available() { return ps2_audio_sink::isOpen() || IsAudioDeviceReady(); }

    bool attach(Player &player)
    {
        std::lock_guard<std::mutex> stream(g_streamMutex);
        {
            std::lock_guard<std::mutex> lock(g_ownerMutex);
            if (g_owner)
                return false;
        }
        if (ps2_audio_sink::isOpen())
        {
            {
                std::lock_guard<std::mutex> lock(g_ownerMutex);
                g_owner = &player;
            }
            g_sinkSource = ps2_audio_sink::addSource(&sinkPull, nullptr);
            if (g_sinkSource >= 0)
                return true;
            std::lock_guard<std::mutex> lock(g_ownerMutex);
            g_owner = nullptr;
            return false;
        }
        if (!g_loaded)
        {
            if (!IsAudioDeviceReady())
                return false;
            g_stream = LoadAudioStream(kRate, 16, 2);
            if (!IsAudioStreamValid(g_stream))
                return false;
            SetAudioStreamCallback(g_stream, &callback);
            g_loaded = true;
        }
        {
            std::lock_guard<std::mutex> lock(g_ownerMutex);
            g_owner = &player;
        }
        PlayAudioStream(g_stream);
        return true;
    }

    void detach(Player &player)
    {
        std::lock_guard<std::mutex> stream(g_streamMutex);
        bool owned = false;
        {
            std::lock_guard<std::mutex> lock(g_ownerMutex);
            owned = g_owner == &player;
            if (owned)
                g_owner = nullptr;
        }
        if (owned && g_sinkSource >= 0)
        {
            ps2_audio_sink::removeSource(g_sinkSource);
            g_sinkSource = -1;
        }
        else if (owned && g_loaded)
            StopAudioStream(g_stream); // kept loaded for the next movie; the device closes it at exit
    }
}
