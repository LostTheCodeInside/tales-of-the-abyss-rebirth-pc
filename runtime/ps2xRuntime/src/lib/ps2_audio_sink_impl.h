#pragma once
// Implementation of runtime/ps2_audio_sink.h. Included by one translation unit only (ps2_audio_vag.cpp), which does not
// include raylib.h (raylib.h and the Windows headers miniaudio pulls in clash). The defines below are the ones raylib's
// raudio.c compiles miniaudio with, so the structs have the same layout in both translation units.
#include "runtime/ps2_audio_sink.h"
#include "ps2_audio_sinc.h"

#define MA_NO_JACK
#define MA_NO_WAV
#define MA_NO_FLAC
#define MA_NO_MP3
#define MA_NO_RESOURCE_MANAGER
#define MA_NO_NODE_GRAPH
#define MA_NO_ENGINE
#define MA_NO_GENERATION
#include "external/miniaudio.h" // raylib's src folder is on the include path (raylib.h)

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>

namespace ps2_audio_sink
{
    namespace
    {
        // The 16-tap sinc of ps2_audio_sinc.h as a resampler 48 kHz -> the device's rate, for the s16 48 kHz sources (the
        // movie's sound) when the device is not at 48 kHz. Float in, float out.
        struct Resampler
        {
            double step = 1.0; // source frames per output frame
            double pos = 0.0;  // the next output point, in frames from the start of `buf`
            std::vector<float> buf;
            std::vector<float> table;
            std::vector<int16_t> raw;
            void init(double ratio)
            {
                step = ratio;
                pos = 0.0;
                buf.assign(ps2_audio::kSincBefore * 2u, 0.0f); // context before the first frame
                table = ps2_audio::buildSincTable(ps2_audio::sincCutoffFor(ratio));
            }
            // `frames` output frames added into out (float stereo)
            void run(Pull pull, void *user, float *out, uint32_t frames)
            {
                uint32_t done = 0u;
                while (done < frames)
                {
                    const size_t have = buf.size() / 2u;
                    const size_t need = static_cast<size_t>(pos) + ps2_audio::kSincTaps; // the taps start at buf[base]
                    if (have < need)
                    {
                        const uint32_t more = static_cast<uint32_t>(std::min<size_t>(need - have + 256u, 2048u));
                        raw.assign(static_cast<size_t>(more) * 2u, 0);
                        pull(user, raw.data(), more);
                        for (const int16_t v : raw)
                            buf.push_back(static_cast<float>(v) * (1.0f / 32768.0f));
                        continue;
                    }
                    const size_t base = static_cast<size_t>(pos);
                    const float *w = table.data() + std::min<size_t>(static_cast<size_t>((pos - static_cast<double>(base)) * 256.0), 255u) * ps2_audio::kSincTaps;
                    for (size_t channel = 0u; channel < 2u; ++channel)
                    {
                        float acc = 0.0f;
                        for (size_t tap = 0u; tap < ps2_audio::kSincTaps; ++tap)
                            acc += w[tap] * buf[(base + tap) * 2u + channel]; // buf starts kSincBefore frames before the first real one
                        out[static_cast<size_t>(done) * 2u + channel] += acc;
                    }
                    ++done;
                    pos += step;
                }
                // drop what no tap reaches any more (keep 3 frames behind the next point)
                const size_t drop = static_cast<size_t>(pos);
                if (drop > 0u && drop * 2u <= buf.size())
                {
                    buf.erase(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(drop * 2u));
                    pos -= static_cast<double>(drop);
                }
            }
        };

        struct Source
        {
            Pull pull = nullptr;
            PullF pullF = nullptr;
            void *user = nullptr;
            bool used = false;
            Resampler resampler;
        };

