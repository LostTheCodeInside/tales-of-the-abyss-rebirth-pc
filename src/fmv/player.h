#pragma once
// The native movie player: reads a movie from the disc image, demultiplexes it and decodes its ADX audio on one thread
// and its video on another, and hands the game the frame that is due by the audio clock (docs/findings/010).
//
// Clock: the polls' steady time, pulled toward the samples the audio device has taken (less its latency), so the
// picture follows the sound as Sofdec's follows ADXT's playback time, without the jumps of a device that takes several
// periods at once. Without an audio device, after the audio has ended or when the device stops taking samples, the
// steady time alone. Polls are the game's calls (frame, status, frame count); when they stop for more than 200 ms (a
// paused window, a debugger) the audio holds and the clock stops with it.
#include "disc.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace toa::fmv
{
    class Player
    {
    public:
        // mwPlyGetStat's values.
        enum class Status : uint32_t
        {
            Preparing = 1,
            Playing = 2,
            Ended = 3,
            Error = 4,
        };

        struct Config
        {
            std::filesystem::path image;
            DiscFile file;
            std::string name;            // for messages
            size_t frameCapacity = 0;    // bytes of the guest's frame buffer: width * height * 4 must fit
            uint32_t audioRate = 0;      // the audio device's rate (48000), 0: no device, the audio is skipped
            uint32_t audioLatency = 0;   // frames between the device taking samples and playing them
            std::function<int64_t()> now; // steady time in ns (tests drive it); empty: std::chrono::steady_clock
        };

        struct Frame
        {
            uint32_t index = 0; // in display order, from 0
            uint32_t width = 0;
            uint32_t height = 0;
        };

        explicit Player(Config config);
        ~Player(); // stops and joins the threads
        Player(const Player &) = delete;
        Player &operator=(const Player &) = delete;

        // The game thread. takeFrame copies the newest frame that is due into `out` (the game's layout,
        // width * height * 4 bytes), dropping older ones as Sofdec skips late frames; false when none is due.
        bool takeFrame(uint8_t *out, size_t capacity, Frame &frame);
        Status status();
        uint32_t totalFrames(); // the Sofdec header's count, else the frames decoded so far
        std::string error() const;
        std::string summary() const; // one line of statistics for the log
        size_t readyFrames() const;  // decoded and waiting (tests)
        bool videoEnded() const { return m_videoEnded; }

        // The audio device's thread: the next `frames` stereo frames. Silence (not counted for the clock) while there
        // is no PCM or the game has stopped polling.
        void readAudio(int16_t *out, uint32_t frames);

    private:
        struct Slot
        {
            std::vector<uint8_t> pixels;
            uint32_t index = 0;
            uint32_t width = 0;
            uint32_t height = 0;
            double videoTime = 0.0; // seconds from the first picture
            double duration = 0.0;
        };

        int64_t now() const;
        double poll(); // updates and returns the clock (seconds from the start of the audio)
        bool syncReady() const;
        void fail(const std::string &message);
        void demuxMain();
        void videoMain();
        bool pushPcm(const int16_t *samples, size_t count);

        Config m_config;
        std::atomic<bool> m_stop{false};
        std::atomic<bool> m_failed{false};
        mutable std::mutex m_errorMutex;
        std::string m_error;

        // Demultiplexer thread -> video thread: the elementary stream.
        std::mutex m_videoMutex;
        std::condition_variable m_videoCv;
        std::deque<std::vector<uint8_t>> m_videoQueue;
        size_t m_videoQueued = 0;
        bool m_demuxEnded = false;

        // Video thread -> game thread: converted frames in display order.
        mutable std::mutex m_frameMutex;
        std::condition_variable m_frameCv;
        std::vector<Slot> m_slots;
        std::deque<size_t> m_ready;
        std::vector<size_t> m_free;
        uint32_t m_decoded = 0;
        double m_nextVideoTime = 0.0;
        double m_lastFrameEnd = 0.0; // video time of the end of the last decoded frame
        std::atomic<bool> m_videoEnded{false};

        // Demultiplexer thread -> audio device: PCM ring (interleaved stereo).
        mutable std::mutex m_pcmMutex;
        std::condition_variable m_pcmCv;
        std::vector<int16_t> m_pcm;
        size_t m_pcmHead = 0;  // in frames
        size_t m_pcmCount = 0; // in frames
        std::atomic<bool> m_audioEnded{false};   // no more PCM will come (end of the stream, no audio, error)
        std::atomic<bool> m_audioDropped{false}; // the clock no longer follows the device (see poll)
        std::atomic<uint64_t> m_audioPlayed{0};  // frames the device took
        std::atomic<int64_t> m_audioCallbackNs{0};
        std::atomic<uint32_t> m_audioChunk{0};   // frames the last pull took (callbacks within 2 ms are one pull)
        std::atomic<uint32_t> m_underruns{0};

        // Stream facts from the demultiplexer.
        std::atomic<uint32_t> m_headerFrames{0};
        std::atomic<bool> m_audioHeaderSeen{false};
        std::atomic<bool> m_audioPtsSeen{false};
        std::atomic<bool> m_videoPtsSeen{false};
        std::atomic<uint64_t> m_audioPts{0};
        std::atomic<uint64_t> m_videoPts{0};
        std::atomic<uint32_t> m_adxRate{0};

        // Game thread.
        std::atomic<int64_t> m_lastPollNs{0};
        int64_t m_audioProgressNs = 0;
        uint64_t m_audioProgressFrames = 0;
        double m_clock = 0.0;
        double m_offset = 0.0; // video time stamp less audio time stamp (s), fixed at the first frame
        bool m_firstTaken = false;
        uint32_t m_shown = 0;
        uint32_t m_dropped = 0;
        double m_maxLate = 0.0;
        double m_sumLate = 0.0;
        double m_firstFrameClock = -1.0;
        uint32_t m_snaps = 0;  // the clock jumped to the audio (more than 0.2 s behind it)
        uint32_t m_holds = 0;  // polls the picture waited for the audio (more than 0.2 s ahead of it)
        double m_maxPullError = 0.0;
        uint32_t m_stalls = 0; // polls more than 50 ms after the previous one
        double m_longestStall = 0.0;

        std::thread m_demuxThread;
        std::thread m_videoThread;
    };
}
