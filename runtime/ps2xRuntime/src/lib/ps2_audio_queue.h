#pragma once
// The host audio queue of PS2AudioBackend (ps2_audio.cpp), apart from raylib so that it can be simulated
// (audio_sim.cpp): the emulated SPU2 submits PCM made in IOP time, the sound card's callback
// pulls 48 kHz stereo in real time. Between the two: a ring with a target level, a fine rate control (up to 0.5%
// faster or slower) and, when the game runs below full speed, a time-stretch that keeps the pitch.
#include <algorithm>
#include <atomic>
#include <bit>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <type_traits>
#include <vector>
#include "ps2_audio_pace.h"
#include "ps2_audio_sinc.h"

namespace ps2_audio
{
    // Audio health totals since start, for anything that must see the sound break while it happens (the field60 load
    // guard): written by the queue under its owner's lock, read from any thread (PS2X_AUDIO_STATS not needed).
    struct HealthCounters
    {
        std::atomic<uint64_t> underruns{0u};     // the queue ran dry (a cut, concealed)
        std::atomic<uint64_t> steeredFrames{0u}; // lowlat frames played below 0.975 rate (pitch down for a speed dip)
        std::atomic<uint64_t> stretchStarts{0u}; // time-stretch switched on (speed, queue or drain)
        std::atomic<uint32_t> speedPermille{1000u}; // smoothed SPU2 output per real second / 48000, in 1/1000
    };
    inline HealthCounters g_health;

    // PS2X_AUDIO_STRETCH: time-stretch (WSOLA, the method of SoundTouch's TDStretch that PCSX2 uses) for when the game
    // runs below full speed. The emulated SPU2 then makes less than 48000 frames per real second and the sound card
    // ran dry: cuts every few hundred ms at 83% speed on 2 cores (PROGRESS §69). Stretched, the sound is continuous and
    // keeps its pitch, only slower, like the game. Interleaved stereo 48 kHz.
    class TimeStretch
    {
    public:
        static constexpr size_t kSequence = 1920u; // 40 ms per piece
        static constexpr size_t kOverlap = 384u;   // 8 ms cross-fade between pieces
        static constexpr size_t kSeek = 720u;      // 15 ms searched for the best splice

        // PS2X_AUDIO_SLOWGUARD: shorter pieces, overlap and seek, so the first output comes after seek + sequence = 28 ms
        // of input instead of 55 ms (a lowlat queue of 15-30 ms ran dry while the stretch was still filling up).
        void configure(size_t sequence, size_t overlap, size_t seek)
        {
            m_overlap = std::min(overlap, kOverlap);
            m_sequence = std::max(sequence, 2u * m_overlap + 1u);
            m_seek = std::max<size_t>(seek, 1u);
        }
        size_t holdFrames() const { return m_seek + m_sequence; }

        void reset()
        {
            m_input.clear();
            m_inputPos = 0u;
            m_skipFraction = 0.0;
            m_haveTail = false;
        }

        void push(std::span<const int16_t> samples)
        {
            m_input.reserve(m_input.size() + samples.size());
            for (const int16_t sample : samples)
                m_input.push_back(static_cast<float>(sample));
        }

        // Appends stretched frames to out: each piece outputs m_sequence - m_overlap frames and consumes
        // tempo * (m_sequence - m_overlap) input frames (tempo < 1: more output than input).
        void process(double tempo, std::vector<int16_t> &out)
        {
            while (availableFrames() >= m_seek + m_sequence)
            {
                const size_t offset = m_haveTail ? bestOffset() : 0u;
                const float *piece = m_input.data() + (m_inputPos + offset) * 2u;
                for (size_t i = 0u; i < m_overlap; ++i)
                {
                    const float w = static_cast<float>(i) / static_cast<float>(m_overlap);
                    for (size_t c = 0u; c < 2u; ++c)
                    {
                        const float value = m_haveTail ? m_tail[i * 2u + c] * (1.0f - w) + piece[i * 2u + c] * w : piece[i * 2u + c];
                        out.push_back(clamp16(value));
                    }
                }
                for (size_t i = m_overlap; i < m_sequence - m_overlap; ++i)
                    for (size_t c = 0u; c < 2u; ++c)
                        out.push_back(clamp16(piece[i * 2u + c]));
                std::copy(piece + (m_sequence - m_overlap) * 2u, piece + m_sequence * 2u, m_tail.begin());
                m_haveTail = true;
                const double skip = tempo * static_cast<double>(m_sequence - m_overlap) + m_skipFraction;
                const size_t whole = static_cast<size_t>(skip);
                m_skipFraction = skip - static_cast<double>(whole);
                m_inputPos += whole;
            }
            // Drop consumed input now and then.
            if (m_inputPos > 16384u)
            {
                m_input.erase(m_input.begin(), m_input.begin() + static_cast<std::ptrdiff_t>(m_inputPos * 2u));
                m_inputPos = 0u;
            }
        }

        // Leaving the stretch: the input not yet consumed goes out as it is.
        void flush(std::vector<int16_t> &out)
        {
            for (size_t i = m_inputPos * 2u; i < m_input.size(); ++i)
                out.push_back(clamp16(m_input[i]));
            reset();
        }

        // Input samples held here, not yet output (they reach the queue later, or at flush).
        size_t heldSamples() const { return m_input.size() - m_inputPos * 2u; }

    private:
        size_t availableFrames() const { return m_input.size() / 2u - m_inputPos; }

        static int16_t clamp16(float value)
        {
            return static_cast<int16_t>(std::clamp(value, -32768.0f, 32767.0f));
        }