        // setSumLimiter(true): the rule of the SPU2's own limiter (runtime/ps2xIOP snd_post.h SpuLimiter: -0.3 dBFS
        // ceiling, 1 ms look-ahead, ~60 ms release) on the device's float sum, for sources that join the SPU2's output
        // after its limiter (the CRI music in real time). Off: the sum is only clamped, as before.
        struct SumLimiter
        {
            static constexpr size_t kMaxLook = 256u;       // 1 ms up to 256 kHz
            static constexpr float kCeiling = 31650.0f / 32768.0f;
            std::array<float, kMaxLook> need{};
            std::array<float, kMaxLook> hold{};
            std::array<std::array<float, 2>, kMaxLook> delay{};
            size_t look = 48u, pos = 0u;
            uint32_t rate = 0u;
            float release = 1.0f / 2880.0f;
            float gain = 1.0f;
            bool primed = false;

            // The look-ahead (1 ms) and the release (~60 ms) in the device's frames; the state as new (unity gain).
            void reset(uint32_t deviceRate)
            {
                rate = deviceRate;
                look = std::clamp<size_t>(static_cast<size_t>(std::lround(deviceRate * 0.001)), 1u, kMaxLook);
                release = deviceRate ? 1.0f / (0.06f * static_cast<float>(deviceRate)) : 1.0f / 2880.0f;
                need.fill(1.0f);
                hold.fill(1.0f);
                pos = 0u;
                gain = 1.0f;
                primed = false;
            }
            void process(float &l, float &r)
            {
                if (!primed)
                {
                    // the delay line starts full of the first frame (no 1 ms dip to zero when the limiter comes on)
                    for (size_t i = 0u; i < look; ++i)
                        delay[i] = {l, r};
                    primed = true;
                }
                const float peak = std::max(std::fabs(l), std::fabs(r));
                need[pos] = peak > kCeiling ? kCeiling / peak : 1.0f;
                float h = 1.0f;
                for (size_t i = 0u; i < look; ++i)
                    h = std::min(h, need[i]);
                hold[pos] = h;
                float sum = 0.0f;
                for (size_t i = 0u; i < look; ++i)
                    sum += hold[i];
                const float target = sum / static_cast<float>(look);
                gain = target < gain ? target : gain + (target - gain) * release;
                delay[pos] = {l, r};
                pos = (pos + 1u) % look;
                l = delay[pos][0] * gain; // the frame look - 1 frames ago
                r = delay[pos][1] * gain;
            }
        };

        struct State
        {
            ma_context context{};
            ma_device device{};
            bool contextReady = false;
            bool deviceReady = false;
            std::mutex sourcesMutex; // held by the data callback while it pulls: removeSource() waits for it
            std::array<Source, 4> sources{};
            std::atomic<bool> mute{false};
            std::atomic<bool> skipMute{false}; // a cutscene skip runs (own flag: PS2X_AUDIO_MUTE stays as set)
            std::atomic<bool> hold{false};
            bool holdSilent = false; // callback thread only: the last callback ended held (faded out)
            std::atomic<bool> limit{false};
            SumLimiter limiter;                 // callback thread only
            std::atomic<uint64_t> overBefore{0u}, overAfter{0u};
            std::atomic<float> peak{0.0f};
            std::vector<float> scratch = std::vector<float>(4096u * 2u);
            std::vector<float> scratchF = std::vector<float>(4096u * 2u);
            std::vector<int16_t> scratch16;
            uint32_t period = 0u;
            uint32_t askedPeriod = 0u;
            bool client3 = false;      // miniaudio logged that WASAPI took IAudioClient3
            bool refused = false;      // miniaudio logged that IAudioClient3_InitializeSharedAudioStream failed (it drops the HRESULT)
            uint32_t triedPeriod = 0u; // the period of that request ("Trying IAudioClient3_...(actualPeriodInFrames=N)")
            uint32_t enginePeriod = 0u; // the engine's default period (frames), as miniaudio logs it
            uint32_t minPeriod = 0u;   // the driver's minimum period for IAudioClient3
            uint32_t stepPeriod = 0u;  // its fundamental period: every period is a multiple of it
            uint32_t maxPeriod = 0u;
            uint32_t rate = 0u;
            bool floatFormat = true;
        };

