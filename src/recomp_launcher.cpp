#include "recomp_launcher.h"
#include "achievements_table.h"
#include "../launcher/json.h"

#include <atomic>
#include <bitset>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace toa::recomp
{
namespace
{
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using achievements::kCount;
    using achievements::kRows;

    // Only the worker owns the endpoint. Zero bytes means try again, -1 means reconnect.
    struct Channel
    {
#ifdef _WIN32
        HANDLE pipe = INVALID_HANDLE_VALUE;
        wchar_t path[257]{};

        bool session()
        {
            const DWORD n = GetEnvironmentVariableW(L"RL_SESSION", path, 257);
            if (!n || n >= 257)
                return false;
            const std::wstring_view name(path, n);
            constexpr std::wstring_view prefix = LR"(\\.\pipe\)";
            if (!name.starts_with(prefix) || n == prefix.size())
                return false;
            const auto leaf = name.substr(prefix.size());
            return leaf != L"." && leaf != L".." &&
                   leaf.find_first_not_of(L"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.{}") == name.npos;
        }

        bool open()
        {
            for (int attempt = 0; attempt < 2; ++attempt)
            {
                pipe = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                   SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
                if (pipe != INVALID_HANDLE_VALUE)
                    break;
                if (attempt || GetLastError() != ERROR_PIPE_BUSY || !WaitNamedPipeW(path, 40))
                    return false;
            }
            DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
            return SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr);
        }

        int receive(char *data, size_t size)
        {
            DWORD n = 0;
            if (ReadFile(pipe, data, static_cast<DWORD>(size), &n, nullptr))
                return static_cast<int>(n);
            return GetLastError() == ERROR_NO_DATA ? 0 : -1;
        }

        int send(std::string_view bytes)
        {
            DWORD n = 0;
            return WriteFile(pipe, bytes.data(), static_cast<DWORD>(bytes.size()), &n, nullptr) ? static_cast<int>(n) : -1;
        }

        void close()
        {
            if (pipe != INVALID_HANDLE_VALUE)
                CloseHandle(pipe);
            pipe = INVALID_HANDLE_VALUE;
        }
#else
        int fd = -1;
        sockaddr_un address{};

        bool session()
        {
            const char *path = std::getenv("RL_SESSION");
            if (!path || path[0] != '/' || path[1] == '/')
                return false;
            const size_t n = strnlen(path, sizeof address.sun_path);
            if (n >= sizeof address.sun_path)
                return false;
            address.sun_family = AF_UNIX;
#ifdef __APPLE__
            address.sun_len = sizeof address;
#endif
            std::memcpy(address.sun_path, path, n + 1);
            return true;
        }

        bool open()
        {
#ifdef __APPLE__
            fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
            const int yes = 1;
            if (fd < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 || fcntl(fd, F_SETFL, O_NONBLOCK) < 0 ||
                setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof yes) < 0)
                return false;
#else
            fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
#endif
            return fd >= 0 && ::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof address) == 0;
        }

        static int result(ssize_t n)
        {
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
                return 0;
            return n > 0 ? static_cast<int>(n) : -1;
        }

        int receive(char *data, size_t size) { return result(::recv(fd, data, size, 0)); }

        int send(std::string_view bytes)
        {
#ifdef __APPLE__
            return result(::send(fd, bytes.data(), bytes.size(), 0));
#else
            return result(::send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL));
#endif
        }

        void close()
        {
            if (fd >= 0)
                ::close(fd);
            fd = -1;
        }
