#include "player.h"

#include "adx.h"
#include "sfd.h"
#include "video.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <fstream>

namespace toa::fmv
{
    namespace
    {
        constexpr size_t kFrameSlots = 4u;
        constexpr size_t kReadChunk = 256u * 1024u;
        // Elementary stream between the demultiplexer and the decoder. In these files the audio leads the video by
        // at most ~1.2 s and the PCM ring holds 1 s, so the queue stays near 1-2 MB; the limit only bounds a broken
        // stream.
        constexpr size_t kVideoQueueLimit = 16u << 20u;
        constexpr uint32_t kPcmSeconds = 1u;
        constexpr int64_t kPauseNs = 200'000'000;      // no poll for this long: the game is paused
        constexpr int64_t kAudioStallNs = 500'000'000; // PCM waits but the device takes none: stop following it
        constexpr double kMaxClockStep = 0.2;          // the clock advances at most this much per poll (s): kPauseNs
        // The clock follows the audio through a gentle pull rather than taking its position as it is: a device may take
        // several periods at once (PipeWire on the build host: 2-4), so that position jumps by 20-80 ms and frames would
        // be dropped. Per poll the clock moves by the steady time plus kAudioPull of its distance to the audio
        // (time constant ~0.3 s at 60 polls/s); further than kAudioSnap ahead of the audio it waits for it, further
        // behind it jumps to it.
        constexpr double kAudioPull = 0.05;
        constexpr double kAudioPullFar = 0.25; // more than kAudioFar away (after a stall of the game's loop): sooner
        constexpr double kAudioFar = 0.05;
        constexpr double kAudioSnap = 0.2;
        constexpr double kDueTolerance = 0.002;
        constexpr uint64_t kNoAudioBytes = 2u << 20u; // no audio packet in the first 2 MB: a movie without audio

        int64_t steadyNs()
        {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                .count();
        }
    }

    Player::Player(Config config) : m_config(std::move(config))
    {
        if (!m_config.now)
            m_config.now = steadyNs;
        m_slots.resize(kFrameSlots);
        for (size_t i = 0; i < kFrameSlots; ++i)
            m_free.push_back(i);
        if (m_config.audioRate != 0u)
            m_pcm.resize(size_t(m_config.audioRate) * kPcmSeconds * 2u);
        else
            m_audioDropped = true; // no device: the audio is not decoded
        m_lastPollNs = now();
        m_audioProgressNs = m_lastPollNs;
        try
        {
            m_demuxThread = std::thread(&Player::demuxMain, this);
            m_videoThread = std::thread(&Player::videoMain, this);
        }
        catch (const std::exception &e)
        {
            m_stop = true;
            {
                std::lock_guard<std::mutex> lock(m_videoMutex);
            }
            m_videoCv.notify_all();
            {
                std::lock_guard<std::mutex> lock(m_pcmMutex);
            }
            m_pcmCv.notify_all();
            if (m_demuxThread.joinable())
                m_demuxThread.join();
            fail(std::string("cannot start the player's threads: ") + e.what());
        }
    }

    Player::~Player()
    {
        m_stop = true;
        // Taking each mutex after setting the flag: a thread that tested its condition before is waiting by now.
        {
            std::lock_guard<std::mutex> lock(m_videoMutex);
        }
        m_videoCv.notify_all();
        {
            std::lock_guard<std::mutex> lock(m_frameMutex);
        }
        m_frameCv.notify_all();
        {
            std::lock_guard<std::mutex> lock(m_pcmMutex);
        }
        m_pcmCv.notify_all();
        if (m_demuxThread.joinable())
            m_demuxThread.join();
        if (m_videoThread.joinable())
            m_videoThread.join();
    }

    int64_t Player::now() const { return m_config.now(); }

    void Player::fail(const std::string &message)
    {
        {
            std::lock_guard<std::mutex> lock(m_errorMutex);
            if (m_error.empty())
                m_error = message;
        }
        m_failed = true;
    }

    std::string Player::error() const
    {
        std::lock_guard<std::mutex> lock(m_errorMutex);
        return m_error;
    }