        State &state()
        {
            static State s;
            return s;
        }

        void dataCallback(ma_device *, void *output, const void *, ma_uint32 frames)
        {
            State &s = state();
            const bool isFloat = s.floatFormat;
            auto *outF = static_cast<float *>(output);
            auto *out16 = static_cast<int16_t *>(output);
            if (isFloat)
                std::fill_n(outF, static_cast<size_t>(frames) * 2u, 0.0f);
            else
                std::fill_n(out16, static_cast<size_t>(frames) * 2u, int16_t{0});
            // Held (setHold): nothing pulled; the callback that sees the hold first still plays its buffer, fading out.
            const bool hold = s.hold.load(std::memory_order_acquire);
            if (hold && s.holdSilent)
                return;
            const int ramp = hold ? -1 : (s.holdSilent ? 1 : 0);
            s.holdSilent = hold;
            // Muted: the sources are still pulled (the game's audio clock, the stats and PS2X_AUDIO_DUMP_OUT run as usual,
            // FMV does not stall on an unread queue); only the device gets zeros.
            const bool muted = s.mute.load(std::memory_order_relaxed) || s.skipMute.load(std::memory_order_relaxed);
            std::lock_guard<std::mutex> lock(s.sourcesMutex);
            for (ma_uint32 done = 0u; done < frames;)
            {
                const ma_uint32 n = std::min<ma_uint32>(frames - done, 4096u);
                float *mix = s.scratch.data();
                std::fill_n(mix, static_cast<size_t>(n) * 2u, 0.0f);
                bool any = false;
                for (Source &source : s.sources)
                {
                    if (!source.used)
                        continue;
                    any = true;
                    if (source.pullF)
                    {
                        float *own = s.scratchF.data();
                        std::fill_n(own, static_cast<size_t>(n) * 2u, 0.0f);
                        source.pullF(source.user, own, n);
                        for (size_t i = 0u; i < static_cast<size_t>(n) * 2u; ++i)
                            mix[i] += own[i];
                    }
                    else if (s.rate == 48000u)
                    {
                        s.scratch16.assign(static_cast<size_t>(n) * 2u, 0);
                        source.pull(source.user, s.scratch16.data(), n);
                        for (size_t i = 0u; i < static_cast<size_t>(n) * 2u; ++i)
                            mix[i] += static_cast<float>(s.scratch16[i]) * (1.0f / 32768.0f);
                    }
                    else
                        source.resampler.run(source.pull, source.user, mix, n);
                }
                if (any && !muted)
                {
                    // the sum's peak and its samples over 0 dBFS (clipped below without the limiter), before and after
                    const bool limit = s.limit.load(std::memory_order_relaxed);
                    if (!limit || s.limiter.rate != s.rate)
                        s.limiter.reset(s.rate);
                    uint64_t before = 0u, after = 0u;
                    float peak = 0.0f;
                    for (size_t f = 0u; f < static_cast<size_t>(n); ++f)
                    {
                        float &l = mix[f * 2u];
                        float &r = mix[f * 2u + 1u];
                        if (!std::isfinite(l)) // a source's NaN / inf never reaches the limiter or the int16 cast
                            l = 0.0f;
                        if (!std::isfinite(r))
                            r = 0.0f;
                        peak = std::max(peak, std::max(std::fabs(l), std::fabs(r)));
                        before += (std::fabs(l) > 1.0f) + (std::fabs(r) > 1.0f);
                        if (limit)
                        {
                            s.limiter.process(l, r);
                            after += (std::fabs(l) > 1.0f) + (std::fabs(r) > 1.0f);
                        }
                    }
                    if (before)
                        s.overBefore.fetch_add(before, std::memory_order_relaxed);
                    if (after)
                        s.overAfter.fetch_add(after, std::memory_order_relaxed);
                    if (peak > s.peak.load(std::memory_order_relaxed))
                        s.peak.store(peak, std::memory_order_relaxed);
                    for (size_t i = 0u; i < static_cast<size_t>(n) * 2u; ++i)
                    {
                        const float v = std::clamp(mix[i], -1.0f, 1.0f);
                        if (isFloat)
                            outF[static_cast<size_t>(done) * 2u + i] = v;
                        else
                            out16[static_cast<size_t>(done) * 2u + i] = static_cast<int16_t>(std::lrintf(v * 32767.0f));
                    }
                }
                else if (!any)
                    s.limiter.reset(s.rate); // no source attached: the limiter starts as new with the next one
                done += n;
            }
            if (ramp != 0 && frames)
            {
                for (ma_uint32 f = 0u; f < frames; ++f)
                {
                    const float x = static_cast<float>(f + 1u) / static_cast<float>(frames);
                    const float g = ramp > 0 ? x : 1.0f - x;
                    for (size_t c = 0u; c < 2u; ++c)
                    {
                        const size_t k = static_cast<size_t>(f) * 2u + c;
                        if (isFloat)
                            outF[k] *= g;
                        else
                            out16[k] = static_cast<int16_t>(std::lrintf(static_cast<float>(out16[k]) * g));
                    }
                }
            }
        }