        // The offset within m_seek whose first m_overlap frames best match the previous piece's tail (normalized cross-
        // correlation of the summed channels, every other frame).
        size_t bestOffset() const
        {
            const float *base = m_input.data() + m_inputPos * 2u;
            size_t best = 0u;
            double bestScore = -1e300;
            for (size_t offset = 0u; offset < m_seek; ++offset)
            {
                const float *candidate = base + offset * 2u;
                double correlation = 0.0, energy = 1e-9;
                for (size_t i = 0u; i < m_overlap; i += 2u)
                {
                    const float a = m_tail[i * 2u] + m_tail[i * 2u + 1u];
                    const float b = candidate[i * 2u] + candidate[i * 2u + 1u];
                    correlation += static_cast<double>(a) * b;
                    energy += static_cast<double>(b) * b;
                }
                const double score = correlation / std::sqrt(energy);
                if (score > bestScore)
                {
                    bestScore = score;
                    best = offset;
                }
            }
            return best;
        }

        std::vector<float> m_input;
        size_t m_inputPos = 0u; // frames of m_input already consumed
        double m_skipFraction = 0.0;
        std::array<float, kOverlap * 2u> m_tail{};
        size_t m_sequence = kSequence, m_overlap = kOverlap, m_seek = kSeek;
        bool m_haveTail = false;
    };

    // The defaults since 2026-11-02 (finding 014, audio_sim.cpp): the PC's stutter came from speeds of 0.97-0.995 and
    // dips of 2-8%, which the stretch (below 0.97 only) never saw and the rate control (0.5%) could not make up: the
    // 85 ms queue ran dry. Now the queue is 150 ms, playing starts at 100 ms, and the stretch also starts when the
    // queue falls below half its target. Before: ring 16384, prime 4096, target 8192, no level trigger.
    struct QueueConfig
    {
        size_t ringSamples = 49152u;   // interleaved samples (2 per frame): 512 ms (341 ms until B3.1; the prime may grow)
        size_t primeSamples = 9600u;   // queued before playing starts (or restarts after an underrun): 100 ms, more
                                       // than the 55 ms the stretch holds when it starts
        size_t targetSamples = 14400u; // the level the rate control and the stretch steer to: 150 ms
        bool rateControl = true;       // PS2X_AUDIO_RATE_CONTROL
        bool stretch = true;           // PS2X_AUDIO_STRETCH
        double stretchOnSpeed = 0.97;  // stretch below this production speed (smoothed over 0.5 s windows)
        double stretchOffSpeed = 0.99; // and stop above this one, once the queue is near its target
        bool adaptivePrime = true;     // each underrun adds primeStepSamples to the prime (never lowered in a session)
        size_t primeStepSamples = 4800u;  // 50 ms
        size_t primeMaxSamples = 24000u;  // 250 ms
        // PS2X_AUDIO_LATENCY_MS / [Audio] Latency (0 = off, the queue above): a fixed target this deep, the prime
        // 30 ms below it and its growth capped at the target, and a queue more than 50 ms above the target at full
        // speed drained by the stretch (tempo up to 1.05) instead of the 0.5% rate control.
        size_t latencySamples = 0u;
        // PS2X_AUDIO_LOWLAT=1 (default off; supersedes the latency knob): a small adaptive queue. The target follows the
        // producer's measured burst size plus the sound card's pull size and a margin that grows by 20 ms after an
        // underrun and decays when calm, between lowMinSamples and lowMaxSamples; the rate control is +-0.17% (3 cents; s24) on a 16-tap
        // windowed-sinc read (slewed, no warble); an underrun is concealed (the last 10 ms looped, faded out over 40 ms)
        // and re-primed at half the target instead of a silent gap and a deeper prime; the level stretch trigger and the
        // fixed prime growth are off.
        bool lowLat = false;
        bool lowSpeedStretch = true;        // lowlat also stretches on the speed trigger (what the user heard on 11-13); test knob PS2X_AUDIO_LOWLAT_STRETCH=0 turns it off
        size_t lowMinSamples = 1440u;       // 15 ms
        size_t lowMaxSamples = 14400u;      // 150 ms
        size_t lowStartSamples = 5760u;     // 60 ms until the first measurement
        size_t lowUnderrunMargin = 1920u;   // +20 ms per underrun (at most once a second)
        size_t lowMarginMax = 9600u;        // 100 ms
        double lowFall = 4.0 * 96.0;        // the target falls at most 4 ms per second
        double lowBurstK = 2.0;             // target floor = lowBurstK x largest burst + 2 pulls + lowExtraFrames
        double lowExtraFrames = 960.0;      // 20 ms (s24: 5 ms before; +10 ms of floor against the underruns the pitch cap would add)
        // After an underrun the queue plays again at this refill (not at the prime, which made each dropout last about the
        // prime: 36-40 ms at 40 ms, 75 ms at 80 ms in the PC logs of selat); the concealment bridges the wait.
        size_t lowRefillSamples = 768u;     // 8 ms
        // Below this level the read slows (pitch down, on the same sinc read, no extra latency) down to lowSteerMin at an
        // empty queue, so a dip is stretched instead of cut; a WSOLA at the producer side cannot act in a gap and holds
        // 20-30 ms of its own. 0 = off.
        size_t lowSteerStartSamples = 2400u; // 25 ms (the sim: 295 ms of short holes against 334 at 15 ms and 390 without refill and steer)
        double lowSteerMin = 0.9983;        // s24: 3 cents (0.80 before: a dip read 22 % slow, audibly flat)
        // The rate control's own steering to the target (fill x gain, at most +-lowRateMax, slewed by lowRateSlew per frame).
        double lowRateGain = 0.1;
        double lowRateMax = 0.0017;         // s24: +-3 cents (+-2 % = +-34 cents before: the constant wobble and "agak turun" of b14 part 2)
        double lowRateSlew = 2e-7;          // per frame: 0.5 cents per second at most
        double lowSteerDownSlew = 3e-5;     // per frame: 0.15 in about 100 ms
        double lowSteerUpSlew = 8e-6;       // per frame: back in about 0.4 s
        double stretchOnLevel = 0.5;   // also stretch while the queue (and what the stretch holds) is below this share
                                       // of the target: a dip drains the queue before the speed shows it (0: off)
        // PS2X_AUDIO_SLOWGUARD=1 (default off; lowlat only): act when the game runs slow before the queue runs dry.
        // c1: the EE scheduler's field speed (ps2_audio_pace.h) starts the stretch at the first slow fields and raises the
        //     target; c2: shorter stretch pieces (28 ms of input before the first output, not 55); c3: an underrun is
        //     concealed by looping one period of the last 40 ms (found by correlation) instead of a fixed 10 ms, faded out
        //     over 60 ms; c4: the game counts as slow for slowHoldSeconds after the last slow field (no flapping).
        bool slowGuard = false;
        double slowOnSpeed = 0.975;       // field speed below which a field counts as slow; 2 slow fields of the last 8 start the guard
        double slowHoldSeconds = 4.0;
        size_t slowTargetSamples = 5760u; // 60 ms: the target while slow (in game 60 and 100 ms gave the same underruns at an 85 % CPU cap)
        size_t slowSequence = 960u, slowOverlap = 240u, slowSeek = 384u; // 20 / 5 / 8 ms
        uint32_t slowConcealFade = 2880u; // 60 ms
    };

