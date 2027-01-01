// toa_launcher.exe: the settings, controls and saves of the Tales of the Abyss port in a window (WebView2 showing
// the page in launcher-ui\ next to the program), and the button that starts toa.exe.
//
//   toa_launcher.exe [--play]
//
// --play (the desktop shortcut "Play") starts the game at once; the window only opens when the game fails.
//
// The page and this program exchange JSON strings (launcher/ui/js/bridge.js): {id, cmd, args} from the page,
// {id, ok, result | error} and {event, data} back. Everything the page asks for is checked here: settings against
// the allowlist of config.cpp, names against childPath. Test hooks: TOA_LAUNCHER_DEVTOOLS=1 opens the developer
// tools; TOA_LAUNCHER_DEVTOOLS_PORT=<port> opens the DevTools protocol on localhost (with either the page watch,
// page_watch.h, is off); TOA_LAUNCHER_PROFILE=<folder> is WebView2's profile; TOA_LAUNCHER_CAPTURE=<file.png>
// (with TOA_LAUNCHER_PAGE=<page>, TOA_LAUNCHER_THEME=light|dark and
// TOA_LAUNCHER_SIZE=<width>x<height>) saves the rendered page as an image and exits (launcher-shots).
#include "com.h"
#include "achievements_json.h"
#include "cheats_json.h"
#include "../src/cpu_check.h"
#include "config.h"
#include "disc.h"
#include "display_auto.h"
#include "tex_cache_size.h"
#include "game_icon.h"
#include "json.h"
#include "memcard.h"
#include "page_watch.h"
#include "prebake.h"
#include "release.h"
#include "managed_play.h"
#include "save_import.h"
#include "saves.h"
#include "texpack.h"
#include "theme.h"
#include "update.h"
#include "util.h"

#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <tlhelp32.h>