        long envLong(const char *name, long fallback, long low, long high)
        {
            const char *value = std::getenv(name);
            if (!value || !*value)
                return fallback;
            const long n = std::strtol(value, nullptr, 10);
            return n < low ? low : n > high ? high : n;
        }
    }

    bool requested()
    {
        const char *value = std::getenv("PS2X_AUDIO_LOWLAT"); // on by default: only an explicit 0 turns it off
        return !(value && *value == '0');
    }

    bool isOpen() { return state().deviceReady; }

    uint32_t periodFrames() { return state().deviceReady ? state().period : 0u; }

    namespace
    {
        // miniaudio's own log (what WASAPI decided: IAudioClient3 or not, the engine's periods) into the game's log; the
        // low-latency shared mode is decided inside the backend and nothing else tells which one a PC got.
        void logCallback(void *user, ma_uint32 level, const char *message)
        {
            State &s = *static_cast<State *>(user);
            std::string text = message ? message : "";
            while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
                text.pop_back();
            if (text.find("Using IAudioClient3") != std::string::npos)
                s.client3 = true;
            if (text.find("InitializeSharedAudioStream failed") != std::string::npos)
                s.refused = true;
            // miniaudio only reports these numbers through its log: read them for the fallback ladder in open().
            const auto numberAfter = [&text](const char *key) -> uint32_t
            {
                const size_t at = text.find(key);
                return at == std::string::npos ? 0u : static_cast<uint32_t>(std::strtoul(text.c_str() + at + std::strlen(key), nullptr, 10));
            };
            if (const uint32_t v = numberAfter("actualPeriodInFrames="))
                s.triedPeriod = v;
            if (const uint32_t v = numberAfter("defaultPeriodInFrames="))
                s.enginePeriod = v;
            if (const uint32_t v = numberAfter("minPeriodInFrames="))
                s.minPeriod = v;
            if (const uint32_t v = numberAfter("fundamentalPeriodInFrames="))
                s.stepPeriod = v;
            if (const uint32_t v = numberAfter("maxPeriodInFrames="))
                s.maxPeriod = v;
            if (level <= MA_LOG_LEVEL_DEBUG && !text.empty())
                std::fprintf(stderr, "[audio] miniaudio: %s\n", text.c_str());
        }

        // The asked period rounded UP to what the driver can do. Its minimum instead (128 frames = 2.7 ms on many onboard
        // chips) leaves the game no time: each late refill plays the last 128 frames twice, a pop (GitHub issue 37).
        uint32_t steppedPeriod(uint32_t asked, uint32_t step, uint32_t least, uint32_t most)
        {
            const uint32_t up = step != 0u ? (asked + step - 1u) / step * step : least;
            return std::max(most != 0u ? std::min(up, most) : up, least);
        }