    class HostAudioQueue
    {
    public:
        explicit HostAudioQueue(const QueueConfig &config = {})
            : m_config(config), m_ring(config.ringSamples), m_prime(config.primeSamples), m_target(targetFor(config, config.primeSamples))
        {
            if (m_config.lowLat)
                lowReset();
            if (m_config.slowGuard)
                m_stretch.configure(m_config.slowSequence, m_config.slowOverlap, m_config.slowSeek);
        }

        const QueueConfig &config() const { return m_config; }
        size_t primeSamples() const { return m_prime; }

        void reset()
        {
            m_read = 0u;
            m_queued = 0u;
            m_readFraction = 0.0;
            m_stretch.reset();
            m_stretching = false;
            m_speed = 1.0;
            m_rateFrames = 0u;
            m_rateStart = {};
            m_primed = false;
            m_fadePosition = 0;
            m_gapRemaining = 0;
            m_lastOutput = {};
            m_lastOutputF = {};
            m_fadeSource = {};
            m_fadeSourceF = {};
            m_gapSource = {};
            m_everPrimed = false;
            if (m_config.lowLat)
                lowReset();
            m_slowUntil = {};
            m_fieldSpeed = m_fieldSpeedSlow = 1.0;
            m_slowFieldBits = 0u;
            m_paceFields = g_gamePace.fields.load(std::memory_order_acquire);
            m_plcFill = 0u;
            producedFrames = requestedFrames = missingFrames = underruns = droppedFrames = concealedFrames = steeredFrames = 0u;
            m_statGapMax = 0.0;
            m_statMinQueued = static_cast<size_t>(-1);
            m_statLastPush = {};
            statsStart = std::chrono::steady_clock::now();
        }

