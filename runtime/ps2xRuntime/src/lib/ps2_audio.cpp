#include "runtime/ps2_audio.h"
#include "runtime/ps2_memory.h"
#include "ps2_host_backend.h"
#include "raylib.h"
#include "ps2_audio_queue.h"
#include "runtime/ps2_audio_sink.h"
#include "ThreadPriority.h"
#include "runtime/ps2_fast_forward.h"
#include <string_view>
#include <algorithm>
#include <cmath>
#include <span>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <thread>
#include <vector>

namespace
{
    std::vector<uint8_t> buildWavFromPcm(const int16_t *pcm, size_t sampleCount, uint32_t sampleRate)
    {
        const uint32_t dataSize = static_cast<uint32_t>(sampleCount * 2);
        const uint32_t fileSize = 36 + dataSize;
        std::vector<uint8_t> wav(8 + fileSize);

        uint8_t *p = wav.data();
        p[0] = 'R';
        p[1] = 'I';
        p[2] = 'F';
        p[3] = 'F';
        p[4] = static_cast<uint8_t>(fileSize);
        p[5] = static_cast<uint8_t>(fileSize >> 8);
        p[6] = static_cast<uint8_t>(fileSize >> 16);
        p[7] = static_cast<uint8_t>(fileSize >> 24);
        p[8] = 'W';
        p[9] = 'A';
        p[10] = 'V';
        p[11] = 'E';
        p[12] = 'f';
        p[13] = 'm';
        p[14] = 't';
        p[15] = ' ';
        p[16] = 16;
        p[17] = 0;
        p[18] = 0;
        p[19] = 0;
        p[20] = 1;
        p[21] = 0;
        p[22] = 1;
        p[23] = 0;
        p[24] = static_cast<uint8_t>(sampleRate);
        p[25] = static_cast<uint8_t>(sampleRate >> 8);
        p[26] = static_cast<uint8_t>(sampleRate >> 16);
        p[27] = static_cast<uint8_t>(sampleRate >> 24);
        const uint32_t byteRate = sampleRate * 2;
        p[28] = static_cast<uint8_t>(byteRate);
        p[29] = static_cast<uint8_t>(byteRate >> 8);
        p[30] = static_cast<uint8_t>(byteRate >> 16);
        p[31] = static_cast<uint8_t>(byteRate >> 24);
        p[32] = 2;
        p[33] = 0;
        p[34] = 16;
        p[35] = 0;
        p[36] = 'd';
        p[37] = 'a';
        p[38] = 't';
        p[39] = 'a';
        p[40] = static_cast<uint8_t>(dataSize);
        p[41] = static_cast<uint8_t>(dataSize >> 8);
        p[42] = static_cast<uint8_t>(dataSize >> 16);
        p[43] = static_cast<uint8_t>(dataSize >> 24);
        if (dataSize != 0u)
            std::memcpy(p + 44, pcm, dataSize);
        return wav;
    }

}

namespace ps2_vag
{
    bool decode(const uint8_t *data, uint32_t sizeBytes,
                std::vector<int16_t> &outPcm, uint32_t &outSampleRate);
}

struct PS2AudioBackend::Impl
{
    struct TrackedSound
    {
        Sound snd;
        uint32_t sampleKey;
    };
    std::vector<TrackedSound> activeSounds;
    // The queue between the emulated SPU2 and the sound card (ps2_audio_queue.h).
    ps2_audio::HostAudioQueue queue{queueConfig()};
    std::mutex pcmMutex;
    AudioStream stream{};
    bool streamReady = false;
    int sinkSource = -1; // PS2X_AUDIO_LOWLAT: this backend as a pull source of ps2_audio_sink
    bool ffDropping = false; // under pcmMutex
    // PS2X_AUDIO_DUMP_OUT=<file.wav>: what the sound card (or the null sink) got, after the queue (rate control,
    // time-stretch, gaps). PS2X_AUDIO_DUMP, what the SPU2 made before it, is written by IopSpu2 alone.
    std::FILE *dumpOut = nullptr;
    uint32_t dumpOutBytes = 0u;
    static Impl *streamOwner;

