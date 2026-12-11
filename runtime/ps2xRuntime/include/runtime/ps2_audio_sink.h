#pragma once
// LowLat (on by default; PS2X_AUDIO_LOWLAT=0 turns it off): the host's sound output through a miniaudio device of our own (shared mode, low-latency profile,
// a small period) instead of raylib's AudioStream, which raylib opens with miniaudio's defaults (10 ms periods x 3) and
// gives no handle for. It uses raylib's own bundled miniaudio.h (the same version raylib compiles, its symbols are linked
// from libraylib; no second implementation), so raylib's InitAudioDevice is not called while this sink is open: the game's
// PCM (PS2AudioBackend) and the native FMV player (src/fmv/audio_out.cpp) are two pull sources of this one device.
// The miniaudio code lives in ps2_audio_sink_impl.h (a translation unit without raylib.h); this header has no miniaudio
// types. The device is float32 (PS2X_AUDIO_SINK_FORMAT=s16 asks for s16) at its native rate (PS2X_AUDIO_SINK_RATE=<hz>
// forces another), so nothing in the device converts the game's float stream a second time. Not thread-safe against itself: open / close from the game thread, sources from any thread.
#include <cstdint>
#include <string>

namespace ps2_audio_sink
{
    // Fills `frames` interleaved stereo s16 frames at 48 kHz into out (zeroed by the caller; sources add into it). When the
    // device runs at another rate the sink resamples such a source itself (8-tap sinc).
    using Pull = void (*)(void *user, int16_t *out, uint32_t frames);
    // Fills `frames` interleaved stereo float frames in [-1, 1] at the device's rate (sampleRate()) into out (zeroed).
    using PullF = void (*)(void *user, float *out, uint32_t frames);

    bool requested();                 // LowLat on (default; PS2X_AUDIO_LOWLAT=0 = off)
    bool open(std::string &why);      // false + the reason: the caller falls back to raylib's device
    bool isOpen();
    void close();
    int addSource(Pull pull, void *user); // an id >= 0, or -1
    int addSourceF(PullF pull, void *user); // the same for a source that makes float at the device's rate
    uint32_t sampleRate();                // the device's rate in Hz (0 when closed): PS2X_AUDIO_SINK_RATE, else its native one
    void removeSource(int id);            // returns after any callback using the source has finished
    void setMute(bool mute);
    // The SPU2's limiter rule on the device's sum (off by default: the sum is only clamped). The CRI music in real time
    // (src/cri_audio, PS2X_CRI_REALTIME) turns it on, as it joins the SPU2's output after the SPU2's own limiter.
    void setSumLimiter(bool on);
    // Since the last call: the sum's peak (1.0 = 0 dBFS) and its samples over 0 dBFS before / after the limiter.
    struct SumStats
    {
        bool limiter = false;
        uint64_t overBefore = 0u, overAfter = 0u;
        float peak = 0.0f;
    };
    SumStats sumStats();
    uint32_t periodFrames();              // the device's period in frames (0 when closed)
}