        // PCM from the emulated SPU2 (interleaved stereo), at real time `now`.
        void submit(std::span<const int16_t> samples, std::chrono::steady_clock::time_point now)
        {
            producedFrames += samples.size() / 2u;
            m_now = now;
            if (m_config.lowLat)
            {
                if (m_statLastPush != std::chrono::steady_clock::time_point{})
                    m_statGapMax = std::max(m_statGapMax, std::chrono::duration<double, std::milli>(now - m_statLastPush).count());
                m_statLastPush = now;
                lowMeasure(samples.size() / 2u, now);
                if (m_config.slowGuard)
                    slowGuardStep(now);
            }
            if (m_config.stretch)
            {
                if (m_rateStart == std::chrono::steady_clock::time_point{})
                    m_rateStart = now;
                m_rateFrames += samples.size() / 2u;
                const double window = std::chrono::duration<double>(now - m_rateStart).count();
                const double target = static_cast<double>(m_target);
                const double level = static_cast<double>(m_queued + m_stretch.heldSamples());
                bool leaving = false;
                if (window >= 0.5)
                {
                    const double measured = static_cast<double>(m_rateFrames) / (window * 48000.0);
                    // A window with almost no audio (loading, pause) says nothing about the speed.
                    if (measured > 0.2)
                        m_speed = std::min(1.1, m_speed * 0.6 + measured * 0.4);
                    g_health.speedPermille.store(static_cast<uint32_t>(m_speed * 1000.0 + 0.5), std::memory_order_relaxed);
                    m_rateFrames = 0u;
                    m_rateStart = now;
                    // lowlat: the speed trigger stays on (sim: 31 underruns; without it 88, a game at 0.90-0.97 is steered, pitch
                    // down, instead of stretched). Its 55 ms input hold can drain a 30-60 ms queue once at the start and it can
                    // flap around 0.97 (the PC b8 B runs did): PS2X_AUDIO_LOWLAT_STRETCH=0 switches it off for a test.
                    if (!m_stretching && (!m_config.lowLat || m_config.lowSpeedStretch) && m_speed < m_config.stretchOnSpeed)
                        startStretch("speed");
                    // Off only once the queue is back near its target too: leaving at 140 ms (after a state load)
                    // the fine rate control (0.5%) took minutes to bring it back, the sound lagging the picture
                    // meanwhile; the stretch drains it at up to 5% in about a second.
                    else if (m_stretching && m_speed > m_config.stretchOffSpeed && std::abs(level - target) < 0.25 * target &&
                             !slowHeld(now))
                    {
                        m_stretching = false;
                        leaving = true;
                        if (statsEnabled)
                            std::fprintf(stderr, "[audio] time-stretch off (speed %.2f)\n", m_speed);
                    }
                }
                // The queue level reacts at once: a dip of a few percent drains it in a second or two, before the
                // smoothed speed falls below its threshold.
                if (!m_stretching && !leaving && m_primed && m_config.stretchOnLevel > 0.0 && !m_config.lowLat &&
                    level < m_config.stretchOnLevel * target)
                    startStretch("queue");
                // Latency knob: an excess (after a stall, a state load) goes in about a second, not in minutes.
                if (!m_stretching && !leaving && m_primed && (m_config.latencySamples != 0u || m_config.lowLat) &&
                    m_speed >= m_config.stretchOffSpeed && level > target + 4800.0 &&
                    (!m_config.lowLat || lowSince(now, m_lowLastDrain) >= 3.0))
                {
                    m_lowLastDrain = now;
                    startStretch("drain");
                }
                if (m_stretching)
                {
                    // Tempo = speed, nudged by up to 10% to bring the queue back to its target. Slow guard: up to 30% faster
                    // or 30% slower when the queue runs off it (a speed estimate that is too low must not pile the queue up).
                    const double fill = (level - target) / target;
                    const double tempo = m_config.slowGuard
                                             ? std::clamp(m_speed * (1.0 + std::clamp((fill < 0.0 ? 0.5 : 0.3) * fill, -0.3, 0.3)), 0.5, 1.1)
                                             : std::clamp(m_speed * (1.0 + std::clamp(0.2 * fill, -0.1, 0.1)), 0.5, 1.05);
                    m_stretched.clear();
                    m_stretch.push(samples);
                    m_stretch.process(tempo, m_stretched);
                    samples = m_stretched;
                }
                else if (leaving)
                {
                    m_stretched.clear();
                    m_stretch.flush(m_stretched);
                    m_stretched.insert(m_stretched.end(), samples.begin(), samples.end());
                    samples = m_stretched;
                }
            }
            const size_t ringSamples = m_ring.size();
            if (samples.size() > ringSamples)
                samples = samples.last(ringSamples);
            if (m_queued + samples.size() > ringSamples)
            {
                const size_t keep = m_prime;
                const size_t drop = std::min(m_queued, std::max(m_queued + samples.size() - ringSamples,
                                                                m_queued > keep ? m_queued - keep : 0u));
                m_read = (m_read + drop) % ringSamples;
                m_queued -= drop;
                droppedFrames += drop / 2u;
                m_fadePosition = 0;
                m_fadeSource = m_lastOutput;
                m_fadeSourceF = m_lastOutputF;
            }
            const size_t write = (m_read + m_queued) % ringSamples;
            for (size_t i = 0u; i < samples.size(); ++i)
                m_ring[(write + i) % ringSamples] = samples[i];
            m_queued += samples.size();
            if (statsEnabled)
            {
                const double elapsed = std::chrono::duration<double>(now - statsStart).count();
                if (elapsed >= 2.0)
                {
                    if (m_config.slowGuard)
                        std::fprintf(stderr, "[audio] slow guard: %llu slow starts, field speed %.3f, %s\n",
                                     static_cast<unsigned long long>(slowStarts), m_fieldSpeed, slowHeld(now) ? "slow" : "calm");
                    if (m_config.lowLat)
                        std::fprintf(stderr, "[audio] lowlat target %zu ms, margin %zu ms, burst %zu frames, pull %zu frames, %llu concealed frames, %llu steered frames\n",
                                     m_target / 96u, m_lowMargin / 96u, m_lowBurstMax, m_lowPull, static_cast<unsigned long long>(concealedFrames),
                                     static_cast<unsigned long long>(steeredFrames));
                    if (m_config.lowLat)
                        std::fprintf(stderr, "[audio] %.0f produced/s, %.0f requested/s, %.2f ms queued, %llu missing frames, %llu underruns, %llu dropped frames, prime %zu ms, push gap max %.1f ms, queue min %.1f ms\n",
                                     producedFrames / elapsed, requestedFrames / elapsed, m_queued / 96.0,
                                     static_cast<unsigned long long>(missingFrames), static_cast<unsigned long long>(underruns),
                                     static_cast<unsigned long long>(droppedFrames), m_prime / 96u, m_statGapMax,
                                     m_statMinQueued == static_cast<size_t>(-1) ? -1.0 : static_cast<double>(m_statMinQueued) / 96.0);
                    else
                        std::fprintf(stderr, "[audio] %.0f produced/s, %.0f requested/s, %.2f ms queued, %llu missing frames, %llu underruns, %llu dropped frames, prime %zu ms\n",
                                     producedFrames / elapsed, requestedFrames / elapsed, m_queued / 96.0,
                                     static_cast<unsigned long long>(missingFrames), static_cast<unsigned long long>(underruns),
                                     static_cast<unsigned long long>(droppedFrames), m_prime / 96u);
                    producedFrames = requestedFrames = missingFrames = underruns = droppedFrames = 0u;
                    m_statGapMax = 0.0;
                    m_statMinQueued = static_cast<size_t>(-1);
                    statsStart = now;
                }
            }
        }

        // The sound card's callback: `frames` stereo frames into output (already zeroed).
        // The output as interleaved s16 (the sound card's rate is 48 kHz, or setOutputRate's).
        void pull(int16_t *output, size_t frames) { pullCore<false>(output, frames); }

        // The same read as float in [-1, 1] (lowlat's sink): the sinc read, the resume fade and the sink's mix are not
        // rounded to 16 bit on the way; the concealment loops the s16 history (rare, a dropout) and is converted.
        void pullFloat(float *output, size_t frames) { pullCore<true>(output, frames); }

        // lowlat: the sound card runs at `hz`, not 48 kHz: the sinc read steps by 48000/hz on top of the rate control (one
        // resample, no second one in the device), with the cutoff scaled below the card's Nyquist when it is lower.
        void setOutputRate(uint32_t hz)
        {
            (void)defaultSincTable(); // built here, not in the first audio callback
            m_outRate = hz == 0u ? 48000u : hz;
            m_outStep = 48000.0 / static_cast<double>(m_outRate);
            m_kernel.clear();
            if (m_outStep > 1.0001)
                m_kernel = buildSincTable(sincCutoffFor(m_outStep));
        }
        uint32_t outputRate() const { return m_outRate; }