    // Under pcmMutex, right after a pull.
    void writeOut(const int16_t *output, size_t frames)
    {
        if (!dumpOut || frames * 4u > 0xFFFFFF00u - dumpOutBytes)
            return;
        const size_t written = std::fwrite(output, sizeof(int16_t), frames * 2u, dumpOut);
        dumpOutBytes += static_cast<uint32_t>(written * sizeof(int16_t));
    }

    static std::FILE *openWav(const char *variable)
    {
        const char *path = std::getenv(variable);
        if (!path || !*path)
            return nullptr;
        std::FILE *file = std::fopen(path, "wb");
        if (file)
        {
            std::array<uint8_t, 44> header{};
            std::fwrite(header.data(), 1u, header.size(), file);
        }
        return file;
    }
    // PS2X_AUDIO_NULL_SINK=1: no sound card; a thread pulls 512 frames every 10.67 ms of real time, as a card would
    // (tests on hosts without a sound device, where miniaudio fails to open one and nothing pulls the queue).
    std::thread nullSink;
    std::atomic<bool> nullSinkStop{false};
    std::atomic<bool> nullSinkRunning{false};
    bool destroying = false;

    static bool nullSinkRequested()
    {
        const char *value = std::getenv("PS2X_AUDIO_NULL_SINK");
        return value && *value && *value != '0';
    }