    bool Player::syncReady() const
    {
        // The first frame waits for the first audio packet (or the news that there is none): its time stamp and the
        // video's set the offset between the two streams.
        return m_audioHeaderSeen || m_audioEnded;
    }

    double Player::poll()
    {
        const int64_t t = now();
        const int64_t gap = t - m_lastPollNs.exchange(t);
        const bool resumed = gap > kPauseNs;
        if (m_firstTaken && gap > 50'000'000) // the game's loop stalled (two display frames or more)
        {
            ++m_stalls;
            m_longestStall = std::max(m_longestStall, double(gap) * 1e-9);
        }
        bool audioDrained = false;
        size_t pcmWaiting = 0;
        {
            std::lock_guard<std::mutex> lock(m_pcmMutex);
            pcmWaiting = m_pcmCount;
            audioDrained = m_audioEnded && m_pcmCount == 0u;
        }
        const uint64_t played = m_audioPlayed.load();
        if (!m_audioDropped && !audioDrained)
        {
            if (played != m_audioProgressFrames || resumed)
            {
                m_audioProgressFrames = played;
                m_audioProgressNs = t;
            }
            else if (pcmWaiting > 0u && t - m_audioProgressNs > kAudioStallNs)
            {
                // The device takes nothing although PCM waits (no device after all, a stalled driver): from here on
                // the clock runs on its own and the audio is dropped, rather than the movie stopping.
                m_audioDropped = true;
                {
                    std::lock_guard<std::mutex> lock(m_pcmMutex);
                }
                m_pcmCv.notify_all();
            }
        }
        // The steady time since the last poll; none across a pause, which held the audio too.
        const double step = resumed ? 0.0 : std::min(double(std::max<int64_t>(0, gap)) * 1e-9, kMaxClockStep);
        if (!m_audioDropped && !audioDrained)
        {
            if (played == 0u)
                return m_clock; // the sound has not started: the picture waits for it
            // What is being heard: the frames the device took before its last pull, plus the time since that pull (at
            // most the pull's frames, which it plays from then on), less the frames it held ahead of them.
            const double rate = m_config.audioRate;
            const uint32_t pull = m_audioChunk.load();
            const int64_t since = std::max<int64_t>(0, t - m_audioCallbackNs.load());
            const double frames = double(played) - double(pull) + std::min<double>(pull, double(since) * 1e-9 * rate) -
                                  double(m_config.audioLatency);
            const double audio = frames / rate;
            const double error = audio - (m_clock + step);
            if (error > kAudioSnap)
            {
                m_clock = audio;
                ++m_snaps;
            }
            else if (error >= -kAudioSnap)
            {
                const double pull = std::abs(error) > kAudioFar ? kAudioPullFar : kAudioPull;
                m_clock = std::max(m_clock, m_clock + step + error * pull);
                if (m_firstTaken)
                    m_maxPullError = std::max(m_maxPullError, std::abs(error));
            }
            else
            {
                ++m_holds; // the audio is far behind (an underrun, a slow disc): the picture holds until it catches up
            }
        }
        else
        {
            m_clock += step;
        }
        return m_clock;
    }

    bool Player::takeFrame(uint8_t *out, size_t capacity, Frame &frame)
    {
        const double clock = poll();
        if (m_failed || !syncReady())
            return false;
        if (!m_firstTaken)
        {
            m_offset = m_videoPtsSeen && m_audioPtsSeen
                           ? (double(m_videoPts.load()) - double(m_audioPts.load())) / 90000.0
                           : 0.0;
        }
        const double offset = m_offset;
        std::unique_lock<std::mutex> lock(m_frameMutex);
        size_t pick = m_ready.size();
        for (size_t i = 0; i < m_ready.size(); ++i)
        {
            if (offset + m_slots[m_ready[i]].videoTime > clock + kDueTolerance)
                break;
            pick = i;
        }
        if (pick == m_ready.size())
            return false;
        for (size_t i = 0; i < pick; ++i)
        {
            m_free.push_back(m_ready.front());
            m_ready.pop_front();
            ++m_dropped;
        }
        const size_t index = m_ready.front();
        m_ready.pop_front();
        const Slot &slot = m_slots[index];
        const size_t bytes = size_t(slot.width) * slot.height * 4u;
        const bool fits = bytes <= capacity && slot.pixels.size() >= bytes;
        if (fits)
        {
            std::memcpy(out, slot.pixels.data(), bytes);
            frame.index = slot.index;
            frame.width = slot.width;
            frame.height = slot.height;
        }
        const double late = clock - (offset + slot.videoTime);
        m_free.push_back(index);
        lock.unlock();
        m_frameCv.notify_all();
        if (!fits)
        {
            fail("a frame does not fit the game's frame buffer");
            return false;
        }
        if (!m_firstTaken)
        {
            m_firstTaken = true;
            m_firstFrameClock = clock;
        }
        ++m_shown;
        m_maxLate = std::max(m_maxLate, late);
        m_sumLate += late;
        return true;
    }