    private:
        template <bool kFloat>
        void pullCore(void *outputRaw, size_t frames)
        {
            auto *output = static_cast<std::conditional_t<kFloat, float, int16_t> *>(outputRaw);
            const size_t ringSamples = m_ring.size();
            requestedFrames += m_outStep == 1.0 ? frames : static_cast<size_t>(static_cast<double>(frames) * m_outStep + 0.5); // in 48 kHz frames, like producedFrames
            // lowlat after an underrun: resume at the small refill, never at the prime
            const size_t resumeAt = m_config.lowLat && m_everPrimed ? std::min(m_prime, m_config.lowRefillSamples) : m_prime;
            if (m_primed && m_config.lowLat)
                m_statMinQueued = std::min(m_statMinQueued, m_queued);
            if (!m_primed && m_queued >= resumeAt)
            {
                m_primed = true;
                m_everPrimed = true;
                m_fadePosition = 0;
                m_fadeSource = m_lastOutput;
                m_fadeSourceF = m_lastOutputF;
            }
            // Rate control: play up to 0.5% faster or slower to keep the queue near its target. The emulated SPU2 makes
            // 48 kHz of emulated time, which never matches the sound card exactly: the game runs a little under or
            // (locked to a 59.997 Hz monitor, PROGRESS §67) over real time. Without this the queue drained (underruns)
            // or filled up and was dropped at once.
            const double target = static_cast<double>(m_target);
            const double fill = (static_cast<double>(m_queued) - target) / target;
            double ratio = 1.0 + std::clamp(fill * 0.005, -0.005, 0.005);
            if (m_config.lowLat)
            {
                m_lowPull = frames;
                ratio = m_lowRatio; // slewed per frame below, towards +-2% of the fill
            }
            double lowGoal = m_config.lowLat ? 1.0 + std::clamp(fill * m_config.lowRateGain, -m_config.lowRateMax, m_config.lowRateMax) : 1.0;
            for (size_t frame = 0u; frame < frames; ++frame)
            {
                if (m_config.lowLat)
                {
                    double goal = lowGoal;
                    double down = m_config.lowRateSlew, up = m_config.lowRateSlew;
                    if (m_config.lowSteerStartSamples != 0u && m_primed && m_queued < m_config.lowSteerStartSamples)
                    {
                        // 1 at the start level, lowSteerMin at an empty queue (quadratic: gentle first)
                        const double depth = 1.0 - static_cast<double>(m_queued) / static_cast<double>(m_config.lowSteerStartSamples);
                        goal = std::min(goal, 1.0 - (1.0 - m_config.lowSteerMin) * depth * depth);
                    }
                    if (goal < m_lowRatio)
                        down = goal < 0.99 ? m_config.lowSteerDownSlew : m_config.lowRateSlew;
                    else
                        up = m_lowRatio < 0.99 ? m_config.lowSteerUpSlew : m_config.lowRateSlew;
                    m_lowRatio += std::clamp(goal - m_lowRatio, -down, up);
                    ratio = m_lowRatio;
                    if (m_primed && ratio < 0.975) // below the rate control's own -2%: the dip steering
                    {
                        ++steeredFrames;
                        g_health.steeredFrames.fetch_add(1u, std::memory_order_relaxed);
                    }
                }
                if (m_primed && m_queued < 2u)
                {
                    m_primed = false;
                    ++underruns;
                    g_health.underruns.fetch_add(1u, std::memory_order_relaxed);
                    if (m_config.lowLat)
                        lowUnderrun();
                    else if (m_config.adaptivePrime && m_prime < m_config.primeMaxSamples)
                    {
                        // The host was too busy to keep the queue full: a deeper queue before playing restarts. The
                        // target follows (prime + 50 ms), so the rate control and the stretch steer to it and no
                        // sample is dropped to get back to the old 100 ms.
                        m_prime = std::min(m_prime + m_config.primeStepSamples, m_config.primeMaxSamples);
                        m_target = targetFor(m_config, m_prime);
                    }
                    m_gapRemaining = kFadeFrames;
                    m_gapSource = m_lastOutput;
                }
                if (m_primed && m_config.rateControl && m_queued >= (m_config.lowLat ? 2u * kSincTaps / 2u + 2u : 4u))
                {
                    // Linear interpolation between the frame at read and the next, stepping by the current ratio.
                    m_fadePosition = std::min(m_fadePosition + 1, kFadeFrames);
                    const int32_t fade = m_fadePosition;
                    const double frac = m_readFraction;
                    for (size_t channel = 0u; channel < 2u; ++channel)
                    {
                        int32_t sample;
                        double exact = 0.0;
                        if (m_config.lowLat)
                        {
                            // 16 taps around the read position: 7 frames behind it (still in the ring), 8 ahead.
                            const float *w = sincPhase(frac);
                            double acc = 0.0;
                            for (size_t tap = 0u; tap < kSincTaps; ++tap)
                                acc += w[tap] * m_ring[(m_read + ringSamples * 2u - 2u * kSincBefore + tap * 2u + channel) % ringSamples];
                            exact = std::clamp(acc, -32768.0, 32767.0);
                            sample = static_cast<int32_t>(exact);
                        }
                        else
                        {
                            const double a = m_ring[(m_read + channel) % ringSamples];
                            const double b = m_ring[(m_read + 2u + channel) % ringSamples];
                            sample = static_cast<int32_t>(a + (b - a) * frac);
                            exact = a + (b - a) * frac;
                        }
                        m_lastOutput[channel] = static_cast<int16_t>((sample * fade + m_fadeSource[channel] * (kFadeFrames - fade)) / kFadeFrames);
                        if constexpr (kFloat)
                            m_lastOutputF[channel] = static_cast<float>((exact * fade + m_fadeSourceF[channel] * (kFadeFrames - fade)) / kFadeFrames);
                    }
                    m_readFraction += ratio * m_outStep;
                    while (m_readFraction >= 1.0 && m_queued >= 4u)
                    {
                        m_readFraction -= 1.0;
                        m_read = (m_read + 2u) % ringSamples;
                        m_queued -= 2u;
                    }
                }
                else if (m_primed)
                {
                    m_fadePosition = std::min(m_fadePosition + 1, kFadeFrames);
                    const int32_t fade = m_fadePosition;
                    for (size_t channel = 0u; channel < 2u; ++channel)
                    {
                        const int32_t sample = m_ring[(m_read + channel) % ringSamples];
                        m_lastOutput[channel] = static_cast<int16_t>((sample * fade + m_fadeSource[channel] * (kFadeFrames - fade)) / kFadeFrames);
                        if constexpr (kFloat)
                            m_lastOutputF[channel] = static_cast<float>((static_cast<double>(sample) * fade + m_fadeSourceF[channel] * (kFadeFrames - fade)) / kFadeFrames);
                    }
                    if (m_outStep == 1.0)
                    {
                        m_read = (m_read + 2u) % ringSamples;
                        m_queued -= 2u;
                        m_readFraction = 0.0;
                    }
                    else
                    {
                        // Not the 48 kHz of the game: still step by the card's rate (nearest frame, no interpolation).
                        m_readFraction += m_outStep;
                        while (m_readFraction >= 1.0 && m_queued >= 2u)
                        {
                            m_readFraction -= 1.0;
                            m_read = (m_read + 2u) % ringSamples;
                            m_queued -= 2u;
                        }
                    }
                }
                else if (m_config.lowLat && m_everPrimed)
                {
                    missingFrames += 1u;
                    if (m_config.slowGuard)
                        concealFramePlc();
                    else
                        concealFrame();
                }
                else
                {
                    missingFrames += m_everPrimed ? 1u : 0u;
                    m_gapRemaining = std::max(m_gapRemaining - 1, 0);
                    for (size_t channel = 0u; channel < 2u; ++channel)
                        m_lastOutput[channel] = static_cast<int16_t>(m_gapSource[channel] * m_gapRemaining / kFadeFrames);
                    if constexpr (kFloat)
                        m_lastOutputF = {static_cast<float>(m_lastOutput[0]), static_cast<float>(m_lastOutput[1])};
                }
                if (m_config.lowLat)
                    lowHistory();
                if constexpr (kFloat)
                {
                    constexpr float kScale = 1.0f / 32768.0f;
                    output[frame * 2u] = m_lastOutputF[0] * kScale;
                    output[frame * 2u + 1u] = m_lastOutputF[1] * kScale;
                }
                else
                {
                    output[frame * 2u] = m_lastOutput[0];
                    output[frame * 2u + 1u] = m_lastOutput[1];
                }
            }
        }