#include <WebView2.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace
{
    using json::Value;
    using namespace toa;

    constexpr const char *kVersion = TOA_VERSION; // project(VERSION) in the top CMakeLists.txt
    constexpr wchar_t kWindowClass[] = L"ToaLauncherWindow";
    constexpr wchar_t kTitle[] = L"Tales of the Abyss";
    constexpr wchar_t kAppHost[] = L"app.toa-launcher.example"; // .example: a name no real site can have
    constexpr wchar_t kArtHost[] = L"art.toa-launcher.example";
    constexpr wchar_t kAppOrigin[] = L"https://app.toa-launcher.example/";
    constexpr const char *kDefaultIso = "Tales of the Abyss (USA).iso"; // next to the repository, as toa.exe looks for it

    constexpr UINT WM_APP_POST = WM_APP + 1;   // lParam: std::string * with a message for the page (worker threads)
    constexpr UINT WM_APP_EXITED = WM_APP + 2; // the game ended; wParam: its exit code
    constexpr UINT WM_APP_PREBAKE_EXITED = WM_APP + 3; // the texture bake ended; wParam: its exit code, lParam: its run
    constexpr UINT WM_APP_PREBAKE_SYNC = WM_APP + 4;   // a worker finished something the bake waits for (disc copy, update)
    constexpr UINT WM_APP_BROWSER_GONE = WM_APP + 5;   // WebView2's browser ended or did not start; wParam: its number (App::browserRun)
    constexpr UINT_PTR kLogTimer = 1;
    constexpr UINT_PTR kCaptureTimer = 2;
    constexpr UINT_PTR kUpdateTimer = 3; // the install's progress to the page
    constexpr UINT_PTR kPrebakeTimer = 4; // looks again for a toa.exe the launcher did not start, which holds the bake
    constexpr UINT_PTR kBackgroundTimer = 5; // reads the progress of a bake left running when the launcher closed
    constexpr UINT_PTR kWatchTimer = 6;      // does the page still answer (page_watch.h)
    constexpr UINT_PTR kRetryTimer = 7;      // starts WebView2 again after it failed to start
    constexpr ULONG_PTR kCopyShow = 0x544F4100u; // WM_COPYDATA from a second start: show this window
    constexpr ULONG_PTR kCopyPlay = 0x544F4101u; // ... and start the game

    constexpr size_t kMaxPendingLines = 4000u;
    constexpr size_t kMaxTailLines = 40u;
    constexpr size_t kMaxLineBytes = 2000u;
    constexpr uint64_t kMaxLogBytes = 64ull << 20;
    constexpr size_t kMaxMessageBytes = 1u << 20;
    constexpr uint64_t kMaxPrebakeLogBytes = 1ull << 20;
    constexpr UINT kPrebakeStopped = 0xC000013Au; // the exit code of a bake the launcher ends (as Ctrl+C)
    constexpr UINT kPrebakeRetryMs = 15000u;      // after a bake ended for a game the launcher did not start
    constexpr UINT kPrebakeGamePollMs = 5000u;    // the cache's size on the page while the launcher's game runs

    // The settings toa.exe takes from the environment before toa.ini (src/main.cpp): set, they win over the page.
    constexpr const char *kOverrides[] = {"TOA_ISO",          "PS2X_GS_SCALE",   "PS2X_PCSX2_VSYNC",
                                          "PS2X_ASPECT",      "PS2X_PCSX2_FXAA", "PS2X_PCSX2_ANISOTROPY",
                                          "PS2X_SHOW_FPS",    "PS2X_GS_RENDERER", "PS2X_AUDIO_MUTE", "PS2X_AUDIO_VOL_MUSIC", "PS2X_AUDIO_VOL_EFFECTS", "PS2X_AUDIO_VOL_VOICE", "PS2X_AUDIO_VOL_MOVIE",
                                          "PS2X_FAST_LOAD", "PS2X_SKIP_INTRO", "PS2X_EXTRA_ARTES", "PS2X_L2_SWITCH", "PS2X_STICK_ZONE", "PS2X_BATTLE_SUBS", "TOA_AUTO_TEXT", "TOA_AUTOSAVE_ICON", "PS2X_SPU2_INTERP",
                                          "PS2X_ADX_RESAMPLE", "PS2X_PAD1", "PS2X_FRAME_RATE", "PS2X_FIELD_60",
                                          "PS2X_FF_MODE", "PS2X_FF_KEY", "PS2X_FF_PAD", "PS2X_MOUSE_CAMERA", "PS2X_MOUSE_SPEED",
                                          "PS2X_BUTTON_ICONS", "PS2X_NATIVE_ANISOTROPY",
                                          "PS2X_NATIVE_HD_TEXT", "PS2X_NATIVE_TEX_FILTER",
                                          "PS2X_NATIVE_TEX_UPSCALE", "PS2X_NATIVE_HD_ICONS", "PS2X_PCSX2_TEXTURES",
                                          "PS2X_PCSX2_TEXTURE_PRECACHE", "PS2X_PCSX2_TEXTURE_DUMP",
                                          "PS2X_NATIVE_TEXTURE_PACK", "PS2X_WIDESCREEN"};

    struct Game
    {
        HANDLE process = nullptr;
        DWORD pid = 0;
        std::thread reader;
        ULONGLONG startedTick = 0;
        bool stoppedByUser = false;
        std::atomic<ULONGLONG> stopTick{0}; // when the player's Stop ended the process (0: not stopped); the footer's times
        std::mutex mutex; // pending, dropped, tail: filled by the reader thread
        std::deque<std::string> pending;
        size_t dropped = 0;
        std::deque<std::string> tail;
    };

    // The AI texture bake (toa.exe --prebake-textures): one at a time, at idle priority, while the launcher's window is
    // open and no game runs. Its "prebake ..." lines go to the page (prebake.h).
    struct Prebake
    {
        HANDLE process = nullptr;
        std::atomic<DWORD> pid{0}; // read by otherGameProcess() on worker threads
        HANDLE job = nullptr;      // kills the bake with the launcher, also when the launcher itself is killed
        std::thread reader;
        bool paused = false;       // [Launcher] PrebakePaused: the player's Pause, kept across starts
        std::string result;        // how the last run ended by itself (prebake::resultOf); empty: none, or it was stopped
        std::string stopWhy;       // why the launcher stopped the current run (its log's last line); guarded by mutex
        DWORD code = 0;            // its exit code
        std::string error;         // the launcher's own reason (toa.exe did not start)
        ULONGLONG retryAt = 0;     // result "game": not before this tick
        std::mutex mutex;          // run and lines: the reader thread writes lines
        unsigned run = 0;          // counts starts; the lines and the exit of an older run are dropped
        std::string lines[prebake::kKinds]; // the run's last start, scope, progress and end line
        // A bake that goes on without the launcher (toa.exe --prebake-textures --background, started when the launcher
        // closed): seen through its progress file; the launcher shows it and never starts a second one.
        std::atomic<DWORD> backgroundPid{0}; // also skipped by otherGameProcess() (it is not a game)
        std::string backgroundState;         // running | paused-game | paused-user | paused-battery
        std::string backgroundLines[prebake::kKinds];
        bool backgroundStopAsked = false;    // the launcher wrote "stop" (pause, update, mode off): not the player's Stop
    };

    struct App
    {
        HINSTANCE instance = nullptr;
        HWND window = nullptr;
        std::vector<toa::game_icon::Image> discIcons; // Mieu from the player's disc (src/game_icon.h); empty = the exe's own icon
        std::vector<HICON> discIconHandles;           // the icons made from them, destroyed when they are replaced
        fs::path exeDir;
        bool playOnly = false;
        bool managedPlay = false;
        int playStatus = 0;
        bool uiStarted = false;
        pagewatch::Watch watch;
        unsigned browserRun = 0;       // counts the browsers; what an older one still reports is dropped
        HANDLE browser = nullptr;      // the process of this launcher's browser (kept open, so its number cannot be given to another)
        bool browserSeenEnded = false; // the last tick already saw it ended
        bool gaveUp = false;           // no new browser by itself any more: the player is asked
        int modal = 0;                 // open dialogs of the launcher: they hold up the page's messages
        Value heldSettings;            // changes the page has shown but not saved yet (cmdHoldSettings)
        Com<ICoreWebView2Environment> environment;
        Com<ICoreWebView2Controller> controller;
        Com<ICoreWebView2> webview;
        Game game;
        Prebake prebake;
        std::atomic<bool> busy{false}; // a file job (backup, restore, ...) runs on a worker thread
        bool quitConfirmed = false;
        bool closeAsked = false; // the page shows its "close anyway?" dialog
        std::string theme = "system";
        std::string page = "play"; // the open page (cmdPage)
        toa::look::Colours colours = toa::look::colours("light", "play", false); // applyTheme
        Value lastRun; // how the last game run ended
        std::wstring capturePath;
        // The game's files taken from the disc image into disc\ (extractDiscFiles on a worker thread).
        struct Extraction
        {
            bool running = false;
            int done = 0; // files finished
            int total = 0;
            std::string name;  // the file being written
            std::string error; // of the last run; empty when it worked or none ran
            fs::path iso;      // the image of the last run
        };
        std::mutex extractMutex;
        Extraction extraction;
        // Updates from GitHub releases (update.h): one check or install at a time.
        std::atomic<bool> updateRunning{false};
        std::atomic<bool> installing{false};
        std::atomic<bool> closeAfterInstall{false}; // the window was closed while the install replaced files
        std::atomic<bool> cleaning{false};          // the last install's leftovers are being cleaned up (or put back)
        update::Progress updateProgress;
        bool updated = false; // started with --updated (the old launcher's restart after an install)
        bool quiver = false;  // Quiver installed this copy and updates it (quiver.h): no check, no install here
        HANDLE single = nullptr; // the one-launcher mutex, released for the restart
    };
    App g;

    // ---- Paths and facts ------------------------------------------------------------------------------------------

    fs::path iniPath() { return g.exeDir / L"toa.ini"; }
    // The release of the chosen disc image (release.h): set by discStatus, read by the paths below. USA until a
    // Japanese image is chosen.
    std::atomic<const Release *> g_release{&usaRelease()};
    const Release &release() { return *g_release.load(); }
    fs::path gameExe() { return g.exeDir / (widen(release().game) + L".exe"); }
    fs::path cardsDir() { return g.exeDir / widen(release().cardFolder); } // memcards | memcards-jp
    fs::path logsDir() { return g.exeDir / L"logs"; }
    fs::path uiDir() { return g.exeDir / L"launcher-ui"; }
    fs::path artDir() { return g.exeDir / L"launcher-art"; }

    std::string environmentValue(const char *name)
    {
        const wchar_t *value = _wgetenv(widen(name).c_str());
        return value ? narrow(value) : std::string();
    }

    // The folder toa.exe keeps its caches in (gs_pcsx2_backend.cpp, src/main.cpp): PS2X_DATA_DIR, else its own folder.
    fs::path dataDir()
    {
        const std::string dir = environmentValue("PS2X_DATA_DIR");
        return dir.empty() ? g.exeDir : pathFromUtf8(dir);
    }

    // The texture cache (src/main.cpp): the network's pictures; baked\ holds what the bake made.
    fs::path texCache() { return dataDir() / L"texcache"; }

    // The player's own .pnach files (cheats-1211, src/cheats.cpp): toa.exe reads them from here.
    fs::path cheatsDir() { return dataDir() / L"cheats"; }

    // The PCSX2 GS texture pack folder toa.exe reads by default (gs_pcsx2_backend.cpp): a fixed path, never one from toa.ini.
    fs::path texPackDir() { return dataDir() / L"textures" / widen(release().serial) / L"replacements"; }

    // toa.exe's files in the texture cache (src/render/gs_tex_prebake.h): the running bake's progress, written whole
    // ("state=<state> pid=<pid>" and its last line of each kind), and the launcher's requests to a background bake.
    constexpr const wchar_t *kPrebakeProgressFile = L"prebake-progress.txt";
    constexpr const wchar_t *kPrebakeControlFile = L"prebake-control.txt";

    struct BakeProgress
    {
        std::string state; // empty: no file
        DWORD pid = 0;
        std::string lines[prebake::kKinds];
    };

    BakeProgress readBakeProgress()
    {
        BakeProgress progress;
        std::ifstream file(texCache() / kPrebakeProgressFile, std::ios::binary);
        std::string line;
        if (!file || !std::getline(file, line) || line.compare(0, 6, "state=") != 0)
            return progress;
        const size_t space = line.find(" pid=");
        if (space == std::string::npos)
            return progress;
        progress.state = line.substr(6, space - 6);
        progress.pid = static_cast<DWORD>(std::strtoul(line.c_str() + space + 5, nullptr, 10));
        for (int count = 0; count < 8 && std::getline(file, line); ++count)
        {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            const int kind = prebake::lineKind(line);
            if (kind != prebake::kNone && line.size() <= 1024)
                progress.lines[kind] = line;
        }
        return progress;
    }

    std::string lowerPath(const fs::path &path);

    // The pid of a background bake when that process is alive and is this folder's toa.exe, else 0 (the launcher's own
    // bake writes the same file).
    DWORD liveBakePid(const BakeProgress &progress)
    {
        if (!progress.pid || progress.state.empty() || progress.state == "ended" || progress.pid == g.prebake.pid)
            return 0;
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, progress.pid);
        if (!process)
            return 0;
        bool live = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
        if (live)
        {
            wchar_t image[MAX_PATH * 4];
            DWORD size = static_cast<DWORD>(std::size(image));
            live = QueryFullProcessImageNameW(process, 0, image, &size) && lowerPath(fs::path(std::wstring(image, size))) == lowerPath(gameExe());
        }
        CloseHandle(process);
        return live ? progress.pid : 0;
    }

    // Asks a background bake to stop, pause or resume (it reads the file every 250 ms); the serial makes the same word
    // written again a new request. Written whole (temp + rename).
    void writeBakeControl(const char *word)
    {
        static unsigned serial = 0;
        const fs::path to = texCache() / kPrebakeControlFile, tmp = texCache() / L"prebake-control.tmp";
        {
            std::ofstream file(tmp, std::ios::binary | std::ios::trunc);
            if (!file)
                return;
            file << word << ' ' << ++serial << ' ' << GetTickCount64() << '\n';
            if (!file.flush())
                return;
        }
        MoveFileExW(tmp.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING);
    }

    // Where toa.exe keeps PCSX2's shader cache: shadercache\ in the data folder.
    // A shadercache_pcsx2\ from before 0.1.0 is renamed once, as toa.exe does; when the rename fails it stays in use.
    fs::path shaderCache()
    {
        const fs::path base = dataDir();
        const fs::path cache = base / L"shadercache", old = base / L"shadercache_pcsx2";
        if (!fileInfo(cache).exists && fileInfo(old).directory && !moveFile(old, cache, false))
            return old;
        return cache;
    }

    std::string lowerPath(const fs::path &path)
    {
        std::wstring text = path.native();
        CharLowerBuffW(text.data(), static_cast<DWORD>(text.size()));
        return narrow(text);
    }

    // A toa.exe from this folder that the launcher did not start (a second copy would share the memory card).
    DWORD otherGameProcess()
    {
        const std::string wanted = lowerPath(gameExe());
        // A background bake is not a game (read here too: worker threads ask before the launcher has looked).
        DWORD bakePid = g.prebake.backgroundPid;
        if (!bakePid)
            bakePid = liveBakePid(readBakeProgress());
        HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snapshot == INVALID_HANDLE_VALUE)
            return 0;
        DWORD found = 0;
        PROCESSENTRY32W entry{};
        entry.dwSize = sizeof(entry);
        for (BOOL more = Process32FirstW(snapshot, &entry); more && !found; more = Process32NextW(snapshot, &entry))
        {
            if (_wcsicmp(entry.szExeFile, gameExe().filename().c_str()) != 0 || entry.th32ProcessID == g.game.pid ||
                entry.th32ProcessID == g.prebake.pid || entry.th32ProcessID == bakePid)
                continue;
            HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID);
            if (!process)
                continue;
            wchar_t image[MAX_PATH * 4];
            DWORD size = static_cast<DWORD>(std::size(image));
            if (QueryFullProcessImageNameW(process, 0, image, &size) && lowerPath(fs::path(std::wstring(image, size))) == wanted)
                found = entry.th32ProcessID;
            CloseHandle(process);
        }
        CloseHandle(snapshot);
        return found;
    }

    bool gameRunning() { return g.game.process != nullptr; }

    // Why the saves cannot be touched right now, or empty.
    std::string savesLocked()
    {
        if (gameRunning())
            return "Close the game first: it may be writing the memory card.";
        if (const DWORD pid = otherGameProcess())
            return "toa.exe is running (process " + std::to_string(pid) + "): close it first.";
        return {};
    }

    // ---- Messages to the page -------------------------------------------------------------------------------------

    void postToPage(const std::string &message)
    {
        if (g.webview && FAILED(g.webview->PostWebMessageAsJson(widen(message).c_str())))
            // The page shows it when it cannot start (bridge.js).
            g.webview->PostWebMessageAsJson(L"{\"fault\":\"a message to the page was refused\"}");
    }

    void reply(double id, Value result)
    {
        Value message = Value::object();
        message.set("id", id).set("ok", true).set("result", std::move(result));
        postToPage(json::dump(message));
    }

    void fail(double id, const std::string &error)
    {
        Value message = Value::object();
        message.set("id", id).set("ok", false).set("error", error);
        postToPage(json::dump(message));
    }

    void emit(const char *event, Value data)
    {
        Value message = Value::object();
        message.set("event", event).set("data", std::move(data));
        postToPage(json::dump(message));
    }

    // The launcher's own message box; while it is open the page's messages wait.
    int ask(const std::wstring &text, UINT flags)
    {
        ++g.modal;
        const int answer = MessageBoxW(g.window, text.c_str(), kTitle, flags);
        --g.modal;
        return answer;
    }

    std::string prebakeHold();
    Value prebakeStatus(const std::string &hold);
    void prebakeSync();

    // A file job on a worker thread, so the window keeps answering; the reply comes back through WM_APP_POST. Jobs
    // that write (backup, restore, ...) run one at a time; reading ones (lists, sizes) run beside them.
    void runJob(double id, std::function<Value(std::string &error)> job, bool writes = true)
    {
        if (writes && g.busy.exchange(true))
        {
            fail(id, "Another file operation is still running.");
            return;
        }
        std::thread([id, writes, job = std::move(job)]
        {
            std::string error;
            Value result;
            try
            {
                result = job(error);
            }
            catch (const std::exception &e)
            {
                error = e.what();
            }
            Value message = Value::object();
            message.set("id", id).set("ok", error.empty());
            if (error.empty())
                message.set("result", std::move(result));
            else
                message.set("error", error);
            if (writes)
                g.busy = false;
            auto *text = new std::string(json::dump(message));
            if (!PostMessageW(g.window, WM_APP_POST, 0, reinterpret_cast<LPARAM>(text)))
                delete text;
        }).detach();
    }

    // ---- Theme ----------------------------------------------------------------------------------------------------

    bool systemDark()
    {
        DWORD light = 1;
        DWORD size = sizeof(light);
        RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size);
        return light == 0;
    }

    COLORREF colourRef(std::uint32_t rgb)
    {
        return RGB(rgb >> 16 & 0xFF, rgb >> 8 & 0xFF, rgb & 0xFF);
    }

    void applyTheme()
    {
        g.colours = toa::look::colours(g.theme, g.page, systemDark());
        if (!g.window)
            return;
        const BOOL dark = g.colours.dark;
        DwmSetWindowAttribute(g.window, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
        // Windows 11: the title bar in the page's surface colour (ignored by Windows 10).
        const COLORREF caption = colourRef(g.colours.surface);
        const COLORREF text = colourRef(g.colours.onSurface);
        DwmSetWindowAttribute(g.window, DWMWA_CAPTION_COLOR, &caption, sizeof(caption));
        DwmSetWindowAttribute(g.window, DWMWA_TEXT_COLOR, &text, sizeof(text));
        if (const auto controller2 = g.controller.as<ICoreWebView2Controller2>())
        {
            controller2->put_DefaultBackgroundColor({255, GetRValue(caption), GetGValue(caption), GetBValue(caption)});
        }
        InvalidateRect(g.window, nullptr, TRUE);
    }

    // ---- Settings and disc ----------------------------------------------------------------------------------------

    std::string settingValue(const config::Loaded &ini, const char *section, const char *key, const char *fallback)
    {
        const auto found = ini.values.find(section);
        if (found != ini.values.end())
            if (const auto value = found->second.find(key); value != found->second.end())
                return value->second;
        return fallback;
    }

    struct IsoChoice
    {
        fs::path path;
        std::string source; // "environment", "toa.ini" or "default"
    };

    // The image toa.exe will read, in its order: TOA_ISO, [Game] Iso, then next to the repository.
    IsoChoice effectiveIso(const config::Loaded &ini)
    {
        if (const std::string env = environmentValue("TOA_ISO"); !env.empty())
            return {pathFromUtf8(env), "environment"};
        if (const std::string iso = settingValue(ini, "Game", "Iso", ""); !iso.empty())
            return {pathFromUtf8(iso), "toa.ini"};
        const fs::path disc = findDiscFolder(g.exeDir);
        if (!disc.empty())
            return {disc.parent_path().parent_path() / pathFromUtf8(kDefaultIso), "default"};
        return {};
    }

    Value discStatus(const config::Loaded &ini)
    {
        const IsoChoice iso = effectiveIso(ini);
        // The image decides the release first: the program, the game files folder and the data folders follow it.
        const DiscInfo disc = iso.path.empty() ? DiscInfo{} : inspectDisc(iso.path);
        const Release *chosen = releaseForSerial(disc.serial);
        if (chosen)
            g_release.store(chosen);
        const fs::path discFolder = findReleaseDiscFolder(release(), g.exeDir);
        Value status = Value::object();
        status.set("release", Value::object()
                                  .set("id", release().id)
                                  .set("label", release().label)
                                  .set("serial", release().serial)
                                  .set("game", std::string(release().game) + ".exe")
                                  .set("cardFolder", release().cardFolder));
        status.set("iso", utf8(iso.path)).set("source", iso.source);
        status.set("gameExe", fileInfo(gameExe()).exists);
        status.set("discFolder", utf8(discFolder));
        {
            std::lock_guard<std::mutex> lock(g.extractMutex);
            const App::Extraction &run = g.extraction;
            status.set("extract", Value::object()
                                      .set("running", run.running)
                                      .set("done", run.done)
                                      .set("total", run.total)
                                      .set("name", run.name)
                                      .set("error", run.error));
        }
        if (iso.path.empty())
        {
            status.set("exists", false).set("ok", false).set("error", "No disc image chosen.");
            return status;
        }
        status.set("exists", disc.exists).set("size", disc.size).set("serial", disc.serial).set("volume", disc.volume);
        std::string error = disc.error;
        if (error.empty() && !chosen)
            error = "This is " + disc.serial + ". The port runs " + supportedReleases() + ".";
        status.set("ok", error.empty()).set("error", error);
        // A disc folder taken from another image (the player picked another one since): extracted again from this one
        // (startExtraction with replace; Play waits as for a first extraction). Never a TOA_DISC folder or one found
        // outside the launcher's own folder.
        if (error.empty() && environmentValue("TOA_DISC").empty())
        {
            const fs::path found = pathFromUtf8(status["discFolder"].string());
            std::error_code same;
            // USA only: discFolderState knows the USA files (the launcher builds with the USA table).
            if (&release() == &usaRelease() && !found.empty() && fs::equivalent(found, g.exeDir / "disc", same) &&
                discFolderState(iso.path, found) == DiscFolderState::Stale)
                status.set("discFolder", std::string()).set("stale", true);
        }
        return status;
    }

    // A message for the page from a worker thread (through WM_APP_POST, like runJob's replies).
    void emitFromWorker(const char *event, Value data)
    {
        Value message = Value::object();
        message.set("event", event).set("data", std::move(data));
        auto *text = new std::string(json::dump(message));
        if (!PostMessageW(g.window, WM_APP_POST, 0, reinterpret_cast<LPARAM>(text)))
            delete text;
    }

    void extractProgress(void *, int index, int count, const char *name)
    {
        {
            std::lock_guard<std::mutex> lock(g.extractMutex);
            g.extraction.done = index;
            g.extraction.total = count;
            g.extraction.name = name;
        }
        emitFromWorker("discExtract", Value::object().set("running", true).set("done", index).set("total", count).set("name", name));
    }

    // The game's files come from the player's own image: when the chosen image is the USA disc and no disc\ folder is
    // found, they are written to disc\ next to the launcher on a worker thread (the page shows file n of 11, then
    // Game files). A failed run is not repeated for the same image unless `retry` (a new image, or Try again).
    bool startExtraction(const Value &status, bool retry)
    {
        if (!status["ok"].boolean() || !status["discFolder"].string().empty())
            return false;
        const fs::path iso = pathFromUtf8(status["iso"].string());
        const bool replace = status["stale"].boolean();
        {
            std::lock_guard<std::mutex> lock(g.extractMutex);
            App::Extraction &run = g.extraction;
            if (run.running || (!retry && !run.error.empty() && run.iso == iso))
                return false;
            run = {};
            run.running = true;
            run.total = static_cast<int>(release().fileCount);
            run.iso = iso;
        }
        const Release &r = release();
        std::thread([iso, replace, &r]
        {
            ExtractResult result;
            try
            {
                result = extractDiscFiles(iso, g.exeDir / r.discFolder, r.files, r.fileCount, extractProgress, nullptr, replace);
            }
            catch (const std::exception &e)
            {
                result.ok = false;
                result.error = std::string("The game's files could not be extracted: ") + e.what();
            }
            {
                std::lock_guard<std::mutex> lock(g.extractMutex);
                g.extraction.running = false;
                g.extraction.done = result.ok ? g.extraction.total : g.extraction.done;
                g.extraction.name.clear();
                g.extraction.error = result.ok ? std::string() : result.error;
            }
            emitFromWorker("discExtract", Value::object().set("running", false).set("ok", result.ok).set("error", result.error));
            PostMessageW(g.window, WM_APP_PREBAKE_SYNC, 0, 0); // the bake waits for the game's files
        }).detach();
        return true;
    }

    // discStatus, after starting the extraction when it is due (so the reply already says it runs).
    Value discStatusChecked(const config::Loaded &ini, bool retry = false)
    {
        Value status = discStatus(ini);
        if (startExtraction(status, retry))
            status = discStatus(ini);
        return status;
    }

    Value statesJson()
    {
        Value list = Value::array();
        for (const saves::StateFile &state : saves::listStates(g.exeDir))
        {
            Value item = Value::object();
            item.set("name", state.name).set("bytes", state.bytes).set("modified", state.modifiedMs);
            list.push(std::move(item));
        }
        return list;
    }

    Value padJson(const config::Loaded &ini, bool defaults)
    {
        Value pad = Value::object();
        const auto section = ini.values.find("Pad1");
        for (const auto &[key, fallback] : config::padDefaults())
        {
            if (std::find(config::padButtons().begin(), config::padButtons().end(), key) == config::padButtons().end())
                continue;
            std::string value = fallback;
            if (!defaults && section != ini.values.end())
            {
                const auto found = section->second.find(key);
                // With [Pad1] in the file, a missing key is unbound for toa.exe.
                value = found != section->second.end() ? found->second : std::string();
            }
            pad.set(key, value);
        }
        return pad;
    }

    Value artJson()
    {
        Value list = Value::array();
        std::error_code ec;
        for (fs::directory_iterator it(artDir(), ec), end; !ec && it != end && list.items().size() < 64u; it.increment(ec))
        {
            const std::string name = utf8(it->path().filename());
            std::string extension = lowerPath(it->path().extension());
            if (validFileName(name) && (extension == ".png" || extension == ".jpg" || extension == ".jpeg" || extension == ".webp"))
                list.push(name);
        }
        return list;
    }

    // The monitor the launcher window is on, and what "Auto (monitor)" would pick there (src/display_auto.h, the same formulas as
    // toa.exe, which looks at the primary monitor: the two agree on one monitor; on several the page says so).
    Value displayJson()
    {
        const toa::display_auto::Resolved resolved = toa::display_auto::resolve(toa::display_auto::detectMonitor(g.window));
        Value display = Value::object();
        display.set("ok", resolved.monitor.ok);
        if (resolved.monitor.ok)
        {
            display.set("width", resolved.monitor.width).set("height", resolved.monitor.height);
            display.set("hz", resolved.monitor.hz);
            display.set("scale", resolved.scale).set("frameRate", resolved.frameRate);
        }
        return display;
    }

    // The settings as the pages show them (init, and settings: toa.ini again after the game's own panel wrote it).
    Value settingsJson(const config::Loaded &ini)
    {
        Value settings = Value::object();
        for (const config::Setting &setting : config::settings())
            settings.set(std::string(setting.section) + "." + setting.key, settingValue(ini, setting.section, setting.key, setting.fallback));
        // Display mode: [Display] Mode wins; without it the old Fullscreen=1 reads as borderless (toa.exe does the same).
        if (!ini.values.count("Display") || !ini.values.at("Display").count("Mode"))
            if (settingValue(ini, "Display", "Fullscreen", "0") == "1")
                settings.set("Display.Mode", std::string("borderless"));
        return settings;
    }

    Value initJson()
    {
        const config::Loaded ini = config::load(iniPath());
        Value settings = settingsJson(ini);
        Value defaults = Value::object();
        for (const config::Setting &setting : config::settings())
            defaults.set(std::string(setting.section) + "." + setting.key, setting.fallback);
        Value rejected = Value::array();
        for (const std::string &entry : ini.rejected)
            rejected.push(entry);
        Value overrides = Value::array();
        for (const char *name : kOverrides)
            if (!environmentValue(name).empty())
                overrides.push(name);
        CoString version;
        GetAvailableCoreWebView2BrowserVersionString(nullptr, version.put());

        Value init = Value::object();
        init.set("version", kVersion).set("webview", narrow(version.get()));
        if (!recomp::managed())
            init.set("updated", g.updated).set("installing", g.installing.load()).set("updatesReady", update::configured());
        if (g.quiver && !recomp::managed())
            init.set("updatesBy", std::string("quiver"));
        init.set("exeDir", utf8(g.exeDir)).set("ini", utf8(iniPath()));
        init.set("settings", std::move(settings)).set("defaults", std::move(defaults));
        init.set("pad", padJson(ini, false)).set("padDefaults", padJson(ini, true));
        init.set("rejected", std::move(rejected)).set("iniError", ini.error);
        init.set("overrides", std::move(overrides));
        init.set("display", displayJson());
        init.set("disc", discStatusChecked(ini)).set("states", statesJson());
        init.set("running", gameRunning()).set("art", artJson());
        init.set("lastRun", g.lastRun);
        // The processor check toa runs at its own start (src/cpu_check.h): the Play page says it before Play.
        {
            const unsigned missing = toa::cpu::check();
            init.set("cpu", Value::object().set("ok", missing == toa::cpu::kNone).set("message", toa::cpu::message(missing)));
        }
        init.set("prebake", prebakeStatus(prebakeHold()));
        if (!g.capturePath.empty())
        {
            Value test = Value::object();
            test.set("page", environmentValue("TOA_LAUNCHER_PAGE")).set("theme", environmentValue("TOA_LAUNCHER_THEME"));
            init.set("test", std::move(test));
        }
        return init;
    }

    void applyDiscIcon(const fs::path &iso);

    // A dropped or chosen image becomes [Game] Iso when it is the right disc.
    Value useIso(const fs::path &path)
    {
        Value result = Value::object();
        const DiscInfo disc = inspectDisc(path);
        std::string error = disc.error;
        if (error.empty() && !releaseForSerial(disc.serial))
            error = "This is " + disc.serial + ". The port runs " + supportedReleases() + ".";
        if (error.empty() && !config::validSetting("Game", "Iso", utf8(path)))
            error = "The path cannot be stored in toa.ini (it must be absolute, at most 1024 bytes, without \").";
        if (error.empty() && !config::save(iniPath(), {{"Game", "Iso", utf8(path)}}, error))
            error = "toa.ini could not be written: " + error;
        if (error.empty())
            applyDiscIcon(path);
        result.set("accepted", error.empty()).set("error", error).set("path", utf8(path));
        result.set("disc", discStatusChecked(config::load(iniPath()), error.empty()));
        if (error.empty())
        {
            g.prebake.result.clear(); // a bake that stopped on the old image tries the new one
            g.prebake.error.clear();
            prebakeSync();
        }
        return result;
    }

    // ---- The game process -----------------------------------------------------------------------------------------

    void pushLine(std::string line)
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.size() > kMaxLineBytes)
            line.resize(kMaxLineBytes);
        line = bytesToUtf8(line);
        std::lock_guard<std::mutex> lock(g.game.mutex);
        g.game.tail.push_back(line);
        if (g.game.tail.size() > kMaxTailLines)
            g.game.tail.pop_front();
        g.game.pending.push_back(std::move(line));
        if (g.game.pending.size() > kMaxPendingLines)
        {
            g.game.pending.pop_front(); // the page is behind: drop the oldest, never block toa.exe's output
            ++g.game.dropped;
        }
    }

    void writeAll(HANDLE file, const std::string &text)
    {
        DWORD written = 0;
        if (file)
            WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    }

    // One line in logs\launcher.log: what went wrong in the launcher itself (last_run.log is the game's). At 256 KB it starts again.
    void logLauncher(const std::string &text)
    {
        std::error_code ec;
        fs::create_directories(logsDir(), ec);
        const fs::path path = logsDir() / L"launcher.log";
        const auto size = fs::file_size(path, ec);
        HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                                  !ec && size > (256u << 10) ? CREATE_ALWAYS : OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE)
            return;
        char head[64];
        SYSTEMTIME now{};
        GetLocalTime(&now);
        std::snprintf(head, sizeof(head), "[toa_launcher %s] %04u-%02u-%02u %02u:%02u:%02u ", kVersion, now.wYear, now.wMonth, now.wDay,
                      now.wHour, now.wMinute, now.wSecond);
        writeAll(file, head + text + "\r\n");
        CloseHandle(file);
    }

    // Reads toa.exe's output until it closes, into logs\last_run.log and the page's queue, then reports the end.
    // The pipe closes when the last handle to its write end goes; that is toa.exe's own, unless another program holds
    // a copy. So a watcher waits on our process handle: once toa.exe has ended and the pipe is still open 2 s later,
    // it cancels the read (only this thread's own ReadFile), and the end is reported anyway.
    void readerMain(HANDLE pipe, HANDLE log, HANDLE process)
    {
        HANDLE self = nullptr;
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &self, 0, FALSE, DUPLICATE_SAME_ACCESS);
        std::atomic<bool> readDone{false};
        std::atomic<bool> cancelled{false};
        std::atomic<ULONGLONG> endTick{0};
        const auto watch = [&] {
            if (WaitForSingleObject(process, INFINITE) != WAIT_OBJECT_0)
                return;
            endTick = GetTickCount64();
            const ULONGLONG giveUp = endTick + 2000u;
            while (!readDone)
            {
                if (GetTickCount64() >= giveUp && self)
                {
                    cancelled = true;
                    CancelSynchronousIo(self); // fails harmlessly (ERROR_NOT_FOUND) between two reads: tried again
                }
                Sleep(50);
            }
        };
        std::thread watcher;
        try
        {
            watcher = std::thread(watch);
        }
        catch (const std::system_error &)
        {
            // no watcher: the end is reported when the pipe closes, as before
        }
        uint64_t logged = 0;
        std::string partial;
        std::vector<char> buffer(16384);
        for (;;)
        {
            DWORD got = 0;
            if (cancelled || !ReadFile(pipe, buffer.data(), static_cast<DWORD>(buffer.size()), &got, nullptr) || got == 0)
                break; // ERROR_BROKEN_PIPE: toa.exe has exited; ERROR_OPERATION_ABORTED: the watcher gave up on the pipe
            if (logged < kMaxLogBytes)
            {
                writeAll(log, std::string(buffer.data(), got));
                logged += got;
                if (logged >= kMaxLogBytes)
                    writeAll(log, "\r\n[toa_launcher] the log stops here (64 MB)\r\n");
            }
            partial.append(buffer.data(), got);
            size_t start = 0;
            for (size_t end; (end = partial.find('\n', start)) != std::string::npos; start = end + 1u)
                pushLine(partial.substr(start, end - start));
            partial.erase(0, start);
            if (partial.size() > kMaxLineBytes * 4u)
            {
                pushLine(partial);
                partial.clear();
            }
        }
        const ULONGLONG pipeTick = GetTickCount64();
        if (!partial.empty())
            pushLine(partial);
        WaitForSingleObject(process, INFINITE);
        readDone = true;
        if (watcher.joinable())
            watcher.join();
        if (self)
            CloseHandle(self);
        DWORD code = 0;
        GetExitCodeProcess(process, &code);
        char footer[256];
        int n = std::snprintf(footer, sizeof(footer), "\r\n[toa_launcher] toa.exe ended with code %lu (0x%08lX)", code, code);
        const ULONGLONG stop = g.game.stopTick;
        if (stop && n > 0 && n < static_cast<int>(sizeof(footer)))
        {
            const auto after = [stop](ULONGLONG tick) { return tick > stop ? static_cast<unsigned long long>(tick - stop) : 0ull; };
            n += std::snprintf(footer + n, sizeof(footer) - n, "; Stop -> process end %llu ms, output closed %llu ms",
                               after(endTick ? endTick.load() : pipeTick), after(pipeTick));
        }
        if (cancelled && n > 0 && n < static_cast<int>(sizeof(footer)))
            n += std::snprintf(footer + n, sizeof(footer) - n, "; its output stayed open after it ended (reading stopped)");
        if (n > 0 && n < static_cast<int>(sizeof(footer)))
            std::snprintf(footer + n, sizeof(footer) - n, "\r\n");
        writeAll(log, footer);
        CloseHandle(pipe);
        if (log)
            CloseHandle(log);
        PostMessageW(g.window, WM_APP_EXITED, code, 0);
    }

    void flushLog()
    {
        Value lines = Value::array();
        size_t dropped = 0;
        {
            std::lock_guard<std::mutex> lock(g.game.mutex);
            for (size_t i = 0; i < 400u && !g.game.pending.empty(); ++i)
            {
                lines.push(std::move(g.game.pending.front()));
                g.game.pending.pop_front();
            }
            dropped = std::exchange(g.game.dropped, 0u);
        }
        if (lines.items().empty() && dropped == 0)
            return;
        Value data = Value::object();
        data.set("lines", std::move(lines)).set("dropped", dropped);
        emit("log", std::move(data));
    }

    // A child of the launcher: toa.exe with `arguments`, in the launcher's folder, without a console window; its standard
    // output and error go to a pipe (readEnd, for a reader thread), its input is NUL, and no other handle of the
    // launcher goes to it. info.hThread is the caller's to close.
    bool startChild(const std::wstring &arguments, DWORD flags, const char *what, PROCESS_INFORMATION &info, HANDLE &readEnd,
                    std::string &error)
    {
        SECURITY_ATTRIBUTES inheritable{sizeof(inheritable), nullptr, TRUE};
        HANDLE writeEnd = nullptr;
        readEnd = nullptr;
        if (!CreatePipe(&readEnd, &writeEnd, &inheritable, 1u << 16))
        {
            error = std::string("No pipe for ") + what + "'s output: " + systemMessage(GetLastError());
            readEnd = nullptr;
            return false;
        }
        SetHandleInformation(readEnd, HANDLE_FLAG_INHERIT, 0);
        HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable, OPEN_EXISTING,
                                 0, nullptr);
        // Only these two handles go to toa.exe.
        HANDLE inherit[2] = {writeEnd, nul};
        SIZE_T attributeSize = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeSize);
        std::vector<unsigned char> attributeBuffer(attributeSize);
        auto *attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributeBuffer.data());
        const bool attributesOk = InitializeProcThreadAttributeList(attributes, 1, 0, &attributeSize) &&
                                  UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit,
                                                            nul == INVALID_HANDLE_VALUE ? sizeof(HANDLE) : sizeof(inherit),
                                                            nullptr, nullptr);
        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup.StartupInfo.hStdInput = nul == INVALID_HANDLE_VALUE ? nullptr : nul;
        startup.StartupInfo.hStdOutput = writeEnd;
        startup.StartupInfo.hStdError = writeEnd;
        startup.lpAttributeList = attributesOk ? attributes : nullptr;

        const std::wstring exe = gameExe().native();
        std::wstring commandLine = L"\"" + exe + L"\"" + arguments;
        info = {};
        const BOOL started = CreateProcessW(exe.c_str(), commandLine.data(), nullptr, nullptr, TRUE,
                                            CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | flags |
                                                (attributesOk ? EXTENDED_STARTUPINFO_PRESENT : 0),
                                            nullptr, g.exeDir.c_str(), &startup.StartupInfo, &info);
        const DWORD startError = GetLastError();
        if (attributesOk)
            DeleteProcThreadAttributeList(attributes);
        CloseHandle(writeEnd);
        if (nul != INVALID_HANDLE_VALUE)
            CloseHandle(nul);
        if (!started)
        {
            error = "toa.exe did not start: " + systemMessage(startError);
            CloseHandle(readEnd);
            readEnd = nullptr;
            return false;
        }
        return true;
    }

    void stopPrebake(DWORD waitMs = 5000, const char *why = "the launcher closed");

    bool startGame(bool resume, const std::string &state, std::string &error)
    {
        // The processor check toa runs at its start (src/cpu_check.h): every way to start (Play, a resume, the command
        // line, another instance) stops here with the same text.
        if (std::string cpu = toa::cpu::message(toa::cpu::check()); !cpu.empty())
        {
            error = std::move(cpu);
            return false;
        }
        if (gameRunning())
        {
            error = "The game is already running.";
            return false;
        }
        if (g.busy)
        {
            error = "Wait until the file operation has finished.";
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(g.extractMutex); // the game's files are being copied (or swapped)
            if (g.extraction.running)
            {
                error = "Wait until the game's files are copied from the disc image.";
                return false;
            }
        }
        if (!fileInfo(gameExe()).exists)
        {
            error = utf8(gameExe().filename()) + " is missing: it belongs next to toa_launcher.exe (" + utf8(g.exeDir) + ").";
            return false;
        }
        if (const DWORD pid = otherGameProcess())
        {
            error = "toa.exe is already running (process " + std::to_string(pid) + ").";
            return false;
        }
        std::wstring loadAt;
        if (resume)
        {
            const auto file = childPath(g.exeDir / L"states", state);
            if (!config::validStateName(state) || !file || !fileInfo(*file).exists)
            {
                error = "The save state " + state + " is not in states\\.";
                return false;
            }
            loadAt = L"30:states\\" + widen(state); // toa.exe runs in this folder; field 30 is just after boot
        }
        std::error_code ec;
        fs::create_directories(logsDir(), ec);
        const fs::path logPath = logsDir() / L"last_run.log";
        MoveFileExW(logPath.c_str(), (logsDir() / L"previous_run.log").c_str(), MOVEFILE_REPLACE_EXISTING);
        HANDLE log = CreateFileW(logPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
        if (log == INVALID_HANDLE_VALUE)
            log = nullptr; // the game still runs; the page gets the output

        stopPrebake(5000, "the game started"); // never beside the game: the bake can stop at any moment, and starts again when the game ends
        // PS2X_STATE_LOAD_AT only for this child: set around CreateProcess, then put back.
        const wchar_t *previous = _wgetenv(L"PS2X_STATE_LOAD_AT");
        const std::wstring previousValue = previous ? previous : L"";
        if (resume)
            SetEnvironmentVariableW(L"PS2X_STATE_LOAD_AT", loadAt.c_str());
        PROCESS_INFORMATION info{};
        HANDLE readEnd = nullptr;
        const bool started = startChild(L"", 0, "the game", info, readEnd, error);
        if (resume)
            SetEnvironmentVariableW(L"PS2X_STATE_LOAD_AT", previous ? previousValue.c_str() : nullptr);
        if (!started)
        {
            if (log)
                CloseHandle(log);
            prebakeSync();
            return false;
        }
        CloseHandle(info.hThread);

        char header[160];
        SYSTEMTIME now{};
        GetLocalTime(&now);
        std::snprintf(header, sizeof(header), "[toa_launcher %s] %04u-%02u-%02u %02u:%02u:%02u toa.exe started%s\r\n",
                      kVersion, now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond,
                      resume ? (", resuming " + state).c_str() : "");
        writeAll(log, header);
        g.game.process = info.hProcess;
        g.game.pid = info.dwProcessId;
        g.game.startedTick = GetTickCount64();
        g.game.stoppedByUser = false;
        g.game.stopTick = 0;
        {
            std::lock_guard<std::mutex> lock(g.game.mutex);
            g.game.pending.clear();
            g.game.tail.clear();
            g.game.dropped = 0;
        }
        g.game.reader = std::thread(readerMain, readEnd, log, info.hProcess);
        SetTimer(g.window, kLogTimer, 200, nullptr);
        prebakeSync(); // the page: the bake waits for the game
        return true;
    }

    std::string describeExit(DWORD code)
    {
        if (g.game.stoppedByUser)
            return "Stopped from the launcher.";
        switch (code)
        {
        case 0: return {};
        case 1: return "toa.exe stopped with an error. The log has the details.";
        case 2: return "toa.exe could not find the game's files or the disc image. The log has the details.";
        case toa::cpu::kExitCode: // toa's processor check (src/cpu_check.h)
        {
            const std::string text = toa::cpu::message(toa::cpu::check());
            return text.empty() ? "toa.exe stopped at its processor check (exit code 76) though this launcher finds the processor fine. The log has the details." : text;
        }
        case 0xC000001Du: // an instruction this processor does not have
        {
            const std::string text = toa::cpu::message(toa::cpu::check());
            return text.empty() ? "toa.exe crashed (illegal instruction, 0xC000001D)." : text;
        }
        case 0xC0000005u: return "toa.exe crashed (access violation, 0xC0000005).";
        case 0xC00000FDu: return "toa.exe crashed (stack overflow, 0xC00000FD).";
        case 0xC0000409u: return "toa.exe stopped itself (fail-fast, 0xC0000409).";
        case 0xC0000135u:
            return "A DLL toa.exe needs is missing (0xC0000135): install the Microsoft Visual C++ Redistributable (x64) "
                   "and keep pcsx2gs.dll and SDL3.dll next to toa.exe.";
        case 0xC000007Bu: return "A DLL next to toa.exe is not a 64-bit Windows DLL (0xC000007B).";
        case 0xC0000142u: return "A DLL of toa.exe failed to start (0xC0000142).";
        default:
        {
            char text[64];
            std::snprintf(text, sizeof(text), "toa.exe ended with code 0x%08lX.", code);
            return text;
        }
        }
    }

    void startUi();

    void onGameExited(DWORD code)
    {
        KillTimer(g.window, kLogTimer);
        if (g.game.reader.joinable())
            g.game.reader.join();
        flushLog();
        while (true) // the queue can hold more than one batch
        {
            bool empty;
            {
                std::lock_guard<std::mutex> lock(g.game.mutex);
                empty = g.game.pending.empty();
            }
            if (empty)
                break;
            flushLog();
        }
        CloseHandle(g.game.process);
        g.game.process = nullptr;
        g.game.pid = 0;
        Value run = Value::object();
        run.set("code", static_cast<double>(code)).set("seconds", (GetTickCount64() - g.game.startedTick) / 1000u);
        run.set("message", describeExit(code)).set("failed", code != 0 && !g.game.stoppedByUser);
        std::string detail;
        Value tail = Value::array();
        {
            std::lock_guard<std::mutex> lock(g.game.mutex);
            for (const std::string &line : g.game.tail)
            {
                tail.push(line);
                if (line.rfind("error:", 0) == 0 || line.rfind("fatal:", 0) == 0)
                    detail = line;
            }
        }
        run.set("detail", detail).set("tail", std::move(tail));
        g.lastRun = run;
        if (!g.uiStarted)
        {
            if (g.managedPlay && code != 0)
            {
                MessageBoxW(nullptr, widen(describeExit(code) + "\nSee logs/last_run.log.").c_str(), kTitle, MB_OK | MB_ICONERROR);
                g.playStatus = 1;
                DestroyWindow(g.window);
                return;
            }
            // --play: quiet when the game ended normally, the window with the report when it did not.
            if (code == 0 || g.game.stoppedByUser)
            {
                DestroyWindow(g.window);
                return;
            }
            ShowWindow(g.window, SW_SHOWNORMAL);
            startUi();
            return;
        }
        emit("gameExited", run);
        if (IsIconic(g.window))
            ShowWindow(g.window, SW_RESTORE);
        SetForegroundWindow(g.window);
        prebakeSync(); // the bake goes on unless the player paused it or it had finished
    }

    // ---- The AI texture bake --------------------------------------------------------------------------------------

    // Reads the bake's output until it closes: everything into logs\prebake.log (1 MB at most), its "prebake ..." lines
    // to the page; then reports the exit with the run's number (an older run's exit is dropped).
    void prebakeReaderMain(HANDLE pipe, HANDLE log, HANDLE process, unsigned run)
    {
        uint64_t logged = 0;
        const auto take = [run](std::string line)
        {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            const int kind = prebake::lineKind(line);
            if (kind == prebake::kNone || line.size() > kMaxLineBytes)
                return;
            line = bytesToUtf8(line);
            {
                std::lock_guard<std::mutex> lock(g.prebake.mutex);
                if (g.prebake.run != run)
                    return;
                g.prebake.lines[kind] = line;
            }
            emitFromWorker("prebakeLine", Value::object().set("run", run).set("line", line));
        };
        std::string partial;
        std::vector<char> buffer(4096);
        for (;;)
        {
            DWORD got = 0;
            if (!ReadFile(pipe, buffer.data(), static_cast<DWORD>(buffer.size()), &got, nullptr) || got == 0)
                break; // ERROR_BROKEN_PIPE: the bake has exited
            if (logged < kMaxPrebakeLogBytes)
            {
                writeAll(log, std::string(buffer.data(), got));
                logged += got;
                if (logged >= kMaxPrebakeLogBytes)
                    writeAll(log, "\r\n[toa_launcher] the log stops here (1 MB)\r\n");
            }
            partial.append(buffer.data(), got);
            size_t start = 0;
            for (size_t end; (end = partial.find('\n', start)) != std::string::npos; start = end + 1u)
                take(partial.substr(start, end - start));
            partial.erase(0, start);
            if (partial.size() > kMaxLineBytes)
                partial.clear(); // no line of the bake is this long: skip to the next newline
        }
        if (!partial.empty())
            take(partial);
        WaitForSingleObject(process, INFINITE);
        DWORD code = 0;
        GetExitCodeProcess(process, &code);
        std::string why;
        if (code == kPrebakeStopped)
        {
            std::lock_guard<std::mutex> lock(g.prebake.mutex);
            if (g.prebake.run == run)
                why = g.prebake.stopWhy;
        }
        else if (code == 4)
            why = "the game started (it saw the game itself)"; // prebake::resultOf: 4 = the game started
        char footer[160];
        if (!why.empty())
            std::snprintf(footer, sizeof(footer), "\r\n[toa_launcher] the bake stopped: %s\r\n", why.c_str());
        else
            std::snprintf(footer, sizeof(footer), "\r\n[toa_launcher] the bake ended with code %lu (0x%08lX)\r\n", code, code);
        writeAll(log, footer);
        CloseHandle(process);
        CloseHandle(pipe);
        if (log)
            CloseHandle(log);
        PostMessageW(g.window, WM_APP_PREBAKE_EXITED, code, static_cast<LPARAM>(run));
    }

    // Reads a background bake's progress file: its pid while it runs and its lines for the page. When one the launcher
    // saw running has ended by itself, its end line becomes the bake's result (done, cap, nonetwork, error, or stopped
    // from its tray icon); a stop the launcher asked for is not a result.
    void refreshBackground()
    {
        Prebake &bake = g.prebake;
        const BakeProgress progress = readBakeProgress();
        const DWORD pid = liveBakePid(progress);
        const DWORD was = bake.backgroundPid;
        if (pid)
        {
            bake.backgroundState = progress.state;
            for (int kind = 0; kind < prebake::kKinds; ++kind)
                bake.backgroundLines[kind] = progress.lines[kind];
        }
        else if (was && progress.pid == was && !progress.lines[prebake::kEnd].empty())
        {
            const std::string &end = progress.lines[prebake::kEnd];
            const size_t at = end.find("result=");
            const std::string result = at == std::string::npos ? std::string() : end.substr(at + 7, end.find(' ', at) - (at + 7));
            if (result == "done" || result == "cap" || result == "nonetwork" || result == "error" ||
                (result == "stopped" && !bake.backgroundStopAsked))
            {
                bake.result = result;
                bake.code = 0;
                std::lock_guard<std::mutex> lock(bake.mutex);
                ++bake.run; // the page shows these lines as the last run's
                for (int kind = 0; kind < prebake::kKinds; ++kind)
                    bake.lines[kind] = progress.lines[kind];
            }
        }
        if (!pid)
        {
            bake.backgroundState.clear();
            bake.backgroundStopAsked = false;
        }
        bake.backgroundPid = pid;
    }

    // Why the bake does not run now, or empty when it may: off (not the AI mode with the native renderer, or no window
    // yet), test (a capture run), paused, background (a bake goes on without the launcher, started when it closed),
    // finished (it ended by itself: done, cap, nonetwork, error, stopped, crash), game (the game runs), update (an update
    // is installed or tidied up), setup (no game files or disc image yet). Looks at the background bake first.
    std::string prebakeHold()
    {
        const Prebake &bake = g.prebake;
        if (!g.uiStarted)
            return "off";
        if (!g.capturePath.empty())
            return "test";
        refreshBackground();
        const config::Loaded ini = config::load(iniPath());
        if (settingValue(ini, "Display", "NativeTexUpscale", "off") != "esrgan" ||
            settingValue(ini, "Display", "Renderer", "native-vk") != "native-vk")
            return "off";
        if (bake.paused)
            return "paused";
        if (bake.backgroundPid || (bake.result == "running" && GetTickCount64() < bake.retryAt))
            return "background";
        if (!bake.result.empty() && bake.result != "game" && bake.result != "running")
            return "finished";
        if (gameRunning() || otherGameProcess() || (bake.result == "game" && GetTickCount64() < bake.retryAt))
            return "game";
        if (g.installing || g.cleaning)
            return "update";
        if (!fileInfo(gameExe()).exists)
            return "setup";
        const Value disc = discStatus(ini);
        if (!disc["ok"].boolean() || disc["discFolder"].string().empty())
            return "setup";
        return {};
    }

    // The cache's space on disk: the pinned packs (p-*.tcp, the first tier) and the runtime packs (r-*.tcp: the second tier
    // and what the game stores while it plays), so the page's size moves with the in-game bake too.
    uint64_t pinnedPackBytes()
    {
        uint64_t bytes = 0;
        std::error_code ec;
        for (fs::directory_iterator it(texCache(), ec), end; !ec && it != end; it.increment(ec))
        {
            const std::wstring name = it->path().filename().native();
            if (name.size() > 6 && (name.compare(0, 2, L"p-") == 0 || name.compare(0, 2, L"r-") == 0) && name.compare(name.size() - 4, 4, L".tcp") == 0)
            {
                std::error_code sizeError;
                const uintmax_t size = it->file_size(sizeError);
                if (!sizeError)
                    bytes += size;
            }
        }
        return bytes;
    }

    Value prebakeStatus(const std::string &hold)
    {
        Prebake &bake = g.prebake;
        Value status = Value::object();
        const bool background = hold == "background";
        status.set("running", bake.process != nullptr || background).set("paused", bake.paused).set("hold", hold);
        status.set("background", background).set("backgroundState", bake.backgroundState);
        status.set("result", bake.result).set("code", static_cast<double>(bake.code)).set("error", bake.error);
        status.set("bakedBytes", pinnedPackBytes());
        status.set("whilePlaying", settingValue(config::load(iniPath()), "Display", "PrebakeWhilePlaying", "1") != "0");
        Value lines = Value::array();
        {
            std::lock_guard<std::mutex> lock(bake.mutex);
            status.set("run", bake.run);
            for (const std::string &line : background ? bake.backgroundLines : bake.lines)
                if (!line.empty())
                    lines.push(line);
        }
        status.set("lines", std::move(lines));
        return status;
    }

    bool startPrebake()
    {
        Prebake &bake = g.prebake;
        bake.result.clear();
        bake.error.clear();
        bake.code = 0;
        if (!bake.job)
        {
            bake.job = CreateJobObjectW(nullptr, nullptr);
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
            limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            if (bake.job && !SetInformationJobObject(bake.job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
            {
                CloseHandle(bake.job);
                bake.job = nullptr; // the launcher still ends the bake when it closes normally
            }
        }
        std::error_code ec;
        fs::create_directories(logsDir(), ec);
        HANDLE log = CreateFileW((logsDir() / L"prebake.log").c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                 CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (log == INVALID_HANDLE_VALUE)
            log = nullptr; // the bake still runs; the page gets its lines
        PROCESS_INFORMATION info{};
        HANDLE readEnd = nullptr;
        std::string error;
        // Suspended until it is in the job; idle priority (it lowers itself too); toa.exe reads toa.ini as for a game.
        if (!startChild(L" --prebake-textures", CREATE_SUSPENDED | IDLE_PRIORITY_CLASS, "the texture bake", info, readEnd, error))
        {
            if (log)
                CloseHandle(log);
            bake.result = "error";
            bake.error = error;
            return false;
        }
        if (bake.job)
            AssignProcessToJobObject(bake.job, info.hProcess); // fails only inside a job without nesting: no harm
        HANDLE watch = nullptr; // the reader's own handle: it may outlive bake.process when the launcher closes
        if (!DuplicateHandle(GetCurrentProcess(), info.hProcess, GetCurrentProcess(), &watch, 0, FALSE, DUPLICATE_SAME_ACCESS))
            watch = nullptr;
        unsigned run = 0;
        {
            std::lock_guard<std::mutex> lock(bake.mutex);
            run = ++bake.run;
            for (std::string &line : bake.lines)
                line.clear();
        }
        bool reading = false;
        if (watch)
        {
            try
            {
                bake.reader = std::thread(prebakeReaderMain, readEnd, log, watch, run);
                reading = true;
            }
            catch (const std::system_error &)
            {
                CloseHandle(watch);
            }
        }
        if (!reading)
        {
            TerminateProcess(info.hProcess, kPrebakeStopped);
            CloseHandle(info.hThread);
            CloseHandle(info.hProcess);
            CloseHandle(readEnd);
            if (log)
                CloseHandle(log);
            bake.result = "error";
            bake.error = "The launcher could not watch the texture bake.";
            return false;
        }
        ResumeThread(info.hThread);
        CloseHandle(info.hThread);
        bake.process = info.hProcess;
        bake.pid = info.dwProcessId;
        return true;
    }

    // Ends a running bake and waits for it. Every file the bake writes is written whole or not at all, so it can stop at
    // any moment and the next run goes on from there. A stop is not a result: the bake starts again when it is wanted.
    void stopPrebake(DWORD waitMs, const char *why)
    {
        Prebake &bake = g.prebake;
        if (!bake.process)
            return;
        {
            std::lock_guard<std::mutex> lock(bake.mutex);
            bake.stopWhy = why; // the reader writes it as the log's last line
        }
        TerminateProcess(bake.process, kPrebakeStopped);
        const bool ended = WaitForSingleObject(bake.process, waitMs) == WAIT_OBJECT_0;
        if (bake.reader.joinable())
        {
            if (ended)
                bake.reader.join(); // the pipe closed with the process; its exit message is dropped (no process)
            else
                bake.reader.detach();
        }
        CloseHandle(bake.process);
        bake.process = nullptr;
        bake.pid = 0;
    }

    // Starts or stops the bake as prebakeHold() says, and tells the page. A background bake stops for the same reasons
    // (paused, the mode turned off, an update replaces toa.exe); while one runs its progress is read every second.
    void prebakeSync()
    {
        std::string hold = prebakeHold();
        if (g.prebake.backgroundPid && (hold == "off" || hold == "paused" || g.installing || g.cleaning))
        {
            writeBakeControl("stop");
            g.prebake.backgroundStopAsked = true;
        }
        if (g.prebake.process && !hold.empty())
            stopPrebake(5000, hold == "game" ? "the game started" : hold == "paused" ? "paused" : hold == "off" ? "the AI textures were turned off"
                              : hold == "update" ? "an update" : "the launcher stopped it");
        else if (!g.prebake.process && hold.empty() && !startPrebake())
            hold = "finished";
        // While a game runs: the page's size every few seconds (the in-game bake writes runtime packs). A toa.exe the
        // launcher did not start holds the bake: look again later (the launcher's own game ends with WM_APP_EXITED,
        // which syncs and starts the bake again).
        if (hold == "game")
            SetTimer(g.window, kPrebakeTimer, gameRunning() ? kPrebakeGamePollMs : kPrebakeRetryMs, nullptr);
        else
            KillTimer(g.window, kPrebakeTimer);
        if (g.prebake.backgroundPid || hold == "background")
            SetTimer(g.window, kBackgroundTimer, 1000, nullptr);
        else
            KillTimer(g.window, kBackgroundTimer);
        emit("prebake", prebakeStatus(hold));
    }

    // When the launcher closes with the bake due (or waiting for the game) and [Display] PrebakeBackground is on (the
    // default), toa.exe goes on with it alone: detached, at low priority, pausing for the game and on battery, its tray
    // icon showing the progress (gs_tex_prebake.cpp). Never a second one.
    bool prebakeDetachWanted()
    {
        const std::string hold = prebakeHold();
        if (g.prebake.backgroundPid || (!hold.empty() && hold != "game"))
            return false;
        return settingValue(config::load(iniPath()), "Display", "PrebakeBackground", "1") != "0";
    }

    void startDetachedPrebake()
    {
        const std::wstring exe = gameExe().native();
        std::wstring commandLine = L"\"" + exe + L"\" --prebake-textures --background";
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION info{};
        const DWORD flags = DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | CREATE_UNICODE_ENVIRONMENT | BELOW_NORMAL_PRIORITY_CLASS;
        // Out of any job the launcher runs in (a job that ends with it); inside one that allows no breakaway it stays.
        BOOL started = CreateProcessW(exe.c_str(), commandLine.data(), nullptr, nullptr, FALSE, flags | CREATE_BREAKAWAY_FROM_JOB,
                                      nullptr, g.exeDir.c_str(), &startup, &info);
        if (!started && GetLastError() == ERROR_ACCESS_DENIED)
            started = CreateProcessW(exe.c_str(), commandLine.data(), nullptr, nullptr, FALSE, flags, nullptr, g.exeDir.c_str(),
                                     &startup, &info);
        if (!started)
            return; // the launcher's next start bakes as before
        CloseHandle(info.hThread);
        CloseHandle(info.hProcess);
    }

    void onPrebakeExited(DWORD code, unsigned run)
    {
        Prebake &bake = g.prebake;
        {
            std::lock_guard<std::mutex> lock(bake.mutex);
            if (!bake.process || run != bake.run)
                return; // stopped by the launcher (stopPrebake cleaned up), or an older run
        }
        if (bake.reader.joinable())
            bake.reader.join();
        CloseHandle(bake.process);
        bake.process = nullptr;
        bake.pid = 0;
        bake.result = prebake::resultOf(code);
        bake.code = code;
        if (bake.result == "game" || bake.result == "running") // running: another bake holds the folder (a background one)
            bake.retryAt = GetTickCount64() + kPrebakeRetryMs; // never in a loop when the game's lock is still seen
        prebakeSync();
    }

    // Settings the bake depends on: the AI mode and the renderer (whether it runs), the scale (it bakes at the scale the
    // game will play at, read when it starts) and Pause. A changed value starts, stops or restarts it.
    void prebakeSettingsSaved(const config::Loaded &before, const std::vector<config::Update> &updates)
    {
        bool changed = false;
        bool restart = false;
        for (const config::Update &update : updates)
        {
            const auto setting = std::find_if(config::settings().begin(), config::settings().end(), [&](const config::Setting &s)
                                              { return update.section == s.section && update.key == s.key; });
            const char *fallback = setting != config::settings().end() ? setting->fallback : "";
            if (settingValue(before, update.section.c_str(), update.key.c_str(), fallback) == update.value)
                continue;
            if (update.section == "Launcher" && update.key == "PrebakePaused")
            {
                g.prebake.paused = update.value == "1";
                changed = true;
            }
            else if (update.section == "Display" && (update.key == "NativeTexUpscale" || update.key == "Renderer" || update.key == "Scale"))
            {
                changed = true;
                restart = restart || update.key == "Scale";
            }
        }
        if (!changed)
            return;
        g.prebake.result.clear(); // another mode or scale may need more textures
        g.prebake.error.clear();
        if (restart)
            stopPrebake();
        prebakeSync();
    }

    // ---- Windows dialogs and shell --------------------------------------------------------------------------------

    std::optional<fs::path> pickPath(bool folder, const wchar_t *title, const std::vector<COMDLG_FILTERSPEC> &filters,
                                     const fs::path &start)
    {
        Com<IFileOpenDialog> dialog;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, __uuidof(IFileOpenDialog),
                                    reinterpret_cast<void **>(dialog.put()))))
            return std::nullopt;
        FILEOPENDIALOGOPTIONS options = 0;
        dialog->GetOptions(&options);
        options |= FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | (folder ? FOS_PICKFOLDERS : FOS_FILEMUSTEXIST);
        dialog->SetOptions(options);
        dialog->SetTitle(title);
        if (!filters.empty())
            dialog->SetFileTypes(static_cast<UINT>(filters.size()), filters.data());
        if (!start.empty() && fileInfo(start).directory)
        {
            Com<IShellItem> item;
            if (SUCCEEDED(SHCreateItemFromParsingName(start.c_str(), nullptr, __uuidof(IShellItem),
                                                      reinterpret_cast<void **>(item.put()))))
                dialog->SetFolder(item.get());
        }
        ++g.modal;
        const HRESULT shown = dialog->Show(g.window);
        --g.modal;
        if (FAILED(shown))
            return std::nullopt; // cancelled
        Com<IShellItem> result;
        PWSTR path = nullptr;
        if (FAILED(dialog->GetResult(result.put())) || FAILED(result->GetDisplayName(SIGDN_FILESYSPATH, &path)))
            return std::nullopt;
        fs::path chosen(path);
        CoTaskMemFree(path);
        return chosen;
    }

    bool openInShell(const fs::path &path, std::string &error)
    {
        const auto result = reinterpret_cast<INT_PTR>(ShellExecuteW(g.window, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
        if (result <= 32)
        {
            error = utf8(path) + " could not be opened (" + std::to_string(result) + ").";
            return false;
        }
        return true;
    }

    std::optional<fs::path> createShortcut(bool play, std::string &error)
    {
        const fs::path desktop = knownFolder(FOLDERID_Desktop);
        if (desktop.empty())
        {
            error = "Windows has no desktop folder for this account.";
            return std::nullopt;
        }
        wchar_t self[MAX_PATH * 4];
        const DWORD length = GetModuleFileNameW(nullptr, self, static_cast<DWORD>(std::size(self)));
        Com<IShellLinkW> link;
        if (length == 0 || FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, __uuidof(IShellLinkW),
                                                   reinterpret_cast<void **>(link.put()))))
        {
            error = "The shortcut could not be created (IShellLink).";
            return std::nullopt;
        }
        link->SetPath(self);
        link->SetArguments(play ? L"--play" : L"");
        link->SetWorkingDirectory(g.exeDir.c_str());
        link->SetIconLocation(self, 0);
        link->SetDescription(play ? L"Tales of the Abyss: start the game with the launcher's settings"
                                  : L"Tales of the Abyss: settings, controls and saves");
        const fs::path target = desktop / (play ? L"Tales of the Abyss.lnk" : L"Tales of the Abyss Launcher.lnk");
        const auto file = link.as<IPersistFile>();
        if (!file || FAILED(file->Save(target.c_str(), TRUE)))
        {
            error = utf8(target) + " could not be written.";
            return std::nullopt;
        }
        return target;
    }

    // ---- Commands from the page -----------------------------------------------------------------------------------

    using Command = void (*)(double id, const Value &args);

    void cmdInit(double id, const Value &)
    {
        g.watch.pageUp(GetTickCount64());
        reply(id, initJson());
        prebakeSync(); // the page is up: the bake starts when it is due
    }

    // toa.ini's settings and bindings again (the game's settings panel writes them while the launcher is open, overlay-1212).
    void cmdSettings(double id, const Value &)
    {
        const config::Loaded ini = config::load(iniPath());
        reply(id, Value::object().set("settings", settingsJson(ini)).set("pad", padJson(ini, false)));
    }

    // Writes the page's settings to toa.ini. False: `error` says why.
    bool saveSettings(const Value &values, std::string &error)
    {
        std::vector<config::Update> updates;
        std::string theme;
        for (const auto &[name, value] : values.members())
        {
            const size_t dot = name.find('.');
            const std::string section = name.substr(0, dot);
            const std::string key = dot == std::string::npos ? std::string() : name.substr(dot + 1u);
            const bool known = std::any_of(config::settings().begin(), config::settings().end(), [&](const config::Setting &s)
                                           { return section == s.section && key == s.key; });
            // [Game] Iso changes only through chooseIso, which checks the disc.
            if (!known || (section == "Game" && key == "Iso") || !value.isString() || !config::validSetting(section, key, value.string()))
            {
                error = "Not a setting the launcher may write: " + name.substr(0, 64);
                return false;
            }
            updates.push_back({section, key, value.string()});
            if (section == "Launcher" && key == "Theme")
                theme = value.string();
        }
        const config::Loaded before = config::load(iniPath());
        // One time: the old launcher wrote FastLoad=0 as its default, and Fast loading is on by default now (no row in
        // the page). On the first save an explicit FastLoad=0 without the marker becomes 1 and the marker is written;
        // a 0 written by hand after that stays.
        for (config::Update &update : config::fastLoadMigration(before))
            updates.push_back(std::move(update));
        std::string problem;
        if (!config::save(iniPath(), updates, problem))
        {
            error = "toa.ini could not be saved: " + problem;
            return false;
        }
        if (!theme.empty())
        {
            g.theme = theme;
            applyTheme();
        }
        prebakeSettingsSaved(before, updates);
        return true;
    }

    void cmdSaveSettings(double id, const Value &args)
    {
        std::string error;
        g.heldSettings = Value();
        if (!saveSettings(args["values"], error))
            fail(id, error);
        else
            reply(id, Value::object().set("saved", args["values"].members().size()));
    }

    // The page saves a changed setting a moment later (a slider moves many times). Until then the launcher knows it too,
    // so a page that stops in that moment loses nothing.
    void cmdHoldSettings(double id, const Value &args)
    {
        g.heldSettings = args["values"];
        reply(id, Value::object());
    }

    void saveHeldSettings()
    {
        const Value held = std::exchange(g.heldSettings, Value());
        std::string error;
        try
        {
            if (held.members().empty() || saveSettings(held, error))
                return;
        }
        catch (const std::exception &e)
        {
            error = e.what();
        }
        logLauncher("settings of a page that stopped were not saved: " + error);
    }

    void cmdSavePad(double id, const Value &args)
    {
        const Value &pad = args["pad"];
        std::vector<config::Update> updates;
        for (const std::string &key : config::padButtons())
        {
            const Value &value = pad[key];
            if (!value.isString() || !config::validBinding(value.string()))
            {
                fail(id, "Invalid binding for " + key + ".");
                return;
            }
            updates.push_back({"Pad1", key, value.string()});
        }
        // The pad's other keys keep their values (or get the runtime's defaults): with [Pad1] in the file toa.exe
        // reads nothing else.
        const config::Loaded ini = config::load(iniPath());
        for (const auto &[key, fallback] : config::padDefaults())
        {
            if (std::find(config::padButtons().begin(), config::padButtons().end(), key) != config::padButtons().end())
                continue;
            updates.push_back({"Pad1", key, settingValue(ini, "Pad1", key.c_str(), fallback.c_str())});
        }
        std::string error;
        if (!config::save(iniPath(), updates, error))
        {
            fail(id, "toa.ini could not be saved: " + error);
            return;
        }
        reply(id, Value::object());
    }

    void cmdChooseIso(double id, const Value &)
    {
        const IsoChoice current = effectiveIso(config::load(iniPath()));
        const auto path = pickPath(false, L"Choose your Tales of the Abyss disc image (USA or Japan)",
                                   {{L"Disc images (*.iso)", L"*.iso"}, {L"All files", L"*.*"}},
                                   current.path.parent_path());
        if (!path)
        {
            reply(id, Value::object().set("cancelled", true));
            return;
        }
        reply(id, useIso(*path));
    }

    void cmdDisc(double id, const Value &args)
    {
        reply(id, discStatusChecked(config::load(iniPath()), args["retry"].boolean()));
    }

    // texpack-ui-1208: an import, its recovery or a discard is writing the textures folder (they all hold g.busy, so
    // one at a time). Play is refused meanwhile, and the page's "interrupted" state leaves it out.
    std::atomic<bool> g_texWriting{false};
    struct TexWriting
    {
        TexWriting() { g_texWriting = true; }
        ~TexWriting() { g_texWriting = false; }
        TexWriting(const TexWriting &) = delete;
        TexWriting &operator=(const TexWriting &) = delete;
    };

    void cmdPlay(double id, const Value &args)
    {
        if (g_texWriting)
        {
            fail(id, "A texture pack is being imported. Play when it has finished.");
            return;
        }
        if (g.installing)
        {
            fail(id, "An update is being installed. Play when it has finished.");
            return;
        }
        if (g.cleaning)
        {
            fail(id, "The last update is still being tidied up. Try again in a few seconds.");
            return;
        }
        std::string error;
        const config::Loaded ini = config::load(iniPath());
        const Value disc = discStatus(ini);
        if (!disc["ok"].boolean())
        {
            fail(id, "The disc image is not ready: " + disc["error"].string());
            return;
        }
        if (disc["discFolder"].string().empty())
        {
            const Value &extract = disc["extract"];
            if (extract["running"].boolean())
                fail(id, "The game's files are still being copied from the disc image.");
            else if (!extract["error"].string().empty())
                fail(id, "The game's files are missing: " + extract["error"].string());
            else
                fail(id, "The game's files are missing: choose your disc image on the Play page.");
            return;
        }
        if (!startGame(args["resume"].boolean(), args["state"].string(), error))
        {
            fail(id, error);
            return;
        }
        reply(id, Value::object().set("pid", g.game.pid));
        emit("gameStarted", Value::object().set("pid", g.game.pid));
        ShowWindow(g.window, SW_MINIMIZE);
    }

    void cmdStop(double id, const Value &)
    {
        if (!gameRunning())
        {
            reply(id, Value::object());
            return;
        }
        // "Stop again" (the page offers it when the end takes long) keeps the first Stop's mark and time.
        const bool firstStop = !g.game.stoppedByUser;
        g.game.stoppedByUser = true;
        if (firstStop)
            g.game.stopTick = GetTickCount64();
        if (!TerminateProcess(g.game.process, 1))
        {
            const DWORD error = GetLastError();
            if (WaitForSingleObject(g.game.process, 0) == WAIT_OBJECT_0)
            {
                if (firstStop) // it ended by itself just before: its own end report, not "stopped"
                {
                    g.game.stoppedByUser = false;
                    g.game.stopTick = 0;
                }
                reply(id, Value::object()); // its end is on the way
                return;
            }
            if (!firstStop)
            {
                reply(id, Value::object()); // Stop again while Windows still tears it down (access denied): it is ending
                return;
            }
            g.game.stoppedByUser = false;
            g.game.stopTick = 0;
            fail(id, "toa.exe could not be stopped: " + systemMessage(error));
            return;
        }
        reply(id, Value::object());
    }

    Value cardJson(const fs::path &path, int slot)
    {
        Value card = Value::object();
        const FileInfo info = fileInfo(path);
        card.set("slot", slot).set("file", utf8(path.filename())).set("exists", info.exists);
        if (!info.exists)
            return card;
        card.set("bytes", info.size).set("modified", info.modifiedMs);
        const CardInfo content = readCard(path);
        card.set("formatted", content.formatted).set("blank", content.blank).set("error", content.error);
        card.set("free", content.freeBytes).set("capacity", content.capacityBytes);
        Value list = Value::array();
        for (const CardSave &save : content.saves)
        {
            Value item = Value::object();
            item.set("folder", save.folder).set("title", save.title).set("subtitle", save.subtitle);
            item.set("modified", save.modified).set("bytes", save.bytes);
            list.push(std::move(item));
        }
        card.set("saves", std::move(list));
        return card;
    }

    // The save format toa.exe will use: PS2X_SAVE_FORMAT wins over [Game] SaveFormat (src/main.cpp).
    std::string effectiveSaveFormat(const config::Loaded &ini)
    {
        const std::string environment = environmentValue("PS2X_SAVE_FORMAT");
        if (!environment.empty())
            return environment == "toasave" ? "toasave" : "card"; // toa.exe: only the value toasave turns it on
        return settingValue(ini, "Game", "SaveFormat", "toasave") == "card" ? "card" : "toasave";
    }

    // savedata\SLUS-21386\ (save format "toasave"): one entry per save-NNN.toasave; the readable summary comes from
    // its save-NNN.json when there is one (place, play time, gald, party).
    Value saveDataJson()
    {
        Value result = Value::object();
        const fs::path folder = g.exeDir / L"savedata" / widen(release().serial);
        result.set("exists", fileInfo(folder).directory).set("folder", std::string("savedata\\") + release().serial);
        Value saves = Value::array();
        uint64_t files = 0;
        uint64_t bytes = 0;
        std::error_code ec;
        std::vector<fs::path> slots;
        for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
        {
            std::error_code entryError;
            if (!it->is_regular_file(entryError))
                continue;
            ++files;
            bytes += fileInfo(it->path()).size;
            const std::string name = utf8(it->path().filename());
            // save-001.toasave
            if (name.size() == 16u && name.compare(0, 5, "save-") == 0 && name.compare(8, 8, ".toasave") == 0)
                slots.push_back(it->path());
        }
        std::sort(slots.begin(), slots.end());
        // System data kept aside (sf3): the card's copy of the system data when savedata had its own, or the one a swap replaced.
        Value parked = Value::array();
        {
            std::vector<std::string> names;
            std::error_code parkedError;
            for (fs::directory_iterator it(folder, parkedError), end; !parkedError && it != end; it.increment(parkedError))
                if (std::string name = utf8(it->path().filename()); saves::isParkedSystemName(name))
                    names.push_back(std::move(name));
            std::sort(names.begin(), names.end());
            for (const std::string &name : names)
            {
                const FileInfo info = fileInfo(folder / pathFromUtf8(name));
                Value item = Value::object();
                item.set("file", name).set("bytes", info.size).set("modified", info.modifiedMs);
                item.set("kind", std::string(name.compare(0, 12, "system-card-") == 0 ? "card" : "previous"));
                std::string error;
                const fs::path note = folder / pathFromUtf8(name.substr(0, name.size() - 7) + ".json");
                if (const auto text = readFile(note, 16u * 1024u, error))
                    if (const auto parsed = json::parse(*text); parsed && parsed->isObject())
                    {
                        item.set("card", (*parsed)["card"].string());
                        item.set("cardModified", (*parsed)["card_entry_modified"].string());
                    }
                parked.push(std::move(item));
            }
            const FileInfo system = fileInfo(folder / L"system.toasave");
            result.set("system", Value::object().set("exists", system.exists).set("bytes", system.size).set("modified", system.modifiedMs));
        }
        result.set("parked", std::move(parked));
        const std::string autosave = saveimport::autosaveFile(folder, release()); // the game's lists mark the same save
        for (const fs::path &path : slots)
        {
            const std::string name = utf8(path.filename());
            const FileInfo info = fileInfo(path);
            Value item = Value::object();
            item.set("slot", static_cast<int>(std::strtol(name.substr(5, 3).c_str(), nullptr, 10)));
            item.set("file", name).set("bytes", info.size).set("modified", info.modifiedMs);
            if (name == autosave)
                item.set("autosave", true);
            fs::path picture = path;
            picture.replace_extension(L".png");
            item.set("thumb", fileInfo(picture).size > 0u); // save-NNN.png: the picture taken where the save was made
            fs::path json = path;
            json.replace_extension(L".json");
            std::string error;
            if (const auto text = readFile(json, 64u * 1024u, error))
                if (const auto parsed = json::parse(*text); parsed && parsed->isObject())
                {
                    item.set("place", (*parsed)["place"].string());
                    item.set("playTime", (*parsed)["play_time_seconds"].number(-1.0));
                    item.set("gald", (*parsed)["gald"].number(-1.0));
                    Value party = Value::array();
                    for (const Value &member : (*parsed)["party"].items())
                        party.push(Value::object().set("name", member["name"].string()).set("level", member["level"].number(0.0)));
                    item.set("party", std::move(party));
                }
            saves.push(std::move(item));
        }
        result.set("saves", std::move(saves)).set("files", files).set("bytes", bytes);
        return result;
    }

    void cmdSaves(double id, const Value &)
    {
        // The game's state belongs to this thread: the worker gets the answer, not the handles.
        const std::string locked = savesLocked();
        runJob(id, [locked](std::string &) -> Value
        {
            Value result = Value::object();
            Value cards = Value::array();
            cards.push(cardJson(cardsDir() / L"Mcd001.ps2", 1));
            cards.push(cardJson(cardsDir() / L"Mcd002.ps2", 2));
            Value folders = Value::array();
            for (const wchar_t *name : {L"mc0", L"mc1"})
            {
                const fs::path folder = cardsDir() / name;
                if (!fileInfo(folder).directory)
                    continue;
                uint64_t files = 0;
                const uint64_t bytes = folderSize(folder, &files);
                folders.push(Value::object().set("name", narrow(name)).set("files", files).set("bytes", bytes));
            }
            Value backups = Value::array();
            for (const saves::SetInfo &set : saves::listBackups(g.exeDir))
                backups.push(Value::object().set("name", set.name).set("files", set.files).set("bytes", set.bytes).set("created", set.createdMs));
            result.set("cards", std::move(cards)).set("folders", std::move(folders));
            result.set("states", statesJson()).set("backups", std::move(backups));
            result.set("format", effectiveSaveFormat(config::load(iniPath()))).set("savedata", saveDataJson());
            result.set("locked", locked);
            return result;
        }, false);
    }

    Value setJson(const saves::SetInfo &set, const fs::path &path)
    {
        return Value::object().set("name", set.name).set("files", set.files).set("bytes", set.bytes).set("path", utf8(path));
    }

    void cmdBackup(double id, const Value &)
    {
        if (const std::string locked = savesLocked(); !locked.empty())
        {
            fail(id, locked);
            return;
        }
        runJob(id, [](std::string &error) -> Value
        {
            const auto set = saves::backup(g.exeDir, "", error);
            return set ? setJson(*set, g.exeDir / L"backups" / pathFromUtf8(set->name)) : Value();
        });
    }

    // Formats a blank card (all 0xFF: nothing to lose) so the game sees an empty card (memcard.cpp formatBlankCard).
    void cmdFormatCard(double id, const Value &args)
    {
        if (const std::string locked = savesLocked(); !locked.empty())
        {
            fail(id, locked);
            return;
        }
        const int slot = args["slot"].number(1) == 2 ? 2 : 1;
        runJob(id, [slot](std::string &error) -> Value
        {
            if (!formatBlankCard(cardsDir() / (slot == 2 ? L"Mcd002.ps2" : L"Mcd001.ps2"), error))
                return Value();
            return Value::object().set("slot", slot);
        });
    }

    Value restoreJson(const saves::RestoreResult &result, const char *kind)
    {
        return Value::object().set("kind", kind).set("files", result.files).set("safetyBackup", result.safetyBackup);
    }

    void cmdRestore(double id, const Value &args)
    {
        if (const std::string locked = savesLocked(); !locked.empty())
        {
            fail(id, locked);
            return;
        }
        const std::string name = args["name"].string();
        const auto set = saves::validBackupName(name) ? childPath(g.exeDir / L"backups", name) : std::nullopt;
        if (!set || !fileInfo(*set / saves::kManifest).exists)
        {
            fail(id, "There is no backup " + name.substr(0, 48) + ".");
            return;
        }
        runJob(id, [set = *set](std::string &error) -> Value
        {
            const auto result = saves::restoreSet(g.exeDir, set, error);
            return result ? restoreJson(*result, "set") : Value();
        });
    }

    // Switches the system data in use for one kept aside (sf3): the card's copy of the system data, or the one a swap replaced.
    // The file it replaces is kept (system-before-swap-<stamp>.parked), so the switch is undone by switching again.
    void cmdSwapSystem(double id, const Value &args)
    {
        if (const std::string locked = savesLocked(); !locked.empty())
        {
            fail(id, locked);
            return;
        }
        const std::string file = args["file"].string();
        if (!saves::isParkedSystemName(file))
        {
            fail(id, "That is not a kept-aside system file.");
            return;
        }
        runJob(id, [file](std::string &error) -> Value
        {
            std::string kept;
            if (!saves::swapSystem(g.exeDir, release().serial, file, kept, error))
                return Value();
            return Value::object().set("used", file).set("kept", kept);
        });
    }

    // Saves > Import PCSX2 saves (save_import.h): the picked path stays here, so the page never names one.
    void cmdImportSaves(double id, const Value &args)
    {
        if (const std::string locked = savesLocked(); !locked.empty())
        {
            fail(id, locked);
            return;
        }
        if (effectiveSaveFormat(config::load(iniPath())) == "card")
        {
            fail(id, "Importing needs one file per save ([Game] SaveFormat = toasave).");
            return;
        }
        const bool folder = args["kind"].string() == "folder";
        const auto path = folder ? pickPath(true, L"Import PCSX2 saves: choose a folder card or a save folder", {}, fs::path())
                                 : pickPath(false, L"Import PCSX2 saves: choose a memory card or a .psu save",
                                            {{L"PS2 saves (*.ps2, *.psu)", L"*.ps2;*.psu"}}, fs::path());
        if (!path)
        {
            reply(id, Value::object().set("cancelled", true));
            return;
        }
        // the game may have been started while the dialog was open
        if (const std::string locked = savesLocked(); !locked.empty())
        {
            fail(id, locked);
            return;
        }
        runJob(id, [source = *path](std::string &error) -> Value
        {
            saveimport::Result result;
            if (!saveimport::run(source, g.exeDir, release(), result, error))
                return Value();
            Value items = Value::array();
            for (const saveimport::Item &item : result.items)
                items.push(Value::object().set("name", item.name).set("status", item.status).set("from", item.from).set("to", item.to)
                               .set("place", item.place).set("autosave", item.autosave).set("reason", item.reason));
            return Value::object().set("source", utf8(source.filename())).set("items", std::move(items)).set("others", result.others)
                .set("cardInFolder", result.cardInFolder).set("backup", result.backup);
        });
    }

    // The picture of a save: savedata\SLUS-21386\save-NNN.png (320x224, written by toa.exe), as base64 for an <img> data URL.
    // Only that folder and name pattern are read; anything that is not a PNG of a sane size is refused.
    void cmdThumb(double id, const Value &args)
    {
        const double slot = args["slot"].number(-1.0);
        if (!(slot >= 0.0 && slot <= 999.0) || slot != std::floor(slot))
        {
            fail(id, "Not a save slot");
            return;
        }
        char name[32];
        std::snprintf(name, sizeof(name), "save-%03d.png", static_cast<int>(slot));
        std::string error;
        const auto bytes = readFile(g.exeDir / L"savedata" / widen(release().serial) / widen(name), 512u * 1024u, error);
        static const unsigned char kSignature[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
        if (!bytes || bytes->size() < 64u || std::memcmp(bytes->data(), kSignature, sizeof(kSignature)) != 0)
        {
            reply(id, Value::object());
            return;
        }
        static const char kDigits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string encoded;
        encoded.reserve((bytes->size() + 2u) / 3u * 4u);
        for (size_t i = 0; i < bytes->size(); i += 3u)
        {
            const uint32_t b0 = static_cast<unsigned char>((*bytes)[i]);
            const uint32_t b1 = i + 1u < bytes->size() ? static_cast<unsigned char>((*bytes)[i + 1u]) : 0u;
            const uint32_t b2 = i + 2u < bytes->size() ? static_cast<unsigned char>((*bytes)[i + 2u]) : 0u;
            const uint32_t v = (b0 << 16) | (b1 << 8) | b2;
            encoded += kDigits[(v >> 18) & 63u];
            encoded += kDigits[(v >> 12) & 63u];
            encoded += i + 1u < bytes->size() ? kDigits[(v >> 6) & 63u] : '=';
            encoded += i + 2u < bytes->size() ? kDigits[v & 63u] : '=';
        }
        reply(id, Value::object().set("png", std::move(encoded)));
    }

    void cmdOpen(double id, const Value &args)
    {
        const std::string what = args["what"].string();
        fs::path path;
        bool file = false;
        if (what == "game")
            path = g.exeDir;
        else if (what == "logs")
            path = logsDir();
        else if (what == "memcards")
            path = cardsDir();
        else if (what == "savedata" || what == "states" || what == "backups")
            path = g.exeDir / widen(what);
        else if (what == "shaders")
            path = shaderCache();
        else if (what == "cheats") // made when missing (below), so a player has the folder to put .pnach files in
            path = cheatsDir();
        else if (what == "textures") // made when missing (below), so a player has the folder to put a pack in
        {
            path = texPackDir();
            texpack::forgetCount(); // the player may change the pack by hand now: the next count walks again
        }
        else if (what == "licenses")
        {
            const fs::path disc = findDiscFolder(g.exeDir);
            path = fileInfo(g.exeDir / L"licenses").directory || disc.empty() ? g.exeDir / L"licenses"
                                                                               : disc.parent_path() / L"licenses";
        }
        else if (what == "log")
        {
            path = logsDir() / L"last_run.log";
            file = true;
        }
        else if (what == "ini")
        {
            path = iniPath();
            file = true;
        }
        else if (what == "releases") // the release page, for installing by hand
        {
            ShellExecuteW(g.window, L"open", widen(update::releasePage()).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            reply(id, Value::object());
            return;
        }
        else
        {
            fail(id, "Unknown folder.");
            return;
        }
        std::string error;
        if (file && !fileInfo(path).exists)
        {
            fail(id, utf8(path.filename()) + " does not exist yet.");
            return;
        }
        if (!file)
        {
            std::error_code ec;
            fs::create_directories(path, ec);
        }
        if (!openInShell(path, error))
        {
            fail(id, error);
            return;
        }
        reply(id, Value::object());
    }

    void cmdShortcut(double id, const Value &args)
    {
        std::string error;
        const auto path = createShortcut(args["kind"].string() == "play", error);
        if (!path)
        {
            fail(id, error);
            return;
        }
        reply(id, Value::object().set("path", utf8(*path)));
    }

    void cmdCacheInfo(double id, const Value &)
    {
        runJob(id, [](std::string &) -> Value
        {
            uint64_t files = 0;
            const uint64_t bytes = folderSize(shaderCache(), &files);
            // texcache-size-1203: the AI texture cache's size and the free space on its drive (the folder may not exist yet)
            // and the size that applies while the player has not chosen one, for Scale 1 to 8 (cachedef-1222; toa.exe takes the same rule)
            const toa::tex_cache_size::Room room = toa::tex_cache_size::roomOf(texCache());
            Value texDefaults = Value::array();
            for (int scale = 1; scale <= 8; ++scale)
                texDefaults.push(static_cast<uint64_t>(toa::tex_cache_size::defaultMB(scale, room)));
            return Value::object().set("bytes", bytes).set("files", files).set("path", utf8(shaderCache()))
                .set("texBytes", room.held).set("texFree", room.free).set("texFreeKnown", room.known).set("texDefaults", texDefaults);
        }, false);
    }

    // texpack-ui-1208: how many replacement pictures (.png / .dds, any depth, as PCSX2 reads them) the pack folder holds.
    // texpack::countFiles caches the walk (the page asks on every redraw); an import or Open folder forgets it.
    void cmdCheats(double id, const Value &)
    {
        reply(id, cheats::pageJson(cheatsDir(), &release() == &jpRelease()));
    }

    // The Achievements page (achievements_json.h): the list and what the game wrote into achievements.json.
    void cmdAchievements(double id, const Value &) { reply(id, achievements::pageJson(dataDir())); }

    void cmdTexPackInfo(double id, const Value &)
    {
        runJob(id, [](std::string &) -> Value
        {
            const texpack::Count count = texpack::countFiles(texPackDir());
            // Read the flag before and after: an import starting or ending meanwhile owns .import-tmp, not a crash.
            const bool writingBefore = g_texWriting;
            const bool staging = texpack::interrupted(texPackDir().parent_path());
            const bool interrupted = staging && !writingBefore && !g_texWriting;
            return Value::object().set("files", count.files).set("capped", count.capped).set("path", utf8(texPackDir()))
                .set("interrupted", interrupted);
        }, false);
    }

    // texpack-ui-1208 import: the page asks for a zip or a folder; the picked path and its checked plan stay here, so
    // the page never names a path. texpack.cpp copies through a staging folder into replacements.
    std::mutex g_texImportLock;
    std::shared_ptr<texpack::Plan> g_texImport;
    std::shared_ptr<texpack::Progress> g_texProgress; // the running import's, under g_texImportLock

    fs::path texRootDir() { return texPackDir().parent_path(); }

    void cmdTexImportPick(double id, const Value &args)
    {
        const bool zip = args["kind"].string() == "zip";
        const auto path = zip ? pickPath(false, L"Import Texture Pack: choose a .zip file",
                                         {{L"Zip files (*.zip)", L"*.zip"}}, fs::path())
                              : pickPath(true, L"Import Texture Pack: choose the pack's folder", {}, fs::path());
        if (!path)
        {
            reply(id, Value::object().set("cancelled", true));
            return;
        }
        const fs::path source = *path;
        runJob(id, [source, zip](std::string &error) -> Value
        {
            auto plan = std::make_shared<texpack::Plan>();
            if (!texpack::scan(source, zip, texRootDir(), *plan, error))
                return Value();
            {
                std::lock_guard<std::mutex> lock(g_texImportLock);
                g_texImport = plan;
            }
            return Value::object().set("name", plan->name).set("files", static_cast<uint64_t>(plan->entries.size()))
                .set("bytes", plan->bytes).set("skipped", static_cast<uint64_t>(plan->skipped))
                .set("replace", static_cast<uint64_t>(plan->replace)).set("zip", zip);
        }, false);
    }

    void cmdTexImportRun(double id, const Value &)
    {
        if (gameRunning() || otherGameProcess())
        {
            fail(id, "Close the game first: it reads the texture pack.");
            return;
        }
        runJob(id, [](std::string &error) -> Value
        {
            // An install holds g.busy for its whole run (cmdUpdateInstall, then runJob), so it never overlaps this job:
            // this only catches an install request that is being turned away at this very moment.
            if (g.installing)
            {
                error = "An update is being installed. Import when it has finished.";
                return Value();
            }
            std::shared_ptr<texpack::Plan> plan;
            auto progress = std::make_shared<texpack::Progress>();
            {
                std::lock_guard<std::mutex> lock(g_texImportLock);
                plan = std::move(g_texImport);
                if (plan)
                    g_texProgress = progress;
            }
            if (!plan)
            {
                error = "Choose the texture pack again.";
                return Value();
            }
            texpack::Result result;
            bool ok;
            {
                TexWriting writing;
                ok = texpack::run(*plan, texRootDir(), result, error, progress.get());
            }
            {
                std::lock_guard<std::mutex> lock(g_texImportLock);
                g_texProgress.reset();
            }
            texpack::forgetCount();
            if (!ok)
                return Value();
            return Value::object().set("copied", static_cast<uint64_t>(result.copied))
                .set("replaced", static_cast<uint64_t>(result.replaced));
        });
    }

    // How far the running import is (the page polls it while texImportRun waits); busy false when none runs.
    void cmdTexImportProgress(double id, const Value &)
    {
        std::shared_ptr<texpack::Progress> progress;
        {
            std::lock_guard<std::mutex> lock(g_texImportLock);
            progress = g_texProgress;
        }
        Value out = Value::object().set("busy", progress != nullptr);
        if (progress)
            out.set("files", progress->files.load()).set("filesTotal", progress->filesTotal.load())
                .set("placing", progress->placing.load())
                .set("bytes", progress->bytes.load()).set("bytesTotal", progress->bytesTotal.load());
        reply(id, out);
    }

    // Drops a picked plan, or stops a running import while it copies (once its renames start it finishes or rolls
    // back by itself).
    void cmdTexImportCancel(double id, const Value &)
    {
        {
            std::lock_guard<std::mutex> lock(g_texImportLock);
            g_texImport.reset();
            if (g_texProgress)
                g_texProgress->cancel = true;
        }
        reply(id, Value::object());
    }

    // At start, before any import can run: undoes an import a crash or a killed launcher left between its renames, and
    // deletes the staging folder (it can hold gigabytes). Holds g.busy, so an import or discard the page starts meanwhile
    // fails with "Another file operation is still running." (the page shows it; trying again later works).
    void startTexImportRecover()
    {
        std::error_code ec;
        if (!fs::exists(fs::symlink_status(texRootDir() / L".import-tmp", ec)) || g.busy.exchange(true))
            return;
        std::thread([]
        {
            std::string note;
            {
                TexWriting writing;
                texpack::recover(texRootDir(), note);
            }
            if (!note.empty())
                update::log("%s", note.c_str());
            g.busy = false;
        }).detach();
    }

    // The row's "Discard the interrupted import", for when recover() cannot finish: texpack::discard puts back what it
    // can, keeps old files that cannot go back in textures/SLUS-21386/import-leftovers, then deletes .import-tmp.
    void cmdTexImportDiscard(double id, const Value &)
    {
        if (gameRunning() || otherGameProcess())
        {
            fail(id, "Close the game first: it reads the texture pack.");
            return;
        }
        runJob(id, [](std::string &error) -> Value
        {
            if (g.installing)
            {
                error = "An update is being installed. Try again when it has finished.";
                return Value();
            }
            std::string message;
            bool ok;
            {
                TexWriting writing;
                ok = texpack::discard(texRootDir(), message);
            }
            texpack::forgetCount();
            if (!ok)
            {
                error = message;
                return Value();
            }
            return Value::object().set("message", message);
        });
    }

    void cmdClearCache(double id, const Value &)
    {
        if (gameRunning() || otherGameProcess())
        {
            fail(id, "Close the game first: it keeps the shader cache open.");
            return;
        }
        runJob(id, [](std::string &error) -> Value
        {
            uint64_t freed = 0;
            uint64_t failed = 0;
            std::error_code ec;
            for (fs::directory_iterator it(shaderCache(), ec), end; !ec && it != end; it.increment(ec))
            {
                std::error_code entryError;
                const uint64_t size = it->is_directory(entryError) ? folderSize(it->path()) : it->file_size(entryError);
                if (fs::remove_all(it->path(), entryError) != static_cast<std::uintmax_t>(-1) && !entryError)
                    freed += size;
                else
                    ++failed;
            }
            if (failed)
                error = std::to_string(failed) + " files in the shader cache could not be deleted.";
            return Value::object().set("freed", freed);
        });
    }

    // The page the player opened: the theme "score" gives each page its own ground (theme.h).
    void cmdPage(double id, const Value &args)
    {
        const std::string page = args["page"].string();
        g.page = page.size() <= 16 ? page : std::string();
        applyTheme();
        reply(id, Value::object());
    }

    void cmdKeepOpen(double id, const Value &)
    {
        g.closeAsked = false;
        reply(id, Value::object());
    }

    void cmdQuit(double id, const Value &)
    {
        reply(id, Value::object());
        g.quitConfirmed = true;
        PostMessageW(g.window, WM_CLOSE, 0, 0);
    }

    void cmdReady(double id, const Value &)
    {
        reply(id, Value::object());
        if (!g.capturePath.empty())
            SetTimer(g.window, kCaptureTimer, 700, nullptr); // let the page settle (fonts, transitions)
    }

    // ---- Updates (update.h) ---------------------------------------------------------------------------------------

    // The latest release on GitHub: {tag, version, newer, notes, current}; an error names why it couldn't be asked.
    void cmdUpdateCheck(double id, const Value &)
    {
        if (g.quiver || recomp::managed())
        {
            fail(id, g.quiver ? "Updates are managed by Quiver." : "RecompLauncher manages updates.");
            return;
        }
        if (!update::configured())
        {
            fail(id, "Updates aren't set up in this build.");
            return;
        }
        if (g.updateRunning.exchange(true))
        {
            fail(id, "An update check is already running.");
            return;
        }
        runJob(id, [](std::string &error)
        {
            std::string tag, notes;
            const bool ok = update::latest(tag, notes, error);
            g.updateRunning = false;
            Value result = Value::object();
            if (!ok)
                return result;
            result.set("tag", tag).set("version", tag.empty() ? std::string() : (tag[0] == 'v' ? tag.substr(1) : tag));
            result.set("newer", !tag.empty() && update::newer(tag, kVersion)).set("notes", notes).set("current", kVersion);
            return result;
        }, false);
    }

    // Downloads, checks and installs release args.tag; the page then asks for the restart (updateRestart). Never
    // while the game runs or a file job (backup, restore, disc copy) is busy.
    void cmdUpdateInstall(double id, const Value &args)
    {
        const std::string tag = args["tag"].string();
        if (g.quiver || recomp::managed())
        {
            fail(id, g.quiver ? "Updates are managed by Quiver." : "RecompLauncher manages updates.");
            return;
        }
        if (!update::validTag(tag) || !update::newer(tag, kVersion))
        {
            fail(id, "Not a newer version.");
            return;
        }
        if (gameRunning())
        {
            fail(id, "Close the game first. Your files are unchanged.");
            return;
        }
        if (g.cleaning)
        {
            fail(id, "The last update is still being tidied up. Try again in a few seconds.");
            return;
        }
        {
            std::lock_guard lock(g.extractMutex);
            if (g.extraction.running)
            {
                fail(id, "The game's files are still being copied from the disc. Try again when it has finished.");
                return;
            }
        }
        if (g.installing.exchange(true))
        {
            fail(id, "An update is already being installed.");
            return;
        }
        if (g.busy.exchange(true))
        {
            g.installing = false;
            fail(id, "Another file operation is still running.");
            return;
        }
        g.busy = false; // runJob takes it again, for the install's whole run
        prebakeSync();  // the install replaces toa.exe: the bake stops until it has finished
        SetTimer(g.window, kUpdateTimer, 250, nullptr);
        runJob(id, [tag](std::string &error)
        {
            const bool ok = update::install(g.exeDir, tag, g.updateProgress, error);
            g.installing = false;
            if (g.closeAfterInstall)
                PostMessageW(g.window, WM_CLOSE, 0, 0);
            if (!ok)
            {
                update::log("install failed: %s", error.c_str());
                if (!error.empty())
                    error[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(error[0])));
                error += ". Your files are unchanged.";
            }
            return Value::object().set("installed", ok);
        });
    }

    void updateProgressTick()
    {
        if (!g.installing)
        {
            KillTimer(g.window, kUpdateTimer);
            prebakeSync();
        }
        static const char *const phases[] = {"download", "check", "replace"};
        const int phase = std::clamp(g.updateProgress.phase.load(), 0, 2);
        emit("updateProgress", Value::object()
                                   .set("phase", std::string(phases[phase]))
                                   .set("done", static_cast<double>(g.updateProgress.done.load()))
                                   .set("total", static_cast<double>(g.updateProgress.total.load()))
                                   .set("running", g.installing.load()));
    }

    // The new launcher, with --updated (it removes what the install left behind); this one closes.
    void cmdUpdateRestart(double id, const Value &)
    {
        if (recomp::managed())
        {
            fail(id, "RecompLauncher manages updates.");
            return;
        }
        if (g.installing)
        {
            fail(id, "The update is still being installed.");
            return;
        }
        if (g.single)
        {
            CloseHandle(g.single); // or the new launcher would hand over to this one
            g.single = nullptr;
        }
        const fs::path exe = g.exeDir / L"toa_launcher.exe";
        std::wstring command = L"\"" + exe.wstring() + L"\" --updated";
        STARTUPINFOW startup{};
        startup.cb = sizeof startup;
        PROCESS_INFORMATION process{};
        if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, g.exeDir.c_str(), &startup, &process))
        {
            fail(id, "The new launcher did not start. Open toa_launcher.exe again to use it.");
            return;
        }
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        reply(id, Value::object());
        g.quitConfirmed = true;
        PostMessageW(g.window, WM_CLOSE, 0, 0);
    }

    // What an install left behind (update-state\ and its journal: the .old files of a finished install, or the old
    // files to put back after one that was cut off), a few times: the old launcher may still be closing. No install
    // starts meanwhile.
    void startUpdateCleanup()
    {
        std::error_code ec;
        if (!fs::exists(fs::symlink_status(g.exeDir / update::kStateDir, ec)))
            return;
        g.cleaning = true;
        std::thread([]
        {
            for (int tries = 0; tries < 20; tries++)
            {
                if (update::cleanup(g.exeDir))
                {
                    g.cleaning = false;
                    PostMessageW(g.window, WM_APP_PREBAKE_SYNC, 0, 0); // the bake waits for this
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
            }
            update::log("cleanup left files behind (the next start tries again)");
            g.cleaning = false;
            PostMessageW(g.window, WM_APP_PREBAKE_SYNC, 0, 0);
        }).detach();
    }

    // The bake's Pause (kept in toa.ini [Launcher] PrebakePaused) and Resume, which also retries one that stopped. The
    // page gets the new state as a "prebake" event first.
    void cmdPrebake(double id, const Value &args)
    {
        const std::string &action = args["action"].string();
        if (action != "pause" && action != "resume")
        {
            fail(id, "Unknown action.");
            return;
        }
        const bool pause = action == "pause";
        std::string error;
        const bool saved = config::save(iniPath(), {{"Launcher", "PrebakePaused", pause ? "1" : "0"}}, error);
        g.prebake.paused = pause; // for this session even when toa.ini could not be written
        if (!pause)
        {
            if (g.prebake.backgroundPid)
                writeBakeControl("resume"); // a background bake paused from its tray icon
            g.prebake.result.clear();
            g.prebake.error.clear();
            g.prebake.retryAt = 0;
        }
        prebakeSync();
        reply(id, Value::object().set("saved", saved).set("error", saved ? std::string() : "toa.ini could not be saved: " + error));
    }

    // The game's state, cheap (no disc check): the page asks after Stop and when it comes back into view, so a lost
    // gameExited event (a page reload, a hidden page) can never leave it on "In game".
    void cmdGame(double id, const Value &)
    {
        reply(id, Value::object().set("running", gameRunning()).set("lastRun", g.lastRun));
    }

    const std::pair<const char *, Command> kCommands[] = {
        {"init", cmdInit},       {"settings", cmdSettings},         {"saveSettings", cmdSaveSettings}, {"holdSettings", cmdHoldSettings}, {"savePad", cmdSavePad}, {"chooseIso", cmdChooseIso},
        {"disc", cmdDisc},       {"play", cmdPlay},                 {"stop", cmdStop}, {"game", cmdGame},       {"saves", cmdSaves},
        {"backup", cmdBackup},   {"formatCard", cmdFormatCard}, {"restore", cmdRestore},
        {"open", cmdOpen},       {"thumb", cmdThumb},       {"swapSystem", cmdSwapSystem}, {"importSaves", cmdImportSaves},       {"shortcut", cmdShortcut},         {"cacheInfo", cmdCacheInfo}, {"texPackInfo", cmdTexPackInfo}, {"achievements", cmdAchievements}, {"cheats", cmdCheats}, {"texImportPick", cmdTexImportPick}, {"texImportRun", cmdTexImportRun}, {"texImportCancel", cmdTexImportCancel}, {"texImportProgress", cmdTexImportProgress}, {"texImportDiscard", cmdTexImportDiscard},
        {"clearCache", cmdClearCache}, {"page", cmdPage}, {"keepOpen", cmdKeepOpen},         {"quit", cmdQuit},       {"ready", cmdReady},
        {"updateCheck", cmdUpdateCheck}, {"updateInstall", cmdUpdateInstall}, {"updateRestart", cmdUpdateRestart},
        {"prebake", cmdPrebake},
    };

    void onMessage(const std::string &text)
    {
        if (text.size() > kMaxMessageBytes)
            return;
        const auto message = json::parse(text);
        if (!message || !message->isObject())
            return;
        const double id = (*message)["id"].number(-1);
        const std::string &name = (*message)["cmd"].string();
        for (const auto &[commandName, command] : kCommands)
            if (name == commandName)
            {
                try
                {
                    command(id, (*message)["args"]);
                }
                catch (const std::exception &e)
                {
                    fail(id, std::string("Internal error: ") + e.what());
                }
                return;
            }
        fail(id, "Unknown command.");
    }

    // ---- WebView2 -------------------------------------------------------------------------------------------------

    void resizeWebView()
    {
        if (!g.controller)
            return;
        RECT bounds{};
        GetClientRect(g.window, &bounds);
        g.controller->put_Bounds(bounds);
    }

    void onDrop(const std::wstring &url)
    {
        wchar_t path[MAX_PATH * 4];
        DWORD length = static_cast<DWORD>(std::size(path));
        if (FAILED(PathCreateFromUrlW(url.c_str(), path, &length, 0)))
            return;
        const fs::path file(path);
        if (lowerPath(file.extension()) == ".iso")
        {
            emit("isoDropped", useIso(file));
            return;
        }
        emit("isoDropped", Value::object()
                               .set("accepted", false)
                               .set("path", utf8(file))
                               .set("error", "Drop a .iso disc image here."));
    }

    void capturePage()
    {
        KillTimer(g.window, kCaptureTimer);
        Com<IStream> stream;
        if (!g.webview || FAILED(SHCreateStreamOnFileEx(g.capturePath.c_str(), STGM_CREATE | STGM_WRITE | STGM_SHARE_DENY_WRITE,
                                                        FILE_ATTRIBUTE_NORMAL, TRUE, nullptr, stream.put())))
        {
            DestroyWindow(g.window);
            return;
        }
        g.webview->CapturePreview(COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT_PNG, stream.get(),
                                  callback<ICoreWebView2CapturePreviewCompletedHandler>([stream](HRESULT) -> HRESULT
                                  {
                                      stream->Commit(STGC_DEFAULT);
                                      DestroyWindow(g.window);
                                      return S_OK;
                                  }).get());
    }

    // ---- A page or browser that stops (page_watch.h) ---------------------------------------------------------------

    std::string hex(DWORD code)
    {
        char text[16];
        std::snprintf(text, sizeof(text), "0x%08lX", static_cast<unsigned long>(code));
        return text;
    }

    void askPage()
    {
        if (g.webview)
            g.webview->ExecuteScript(L"1", callback<ICoreWebView2ExecuteScriptCompletedHandler>(
                                               [number = g.watch.asked, run = g.browserRun](HRESULT error, LPCWSTR) -> HRESULT
                                               {
                                                   if (SUCCEEDED(error) && run == g.browserRun)
                                                       g.watch.answered(number, GetTickCount64());
                                                   return S_OK;
                                               }).get());
    }

    // The process WebView2 itself names as this launcher's browser, held open from the start of its page on.
    void holdBrowser()
    {
        UINT32 pid = 0;
        if (g.browser)
            CloseHandle(g.browser);
        g.browser = nullptr;
        g.browserSeenEnded = false;
        if (g.webview && SUCCEEDED(g.webview->get_BrowserProcessId(&pid)) && pid)
            g.browser = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    }

    // Ends that one process, never one found by its name; asks again right before that it still is the browser of this page.
    void endBrowser()
    {
        UINT32 pid = 0;
        wchar_t path[MAX_PATH * 4];
        DWORD length = static_cast<DWORD>(std::size(path));
        if (!g.browser || !g.webview || FAILED(g.webview->get_BrowserProcessId(&pid)) || pid != GetProcessId(g.browser) ||
            !QueryFullProcessImageNameW(g.browser, 0, path, &length) ||
            lowerPath(fs::path(path).filename()) != "msedgewebview2.exe")
        {
            logLauncher("page watch: the browser's process is not known for certain, so it was not ended");
            PostMessageW(g.window, WM_APP_BROWSER_GONE, g.browserRun, 0);
            return;
        }
        if (TerminateProcess(g.browser, 1))
        {
            // its end starts a new one: WM_APP_BROWSER_GONE from WebView2's report, else from watchTick
            logLauncher("page watch: the page still does not answer, ended the browser, process " + std::to_string(pid));
            return;
        }
        logLauncher("page watch: the browser, process " + std::to_string(pid) + ", could not be ended: " + systemMessage(GetLastError()));
        PostMessageW(g.window, WM_APP_BROWSER_GONE, g.browserRun, 0);
    }

    void pageAct(pagewatch::Do what, const char *why)
    {
        if (what == pagewatch::Do::ask)
            askPage();
        else if (what == pagewatch::Do::reload && g.webview)
        {
            logLauncher(std::string("page watch: ") + why + ", loads it again");
            saveHeldSettings();
            g.closeAsked = false; // its question is gone
            g.webview->Reload();
            askPage();
        }
        else if (what == pagewatch::Do::endBrowser)
        {
            saveHeldSettings();
            endBrowser();
        }
    }

    bool fileJob()
    {
        std::lock_guard<std::mutex> lock(g.extractMutex);
        return g.busy || g.extraction.running || g.updateRunning || g.installing || g.cleaning;
    }

    // The page is on the screen and nothing holds it up: no game, file job, disc copy, update or dialog, no developer tools.
    bool pageWatched()
    {
        static const bool tools = !environmentValue("TOA_LAUNCHER_DEVTOOLS").empty() || !environmentValue("TOA_LAUNCHER_DEVTOOLS_PORT").empty();
        return g.webview && !tools && g.capturePath.empty() && !g.modal && IsWindowVisible(g.window) && !IsIconic(g.window) &&
               !gameRunning() && !fileJob() && !IsDebuggerPresent();
    }

    void askPlayer()
    {
        // not over the game, not in the middle of a file job
        if (g.modal || fileJob() || (gameRunning() && GetForegroundWindow() != g.window))
            return;
        g.gaveUp = false;
        const std::wstring text = L"The launcher's page keeps stopping. An overlay program can cause this, for example RivaTuner Statistics Server "
                                  L"(it comes with MSI Afterburner). If one is running, close it.\n\n"
                                  L"Your settings and saves are safe, and the game also starts without the launcher (" +
                                  gameExe().filename().native() + L").\n\nTry again? \"No\" closes the launcher.";
        const int answer = ask(text, MB_ICONERROR | MB_YESNO);
        if (answer != IDYES)
        {
            PostMessageW(g.window, WM_CLOSE, 0, 0);
            return;
        }
        logLauncher("page watch: the player starts the page again");
        g.watch = {};
        g.uiStarted = false;
        startUi();
    }

    void watchTick()
    {
        if (g.gaveUp)
        {
            askPlayer();
            return;
        }
        // an end WebView2 does not report: seen on two ticks, so its report comes first when there is one
        if (g.browser && WaitForSingleObject(g.browser, 0) == WAIT_OBJECT_0)
        {
            if (std::exchange(g.browserSeenEnded, true))
                PostMessageW(g.window, WM_APP_BROWSER_GONE, g.browserRun, 0);
            return;
        }
        pageAct(g.watch.tick(GetTickCount64(), pageWatched()), "the page does not answer");
    }

    // The browser of start `run` ended or did not come up: a new one, a few times at most, then the player is asked.
    void onBrowserGone(unsigned run)
    {
        if (run != g.browserRun)
            return; // already handled
        if (g.modal)
        {
            SetTimer(g.window, kRetryTimer, 1000, nullptr); // a dialog the page asked for is open: its answer still uses the page
            return;
        }
        ++g.browserRun;
        DWORD code = 0;
        const bool known = g.browser && WaitForSingleObject(g.browser, 0) == WAIT_OBJECT_0 && GetExitCodeProcess(g.browser, &code);
        saveHeldSettings();
        if (g.controller)
            g.controller->Close();
        g.controller.reset();
        g.webview.reset();
        g.environment.reset();
        if (g.browser)
            CloseHandle(g.browser);
        g.browser = nullptr;
        g.closeAsked = false;
        const bool again = g.watch.browserEnded(GetTickCount64());
        logLauncher("page watch: the browser is gone" + (known ? " (exit code " + hex(code) + ")" : std::string()) +
                    (again ? ", starts a new one (" + std::to_string(g.watch.browsers) + " of " + std::to_string(pagewatch::kBrowsers) + ")"
                           : ", asks the player"));
        g.gaveUp = !again;
        if (again)
        {
            g.uiStarted = false;
            startUi();
        }
    }

    void configureWebView()
    {
        Com<ICoreWebView2Settings> settings;
        g.webview->get_Settings(settings.put());
        const bool devTools = environmentValue("TOA_LAUNCHER_DEVTOOLS") == "1";
        settings->put_AreDevToolsEnabled(devTools);
        settings->put_AreDefaultContextMenusEnabled(devTools);
        settings->put_IsStatusBarEnabled(FALSE);
        settings->put_IsZoomControlEnabled(FALSE);
        settings->put_AreHostObjectsAllowed(FALSE);
        settings->put_IsBuiltInErrorPageEnabled(FALSE);
        if (const auto settings3 = settings.as<ICoreWebView2Settings3>())
            settings3->put_AreBrowserAcceleratorKeysEnabled(devTools); // F5, Ctrl+F, ... belong to the page
        if (const auto settings4 = settings.as<ICoreWebView2Settings4>())
        {
            settings4->put_IsPasswordAutosaveEnabled(FALSE);
            settings4->put_IsGeneralAutofillEnabled(FALSE);
        }
        if (const auto settings5 = settings.as<ICoreWebView2Settings5>())
            settings5->put_IsPinchZoomEnabled(FALSE);
        if (const auto settings6 = settings.as<ICoreWebView2Settings6>())
            settings6->put_IsSwipeNavigationEnabled(FALSE);

        const auto webview3 = g.webview.as<ICoreWebView2_3>();
        if (!webview3)
        {
            ask(L"The WebView2 Runtime is too old for the launcher. Update Microsoft Edge WebView2.", MB_ICONERROR);
            DestroyWindow(g.window);
            return;
        }
        webview3->SetVirtualHostNameToFolderMapping(kAppHost, uiDir().c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_DENY);
        if (fileInfo(artDir()).directory)
            webview3->SetVirtualHostNameToFolderMapping(kArtHost, artDir().c_str(),
                                                        COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_DENY_CORS);

        EventRegistrationToken token{};
        g.webview->add_WebMessageReceived(
            callback<ICoreWebView2WebMessageReceivedEventHandler>(
                [](ICoreWebView2 *, ICoreWebView2WebMessageReceivedEventArgs *args) -> HRESULT
                {
                    CoString source;
                    args->get_Source(source.put());
                    if (std::wstring_view(source.get()).rfind(kAppOrigin, 0) != 0)
                        return S_OK; // only the launcher's own page may ask
                    CoString text;
                    if (SUCCEEDED(args->TryGetWebMessageAsString(text.put())))
                        onMessage(narrow(text.get()));
                    return S_OK;
                }).get(),
            &token);
        // The page stays on its own host; a file dropped on the window arrives as a navigation to it.
        g.webview->add_NavigationStarting(
            callback<ICoreWebView2NavigationStartingEventHandler>(
                [](ICoreWebView2 *, ICoreWebView2NavigationStartingEventArgs *args) -> HRESULT
                {
                    CoString uri;
                    args->get_Uri(uri.put());
                    const std::wstring url = uri.get();
                    if (url.rfind(kAppOrigin, 0) == 0)
                        return S_OK;
                    args->put_Cancel(TRUE);
                    if (url.rfind(L"file:///", 0) == 0)
                        onDrop(url);
                    return S_OK;
                }).get(),
            &token);
        g.webview->add_NewWindowRequested(
            callback<ICoreWebView2NewWindowRequestedEventHandler>(
                [](ICoreWebView2 *, ICoreWebView2NewWindowRequestedEventArgs *args) -> HRESULT
                {
                    args->put_Handled(TRUE);
                    return S_OK;
                }).get(),
            &token);
        if (const auto webview4 = g.webview.as<ICoreWebView2_4>())
            webview4->add_DownloadStarting(
                callback<ICoreWebView2DownloadStartingEventHandler>(
                    [](ICoreWebView2 *, ICoreWebView2DownloadStartingEventArgs *args) -> HRESULT
                    {
                        args->put_Cancel(TRUE);
                        return S_OK;
                    }).get(),
                &token);
        g.webview->add_ProcessFailed(
            callback<ICoreWebView2ProcessFailedEventHandler>(
                [run = g.browserRun](ICoreWebView2 *, ICoreWebView2ProcessFailedEventArgs *args) -> HRESULT
                {
                    COREWEBVIEW2_PROCESS_FAILED_KIND kind{};
                    args->get_ProcessFailedKind(&kind);
                    {
                        // kind: 0 the browser, 1 the page, 2 the page does not answer, 3 and up helpers WebView2 starts again itself
                        int code = 0, reason = -1;
                        Com<ICoreWebView2ProcessFailedEventArgs2> args2;
                        args->QueryInterface(__uuidof(ICoreWebView2ProcessFailedEventArgs2), reinterpret_cast<void **>(args2.put()));
                        if (args2)
                        {
                            COREWEBVIEW2_PROCESS_FAILED_REASON why{};
                            args2->get_ExitCode(&code);
                            if (SUCCEEDED(args2->get_Reason(&why)))
                                reason = static_cast<int>(why);
                        }
                        char line[160];
                        std::snprintf(line, sizeof(line), "WebView2 process failed: kind %d, reason %d, exit code %d (0x%08X)%s", static_cast<int>(kind),
                                      reason, code, static_cast<unsigned>(code), g.game.process ? ", the game is running" : "");
                        logLauncher(line);
                    }
                    // Not from inside WebView2's own call: that one still uses what would be let go here. A page that does
                    // not answer (kind 2) is the watch's (watchTick), which knows when the page may take its time.
                    if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED)
                        PostMessageW(g.window, WM_APP_BROWSER_GONE, run, 0);
                    else if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED)
                        pageAct(g.watch.pageEnded(GetTickCount64()), "the page ended");
                    return S_OK;
                }).get(),
            &token);
        g.webview->Navigate((std::wstring(kAppOrigin) + L"index.html").c_str());
    }

    // WebView2 environment options holding the browser's extra arguments (the other options at WebView2's defaults).
    class EnvironmentOptions final : public ICoreWebView2EnvironmentOptions
    {
    public:
        explicit EnvironmentOptions(std::wstring arguments) : m_arguments(std::move(arguments)) {}

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override
        {
            if (!out)
                return E_POINTER;
            if (iid == __uuidof(IUnknown) || iid == __uuidof(ICoreWebView2EnvironmentOptions))
            {
                *out = static_cast<ICoreWebView2EnvironmentOptions *>(this);
                AddRef();
                return S_OK;
            }
            *out = nullptr;
            return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return ++m_refs; }
        ULONG STDMETHODCALLTYPE Release() override
        {
            const ULONG refs = --m_refs;
            if (refs == 0)
                delete this;
            return refs;
        }
        HRESULT STDMETHODCALLTYPE get_AdditionalBrowserArguments(LPWSTR *value) override { return copy(m_arguments, value); }
        HRESULT STDMETHODCALLTYPE put_AdditionalBrowserArguments(LPCWSTR value) override { return set(m_arguments, value); }
        HRESULT STDMETHODCALLTYPE get_Language(LPWSTR *value) override { return copy(m_language, value); }
        HRESULT STDMETHODCALLTYPE put_Language(LPCWSTR value) override { return set(m_language, value); }
        HRESULT STDMETHODCALLTYPE get_TargetCompatibleBrowserVersion(LPWSTR *value) override { return copy(m_version, value); }
        HRESULT STDMETHODCALLTYPE put_TargetCompatibleBrowserVersion(LPCWSTR value) override { return set(m_version, value); }
        HRESULT STDMETHODCALLTYPE get_AllowSingleSignOnUsingOSPrimaryAccount(BOOL *allow) override
        {
            if (!allow)
                return E_POINTER;
            *allow = m_singleSignOn;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE put_AllowSingleSignOnUsingOSPrimaryAccount(BOOL allow) override
        {
            m_singleSignOn = allow;
            return S_OK;
        }

    private:
        static HRESULT copy(const std::wstring &text, LPWSTR *out)
        {
            if (!out)
                return E_POINTER;
            *out = static_cast<LPWSTR>(CoTaskMemAlloc((text.size() + 1) * sizeof(wchar_t)));
            if (!*out)
                return E_OUTOFMEMORY;
            std::copy(text.c_str(), text.c_str() + text.size() + 1, *out);
            return S_OK;
        }
        static HRESULT set(std::wstring &text, LPCWSTR value)
        {
            text = value ? value : L"";
            return S_OK;
        }

        std::atomic<ULONG> m_refs{1};
        std::wstring m_arguments;
        std::wstring m_language;
        std::wstring m_version = L"130.0.2849.39"; // the SDK's CORE_WEBVIEW_TARGET_PRODUCT_VERSION (cmake/deps.cmake)
        BOOL m_singleSignOn = FALSE;
    };

    // Test hook (launcher-shots e2e.mjs): TOA_LAUNCHER_DEVTOOLS_PORT=<port> opens WebView2's DevTools protocol on that
    // port of localhost (WebView2's own binding), through the environment options: the launcher's builds did not pass
    // WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS on to the browser. A value of that variable is kept, in front. Unset: no
    // options, as before.
    Com<ICoreWebView2EnvironmentOptions> devToolsOptions()
    {
        const std::string text = environmentValue("TOA_LAUNCHER_DEVTOOLS_PORT");
        if (text.empty())
            return nullptr;
        char *end = nullptr;
        const long port = std::strtol(text.c_str(), &end, 10);
        if (end == text.c_str() || *end != '\0' || port < 1024 || port > 65535)
        {
            pushLine("[toa_launcher] TOA_LAUNCHER_DEVTOOLS_PORT=" + text + " ignored: not a port from 1024 to 65535");
            return nullptr;
        }
        const wchar_t *extra = _wgetenv(L"WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS");
        std::wstring arguments = extra && *extra ? std::wstring(extra) + L' ' : std::wstring();
        arguments += L"--remote-debugging-port=" + std::to_wstring(port);
        return Com<ICoreWebView2EnvironmentOptions>::adopt(new EnvironmentOptions(std::move(arguments)));
    }

    // WebView2 failed to start, or its browser ended while it did: tried again a moment later, a few times at most.
    bool startAgain(HRESULT error)
    {
        logLauncher("WebView2 did not start (" + hex(static_cast<DWORD>(error)) + "): " + systemMessage(static_cast<DWORD>(error)));
        return SetTimer(g.window, kRetryTimer, 1000, nullptr) != 0; // onBrowserGone
    }

    // WebView2 could not start (no runtime: Wine / Proton on Steam Deck and other SteamOS handhelds). Reached from both
    // ways CreateCoreWebView2EnvironmentWithOptions fails: its own return value (a missing runtime fails right there) and
    // the completion handler's error.
    void webViewFailed(HRESULT error)
    {
        if (error != HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) && g.watch.browsers < pagewatch::kBrowsers && startAgain(error))
            return;
        // Also under Wine / Proton (Steam Deck, SteamOS handhelds), which has no WebView2: toa.exe then sets
        // itself up on its first start (src/first_setup.h), so the game can be played without the launcher.
        const bool missing = error == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
        const std::wstring text =
            (missing ? std::wstring(L"The Microsoft Edge WebView2 Runtime is not installed")
                     : L"WebView2 did not start: " + widen(systemMessage(static_cast<DWORD>(error)))) +
            L". The launcher needs it (Proton on Steam Deck and other SteamOS handhelds has none). Install it "
            L"from Microsoft (search for \"WebView2 Runtime\") and start the launcher again, or play without the "
            L"launcher: add toa.exe to your library instead. On its first start it sets itself up from your disc "
            L"image (it asks for it, or put the .iso into this folder).\n\nStart toa.exe now?";
        if (ask(text, MB_ICONERROR | MB_YESNO) == IDYES)
        {
            std::string startError;
            g.uiStarted = false;
            if (startGame(false, {}, startError))
            {
                ShowWindow(g.window, SW_HIDE);
                return;
            }
            ask(widen(startError), MB_ICONERROR);
        }
        DestroyWindow(g.window);
    }

    void startUi()
    {
        if (g.uiStarted)
            return;
        g.uiStarted = true;
        SetTimer(g.window, kWatchTimer, pagewatch::kTickMs, nullptr);
        if (!fileInfo(uiDir() / L"index.html").exists)
        {
            ask(L"The launcher's page is missing: " + (uiDir() / L"index.html").native(), MB_ICONERROR);
            DestroyWindow(g.window);
            return;
        }
        const wchar_t *profile = _wgetenv(L"TOA_LAUNCHER_PROFILE");
        const fs::path userData = profile && *profile ? fs::path(profile) : knownFolder(FOLDERID_LocalAppData) / L"toa_launcher";
        const Com<ICoreWebView2EnvironmentOptions> options = devToolsOptions();
        const HRESULT result = CreateCoreWebView2EnvironmentWithOptions(
            nullptr, userData.c_str(), options.get(),
            callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
                [run = g.browserRun](HRESULT error, ICoreWebView2Environment *environment) -> HRESULT
                {
                    if (run != g.browserRun)
                        return S_OK; // given up meanwhile
                    if (FAILED(error) || !environment)
                    {
                        webViewFailed(error);
                        return S_OK;
                    }
                    environment->AddRef();
                    g.environment = Com<ICoreWebView2Environment>::adopt(environment);
                    const HRESULT asked = environment->CreateCoreWebView2Controller(
                        g.window,
                        callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                            [run](HRESULT error, ICoreWebView2Controller *controller) -> HRESULT
                            {
                                if (run != g.browserRun)
                                {
                                    if (controller)
                                        controller->Close();
                                    return S_OK;
                                }
                                if (FAILED(error) || !controller)
                                {
                                    if (startAgain(error))
                                        return S_OK;
                                    ask(L"WebView2 did not start: " + widen(systemMessage(static_cast<DWORD>(error))), MB_ICONERROR);
                                    DestroyWindow(g.window);
                                    return S_OK;
                                }
                                controller->AddRef();
                                g.controller = Com<ICoreWebView2Controller>::adopt(controller);
                                g.controller->get_CoreWebView2(g.webview.put());
                                applyTheme();
                                resizeWebView();
                                configureWebView();
                                holdBrowser();
                                g.watch.started(GetTickCount64());
                                return S_OK;
                            }).get());
                    if (FAILED(asked))
                        webViewFailed(asked);
                    return S_OK;
                }).get());
        if (FAILED(result))
            webViewFailed(result); // a missing runtime fails here, before any handler runs
    }

    // ---- The window -----------------------------------------------------------------------------------------------

    // The icon resource (id 1) at a size, or null when the exe has none (the default icon then stays).
    HICON loadIcon(HINSTANCE instance, int width, int height)
    {
        return static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(1), IMAGE_ICON, width, height, LR_DEFAULTCOLOR | LR_SHARED));
    }

    // An icon of at least `pixels` from the disc's picture (the closest size above, else the largest), or null.
    HICON discIcon(int pixels)
    {
        const toa::game_icon::Image *pick = nullptr;
        for (const toa::game_icon::Image &image : g.discIcons)
        {
            if (image.size >= pixels)
            {
                pick = &image;
                break;
            }
        }
        if (!pick && !g.discIcons.empty())
            pick = &g.discIcons.back();
        if (!pick)
            return nullptr;
        BITMAPV5HEADER header{};
        header.bV5Size = sizeof(header);
        header.bV5Width = pick->size;
        header.bV5Height = -pick->size; // top-down
        header.bV5Planes = 1;
        header.bV5BitCount = 32;
        header.bV5Compression = BI_BITFIELDS;
        header.bV5RedMask = 0x00ff0000;
        header.bV5GreenMask = 0x0000ff00;
        header.bV5BlueMask = 0x000000ff;
        header.bV5AlphaMask = 0xff000000;
        void *bits = nullptr;
        HBITMAP color = CreateDIBSection(nullptr, reinterpret_cast<BITMAPINFO *>(&header), DIB_RGB_COLORS, &bits, nullptr, 0);
        // all zero: the colour bitmap's alpha decides (rows of a 1 bit bitmap are WORD aligned)
        const std::vector<uint8_t> zero(size_t((pick->size + 15) / 16) * 2u * size_t(pick->size), 0u);
        HBITMAP mask = CreateBitmap(pick->size, pick->size, 1, 1, zero.data());
        HICON icon = nullptr;
        if (color && mask && bits)
        {
            auto *out = static_cast<uint8_t *>(bits);
            for (size_t i = 0; i < size_t(pick->size) * size_t(pick->size); ++i)
            {
                out[i * 4 + 0] = pick->rgba[i * 4 + 2];
                out[i * 4 + 1] = pick->rgba[i * 4 + 1];
                out[i * 4 + 2] = pick->rgba[i * 4 + 0];
                out[i * 4 + 3] = pick->rgba[i * 4 + 3];
            }
            ICONINFO info{};
            info.fIcon = TRUE;
            info.hbmMask = mask;
            info.hbmColor = color;
            icon = CreateIconIndirect(&info);
        }
        if (color)
            DeleteObject(color);
        if (mask)
            DeleteObject(mask);
        if (icon)
            g.discIconHandles.push_back(icon);
        return icon;
    }

    // Big (title bar, Alt+Tab) and small (taskbar, title) icons at the window's monitor DPI: Mieu from the disc when it
    // was read (applyDiscIcon), else the exe's own icon.
    void setWindowIcons(HWND window)
    {
        const UINT dpi = GetDpiForWindow(window);
        const HINSTANCE instance = GetModuleHandleW(nullptr);
        const int bigWidth = GetSystemMetricsForDpi(SM_CXICON, dpi), smallWidth = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
        std::vector<HICON> old;
        old.swap(g.discIconHandles);
        HICON big = discIcon(bigWidth);
        HICON smallIcon = discIcon(smallWidth);
        if (!big)
            big = loadIcon(instance, bigWidth, GetSystemMetricsForDpi(SM_CYICON, dpi));
        if (!smallIcon)
            smallIcon = loadIcon(instance, smallWidth, GetSystemMetricsForDpi(SM_CYSMICON, dpi));
        if (big)
            SendMessageW(window, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(big));
        if (smallIcon)
            SendMessageW(window, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(smallIcon));
        for (HICON icon : old) // no longer in use by the window
            DestroyIcon(icon);
    }

    // Mieu from the disc image `iso` (about 75 ms), empty when it cannot be read. Safe on another thread.
    std::vector<toa::game_icon::Image> readDiscIcons(const fs::path &iso)
    {
        std::vector<toa::game_icon::Image> icons;
        std::string error;
        if (!iso.empty())
            toa::game_icon::load(iso, icons, error); // leaves icons empty when it fails
        return icons;
    }

    // Reads and sets it (a chosen image). Failing leaves the earlier icon.
    void applyDiscIcon(const fs::path &iso)
    {
        std::vector<toa::game_icon::Image> icons = readDiscIcons(iso);
        if (icons.empty())
            return;
        g.discIcons = std::move(icons);
        if (g.window)
            setWindowIcons(g.window);
    }

    LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
    {
        switch (message)
        {
        case WM_SIZE:
            // Minimized (while the game runs): the page stops drawing, which leaves the GPU to the game.
            if (g.controller)
                g.controller->put_IsVisible(wParam != SIZE_MINIMIZED);
            resizeWebView();
            return 0;
        case WM_MOVE:
            if (g.controller)
                g.controller->NotifyParentWindowPositionChanged();
            break;
        case WM_DPICHANGED:
        {
            const RECT *suggested = reinterpret_cast<const RECT *>(lParam);
            SetWindowPos(window, nullptr, suggested->left, suggested->top, suggested->right - suggested->left,
                         suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
            setWindowIcons(window);
            return 0;
        }
        case WM_GETMINMAXINFO:
        {
            const UINT dpi = GetDpiForWindow(window);
            auto *limits = reinterpret_cast<MINMAXINFO *>(lParam);
            limits->ptMinTrackSize = {MulDiv(860, static_cast<int>(dpi), 96), MulDiv(580, static_cast<int>(dpi), 96)};
            return 0;
        }
        case WM_ACTIVATE:
            if (LOWORD(wParam) != WA_INACTIVE && g.controller)
                g.controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
            break;
        case WM_SETTINGCHANGE:
            if (lParam && wcscmp(reinterpret_cast<const wchar_t *>(lParam), L"ImmersiveColorSet") == 0)
                applyTheme();
            break;
        case WM_ERASEBKGND:
        {
            RECT area{};
            GetClientRect(window, &area);
            HBRUSH brush = CreateSolidBrush(colourRef(g.colours.surface));
            FillRect(reinterpret_cast<HDC>(wParam), &area, brush);
            DeleteObject(brush);
            return 1;
        }
        case WM_COPYDATA:
        {
            const auto *data = reinterpret_cast<const COPYDATASTRUCT *>(lParam);
            if (g.managedPlay)
                return FALSE;
            if (data->dwData != kCopyShow && data->dwData != kCopyPlay)
                break;
            if (data->dwData == kCopyPlay && !gameRunning())
            {
                std::string error;
                if (startGame(false, {}, error))
                    emit("gameStarted", Value::object().set("pid", g.game.pid));
                else if (g.uiStarted)
                    emit("notice", Value::object().set("text", error));
            }
            if (!g.uiStarted)
                startUi();
            ShowWindow(window, IsIconic(window) ? SW_RESTORE : SW_SHOW);
            SetForegroundWindow(window);
            return TRUE;
        }
        case WM_TIMER:
            if (wParam == kLogTimer)
                flushLog();
            else if (wParam == kCaptureTimer)
                capturePage();
            else if (wParam == kUpdateTimer)
                updateProgressTick();
            else if (wParam == kPrebakeTimer)
            {
                KillTimer(window, kPrebakeTimer);
                prebakeSync();
            }
            else if (wParam == kWatchTimer)
                watchTick();
            else if (wParam == kRetryTimer)
            {
                KillTimer(window, kRetryTimer);
                onBrowserGone(g.browserRun);
            }
            else if (wParam == kBackgroundTimer)
                prebakeSync(); // the background bake's progress, or the launcher's own bake once it ended
            return 0;
        case WM_APP_POST:
        {
            std::unique_ptr<std::string> text(reinterpret_cast<std::string *>(lParam));
            postToPage(*text);
            return 0;
        }
        case WM_APP_EXITED:
            onGameExited(static_cast<DWORD>(wParam));
            return 0;
        case WM_APP_PREBAKE_EXITED:
            onPrebakeExited(static_cast<DWORD>(wParam), static_cast<unsigned>(lParam));
            return 0;
        case WM_APP_BROWSER_GONE:
            onBrowserGone(static_cast<unsigned>(wParam));
            return 0;
        case WM_APP_PREBAKE_SYNC:
            prebakeSync();
            return 0;
        case WM_CLOSE:
            // The page asks first (the game keeps running, a file job would stop half-way); closing again while it
            // asks closes, so a page that does not answer cannot keep the window open.
            if (g.uiStarted && g.webview && !g.quitConfirmed && !g.closeAsked && (gameRunning() || g.busy))
            {
                g.closeAsked = true;
                emit("closeRequested", Value::object().set("running", gameRunning()).set("busy", g.busy.load()).set("installing", g.installing.load()));
                if (IsIconic(window))
                    ShowWindow(window, SW_RESTORE);
                return 0;
            }
            // An install that is replacing files finishes first (it takes a moment); one still downloading or checking
            // stops at its next step, and every file stays as it was.
            if (g.installing)
            {
                int idle = update::kIdle;
                if (!g.updateProgress.gate.compare_exchange_strong(idle, update::kClosing) && idle == update::kReplacing)
                {
                    g.closeAfterInstall = true; // the install's job closes the window when it is done
                    return 0;
                }
            }
            DestroyWindow(window);
            return 0;
        case WM_DESTROY:
        {
            const bool detach = prebakeDetachWanted();
            if (g.controller)
                g.controller->Close();
            g.controller.reset();
            g.webview.reset();
            g.environment.reset();
            if (g.game.reader.joinable())
                g.game.reader.detach(); // the game goes on without the launcher
            stopPrebake(2000);          // the bake does not: a background one goes on from where it ended
            if (g.prebake.job)
                CloseHandle(g.prebake.job);
            g.prebake.job = nullptr;
            if (detach)
                startDetachedPrebake();
            PostQuitMessage(0);
            return 0;
        }
        }
        return DefWindowProcW(window, message, wParam, lParam);
    }

    // The window's first size: 1180 x 760 at 100 %, centred on the primary monitor's work area, and never larger.
    RECT initialRect()
    {
        RECT work{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        const UINT dpi = GetDpiForSystem();
        int width = MulDiv(1180, static_cast<int>(dpi), 96);
        int height = MulDiv(760, static_cast<int>(dpi), 96);
        const std::string size = environmentValue("TOA_LAUNCHER_SIZE");
        if (int w = 0, h = 0; std::sscanf(size.c_str(), "%dx%d", &w, &h) == 2 && w >= 640 && h >= 480 && w <= 4096 && h <= 4096)
        {
            width = MulDiv(w, static_cast<int>(dpi), 96);
            height = MulDiv(h, static_cast<int>(dpi), 96);
        }
        width = std::min<int>(width, (work.right - work.left) * 95 / 100);
        height = std::min<int>(height, (work.bottom - work.top) * 95 / 100);
        const int left = work.left + ((work.right - work.left) - width) / 2;
        const int top = work.top + ((work.bottom - work.top) - height) / 2;
        return {left, top, left + width, top + height};
    }
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; argv && i < argc; ++i)
        if (wcscmp(argv[i], L"--play") == 0)
            g.playOnly = true;
        else if (wcscmp(argv[i], L"--updated") == 0)
            g.updated = true;
    g.managedPlay = recomp::managed() && g.playOnly;
    fs::path image;
    if (g.managedPlay && argc >= 3 && wcscmp(argv[1], L"--play") == 0)
        image = fs::path(argv[2]).make_preferred();
    LocalFree(argv);

    // One launcher at a time (two would write toa.ini and the saves together): a second start hands over.
    HANDLE single = CreateMutexW(nullptr, FALSE, L"Local\\ToaLauncher.SLUS-21386");
    g.single = single;
    if (!single && recomp::managed())
    {
        MessageBoxW(nullptr, L"Cannot lock the game folder. Close other copies and try again.", kTitle, MB_OK | MB_ICONERROR);
        return 1;
    }
    if (single && GetLastError() == ERROR_ALREADY_EXISTS)
    {
        // A running launcher has a different environment (in particular RL_SESSION).
        if (recomp::managed())
        {
            MessageBoxW(nullptr, L"Close the other launcher first.", kTitle, MB_OK | MB_ICONERROR);
            return 1;
        }
        if (HWND other = FindWindowW(kWindowClass, nullptr))
        {
            COPYDATASTRUCT data{g.playOnly ? kCopyPlay : kCopyShow, 0, nullptr};
            DWORD_PTR result = 0;
            SendMessageTimeoutW(other, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&data), SMTO_ABORTIFHUNG, 3000, &result);
            AllowSetForegroundWindow(ASFW_ANY);
        }
        return 0;
    }

    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)))
    {
        if (g.managedPlay)
            MessageBoxW(nullptr, L"Windows could not start the launcher.", kTitle, MB_OK | MB_ICONERROR);
        return 1;
    }
    g.instance = instance;
    g.exeDir = exeDirectory();
    g.quiver = toa::quiver::manages(g.exeDir);
    if (!recomp::managed())
        startUpdateCleanup();
    if (g.managedPlay)
    {
        std::string problem = recomp::prepare(g.exeDir, image, g_release, [] { return otherGameProcess() != 0; });
        std::string note;
        if (problem.empty() && !texpack::recover(texRootDir(), note))
            problem = "Could not finish restoring the texture pack. " + note;
        if (!problem.empty())
        {
            MessageBoxW(nullptr, widen(problem).c_str(), kTitle, MB_OK | MB_ICONERROR);
            return 1;
        }
    }
    else
        startTexImportRecover();
    if (const wchar_t *capture = _wgetenv(L"TOA_LAUNCHER_CAPTURE"); capture && *capture)
        g.capturePath = capture;
    const config::Loaded ini = config::load(iniPath());
    g.theme = settingValue(ini, "Launcher", "Theme", "system");
    g.prebake.paused = settingValue(ini, "Launcher", "PrebakePaused", "0") == "1";
    if (const std::string theme = environmentValue("TOA_LAUNCHER_THEME"); !g.capturePath.empty() && !theme.empty())
        g.theme = theme;

    // read beside the window's creation, set once it exists
    std::future<std::vector<toa::game_icon::Image>> discIconJob = std::async(readDiscIcons, effectiveIso(ini).path);

    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = windowProc;
    windowClass.hInstance = instance;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    // resources/toa.ico (resource id 1, cmake/toa_icon.cmake): the sizes the system asks for, here and again per monitor
    // DPI in setWindowIcons() (which prefers Mieu from the disc when it was read). Without the resource both stay empty.
    windowClass.hIcon = loadIcon(instance, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON));
    windowClass.hIconSm = loadIcon(instance, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON));
    windowClass.lpszClassName = kWindowClass;
    RegisterClassExW(&windowClass);
    const RECT rect = initialRect();
    g.window = CreateWindowExW(0, kWindowClass, kTitle, WS_OVERLAPPEDWINDOW, rect.left, rect.top, rect.right - rect.left,
                               rect.bottom - rect.top, nullptr, nullptr, instance, nullptr);
    if (!g.window)
    {
        if (g.managedPlay)
            MessageBoxW(nullptr, L"Windows could not start the launcher.", kTitle, MB_OK | MB_ICONERROR);
        return 1;
    }
    g.discIcons = discIconJob.get(); // Mieu from the player's disc, else the exe's own icon
    setWindowIcons(g.window);
    applyTheme();

    if (g.playOnly)
    {
        std::string error;
        if (!startGame(false, {}, error))
        {
            if (g.managedPlay)
            {
                MessageBoxW(nullptr, widen(error).c_str(), kTitle, MB_OK | MB_ICONERROR);
                return 1;
            }
            g.lastRun = Value::object().set("failed", true).set("message", error).set("code", -1).set("seconds", 0);
            ShowWindow(g.window, show);
            startUi();
        }
    }
    else
    {
        ShowWindow(g.window, g.capturePath.empty() ? show : SW_SHOWNOACTIVATE);
        startUi();
    }

    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    CoUninitialize();
    if (g.single)
        CloseHandle(g.single);
    return g.playStatus;
}