    Player::Status Player::status()
    {
        const double clock = poll();
        if (m_failed)
            return Status::Error;
        bool readyEmpty = false;
        uint32_t decoded = 0;
        double lastFrameEnd = 0.0;
        {
            std::lock_guard<std::mutex> lock(m_frameMutex);
            readyEmpty = m_ready.empty();
            decoded = m_decoded;
            lastFrameEnd = m_lastFrameEnd;
        }
        if (m_videoEnded && decoded == 0u)
        {
            fail("the movie has no pictures");
            return Status::Error;
        }
        if (!m_firstTaken)
            return Status::Preparing;
        const double offset = m_offset;
        bool audioDone = m_audioDropped;
        if (!audioDone)
        {
            std::lock_guard<std::mutex> lock(m_pcmMutex);
            audioDone = m_audioEnded && m_pcmCount == 0u;
        }
        if (m_videoEnded && readyEmpty && clock >= offset + lastFrameEnd && audioDone)
            return Status::Ended;
        return Status::Playing;
    }

    uint32_t Player::totalFrames()
    {
        poll();
        if (const uint32_t header = m_headerFrames.load())
            return header;
        std::lock_guard<std::mutex> lock(m_frameMutex);
        return m_decoded;
    }

    void Player::readAudio(int16_t *out, uint32_t frames)
    {
        const int64_t t = now();
        const bool paused = t - m_lastPollNs.load() > kPauseNs;
        uint32_t taken = 0;
        bool ended = false;
        if (!paused && !m_audioDropped)
        {
            std::lock_guard<std::mutex> lock(m_pcmMutex);
            const size_t capacity = m_pcm.size() / 2u;
            taken = static_cast<uint32_t>(std::min<size_t>(frames, m_pcmCount));
            for (uint32_t done = 0; done < taken;)
            {
                const uint32_t run = static_cast<uint32_t>(std::min<size_t>(taken - done, capacity - m_pcmHead));
                std::memcpy(out + size_t(done) * 2u, m_pcm.data() + m_pcmHead * 2u, size_t(run) * 4u);
                m_pcmHead = (m_pcmHead + run) % capacity;
                done += run;
            }
            m_pcmCount -= taken;
            ended = m_audioEnded;
        }
        if (taken < frames)
        {
            std::memset(out + size_t(taken) * 2u, 0, size_t(frames - taken) * 4u);
            if (!paused && !m_audioDropped && !ended && m_audioPlayed.load() > 0u)
                ++m_underruns;
        }
        if (taken > 0u)
        {
            m_audioPlayed += taken;
            m_pcmCv.notify_all();
        }
        // Calls within 2 ms are one pull (a device that takes several periods at once).
        const bool sameBurst = t - m_audioCallbackNs.load() < 2'000'000 && m_audioChunk.load() > 0u;
        m_audioChunk = sameBurst ? m_audioChunk.load() + taken : taken;
        m_audioCallbackNs = t;
    }

    bool Player::pushPcm(const int16_t *samples, size_t count)
    {
        const size_t frames = count / 2u;
        const size_t capacity = m_pcm.size() / 2u;
        std::unique_lock<std::mutex> lock(m_pcmMutex);
        for (size_t done = 0; done < frames;)
        {
            m_pcmCv.wait(lock, [&] { return m_stop || m_audioDropped || m_pcmCount < capacity; });
            if (m_stop)
                return false;
            if (m_audioDropped)
                return true;
            const size_t tail = (m_pcmHead + m_pcmCount) % capacity;
            const size_t run = std::min({frames - done, capacity - m_pcmCount, capacity - tail});
            std::memcpy(m_pcm.data() + tail * 2u, samples + done * 2u, run * 4u);
            m_pcmCount += run;
            done += run;
        }
        return true;
    }

