#pragma once
// A movie the disc's own files are known to have black bars in (sofdec.cpp's table), in a file of another size: an
// undubbed, translated or re-encoded one. Before it plays, a thread looks at every key picture (I picture, about two a
// second) of the whole file: only when the rows the table would cut are black in all of them may they be cut. Text in
// the bars, another picture size or anything unreadable: the movie is shown whole.
#include "disc.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <thread>

namespace toa::fmv
{
    class BarScan
    {
    public:
        struct Result
        {
            bool black = false; // first..last holds everything that is not black, and may be cut to
            uint32_t first = 0, last = 0;
            uint32_t pictures = 0; // key pictures looked at
            uint32_t ms = 0;
            std::string why; // !black: what was found
        };

        // first..last: the table's picture rows of a width x height movie.
        BarScan(std::filesystem::path image, const DiscFile &file, uint32_t width, uint32_t height, uint32_t first, uint32_t last);
        ~BarScan(); // stops and joins the thread
        BarScan(const BarScan &) = delete;
        BarScan &operator=(const BarScan &) = delete;

        bool done() const { return m_done.load(std::memory_order_acquire); }
        const Result &result() const { return m_result; } // once done()

    private:
        void run(const std::filesystem::path &image, const DiscFile &file, uint32_t width, uint32_t height);

        Result m_result; // the thread's until m_done
        std::atomic<bool> m_done{false};
        std::atomic<bool> m_stop{false};
        std::thread m_thread;
    };
}
