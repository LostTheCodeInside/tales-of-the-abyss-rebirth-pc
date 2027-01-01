// toa --prebake-textures (gs_tex_prebake.h).

#include "gs_tex_prebake.h"
#include "gs_tex_cache.h"
#include "gs_tex_disc.h"
#include "gs_tex_esrgan.h"
#include "gs_tex_upscale.h"
#include "gs_tex_world.h"
#include "gs_tex_title.h"

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <regex>
#include <thread>
#include <unordered_set>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#if defined(_MSC_VER)
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")
#endif
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace toa::render
{
    namespace
    {
        namespace fs = std::filesystem;

        // Tier 1, pinned, in this order: skits, characters, events, fields. Tier 2, evictable: battles, then the common
        // archive. MAP fills in at run time only.
        const char *const kTier1[] = {"TO7SE.CVM", "TO7NPC.CVM", "TO7EV.CVM", "TO7FIELD.CVM"};
        const char *const kTier2[] = {"TO7BTL.CVM", "TO7ROOT.CVM"};
        constexpr uint64_t kTier2Percent = kPrebakeTier2Percent; // tier 2 stops at this share of the cap (its eviction target)

        // Thrown from the network's between-tiles callback: no GPU work is in flight there.
        struct PrebakeBreak
        {
        };

        fs::path lockPath(const std::string &cache) { return fs::path(cache) / "game.lock"; }

        // The bake's side of the game lock: free (released again at once) or held by the game.
        class GameLockProbe
        {
        public:
            explicit GameLockProbe(const std::string &cache)
            {
#if defined(_WIN32)
                m_file = CreateFileW(lockPath(cache).wstring().c_str(), GENERIC_READ | GENERIC_WRITE,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
#else
                m_fd = ::open(lockPath(cache).c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
#endif
            }
            ~GameLockProbe()
            {
#if defined(_WIN32)
                if (m_file != INVALID_HANDLE_VALUE)
                    CloseHandle(m_file);
#else
                if (m_fd >= 0)
                    ::close(m_fd);
#endif
            }
            GameLockProbe(const GameLockProbe &) = delete;
            GameLockProbe &operator=(const GameLockProbe &) = delete;
            bool gameRunning() const
            {
#if defined(_WIN32)
                if (m_file == INVALID_HANDLE_VALUE)
                    return false;
                OVERLAPPED at{};
                if (!LockFileEx(m_file, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &at))
                    return GetLastError() == ERROR_LOCK_VIOLATION;
                UnlockFileEx(m_file, 0, 1, 0, &at);
                return false;
#else
                if (m_fd < 0)
                    return false;
                if (::flock(m_fd, LOCK_EX | LOCK_NB) != 0)
                    return errno == EWOULDBLOCK;
                ::flock(m_fd, LOCK_UN);
                return false;
#endif
            }
            bool ok() const
            {
#if defined(_WIN32)
                return m_file != INVALID_HANDLE_VALUE;
#else
                return m_fd >= 0;
#endif
            }

        private:
#if defined(_WIN32)
            HANDLE m_file = INVALID_HANDLE_VALUE;
#else
            int m_fd = -1;
#endif
        };

        void lowPriority(bool background)
        {
#if defined(_WIN32)
            // The class only, no PROCESS_MODE_BACKGROUND_BEGIN: in background mode (very low I/O and memory priority) the
            // detached bake's disc walk took over 30 s on the PC against under 15 s at Normal and it never reached the
            // network in 100 s (esrall-af-1202 round 3). The bake already pauses while a game runs.
            SetPriorityClass(GetCurrentProcess(), background ? BELOW_NORMAL_PRIORITY_CLASS : IDLE_PRIORITY_CLASS);
            const DWORD cls = GetPriorityClass(GetCurrentProcess());
            std::fprintf(stderr, "[prebake] priority class %s%s\n",
                         cls == BELOW_NORMAL_PRIORITY_CLASS ? "below-normal" : cls == IDLE_PRIORITY_CLASS ? "idle" : cls == NORMAL_PRIORITY_CLASS ? "normal" : "other",
                         background ? ", background" : "");
#else
            (void)background;
            setpriority(PRIO_PROCESS, 0, 19);
#endif
        }

        // Can a file be made in the folder? Empty: yes, else the reason. An empty file only: a full drive has its own answer later (why=drive-full).
        std::string folderRefuses(const std::string &cache)
        {
#if defined(_WIN32)
            const fs::path probe = fs::path(cache) / ("prebake-probe-" + std::to_string(GetCurrentProcessId()));
#else
            const fs::path probe = fs::path(cache) / ("prebake-probe-" + std::to_string(::getpid()));
#endif
            errno = 0;
            const bool made = std::ofstream(probe, std::ios::binary).is_open();
            const int reason = errno;
            std::error_code ignored;
            fs::remove(probe, ignored);
            if (made || reason == ENOSPC)
                return {};
            return reason ? std::strerror(reason) : "no file can be made there";
        }

        // One bake per cache folder: a named mutex (Windows) or a lock on <cache>/prebake.lock; dropped with the process.
        class InstanceLock
        {
        public:
            explicit InstanceLock(const std::string &cache)
            {
#if defined(_WIN32)
                std::wstring folder = fs::absolute(fs::path(cache)).wstring();
                uint64_t h = 0xcbf29ce484222325ull;
                for (wchar_t c : folder)
                {
                    h ^= static_cast<uint64_t>(towlower(c));
                    h *= 0x100000001b3ull;
                }
                wchar_t name[64];
                swprintf(name, 64, L"Local\\ToaTexturePrebake-%016llx", static_cast<unsigned long long>(h));
                m_mutex = CreateMutexW(nullptr, TRUE, name);
                m_held = m_mutex && GetLastError() != ERROR_ALREADY_EXISTS;
#else
                m_fd = ::open((fs::path(cache) / "prebake.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
                m_held = m_fd >= 0 && ::flock(m_fd, LOCK_EX | LOCK_NB) == 0;
#endif
            }
            ~InstanceLock()
            {
#if defined(_WIN32)
                if (m_mutex)
                {
                    if (m_held)
                        ReleaseMutex(m_mutex);
                    CloseHandle(m_mutex);
                }
#else
                if (m_fd >= 0)
                    ::close(m_fd);
#endif
            }
            InstanceLock(const InstanceLock &) = delete;
            InstanceLock &operator=(const InstanceLock &) = delete;
            bool held() const { return m_held; }

        private:
            bool m_held = false;
#if defined(_WIN32)
            HANDLE m_mutex = nullptr;
#else
            int m_fd = -1;
#endif
        };

        // The progress file (kPrebakeProgressFile) and the run's last line of each kind; written whole (temp + rename).
        struct Progress
        {
            std::mutex mutex;
            fs::path folder;
            std::string state = "running";
            std::string lines[4]; // start, scope, progress, end
            std::atomic<int> percent{0};
            std::chrono::steady_clock::time_point written{};

            void write(bool force)
            {
                std::lock_guard<std::mutex> lock(mutex);
                const auto now = std::chrono::steady_clock::now();
                if (folder.empty() || (!force && now - written < std::chrono::milliseconds(250)))
                    return;
                written = now;
#if defined(_WIN32)
                const unsigned long pid = GetCurrentProcessId();
#else
                const unsigned long pid = static_cast<unsigned long>(getpid());
#endif
                const fs::path to = folder / kPrebakeProgressFile, tmp = folder / (std::string(kPrebakeProgressFile) + ".tmp");
                {
                    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
                    if (!f)
                        return;
                    f << "state=" << state << " pid=" << pid << "\n";
                    for (const std::string &l : lines)
                        if (!l.empty())
                            f << l << "\n";
                    if (!f.flush())
                        return;
                }
                std::error_code ec;
                fs::rename(tmp, to, ec);
            }
            void setState(const char *now)
            {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (state == now)
                        return;
                    state = now;
                }
                write(true);
            }
        };
        Progress g_progress;

        // The tray's and the control file's requests (background runs).
        std::atomic<bool> g_userPause{false}, g_userStop{false};

        // "pause" / "resume" / "stop" in kPrebakeControlFile (the launcher's buttons), read at most every 250 ms. A word
        // acts when the file's line changes, so the tray's Pause / Resume and the file's act on the same flag.
        void readControl(const std::string &cache)
        {
            static auto last = std::chrono::steady_clock::now() - std::chrono::seconds(1);
            static std::string seen;
            const auto now = std::chrono::steady_clock::now();
            if (now - last < std::chrono::milliseconds(250))
                return;
            last = now;
            std::ifstream f(fs::path(cache) / kPrebakeControlFile);
            std::string text, word;
            if (f)
                std::getline(f, text); // "<word> <serial>": the serial makes the same button pressed again a change
            if (text == seen)
                return;
            seen = text;
            word = text.substr(0, text.find(' '));
            if (word == "stop")
                g_userStop = true;
            else if (word == "pause")
                g_userPause = true;
            else if (word == "resume")
                g_userPause = false;
        }

        bool onBattery()
        {
#if defined(_WIN32)
            SYSTEM_POWER_STATUS power{};
            return GetSystemPowerStatus(&power) && power.ACLineStatus == 0;
#else
            return false;
#endif
        }

#if defined(_WIN32)
        // The background bake's tray icon: "Preparing AI textures: N %", menu Open launcher / Pause (Resume) / Stop.
        class Tray
        {
        public:
            Tray() { m_thread = std::thread([this] { run(); }); }
            ~Tray()
            {
                // A bake that ends at once (an unreadable disc) may end before the window exists: the latch tells the
                // thread to close it itself, so the join never waits on a message loop nobody closes.
                if (const intptr_t window = m_latch.stop())
                    PostMessageW(reinterpret_cast<HWND>(window), WM_CLOSE, 0, 0);
                if (m_thread.joinable())
                    m_thread.join();
            }
            Tray(const Tray &) = delete;
            Tray &operator=(const Tray &) = delete;

        private:
            static constexpr UINT kNotify = WM_APP + 1, kTimer = 1, kOpen = 1, kPause = 2, kStop = 3;
            std::thread m_thread;
            PrebakeStopLatch m_latch;
            NOTIFYICONDATAW m_icon{};

            static void act(UINT pick)
            {
                if (pick == kOpen)
                {
                    wchar_t exe[MAX_PATH];
                    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
                    if (n > 0 && n < MAX_PATH)
                    {
                        const fs::path launcher = fs::path(exe).parent_path() / L"toa_launcher.exe";
                        ShellExecuteW(nullptr, L"open", launcher.c_str(), nullptr, launcher.parent_path().c_str(), SW_SHOWNORMAL);
                    }
                }
                else if (pick == kPause)
                    g_userPause = !g_userPause;
                else if (pick == kStop)
                    g_userStop = true;
            }

            static LRESULT CALLBACK proc(HWND window, UINT message, WPARAM w, LPARAM l)
            {
                Tray *self = reinterpret_cast<Tray *>(GetWindowLongPtrW(window, GWLP_USERDATA));
                if (message == WM_CREATE)
                {
                    self = static_cast<Tray *>(reinterpret_cast<CREATESTRUCTW *>(l)->lpCreateParams);
                    SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
                    return 0;
                }
                if (self && message == kNotify && (LOWORD(l) == WM_RBUTTONUP || LOWORD(l) == WM_CONTEXTMENU || LOWORD(l) == WM_LBUTTONUP))
                {
                    HMENU menu = CreatePopupMenu();
                    AppendMenuW(menu, MF_STRING, kOpen, L"Open launcher");
                    AppendMenuW(menu, MF_STRING, kPause, g_userPause ? L"Resume" : L"Pause");
                    AppendMenuW(menu, MF_STRING, kStop, L"Stop");
                    POINT at;
                    GetCursorPos(&at);
                    SetForegroundWindow(window);
                    const UINT pick = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, at.x, at.y, 0, window, nullptr);
                    DestroyMenu(menu);
                    act(pick);
                    return 0;
                }
                // The same picks posted as WM_COMMAND (another program, for example a test, can pause or stop the bake).
                if (self && message == WM_COMMAND)
                {
                    act(LOWORD(w));
                    return 0;
                }
                if (self && message == WM_TIMER)
                {
                    swprintf(self->m_icon.szTip, 128, L"Preparing AI textures: %d %%%s", g_progress.percent.load(), g_userPause ? L" (paused)" : L"");
                    self->m_icon.uFlags = NIF_TIP;
                    Shell_NotifyIconW(NIM_MODIFY, &self->m_icon);
                    return 0;
                }
                if (message == WM_CLOSE)
                {
                    DestroyWindow(window);
                    return 0;
                }
                if (message == WM_DESTROY)
                {
                    if (self)
                        Shell_NotifyIconW(NIM_DELETE, &self->m_icon);
                    PostQuitMessage(0);
                    return 0;
                }
                return DefWindowProcW(window, message, w, l);
            }

            void run()
            {
                WNDCLASSW wc{};
                wc.lpfnWndProc = proc;
                wc.hInstance = GetModuleHandleW(nullptr);
                wc.lpszClassName = L"ToaTexturePrebakeTray";
                RegisterClassW(&wc);
                HWND window = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, this);
                if (!window)
                    return; // no tray: the bake still runs (the launcher shows it)
                m_icon.cbSize = sizeof(m_icon);
                m_icon.hWnd = window;
                m_icon.uID = 1;
                m_icon.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
                m_icon.uCallbackMessage = kNotify;
                // toa.exe's own icon (resource GLFW_ICON, cmake/toa_icon.cmake) at the tray's size
                m_icon.hIcon = static_cast<HICON>(LoadImageW(wc.hInstance, L"GLFW_ICON", IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                                             GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
                if (!m_icon.hIcon)
                    m_icon.hIcon = LoadIconW(nullptr, MAKEINTRESOURCEW(32512)); // IDI_APPLICATION (the W form without UNICODE)
                swprintf(m_icon.szTip, 128, L"Preparing AI textures: %d %%", g_progress.percent.load());
                Shell_NotifyIconW(NIM_ADD, &m_icon);
                SetTimer(window, kTimer, 1000, nullptr);
                if (!m_latch.ready(reinterpret_cast<intptr_t>(window)))
                    DestroyWindow(window); // the bake ended first: WM_DESTROY removes the icon and posts the loop's quit
                MSG msg;
                while (GetMessageW(&msg, nullptr, 0, 0) > 0)
                {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
            }
        };
#endif

        struct KeyHash
        {
            size_t operator()(const std::array<uint64_t, 2> &k) const { return static_cast<size_t>(k[0] ^ (k[1] * 0x9E3779B97F4A7C15ull)); }
        };

        // A texture of the scope: 8..512 both ways, a name that is not a font's, and esrgan's texel rules (as at run time).
        bool inScope(const DiscTexture &t, uint32_t w, uint32_t h)
        {
            static const std::regex font("font|fnt|moji|glyph|number|kana|letter", std::regex::icase | std::regex::optimize);
            if (w < 8u || h < 8u || w > kEsrganMaxSide || h > kEsrganMaxSide || t.texels.size() != static_cast<size_t>(w) * h)
                return false;
            if (std::regex_search(t.name, font))
                return false;
            const bool palette8 = t.psm == GS_PSM_T8 || t.psm == GS_PSM_T8H;
            return esrganRule(t.texels.data(), w, h, palette8) == nullptr;
        }

        void line(const char *format, ...)
#if defined(__GNUC__) || defined(__clang__)
            __attribute__((format(printf, 1, 2)))
#endif
            ;
        void line(const char *format, ...)
        {
            char text[1024];
            va_list args;
            va_start(args, format);
            std::vsnprintf(text, sizeof(text), format, args);
            va_end(args);
            std::fputs(text, stdout);
            std::fputc('\n', stdout);
            std::fflush(stdout);
            const std::string l(text);
            static const char *const kinds[4] = {"prebake start", "prebake scope", "prebake progress", "prebake end"};
            for (int k = 0; k < 4; ++k)
                if (l.compare(0, std::strlen(kinds[k]), kinds[k]) == 0)
                {
                    {
                        std::lock_guard<std::mutex> lock(g_progress.mutex);
                        if (k == 0)
                            for (std::string &old : g_progress.lines)
                                old.clear();
                        g_progress.lines[k] = l;
                        if (k == 3)
                            g_progress.state = "ended";
                    }
                    g_progress.write(k != 2);
                    break;
                }
        }
    }

    std::vector<std::string> prebakeTierCvms(int tier)
    {
        return tier == 1 ? std::vector<std::string>(std::begin(kTier1), std::end(kTier1)) : std::vector<std::string>(std::begin(kTier2), std::end(kTier2));
    }

    bool prebakeInScope(const DiscTexture &t, uint32_t width, uint32_t height) { return inScope(t, width, height); }

    bool prebakeKey(const DiscTexture &t, uint32_t width, uint32_t height, bool worldOn, uint64_t &hash, bool &world, bool titleOn, bool *title)
    {
        world = false;
        const bool sized = (worldOn || titleOn) && t.texels.size() == static_cast<size_t>(width) * height;
        const bool in = inScope(t, width, height);
        if (!in && !sized)
            return false;
        hash = texContentHash(t.texels);
        if (title && sized && titleOn && titleTexture(hash, width, height))
        {
            *title = true;
            hash = titleKey(hash, kWorldMapDiscWrap);
            return true;
        }
        world = sized && worldOn && worldMapTexture(hash, width, height);
        if (world)
            hash = worldMapKey(hash, kWorldMapDiscWrap);
        return in || world;
    }

    std::vector<std::string> prebakeFirstFiles(bool titleOn, bool worldOn)
    {
        std::vector<std::string> files;
        if (titleOn)
            files.assign(std::begin(kTitleFiles), std::end(kTitleFiles));
        if (worldOn || (titleOn && mapCornerOn())) // the land of its small map comes with the title's
            files.push_back(kWorldMapCvm);
        if (titleOn && portraitsOn()) // the World Map page's come last: large, and seen late
            files.insert(files.end(), std::begin(kPlaceFiles), std::end(kPlaceFiles));
        return files;
    }

    uint64_t prebakePinnedLimit(const TexDiskCache &disk, uint32_t scale, bool worldOn)
    {
        static_assert(TexDiskCache::kPinnedPercent + kPrebakeGroundPercent < TexDiskCache::kPinnedOverPercent);
        uint64_t ground = 0;
        const auto add = [&](const auto &t) { ground += static_cast<uint64_t>(t.width) * t.height * (scale * scale + 1u) * 4u + 64u; }; // a record: 1x + copy + header
        if (worldOn)
            std::for_each(std::begin(kWorldMapTextures), std::end(kWorldMapTextures), add);
        if (worldOn && worldSoftOn())
            std::for_each(std::begin(kWorldSoftTextures), std::end(kWorldSoftTextures), add);
        return disk.pinnedCap() + std::min(ground, disk.cap() / 100u * kPrebakeGroundPercent);
    }

    std::string prebakeTag(const std::string &cvm) { return cvm.size() > 7u ? cvm.substr(3, cvm.size() - 7u) : cvm; }

    TexCacheGameLock::TexCacheGameLock(const std::string &cache)
    {
#if defined(_WIN32)
        HANDLE file = CreateFileW(lockPath(cache).wstring().c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE)
            return;
        OVERLAPPED at{}; // shared: several games on one folder all hold it; a bake's exclusive probe fails while any does
        if (!LockFileEx(file, 0, 0, 1, 0, &at))
        {
            CloseHandle(file);
            return;
        }
        m_handle = reinterpret_cast<intptr_t>(file);
#else
        const int fd = ::open(lockPath(cache).c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (fd < 0)
            return;
        if (::flock(fd, LOCK_SH) != 0) // shared, as on Windows
        {
            ::close(fd);
            return;
        }
        m_handle = fd;
#endif
    }

    TexCacheGameLock::~TexCacheGameLock()
    {
        if (m_handle == -1)
            return;
#if defined(_WIN32)
        CloseHandle(reinterpret_cast<HANDLE>(m_handle)); // drops the lock
#else
        ::close(static_cast<int>(m_handle));
#endif
    }

    int prebakeTextures(const PrebakeOptions &o)
    {
        lowPriority(o.background);
        const auto t0 = std::chrono::steady_clock::now();
        const auto seconds = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };
        const uint32_t S = o.scale < 2u ? 2u : o.scale > 4u ? 4u : o.scale;
        using ull = unsigned long long;
        std::error_code error;
        fs::create_directories(o.cache, error);
        if (error)
        {
            line("prebake end result=error why=cache-folder");
            std::fprintf(stderr, "[prebake] cannot make %s: %s\n", o.cache.c_str(), error.message().c_str());
            return PrebakeError;
        }
        // Before the lock: without write access the lock file cannot be made either, which read as "another bake is running".
        if (const std::string why = folderRefuses(o.cache); !why.empty())
        {
            line("prebake end result=error why=cache-folder");
            std::fprintf(stderr, "[prebake] cannot write in %s: %s\n", o.cache.c_str(), why.c_str());
            return PrebakeError;
        }
        const InstanceLock instance(o.cache);
        if (!instance.held())
        {
            std::printf("prebake end result=running\n"); // the other bake's progress file stays as it is
            std::fflush(stdout);
            return PrebakeRunning;
        }
        {
            std::lock_guard<std::mutex> lock(g_progress.mutex);
            g_progress.folder = o.cache;
        }
        g_progress.write(true); // "state=running pid=N" at once, before the cache opens and the disc is read (a launcher and a
                                // test see the bake from its first second)
        std::remove((fs::path(o.cache) / kPrebakeControlFile).string().c_str()); // a stale Stop / Pause of an earlier run
        const GameLockProbe game(o.cache);
        if (!game.ok())
            std::fprintf(stderr, "[prebake] %s: no lock file; the game's start is not seen (the launcher still stops the bake)\n", o.cache.c_str());
        if (!o.background && game.gameRunning())
        {
            line("prebake end result=game");
            return PrebakeGameRunning;
        }
#if defined(_WIN32)
        std::unique_ptr<Tray> tray;
        if (o.background)
            tray = std::make_unique<Tray>();
#endif
        TexDiskCache disk(o.cache, texDiskCacheVersion(), o.capBytes);
        const uint64_t unpinned = disk.unpinOtherScales(S);
        line("prebake start scale=%u cap=%llu unpinned=%llu background=%d", S, static_cast<ull>(o.capBytes >> 20u), static_cast<ull>(unpinned),
             o.background ? 1 : 0);

        // Why the bake waits now (background), or null: the game runs, on battery, the player's Pause.
        const auto holdReason = [&]() -> const char * {
            readControl(o.cache);
            if (game.gameRunning())
                return "paused-game";
            if (g_userPause)
                return "paused-user";
            if (onBattery())
                return "paused-battery";
            return nullptr;
        };
        // Between two of the network's tiles and before each texture: a game start ends a launcher's bake; a background
        // bake breaks out (no GPU work in flight there) to wait with the network freed.
        const auto between = [&] {
            if (!o.background)
            {
                readControl(o.cache);
                if (game.gameRunning())
                {
                    line("prebake end result=game");
                    std::fflush(stderr);
                    std::_Exit(PrebakeGameRunning);
                }
                if (g_userStop)
                    throw PrebakeBreak{};
                return;
            }
            if (g_userStop || holdReason() || !disk.writer())
                throw PrebakeBreak{};
        };

        // forEachDiscTexture turns any exception into a disc error, so a break inside a callback stops the walk instead
        // (the callback returns false) and the caller sees walkBroke.
        bool walkBroke = false;
        const auto betweenOk = [&] {
            try
            {
                between();
                return true;
            }
            catch (const PrebakeBreak &)
            {
                walkBroke = true;
                return false;
            }
        };

        using Key = std::array<uint64_t, 2>;
        const auto keyOf = [](uint64_t hash, uint32_t w, uint32_t h) { return Key{hash, static_cast<uint64_t>(w) | static_cast<uint64_t>(h) << 32u}; };
        const char *standInEnv = std::getenv("PS2X_NATIVE_ESRGAN_STANDIN"); // tests: xbrz2 twice for the network (another version)
        const bool standIn = standInEnv && std::string(standInEnv) == "1";
        const bool worldOn = worldMapOn(), titleOn = titleTexOn();
        std::unique_ptr<EsrganNet> net;
        std::string why;
        uint64_t failed = 0;
        int result = PrebakeDone;
        uint64_t total[3] = {}, done[3] = {}, totalTexels[3] = {}, doneTexels[3] = {}; // [tier]: 1, 2
        const uint64_t tier2Cap = o.capBytes / 100u * kTier2Percent, pinnedLimit = prebakePinnedLimit(disk, S, worldOn);
        bool driveFull = false; // a write failed while this process holds the folder
        const auto percent = [&] {
            const uint64_t all = totalTexels[1] + totalTexels[2];
            return all ? static_cast<int>((doneTexels[1] + doneTexels[2]) * 100u / all) : 100;
        };
        for (;;)
        {
            // A background bake waits here (the network freed), then reads what the game added meanwhile.
            if (o.background)
            {
                bool waited = false;
                int refused = 0; // the folder takes nothing from this process, tries in a row
                while (!g_userStop)
                {
                    const char *hold = holdReason();
                    if (hold)
                        disk.releaseWriter(); // the game writes the runtime packs meanwhile (one writer per folder)
                    else if (!disk.writer())
                    {
                        hold = "paused-game"; // another process writes in this folder: wait for it, as for a game
                        refused = disk.refusesWriting() ? refused + 1 : 0;
                        if (refused >= 10) // about 5 s: nobody will let it go
                        {
                            driveFull = true;
                            break;
                        }
                    }
                    if (!hold)
                        break;
                    if (net)
                    {
                        net.reset();
                        std::fprintf(stderr, "[prebake] %s: the network's GPU memory is freed\n", hold);
                    }
                    g_progress.setState(hold);
                    waited = true;
                    std::this_thread::sleep_for(std::chrono::milliseconds(500));
                }
                if (driveFull)
                {
                    result = PrebakeError;
                    break;
                }
                if (waited)
                    disk.rescan();
                g_progress.setState("running");
            }
            if (g_userStop)
            {
                result = PrebakeStopped;
                break;
            }

            // Pass 1: the scope of both tiers (unique keys, as the game looks them up) and what is on disk already.
            std::unordered_set<Key, KeyHash> scope;
            uint64_t worldLeft = 0; // of the world map's ground, not on disk
            for (int t = 1; t <= 2; ++t)
                total[t] = done[t] = totalTexels[t] = doneTexels[t] = 0;
            bool broke = false;
            for (int tier = 1; tier <= 2 && !broke; ++tier)
            {
                std::vector<std::string> cvms;
                if (tier == 1)
                {
                    cvms = prebakeFirstFiles(titleOn, false);
                    cvms.insert(cvms.end(), std::begin(kTier1), std::end(kTier1));
                }
                else
                    cvms.assign(std::begin(kTier2), std::end(kTier2));
                DiscTexStats scanStats;
                bool ok = false;
                try
                {
                    walkBroke = false;
                    ok = forEachDiscTexture(o.iso, cvms, [&](DiscTexture &&t) {
                        if (!betweenOk())
                            return false;
                        const uint32_t w = 1u << t.tw, h = 1u << t.th;
                        uint64_t hash = 0;
                        bool world = false;
                        bool title = false;
                        if (!prebakeKey(t, w, h, worldOn, hash, world, titleOn, &title))
                            return true;
                        if (!scope.insert(keyOf(hash, w, h)).second)
                            return true;
                        ++total[tier];
                        totalTexels[tier] += static_cast<uint64_t>(w) * h;
                        if (disk.has(hash, w, h, S))
                        {
                            ++done[tier];
                            doneTexels[tier] += static_cast<uint64_t>(w) * h;
                        }
                        else
                            worldLeft += world || title ? 1u : 0u;
                        return true;
                    }, why, &scanStats);
                }
                catch (const PrebakeBreak &)
                {
                    walkBroke = true;
                }
                if (walkBroke)
                {
                    broke = true;
                    ok = true;
                }
                if (!ok)
                {
                    line("prebake end result=error why=disc");
                    std::fprintf(stderr, "[prebake] %s: %s\n", o.iso.c_str(), why.c_str());
                    return PrebakeError;
                }
            }
            if (broke)
                continue; // wait (or stop), then count again
            TexDiskCacheStats st = disk.stats();
            g_progress.percent = percent();
            line("prebake scope total=%llu texels=%llu done=%llu doneTexels=%llu bytes=%llu total2=%llu texels2=%llu done2=%llu doneTexels2=%llu bytes2=%llu seconds=%.1f",
                 static_cast<ull>(total[1]), static_cast<ull>(totalTexels[1]), static_cast<ull>(done[1]), static_cast<ull>(doneTexels[1]),
                 static_cast<ull>(st.pinnedBytes), static_cast<ull>(total[2]), static_cast<ull>(totalTexels[2]), static_cast<ull>(done[2]),
                 static_cast<ull>(doneTexels[2]), static_cast<ull>(st.bytes - st.pinnedBytes), seconds());
            if (done[1] == total[1] && done[2] == total[2])
                break;

            if (!net && !standIn)
            {
                try
                {
                    net = EsrganNet::create(o.weights, why, worldOn || titleOn ? kEsrganBorderTile : kEsrganTile);
                }
                catch (const std::exception &e)
                {
                    why = e.what();
                }
                if (!net)
                {
                    line("prebake end result=nonetwork");
                    std::fprintf(stderr, "[prebake] the network does not run here: %s\n", why.c_str());
                    return PrebakeNoNetwork;
                }
                std::fprintf(stderr, "[prebake] network on %s, scale %ux into %s\n", net->device().c_str(), S, o.cache.c_str());
            }

            // Pass 2: the network's copy of each texture not on disk, at the store's scale; the world map's ground (step 0) and tier 1
            // pinned (one pack per archive), tier 2 into the evictable part. One record is written whole or not at all: any stop resumes.
            std::unordered_set<Key, KeyHash> baked;
            auto lastLine = std::chrono::steady_clock::now() - std::chrono::seconds(1);
            std::vector<uint32_t> x4, out;
            bool full1 = false;
            driveFull = false;
            for (int step = worldLeft ? 0 : 1; step <= 2 && !broke && result == PrebakeDone; ++step)
            {
                const int tier = step ? step : 1;
                std::vector<std::string> cvms;
                if (step == 0)
                    cvms = prebakeFirstFiles(titleOn, worldOn);
                else if (tier == 1)
                    cvms.assign(std::begin(kTier1), std::end(kTier1));
                else
                    cvms.assign(std::begin(kTier2), std::end(kTier2));
                bool ok = false;
                try
                {
                    walkBroke = false;
                    ok = forEachDiscTexture(o.iso, cvms, [&](DiscTexture &&t) {
                        if (!betweenOk())
                            return false;
                        const uint32_t w = 1u << t.tw, h = 1u << t.th;
                        uint64_t hash = 0;
                        bool world = false;
                        bool title = false;
                        if (!prebakeKey(t, w, h, worldOn, hash, world, titleOn, &title) || (world || title) != (step == 0))
                            return true;
                        if (!baked.insert(keyOf(hash, w, h)).second || disk.has(hash, w, h, S))
                            return true;
                        const uint64_t bytes = static_cast<uint64_t>(w) * h * (S * S + 1u) * 4u + 64u; // the record: 1x + copy + header
                        const TexDiskCacheStats now = disk.stats();
                        if (tier == 1 ? now.pinnedBytes + bytes > pinnedLimit : now.bytes + bytes > tier2Cap)
                        {
                            full1 = tier == 1;
                            result = PrebakeCapReached;
                            return false;
                        }
                        bool scaled = false, stored = false;
                        try
                        {
                            const uint64_t content = title ? texContentHash(t.texels) : 0u; // hash is the key of its copy
                            const EsrganBorder border{title ? titleWrap(content, kWorldMapDiscWrap) : kWorldMapDiscWrap};
                            std::vector<uint32_t> filled;
                            const bool soft = world && worldSoftFill(t.texels.data(), w, h, filled);
                            const uint32_t *const seen = soft ? filled.data() : t.texels.data();
                            if (net)
                                scaled = net->scale4x(seen, w, h, x4, between, nullptr, world || title ? &border : nullptr);
                            else
                            {
                                std::vector<uint32_t> x2;
                                const uint8_t wrap = world || title ? border.wrap : uint8_t{0};
                                texUpscale2x(TexUpscaleMode::Xbrz2, seen, w, h, wrap, x2);
                                texUpscale2x(TexUpscaleMode::Xbrz2, x2.data(), 2u * w, 2u * h, wrap, x4);
                                between();
                                scaled = true;
                            }
                            if (scaled)
                            {
                                if (world || title)
                                    worldMapCopy(x4.data(), seen, w, h, border.wrap, S, out, world || (title && titleLibrary(content)));
                                else
                                    texDownscaleArea(x4.data(), w, h, S, out);
                                if (soft)
                                    worldSoftAlpha(t.texels.data(), w, h, S, out);
                                const std::string tag = prebakeTag(t.cvm);
                                stored = disk.store(hash, w, h, S, t.texels.data(), out, tier == 1, tag.c_str());
                            }
                        }
                        catch (const PrebakeBreak &)
                        {
                            walkBroke = true;
                            return false;
                        }
                        catch (const std::exception &)
                        {
                        }
                        if (!scaled)
                        {
                            result = PrebakeError; // the network failed (device lost, a timeout): a later run resumes
                            return false;
                        }
                        if (!stored)
                        {
                            ++failed; // a write failure (counted by the cache): left for a later run
                            if (!disk.writer() && !disk.refusesWriting())
                                return true; // another process writes here now
                            driveFull = true; // nothing can be kept any more: the rest would be work for nothing
                            result = PrebakeError;
                            return false;
                        }
                        ++done[tier];
                        doneTexels[tier] += static_cast<uint64_t>(w) * h;
                        g_progress.percent = percent();
                        const auto when = std::chrono::steady_clock::now();
                        if (when - lastLine >= std::chrono::milliseconds(250))
                        {
                            lastLine = when;
                            const TexDiskCacheStats d = disk.stats();
                            line("prebake progress tier=%d done=%llu total=%llu texels=%llu totalTexels=%llu bytes=%llu done2=%llu total2=%llu texels2=%llu totalTexels2=%llu bytes2=%llu cvm=%s",
                                 tier, static_cast<ull>(done[1]), static_cast<ull>(total[1]), static_cast<ull>(doneTexels[1]), static_cast<ull>(totalTexels[1]),
                                 static_cast<ull>(d.pinnedBytes), static_cast<ull>(done[2]), static_cast<ull>(total[2]), static_cast<ull>(doneTexels[2]),
                                 static_cast<ull>(totalTexels[2]), static_cast<ull>(d.bytes - d.pinnedBytes), t.cvm.c_str());
                        }
                        return true;
                    }, why, nullptr);
                }
                catch (const PrebakeBreak &)
                {
                    walkBroke = true;
                }
                if (walkBroke)
                {
                    broke = true;
                    ok = true;
                }
                if (!ok)
                {
                    line("prebake end result=error why=disc");
                    std::fprintf(stderr, "[prebake] %s: %s\n", o.iso.c_str(), why.c_str());
                    return PrebakeError;
                }
            }
            (void)full1;
            if (broke && !g_userStop)
                continue; // a background pause: wait, then resume
            if (broke)
                result = PrebakeStopped;
            break;
        }
        const TexDiskCacheStats st = disk.stats();
        const char *endWhy = result == PrebakeError && driveFull ? " why=drive-full" : "";
        const char *name = result == PrebakeDone ? "done" : result == PrebakeCapReached ? "cap" : result == PrebakeStopped ? "stopped" : "error";
        line("prebake end result=%s%s done=%llu total=%llu texels=%llu totalTexels=%llu bytes=%llu done2=%llu total2=%llu bytes2=%llu failed=%llu seconds=%.1f", name, endWhy,
             static_cast<ull>(done[1]), static_cast<ull>(total[1]), static_cast<ull>(doneTexels[1]), static_cast<ull>(totalTexels[1]),
             static_cast<ull>(st.pinnedBytes), static_cast<ull>(done[2]), static_cast<ull>(total[2]), static_cast<ull>(st.bytes - st.pinnedBytes),
             static_cast<ull>(failed), seconds());
        std::fprintf(stderr, "[prebake] %s: tier 1 %llu of %llu (%.1f MB pinned), tier 2 %llu of %llu (%.1f MB), %llu failed, %llu written, %llu rejected, %.0f s\n",
                     name, static_cast<ull>(done[1]), static_cast<ull>(total[1]), st.pinnedBytes / 1048576.0, static_cast<ull>(done[2]),
                     static_cast<ull>(total[2]), (st.bytes - st.pinnedBytes) / 1048576.0, static_cast<ull>(failed), static_cast<ull>(st.written),
                     static_cast<ull>(st.rejected), seconds());
        return result;
    }
}