#endif
        ~Channel() { close(); }
    };

    std::atomic<bool> active{false}, muted{false};

    struct Input
    {
        std::string line;
        bool discard = false;

        void read(char c)
        {
            if (c == '\n')
            {
                // No rules to install for events. Never reply to peek.
                if (!discard)
                {
                    const auto obj = json::parse(line);
                    if (obj && (*obj)["t"].string() == "quiet")
                        muted = true;
                }
                discard = false;
                line.clear();
            }
            else if (line.size() >= 4096)
                discard = true; // ignore the entire tail, even if it looks like another message
            else
                line += c;
        }
    };

    enum class Kind { Event, Save, Casual };

    struct Message
    {
        Kind kind;
        uint64_t frame = 0;
        uint8_t row = 0;
        bool earlier = false;
        Reason reason = Reason::Cheats;

        std::string line() const
        {
            auto obj = json::Value::object();
            if (kind == Kind::Casual)
                obj.set("t", "casual").set("reason", reason == Reason::State ? "save_state" : reason == Reason::Debug ? "debug" : "cheats");
            else
            {
                obj.set("t", kind == Kind::Save ? "save_loaded" : "event").set("frame", frame);
                if (kind == Kind::Event)
                {
                    obj.set("name", kRows[row].id);
                    if (earlier)
                        obj.set("earlier", true);
                }
            }
            return json::dump(obj) + '\n';
        }
    };

    struct Client
    {
        Channel channel;
        std::thread worker;
        std::mutex mutex;
        std::condition_variable wake;
        std::deque<Message> queue;
        Clock::time_point deadline{};
        // Worker only. Replay completed events, never downgrade a pending live one.
        std::bitset<kCount> sent;
        std::optional<Reason> casual;

        void push(Message msg)
        {
            const std::lock_guard lock(mutex);
            // Leave room for all the unlocks and a casual marker even after a flood of loads.
            constexpr size_t capacity = 16384;
            const size_t limit = msg.kind == Kind::Save ? capacity - kCount - 1 : msg.kind == Kind::Event ? capacity - 1 : capacity;
            if (queue.size() < limit)
            {
                queue.push_back(msg);
                if (queue.size() == 1)
                    wake.notify_one();
            }
        }

        void connected()
        {
            Input input;
            auto hello = json::Value::object();
            hello.set("t", "hello").set("sdk", 1).set("console", "").set("memory", false).set("game", kGame).set("version", TOA_VERSION);
            std::string line = json::dump(hello) + '\n';
            size_t offset = 0, replay = 0;
            bool repeatReason = casual.has_value(), pending = false;
            for (;;)
            {
                char buf[4096];
                const int n = channel.receive(buf, sizeof buf);
                if (n < 0)
                    break;
                for (int i = 0; i < n; ++i)
                    input.read(buf[i]);

                // Give incoming messages and shutdown a turn even with a full queue.
                for (int i = 0; i < 128; ++i)
                {
                    if (line.empty())
                    {
                        while (replay < kCount && !sent[replay])
                            ++replay;
                        if (repeatReason)
                        {
                            line = Message{Kind::Casual, 0, 0, false, *casual}.line();
                            repeatReason = false;
                        }
                        else if (replay < kCount)
                            line = Message{Kind::Event, 0, static_cast<uint8_t>(replay++), true}.line();
                        else
                        {
                            Message msg{};
                            {
                                const std::lock_guard lock(mutex);
                                if (queue.empty())
                                    break;
                                msg = queue.front();
                            }
                            pending = true;
                            line = msg.line();
                        }
                    }
                    const int wrote = channel.send(std::string_view(line).substr(offset));
                    if (wrote < 0)
                        return;
                    if (!wrote)
                        break;
                    offset += static_cast<size_t>(wrote);
                    if (offset != line.size())
                        continue;
                    offset = 0;
                    line.clear();
                    if (pending)
                    {
                        // Pop only after the newline. A new channel starts the head again at byte zero.
                        const std::lock_guard lock(mutex);
                        const Message &msg = queue.front();
                        if (msg.kind == Kind::Event)
                            sent.set(msg.row);
                        if (msg.kind == Kind::Casual)
                            casual = msg.reason;
                        queue.pop_front();
                        pending = false;
                    }
                }
                std::unique_lock lock(mutex);
                if (deadline != Clock::time_point{} && (Clock::now() >= deadline || (queue.empty() && line.empty())))
                    return;
                if (!n && (!line.empty() || queue.empty()))
                    wake.wait_for(lock, 10ms);
            }
        }

        void run()
        {
            try
            {
                for (;;)
                {
                    if (channel.open())
                        connected();
                    muted = false;
                    channel.close();
                    std::unique_lock lock(mutex);
                    if (wake.wait_for(lock, 2s, [&] { return deadline != Clock::time_point{}; }))
                        break;
                }
            }
            catch (...)
            {
                channel.close();
                muted = false;
            }
        }

        void stop()
        {
            if (!worker.joinable())
                return;
            {
                const std::lock_guard lock(mutex);
                deadline = Clock::now() + 150ms;
                wake.notify_one();
            }
            worker.join();
        }

        ~Client() { stop(); }
    };

    Client &client()
    {
        static Client instance;
        return instance;
    }
}

bool start()
{
    if (active)
        return true;
#ifdef _WIN32
    wchar_t setting[2]{};
    if (!GetEnvironmentVariableW(L"RL_SESSION", nullptr, 0) ||
        (GetEnvironmentVariableW(L"PS2X_RECOMP_LAUNCHER", setting, 2) == 1 && setting[0] == L'0'))
#else
    const char *setting = std::getenv("PS2X_RECOMP_LAUNCHER");
    if (!std::getenv("RL_SESSION") || (setting && std::string_view(setting) == "0"))
#endif
        return false;
    try
    {
        Client &c = client();
        if (!c.channel.session())
            return false;
        c.deadline = {};
        c.sent.reset();
        c.casual.reset();
        c.queue.clear();
        c.worker = std::thread([&c] { c.run(); });
        active = true;
        return true;
    }
    catch (...)
    {
        return false;
    }
}

void stop()
{
    if (active.exchange(false))
        client().stop();
}

bool quiet() { return muted.load(std::memory_order_relaxed); }

void event(uint8_t row, uint64_t frame, bool earlier)
{
    if (active && row < kCount)
        client().push({Kind::Event, frame, row, earlier});
}

void saveLoaded(uint64_t frame)
{
    if (active)
        client().push({Kind::Save, frame});
}

void casual(Reason reason)
{
    if (active)
        client().push({Kind::Casual, 0, 0, false, reason});
}
}