    public:

        size_t queuedSamples() const { return m_queued; }
        bool stretching() const { return m_stretching; }
        double lowRatio() const { return m_lowRatio; }
        double speed() const { return m_speed; }

        bool statsEnabled = false;
        uint64_t producedFrames = 0u;
        uint64_t requestedFrames = 0u;
        uint64_t missingFrames = 0u;
        uint64_t underruns = 0u;
        uint64_t droppedFrames = 0u;
        uint64_t stretchStarts = 0u;
        uint64_t concealedFrames = 0u;
        uint64_t slowStarts = 0u;            // slow guard: times the game started counting as slow
        uint64_t steeredFrames = 0u;         // lowlat: frames read with the ratio below 0.975 (a dip being stretched, not the +-2% rate control)
        std::chrono::steady_clock::time_point statsStart = std::chrono::steady_clock::now();

    private:
        static constexpr int32_t kFadeFrames = 128;

        void startStretch(const char *why)
        {
            g_health.stretchStarts.fetch_add(1u, std::memory_order_relaxed);
            m_stretching = true;
            m_stretch.reset();
            ++stretchStarts;
            if (statsEnabled && why[0] == 's')
                std::fprintf(stderr, "[audio] time-stretch on (speed %.2f)\n", m_speed);
            else if (statsEnabled)
                std::fprintf(stderr, "[audio] time-stretch on (queue %.0f ms, speed %.2f)\n",
                             static_cast<double>(m_queued) / 96.0, m_speed);
        }

        // --- PS2X_AUDIO_LOWLAT ---------------------------------------------------------------------------------------
        static double lowSince(std::chrono::steady_clock::time_point now, std::chrono::steady_clock::time_point then)
        {
            return then == std::chrono::steady_clock::time_point{} ? 1e9 : std::chrono::duration<double>(now - then).count();
        }

        void lowReset()
        {
            m_target = m_config.lowStartSamples;
            m_prime = std::max(m_target / 2u, size_t{960u});
            m_lowMargin = 0u;
            m_lowRatio = 1.0;
            m_lowBurst = m_lowBurstMax = 0u;
            m_lowLastSubmit = m_lowWindow = m_lowLastUnderrun = m_lowLastDrain = {};
            m_lowPull = 512u;
            m_lowHistFill = 0u;
            m_lowConceal = 0u;
        }

        void lowSetTarget(size_t target)
        {
            target = std::clamp(target, m_config.lowMinSamples, std::max(m_config.lowMinSamples, m_config.lowMaxSamples));
            if (target == m_target)
                return;
            m_target = target;
            m_prime = std::max(target / 2u, size_t{960u});
        }

        // Called with every submit: the burst the producer delivers (frames that arrive less than 1.5 ms apart count as one
        // burst) and, once a second, the new target = 1.3 x the largest burst + two pulls of the card + 5 ms + the margin
        // that underruns left; it rises at once and falls slowly.
        void lowMeasure(size_t frames, std::chrono::steady_clock::time_point now)
        {
            if (m_lowLastSubmit != std::chrono::steady_clock::time_point{} &&
                std::chrono::duration<double>(now - m_lowLastSubmit).count() > 0.0015)
                m_lowBurst = 0u;
            m_lowBurst += frames;
            m_lowBurstMax = std::max(m_lowBurstMax, m_lowBurst);
            m_lowLastSubmit = now;
            if (m_lowWindow == std::chrono::steady_clock::time_point{})
            {
                m_lowWindow = now;
                return;
            }
            const double window = std::chrono::duration<double>(now - m_lowWindow).count();
            if (window < 1.0)
                return;
            const double floorFrames = m_config.lowBurstK * static_cast<double>(m_lowBurstMax) + 2.0 * static_cast<double>(m_lowPull) + m_config.lowExtraFrames;
            // The queue counts interleaved samples (2 per frame): frames -> samples.
            const size_t goalSamples = static_cast<size_t>(floorFrames) * 2u + m_lowMargin;
            if (goalSamples >= m_target)
                lowSetTarget(goalSamples);
            else
                lowSetTarget(std::max(goalSamples, m_target - std::min(m_target, static_cast<size_t>(m_config.lowFall * window))));
            if (m_lowMargin != 0u)
                m_lowMargin -= std::min<size_t>(m_lowMargin, static_cast<size_t>(2.0 * 96.0 * window));
            m_lowBurstMax = m_lowBurst;
            m_lowWindow = now;
        }