    void startNullSink()
    {
        nullSinkStop = false;
        nullSinkRunning = true;
        nullSink = std::thread([this]() {
            using Clock = std::chrono::steady_clock;
            const auto period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(512.0 / 48000.0));
            std::vector<int16_t> output(512u * 2u);
            auto next = Clock::now();
            while (!nullSinkStop.load(std::memory_order_relaxed))
            {
                audioThreadStart();
                next += period;
                std::this_thread::sleep_until(next);
                const auto now = Clock::now();
                if (now - next > std::chrono::milliseconds(200))
                    next = now; // starved for long: a card's clock does not bunch up its pulls either
                std::lock_guard<std::mutex> lock(pcmMutex);
                std::fill(output.begin(), output.end(), int16_t{0});
                queue.pull(output.data(), 512u);
                writeOut(output.data(), 512u);
            }
        });
    }

    void stopNullSink()
    {
        if (!nullSinkRunning)
            return;
        nullSinkStop = true;
        if (nullSink.joinable())
            nullSink.join();
        nullSinkRunning = false;
    }

    static ps2_audio::QueueConfig queueConfig()
    {
        ps2_audio::QueueConfig config;
        const char *rate = std::getenv("PS2X_AUDIO_RATE_CONTROL");
        config.rateControl = !(rate && *rate == '0');
        const char *stretch = std::getenv("PS2X_AUDIO_STRETCH");
        config.stretch = !(stretch && *stretch == '0');
        // PS2X_AUDIO_PRIME_MS=<50..500>: a fixed prime without the adaptive growth (100 = the B3.1 behaviour).
        if (const char *prime = std::getenv("PS2X_AUDIO_PRIME_MS"); prime && *prime)
        {
            const long ms = std::strtol(prime, nullptr, 10);
            if (ms >= 50 && ms <= 500)
            {
                config.primeSamples = static_cast<size_t>(ms) * 96u;
                config.adaptivePrime = false;
            }
        }
        // PS2X_AUDIO_LATENCY_MS=<40..300> ([Audio] Latency): the queue's target in ms, the prime 30 ms below it (at
        // least 20 ms) and never grown above it; it overrides PS2X_AUDIO_PRIME_MS. Unset or out of range: off.
        if (const char *latency = std::getenv("PS2X_AUDIO_LATENCY_MS"); latency && *latency)
        {
            const long ms = std::strtol(latency, nullptr, 10);
            if (ms >= 40 && ms <= 300)
            {
                config.latencySamples = static_cast<size_t>(ms) * 96u;
                config.targetSamples = config.latencySamples;
                config.primeSamples = static_cast<size_t>(std::max(ms - 30, 20L)) * 96u;
                config.primeMaxSamples = config.latencySamples;
                config.adaptivePrime = true;
                std::fprintf(stderr, "[audio] latency %ld ms (prime %ld ms)\n", ms, std::max(ms - 30, 20L));
            }
            else
                std::fprintf(stderr, "[audio] PS2X_AUDIO_LATENCY_MS=%s ignored (40..300)\n", latency);
        }
        // LowLat is on by default (11-14): PS2X_AUDIO_LOWLAT unset, empty or anything but 0 ([Audio] LowLat missing or 1) = the
        // small adaptive queue (ps2_audio_queue.h; it supersedes the latency knob); PS2X_AUDIO_LOWLAT=0 ([Audio] LowLat=0) = off.
        // The same rule is in ps2_audio_sink_impl.h requested() and iop_spu2.h flushFramesFromEnv().
        // Test-only sub-knobs: PS2X_AUDIO_LOWLAT_K (burst factor, 2), _EXTRA (frames, 240), _MIN_MS (15), _MAX_MS (150).
        if (const char *low = std::getenv("PS2X_AUDIO_LOWLAT"); !(low && *low == '0'))
        {
            config.lowLat = true;
            config.latencySamples = 0u;
            config.adaptivePrime = false;
            config.stretchOnLevel = 0.0;
            if (const char *v = std::getenv("PS2X_AUDIO_LOWLAT_STRETCH"); v && *v) // test-only: 0 = no speed-triggered stretch under lowlat
                config.lowSpeedStretch = *v != '0';
            if (const char *v = std::getenv("PS2X_AUDIO_LOWLAT_K"); v && *v)
                config.lowBurstK = std::clamp(std::atof(v), 1.0, 8.0);
            if (const char *v = std::getenv("PS2X_AUDIO_LOWLAT_EXTRA"); v && *v)
                config.lowExtraFrames = std::clamp(std::atof(v), 0.0, 4800.0);
            if (const char *v = std::getenv("PS2X_AUDIO_LOWLAT_MIN_MS"); v && *v)
                config.lowMinSamples = static_cast<size_t>(std::clamp(std::atol(v), 5L, 100L)) * 96u;
            if (const char *v = std::getenv("PS2X_AUDIO_LOWLAT_MAX_MS"); v && *v)
                config.lowMaxSamples = static_cast<size_t>(std::clamp(std::atol(v), 30L, 300L)) * 96u;
            if (const char *v = std::getenv("PS2X_AUDIO_LOWLAT_REFILL_MS"); v && *v) // 0: resume at the prime (the s12 behaviour)
                config.lowRefillSamples = std::atol(v) <= 0 ? static_cast<size_t>(-1) / 4u : static_cast<size_t>(std::clamp(std::atol(v), 1L, 100L)) * 96u;
            if (const char *v = std::getenv("PS2X_AUDIO_LOWLAT_STEER_MS"); v && *v) // 0: no steering
                config.lowSteerStartSamples = static_cast<size_t>(std::clamp(std::atol(v), 0L, 100L)) * 96u;
            if (const char *v = std::getenv("PS2X_AUDIO_LOWLAT_STEER_MIN"); v && *v)
                config.lowSteerMin = std::clamp(std::atof(v), 0.5, 1.0);
            // s24 (test / listen packet): the rate control's cap (fraction, default 0.0017 = 3 cents; the 11-13 build had 0.02) and slew per frame
            // (default 2e-7; was 1e-6); "old B" = RATE_MAX=0.02 RATE_SLEW=1e-6 STEER_MIN=0.8 EXTRA=240.
            if (const char *v = std::getenv("PS2X_AUDIO_LOWLAT_RATE_MAX"); v && *v)
                config.lowRateMax = std::clamp(std::atof(v), 0.0, 0.05);
            if (const char *v = std::getenv("PS2X_AUDIO_LOWLAT_RATE_SLEW"); v && *v)
                config.lowRateSlew = std::clamp(std::atof(v), 1e-8, 1e-4);
            config.lowMinSamples = std::min(config.lowMinSamples, config.lowMaxSamples); // MIN_MS above MAX_MS: std::clamp(lo > hi) is undefined
            // PS2X_AUDIO_SLOWGUARD=1: the stretch starts at the first slow fields the EE scheduler reports (ps2_audio_pace.h)
            // with a deeper target while slow, shorter stretch pieces and a period-matched concealment. Default off; on by
            // default with the field at 60 ticks (PS2X_FIELD_60=1|2, whose first seconds after a step-up can run slow);
            // PS2X_AUDIO_SLOWGUARD=0 turns it off there too.
            const char *slowKnob = std::getenv("PS2X_AUDIO_SLOWGUARD");
            const char *field60 = std::getenv("PS2X_FIELD_60");
            const bool field60On = field60 && (std::string_view(field60) == "1" || std::string_view(field60) == "2");
            if (slowKnob && *slowKnob ? *slowKnob == '1' : field60On)
            {
                config.slowGuard = true;
                if (const char *t = std::getenv("PS2X_AUDIO_SLOWGUARD_TARGET_MS"); t && *t) // test-only: 20..150 ms
                    config.slowTargetSamples = static_cast<size_t>(std::clamp(std::atol(t), 20L, 150L)) * 96u;
                std::fprintf(stderr, "[audio] slow guard on: below %.3f field speed, target %zu ms while slow, hold %.1f s\n",
                             config.slowOnSpeed, config.slowTargetSamples / 96u, config.slowHoldSeconds);
            }
            config.ringSamples = std::max(config.ringSamples, config.lowMaxSamples + 24000u);
            std::fprintf(stderr, "[audio] lowlat queue: target %zu..%zu ms, burst factor %.1f, refill %zu ms, steer below %zu ms down to %.2f, rate control +-%.2f%%\n", config.lowMinSamples / 96u,
                         config.lowMaxSamples / 96u, config.lowBurstK, std::min<size_t>(config.lowRefillSamples, 9999u * 96u) / 96u, config.lowSteerStartSamples / 96u, config.lowSteerMin, config.lowRateMax * 100.0);
        }
        // The ring holds the target (prime + 50 ms) and a burst of 100 ms above it.
        config.ringSamples = std::max(config.ringSamples,
                                      std::max(config.primeSamples + 4800u, config.targetSamples) + 9600u);
        return config;
    }

    // The sound card's thread (and the null sink's): HIGHEST once, and the "[prio]" line a few seconds in.
    static void audioThreadStart()
    {
        static thread_local bool raised = false;
        if (!raised)
        {
            raised = true;
            ThreadPriority::RaiseCurrentThread(ThreadPriority::Level::Highest);
        }
        static const auto first = std::chrono::steady_clock::now();
        if (std::chrono::steady_clock::now() - first > std::chrono::seconds(5))
            ThreadPriority::PrintOnce();
    }

    static void audioCallback(void *buffer, unsigned int frames)
    {
        audioThreadStart();
        auto *output = static_cast<int16_t *>(buffer);
        std::fill_n(output, static_cast<size_t>(frames) * 2u, int16_t{0});
        Impl *owner = streamOwner;
        if (!owner)
            return;
        std::lock_guard<std::mutex> lock(owner->pcmMutex);
        owner->queue.pull(output, frames);
        owner->writeOut(output, frames);
    }

    // The same pull for ps2_audio_sink (the buffer is zeroed by the sink): float at the device's rate, no rounding to s16.
    static void sinkPull(void *user, float *output, uint32_t frames)
    {
        audioThreadStart();
        auto *owner = static_cast<Impl *>(user);
        std::lock_guard<std::mutex> lock(owner->pcmMutex);
        owner->queue.pullFloat(output, frames);
        owner->writeOutFloat(output, frames);
    }

    // The float AudioStream (raylib's device, lowlat queue, our sink not open): the same read without the s16 rounding.
    static void audioCallbackFloat(void *buffer, unsigned int frames)
    {
        audioThreadStart();
        auto *output = static_cast<float *>(buffer);
        std::fill_n(output, static_cast<size_t>(frames) * 2u, 0.0f);
        Impl *owner = streamOwner;
        if (!owner)
            return;
        std::lock_guard<std::mutex> lock(owner->pcmMutex);
        owner->queue.pullFloat(output, frames);
        owner->writeOutFloat(output, frames);
    }

    // PS2X_AUDIO_DUMP_OUT takes s16 (the WAV header says 48 kHz: with another device rate the dump is at that rate).
    void writeOutFloat(const float *output, size_t frames)
    {
        if (!dumpOut)
            return;
        dump16.resize(frames * 2u);
        for (size_t i = 0u; i < frames * 2u; ++i)
            dump16[i] = static_cast<int16_t>(std::lrintf(std::clamp(output[i], -1.0f, 1.0f) * 32767.0f));
        writeOut(dump16.data(), frames);
    }
    std::vector<int16_t> dump16;

    void finishDump()
    {
        finishWav(dumpOut, dumpOutBytes);
    }

    static void finishWav(std::FILE *&dump, uint32_t dumpBytes)
    {
        if (!dump)
            return;
        auto header = buildWavFromPcm(nullptr, 0u, 48000u);
        header[22] = 2;
        header[28] = 0;
        header[29] = 0xEE;
        header[30] = 2;
        header[32] = 4;
        const uint32_t length = dumpBytes + 36u;
        for (uint32_t byte = 0u; byte < 4u; ++byte)
        {
            header[4u + byte] = static_cast<uint8_t>(length >> (byte * 8u));
            header[40u + byte] = static_cast<uint8_t>(dumpBytes >> (byte * 8u));
        }
        std::fseek(dump, 0, SEEK_SET);
        std::fwrite(header.data(), 1u, header.size(), dump);
        std::fclose(dump);
        dump = nullptr;
    }
};