    void Player::demuxMain()
    {
        try
        {
            std::ifstream in(m_config.image, std::ios::binary);
            if (!in)
            {
                fail("cannot open " + std::string(reinterpret_cast<const char *>(m_config.image.u8string().c_str())));
            }
            else
            {
                in.seekg(static_cast<std::streamoff>(m_config.file.offset));
                SfdDemuxer demux;
                AdxDecoder adx;
                std::vector<uint8_t> chunk(kReadChunk);
                std::vector<int16_t> pcm;
                uint64_t remaining = m_config.file.size;
                uint64_t done = 0;
                bool end = false;
                while (!m_stop && !end && !m_failed)
                {
                    const size_t size = static_cast<size_t>(std::min<uint64_t>(kReadChunk, remaining));
                    if (size == 0u)
                        break;
                    if (!in.read(reinterpret_cast<char *>(chunk.data()), static_cast<std::streamsize>(size)))
                    {
                        fail("cannot read " + m_config.name + " from the disc image");
                        break;
                    }
                    remaining -= size;
                    done += size;
                    demux.append(chunk.data(), size);
                    SfdPacket packet;
                    while (!m_stop)
                    {
                        const SfdDemuxer::Result result = demux.next(packet);
                        if (result == SfdDemuxer::Result::NeedData)
                            break;
                        if (result == SfdDemuxer::Result::End)
                        {
                            end = true;
                            break;
                        }
                        if (packet.stream == kHeaderStream)
                        {
                            if (m_headerFrames == 0u)
                                m_headerFrames = sofdecTotalFrames(packet.data, packet.size);
                        }
                        else if (packet.stream == kVideoStream)
                        {
                            if (packet.hasPts && !m_videoPtsSeen)
                            {
                                m_videoPts = packet.pts;
                                m_videoPtsSeen = true;
                            }
                            std::unique_lock<std::mutex> lock(m_videoMutex);
                            m_videoCv.wait(lock, [&] { return m_stop || m_videoQueued < kVideoQueueLimit; });
                            if (m_stop)
                                break;
                            m_videoQueue.emplace_back(packet.data, packet.data + packet.size);
                            m_videoQueued += packet.size;
                            lock.unlock();
                            m_videoCv.notify_all();
                        }
                        else if (packet.stream == kAudioStream)
                        {
                            if (packet.hasPts && !m_audioPtsSeen)
                            {
                                m_audioPts = packet.pts;
                                m_audioPtsSeen = true;
                            }
                            m_audioHeaderSeen = true;
                            if (m_audioDropped || m_audioEnded)
                                continue;
                            pcm.clear();
                            const AdxDecoder::State state = adx.feed(packet.data, packet.size, pcm);
                            if (adx.rate() != 0u && m_adxRate == 0u)
                            {
                                m_adxRate = adx.rate();
                                if (adx.rate() != m_config.audioRate)
                                {
                                    m_audioDropped = true; // the device stream runs at another rate: no sound
                                    continue;
                                }
                            }
                            if (!pcm.empty() && !pushPcm(pcm.data(), pcm.size()))
                                break;
                            if (state == AdxDecoder::State::End || state == AdxDecoder::State::Error)
                                m_audioEnded = true;
                        }
                    }
                    if (!m_audioHeaderSeen && done >= kNoAudioBytes)
                        m_audioEnded = true;
                }
            }
        }
        catch (const std::exception &e)
        {
            fail(std::string("demultiplexer: ") + e.what());
        }
        {
            std::lock_guard<std::mutex> lock(m_pcmMutex);
            m_audioEnded = true;
        }
        {
            std::lock_guard<std::mutex> lock(m_videoMutex);
            m_demuxEnded = true;
        }
        m_videoCv.notify_all();
    }