        // `frames` at 48 kHz as the same time at `rate`, rounded up; a rate up to 48 kHz keeps the frames.
        uint32_t periodAtRate(uint32_t frames, uint32_t rate)
        {
            return rate > 48000u ? static_cast<uint32_t>((static_cast<uint64_t>(frames) * rate + 47999u) / 48000u) : frames;
        }

        // One device with `periodFrames` asked; false + why. The device is started.
        bool tryOpen(State &s, ma_uint32 periodFrames, std::string &why)
        {
            s.client3 = false;
            s.refused = false;
            s.triedPeriod = 0u;
            ma_device_config config = ma_device_config_init(ma_device_type_playback);
            const char *fmtEnv = std::getenv("PS2X_AUDIO_SINK_FORMAT");
            s.floatFormat = !(fmtEnv && std::string(fmtEnv) == "s16");
            config.playback.format = s.floatFormat ? ma_format_f32 : ma_format_s16;
            config.playback.channels = 2;
            // 0 = the device's own (WASAPI: the shared-mode mix format) rate: the sources make it themselves, nothing converts
            // behind them, and miniaudio keeps WASAPI's low-latency shared mode (IAudioClient3), which it switches off for
            // a rate that is not the device's. PS2X_AUDIO_SINK_RATE=<hz> forces a rate (the OS converts).
            config.sampleRate = static_cast<ma_uint32>(envLong("PS2X_AUDIO_SINK_RATE", 0, 0, 192000));
            config.periodSizeInFrames = periodFrames;
            config.periods = static_cast<ma_uint32>(envLong("PS2X_AUDIO_PERIODS", 2, 2, 4));
            config.performanceProfile = ma_performance_profile_low_latency;
            config.dataCallback = &dataCallback;
            ma_result result = ma_device_init(&s.context, &config, &s.device);
            if (result != MA_SUCCESS)
            {
                why = std::string("device open failed (") + ma_result_description(result) + ")";
                return false;
            }
            result = ma_device_start(&s.device);
            if (result != MA_SUCCESS)
            {
                why = std::string("device start failed (") + ma_result_description(result) + ")";
                ma_device_uninit(&s.device);
                return false;
            }
            s.deviceReady = true;
            s.askedPeriod = periodFrames;
            return true;
        }
    }