PS2AudioBackend::Impl *PS2AudioBackend::Impl::streamOwner = nullptr;

PS2AudioBackend::PS2AudioBackend() : m_impl(std::make_unique<Impl>())
{
}

PS2AudioBackend::~PS2AudioBackend()
{
    if (m_impl)
    {
        m_impl->destroying = true;
        stopAll();
        setAudioReady(false);
        m_impl->stopNullSink();
    }
}

void PS2AudioBackend::setAudioReady(bool ready)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    // Without a sound device the runtime reports "not ready" (and never calls this again); the null sink needs none.
    if (!ready && !m_audioReady && !m_impl->destroying && Impl::nullSinkRequested())
        ready = true;
    if (ready == m_audioReady)
        return;
    m_audioReady = ready;
#if !defined(PLATFORM_VITA)
    if (ready)
    {
        const char *audioStats = std::getenv("PS2X_AUDIO_STATS");
        m_impl->queue.statsEnabled = audioStats && *audioStats && *audioStats != '0';
        m_impl->queue.statsStart = std::chrono::steady_clock::now();
        const char *audioMute = std::getenv("PS2X_AUDIO_MUTE");
        if (audioMute && *audioMute && *audioMute != '0' && ps2_audio_sink::isOpen())
            ps2_audio_sink::setMute(true);
        else if (audioMute && *audioMute && *audioMute != '0' && IsAudioDeviceReady())
            SetMasterVolume(0.0f);
        m_impl->dumpOut = Impl::openWav("PS2X_AUDIO_DUMP_OUT"); // before the card or the sink starts pulling
        m_impl->dumpOutBytes = 0u;
        if (Impl::nullSinkRequested())
        {
            m_impl->startNullSink();
        }
        else if (ps2_audio_sink::isOpen())
        {
            m_impl->queue.setOutputRate(ps2_audio_sink::sampleRate());
            m_impl->sinkSource = ps2_audio_sink::addSourceF(&Impl::sinkPull, m_impl.get());
            m_impl->streamReady = m_impl->sinkSource >= 0;
            if (m_impl->streamReady)
                Impl::streamOwner = m_impl.get();
        }
        else
        {
            SetAudioStreamBufferSizeDefault(512);
            // lowlat queue: a float32 stream (raylib mixes float; an s16 stream was rounded here and converted again there)
            const bool floatStream = m_impl->queue.config().lowLat;
            m_impl->queue.setOutputRate(48000u);
            m_impl->stream = LoadAudioStream(48000, floatStream ? 32 : 16, 2);
            m_impl->streamReady = m_impl->stream.buffer != nullptr;
            if (m_impl->streamReady)
            {
                Impl::streamOwner = m_impl.get();
                SetAudioStreamCallback(m_impl->stream, floatStream ? &Impl::audioCallbackFloat : &Impl::audioCallback);
                PlayAudioStream(m_impl->stream);
            }
        }
    }
    else
    {
        if (m_impl->streamReady && m_impl->sinkSource >= 0)
        {
            ps2_audio_sink::removeSource(m_impl->sinkSource);
            m_impl->sinkSource = -1;
            m_impl->streamReady = false;
            Impl::streamOwner = nullptr;
        }
        else if (m_impl->streamReady)
        {
            StopAudioStream(m_impl->stream);
            UnloadAudioStream(m_impl->stream);
            m_impl->streamReady = false;
            Impl::streamOwner = nullptr;
        }
        m_impl->stopNullSink();
        m_impl->finishDump();
        resetPcm();
    }
