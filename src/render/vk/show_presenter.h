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
        std::atomic<uint64_t> presents{0}, wallMicros{0}, cpuMicros{0}, maxWallMicros{0}, paceMicros{0}, lateMicros{0};
        std::atomic<uint64_t> acquires{0}, acquireLater{0}, outOfDate{0}, suboptimal{0}, failures{0};
        std::atomic<uint64_t> readyWaits{0}, readyWaitMicros{0}, posted{0}, depthMax{0};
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

        // The GS thread, after it submitted the show's commands for `job.image`.
        void post(const ShowJob &jobIn)
        {
            ShowJob job = jobIn;
            job.postMs = m_hooks.nowMs ? m_hooks.nowMs() : 0.0;
            size_t depth;
            {
                std::lock_guard<std::mutex> lk(m_mu);
                m_jobs.push_back(job);
                depth = m_jobs.size();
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
        // kind 'S': no image was ready; 'L': the late-show policy (F2) did not make the show.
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
            const double at = job.paced ? std::max(job.targetMs, m_lastEnd + m_minGap) : -1.0;
            if (at > 0.0)
            {
                const double t0 = m_hooks.nowMs();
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
            const ShowPresentResult r = m_hooks.present(job, wall, cpu);
            m_lastEnd = m_hooks.nowMs();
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
            if (r == ShowPresentResult::Ok)
                return;
            if (r == ShowPresentResult::Suboptimal)
            {
                stats.suboptimal.fetch_add(1, std::memory_order_relaxed);
                m_subopt.store(true);
                return;
            }
            std::lock_guard<std::mutex> lk(m_mu);
            if (r == ShowPresentResult::OutOfDate)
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

        mutable std::mutex m_mu;
        std::condition_variable m_work, m_ready;
        std::thread m_thread;
        Hooks m_hooks;
        std::deque<ShowJob> m_jobs;
        std::deque<ShowImage> m_readyList;
        uint32_t m_depth = 1;
        double m_minGap = 0.0;
        double m_lastEnd = -1.0e18; // worker only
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