        void lowUnderrun()
        {
            if (m_lowLastUnderrun == std::chrono::steady_clock::time_point{} || lowSince(m_now, m_lowLastUnderrun) >= 1.0)
            {
                m_lowLastUnderrun = m_now == std::chrono::steady_clock::time_point{} ? std::chrono::steady_clock::now() : m_now;
                m_lowMargin = std::min(m_lowMargin + m_config.lowUnderrunMargin, m_config.lowMarginMax);
                lowSetTarget(m_target + m_config.lowUnderrunMargin);
            }
            m_lowConceal = 0u;
        }

        // The last 10 ms of what was output, kept to loop when the queue runs dry.
        void lowHistory()
        {
            if (m_lowConceal != 0u && !m_primed)
                return; // the concealment itself is not history
            m_lowHist[m_lowHistFill % kLowHist] = m_lastOutput;
            ++m_lowHistFill;
            if (m_config.slowGuard)
            {
                m_plcHist[m_plcFill % kPlcHist] = m_lastOutput;
                ++m_plcFill;
            }
        }

        // --- PS2X_AUDIO_SLOWGUARD ------------------------------------------------------------------------------------
        bool slowHeld(std::chrono::steady_clock::time_point now) const
        {
            return m_config.slowGuard && m_slowUntil != std::chrono::steady_clock::time_point{} && now < m_slowUntil;
        }

        // With every submit: new fields from the EE scheduler; a slow game starts the stretch at once (tempo = the field
        // speed) and holds a deeper target, before the queue has drained.
        void slowGuardStep(std::chrono::steady_clock::time_point now)
        {
            const uint64_t fields = g_gamePace.fields.load(std::memory_order_acquire);
            if (fields != m_paceFields)
            {
                const uint64_t fresh = fields - m_paceFields;
                m_paceFields = fields;
                const double speed = static_cast<double>(g_gamePace.fieldSpeedPermille.load(std::memory_order_relaxed)) / 1000.0;
                m_fieldSpeed = fresh > 8u ? speed : m_fieldSpeed * 0.6 + speed * 0.4;
                m_fieldSpeedSlow = fresh > 8u ? speed : m_fieldSpeedSlow * 0.9 + speed * 0.1; // about 10 fields
                // The last 8 fields, one bit each (only the newest of several fresh fields is known: the others count as
                // not slow). One slow field alone is a hitch (a load, a shader), not a dip: on the PC every run had one
                // after the state load and the lowlat queue rode it out; a dip gives slow fields one after another.
                m_slowFieldBits = static_cast<uint8_t>(fresh >= 8u ? 0u : m_slowFieldBits << fresh);
                if (speed < m_config.slowOnSpeed)
                    m_slowFieldBits |= 1u;
                if (std::popcount(m_slowFieldBits) >= 2)
                {
                    if (!slowHeld(now))
                    {
                        ++slowStarts;
                            m_fieldSpeedSlow = std::min(m_fieldSpeedSlow, m_fieldSpeed);
                        if (statsEnabled)
                            std::fprintf(stderr, "[audio] slow guard on (field speed %.2f, queue %.0f ms)\n", m_fieldSpeed,
                                         static_cast<double>(m_queued) / 96.0);
                    }
                    m_slowUntil = now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                            std::chrono::duration<double>(m_config.slowHoldSeconds));
                    if (m_config.stretch && !m_stretching)
                        startStretch("late");
                }
            }
            // While slow the tempo follows the field speed over about 10 fields (single fields swing far more than the
            // sound production: fields of 0.5 inside a 0.8 dip in game; following each one over-stretched and the queue
            // overflowed), and the queue level corrects the rest (submit).
            if (slowHeld(now))
            {
                m_speed = std::clamp(m_fieldSpeedSlow, 0.5, 1.0);
                if (m_target < m_config.slowTargetSamples)
                    lowSetTarget(m_config.slowTargetSamples);
            }
        }

        // The loop length for the concealment: the lag (5-20 ms) at which the last 5 ms best match what came one lag
        // earlier (normalized correlation of the summed channels), so the loop joins where the waveform repeats.
        size_t plcPeriod() const
        {
            constexpr size_t kWindow = 240u, kMinLag = 240u, kMaxLag = 960u;
            const size_t end = m_plcFill;
            auto sum = [this](size_t frame) {
                const auto &f = m_plcHist[frame % kPlcHist];
                return static_cast<double>(f[0]) + static_cast<double>(f[1]);
            };
            size_t best = 480u;
            double bestScore = -1e300;
            for (size_t lag = kMinLag; lag <= kMaxLag; lag += 2u)
            {
                double correlation = 0.0, energy = 1e-9;
                for (size_t i = 0u; i < kWindow; i += 2u)
                {
                    const double a = sum(end - kWindow + i), b = sum(end - kWindow - lag + i);
                    correlation += a * b;
                    energy += b * b;
                }
                const double score = correlation / std::sqrt(energy);
                if (score > bestScore)
                {
                    bestScore = score;
                    best = lag;
                }
            }
            return best;
        }