#endif
}

void PS2AudioBackend::resetPcm()
{
    std::lock_guard<std::mutex> lock(m_impl->pcmMutex);
    m_impl->queue.reset();
}

void PS2AudioBackend::submitPcm(std::span<const int16_t> samples)
{
    // The thread that makes the PCM (the SPU2 mix) runs at HIGHEST too, once.
    static thread_local bool producerRaised = false;
    if (!producerRaised)
    {
        producerRaised = true;
        ThreadPriority::RaiseCurrentThread(ThreadPriority::Level::Highest, ThreadPriority::Slot::Audio);
    }
    std::lock_guard<std::mutex> lock(m_impl->pcmMutex);
    if (!m_impl->streamReady && !m_impl->nullSinkRunning)
        return;
    // Fast-forward: the SPU2 makes far more than real time; it is dropped (the EE never waits for the sound card), the
    // queue is emptied once, and after the release it refills to its prime.
    if (ps2x::ff::active())
    {
        if (!m_impl->ffDropping)
        {
            m_impl->ffDropping = true;
            m_impl->queue.reset();
        }
        return;
    }
    m_impl->ffDropping = false;
    m_impl->queue.submit(samples, std::chrono::steady_clock::now());
}

void PS2AudioBackend::onVagTransfer(const uint8_t *rdram, uint32_t srcAddr, uint32_t sizeBytes)
{
    if (!rdram || sizeBytes < 48)
        return;

    const uint32_t physAddr = srcAddr & PS2_RAM_MASK;
    if (physAddr + sizeBytes > PS2_RAM_SIZE)
        return;

    std::vector<int16_t> pcm;
    uint32_t sampleRate = 44100;
    if (!ps2_vag::decode(rdram + physAddr, sizeBytes, pcm, sampleRate))
        return;

    std::lock_guard<std::mutex> lock(m_mutex);
    DecodedSample sample;
    sample.pcm = std::move(pcm);
    sample.sampleRate = sampleRate;
    m_sampleBank[physAddr] = std::move(sample);
    m_mostRecentSampleKey = physAddr;
}

