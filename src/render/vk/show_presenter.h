// nft-warp-1 show thread (PS2X_FRAME_RATE_WARP_SHOWTHREAD=1, default off): the hand-off between the GS thread and the
// presenter thread, with no Vulkan in it (hooks), so it can be stressed under TSan on its own.
//
// What the presenter thread owns: the swapchain's acquire and present calls (vkAcquireNextImageKHR and vkQueuePresentKHR need
// external sync on the swapchain) and the pacing of the shows to their target times. The GS thread keeps all recording and
// submitting (no shared recording state). Images are acquired AHEAD by the presenter into a ready list; the GS thread takes one
// per show (takeReady / tryTakeReady) and posts a job after it submitted the show's commands (post). An acquired image cannot
// be given back, so every taken image is presented (late jobs present at once) and nothing is dropped after the take: the GS
// thread drops an in-between BEFORE the take (tryTakeReady fails: it skips the show).
//
// stop() presents the jobs still posted, joins, and returns the acquired images nobody took (the device keeps their
// semaphores aside: they were signalled and never waited). Everything the worker touches is behind mu_ or atomic.
#pragma once

#include "runtime/gs/present_stats.h" // fps-cap-1214: present interval lines (log only)
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <string>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace toa::render
{
    struct ShowImage
    {
        uint32_t index = 0; // swapchain image
        uint32_t sem = 0;   // the acquire semaphore's id in the device's pool
    };

    struct ShowJob
    {
        ShowImage image;
        double targetMs = -1.0; // present no earlier than this (the hooks' nowMs clock)
        bool paced = false;     // a warp show: also at least minGap after the previous present
        double gapMs = -1.0;    // fps-cap-1214 D1: paced, also at least this after the previous show's time (< 0: minGap only)
        bool endGrid = false;   // fps-cap-1214 N1b: the spacing also from the previous present call's end (less the usual call time)
        bool panel = false;     // play-hang-1221: its picture holds the in-game panel (counted once presented)
        double postMs = 0.0;    // when the GS thread posted it (stamped by post(); for the stamp file)
    };

    enum class ShowPresentResult
    {
        Ok,
        Suboptimal,
        OutOfDate,
        Failed
    };

    enum class ShowAcquireResult
    {
        Ok,
        Later,     // none free yet, a timeout, no semaphore: try again soon
        OutOfDate, // the swapchain must be made again: the worker stops acquiring until stop()
        Failed
    };

    struct ShowThreadStats
    {
        std::atomic<uint64_t> callEnds{0}; // boss-delay-1217: present calls ended, counted before the wake (the GS thread's timeout rule reads it)
        std::atomic<uint64_t> presents{0}, wallMicros{0}, cpuMicros{0}, maxWallMicros{0}, paceMicros{0}, lateMicros{0}, gridHeld{0}, endHeld{0};
        std::atomic<uint64_t> acquires{0}, acquireLater{0}, outOfDate{0}, suboptimal{0}, failures{0};
        std::atomic<uint64_t> readyWaits{0}, readyWaitMicros{0}, posted{0}, depthMax{0};
        std::atomic<uint64_t> roomWaits{0}, roomWaitMicros{0}, roomTimeouts{0}, roomSkips{0}, realMax{0}, betweenSkips{0}; // boss-delay-1217: waitRoom, betweenRoom
    };

    class ShowPresenter
    {
    public:
        struct Hooks
        {
            std::function<ShowAcquireResult(ShowImage &, uint64_t timeoutNs)> acquire;               // worker thread (timeoutNs 0: do not wait)
            std::function<ShowPresentResult(const ShowJob &, double &, double &)> present;       // worker thread: wall ms, cpu ms
            std::function<double()> nowMs;                                                        // any thread: the clock of targetMs
            std::function<void(double)> sleepFor;                                                 // worker thread: about this many ms
            // Optional, worker thread: after each present that showed (Ok / Suboptimal), the ms since the previous one that showed
            // (pace144-1212: the texture network's frame budget is fed from here while this thread runs).
            std::function<void(double)> shown;
            // Optional, worker thread: after each present that showed (fps-cap-1214 D3: the FPS counter).
            std::function<void()> counted;
            // Optional, worker thread: the display's refresh period in ms (0 = unknown), for the present interval lines (fps-cap-1214).
            std::function<double()> refreshMs;
        };

        ShowPresenter() = default;
        ShowPresenter(const ShowPresenter &) = delete;
        ShowPresenter &operator=(const ShowPresenter &) = delete;
        ~ShowPresenter() { stop(); }

        bool start(Hooks hooks, uint32_t depth, double minGapMs)
        {
            std::lock_guard<std::mutex> lk(m_mu);
            if (m_running || !hooks.acquire || !hooks.present || !hooks.nowMs)
                return false;
            m_hooks = std::move(hooks);
            if (!m_hooks.sleepFor)
                m_hooks.sleepFor = [](double ms) { std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(ms)); };
            m_depth = std::max<uint32_t>(1u, depth);
            m_minGap = minGapMs;
            m_stop = false;
            m_stopping.store(false);
            m_blocked = false;
            m_laterUntil = std::chrono::steady_clock::time_point{};
            m_lastEnd = -1.0e18;
            m_gridAt = -1.0;
            m_startedGrid = -1.0;
            m_callStart = -1.0;
            m_callWall = -1.0;
            m_waiting = false;
            m_lastShownEnd = -1.0;
            m_dirty.store(false);
            m_failed.store(false);
            m_subopt.store(false);
            m_running = true;
            m_thread = std::thread([this] { run(); });
            return true;
        }

        // Presents what is posted, joins, returns the acquired images that were never taken.
        std::vector<ShowImage> stop()
        {
            std::vector<ShowImage> left;
            {
                std::lock_guard<std::mutex> lk(m_mu);
                if (!m_running)
                    return left;
                m_stop = true;
                m_stopping.store(true);
            }
            m_work.notify_all();
            m_ready.notify_all();
            if (m_thread.joinable())
                m_thread.join();
            {
                std::lock_guard<std::mutex> lk(m_logMu);
                flushLogLocked();
            }
            {
                std::lock_guard<std::mutex> lk(m_mu);
                left.assign(m_readyList.begin(), m_readyList.end());
                m_readyList.clear();
                m_jobs.clear();
                m_running = false;
            }
            return left;
        }

        bool running() const
        {
            std::lock_guard<std::mutex> lk(m_mu);
            return m_running;
        }

        // The GS thread, never blocks: an image acquired ahead, or none (the caller skips an in-between show).
        bool tryTakeReady(ShowImage &out)
        {
            {
                std::lock_guard<std::mutex> lk(m_mu);
                if (!m_running || m_readyList.empty())
                    return false;
                out = m_readyList.front();
                m_readyList.pop_front();
            }
            m_work.notify_one();
            return true;
        }

        // The GS thread, waits up to timeoutMs for an image (counted as a wait: the arm's "GS lock wait").
        bool takeReady(ShowImage &out, double timeoutMs)
        {
            std::unique_lock<std::mutex> lk(m_mu);
            if (!m_running)
                return false;
            if (m_readyList.empty())
            {
                const auto from = std::chrono::steady_clock::now();
                m_ready.wait_for(lk, std::chrono::duration<double, std::milli>(timeoutMs),
                                 [&] { return !m_readyList.empty() || !m_running || m_stop || m_blocked; });
                stats.readyWaits.fetch_add(1, std::memory_order_relaxed);
                stats.readyWaitMicros.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                                    std::chrono::steady_clock::now() - from).count()),
                                                std::memory_order_relaxed);
            }
            if (m_readyList.empty())
                return false;
            out = m_readyList.front();
            m_readyList.pop_front();
            lk.unlock();
            m_work.notify_one();
            return true;
        }

        // boss-delay-1217, the GS thread, before it takes an image for a real picture: waits up to timeoutMs while `cap` shows (real pictures and
        // in-betweens) are posted and
        // not yet presented (the one in the present call counts). Without it the queue in front of the display fills to the images acquired ahead
        // after a stall and stays there: every picture then waits that long (about 7 refreshes, 116 ms at 60). Holding the GS thread back instead
        // of leaving pictures out keeps every drawn picture; at the timeout it goes on (no lock-up). cap 0: no wait.
        // Returns false when the show is to be skipped: still no room after the timeout and the queue already one over the cap (a display that
        // takes no picture for that long). With betweenRoom() for in-betweens the queue is never more than cap + 1 shows, and the GS thread
        // never waits longer than
        // timeoutMs per show. Timeouts and skips are counted (stats) and stamped (kind T: went on over the cap, kind K: skipped).
        bool waitRoom(uint32_t cap, double timeoutMs)
        {
            if (cap == 0u)
                return true;
            const double now0 = m_hooks.nowMs ? m_hooks.nowMs() : 0.0;
            bool go = true;
            char kind = 0;
            {
                std::unique_lock<std::mutex> lk(m_mu);
                auto room = [&] { return !m_running || m_stop || m_blocked || queued() < cap; };
                if (room())
                    return true;
                const auto from = std::chrono::steady_clock::now();
                if (!m_ready.wait_for(lk, std::chrono::duration<double, std::milli>(timeoutMs), room))
                {
                    stats.roomTimeouts.fetch_add(1, std::memory_order_relaxed);
                    go = queued() < cap + 1u;
                    kind = go ? 'T' : 'K';
                    if (!go)
                        stats.roomSkips.fetch_add(1, std::memory_order_relaxed);
                }
                stats.roomWaits.fetch_add(1, std::memory_order_relaxed);
                stats.roomWaitMicros.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - from).count()),
                                               std::memory_order_relaxed);
            }
            if (kind)
                noteSkip(m_hooks.nowMs ? m_hooks.nowMs() : 0.0, now0, kind);
            return go;
        }

        // pace-b-1220: no extra hold on a blocking display. Check the current call too, excluding the presenter's own pacing.
        bool canPaceBetween(double nowMs, double spacingMs) const
        {
            std::unique_lock<std::mutex> lk(m_mu, std::try_to_lock);
            return lk.owns_lock() && m_running && !m_stop && !m_blocked && m_callWall >= 0.0 && m_callWall < spacingMs &&
                   (m_callStart < 0.0 || nowMs - m_callStart < spacingMs);
        }

        // guard2-1222, the GS thread: ms the presenter has held shows back for their time so far (its own pacing: no present or acquire call),
        // the hold in progress included. The difference over a wait of the GS thread = the part of it that no display or GPU caused.
        double pacedMs() const
        {
            std::lock_guard<std::mutex> lk(m_mu);
            return m_paced + (m_paceFrom >= 0.0 ? std::max(0.0, m_hooks.nowMs() - m_paceFrom) : 0.0);
        }

        // boss-delay-1217, the GS thread, before an in-between (which never waits for room): false = skip it, cap + 1 shows already wait.
        bool betweenRoom(uint32_t cap)
        {
            if (cap == 0u)
                return true;
            {
                std::lock_guard<std::mutex> lk(m_mu);
                if (queued() < cap + 1u)
                    return true;
            }
            stats.betweenSkips.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        // The GS thread, after it submitted the show's commands for `job.image`.
        void post(const ShowJob &jobIn)
        {
            ShowJob job = jobIn;
            job.postMs = m_hooks.nowMs ? m_hooks.nowMs() : 0.0;
            size_t depth;
            uint32_t waiting = 0;
            {
                std::lock_guard<std::mutex> lk(m_mu);
                m_jobs.push_back(job);
                depth = m_jobs.size();
                waiting = queued();
            }
            {
                uint64_t top = stats.realMax.load(std::memory_order_relaxed);
                while (waiting > top && !stats.realMax.compare_exchange_weak(top, waiting, std::memory_order_relaxed))
                {
                }
                noteSkip(job.postMs, static_cast<double>(waiting), 'Q'); // stamp: shows waiting with this one
            }
            stats.posted.fetch_add(1, std::memory_order_relaxed);
            uint64_t seen = stats.depthMax.load(std::memory_order_relaxed);
            while (depth > seen && !stats.depthMax.compare_exchange_weak(seen, depth, std::memory_order_relaxed))
            {
            }
            m_work.notify_one();
        }

        size_t pending() const
        {
            std::lock_guard<std::mutex> lk(m_mu);
            return m_jobs.size();
        }

        // fps-cap-1214 h (b), any thread: the earliest start of a show posted now: the last started show's time, then one spacing per
        // show not started yet (or its target when that is later). < 0: no paced show started before (nothing to queue behind).
        double predictStart(double gapMs) const
        {
            std::lock_guard<std::mutex> lk(m_mu);
            double at = m_startedGrid;
            if (m_waiting)
                at = std::max(m_waitingTarget, at >= 0.0 ? at + gapMs : at);
            for (const ShowJob &j : m_jobs)
                at = std::max(j.targetMs, at >= 0.0 ? at + gapMs : at);
            return at >= 0.0 ? at + gapMs : -1.0;
        }

        // fps-cap-1214 h (a): the end floor's dead band, in spacings (0: none). Call before start().
        void setEndBand(double spacings) { m_endBand = spacings; }

        // Worker-side conditions the GS thread acts on (stop, make the swapchain again, fall back).
        bool dirty() const { return m_dirty.load(); }
        bool failed() const { return m_failed.load(); }
        bool takeSuboptimal() { return m_subopt.exchange(false); }

        // F1 (PS2X_FRAME_RATE_WARP_SHOWREFILL=1, default off): may be switched at runtime.
        void setRefillFirst(bool on) { m_refillFirst.store(on, std::memory_order_relaxed); }
        bool refillFirst() const { return m_refillFirst.load(std::memory_order_relaxed); }

        // PS2X_WARP_SHOW_STAMPS=<path> (default off): one CSV row per present the presenter made (kind P: post, target, start,
        // end, wall and CPU ms of the call, queue depth at the take) and per in-between the GS thread skipped (kind S), all on
        // the hooks' nowMs clock. Rows are appended in blocks of 256 and at stop(), so a killed run keeps all but the last block.
        // Call before start().
        void setStampFile(const std::string &path)
        {
            std::lock_guard<std::mutex> lk(m_logMu);
            m_logPath = path;
            m_logOn.store(!path.empty());
        }

        // The GS thread: an in-between show it skipped (no image was ready), at `nowMs`, for target `targetMs`.
        // kind 'S': no image was ready; 'L': the late-show policy (F2) did not make the show. boss-delay-1217: 'Q' a show posted (second
        // column = shows waiting with it), 'T' waitRoom timed out and went on, 'K' timed out and skipped the show (second column = wait start),
        // 'B' an in-between skipped by betweenRoom().
        void noteSkip(double nowMs, double targetMs, char kind = 'S')
        {
            if (!m_logOn.load(std::memory_order_relaxed))
                return;
            char row[160];
            std::snprintf(row, sizeof(row), "%c,%.3f,%.3f,,,,,,\n", kind, nowMs, targetMs);
            logRow(row);
        }

        ShowThreadStats stats;

    private:
        void logRow(const char *row)
        {
            std::lock_guard<std::mutex> lk(m_logMu);
            if (m_logPath.empty())
                return;
            m_logBuf += row;
            if (++m_logRows % 256u == 0u)
                flushLogLocked();
        }

        void flushLogLocked()
        {
            if (m_logPath.empty() || m_logBuf.empty())
                return;
            std::FILE *f = std::fopen(m_logPath.c_str(), m_logHeader ? "ab" : "wb");
            if (!f)
            {
                m_logBuf.clear();
                return;
            }
            if (!m_logHeader)
            {
                std::fputs("kind,post_ms,target_ms,start_ms,end_ms,wall_ms,cpu_ms,paced,depth\n", f);
                m_logHeader = true;
            }
            std::fwrite(m_logBuf.data(), 1, m_logBuf.size(), f);
            std::fclose(f);
            m_logBuf.clear();
        }

        void run()
        {
            for (;;)
            {
                ShowJob job;
                bool have = false;
                {
                    std::unique_lock<std::mutex> lk(m_mu);
                    for (;;)
                    {
                        if (!m_jobs.empty())
                        {
                            job = m_jobs.front();
                            m_jobs.pop_front();
                            m_taken = true; // waitRoom: counted until its present call ends
                            m_waiting = true; // taken, not started yet (predictStart)
                            m_waitingTarget = job.targetMs;
                            have = true;
                            break;
                        }
                        if (m_stop)
                            return;
                        if (!m_blocked && m_readyList.size() < m_depth)
                        {
                            const auto now = std::chrono::steady_clock::now();
                            if (now >= m_laterUntil)
                                break;
                            m_work.wait_until(lk, m_laterUntil);
                            continue;
                        }
                        m_work.wait(lk);
                    }
                }
                if (have)
                {
                    // F1 (setRefillFirst): top the acquired-ahead list up BEFORE the present call, which can block for a refresh or for the GPU work of the
                    // flight queued before it; without this the list is only refilled after it and the next burst finds it empty (skips).
                    if (m_refillFirst.load(std::memory_order_relaxed))
                        refill(0, false);
                    presentOne(job);
                }
                refill();
            }
        }

        // timeoutNs: how long an acquire may wait for a free image (the refill before a present must not wait: the present is due).
        void refill(uint64_t timeoutNs = 20ull * 1000 * 1000, bool yieldToJobs = true)
        {
            for (;;)
            {
                {
                    std::lock_guard<std::mutex> lk(m_mu);
                    if (m_stop || m_blocked || m_readyList.size() >= m_depth || (yieldToJobs && !m_jobs.empty()))
                        return;
                }
                ShowImage image;
                const ShowAcquireResult r = m_hooks.acquire(image, timeoutNs);
                if (r == ShowAcquireResult::Ok)
                {
                    {
                        std::lock_guard<std::mutex> lk(m_mu);
                        m_readyList.push_back(image);
                    }
                    stats.acquires.fetch_add(1, std::memory_order_relaxed);
                    m_ready.notify_all();
                    continue;
                }
                std::lock_guard<std::mutex> lk(m_mu);
                if (r == ShowAcquireResult::Later)
                {
                    stats.acquireLater.fetch_add(1, std::memory_order_relaxed);
                    m_laterUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(2);
                }
                else
                {
                    if (r == ShowAcquireResult::OutOfDate)
                    {
                        stats.outOfDate.fetch_add(1, std::memory_order_relaxed);
                        m_dirty.store(true);
                    }
                    else
                    {
                        stats.failures.fetch_add(1, std::memory_order_relaxed);
                        m_failed.store(true);
                    }
                    m_blocked = true;
                    m_ready.notify_all();
                }
                return;
            }
        }

        void presentOne(const ShowJob &job)
        {
            double at = job.paced ? std::max(job.targetMs, m_lastEnd + m_minGap) : -1.0;
            // fps-cap-1214 D1: never earlier than one present spacing after the previous show's time (the time it was due, or when it
            // started if that was later), so a show posted after its slot does not go out a minimum gap after the last one (above the
            // frame rate: the mailbox swap chain drops one of two images inside one refresh). No catch-up: the wrapper drops late slots.
            if (job.paced && job.gapMs > 0.0 && m_gridAt >= 0.0)
            {
                const double floor = m_gridAt + job.gapMs;
                if (floor > at)
                {
                    at = floor;
                    stats.gridHeld.fetch_add(1, std::memory_order_relaxed);
                }
            }
            if (job.paced && job.endGrid && job.gapMs > 0.0 && m_lastEnd > 0.0)
            {
                // fps-cap-1214 N1b: a present call that blocked (the image's GPU work ran late) puts that image on screen at its end, not
                // at its start: the next one waits a spacing from that end (less the usual call time, so a steady call time keeps the
                // grid as it is). Without it two images land inside one refresh after a slow frame although their starts were spaced.
                // h (a): not for a difference inside the band (the call time's own jitter): that moved the grid later again and again.
                const double floor = m_lastEnd + job.gapMs - std::min(std::max(m_wallEma, 0.0), 0.5 * job.gapMs);
                if (floor > at + m_endBand * job.gapMs)
                {
                    at = floor;
                    stats.endHeld.fetch_add(1, std::memory_order_relaxed);
                }
            }
            if (at > 0.0)
            {
                const double t0 = m_hooks.nowMs();
                if (at > t0)
                {
                    std::lock_guard<std::mutex> lk(m_mu);
                    m_paceFrom = t0;
                }
                for (;;)
                {
                    const double left = at - m_hooks.nowMs();
                    if (left <= 0.0 || m_stopping.load())
                        break;
                    if (left > 1.5)
                        m_hooks.sleepFor(1.0);
                    else
                        std::this_thread::yield();
                }
                const double t1 = m_hooks.nowMs();
                stats.paceMicros.fetch_add(static_cast<uint64_t>(std::max(0.0, t1 - t0) * 1000.0), std::memory_order_relaxed);
                stats.lateMicros.fetch_add(static_cast<uint64_t>(std::max(0.0, t1 - at) * 1000.0), std::memory_order_relaxed);
            }
            double wall = 0.0, cpu = 0.0;
            const double startMs = m_hooks.nowMs();
            m_gridAt = job.paced && job.gapMs > 0.0 ? (startMs - at > 0.5 * job.gapMs ? startMs : at) : -1.0; // fps-cap-1214 D1: the next show's floor
            {
                std::lock_guard<std::mutex> lk(m_mu);
                m_startedGrid = m_gridAt;
                m_callStart = startMs;
                m_waiting = false;
                if (m_paceFrom >= 0.0) // guard2-1222
                    m_paced += std::max(0.0, startMs - m_paceFrom);
                m_paceFrom = -1.0;
            }
            const ShowPresentResult r = m_hooks.present(job, wall, cpu);
            m_lastEnd = m_hooks.nowMs();
            {
                std::lock_guard<std::mutex> lk(m_mu);
                m_taken = false;
                m_callStart = -1.0;
                m_callWall = wall;
                stats.callEnds.fetch_add(1, std::memory_order_relaxed);
                if (r == ShowPresentResult::OutOfDate)
                {
                    stats.outOfDate.fetch_add(1, std::memory_order_relaxed);
                    m_dirty.store(true);
                    m_blocked = true;
                }
                else if (r != ShowPresentResult::Ok && r != ShowPresentResult::Suboptimal)
                {
                    stats.failures.fetch_add(1, std::memory_order_relaxed);
                    m_failed.store(true);
                    m_blocked = true;
                }
            }
            m_ready.notify_all(); // waitRoom, takeReady (an error is published before the wake)
            if (job.endGrid) // N1b: the usual present call time (moving mean)
            {
                const double callMs = std::max(0.0, m_lastEnd - startMs);
                m_wallEma = m_wallEma < 0.0 ? callMs : 0.9 * m_wallEma + 0.1 * callMs;
            }
            if (m_logOn.load(std::memory_order_relaxed))
            {
                char row[200];
                std::snprintf(row, sizeof(row), "P,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%d,%u\n", job.postMs, job.targetMs, startMs, m_lastEnd, wall, cpu,
                              job.paced ? 1 : 0, static_cast<unsigned>(pending()));
                logRow(row);
            }
            const uint64_t wallUs = static_cast<uint64_t>(std::max(0.0, wall) * 1000.0);
            stats.presents.fetch_add(1, std::memory_order_relaxed);
            stats.wallMicros.fetch_add(wallUs, std::memory_order_relaxed);
            stats.cpuMicros.fetch_add(static_cast<uint64_t>(std::max(0.0, cpu) * 1000.0), std::memory_order_relaxed);
            uint64_t seen = stats.maxWallMicros.load(std::memory_order_relaxed);
            while (wallUs > seen && !stats.maxWallMicros.compare_exchange_weak(seen, wallUs, std::memory_order_relaxed))
            {
            }
            if ((r == ShowPresentResult::Ok || r == ShowPresentResult::Suboptimal) && m_hooks.counted)
                m_hooks.counted();
            if ((r == ShowPresentResult::Ok || r == ShowPresentResult::Suboptimal) && !m_stopping.load())
                m_pstats.add(m_lastEnd, m_lastEnd - job.postMs, m_hooks.refreshMs ? m_hooks.refreshMs() : 0.0);
            // Not while stop() presents the jobs still posted back to back (no pacing then: not real present spacing).
            if ((r == ShowPresentResult::Ok || r == ShowPresentResult::Suboptimal) && m_hooks.shown && !m_stopping.load())
            {
                if (m_lastShownEnd >= 0.0)
                    m_hooks.shown(m_lastEnd - m_lastShownEnd);
                m_lastShownEnd = m_lastEnd;
            }
            if (r == ShowPresentResult::Ok)
                return;
            if (r == ShowPresentResult::Suboptimal)
            {
                stats.suboptimal.fetch_add(1, std::memory_order_relaxed);
                m_subopt.store(true);
            }
        }

        // m_mu held: shows posted and not presented yet (waitRoom).
        uint32_t queued() const { return static_cast<uint32_t>(m_jobs.size()) + (m_taken ? 1u : 0u); }

        mutable std::mutex m_mu;
        bool m_taken = false; // m_mu: the job taken last has not finished its present call
        std::condition_variable m_work, m_ready;
        std::thread m_thread;
        Hooks m_hooks;
        std::deque<ShowJob> m_jobs;
        std::deque<ShowImage> m_readyList;
        bool m_waiting = false;        // m_mu: h (b), a job was taken and its show has not started
        double m_waitingTarget = -1.0; // m_mu: that job's target
        double m_startedGrid = -1.0;   // m_mu: m_gridAt of the last started show (< 0: none)
        double m_callStart = -1.0, m_callWall = -1.0; // pace-b-1220, m_mu: call in progress and last finished call (ms)
        double m_paced = 0.0, m_paceFrom = -1.0; // guard2-1222, m_mu: the holds so far (ms), the start of the one in progress (< 0: none)
        uint32_t m_depth = 1;
        double m_minGap = 0.0;
        ps2x::present_stats::Window m_pstats{"native show thread", "post to present"}; // worker only (fps-cap-1214)
        double m_endBand = 0.0;     // set before start()
        double m_gridAt = -1.0;     // worker only: fps-cap-1214 D1, the last gridded show's time (< 0: none)
        double m_wallEma = -1.0;    // worker only: fps-cap-1214 N1b, the present call time's moving mean (< 0: none yet)
        double m_lastEnd = -1.0e18; // worker only
        double m_lastShownEnd = -1.0; // worker only: the end of the last present that showed (< 0: none since start)
        bool m_stop = false, m_running = false, m_blocked = false;
        std::chrono::steady_clock::time_point m_laterUntil{};
        std::atomic<bool> m_stopping{false}, m_dirty{false}, m_failed{false}, m_subopt{false};
        std::mutex m_logMu;
        std::string m_logPath, m_logBuf;
        uint64_t m_logRows = 0;
        std::atomic<bool> m_logOn{false};
        std::atomic<bool> m_refillFirst{false};
        bool m_logHeader = false;
    };
} // namespace toa::render