    bool open(std::string &why)
    {
        State &s = state();
        if (s.deviceReady)
            return true;
        // PS2X_AUDIO_SINK_BACKEND=null: miniaudio's null backend (tests on hosts without a sound device).
        const char *backend = std::getenv("PS2X_AUDIO_SINK_BACKEND");
        const bool useNull = backend && std::string(backend) == "null";
        ma_backend backends[1] = {ma_backend_null};
        ma_result result = ma_context_init(useNull ? backends : nullptr, useNull ? 1u : 0u, nullptr, &s.context);
        if (result != MA_SUCCESS)
        {
            why = std::string("no audio context (") + ma_result_description(result) + ")";
            return false;
        }
        s.contextReady = true;
        ma_log_callback callback = ma_log_callback_init(&logCallback, &s);
        ma_log_register_callback(ma_context_get_log(&s.context), callback);
        ma_uint32 asked = static_cast<ma_uint32>(envLong("PS2X_AUDIO_PERIOD_FRAMES", 240, 16, 960));
        bool opened = tryOpen(s, asked, why);
        // 240 frames are 5 ms at 48 kHz, but 2.5 ms at 96 kHz: too short for the refill, the sound pops (GitHub issue 63). Above
        // 48 kHz 10 ms are asked for, Windows' usual period: proven on a real device. A period set by hand stays as it is.
        const ma_uint32 deviceRate = opened ? s.device.playback.internalSampleRate : 0u;
        if (deviceRate > 48000u && std::getenv("PS2X_AUDIO_PERIOD_FRAMES") == nullptr)
        {
            asked = periodAtRate(480u, deviceRate);
            std::fprintf(stderr, "[audio] lowlat sink: the device runs at %u Hz, asking for %u frames\n", deviceRate, asked);
            ma_device_uninit(&s.device);
            s.deviceReady = false;
            opened = tryOpen(s, asked, why) || tryOpen(s, 240u, why);
        }
        // WASAPI takes IAudioClient3's low-latency shared mode only when the asked period is at least the driver's minimum
        // rounded to its fundamental period (miniaudio rounds a request down to a multiple and does not try when that is
        // below the request: 240 frames on a driver with a 32-frame fundamental period, 7.5 steps, silently falls back to
        // the legacy 10 ms engine period). A request is also refused when the endpoint's engine period is held by another
        // shared client (the b8 run 07 on an INZONE headset: 384 frames taken in run 04, refused after PCSX2 ran). The
        // ladder never repeats a request that was made: (a) no request made (asked below the multiple) -> the next
        // multiple up; (b) request refused -> the engine's default period once (it matches a held engine); (c) otherwise back
        // to the asked period on the legacy path. PS2X_AUDIO_SINK_MINPERIOD=0 keeps the asked period only.
        if (opened && s.context.backend == ma_backend_wasapi && !s.client3 && envLong("PS2X_AUDIO_SINK_MINPERIOD", 1, 0, 1) != 0)
        {
            const bool wasRefused = s.refused;
            const uint32_t tried = s.triedPeriod;
            // No numbers logged (no IAudioClient3 at all, or the engine period query failed): nothing different to ask.
            const uint32_t next = wasRefused ? s.enginePeriod : s.minPeriod != 0u ? steppedPeriod(s.askedPeriod, s.stepPeriod, s.minPeriod, s.maxPeriod) : 0u;
            std::fprintf(stderr, "[audio] lowlat sink: WASAPI did not take IAudioClient3 with %u frames (%s%u frames; miniaudio does not report the HRESULT); ", s.askedPeriod,
                         wasRefused ? "request refused: " : "no request made: ", wasRefused ? tried : s.minPeriod);
            if (next != 0u && next != tried && next != s.askedPeriod)
            {
                std::fprintf(stderr, "asking for %s %u frames\n", wasRefused ? "the engine's default period" : "the driver's next period up,", next);
                ma_device_uninit(&s.device);
                s.deviceReady = false;
                std::string why2;
                if (!tryOpen(s, next, why2) || !s.client3)
                {
                    if (s.deviceReady)
                    {
                        std::fprintf(stderr, "[audio] lowlat sink: no IAudioClient3 (driver, format or a held engine period); back to %u frames\n", asked);
                        ma_device_uninit(&s.device);
                        s.deviceReady = false;
                    }
                    opened = tryOpen(s, asked, why);
                }
            }
            else
                std::fprintf(stderr, "keeping %u frames (no different request to make)\n", s.askedPeriod);
        }
        if (!opened)
        {
            ma_context_uninit(&s.context);
            s.contextReady = false;
            return false;
        }
        s.period = s.device.playback.internalPeriodSizeInFrames;
        s.rate = s.device.sampleRate; // what the data callback is asked for
        const ma_uint32 rate = std::max<ma_uint32>(1u, s.device.playback.internalSampleRate);
        std::fprintf(stderr, "[audio] lowlat sink: %s, %u Hz, period %u frames (%.1f ms) x %u = %.1f ms buffered (asked %u), %s%s\n", ma_get_backend_name(s.context.backend),
                     s.device.playback.internalSampleRate, s.period, 1000.0 * s.period / rate, s.device.playback.internalPeriods,
                     1000.0 * s.period * s.device.playback.internalPeriods / rate, s.askedPeriod,
                     s.device.sampleRate == s.device.playback.internalSampleRate ? "no rate conversion" : "rate converted",
                     s.client3 ? ", WASAPI low-latency shared mode (IAudioClient3)" : "");
#if defined(MA_SUPPORT_WASAPI)
        if (s.context.backend == ma_backend_wasapi)
            std::fprintf(stderr, "[audio] lowlat sink: WASAPI buffer %u frames (%.1f ms)\n", s.device.wasapi.actualBufferSizeInFramesPlayback,
                         1000.0 * s.device.wasapi.actualBufferSizeInFramesPlayback / rate);
#endif
        std::fprintf(stderr, "[audio] lowlat sink format: callback %s %u ch %u Hz, device %s %u ch %u Hz, share mode %s, %s%s\n",
                     ma_get_format_name(s.device.playback.format), s.device.playback.channels, s.device.sampleRate,
                     ma_get_format_name(s.device.playback.internalFormat), s.device.playback.internalChannels, s.device.playback.internalSampleRate,
                     s.device.playback.shareMode == ma_share_mode_exclusive ? "exclusive" : "shared",
                     s.rate == 48000u ? "game at 48 kHz, no resample in the sink" : "game read resampled once to the device rate (sinc)",
                     s.device.playback.format == s.device.playback.internalFormat && s.device.sampleRate == s.device.playback.internalSampleRate
                         ? ", no conversion in miniaudio" : ", miniaudio converts");
        std::fprintf(stderr, "[audio] lowlat sink device \"%s\"; raylib's audio device is not opened (no 2 x 512 sub-buffers on top)\n", s.device.playback.name);
        return true;
    }