void PS2AudioBackend::onVagTransferFromBuffer(const uint8_t *data, uint32_t sizeBytes, uint32_t keyAddr)
{
    if (!data || sizeBytes < 48)
        return;

    std::vector<int16_t> pcm;
    uint32_t sampleRate = 44100;
    if (!ps2_vag::decode(data, sizeBytes, pcm, sampleRate))
        return;

    const uint32_t physAddr = keyAddr & PS2_RAM_MASK;
    std::lock_guard<std::mutex> lock(m_mutex);
    DecodedSample sample;
    sample.pcm = std::move(pcm);
    sample.sampleRate = sampleRate;
    m_sampleBank[physAddr] = sample;
    m_mostRecentSampleKey = physAddr;
    m_loadOrderSamples.push_back(std::move(sample));
    m_loadOrderSampleKeys.push_back(physAddr);
    constexpr size_t kMaxLoadOrderSamples = 32;
    if (m_loadOrderSamples.size() > kMaxLoadOrderSamples)
    {
        m_loadOrderSamples.erase(m_loadOrderSamples.begin());
        m_loadOrderSampleKeys.erase(m_loadOrderSampleKeys.begin());
    }
}

namespace
{
    constexpr uint32_t LIBSD_CMD_SET_VOICE = 0x8010u;
}