    void Player::videoMain()
    {
        try
        {
            VideoDecoder decoder;
            // Runs inside libmpeg2's parse loop (C code): nothing may throw out of it.
            const auto deliver = [&](const VideoPicture &picture) -> bool
            {
                const size_t bytes = size_t(picture.width) * picture.height * 4u;
                if (bytes > m_config.frameCapacity)
                {
                    fail("the pictures (" + std::to_string(picture.width) + "x" + std::to_string(picture.height) +
                         ") do not fit the game's frame buffer");
                    return false;
                }
                size_t index = 0;
                {
                    std::unique_lock<std::mutex> lock(m_frameMutex);
                    m_frameCv.wait(lock, [&] { return m_stop || !m_free.empty(); });
                    if (m_stop)
                        return false;
                    index = m_free.back();
                    m_free.pop_back();
                }
                Slot &slot = m_slots[index]; // this thread's until it is in m_ready
                slot.pixels.resize(bytes);
                convertPicture(picture, slot.pixels.data());
                slot.width = picture.width;
                slot.height = picture.height;
                const double period = decoder.framePeriod() > 0.0 ? decoder.framePeriod() : 1.0 / 30.0;
                slot.duration = picture.fields * period / 2.0;
                {
                    std::lock_guard<std::mutex> lock(m_frameMutex);
                    slot.index = m_decoded++;
                    slot.videoTime = m_nextVideoTime;
                    m_nextVideoTime += slot.duration;
                    m_lastFrameEnd = m_nextVideoTime;
                    m_ready.push_back(index);
                }
                return !m_stop;
            };
            const VideoDecoder::PictureSink sink = [&](const VideoPicture &picture) -> bool
            {
                try
                {
                    return deliver(picture);
                }
                catch (const std::exception &e)
                {
                    fail(std::string("video: ") + e.what());
                    return false;
                }
            };
            for (;;)
            {
                std::vector<uint8_t> data;
                bool end = false;
                {
                    std::unique_lock<std::mutex> lock(m_videoMutex);
                    m_videoCv.wait(lock, [&] { return m_stop || !m_videoQueue.empty() || m_demuxEnded; });
                    if (m_stop)
                        break;
                    if (m_videoQueue.empty())
                    {
                        end = true;
                    }
                    else
                    {
                        data = std::move(m_videoQueue.front());
                        m_videoQueue.pop_front();
                        m_videoQueued -= data.size();
                    }
                }
                m_videoCv.notify_all();
                const bool ok = end ? decoder.finish(sink) : decoder.feed(data.data(), data.size(), sink);
                if (!ok)
                {
                    if (!m_stop)
                        fail(decoder.error().empty() ? "video decoding stopped" : "video: " + decoder.error());
                    break;
                }
                if (end)
                    break;
            }
        }
        catch (const std::exception &e)
        {
            fail(std::string("video: ") + e.what());
        }
        m_videoEnded = true;
    }

    size_t Player::readyFrames() const
    {
        std::lock_guard<std::mutex> lock(m_frameMutex);
        return m_ready.size();
    }

    std::string Player::summary() const
    {
        uint32_t decoded = 0;
        {
            std::lock_guard<std::mutex> lock(m_frameMutex);
            decoded = m_decoded;
        }
        const double offset = m_offset;
        char text[480];
        std::snprintf(text, sizeof(text),
                      "%u decoded (header %u), %u shown, %u dropped, late max %.1f ms mean %.1f ms, first frame at "
                      "%.1f ms, A/V offset %.1f ms, audio %s%s, %u underruns; clock: %u snaps, %u holds, pull error "
                      "max %.1f ms; game loop: %u stalls over 50 ms, longest %.0f ms",
                      decoded, m_headerFrames.load(), m_shown, m_dropped, m_maxLate * 1e3,
                      m_shown ? m_sumLate / m_shown * 1e3 : 0.0, m_firstFrameClock * 1e3, offset * 1e3,
                      m_config.audioRate == 0u ? "off" : (m_audioDropped ? "dropped" : "on"),
                      m_adxRate != 0u && m_adxRate != m_config.audioRate ? " (other rate)" : "", m_underruns.load(),
                      m_snaps, m_holds, m_maxPullError * 1e3, m_stalls, m_longestStall * 1e3);
        return text;
    }
}
