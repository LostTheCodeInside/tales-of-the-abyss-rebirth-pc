// TOA_STATUS=<seconds>: prints the guest's threads and the semaphores they wait on every <seconds> while the game
// runs, to see where a boot stops. Off when the variable is unset.
#pragma once

#include <condition_variable>
#include <mutex>
#include <thread>

class PS2Runtime;

namespace toa
{
    class StatusReporter
    {
    public:
        explicit StatusReporter(PS2Runtime &runtime);
        ~StatusReporter();
        StatusReporter(const StatusReporter &) = delete;
        StatusReporter &operator=(const StatusReporter &) = delete;

    private:
        std::thread m_thread;
        std::mutex m_mutex;
        std::condition_variable m_wake;
        bool m_stop = false;
    };
}