void PS2AudioBackend::onSoundCommand(uint32_t sid, uint32_t rpcNum,
                                     const uint8_t *sendBuf, uint32_t sendSize,
                                     uint8_t *recvBuf, uint32_t recvSize)
{
    if (sid != 0x80000701u)
        return;

    if ((rpcNum == LIBSD_CMD_SET_VOICE || (rpcNum & 0xFF00u) == 0x8100u) &&
        sendBuf && sendSize >= 20)
    {
        uint32_t sampleAddr = 0;
        uint32_t voiceIndex = 0xFFFFFFFFu;
        for (int vo = 4; vo >= 0 && voiceIndex == 0xFFFFFFFFu; vo -= 4)
        {
            if (vo < static_cast<int>(sendSize))
            {
                uint32_t v = 0;
                std::memcpy(&v, sendBuf + vo, sizeof(v));
                if (v < 24u)
                    voiceIndex = v;
            }
        }

        constexpr uint32_t kMinPlausibleAddr = 0x1000u;
        for (int off = 12; off <= 24 && sampleAddr == 0; off += 4)
        {
            if (sendSize >= static_cast<uint32_t>(off + 4))
            {
                uint32_t cand = 0;
                std::memcpy(&cand, sendBuf + off, sizeof(cand));
                if (cand >= kMinPlausibleAddr && (cand <= PS2_RAM_MASK || (cand & ~PS2_RAM_MASK) == 0))
                    sampleAddr = cand;
            }
        }
        if (sampleAddr == 0)
            sampleAddr = m_mostRecentSampleKey;

        float pitch = 1.0f;
        if (sendSize >= 12)
        {
            uint16_t pitchHalf = 0;
            std::memcpy(&pitchHalf, sendBuf + 8, sizeof(pitchHalf));
            if (pitchHalf != 0)
                pitch = 4096.0f / static_cast<float>(pitchHalf);
        }
        play(sampleAddr, pitch, 1.0f, voiceIndex);
    }
}

void PS2AudioBackend::play(uint32_t sampleAddr, float pitch, float volume, uint32_t voiceIndex)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    DecodedSample *sampleToPlay = nullptr;
    uint32_t sampleKey = 0;

    auto it = m_sampleBank.find(sampleAddr & PS2_RAM_MASK);
    if (it != m_sampleBank.end())
    {
        sampleToPlay = &it->second;
        sampleKey = it->first;
    }
    else if (voiceIndex != 0xFFFFFFFFu &&
             voiceIndex < m_loadOrderSamples.size() &&
             voiceIndex < m_loadOrderSampleKeys.size())
    {
        sampleToPlay = &m_loadOrderSamples[voiceIndex];
        sampleKey = m_loadOrderSampleKeys[voiceIndex];
    }
    else
    {
        it = m_sampleBank.find(m_mostRecentSampleKey);
        if (it == m_sampleBank.end())
            return;
        sampleToPlay = &it->second;
        sampleKey = it->first;
    }
    if (!sampleToPlay || sampleToPlay->pcm.empty())
        return;

    const bool isBgm = (sampleToPlay->pcm.size() > static_cast<size_t>(sampleToPlay->sampleRate * 5));
    playDecodedSample(sampleKey, *sampleToPlay, pitch, volume, isBgm);
}

