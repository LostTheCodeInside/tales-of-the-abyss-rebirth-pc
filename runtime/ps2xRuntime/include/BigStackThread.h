#pragma once

// macOS only: a joinable thread with a chosen stack size. std::thread there gets 512 KB and macOS has no
// pthread_setattr_default_np (main.cpp sets 16 MB as the default on Linux; toa.exe's /STACK on Windows), so the threads
// that run guest code (deep recompiled call chains on the host stack) are started through this instead.
#if defined(__APPLE__)

#include <pthread.h>

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <memory>
#include <utility>

class BigStackThread
{
public:
    template <typename Fn>
    BigStackThread(size_t stackBytes, Fn &&fn)
    {
        auto body = std::make_unique<std::function<void()>>(std::forward<Fn>(fn));
        pthread_attr_t attributes;
        if (pthread_attr_init(&attributes) != 0)
            fail("pthread_attr_init");
        pthread_attr_setstacksize(&attributes, stackBytes);
        const int error = pthread_create(&m_thread, &attributes, &BigStackThread::entry, body.get());
        pthread_attr_destroy(&attributes);
        if (error != 0)
            fail("pthread_create");
        body.release(); // owned by the thread now
        m_joinable = true;
    }

    BigStackThread() = default;
    BigStackThread(const BigStackThread &) = delete;
    BigStackThread &operator=(const BigStackThread &) = delete;
    BigStackThread(BigStackThread &&other) noexcept : m_thread(other.m_thread), m_joinable(other.m_joinable)
    {
        other.m_joinable = false;
    }
    BigStackThread &operator=(BigStackThread &&other) noexcept
    {
        if (m_joinable)
            std::terminate(); // as std::thread: assigning over a running thread
        m_thread = other.m_thread;
        m_joinable = other.m_joinable;
        other.m_joinable = false;
        return *this;
    }

    // As std::thread: destroying a thread that was neither joined nor detached ends the process.
    ~BigStackThread()
    {
        if (m_joinable)
            std::terminate();
    }

    bool joinable() const { return m_joinable; }

    void join()
    {
        if (m_joinable)
        {
            pthread_join(m_thread, nullptr);
            m_joinable = false;
        }
    }

    void detach()
    {
        if (m_joinable)
        {
            pthread_detach(m_thread);
            m_joinable = false;
        }
    }

private:
    static void *entry(void *argument) noexcept
    {
        std::unique_ptr<std::function<void()>> body(static_cast<std::function<void()> *>(argument));
        (*body)(); // an escaping exception ends the process, as in std::thread
        return nullptr;
    }

    [[noreturn]] static void fail(const char *what)
    {
        std::fprintf(stderr, "[thread] %s failed: cannot start a thread with a large stack\n", what);
        std::abort();
    }

    pthread_t m_thread{};
    bool m_joinable = false;
};

#endif
