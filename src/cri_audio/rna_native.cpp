// TOA_CRI_AUDIO=native (rna_native.h). Addresses are SLUS_213.86's; the layouts are PS2RNA 1.32's and SJ/PS2EE
// 6.31's as the game's code uses them (docs/findings/013-sound-adx.md).
#include "rna_native.h"

#include "adx_hd_upsampler.h"

#include "ps2_runtime.h"
#include "ps2x/iop/cri_mixer.h"
#include "ps2x/iop/iop_subsystem.h"
#include "runtime/ps2_audio_sink.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace toa::cri_audio
{
    void pullMixLocked(int16_t *stereo, size_t frames); // pullMix with g_mutex held (the game-time streams)

    namespace
    {
        namespace cri = ps2x::iop::cri;

        // PS2RNA's voices: 16 of 0x64 bytes. +0 active, +4 channels, +0x10 the channels' SJRMT objects, +0x18 their
        // ring SJs (ADXT's output), +0x2c the mirror's size, +0x30 sample rate, +0x38 volume (0.1 dB, 0..-999),
        // +0x40 pan per channel (-15..15), +0x50 play switch, +0x58 transfer switch, +0x59 stopped, +0x5b clear
        // request (cleared when the transfer restarts), +0x5c balance.
        constexpr uint32_t kVoices = 0x00530990u, kVoiceSize = 0x64u, kVoiceCount = 16u;
        constexpr uint32_t kVolumeTable = 0x0052D590u; // 0.1 dB of attenuation to 0..256 (the EE side of the volume)
        constexpr uint32_t kSjrbfGetChunk = 0x00203128u; // a ring-buffer SJ's vtable has it at +0x18
        constexpr uint32_t kMirrorBytes = 0x4000u;      // CRI_ADX_Driver's mirror of each channel (PS2RNA_Create)
        constexpr uint32_t kTransferAlign = 0x40u;      // SJRMT's unit (its +0x38)
        constexpr size_t kFramesPerTick = 800u;         // interim output: 48 kHz at 60 Hz

        uint8_t *g_rdram = nullptr;

        uint8_t *ram(uint32_t address) { return g_rdram + (address & 0x01FFFFFFu); }
        uint8_t r8(uint32_t address) { return *ram(address); }
        uint32_t r32(uint32_t address) { uint32_t v; std::memcpy(&v, ram(address), 4u); return v; }
        int32_t s32(uint32_t address) { return static_cast<int32_t>(r32(address)); }
        void w8(uint32_t address, uint8_t v) { *ram(address) = v; }
        void w32(uint32_t address, uint32_t v) { std::memcpy(ram(address), &v, 4u); }

        // PS2X_CRI_REALTIME (A): the ADXT handle that feeds a ring SJ, and whether its stream loops. ADXT handles: 16 of
        // 200 bytes at 0x50C6B0 (adxt_Create 0x1E86C0): +0 used, +4 ADXSJD, +0x18 the first channel's output ring SJ,
        // +0x6C the loop flag (adxt_SetLpFlg 0x1EAC20; 1 at create). ADXSJD +4 = ADXB: +0x2C loop start, +0x34 loop
        // end (the header's loop info, as adxt_SetLpFlg reads it). Looping = the flag and end > start.
        struct StreamClass
        {
            bool looping = false;
            std::string why;
        };

        // why = false: the class only, no text (the check every ExecServer makes for each playing voice)
        StreamClass streamClass(uint32_t sj, bool why = true)
        {
            constexpr uint32_t kAdxt = 0x0050C6B0u, kAdxtSize = 200u, kAdxtCount = 16u;
            // AIXP (CRI's multi-track player) handles: 4 of 0x26C bytes at 0x51EAB8 (AIXP_Create 0x1F33D8): +0 used, +3 its
            // track count, +0xC its tracks' ADXT handles (0x1F4C78). Their tracks stay game time (not seen in 604 states).
            constexpr uint32_t kAixp = 0x0051EAB8u, kAixpSize = 0x26Cu, kAixpCount = 4u, kAixpTracksMax = 16u;
            char text[160];
            for (uint32_t i = 0; i < kAdxtCount; ++i)
            {
                const uint32_t a = kAdxt + i * kAdxtSize;
                if (r8(a) == 0u || r32(a + 0x18u) != sj)
                    continue;
                for (uint32_t x = 0; x < kAixpCount; ++x)
                {
                    const uint32_t o = kAixp + x * kAixpSize;
                    const uint32_t tracks = r8(o) != 0u ? std::min<uint32_t>(r8(o + 3u), kAixpTracksMax) : 0u;
                    for (uint32_t t = 0; t < tracks; ++t)
                        if (r32(o + 0xCu + 4u * t) == a)
                        {
                            if (why)
                                std::snprintf(text, sizeof text, "ADXT %u, a track of AIXP %u (game time)", i, x);
                            return {false, why ? text : ""};
                        }
                }
                const uint32_t sjd = r32(a + 4u);
                const uint32_t adxb = (sjd >= 0x00100000u && sjd < 0x02000000u) ? r32(sjd + 4u) : 0u;
                if (adxb < 0x00100000u || adxb >= 0x02000000u)
                {
                    if (why)
                        std::snprintf(text, sizeof text, "ADXT %u, no ADXB (class not known)", i);
                    return {false, why ? text : ""};
                }
                const uint32_t start = r32(adxb + 0x2Cu), end = r32(adxb + 0x34u);
                const bool flag = r8(a + 0x6Cu) != 0u;
                if (why)
                    std::snprintf(text, sizeof text, "ADXT %u, %u ch, loop flag %d, loop 0x%x..0x%x", i, r8(a + 3u), flag ? 1 : 0,
                                  start, end);
                return {flag && end > start, why ? text : ""};
            }
            if (why)
                std::snprintf(text, sizeof text, "no ADXT feeds ring SJ 0x%x (class not known)", sj);
            return {false, why ? text : ""};
        }

        // A ring-buffer SJ (SJRBF): +0x0c data (lane 1), +0x10 room (lane 0), +0x14 / +0x18 the lanes' positions,
        // +0x1c buffer, +0x20 size, +0x24 the extra bytes past the end (PutChunk keeps them equal to the start),
        // +0x28 / +0x30 taken from lane 0 / 1, +0x2c / +0x34 put to lane 0 / 1.
        bool isRingSj(uint32_t sj)
        {
            if (sj == 0u || (sj & 3u) != 0u || (sj & 0x01FFFFFFu) + 0x40u > 0x02000000u)
                return false;
            const uint32_t vtable = r32(sj);
            return vtable != 0u && (vtable & 0x01FFFFFFu) + 0x40u <= 0x02000000u && r32(vtable + 0x18u) == kSjrbfGetChunk &&
                   r32(sj + 0x20u) != 0u && r32(sj + 0x20u) <= 0x100000u;
        }

        struct Fifo // one channel: the mirror's PCM, the rate converter and the mixer ring as the driver has them
        {
            std::deque<int16_t> samples; // the mirror: sent, not yet converted (what GetNumData counts)
            cri::RateConverter converter;
            std::deque<int16_t> ring;    // converted, for the mixer: 0x400 bytes in the driver
            // PS2X_ADX_RESAMPLE=sinc, a voice below 48 kHz: the upsampler instead of the converter, its ring kept wide
            // (adx_hd_upsampler.h); unused otherwise.
            AdxHdUpsampler hd;
            std::deque<int32_t> wide;
        };
        constexpr size_t kRingSamples = 0x200u;

        // PS2X_CRI_EARLY_START=<ms> (default 0 = off): the audible path of a voice may start up to about <ms> before the
        // game's play switch. The game's view (the mirror, GetNumData, the play switch) is left exactly as without the
        // knob: it is kept by a twin of the mixer path whose output is dropped ("twin"), while `real` mixes from the
        // same mirror at a cursor that runs `taken - twin` samples ahead of the twin's front.
        struct Early
        {
            bool active = false;
            std::array<Fifo, 2> real;            // the audible path's converter and ring (its `samples` stay empty)
            std::array<size_t, 2> taken{};       // input samples the audible path took from the mirror's start
            std::array<size_t, 2> twin{};        // input samples the game's view took (and erased) since the play switch
            // PS2X_CRI_EARLY_VERIFY=1: the passes both paths took (pre-volume), to prove the audible stream is the game's
            // view's stream, only earlier.
            std::array<std::vector<int32_t>, 2> realLog, twinLog;
            std::array<bool, 2> started{};
            std::array<uint32_t, 2> holesBeforePlay{}, holesAfterPlay{};
            int startVolume = 0, startBalance = 0;
            std::array<int, 2> startPan{};
            bool sawPlay = false;
            int playVolume = 0, playBalance = 0;
            std::array<int, 2> playPan{};
        };

        struct HostVoice
        {
            uint32_t channels = 0u;
            std::array<uint32_t, 2> sj{};       // the ring SJs it was made for
            std::array<uint32_t, 2> readPos{};  // lane 1's position after the last transfer (only this code moves it)
            std::array<Fifo, 2> fifo;
            // Mixing parameters, taken in ExecServer (the driver got them by DTX once per tick too).
            bool play = false;
            Early early;
            uint32_t rate = 48000u;
            int volume = 0, balance = 0;
            std::array<int, 2> pan{};
            // PS2X_CRI_EARLY_START: the voice's level setters (PS2RNA SetOutVol / SetOutPan / SetOutBalance) the game
            // called since the voice's first data (the mirror's first fill since the voice was made, cleared or
            // stopped). An early start waits for a volume write; a voice without one before its play switch starts at
            // the play switch, as without the knob.
            bool dataSeen = false;
            bool volumeWritten = false, panWritten = false, balanceWritten = false;
            bool levelWaited = false; // verify: the start level was reached before the writes
            // verify: the voice's first data and its first non-zero mixed pass, on the mixer's pass clock
            bool firstLogged = false;
            uint64_t dataPass = 0u;
            std::chrono::steady_clock::time_point dataTime{};
            // PS2X_CRI_REALTIME: the real and emulated frame counts at the play switch (lip-sync lead at its end)
            uint64_t rtMark = 0u, emuMark = 0u;
            // the play switch's host time, until the voice's first non-zero pass is mixed (BGM switch timing)
            std::chrono::steady_clock::time_point playSwitch{};
            bool awaitAudible = false;
            // PS2X_CRI_REALTIME (A): the stream's class, taken at the play switch. A looping stream (its ADXT's loop flag
            // and a loop range in its header: BGM) plays on the real-time pull; any other (voices, one-shot tracks, or a
            // class not known) stays on SPU2 core 0 in game time. playedFrames: output frames mixed from it since then.
            bool realTime = false;
            bool looping = false; // the class itself (stats: also without the knob)
            uint64_t playedFrames = 0u;
            std::chrono::steady_clock::time_point playStart{}; // host time at the play switch (stats or the knob)
        };

        // The knob; 0 when unset. Clamped to 0..100.
        int earlyMsFromEnv()
        {
            static const int ms = []
            {
                const char *value = std::getenv("PS2X_CRI_EARLY_START");
                if (!value || !*value)
                    return 0;
                return std::clamp(std::atoi(value), 0, 100);
            }();
            return ms;
        }

        bool earlyVerifyFromEnv()
        {
            static const bool on = [] { const char *v = std::getenv("PS2X_CRI_EARLY_VERIFY"); return v && *v && *v != '0'; }();
            return on;
        }

        // The early state is tracked (data seen, level writes, play level, the verify logs) when the knob is set or the
        // verify log is on (the K0 arm measures the same lines without starting early); both unset: none of it runs.
        bool earlyTracking() { return earlyMsFromEnv() != 0 || earlyVerifyFromEnv(); }

        std::mutex g_mutex;
        std::map<uint32_t, HostVoice> g_voices; // by PS2RNA voice address
        // The smallest mirror fill (samples of channel 0) the game has started a voice at, by sample rate and channels:
        // the game's play level (ADXT starts a voice when its RNA voice holds this much).
        std::map<uint32_t, size_t> g_playLevel;
        uint64_t g_earlyStarts = 0u, g_earlyHolds = 0u, g_reportedEarlyStarts = 0u;
        uint64_t g_earlyLevelWaits = 0u; // voices that reached the start fill before their level writes
        std::deque<int16_t> g_mixed;            // mixed stereo frames not yet pulled
        bool g_warnedRate = false;
        // PS2X_ADX_RESAMPLE=sinc: outputs of the upsampler (for the 60 s report) and the rates it ran at (logged once each).
        uint64_t g_hdOutputs = 0u, g_reportedHdOutputs = 0u;
        std::map<uint32_t, bool> g_hdRates;
        uint64_t g_passes = 0u, g_starved = 0u, g_reportedPasses = 0u, g_reportedStarved = 0u; // for the 60 s report
        uint64_t g_dry = 0u; // audio-a: a playing voice channel with no data at all (a gap, or a voice's end)

        std::mutex g_dumpMutex;
        std::ofstream g_dump;
        uint64_t g_dumpFrames = 0u;
        bool g_interim = false;
        ps2x::iop::IopSubsystem *g_source = nullptr; // the IOP whose SPU2 core 0 pulls the mix (setSoundInputSource)
        constexpr uint32_t kSpu2Core = 0u;           // CRI_ADX_Driver's output object 0x62940 feeds core 0

        // PS2X_CRI_REALTIME (default on; =0 off): the mix is pulled by the host sound device in real time (a source of
        // ps2_audio_sink, as the native FMV player's sound; or, under PS2X_AUDIO_NULL_SINK=1, a thread pulling 512 frames
        // every 10.67 ms) instead of by SPU2 core 0 in emulated time - prototype A: only the looping streams (BGM); voices and
        // one-shot tracks stay on the SPU2's pull in game time. The real-time mix is scaled by the SPU2's own gain on that
        // input (admaOutputGain). Off with PS2X_MTVU=0 (the
        // deterministic runs): the game's GetNumData / GetNumRoom follow host timing with it.
        bool realtimeFromEnv()
        {
            static const bool on = []
            {
                const char *v = std::getenv("PS2X_CRI_REALTIME");
                if (v && *v == '0')
                    return false;
                if (const char *m = std::getenv("PS2X_MTVU"); m && *m == '0')
                {
                    std::cerr << "[cri-rt] off: PS2X_MTVU=0 (deterministic run)" << std::endl;
                    return false;
                }
                return true;
            }();
            return on;
        }
        enum class RtMode { None, Sink, Thread, Off };
        std::atomic<RtMode> g_rtMode{RtMode::None}; // set by attachRealtime on the EE thread, read on the IOP thread
        std::atomic<uint64_t> g_rtFrames{0u};       // frames the real-time pull gave the device
        // The looping streams' mix, made ahead by the IOP side (rtTopUpLocked, under g_mutex: one producer) and read by the
        // device's callback (rtPull: one consumer) without a lock, a wait or an allocation. Positions count frames.
        constexpr size_t kRtRingFrames = 8192u;   // 171 ms
        constexpr size_t kRtAheadFrames = 4096u;  // kept made ahead of the device: 85 ms (a stall of the IOP side up to that long is not heard)
        std::array<int16_t, kRtRingFrames * 2u> g_rtRing{};
        std::atomic<uint64_t> g_rtWrite{0u}, g_rtRead{0u};
        std::atomic<bool> g_rtFlush{false};        // drop what was made ahead up to g_rtFlushAt (the consumer does it)
        std::atomic<uint64_t> g_rtFlushAt{0u};     // the write position when the flush was asked: frames made after it stay
        std::atomic<bool> g_rtActive{false};       // a real-time voice plays (the consumer counts short frames only then)
        std::atomic<uint64_t> g_rtShort{0u};       // device frames with nothing made for them (silence instead of a wait)
        std::atomic<uint64_t> g_rtAheadMin{~0ull}; // the least made-ahead frames the callback found (stats)
        std::vector<int16_t> g_rtPass;             // the producer's pass (under g_mutex)

        // With g_mutex held: what was made ahead so far belongs to a stream that stopped or changed (a state load, a ring
        // reset, a class change, the voice gone or replaced). The ring holds the sum of every real-time voice, so a
        // second real-time stream loses its made-ahead part too (at most 85 ms, once).
        void rtFlushLocked()
        {
            g_rtFlushAt.store(g_rtWrite.load(std::memory_order_relaxed), std::memory_order_relaxed);
            g_rtFlush.store(true, std::memory_order_release);
        }
        std::atomic<uint64_t> g_emuFrames{0u};      // frames the SPU2 pulled (emulated time), zeros under the knob
        std::thread g_rtThread;
        std::atomic<bool> g_rtStop{false};
        // stats of the real-time pull (PS2X_AUDIO_STATS=1, every 2 s of real frames)
        uint64_t g_rtStatFrames = 0u, g_rtStatEmu = 0u, g_rtStatStarved = 0u, g_rtStatDry = 0u, g_rtStatShort = 0u;
        double g_rtMirrorMinMs = -1.0;
        std::chrono::steady_clock::time_point g_rtStatStart{};
        bool statsFromEnv()
        {
            static const bool on = [] { const char *v = std::getenv("PS2X_AUDIO_STATS"); return v && *v && *v != '0'; }();
            return on;
        }

        // PS2X_CRI_EARLY_VERIFY: the audible stream against the game's view's stream (the stream without the knob),
        // reported when an early start ends.
        void reportEarly(uint32_t address, const HostVoice &voice, const char *why)
        {
            const Early &e = voice.early;
            if (!e.active || !earlyVerifyFromEnv())
                return;
            for (uint32_t ch = 0; ch < voice.channels; ++ch)
            {
                const size_t n = std::min(e.realLog[ch].size(), e.twinLog[ch].size());
                long first = -1;
                for (size_t i = 0; i < n; ++i)
                    if (e.realLog[ch][i] != e.twinLog[ch][i])
                    {
                        first = static_cast<long>(i);
                        break;
                    }
                std::cerr << "[cri-audio] early verify: voice 0x" << std::hex << address << std::dec << " ch" << ch
                          << " real " << e.realLog[ch].size() << " twin " << e.twinLog[ch].size() << " samples, compared "
                          << n << ", first mismatch " << first << ", holes " << e.holesBeforePlay[ch] << " before play + "
                          << e.holesAfterPlay[ch] << " after, volume " << e.startVolume << " at start / " << e.playVolume
                          << " at play, balance " << e.startBalance << " / " << e.playBalance << ", pan " << e.startPan[ch]
                          << " / " << e.playPan[ch] << " (" << why << ")" << std::endl;
            }
        }

        void forgetData(HostVoice &voice)
        {
            voice.dataSeen = false;
            voice.volumeWritten = voice.panWritten = voice.balanceWritten = false;
            voice.levelWaited = false;
            voice.firstLogged = false;
        }

        void clearFifos(HostVoice &voice)
        {
            for (Fifo &f : voice.fifo)
            {
                f.samples.clear();
                f.ring.clear();
                f.converter.configure(voice.rate);
                f.wide.clear();
                f.hd.configure(voice.rate);
            }
            if (earlyTracking())
            {
                voice.early = Early{};
                forgetData(voice);
            }
        }

        // Lane 1 bytes taken but never put back to lane 0 (taken total +0x30 against lane 0's put total +0x2C): what an
        // SJRMT copy of a state saved on CRI's own path still held. On the native path every take returns its space at
        // once, so the difference is always such a leftover. The SJRMT's own length (+0x10) is not it: in saved states
        // it was seen both below and above the held bytes on the second channel (the ring then stays short, or gets
        // room it does not have); a short ring makes the decoder fill the channels unevenly and the stream starves.
        void reclaimLane(uint32_t address, uint32_t sj)
        {
            const uint32_t size = r32(sj + 0x20u), held = r32(sj + 0x30u) - r32(sj + 0x2Cu);
            const uint32_t writer = r32(sj + 0x28u) - r32(sj + 0x34u); // lane 0 chunks the decoder holds
            if (held == 0u || held > size || writer > size ||
                uint64_t(r32(sj + 0x0Cu)) + r32(sj + 0x10u) + held + writer != size)
                return;
            w32(sj + 0x10u, r32(sj + 0x10u) + held);
            w32(sj + 0x2Cu, r32(sj + 0x2Cu) + held);
            static int logged = 0;
            if (logged < 16)
            {
                ++logged;
                std::cerr << "[cri-audio] voice 0x" << std::hex << address << std::dec << ": " << held
                          << " bytes of ring space a saved transfer still held were given back" << std::endl;
            }
        }

        // An SJRMT copy still in flight in a state saved on CRI's own path: what it holds of its source ring goes back
        // to lane 0, as when the DMA completes (0x001F9878), so the ring does not lose it.
        void completeTransfer(uint32_t address, uint32_t sjrmt)
        {
            if (sjrmt == 0u || (sjrmt & 3u) != 0u || r8(sjrmt + 2u) != 1u)
                return;
            const uint32_t src = r32(sjrmt + 4u);
            if (isRingSj(src))
                reclaimLane(address, src);
            w8(sjrmt + 2u, 0u);
        }

        // lane 1 of the ring SJ: <bytes> from its position (wrapping at the size, as the extra bytes equal the start)
        // into the FIFO, then the space back to lane 0: GetChunk (1) and PutChunk (0) as SJRMT does them.
        void take(uint32_t sj, uint32_t bytes, Fifo &fifo)
        {
            const uint32_t size = r32(sj + 0x20u), buffer = r32(sj + 0x1Cu);
            uint32_t position = r32(sj + 0x18u);
            for (uint32_t i = 0; i < bytes; i += 2u)
            {
                int16_t sample;
                std::memcpy(&sample, ram(buffer + (position + i) % size), 2u);
                fifo.samples.push_back(sample);
            }
            position = (position + bytes) % size;
            w32(sj + 0x18u, position);
            w32(sj + 0x0Cu, r32(sj + 0x0Cu) - bytes);
            w32(sj + 0x30u, r32(sj + 0x30u) + bytes);
            w32(sj + 0x10u, r32(sj + 0x10u) + bytes);
            w32(sj + 0x2Cu, r32(sj + 0x2Cu) + bytes);
        }

        int volumeOf(int volume)
        {
            // The DTX command reads the table at -volume words even past its 961 entries (PS2RNA lets -999 through).
            const int index = std::clamp(-volume, 0, 999);
            return cri::voiceVolume(s32(kVolumeTable + 4u * static_cast<uint32_t>(index)));
        }

        // A channel's converter / upsampler set up for the voice's rate (the driver sets its converter up on a new rate).
        // Returns whether the voice is upsampled.
        bool prepare(Fifo &f, const HostVoice &voice, bool hd)
        {
            if (f.converter.inputRate() != voice.rate)
                f.converter.configure(voice.rate);
            if (hd && f.hd.inputRate() != voice.rate)
            {
                f.hd.configure(voice.rate);
                f.wide.clear();
            }
            const bool upsample = hd && f.hd.active();
            if (!upsample && !f.converter.mapped() && !g_warnedRate)
            {
                g_warnedRate = true;
                std::cerr << "[cri-audio] a voice at " << voice.rate << " Hz: the driver's converter for that "
                          << "ratio is not mapped (linear instead)" << std::endl;
            }
            return upsample;
        }

        // 0x56f4c before the pass: the converter fills the ring from the mirror (`src` from `offset`). Returns the input
        // samples it used (the caller erases them from the mirror when this is the game's view).
        size_t feed(Fifo &f, const HostVoice &voice, bool upsample, const std::deque<int16_t> &src, size_t offset)
        {
            const size_t held = upsample ? f.wide.size() : f.ring.size();
            const size_t room = kRingSamples - std::min(held, kRingSamples);
            const size_t available = src.size() > offset ? src.size() - offset : 0u;
            if (room == 0u || available == 0u)
                return 0u;
            const auto first = src.begin() + static_cast<std::ptrdiff_t>(offset);
            std::vector<int16_t> in(first, first + static_cast<std::ptrdiff_t>(std::min(available, room + 1u)));
            size_t used = 0;
            if (upsample)
            {
                std::vector<int32_t> converted(room);
                const size_t made = f.hd.run(in.data(), in.size(), converted.data(), room, used);
                f.wide.insert(f.wide.end(), converted.begin(), converted.begin() + static_cast<std::ptrdiff_t>(made));
                g_hdOutputs += made;
                if (made != 0u && !g_hdRates[voice.rate])
                {
                    g_hdRates[voice.rate] = true;
                    std::cerr << "[cri-audio] hd sinc: a voice at " << voice.rate << " Hz upsampled to 48000 Hz by "
                              << "the 32-tap sinc (mix frame " << g_dumpFrames << ")" << std::endl;
                }
            }
            else
            {
                std::vector<int16_t> converted(room);
                const size_t made = f.converter.run(in.data(), in.size(), converted.data(), room, used);
                f.ring.insert(f.ring.end(), converted.begin(), converted.begin() + static_cast<std::ptrdiff_t>(made));
            }
            return used;
        }

        // One pass out of the channel's ring, if it holds one (into `pass16`, or `pass32` when upsampling).
        bool takePass(Fifo &f, bool upsample, std::array<int16_t, cri::kPassSamples> &pass16,
                      std::array<int32_t, cri::kPassSamples> &pass32)
        {
            if ((upsample ? f.wide.size() : f.ring.size()) < cri::kPassSamples)
                return false;
            if (upsample)
            {
                std::copy(f.wide.begin(), f.wide.begin() + cri::kPassSamples, pass32.begin());
                f.wide.erase(f.wide.begin(), f.wide.begin() + cri::kPassSamples);
            }
            else
            {
                std::copy(f.ring.begin(), f.ring.begin() + cri::kPassSamples, pass16.begin());
                f.ring.erase(f.ring.begin(), f.ring.begin() + cri::kPassSamples);
            }
            return true;
        }

        // verify: the first mixed pass of a voice that is not silent, counted from the voice's first data (48 kHz output
        // frames on the mixer's pass clock, and host ms). The probe's "data -> first sample", without the probe build.
        template <size_t N, typename T>
        bool anyNonZero(const std::array<T, N> &pass)
        {
            for (const T x : pass)
                if (x != 0)
                    return true;
            return false;
        }

        void logFirstSound(uint32_t address, HostVoice &voice, bool upsample, const std::array<int16_t, cri::kPassSamples> &pass16,
                           const std::array<int32_t, cri::kPassSamples> &pass32)
        {
            if (voice.firstLogged || !voice.dataSeen || !(upsample ? anyNonZero(pass32) : anyNonZero(pass16)))
                return;
            voice.firstLogged = true;
            static int logged = 0;
            if (logged >= 4000)
                return;
            ++logged;
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - voice.dataTime).count();
            std::cerr << "[cri-audio] first sound: voice 0x" << std::hex << address << std::dec << " data to first "
                      << (g_passes - voice.dataPass) * cri::kPassSamples << " frames " << ms << " ms, play " << voice.play
                      << ", early " << voice.early.active << ", rate " << voice.rate << std::endl;
        }

        // One mixer pass: kPassSamples frames from every playing voice channel with a pass of data (a channel short of
        // it is left for the next pass, as CRI_ADX_Driver's slot loop does). A voice with an early start also mixes
        // before its play switch, from its audible path (Early).
        // Returns how many voice channels gave this pass data (0: the pass is silence).
        size_t mixPass(std::vector<int16_t> &out, bool realTime)
        {
            const bool hd = adxHdFromEnv();
            std::vector<std::array<int16_t, cri::kPassSamples>> inputs;
            std::vector<std::array<int32_t, cri::kPassSamples>> wideInputs; // hd: every input, widened or upsampled
            std::vector<int> scales[2];
            for (auto &[address, voice] : g_voices)
            {
                if (!voice.play && !voice.early.active)
                    continue;
                if (voice.realTime != realTime)
                    continue; // the other pull mixes it (always false without PS2X_CRI_REALTIME)
                const int v = volumeOf(voice.volume);
                for (uint32_t ch = 0; ch < voice.channels; ++ch)
                {
                    Fifo &f = voice.fifo[ch];
                    std::array<int16_t, cri::kPassSamples> pass16{};
                    std::array<int32_t, cri::kPassSamples> pass32{};
                    bool upsample = prepare(f, voice, hd);
                    Fifo *audible = &f;
                    if (!voice.early.active)
                    {
                        // Without an early start: the mirror -> converter -> ring -> mixer, as the driver does.
                        const size_t used = feed(f, voice, upsample, f.samples, 0u);
                        f.samples.erase(f.samples.begin(), f.samples.begin() + static_cast<std::ptrdiff_t>(used));
                    }
                    else
                    {
                        Early &early = voice.early;
                        if (voice.play)
                        {
                            // The game's view: takes from the mirror exactly as without the knob; its output is dropped.
                            const size_t used = feed(f, voice, upsample, f.samples, 0u);
                            f.samples.erase(f.samples.begin(), f.samples.begin() + static_cast<std::ptrdiff_t>(used));
                            early.twin[ch] += used;
                            std::array<int16_t, cri::kPassSamples> dropped16;
                            std::array<int32_t, cri::kPassSamples> dropped32;
                            if (takePass(f, upsample, dropped16, dropped32) && earlyVerifyFromEnv() &&
                                early.twinLog[ch].size() < (1u << 22))
                            {
                                if (upsample)
                                    early.twinLog[ch].insert(early.twinLog[ch].end(), dropped32.begin(), dropped32.end());
                                else
                                    early.twinLog[ch].insert(early.twinLog[ch].end(), dropped16.begin(), dropped16.end());
                            }
                        }
                        // The audible path: ahead of the game's view by taken - twin samples of the same mirror.
                        Fifo &real = early.real[ch];
                        upsample = prepare(real, voice, hd);
                        audible = &real;
                        const size_t cap = static_cast<size_t>(earlyMsFromEnv()) * 2u * voice.rate / 1000u + 512u;
                        // The twin can consume past what the audible path took (it starved and the game's data then
                        // arrived): the audible path then reads from the mirror's front, never from a wrapped offset.
                        early.taken[ch] = std::max(early.taken[ch], early.twin[ch]);
                        if (voice.play || early.taken[ch] < cap)
                            early.taken[ch] += feed(real, voice, upsample, f.samples, early.taken[ch] - early.twin[ch]);
                        else
                            ++g_earlyHolds; // before the play switch, the lead reached its cap: hold (a gap), never run on
                    }
                    if (voice.early.active && earlyVerifyFromEnv())
                    {
                        Early &early = voice.early;
                        const bool got = takePass(*audible, upsample, pass16, pass32);
                        if (got && !early.started[ch])
                        {
                            early.started[ch] = true;
                            early.startVolume = voice.volume;
                            early.startBalance = voice.balance;
                            early.startPan[ch] = voice.pan[ch];
                        }
                        if (!got && early.started[ch])
                            ++(voice.play ? early.holesAfterPlay[ch] : early.holesBeforePlay[ch]);
                        if (got && early.realLog[ch].size() < (1u << 22))
                        {
                            if (upsample)
                                early.realLog[ch].insert(early.realLog[ch].end(), pass32.begin(), pass32.end());
                            else
                                early.realLog[ch].insert(early.realLog[ch].end(), pass16.begin(), pass16.end());
                        }
                        if (!got)
                        {
                            if (!audible->ring.empty() || !audible->wide.empty() || !f.samples.empty())
                                ++g_starved;
                            continue;
                        }
                    }
                    else if (!takePass(*audible, upsample, pass16, pass32))
                    {
                        if (!audible->ring.empty() || !audible->wide.empty() || !f.samples.empty())
                            ++g_starved; // data, but not a pass of it: the slot loop skips the ring (a gap)
                        else if (voice.play)
                            ++g_dry;
                        continue;
                    }
                    if (ch == 0u && voice.play)
                        voice.playedFrames += cri::kPassSamples;
                    if (ch == 0u && voice.awaitAudible && (upsample ? anyNonZero(pass32) : anyNonZero(pass16)))
                    {
                        voice.awaitAudible = false;
                        std::fprintf(stderr, "[cri-rt] voice 0x%x audible %.1f ms after its play switch (%s)\n", address,
                                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - voice.playSwitch).count(),
                                     voice.realTime ? "real-time pull" : "SPU2 pull");
                    }
                    if (earlyVerifyFromEnv() && ch == 0u)
                        logFirstSound(address, voice, upsample, pass16, pass32);
                    if (upsample)
                        wideInputs.push_back(pass32);
                    else if (hd)
                    {
                        std::array<int32_t, cri::kPassSamples> widened{};
                        std::copy(pass16.begin(), pass16.end(), widened.begin());
                        wideInputs.push_back(widened);
                    }
                    else
                        inputs.push_back(pass16);
                    for (int c = 0; c < 2; ++c)
                        scales[c].push_back(cri::slotScale(v, voice.pan[ch], voice.balance, c));
                }
            }
            int16_t left[cri::kPassSamples], right[cri::kPassSamples];
            if (hd)
            {
                // The mixer's saturation point for the wide samples: after the slot's scale, on the sum (mixWide).
                std::vector<const int32_t *> pointers;
                for (const auto &p : wideInputs)
                    pointers.push_back(p.data());
                mixWide(pointers.data(), scales[0].data(), pointers.size(), cri::kPassSamples, left);
                mixWide(pointers.data(), scales[1].data(), pointers.size(), cri::kPassSamples, right);
            }
            else
            {
                std::vector<const int16_t *> pointers;
                for (const auto &p : inputs)
                    pointers.push_back(p.data());
                cri::mixChannel(pointers.data(), scales[0].data(), pointers.size(), left);
                cri::mixChannel(pointers.data(), scales[1].data(), pointers.size(), right);
            }
            for (size_t k = 0; k < cri::kPassSamples; ++k)
            {
                out.push_back(left[k]);
                out.push_back(right[k]);
            }
            return inputs.size() + wideInputs.size();
        }

        void writeDumpHeader()
        {
            const uint32_t dataBytes = static_cast<uint32_t>(g_dumpFrames * 4u);
            const uint32_t rate = 48000u, byteRate = rate * 4u;
            const uint16_t format = 1u, channels = 2u, align = 4u, bits = 16u;
            const uint32_t riff = 36u + dataBytes, fmtSize = 16u;
            const std::streampos at = g_dump.tellp();
            g_dump.seekp(0);
            g_dump.write("RIFF", 4).write(reinterpret_cast<const char *>(&riff), 4).write("WAVEfmt ", 8);
            g_dump.write(reinterpret_cast<const char *>(&fmtSize), 4).write(reinterpret_cast<const char *>(&format), 2);
            g_dump.write(reinterpret_cast<const char *>(&channels), 2).write(reinterpret_cast<const char *>(&rate), 4);
            g_dump.write(reinterpret_cast<const char *>(&byteRate), 4).write(reinterpret_cast<const char *>(&align), 2);
            g_dump.write(reinterpret_cast<const char *>(&bits), 2).write("data", 4);
            g_dump.write(reinterpret_cast<const char *>(&dataBytes), 4);
            if (at > 44)
                g_dump.seekp(at);
            g_dump.flush();
        }

        void dumpFrames(const int16_t *stereo, size_t frames)
        {
            std::lock_guard<std::mutex> lock(g_dumpMutex);
            if (!g_dump.is_open())
                return;
            g_dump.write(reinterpret_cast<const char *>(stereo), static_cast<std::streamsize>(frames * 4u));
            const uint64_t before = g_dumpFrames;
            g_dumpFrames += frames;
            if (before / (48000u * 5u) != g_dumpFrames / (48000u * 5u))
                writeDumpHeader();
        }

        void rtTopUpLocked();

        // The SPU2's pull (the thread that runs the IOP, a block at a time): CRI's mix in place of core 0's ADMA input.
        size_t pullSource(int16_t *frames, size_t count)
        {
            // PS2X_CRI_REALTIME: only the game-time streams (voices, one-shot tracks) come here; the looping ones go to the
            // host device in real time (made ahead here for rtPull). Without the knob every voice is game time, as before.
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                pullMixLocked(frames, count);
                rtTopUpLocked();
            }
            dumpFrames(frames, count);
            g_emuFrames.fetch_add(count, std::memory_order_relaxed);
            return count;
        }

        // PS2X_CRI_REALTIME: `frames` stereo frames of the looping streams' mix added into out (48 kHz s16), at the device's
        // pace. The device's callback (the sink's other sources wait on it): no lock, no wait, no allocation; frames not
        // made yet stay silent (counted).
        void rtPull(void *, int16_t *out, uint32_t frames)
        {
            uint64_t read = g_rtRead.load(std::memory_order_relaxed);
            if (g_rtFlush.exchange(false, std::memory_order_acq_rel))
                read = std::max(read, g_rtFlushAt.load(std::memory_order_relaxed)); // frames made after the flush stay
            const uint64_t write = g_rtWrite.load(std::memory_order_acquire);
            const uint64_t ahead = write - read;
            if (ahead < g_rtAheadMin.load(std::memory_order_relaxed))
                g_rtAheadMin.store(ahead, std::memory_order_relaxed);
            const size_t n = static_cast<size_t>(std::min<uint64_t>(frames, ahead));
            float gain[2];
            const bool known = ps2x::iop::cri::admaGainKnown();
            for (uint32_t ch = 0u; ch < 2u; ++ch)
                gain[ch] = known ? ps2x::iop::cri::admaOutputGain(ch) : 1.0f; // unity until the SPU2 has rendered once
            for (size_t f = 0u; f < n; ++f)
            {
                const int16_t *src = g_rtRing.data() + ((read + f) % kRtRingFrames) * 2u;
                for (size_t c = 0u; c < 2u; ++c)
                {
                    const float v = static_cast<float>(out[f * 2u + c]) + static_cast<float>(src[c]) * gain[c];
                    out[f * 2u + c] = static_cast<int16_t>(std::clamp(v, -32768.0f, 32767.0f));
                }
            }
            g_rtRead.store(read + n, std::memory_order_release);
            if (n < frames && g_rtActive.load(std::memory_order_relaxed))
                g_rtShort.fetch_add(frames - n, std::memory_order_relaxed);
            g_rtFrames.fetch_add(frames, std::memory_order_relaxed);
        }

        // The producer, with g_mutex held (the SPU2's pull and every ExecServer): the looping streams' passes made until
        // kRtAheadFrames are ahead of the device. Under PS2X_AUDIO_STATS also the stats line, every 2 s.
        void rtTopUpLocked()
        {
            const bool stats = statsFromEnv();
            if (g_rtMode != RtMode::Sink && g_rtMode != RtMode::Thread)
            {
                // Knob off (or no device yet), stats only: the device sum's peak and clipped samples, every 2 s.
                static std::chrono::steady_clock::time_point last{};
                const auto now = std::chrono::steady_clock::now();
                if (!stats || !ps2_audio_sink::isOpen() || now - last < std::chrono::seconds(2))
                    return;
                const bool first = last == std::chrono::steady_clock::time_point{};
                last = now;
                const ps2_audio_sink::SumStats sum = ps2_audio_sink::sumStats();
                if (!first)
                    std::fprintf(stderr, "[cri-rt] off: device sum peak %.3f, %llu samples over 0 dBFS (limiter %s)\n", sum.peak,
                                 static_cast<unsigned long long>(sum.overBefore), sum.limiter ? "on" : "off");
                return;
            }
            if (stats)
                for (const auto &[address, voice] : g_voices)
                    if (voice.play && voice.realTime && voice.rate != 0u)
                    {
                        const double ms = static_cast<double>(voice.fifo[0].samples.size()) * 1000.0 / voice.rate;
                        g_rtMirrorMinMs = g_rtMirrorMinMs < 0.0 ? ms : std::min(g_rtMirrorMinMs, ms);
                    }
            if (g_rtPass.capacity() < cri::kPassSamples * 2u)
                g_rtPass.reserve(cri::kPassSamples * 2u);
            bool active = false;
            for (const auto &[address, voice] : g_voices)
                active = active || (voice.play && voice.realTime);
            g_rtActive.store(active, std::memory_order_relaxed);
            const uint64_t read = g_rtRead.load(std::memory_order_acquire);
            uint64_t write = g_rtWrite.load(std::memory_order_relaxed);
            // Only what the real-time voices really have is made ahead: no music playing, or a voice short of a pass,
            // stops the top-up (the device then gets silence for the frames not made, counted as short; no silence is
            // locked into the ring, and the mirror is not drained ahead of the device).
            while (active && write - read < kRtAheadFrames)
            {
                const uint64_t gaps = g_starved + g_dry;
                g_rtPass.clear();
                const size_t mixed = mixPass(g_rtPass, true);
                const size_t n = g_rtPass.size() / 2u;
                if (mixed == 0u || n == 0u || write - read + n > kRtRingFrames)
                    break;
                for (size_t f = 0u; f < n; ++f)
                {
                    int16_t *dst = g_rtRing.data() + ((write + f) % kRtRingFrames) * 2u;
                    dst[0] = g_rtPass[f * 2u];
                    dst[1] = g_rtPass[f * 2u + 1u];
                }
                write += n;
                if (g_starved + g_dry != gaps)
                    break; // a real-time voice was short in this pass (another one had data): stop after it
            }
            g_rtWrite.store(write, std::memory_order_release);
            if (!stats)
                return;
            const auto now = std::chrono::steady_clock::now();
            const uint64_t total = g_rtFrames.load(std::memory_order_relaxed);
            const uint64_t shortFrames = g_rtShort.load(std::memory_order_relaxed);
            if (g_rtStatStart == std::chrono::steady_clock::time_point{})
            {
                g_rtStatStart = now;
                g_rtStatFrames = total;
                g_rtStatEmu = g_emuFrames.load(std::memory_order_relaxed);
                g_rtStatStarved = g_starved;
                g_rtStatDry = g_dry;
                g_rtStatShort = shortFrames;
                return;
            }
            const double secs = std::chrono::duration<double>(now - g_rtStatStart).count();
            if (secs < 2.0)
                return;
            const uint64_t emu = g_emuFrames.load(std::memory_order_relaxed);
            const uint64_t aheadMin = g_rtAheadMin.exchange(~0ull, std::memory_order_relaxed);
            const ps2_audio_sink::SumStats sum = ps2_audio_sink::sumStats();
            std::fprintf(stderr,
                         "[cri-rt] %.0f real/s, %.0f emulated/s, %llu starved passes, %llu dry passes, mirror min %.0f ms, made ahead "
                         "min %.1f ms, %llu short frames, gain %.3f/%.3f%s, device sum peak %.3f, %llu samples over 0 dBFS before "
                         "the limiter (%s), %llu after, ADMA transfers core0 %llu (non-zero %llu, distinct %llu) core1 %llu (non-zero %llu)%s\n",
                         static_cast<double>(total - g_rtStatFrames) / secs, static_cast<double>(emu - g_rtStatEmu) / secs,
                         static_cast<unsigned long long>(g_starved - g_rtStatStarved), static_cast<unsigned long long>(g_dry - g_rtStatDry),
                         g_rtMirrorMinMs, aheadMin == ~0ull ? -1.0 : static_cast<double>(aheadMin) / 48.0,
                         static_cast<unsigned long long>(shortFrames - g_rtStatShort),
                         ps2x::iop::cri::admaOutputGain(0u), ps2x::iop::cri::admaOutputGain(1u),
                         ps2x::iop::cri::admaGainKnown() ? "" : " (not known yet: unity)", sum.peak,
                         static_cast<unsigned long long>(sum.overBefore), sum.limiter ? "on" : "off",
                         static_cast<unsigned long long>(sum.overAfter),
                         static_cast<unsigned long long>(ps2x::iop::cri::admaTransfers(0u, false)),
                         static_cast<unsigned long long>(ps2x::iop::cri::admaTransfers(0u, true)),
                         static_cast<unsigned long long>(ps2x::iop::cri::admaDistinctCore0()),
                         static_cast<unsigned long long>(ps2x::iop::cri::admaTransfers(1u, false)),
                         static_cast<unsigned long long>(ps2x::iop::cri::admaTransfers(1u, true)),
                         ps2x::iop::cri::admaReverbRouted() ? ", reverb routed (not on this path)" : "");
            g_rtStatStart = now;
            g_rtStatFrames = total;
            g_rtStatEmu = emu;
            g_rtStatStarved = g_starved;
            g_rtStatDry = g_dry;
            g_rtStatShort = shortFrames;
            g_rtMirrorMinMs = -1.0;
        }

        bool nullSinkFromEnv()
        {
            static const bool on = [] { const char *v = std::getenv("PS2X_AUDIO_NULL_SINK"); return v && *v && *v != '0'; }();
            return on;
        }

        // PS2X_CRI_REALTIME: picks the real-time puller once (the sink is open by the first ExecServer).
        // The voices already playing when the real-time pull starts (the first ExecServer, or a state's): classed now, as
        // at their play switch.
        void classifyPlaying()
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            for (auto &[address, voice] : g_voices)
            {
                if (!voice.play)
                    continue;
                const StreamClass c = streamClass(voice.sj[0]);
                voice.looping = c.looping;
                voice.realTime = c.looping;
                voice.rtMark = g_rtFrames.load(std::memory_order_relaxed);
                voice.emuMark = g_emuFrames.load(std::memory_order_relaxed);
                voice.playStart = std::chrono::steady_clock::now();
                voice.playedFrames = 0u;
                if (statsFromEnv())
                    std::fprintf(stderr, "[cri-rt] voice 0x%x class (playing at start): %s -> %s\n", address, c.why.c_str(),
                                 voice.realTime ? "real time" : "game time");
            }
        }

        void attachRealtime()
        {
            if (g_rtMode != RtMode::None || !realtimeFromEnv())
                return;
            if (ps2_audio_sink::isOpen())
            {
                if (ps2_audio_sink::addSource(&rtPull, nullptr) >= 0)
                {
                    // The music now joins the SPU2's output at the device: the sum gets the SPU2's limiter rule there
                    // (the SPU2's own limiter only sees the sound effects and voices).
                    ps2_audio_sink::setSumLimiter(true);
                    g_rtMode = RtMode::Sink;
                    std::cerr << "[cri-rt] on: the CRI mix is a real-time source of the sound device (looping streams; "
                                 "voices and one-shot tracks stay on SPU2 core 0 in game time)"
                              << std::endl;
                    classifyPlaying();
                    return;
                }
                std::cerr << "[cri-rt] off: the sound device has no free source slot" << std::endl;
                g_rtMode = RtMode::Off;
                return;
            }
            if (nullSinkFromEnv())
            {
                g_rtMode = RtMode::Thread;
                g_rtThread = std::thread([]
                {
                    auto next = std::chrono::steady_clock::now();
                    std::vector<int16_t> out(512u * 2u);
                    while (!g_rtStop.load(std::memory_order_relaxed))
                    {
                        next += std::chrono::microseconds(10667);
                        std::this_thread::sleep_until(next);
                        std::fill(out.begin(), out.end(), int16_t{0});
                        rtPull(nullptr, out.data(), 512u);
                    }
                });
                g_rtThread.detach();
                std::atexit([]
                {
                    // the thread must not touch the mixer's state while the statics go away
                    g_rtStop.store(true, std::memory_order_relaxed);
                    std::this_thread::sleep_for(std::chrono::milliseconds(30));
                });
                std::cerr << "[cri-rt] on: the CRI mix is pulled in real time by a null-sink thread (looping streams; voices "
                             "and one-shot tracks stay on SPU2 core 0 in game time)"
                          << std::endl;
                classifyPlaying();
                return;
            }
            // No device of our own yet (or raylib's stream): looked at again every ExecServer, so a device that opens
            // later still gets the music (the voices playing then are classed at that point).
            static bool told = false;
            if (!told)
            {
                told = true;
                std::cerr << "[cri-rt] off: no LowLat sound device (raylib's stream) and no null sink (checked again while it runs)"
                          << std::endl;
            }
        }

        // Hands the mix to the IOP the runtime made, once it exists (and again if it is made anew); until then the
        // interim output paces it.
        void attachSource()
        {
            ps2x::iop::IopSubsystem *iop = ps2x::iop::IopSubsystem::current();
            if (!iop || iop == g_source)
                return;
            iop->setSoundInputSource(kSpu2Core, pullSource);
            ps2x::iop::cri::setDriverIdle(true); // nobody hears the driver's passes now: a native routine skips them
            g_source = iop;
            std::cerr << "[cri-audio] the mix is SPU2 core " << kSpu2Core << "'s sound input (in place of its ADMA)" << std::endl;
        }

        void returnValue(R5900Context *ctx, uint32_t value)
        {
            setReturnU32(ctx, value);
            ctx->pc = getRegU32(ctx, 31);
        }

        uint32_t playLevelKey(const HostVoice &voice) { return voice.rate * 4u + voice.channels; }

        // The game started this voice (its play switch went on) with the mirror holding this much: the level its start
        // condition needs. The smallest such fill seen for the rate and channel count is kept (a voice whose ring
        // arrives already full is not a start from a buffer and is left out).
        void learnPlayLevel(const HostVoice &voice)
        {
            const size_t fill = voice.fifo[0].samples.size();
            if (fill < 256u || fill > kMirrorBytes / 4u)
                return;
            size_t &level = g_playLevel[playLevelKey(voice)];
            if (level == 0u || fill < level)
                level = fill;
        }

        // Starts the audible path when the mirror holds the game's play level less the head start (and a mixer pass), so
        // that the game's play switch is about <knob> ms away and the audio runs gaplessly until it.
        void maybeStartEarly(uint32_t address, HostVoice &voice)
        {
            const auto it = g_playLevel.find(playLevelKey(voice));
            if (earlyMsFromEnv() == 0 || it == g_playLevel.end() || voice.rate == 0u)
                return;
            const size_t headStart = static_cast<size_t>(earlyMsFromEnv()) * voice.rate / 1000u;
            const size_t pass = static_cast<size_t>(cri::kPassSamples) * voice.rate / 48000u + 8u;
            const size_t need = std::max(it->second > headStart ? it->second - headStart : size_t{0}, pass);
            for (uint32_t ch = 0; ch < voice.channels; ++ch)
                if (voice.fifo[ch].samples.size() < need)
                    return;
            if (!voice.volumeWritten)
            {
                // The game has not set this voice's volume since its data came: what it will mix at is not known yet.
                // (Its pan and balance are set before the data: ADXT's start 0x001ECAE8 / 0x001EC47C and the game's
                // 0x002D94BC / 0x002D9774; no pan or balance write was seen between a voice's data and its play switch.
                // The volume is set again after the data, by 0x001D5204.)
                if (!voice.levelWaited)
                {
                    voice.levelWaited = true;
                    ++g_earlyLevelWaits;
                }
                return;
            }
            voice.early = Early{};
            voice.early.active = true;
            for (Fifo &f : voice.early.real)
            {
                f.converter.configure(voice.rate);
                f.hd.configure(voice.rate);
            }
            ++g_earlyStarts;
            static int logged = 0;
            if (logged < 8)
            {
                ++logged;
                std::cerr << "[cri-audio] early start: voice 0x" << std::hex << address << std::dec << " at "
                          << voice.fifo[0].samples.size() << " buffered samples (play level " << it->second << ", head start "
                          << earlyMsFromEnv() << " ms, mix frame " << g_dumpFrames << ")" << std::endl;
            }
        }

        HostVoice *find(uint32_t address)
        {
            const auto it = g_voices.find(address);
            return it == g_voices.end() ? nullptr : &it->second;
        }
    }

    void nativeExecServer(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        g_rdram = rdram;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            for (uint32_t i = 0; i < kVoiceCount; ++i)
            {
                const uint32_t address = kVoices + i * kVoiceSize;
                const uint32_t channels = r32(address + 4u);
                const std::array<uint32_t, 2> sj{r32(address + 0x18u), channels > 1u ? r32(address + 0x1Cu) : 0u};
                bool usable = r8(address) == 1u && (channels == 1u || channels == 2u);
                for (uint32_t ch = 0; usable && ch < channels; ++ch)
                    usable = isRingSj(sj[ch]);
                if (!usable)
                {
                    if (const HostVoice *gone = find(address))
                        reportEarly(address, *gone, "voice gone");
                    if (const HostVoice *gone = find(address); gone && gone->realTime)
                        rtFlushLocked();
                    g_voices.erase(address);
                    continue;
                }
                HostVoice *voice = find(address);
                if (!voice || voice->channels != channels || voice->sj != sj)
                {
                    // A new voice in the slot (PS2RNA_Create), or the first look at one a save state brought.
                    if (voice && voice->realTime)
                        rtFlushLocked();
                    voice = &(g_voices[address] = HostVoice{});
                    voice->channels = channels;
                    voice->sj = sj;
                    for (uint32_t ch = 0; ch < channels; ++ch)
                    {
                        completeTransfer(address, r32(address + 0x10u + 4u * ch));
                        voice->readPos[ch] = r32(sj[ch] + 0x18u);
                    }
                }
                bool moved = false; // lane 1's position changed under this code: a state was loaded, or the game reset the ring
                for (uint32_t ch = 0; ch < channels; ++ch)
                    moved = moved || r32(sj[ch] + 0x18u) != voice->readPos[ch];
                if (moved)
                {
                    static int logged = 0;
                    if (logged < 8)
                    {
                        ++logged;
                        std::cerr << "[cri-audio] voice 0x" << std::hex << address << std::dec << ": its ring position changed "
                                  << "outside the native path (a state load, or the game restarted the stream): "
                                  << voice->fifo[0].samples.size() + voice->fifo[0].ring.size() + voice->fifo[0].wide.size()
                                  << " buffered samples dropped (mix frame " << g_dumpFrames << ")" << std::endl;
                    }
                    clearFifos(*voice);
                    for (uint32_t ch = 0; ch < channels; ++ch)
                        completeTransfer(address, r32(address + 0x10u + 4u * ch));
                    if (voice->realTime)
                        rtFlushLocked(); // what was made ahead belongs to the old stream
                }
                const bool wasPlay = voice->play;
                voice->play = r8(address + 0x50u) == 1u;
                voice->rate = r32(address + 0x30u);
                voice->volume = s32(address + 0x38u);
                voice->balance = s32(address + 0x5Cu);
                for (uint32_t ch = 0; ch < channels; ++ch)
                    voice->pan[ch] = s32(address + 0x40u + 4u * ch);
                if (!wasPlay && voice->play && earlyTracking())
                    learnPlayLevel(*voice);
                if (!wasPlay && voice->play && statsFromEnv())
                {
                    voice->playSwitch = std::chrono::steady_clock::now();
                    voice->awaitAudible = true;
                }
                if ((realtimeFromEnv() || statsFromEnv()) && !wasPlay && voice->play)
                {
                    voice->rtMark = g_rtFrames.load(std::memory_order_relaxed);
                    voice->emuMark = g_emuFrames.load(std::memory_order_relaxed);
                    voice->playStart = std::chrono::steady_clock::now();
                    voice->playedFrames = 0u;
                    const StreamClass c = streamClass(sj[0]);
                    voice->looping = c.looping;
                    // A real-time pull must be running for the looping class; a class not known stays game time.
                    voice->realTime = realtimeFromEnv() && c.looping && (g_rtMode == RtMode::Sink || g_rtMode == RtMode::Thread);
                    if (statsFromEnv())
                        std::fprintf(stderr, "[cri-rt] voice 0x%x class: %s -> %s\n", address, c.why.c_str(),
                                     voice->realTime ? "real time" : "game time");
                }
                else if ((realtimeFromEnv() || statsFromEnv()) && wasPlay && voice->play)
                {
                    // The same voice may carry a new stream without its play switch going off (a restart, a state load):
                    // its class is checked again at every ExecServer; a change moves it to the other pull from here on.
                    const StreamClass c = streamClass(sj[0], false);
                    if (c.looping != voice->looping)
                    {
                        if (voice->realTime)
                            rtFlushLocked(); // the old stream's made-ahead part is dropped
                        voice->looping = c.looping;
                        voice->realTime = realtimeFromEnv() && c.looping && (g_rtMode == RtMode::Sink || g_rtMode == RtMode::Thread);
                        static int changes = 0;
                        if (statsFromEnv() && changes < 200)
                        {
                            ++changes;
                            std::fprintf(stderr, "[cri-rt] voice 0x%x class change: %s -> %s\n", address,
                                         streamClass(sj[0]).why.c_str(), voice->realTime ? "real time" : "game time");
                        }
                    }
                }
                else if ((realtimeFromEnv() || statsFromEnv()) && wasPlay && !voice->play)
                {
                    // lip-sync: how far this stream's sound ran ahead of emulated time over its play (0 for a game-time
                    // stream up to its gaps; the real-time drift for a looping one). "real" is host time.
                    const int64_t rt = static_cast<int64_t>(std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                                                                          voice->playStart).count() * 48000.0);
                    const int64_t emu = static_cast<int64_t>(g_emuFrames.load(std::memory_order_relaxed) - voice->emuMark);
                    const int64_t played = static_cast<int64_t>(voice->playedFrames);
                    std::fprintf(stderr, "[cri-rt] voice 0x%x end: %s, %s, played %.2f s of sound, %.2f s real, %.2f s emulated, lead %.0f ms\n",
                                 address, voice->realTime ? "real time" : "game time", voice->looping ? "looping" : "one-shot",
                                 static_cast<double>(played) / 48000.0,
                                 static_cast<double>(rt) / 48000.0, static_cast<double>(emu) / 48000.0,
                                 static_cast<double>(played - emu) / 48.0);
                    voice->realTime = false;
                }
                if (!wasPlay && voice->play && voice->dataSeen && earlyVerifyFromEnv())
                {
                    static int playLogged = 0;
                    if (playLogged < 4000)
                    {
                        ++playLogged;
                        std::cerr << "[cri-audio] play switch: voice 0x" << std::hex << address << std::dec << " data to play "
                                  << (g_passes - voice->dataPass) * cri::kPassSamples << " frames "
                                  << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - voice->dataTime).count()
                                  << " ms, first sound " << voice->firstLogged << ", early " << voice->early.active << std::endl;
                    }
                }
                if (!wasPlay && voice->play && voice->early.active)
                {
                    voice->early.sawPlay = true;
                    voice->early.playVolume = voice->volume;
                    voice->early.playBalance = voice->balance;
                    voice->early.playPan = voice->pan;
                }
                if (!wasPlay && voice->play && earlyMsFromEnv() != 0 && earlyVerifyFromEnv())
                {
                    static int logged = 0;
                    if (logged < 4000)
                    {
                        ++logged;
                        std::cerr << "[cri-audio] early level at play: voice 0x" << std::hex << address << std::dec
                                  << " early " << (voice->early.active ? 1 : 0) << ", data seen " << (voice->dataSeen ? 1 : 0)
                                  << ", writes since data: volume " << voice->volumeWritten << " pan " << voice->panWritten
                                  << " balance " << voice->balanceWritten << ", waited " << voice->levelWaited << ", rate "
                                  << voice->rate << ", mix frame " << g_dumpFrames << std::endl;
                    }
                }
                if (wasPlay && !voice->play && earlyTracking())
                {
                    reportEarly(address, *voice, "stopped");
                    voice->early = Early{}; // stopped: back to the game's view, as without the knob
                    forgetData(*voice);
                }
                if (r8(address + 0x5Bu) != 0u)
                {
                    // PS2RNA's clear request: the driver drops the mirrors; the transfer restarts and clears it.
                    clearFifos(*voice);
                    if (r8(address + 0x58u) == 1u)
                        w8(address + 0x5Bu, 0u);
                }
                for (uint32_t ch = 0; ch < channels; ++ch)
                    if (r32(address + 0x10u + 4u * ch) == 0u || r8(r32(address + 0x10u + 4u * ch) + 2u) != 1u)
                        reclaimLane(address, sj[ch]);
                if (r8(address + 0x58u) == 1u)
                {
                    uint32_t bytes = kMirrorBytes;
                    for (uint32_t ch = 0; ch < channels; ++ch)
                    {
                        const uint32_t room = kMirrorBytes - static_cast<uint32_t>(voice->fifo[ch].samples.size() * 2u);
                        bytes = std::min({bytes, r32(sj[ch] + 0x0Cu), room});
                    }
                    bytes &= ~(kTransferAlign - 1u);
                    if (bytes != 0u)
                        for (uint32_t ch = 0; ch < channels; ++ch)
                            take(sj[ch], bytes, voice->fifo[ch]);
                }
                for (uint32_t ch = 0; ch < channels; ++ch)
                    voice->readPos[ch] = r32(sj[ch] + 0x18u);
                if (earlyTracking() && !voice->dataSeen && !voice->play && !voice->fifo[0].samples.empty())
                {
                    // The voice's first data: level writes count from here.
                    forgetData(*voice);
                    voice->dataSeen = true;
                    voice->dataPass = g_passes;
                    voice->dataTime = std::chrono::steady_clock::now();
                }
                if (voice->early.active && !voice->play && r8(address + 0x58u) != 1u)
                {
                    reportEarly(address, *voice, "transfer off before play");
                    voice->early = Early{}; // the transfer was switched off before the play switch
                }
                else if (earlyMsFromEnv() != 0 && !voice->early.active && !voice->play && r8(address + 0x58u) == 1u)
                    maybeStartEarly(address, *voice);
            }
            rtTopUpLocked();
        }
        attachSource();
        attachRealtime();
        if (!g_source && g_interim)
        {
            // No IOP to pull it yet: one 60 Hz tick of the mix.
            std::vector<int16_t> frames(kFramesPerTick * 2u);
            pullMix(frames.data(), kFramesPerTick);
            dumpFrames(frames.data(), kFramesPerTick);
        }
        returnValue(ctx, 0u);
    }

    void nativeGetNumData(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        // PS2RNA: the samples of channel 0 sent to the mirror and not yet taken by the driver.
        (void)runtime;
        g_rdram = rdram;
        std::lock_guard<std::mutex> lock(g_mutex);
        const HostVoice *voice = find(getRegU32(ctx, 4));
        returnValue(ctx, voice ? static_cast<uint32_t>(voice->fifo[0].samples.size()) : 0u);
    }

    void nativeGetNumRoom(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        // PS2RNA: the free samples of channel 0's mirror.
        (void)runtime;
        g_rdram = rdram;
        std::lock_guard<std::mutex> lock(g_mutex);
        const HostVoice *voice = find(getRegU32(ctx, 4));
        const uint32_t used = voice ? static_cast<uint32_t>(voice->fifo[0].samples.size()) : 0u;
        returnValue(ctx, kMirrorBytes / 2u - std::min(used, kMirrorBytes / 2u));
    }

    void nativeSetTransSw(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        // PS2RNA (0x00201730): on stores the switch; off stops the channels' SJRMTs (an in-flight copy completes) and
        // marks the voice stopped. The mirrors keep their data, as the driver's do.
        (void)runtime;
        g_rdram = rdram;
        const uint32_t address = getRegU32(ctx, 4), on = getRegU32(ctx, 5) & 0xFFu;
        if (address != 0u)
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (on == 1u)
                w8(address + 0x58u, 1u);
            else
            {
                const uint32_t channels = std::min(r32(address + 4u), 2u);
                for (uint32_t ch = 0; ch < channels; ++ch)
                    completeTransfer(address, r32(address + 0x10u + 4u * ch));
                w8(address + 0x59u, 1u);
                w8(address + 0x58u, 0u);
            }
        }
        returnValue(ctx, 0u);
    }

    namespace
    {
        // PS2X_CRI_EARLY_START: PS2RNA's level setters, wrapped to note which voice the game set a level on. Each calls
        // the recompiled setter (it only stores the field), then marks the voice.
        enum class LevelField { Volume, Pan, Balance };
        PS2Runtime::RecompiledFunction g_levelOriginal[3] = {};
        // PS2X_CRI_EARLY_VERIFY: ADXT's level calls (ADXT_SetOutVol, ADXT_SetOutPan, ADXT_SetOutBalance and the
        // pan + balance call 0x001EB928), wrapped to name the game's caller of each setter call.
        constexpr uint32_t kAdxtLevelCalls[4] = {0x001E9F28u, 0x001E9C08u, 0x001E9DF8u, 0x001EB928u};
        PS2Runtime::RecompiledFunction g_adxtOriginal[4] = {};
        uint32_t g_adxtCaller = 0u, g_adxtCallerOf = 0u;

        void levelSet(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, LevelField field)
        {
            g_rdram = rdram;
            const uint32_t address = getRegU32(ctx, 4);
            const int32_t value = static_cast<int32_t>(getRegU32(ctx, field == LevelField::Pan ? 6 : 5));
            const uint32_t channel = earlyVerifyFromEnv() ? getRegU32(ctx, 5) : 0u; // the log's pan channel (read before the setter runs)
            // The setters store only outside this state of PS2RNA (0x0052e538 == 1 with 0x0052e530 <= 0).
            const bool stores = !(r32(0x0052E538u) == 1u && s32(0x0052E530u) <= 0);
            g_levelOriginal[static_cast<int>(field)](rdram, ctx, runtime);
            if (!stores || address == 0u)
                return;
            std::lock_guard<std::mutex> lock(g_mutex);
            HostVoice *voice = find(address);
            if (!voice)
                return;
            // The host copy is refreshed only at the next ExecServer: take the stored level now, so an early
            // start from this write mixes at the level just written (not the voice's previous one).
            voice->volume = s32(address + 0x38u);
            voice->balance = s32(address + 0x5Cu);
            for (uint32_t ch = 0; ch < voice->channels && ch < voice->pan.size(); ++ch)
                voice->pan[ch] = s32(address + 0x40u + 4u * ch);
            if (voice->dataSeen && !voice->play)
            {
                if (field == LevelField::Volume)
                    voice->volumeWritten = true;
                else if (field == LevelField::Pan)
                    voice->panWritten = true;
                else
                    voice->balanceWritten = true;
                // The level the start waited for is in: start now, not at the next ExecServer.
                if (!voice->early.active && r8(address + 0x58u) == 1u)
                    maybeStartEarly(address, *voice);
            }
            if (earlyVerifyFromEnv())
            {
                static int logged = 0;
                if (logged < 4000)
                {
                    ++logged;
                    static const char *const kNames[3] = {"volume", "pan", "balance"};
                    std::cerr << "[cri-audio] early level write: voice 0x" << std::hex << address << std::dec << " "
                              << kNames[static_cast<int>(field)];
                    if (field == LevelField::Pan)
                        std::cerr << " ch" << channel;
                    std::cerr << " " << value << " (adxt call 0x" << std::hex << g_adxtCallerOf << " from 0x" << g_adxtCaller
                              << std::dec << "), data seen " << voice->dataSeen << ", fill " << voice->fifo[0].samples.size()
                              << ", play " << voice->play << ", early " << voice->early.active << ", mix frame " << g_dumpFrames
                              << std::endl;
                }
            }
        }

        void levelSetVolume(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) { levelSet(rdram, ctx, runtime, LevelField::Volume); }
        void levelSetPan(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) { levelSet(rdram, ctx, runtime, LevelField::Pan); }
        void levelSetBalance(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) { levelSet(rdram, ctx, runtime, LevelField::Balance); }

        template <int I>
        void adxtLevelCall(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_adxtCaller = getRegU32(ctx, 31);
            g_adxtCallerOf = kAdxtLevelCalls[I];
            g_adxtOriginal[I](rdram, ctx, runtime);
        }
    }

    namespace
    {
        // PS2X_CRI_REALTIME (A), log only: FUN_00336D00 (called by 0x3B7FA0 / 0x3BA1F0) reads one ACSSND player's status
        // and its active ADXT's loop count (adxt_GetLpCnt) - the one place where game logic follows a looping stream,
        // whose loop count runs on real time under the knob. Logs each change of its result, with the looping streams'
        // lead over game time at that moment.
        PS2Runtime::RecompiledFunction g_loopCheckOriginal = nullptr;
        uint64_t g_loopCheckCalls = 0u;
        uint32_t g_loopCheckLast = 0xFFFFFFFFu;
        int g_loopCheckLogged = 0;

        void loopCheckWatch(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_loopCheckOriginal(rdram, ctx, runtime);
            if (!g_rdram)
                g_rdram = rdram;
            ++g_loopCheckCalls;
            const uint32_t result = getRegU32(ctx, 2) & 0xFFFFu;
            if (result == g_loopCheckLast || g_loopCheckLogged >= 200 || !statsFromEnv())
                return;
            g_loopCheckLast = result;
            ++g_loopCheckLogged;
            const uint32_t base = r32(0x005D802Cu);
            const uint32_t player = (base >= 0x00100000u && base < 0x02000000u) ? r32(base + 0x10Cu) : 0u;
            double lead = 0.0;
            int streams = 0;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                const uint64_t emuNow = g_emuFrames.load(std::memory_order_relaxed);
                for (const auto &[address, voice] : g_voices)
                    if (voice.play && voice.realTime)
                    {
                        const double ms = (static_cast<double>(voice.playedFrames) - static_cast<double>(emuNow - voice.emuMark)) / 48.0;
                        lead = streams++ ? std::max(lead, ms) : ms;
                    }
            }
            std::fprintf(stderr, "[cri-rt] loop check 0x336d00: player 0x%x -> 0x%x (call %llu), %d looping stream(s) on real time, "
                         "lead %.0f ms\n", player, result, static_cast<unsigned long long>(g_loopCheckCalls), streams, lead);
        }

        // Log only (knob + PS2X_AUDIO_STATS): the loop count read itself (0x1EAB78, called only from 0x336D00 at 0x336D3C,
        // after the player's status was not 3 = playing). A count above 0 there decides 0x336D00's result (0xFFFF);
        // with the stream on real time that count runs on real time. Counts every read; logs each read above 0 (200 at most)
        // with the ADXT's status and its class, and the totals at every power of two.
        PS2Runtime::RecompiledFunction g_lpCntOriginal = nullptr;
        uint64_t g_lpCntReads = 0u, g_lpCntPositive = 0u, g_lpCntPositiveRt = 0u;
        int g_lpCntLogged = 0;

        void lpCntWatch(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t adxt = getRegU32(ctx, 4);
            g_lpCntOriginal(rdram, ctx, runtime);
            if (!g_rdram)
                g_rdram = rdram;
            const int32_t count = static_cast<int32_t>(getRegU32(ctx, 2));
            ++g_lpCntReads;
            if (count > 0)
            {
                const bool valid = adxt >= 0x00100000u && adxt < 0x02000000u;
                const uint32_t sj = valid ? r32(adxt + 0x18u) : 0u;
                bool realTime = false;
                {
                    std::lock_guard<std::mutex> lock(g_mutex);
                    for (const auto &[address, voice] : g_voices)
                        realTime = realTime || (voice.sj[0] == sj && voice.realTime);
                }
                ++g_lpCntPositive;
                g_lpCntPositiveRt += realTime ? 1u : 0u;
                if (g_lpCntLogged < 200)
                {
                    ++g_lpCntLogged;
                    std::fprintf(stderr, "[cri-rt] loop count read 0x1eab78: ADXT 0x%x status %u -> %d (%s), read %llu, %llu above 0 "
                                 "(%llu on real time)\n", adxt, valid ? r8(adxt + 1u) : 0u, count, realTime ? "real time" : "game time",
                                 static_cast<unsigned long long>(g_lpCntReads), static_cast<unsigned long long>(g_lpCntPositive),
                                 static_cast<unsigned long long>(g_lpCntPositiveRt));
                }
            }
            if ((g_lpCntReads & (g_lpCntReads - 1u)) == 0u)
                std::fprintf(stderr, "[cri-rt] loop count reads 0x1eab78: %llu, %llu above 0 (%llu on real time)\n",
                             static_cast<unsigned long long>(g_lpCntReads), static_cast<unsigned long long>(g_lpCntPositive),
                             static_cast<unsigned long long>(g_lpCntPositiveRt));
        }
    }

    void installEarlyLevelHooks(PS2Runtime::RecompiledFunction *(*slot)(uint32_t))
    {
        if (realtimeFromEnv() && statsFromEnv())
        {
            if (PS2Runtime::RecompiledFunction *entry = slot(0x00336D00u))
            {
                g_loopCheckOriginal = *entry;
                *entry = loopCheckWatch;
            }
            else
                std::cerr << "[cri-rt] no recompiled function at 0x336d00: its loop check is not logged" << std::endl;
            if (PS2Runtime::RecompiledFunction *entry = slot(0x001EAB78u))
            {
                g_lpCntOriginal = *entry;
                *entry = lpCntWatch;
            }
            else
                std::cerr << "[cri-rt] no recompiled function at 0x1eab78: its loop count reads are not counted" << std::endl;
        }
        if (earlyMsFromEnv() == 0)
            return;
        constexpr uint32_t kSetters[3] = {0x00201D78u, 0x00201DB8u, 0x00201E08u};
        constexpr PS2Runtime::RecompiledFunction kWrappers[3] = {levelSetVolume, levelSetPan, levelSetBalance};
        for (uint32_t a : kSetters)
            if (!slot(a))
            {
                std::cerr << "[cri-audio] no recompiled function at 0x" << std::hex << a << std::dec
                          << ": PS2X_CRI_EARLY_START off" << std::endl;
                return;
            }
        for (int i = 0; i < 3; ++i)
        {
            g_levelOriginal[i] = *slot(kSetters[i]);
            *slot(kSetters[i]) = kWrappers[i];
        }
        if (earlyVerifyFromEnv())
        {
            constexpr PS2Runtime::RecompiledFunction kAdxt[4] = {adxtLevelCall<0>, adxtLevelCall<1>, adxtLevelCall<2>,
                                                                adxtLevelCall<3>};
            for (int i = 0; i < 4; ++i)
                if (PS2Runtime::RecompiledFunction *entry = slot(kAdxtLevelCalls[i]))
                {
                    g_adxtOriginal[i] = *entry;
                    *entry = kAdxt[i];
                }
        }
        std::cerr << "[cri-audio] early start: waits for the voice's level writes (PS2RNA setters wrapped)" << std::endl;
    }

    void pullMix(int16_t *stereo, size_t frames)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        pullMixLocked(stereo, frames);
    }

    void pullMixLocked(int16_t *stereo, size_t frames)
    {
        std::vector<int16_t> pass;
        while (g_mixed.size() < frames * 2u)
        {
            pass.clear();
            mixPass(pass, false);
            g_mixed.insert(g_mixed.end(), pass.begin(), pass.end());
            if (++g_passes - g_reportedPasses >= 48000u * 60u / cri::kPassSamples)
            {
                // Once a minute of output: how often a playing voice channel had no pass of data (a gap in it).
                std::cerr << "[cri-audio] " << g_passes - g_reportedPasses << " passes, " << g_starved - g_reportedStarved
                          << " playing voice channels short of a pass";
                if (adxHdFromEnv())
                    std::cerr << ", " << g_hdOutputs - g_reportedHdOutputs << " hd sinc outputs";
                if (earlyMsFromEnv() != 0)
                {
                    std::cerr << ", " << g_earlyStarts - g_reportedEarlyStarts << " early starts, " << g_earlyHolds
                              << " holds at the cap, " << g_earlyLevelWaits << " voices waited for their level";
                    g_reportedEarlyStarts = g_earlyStarts;
                }
                std::cerr << std::endl;
                g_reportedHdOutputs = g_hdOutputs;
                g_reportedPasses = g_passes;
                g_reportedStarved = g_starved;
            }
        }
        std::copy(g_mixed.begin(), g_mixed.begin() + static_cast<std::ptrdiff_t>(frames * 2u), stereo);
        g_mixed.erase(g_mixed.begin(), g_mixed.begin() + static_cast<std::ptrdiff_t>(frames * 2u));
    }

    void startInterimOutput()
    {
        g_interim = true;
        std::lock_guard<std::mutex> lock(g_dumpMutex);
        if (const char *path = std::getenv("TOA_CRI_AUDIO_DUMP"); path && *path)
        {
            g_dump.open(path, std::ios::binary | std::ios::trunc);
            if (g_dump)
            {
                writeDumpHeader();
                g_dump.seekp(44);
                std::cerr << "[cri-audio] writing the mix to " << path << std::endl;
            }
            else
                std::cerr << "[cri-audio] cannot write " << path << std::endl;
        }
    }
}