void PS2AudioBackend::pruneFinishedSounds()
{
#if defined(PLATFORM_VITA)
    return;
#else
    auto &sounds = m_impl->activeSounds;
    auto it = sounds.begin();
    while (it != sounds.end())
    {
        if (!IsSoundPlaying(it->snd))
        {
            UnloadSound(it->snd);
            it = sounds.erase(it);
        }
        else
        {
            ++it;
        }
    }
#endif
}

void PS2AudioBackend::playDecodedSample(uint32_t sampleKey, DecodedSample &sample, float pitch, float volume,
                                        bool isBgm)
{
#if defined(PLATFORM_VITA)
    (void)sampleKey;
    (void)sample;
    (void)pitch;
    (void)volume;
    (void)isBgm;
    return;
#else
    if (!m_audioReady || m_impl->nullSinkRunning || sample.pcm.empty() || !IsAudioDeviceReady()) // the null sink: maybe no device at all; the lowlat sink: raylib has none
        return;

    pruneFinishedSounds();

    for (const auto &t : m_impl->activeSounds)
    {
        if (t.sampleKey == sampleKey && IsSoundPlaying(t.snd))
            return;
    }

    auto &sounds = m_impl->activeSounds;
    if (isBgm)
    {
        for (auto it = sounds.begin(); it != sounds.end();)
        {
            if (IsSoundPlaying(it->snd))
            {
                StopSound(it->snd);
                UnloadSound(it->snd);
                it = sounds.erase(it);
            }
            else
                ++it;
        }
    }

    constexpr int kMaxConcurrentSounds = 4;
    while (static_cast<int>(sounds.size()) >= kMaxConcurrentSounds)
    {
        StopSound(sounds.front().snd);
        UnloadSound(sounds.front().snd);
        sounds.erase(sounds.begin());
    }

    std::vector<uint8_t> wav = buildWavFromPcm(sample.pcm.data(), sample.pcm.size(), sample.sampleRate);
    Wave wave = LoadWaveFromMemory(".wav", wav.data(), static_cast<int>(wav.size()));
    if (wave.frameCount <= 0)
        return;
    Sound snd = LoadSoundFromWave(wave);
    UnloadWave(wave);
    SetSoundPitch(snd, pitch);
    SetSoundVolume(snd, volume);
    m_impl->activeSounds.push_back({snd, sampleKey});
    PlaySound(snd);
#endif
}

void PS2AudioBackend::stop(uint32_t voiceId)
{
    (void)voiceId;
}

void PS2AudioBackend::stopAll()
{
    std::lock_guard<std::mutex> lock(m_mutex);
#if defined(PLATFORM_VITA)
    return;
#else
    for (auto &t : m_impl->activeSounds)
    {
        StopSound(t.snd);
        UnloadSound(t.snd);
    }
    m_impl->activeSounds.clear();
#endif
}

ps2_audio::HealthSnapshot ps2_audio::health()
{
    HealthSnapshot h;
    h.underruns = g_health.underruns.load(std::memory_order_relaxed);
    h.steeredFrames = g_health.steeredFrames.load(std::memory_order_relaxed);
    h.stretchStarts = g_health.stretchStarts.load(std::memory_order_relaxed);
    h.speed = static_cast<double>(g_health.speedPermille.load(std::memory_order_relaxed)) / 1000.0;
    return h;
}