    void close()
    {
        State &s = state();
        if (s.deviceReady)
        {
            ma_device_uninit(&s.device);
            s.deviceReady = false;
        }
        if (s.contextReady)
        {
            ma_context_uninit(&s.context);
            s.contextReady = false;
        }
        s.period = 0u;
        s.rate = 0u;
    }

    namespace
    {
        int addAny(Pull pull, PullF pullF, void *user)
        {
            State &s = state();
            std::lock_guard<std::mutex> lock(s.sourcesMutex);
            for (size_t i = 0u; i < s.sources.size(); ++i)
                if (!s.sources[i].used)
                {
                    Source &source = s.sources[i];
                    source = Source{};
                    source.pull = pull;
                    source.pullF = pullF;
                    source.user = user;
                    if (pull && s.rate != 48000u && s.rate != 0u)
                        source.resampler.init(48000.0 / static_cast<double>(s.rate));
                    source.used = true;
                    return static_cast<int>(i);
                }
            return -1;
        }
    }

    int addSource(Pull pull, void *user) { return addAny(pull, nullptr, user); }
    int addSourceF(PullF pull, void *user) { return addAny(nullptr, pull, user); }
    uint32_t sampleRate() { return state().deviceReady ? state().rate : 0u; }

    void removeSource(int id)
    {
        State &s = state();
        if (id < 0 || static_cast<size_t>(id) >= s.sources.size())
            return;
        std::lock_guard<std::mutex> lock(s.sourcesMutex);
        s.sources[static_cast<size_t>(id)] = Source{};
    }

    void setMute(bool mute) { state().mute.store(mute, std::memory_order_relaxed); }

    void setSkipMute(bool mute) { state().skipMute.store(mute, std::memory_order_relaxed); }

    void setHold(bool hold) { state().hold.store(hold, std::memory_order_release); }

    bool hold() { return state().hold.load(std::memory_order_acquire); }

    void setSumLimiter(bool on) { state().limit.store(on, std::memory_order_relaxed); }

    SumStats sumStats()
    {
        State &s = state();
        SumStats r;
        r.limiter = s.limit.load(std::memory_order_relaxed);
        r.overBefore = s.overBefore.exchange(0u, std::memory_order_relaxed);
        r.overAfter = s.overAfter.exchange(0u, std::memory_order_relaxed);
        r.peak = s.peak.exchange(0.0f, std::memory_order_relaxed);
        return r;
    }
}