        void concealFramePlc()
        {
            ++concealedFrames;
            const uint32_t fade = std::max<uint32_t>(m_config.slowConcealFade, 1u);
            if (m_plcFill < kPlcHist || m_lowConceal >= fade)
            {
                m_lowConceal = std::min<uint32_t>(m_lowConceal + 1u, fade);
                m_lastOutput = {};
                m_lastOutputF = {};
                return;
            }
            if (m_lowConceal == 0u)
                m_plcLag = plcPeriod();
            const size_t index = m_plcFill - m_plcLag + (m_lowConceal % m_plcLag);
            const auto &src = m_plcHist[index % kPlcHist];
            const int32_t gain = static_cast<int32_t>(fade - m_lowConceal);
            for (size_t channel = 0u; channel < 2u; ++channel)
                m_lastOutput[channel] = static_cast<int16_t>(src[channel] * gain / static_cast<int32_t>(fade));
            m_lastOutputF = {static_cast<float>(m_lastOutput[0]), static_cast<float>(m_lastOutput[1])};
            ++m_lowConceal;
        }

        void concealFrame()
        {
            ++concealedFrames;
            constexpr uint32_t kFade = 1920u; // 40 ms
            if (m_lowHistFill < kLowHist || m_lowConceal >= kFade)
            {
                m_lowConceal = std::min<uint32_t>(m_lowConceal + 1u, kFade);
                m_lastOutput = {};
                m_lastOutputF = {};
                return;
            }
            // loop the 480 frames (10 ms) before the gap; the gain falls linearly to 0 over 40 ms
            const size_t base = m_lowHistFill - kLowHist + (m_lowConceal % kLowHist);
            const auto &src = m_lowHist[base % kLowHist];
            const int32_t gain = static_cast<int32_t>(kFade - m_lowConceal);
            for (size_t channel = 0u; channel < 2u; ++channel)
                m_lastOutput[channel] = static_cast<int16_t>(src[channel] * gain / static_cast<int32_t>(kFade));
            m_lastOutputF = {static_cast<float>(m_lastOutput[0]), static_cast<float>(m_lastOutput[1])};
            ++m_lowConceal;
        }

        // The 16-tap kernel of ps2_audio_sinc.h (the s12-s14 build used an 8-tap Blackman-Harris at cutoff 0.46: -1.6 dB at
        // 10 kHz, -4.5 dB at 16 kHz, -7.7 dB at 20 kHz, measured in lowlat_quality_test).
        // The 48 kHz kernel is built once, on the thread that configures the queue (setOutputRate / lowReset), not in the
        // first audio callback.
        static const std::vector<float> &defaultSincTable()
        {
            static const std::vector<float> table = buildSincTable(0.5);
            return table;
        }

        const float *sincPhase(double fraction) const
        {
            const std::vector<float> &table = defaultSincTable();
            const size_t phase = std::min<size_t>(static_cast<size_t>(fraction * static_cast<double>(kSincPhases)), kSincPhases - 1u);
            return (m_kernel.empty() ? table.data() : m_kernel.data()) + phase * kSincTaps;
        }

        // The target steers 50 ms above the prime, never below the configured 150 ms; with the latency knob it is
        // the knob's value.
        static size_t targetFor(const QueueConfig &config, size_t prime)
        {
            return config.latencySamples != 0u ? config.latencySamples : std::max(config.targetSamples, prime + 4800u);
        }

        QueueConfig m_config;
        std::vector<int16_t> m_ring;
        size_t m_prime;
        size_t m_target;
        size_t m_read = 0u;
        size_t m_queued = 0u;
        bool m_primed = false;
        int32_t m_fadePosition = 0;
        int32_t m_gapRemaining = 0;
        double m_readFraction = 0.0;
        TimeStretch m_stretch;
        std::vector<int16_t> m_stretched;
        bool m_stretching = false;
        double m_speed = 1.0;
        uint64_t m_rateFrames = 0u;
        std::chrono::steady_clock::time_point m_rateStart{};
        std::array<int16_t, 2> m_lastOutput{};
        std::array<float, 2> m_lastOutputF{};   // the same in float (in s16 units): pullFloat's output
        std::array<float, 2> m_fadeSourceF{};
        uint32_t m_outRate = 48000u;
        double m_outStep = 1.0;                 // source frames per output frame at ratio 1 (48000 / the card's rate)
        std::vector<float> m_kernel;            // empty = the 48 kHz kernel
        std::array<int16_t, 2> m_fadeSource{};
        std::array<int16_t, 2> m_gapSource{};
        bool m_everPrimed = false;
        // PS2X_AUDIO_LOWLAT state
        static constexpr size_t kLowHist = 480u;
        size_t m_lowMargin = 0u;
        double m_lowRatio = 1.0;
        size_t m_lowBurst = 0u, m_lowBurstMax = 0u;
        size_t m_lowPull = 512u;
        uint32_t m_lowConceal = 0u;
        size_t m_lowHistFill = 0u;
        std::array<std::array<int16_t, 2>, kLowHist> m_lowHist{};
        // PS2X_AUDIO_SLOWGUARD state
        static constexpr size_t kPlcHist = 1920u; // 40 ms
        std::array<std::array<int16_t, 2>, kPlcHist> m_plcHist{};
        size_t m_plcFill = 0u, m_plcLag = 480u;
        std::chrono::steady_clock::time_point m_slowUntil{};
        double m_fieldSpeed = 1.0, m_fieldSpeedSlow = 1.0;
        uint8_t m_slowFieldBits = 0u; // slow guard: the last 8 fields, bit 0 the newest, set = slower than slowOnSpeed
        uint64_t m_paceFields = 0u;
        double m_statGapMax = 0.0;
        size_t m_statMinQueued = static_cast<size_t>(-1);
        std::chrono::steady_clock::time_point m_statLastPush{};
        std::chrono::steady_clock::time_point m_now{}, m_lowLastSubmit{}, m_lowWindow{}, m_lowLastUnderrun{}, m_lowLastDrain{};
    };
}
