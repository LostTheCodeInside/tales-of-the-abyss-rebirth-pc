// Tales of the Abyss.app: the launcher for macOS. The same page (launcher/ui) and the same commands as
// toa_launcher.exe (launcher.cpp), in a WKWebView. The data root is the folder that holds the .app (toa, toa.ini,
// memcards/, savedata/, states/, logs/, backups/), or TOA_LAUNCHER_ROOT.
//
// The command handlers mirror launcher.cpp one for one (same names, arguments, replies and events): a change there
// belongs here too. Platform pieces: posix_spawn instead of CreateProcess, NSOpenPanel instead of IFileOpenDialog,
// NSWorkspace instead of ShellExecute, a Finder alias / .webloc instead of a .lnk, flock instead of a named mutex.

#import <Cocoa/Cocoa.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <WebKit/WebKit.h>

#include "../achievements_json.h"
#include "../cheats_json.h"
#include "../config.h"
#include "../disc.h"
#include "../json.h"
#include "../memcard.h"
#include "../managed_play.h"
#include "../release.h"
#include "../save_import.h"
#include "../saves.h"
#include "../theme.h"
#include "../util.h"
#include "display_auto.h"

#include <libproc.h>
#include <signal.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern char **environ;

namespace
{
    using json::Value;
    using namespace toa;

    constexpr const char *kVersion = TOA_VERSION; // project(VERSION) in the top CMakeLists.txt
    constexpr const char *kDefaultIso = "Tales of the Abyss (USA).iso";
    NSString *const kScheme = @"toa-app"; // toa-app://app/ = launcher/ui, toa-app://art/ = <root>/launcher-art
    NSString *const kUrlScheme = @"toa-launcher"; // toa-launcher://play from the desktop shortcut

    constexpr size_t kMaxPendingLines = 4000u;
    constexpr size_t kMaxTailLines = 40u;
    constexpr size_t kMaxLineBytes = 2000u;
    constexpr uint64_t kMaxLogBytes = 64ull << 20;
    constexpr size_t kMaxMessageBytes = 1u << 20;
    constexpr uint64_t kMaxServedBytes = 32ull << 20;

    constexpr const char *kOverrides[] = {"TOA_ISO",          "PS2X_GS_SCALE",   "PS2X_PCSX2_VSYNC",
                                          "PS2X_ASPECT",      "PS2X_PCSX2_FXAA", "PS2X_PCSX2_ANISOTROPY",
                                          "PS2X_SHOW_FPS",    "PS2X_GS_RENDERER", "PS2X_AUDIO_MUTE", "PS2X_AUDIO_VOL_MUSIC", "PS2X_AUDIO_VOL_EFFECTS", "PS2X_AUDIO_VOL_VOICE", "PS2X_AUDIO_VOL_MOVIE",
                                          "PS2X_FAST_LOAD", "PS2X_SKIP_INTRO", "PS2X_EXTRA_ARTES", "PS2X_L2_SWITCH", "PS2X_STICK_ZONE", "PS2X_BATTLE_SUBS", "TOA_AUTO_TEXT", "PS2X_SPU2_INTERP",
                                          "PS2X_ADX_RESAMPLE", "PS2X_PAD1", "PS2X_FRAME_RATE", "PS2X_FIELD_60",
                                          "PS2X_FF_MODE", "PS2X_FF_KEY", "PS2X_FF_PAD", "PS2X_MOUSE_CAMERA", "PS2X_MOUSE_SPEED",
                                          "PS2X_NATIVE_ANISOTROPY", "PS2X_WIDESCREEN"};

    // What toa needs on the Mac when the environment does not say otherwise (the play copy's launch script).
    constexpr std::pair<const char *, const char *> kMacDefaults[] = {{"PS2X_HOST_WINDOW", "sdl3"},
                                                                      {"PS2X_GS_RENDERER", "native-vk"}};

    struct Game
    {
        pid_t pid = 0; // the toa this launcher spawned; 0 when none runs
        std::thread reader;
        double startedAt = 0;
        bool stoppedByUser = false;
        std::mutex mutex;
        std::deque<std::string> pending;
        size_t dropped = 0;
        std::deque<std::string> tail;
    };

    struct App
    {
        fs::path exeDir; // the data root (named as in launcher.cpp, where it is the exe's folder)
        fs::path uiDir;
        NSWindow *window = nil;
        WKWebView *webview = nil;
        NSTimer *logTimer = nil;
        bool playOnly = false;
        bool managedPlay = false;
        int playStatus = 0;
        bool uiStarted = false;
        bool pageLoaded = false;
        Game game;
        std::atomic<bool> busy{false};
        bool quitConfirmed = false;
        bool closeAsked = false;
        std::string theme = "system";
        std::string page = "play"; // the open page (cmdPage)
        Value lastRun;
        std::string capturePath;
        std::string e2ePath; // test hook: TOA_LAUNCHER_E2E=<script.js>, its result to TOA_LAUNCHER_E2E_OUT
        int lockFd = -1;
        // The game's files taken from the disc image into disc/ (extractDiscFiles on a worker thread, as launcher.cpp).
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
    };
    App g;

    void onMain(dispatch_block_t block) { dispatch_async(dispatch_get_main_queue(), block); }

    // ---- Paths and facts ------------------------------------------------------------------------------------------

    fs::path iniPath() { return g.exeDir / "toa.ini"; }
    // The release of the chosen disc image (release.h): set by discStatus, read by the paths below. USA until a
    // Japanese image is chosen.
    std::atomic<const Release *> g_release{&usaRelease()};
    const Release &release() { return *g_release.load(); }
    fs::path gameExe() { return g.exeDir / release().game; }
    fs::path cardsDir() { return g.exeDir / fs::path(release().cardFolder); } // memcards | memcards-jp
    fs::path logsDir() { return g.exeDir / "logs"; }
    fs::path artDir() { return g.exeDir / "launcher-art"; }

    std::string environmentValue(const char *name)
    {
        const char *value = std::getenv(name);
        return value ? value : std::string();
    }

    fs::path shaderCache()
    {
        const std::string dataDir = environmentValue("PS2X_DATA_DIR");
        // shadercache/ (before 0.1.0 shadercache_pcsx2/): renamed once, as toa does; when the rename fails it stays in use.
        const fs::path base = dataDir.empty() ? g.exeDir : pathFromUtf8(dataDir);
        const fs::path cache = base / "shadercache", old = base / "shadercache_pcsx2";
        std::error_code ec;
        if (!fs::exists(cache, ec) && fs::is_directory(old, ec))
        {
            fs::rename(old, cache, ec);
            if (ec)
                return old;
        }
        return cache;
    }

    // The player's own .pnach files (src/cheats.cpp): toa reads them from here.
    fs::path cheatsDir()
    {
        const std::string dataDir = environmentValue("PS2X_DATA_DIR");
        return (dataDir.empty() ? g.exeDir : pathFromUtf8(dataDir)) / "cheats";
    }

    std::string lowerPath(const fs::path &path)
    {
        std::string text = utf8(path);
        for (char &ch : text)
            ch = static_cast<char>(ch >= 'A' && ch <= 'Z' ? ch + 32 : ch);
        return text;
    }

    std::string realPath(const fs::path &path)
    {
        char resolved[PATH_MAX];
        return ::realpath(path.c_str(), resolved) ? std::string(resolved) : utf8(path);
    }

    // A toa from <root>/toa that the launcher did not start. Read only: processes are looked at by their exact
    // executable path, never signalled.
    pid_t otherGameProcess()
    {
        const std::string wanted = realPath(gameExe());
        const int bytes = proc_listpids(PROC_ALL_PIDS, 0, nullptr, 0);
        if (bytes <= 0)
            return 0;
        std::vector<pid_t> pids(static_cast<size_t>(bytes) / sizeof(pid_t) + 16u);
        const int got = proc_listpids(PROC_ALL_PIDS, 0, pids.data(), static_cast<int>(pids.size() * sizeof(pid_t)));
        for (int i = 0; i < got / static_cast<int>(sizeof(pid_t)); ++i)
        {
            const pid_t pid = pids[static_cast<size_t>(i)];
            if (pid <= 0 || pid == g.game.pid)
                continue;
            char image[PROC_PIDPATHINFO_MAXSIZE];
            if (proc_pidpath(pid, image, sizeof(image)) > 0 && wanted == image)
                return pid;
        }
        return 0;
    }

    bool gameRunning() { return g.game.pid != 0; }

    std::string savesLocked()
    {
        if (gameRunning())
            return "Close the game first: it may be writing the memory card.";
        if (const pid_t pid = otherGameProcess())
            return "toa is running (process " + std::to_string(pid) + "): close it first.";
        return {};
    }

    // ---- Messages to the page -------------------------------------------------------------------------------------

    // The page shows it when it cannot start (bridge.js).
    void tellFault(NSError *problem)
    {
        NSString *text = problem.userInfo[@"WKJavaScriptExceptionMessage"];
        if (![text isKindOfClass:[NSString class]])
            text = problem.localizedDescription;
        Value message = Value::object();
        message.set("fault", std::string(text ? text.UTF8String : "unknown error"));
        NSString *script = [NSString stringWithFormat:@"window.__toaDeliver(%@)", [NSString stringWithUTF8String:json::dump(message).c_str()]];
        [g.webview evaluateJavaScript:script completionHandler:nil];
    }

    // The shim in the page (kShim) hands the object to bridge.js as event.data, like PostWebMessageAsJson.
    void postToPage(const std::string &message)
    {
        if (!g.webview || !g.pageLoaded)
        {
            std::fprintf(stderr, "toa_launcher: message to the page dropped, no page yet: %.32s\n", message.c_str());
            return;
        }
        NSString *script = [NSString stringWithFormat:@"window.__toaDeliver(%@)", [NSString stringWithUTF8String:message.c_str()]];
        if (script)
            [g.webview evaluateJavaScript:script
                        completionHandler:^(id, NSError *problem) {
                            if (problem)
                                tellFault(problem);
                        }];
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
            auto text = std::make_shared<std::string>(json::dump(message));
            onMain(^{ postToPage(*text); });
        }).detach();
    }

    // ---- Theme ----------------------------------------------------------------------------------------------------

    // The page's surface colour (theme.h) behind the page, so no white flash on start.
    NSColor *surfaceColor()
    {
        const std::string theme = g.theme, page = g.page; // the block keeps its own copies
        return [NSColor colorWithName:nil dynamicProvider:^NSColor *(NSAppearance *appearance) {
            const bool dark = [[appearance bestMatchFromAppearancesWithNames:@[NSAppearanceNameAqua, NSAppearanceNameDarkAqua]]
                isEqualToString:NSAppearanceNameDarkAqua];
            const std::uint32_t rgb = toa::look::colours(theme, page, dark).surface;
            return [NSColor colorWithSRGBRed:(rgb >> 16 & 0xFF) / 255.0 green:(rgb >> 8 & 0xFF) / 255.0 blue:(rgb & 0xFF) / 255.0 alpha:1];
        }];
    }

    void applyTheme()
    {
        NSAppearance *appearance = nil; // "system": follow macOS
        if (g.theme != "system")
            appearance = [NSAppearance appearanceNamed:toa::look::colours(g.theme, g.page, false).dark ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua];
        NSApp.appearance = appearance;
        if (g.window)
            g.window.backgroundColor = surfaceColor();
    }

    // ---- Settings and disc (as launcher.cpp) ----------------------------------------------------------------------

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
        std::string source;
    };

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

    // TOA_DISC wins, as in toa (src/main.cpp); else disc/ found upwards from the data root.
    fs::path discFolder()
    {
        if (const std::string env = environmentValue("TOA_DISC"); !env.empty())
            return pathFromUtf8(env);
        return findReleaseDiscFolder(release(), g.exeDir);
    }

    Value discStatus(const config::Loaded &ini)
    {
        const IsoChoice iso = effectiveIso(ini);
        // The image decides the release first: the program, the game files folder and the data folders follow it.
        const DiscInfo disc = iso.path.empty() ? DiscInfo{} : inspectDisc(iso.path);
        const Release *chosen = releaseForSerial(disc.serial);
        if (chosen)
            g_release.store(chosen);
        Value status = Value::object();
        status.set("release", Value::object()
                                  .set("id", release().id)
                                  .set("label", release().label)
                                  .set("serial", release().serial)
                                  .set("game", release().game)
                                  .set("cardFolder", release().cardFolder));
        status.set("iso", utf8(iso.path)).set("source", iso.source);
        status.set("gameExe", fileInfo(gameExe()).exists);
        status.set("discFolder", utf8(discFolder()));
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

    // An event for the page from a worker thread: posted on the main queue, where the web view lives.
    void emitFromWorker(const char *event, Value data)
    {
        Value message = Value::object();
        message.set("event", event).set("data", std::move(data));
        auto text = std::make_shared<std::string>(json::dump(message));
        onMain(^{ postToPage(*text); });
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

    // The game's files come from the player's own image, as in launcher.cpp: when the chosen image is the USA disc and
    // no disc/ folder is found, they are written to disc/ in the data root on a worker thread (the page shows file n of
    // 11, then Game files). A failed run is not repeated for the same image unless `retry` (a new image, or Try again).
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
        const fs::path out = g.exeDir / r.discFolder;
        std::thread([iso, out, replace, &r]
        {
            ExtractResult result;
            try
            {
                result = extractDiscFiles(iso, out, r.files, r.fileCount, extractProgress, nullptr, replace);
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

    // The screen the window is on, in pixels, and what "Auto (monitor)" picks there (src/display_auto.h).
    Value displayJson()
    {
        display_auto::Monitor monitor;
        NSScreen *screen = g.window.screen ?: NSScreen.mainScreen;
        if (screen)
        {
            const CGFloat factor = screen.backingScaleFactor;
            monitor.ok = true;
            monitor.width = static_cast<int>(std::lround(screen.frame.size.width * factor));
            monitor.height = static_cast<int>(std::lround(screen.frame.size.height * factor));
            monitor.hz = static_cast<double>(screen.maximumFramesPerSecond);
        }
        const display_auto::Resolved resolved = display_auto::resolve(monitor);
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

    std::string webkitVersion()
    {
        NSBundle *webkit = [NSBundle bundleForClass:[WKWebView class]];
        NSString *version = [webkit objectForInfoDictionaryKey:@"CFBundleShortVersionString"] ?: @"";
        return std::string("WebKit ") + version.UTF8String;
    }

    // No Renderer key: toa starts with native-vk here (kMacDefaults), so the page shows that, not config.cpp's
    // pcsx2. Display only: toa.ini gets the key when the user picks a renderer.
    const char *fallbackOf(const config::Setting &setting)
    {
        return std::string(setting.section) + "." + setting.key == "Display.Renderer" ? "native-vk" : setting.fallback;
    }

    // The settings as the pages show them (init, and settings: toa.ini again after the game's own panel wrote it).
    Value settingsJson(const config::Loaded &ini)
    {
        Value settings = Value::object();
        for (const config::Setting &setting : config::settings())
            settings.set(std::string(setting.section) + "." + setting.key, settingValue(ini, setting.section, setting.key, fallbackOf(setting)));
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
            defaults.set(std::string(setting.section) + "." + setting.key, fallbackOf(setting));
        Value rejected = Value::array();
        for (const std::string &entry : ini.rejected)
            rejected.push(entry);
        Value overrides = Value::array();
        for (const char *name : kOverrides)
            if (!environmentValue(name).empty())
                overrides.push(name);

        Value init = Value::object();
        init.set("version", kVersion).set("platform", std::string("macos")).set("webview", webkitVersion());
        init.set("exeDir", utf8(g.exeDir)).set("ini", utf8(iniPath()));
        // Quiver writes its marker beside the .app it installed, not into a data root
        if (!recomp::managed() && toa::quiver::manages(fs::path(NSBundle.mainBundle.bundlePath.fileSystemRepresentation).parent_path()))
            init.set("updatesBy", std::string("quiver"));
        init.set("settings", std::move(settings)).set("defaults", std::move(defaults));
        init.set("pad", padJson(ini, false)).set("padDefaults", padJson(ini, true));
        init.set("rejected", std::move(rejected)).set("iniError", ini.error);
        init.set("overrides", std::move(overrides));
        init.set("display", displayJson());
        init.set("disc", discStatusChecked(ini)).set("states", statesJson());
        init.set("running", gameRunning()).set("art", artJson());
        init.set("lastRun", g.lastRun);
        if (!g.capturePath.empty() || !g.e2ePath.empty())
        {
            Value test = Value::object();
            test.set("page", environmentValue("TOA_LAUNCHER_PAGE")).set("theme", environmentValue("TOA_LAUNCHER_THEME"));
            init.set("test", std::move(test));
        }
        return init;
    }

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
        result.set("accepted", error.empty()).set("error", error).set("path", utf8(path));
        result.set("disc", discStatusChecked(config::load(iniPath()), error.empty()));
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
            g.game.pending.pop_front();
            ++g.game.dropped;
        }
    }

    void writeText(FILE *file, const std::string &text)
    {
        if (file)
            std::fwrite(text.data(), 1, text.size(), file);
    }

    void onGameExited(int status);

    // Reads toa's output until it closes, into logs/last_run.log and the page's queue, then reaps it.
    void readerMain(int pipe, FILE *log, pid_t pid)
    {
        uint64_t logged = 0;
        std::string partial;
        std::vector<char> buffer(16384);
        for (;;)
        {
            const ssize_t got = ::read(pipe, buffer.data(), buffer.size());
            if (got < 0 && errno == EINTR)
                continue;
            if (got <= 0)
                break;
            if (logged < kMaxLogBytes)
            {
                writeText(log, std::string(buffer.data(), static_cast<size_t>(got)));
                logged += static_cast<uint64_t>(got);
                if (logged >= kMaxLogBytes)
                    writeText(log, "\n[toa_launcher] the log stops here (64 MB)\n");
            }
            partial.append(buffer.data(), static_cast<size_t>(got));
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
        if (!partial.empty())
            pushLine(partial);
        // Wait without reaping (WNOWAIT): the zombie keeps the pid ours until onGameExited reaps it on the main queue,
        // the queue cmdStop's delayed SIGKILL runs on, so that kill can never hit a reaped, reused pid.
        siginfo_t info{};
        while (::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOWAIT) < 0 && errno == EINTR)
        {
        }
        char footer[96];
        if (info.si_code == CLD_KILLED || info.si_code == CLD_DUMPED)
            std::snprintf(footer, sizeof(footer), "\n[toa_launcher] toa ended by signal %d (%s)\n", info.si_status,
                          strsignal(info.si_status));
        else
            std::snprintf(footer, sizeof(footer), "\n[toa_launcher] toa ended with code %d\n", info.si_status);
        writeText(log, footer);
        ::close(pipe);
        if (log)
            std::fclose(log);
        onMain(^{ onGameExited(pid); });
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

    // The child's environment: ours, the Mac defaults where unset, PS2X_STATE_LOAD_AT for a resume only.
    std::vector<std::string> childEnvironment(const std::string &loadAt)
    {
        std::vector<std::string> entries;
        for (char **entry = environ; entry && *entry; ++entry)
            if (std::strncmp(*entry, "PS2X_STATE_LOAD_AT=", 19) != 0)
                entries.emplace_back(*entry);
        for (const auto &[name, value] : kMacDefaults)
            if (environmentValue(name).empty())
                entries.push_back(std::string(name) + "=" + value);
        if (!loadAt.empty())
            entries.push_back("PS2X_STATE_LOAD_AT=" + loadAt);
        return entries;
    }

    bool startGame(bool resume, const std::string &state, std::string &error)
    {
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
        if (::access(gameExe().c_str(), X_OK) != 0)
        {
            error = utf8(gameExe().filename()) + " is missing: it belongs next to Tales of the Abyss.app (" + utf8(g.exeDir) + ").";
            return false;
        }
        if (const pid_t pid = otherGameProcess())
        {
            error = "toa is already running (process " + std::to_string(pid) + ").";
            return false;
        }
        std::string loadAt;
        if (resume)
        {
            const auto file = childPath(g.exeDir / "states", state);
            if (!config::validStateName(state) || !file || !fileInfo(*file).exists)
            {
                error = "The save state " + state + " is not in states/.";
                return false;
            }
            loadAt = "30:states/" + state;
        }
        std::error_code ec;
        fs::create_directories(logsDir(), ec);
        const fs::path logPath = logsDir() / "last_run.log";
        moveFile(logPath, logsDir() / "previous_run.log", true);
        FILE *log = std::fopen(logPath.c_str(), "wbe"); // null: the game still runs, the page gets the output

        int fds[2];
        if (::pipe(fds) != 0)
        {
            error = "No pipe for the game's output: " + systemMessage(errno);
            if (log)
                std::fclose(log);
            return false;
        }
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
        posix_spawn_file_actions_adddup2(&actions, fds[1], 1);
        posix_spawn_file_actions_adddup2(&actions, fds[1], 2);
        // posix_spawn_file_actions_addchdir is macOS 26 and later; the _np form works from 10.15 (the app needs 13).
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        posix_spawn_file_actions_addchdir_np(&actions, g.exeDir.c_str());
#pragma clang diagnostic pop
        posix_spawnattr_t attributes;
        posix_spawnattr_init(&attributes);
        // Only stdin/out/err go to toa (no other descriptor leaks), in its own process group (a Ctrl+C meant for the
        // launcher's terminal does not reach it), with default signal handling.
        sigset_t all;
        sigfillset(&all);
        // The game may outlive this launcher and its log reader.
        if (!environmentValue("RL_SESSION").empty() && environmentValue("PS2X_RECOMP_LAUNCHER") != "0")
            sigdelset(&all, SIGPIPE);
        sigset_t none;
        sigemptyset(&none);
        posix_spawnattr_setsigdefault(&attributes, &all);
        posix_spawnattr_setsigmask(&attributes, &none);
        posix_spawnattr_setpgroup(&attributes, 0);
        posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETPGROUP |
                                                  POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
        const std::vector<std::string> environment = childEnvironment(loadAt);
        std::vector<char *> envp;
        for (const std::string &entry : environment)
            envp.push_back(const_cast<char *>(entry.c_str()));
        envp.push_back(nullptr);
        const std::string exe = utf8(gameExe());
        char *argv[] = {const_cast<char *>(exe.c_str()), nullptr};
        pid_t pid = 0;
        const int started = posix_spawn(&pid, exe.c_str(), &actions, &attributes, argv, envp.data());
        posix_spawn_file_actions_destroy(&actions);
        posix_spawnattr_destroy(&attributes);
        ::close(fds[1]);
        if (started != 0)
        {
            error = "toa did not start: " + systemMessage(started);
            ::close(fds[0]);
            if (log)
                std::fclose(log);
            return false;
        }
        ::fcntl(fds[0], F_SETFD, FD_CLOEXEC);

        char header[160];
        const std::time_t now = std::time(nullptr);
        struct tm local{};
        localtime_r(&now, &local);
        char when[32];
        std::strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &local);
        std::snprintf(header, sizeof(header), "[toa_launcher %s] %s toa started%s\n", kVersion, when,
                      resume ? (", resuming " + state).c_str() : "");
        writeText(log, header);
        g.game.pid = pid;
        if (g.managedPlay)
            recomp::passStopTo(pid);
        g.game.startedAt = [NSDate timeIntervalSinceReferenceDate];
        g.game.stoppedByUser = false;
        {
            std::lock_guard<std::mutex> lock(g.game.mutex);
            g.game.pending.clear();
            g.game.tail.clear();
            g.game.dropped = 0;
        }
        g.game.reader = std::thread(readerMain, fds[0], log, pid);
        g.logTimer = [NSTimer scheduledTimerWithTimeInterval:0.2 repeats:YES block:^(NSTimer *) { flushLog(); }];
        return true;
    }

    bool tailHas(const char *text)
    {
        std::lock_guard<std::mutex> lock(g.game.mutex);
        return std::any_of(g.game.tail.begin(), g.game.tail.end(),
                           [text](const std::string &line) { return line.find(text) != std::string::npos; });
    }

    std::string describeExit(int status)
    {
        if (g.game.stoppedByUser)
            return "Stopped from the launcher.";
        if (WIFSIGNALED(status))
        {
            const int signal = WTERMSIG(status);
            if (signal == SIGABRT && tailHas("Library not loaded"))
                return "A library toa needs is missing: keep libSDL3.dylib next to toa. The log has the details.";
            char text[96];
            switch (signal)
            {
            case SIGSEGV: return "toa crashed (segmentation fault, SIGSEGV).";
            case SIGBUS: return "toa crashed (bus error, SIGBUS).";
            case SIGILL: return "toa crashed (illegal instruction, SIGILL).";
            case SIGABRT: return "toa stopped itself (abort, SIGABRT). The log has the details.";
            case SIGKILL: return "toa was killed (SIGKILL), by the system or another program.";
            default:
                std::snprintf(text, sizeof(text), "toa ended by signal %d (%s).", signal, strsignal(signal));
                return text;
            }
        }
        switch (const int code = WEXITSTATUS(status))
        {
        case 0: return {};
        case 1: return "toa stopped with an error. The log has the details.";
        case 2: return "toa could not find the game's files or the disc image. The log has the details.";
        default: return "toa ended with code " + std::to_string(code) + ".";
        }
    }

    void startUi();

    void fatal(NSString *text);

    void onGameExited(pid_t pid)
    {
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR)
        {
        }
        recomp::stopTarget.store(0); // reaped: the number may belong to another process from here on
        if (recomp::stopAsked.load())
            g.game.stoppedByUser = true;
        [g.logTimer invalidate];
        g.logTimer = nil;
        if (g.game.reader.joinable())
            g.game.reader.join();
        for (;;)
        {
            flushLog();
            std::lock_guard<std::mutex> lock(g.game.mutex);
            if (g.game.pending.empty())
                break;
        }
        g.game.pid = 0;
        const int code = WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status);
        const double seconds = std::floor([NSDate timeIntervalSinceReferenceDate] - g.game.startedAt);
        Value run = Value::object();
        run.set("code", static_cast<double>(code)).set("seconds", seconds);
        run.set("message", describeExit(status)).set("failed", code != 0 && !g.game.stoppedByUser);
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
            if (g.managedPlay && code != 0 && !g.game.stoppedByUser)
            {
                fatal([NSString stringWithUTF8String:(describeExit(status) + "\nSee logs/last_run.log.").c_str()]);
                g.playStatus = 1;
                [NSApp stop:nil];
                return;
            }
            if (code == 0 || g.game.stoppedByUser)
            {
                [NSApp terminate:nil];
                return;
            }
            [g.window makeKeyAndOrderFront:nil];
            startUi();
            return;
        }
        emit("gameExited", run);
        if (g.window.miniaturized)
            [g.window deminiaturize:nil];
        [NSApp activateIgnoringOtherApps:YES];
    }

    // ---- Dialogs and Finder ---------------------------------------------------------------------------------------

    std::optional<fs::path> pickPath(bool folder, NSString *title, NSArray<NSString *> *extensions, const fs::path &start)
    {
        NSOpenPanel *panel = [NSOpenPanel openPanel];
        panel.message = title;
        panel.canChooseFiles = !folder;
        panel.canChooseDirectories = folder;
        panel.canCreateDirectories = folder;
        panel.allowsMultipleSelection = NO;
        panel.treatsFilePackagesAsDirectories = NO;
        if (extensions.count)
        {
            NSMutableArray<UTType *> *types = [NSMutableArray array];
            for (NSString *extension in extensions)
                if (UTType *type = [UTType typeWithFilenameExtension:extension])
                    [types addObject:type];
            panel.allowedContentTypes = types;
        }
        if (!start.empty() && fileInfo(start).directory)
            panel.directoryURL = [NSURL fileURLWithPath:[NSString stringWithUTF8String:start.c_str()] isDirectory:YES];
        if ([panel runModal] != NSModalResponseOK || !panel.URL.fileURL)
            return std::nullopt;
        return fs::path(panel.URL.path.fileSystemRepresentation);
    }

    bool openInShell(const fs::path &path, bool file, std::string &error)
    {
        NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()] isDirectory:!file];
        if ([[NSWorkspace sharedWorkspace] openURL:url])
            return true;
        // toa.ini and the log have no app of their own: TextEdit reads them.
        NSURL *textEdit = [[NSWorkspace sharedWorkspace] URLForApplicationWithBundleIdentifier:@"com.apple.TextEdit"];
        if (file && textEdit)
        {
            [[NSWorkspace sharedWorkspace] openURLs:@[url] withApplicationAtURL:textEdit
                                      configuration:[NSWorkspaceOpenConfiguration configuration] completionHandler:nil];
            return true;
        }
        error = utf8(path) + " could not be opened.";
        return false;
    }

    // "launcher": a Finder alias of the app on the Desktop. "play": a .webloc with toa-launcher://play, which the
    // app (Info.plist CFBundleURLTypes) takes as --play; an alias cannot carry an argument.
    std::optional<fs::path> createShortcut(bool play, std::string &error)
    {
        NSURL *desktop = [[NSFileManager defaultManager] URLForDirectory:NSDesktopDirectory inDomain:NSUserDomainMask
                                                       appropriateForURL:nil create:NO error:nil];
        if (!desktop)
        {
            error = "macOS has no Desktop folder for this account.";
            return std::nullopt;
        }
        NSError *problem = nil;
        if (play)
        {
            NSURL *target = [desktop URLByAppendingPathComponent:@"Tales of the Abyss.webloc"];
            NSDictionary *content = @{@"URL" : [kUrlScheme stringByAppendingString:@"://play"]};
            NSData *data = [NSPropertyListSerialization dataWithPropertyList:content format:NSPropertyListXMLFormat_v1_0
                                                                     options:0 error:&problem];
            if (!data || ![data writeToURL:target options:NSDataWritingAtomic error:&problem])
            {
                error = std::string(target.path.UTF8String) + " could not be written.";
                return std::nullopt;
            }
            return fs::path(target.path.fileSystemRepresentation);
        }
        NSURL *app = NSBundle.mainBundle.bundleURL;
        NSURL *target = [desktop URLByAppendingPathComponent:@"Tales of the Abyss Launcher"];
        NSData *bookmark = [app bookmarkDataWithOptions:NSURLBookmarkCreationSuitableForBookmarkFile
                         includingResourceValuesForKeys:nil relativeToURL:nil error:&problem];
        if (!bookmark || ![NSURL writeBookmarkData:bookmark toURL:target options:0 error:&problem])
        {
            error = std::string(target.path.UTF8String) + " could not be written.";
            return std::nullopt;
        }
        return fs::path(target.path.fileSystemRepresentation);
    }


    // ---- Commands from the page (launcher.cpp, one for one) ------------------------------------------------------

    using Command = void (*)(double id, const Value &args);

    void cmdInit(double id, const Value &) { reply(id, initJson()); }

    void cmdSaveSettings(double id, const Value &args)
    {
        std::vector<config::Update> updates;
        std::string theme;
        for (const auto &[name, value] : args["values"].members())
        {
            const size_t dot = name.find('.');
            const std::string section = name.substr(0, dot);
            const std::string key = dot == std::string::npos ? std::string() : name.substr(dot + 1u);
            const bool known = std::any_of(config::settings().begin(), config::settings().end(), [&](const config::Setting &s)
                                           { return section == s.section && key == s.key; });
            if (!known || (section == "Game" && key == "Iso") || !value.isString() || !config::validSetting(section, key, value.string()))
            {
                fail(id, "Not a setting the launcher may write: " + name.substr(0, 64));
                return;
            }
            updates.push_back({section, key, value.string()});
            if (section == "Launcher" && key == "Theme")
                theme = value.string();
        }
        const size_t requested = updates.size();
        for (config::Update &update : config::fastLoadMigration(config::load(iniPath())))
            updates.push_back(std::move(update));
        std::string error;
        if (!config::save(iniPath(), updates, error))
        {
            fail(id, "toa.ini could not be saved: " + error);
            return;
        }
        if (!theme.empty())
        {
            g.theme = theme;
            applyTheme();
        }
        reply(id, Value::object().set("saved", requested));
    }

    // toa.ini's settings and bindings again (the game's settings panel writes them while the launcher is open).
    void cmdSettings(double id, const Value &)
    {
        const config::Loaded ini = config::load(iniPath());
        reply(id, Value::object().set("settings", settingsJson(ini)).set("pad", padJson(ini, false)));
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
        const auto path = pickPath(false, @"Choose your Tales of the Abyss disc image (USA or Japan)", @[@"iso"], current.path.parent_path());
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

    void cmdPlay(double id, const Value &args)
    {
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
        reply(id, Value::object().set("pid", static_cast<double>(g.game.pid)));
        emit("gameStarted", Value::object().set("pid", static_cast<double>(g.game.pid)));
        [g.window miniaturize:nil];
    }

    // SIGTERM to the toa this launcher spawned (its pid only): toa closes as from its window (the memory cards commit,
    // ps2_host_backend.cpp gives itself 15 s). SIGKILL only when it is still there 16 s later.
    void cmdStop(double id, const Value &)
    {
        if (!gameRunning())
        {
            reply(id, Value::object());
            return;
        }
        const pid_t pid = g.game.pid;
        const bool firstStop = !g.game.stoppedByUser; // "Stop again" (offered when the end takes long) keeps the mark
        g.game.stoppedByUser = true;
        if (::kill(pid, SIGTERM) != 0)
        {
            if (firstStop)
                g.game.stoppedByUser = false;
            fail(id, "toa could not be stopped: " + systemMessage(errno));
            return;
        }
        // pid is reaped only in onGameExited on this same main queue, which also clears g.game.pid first; so while
        // g.game.pid == pid it is still this child (a zombie at worst), never a reused number.
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 16 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            if (g.game.pid == pid)
                ::kill(pid, SIGKILL);
        });
        reply(id, Value::object());
    }

    Value cardJson(const fs::path &path, int slot)
    {
        Value card = Value::object();
        const toa::FileInfo info = fileInfo(path);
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

    std::string effectiveSaveFormat(const config::Loaded &ini)
    {
        const std::string environment = environmentValue("PS2X_SAVE_FORMAT");
        if (!environment.empty())
            return environment == "toasave" ? "toasave" : "card";
        return settingValue(ini, "Game", "SaveFormat", "toasave") == "card" ? "card" : "toasave";
    }

    Value saveDataJson()
    {
        Value result = Value::object();
        const fs::path folder = g.exeDir / "savedata" / release().serial;
        result.set("exists", fileInfo(folder).directory).set("folder", std::string("savedata/") + release().serial);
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
            if (name.size() == 16u && name.compare(0, 5, "save-") == 0 && name.compare(8, 8, ".toasave") == 0)
                slots.push_back(it->path());
        }
        std::sort(slots.begin(), slots.end());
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
                const toa::FileInfo info = fileInfo(folder / pathFromUtf8(name));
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
            const toa::FileInfo system = fileInfo(folder / "system.toasave");
            result.set("system", Value::object().set("exists", system.exists).set("bytes", system.size).set("modified", system.modifiedMs));
        }
        result.set("parked", std::move(parked));
        const std::string autosave = saveimport::autosaveFile(folder, release()); // the game's lists mark the same save
        for (const fs::path &path : slots)
        {
            const std::string name = utf8(path.filename());
            const toa::FileInfo info = fileInfo(path);
            Value item = Value::object();
            item.set("slot", static_cast<int>(std::strtol(name.substr(5, 3).c_str(), nullptr, 10)));
            item.set("file", name).set("bytes", info.size).set("modified", info.modifiedMs);
            if (name == autosave)
                item.set("autosave", true);
            fs::path picture = path;
            picture.replace_extension(".png");
            item.set("thumb", fileInfo(picture).size > 0u);
            fs::path json = path;
            json.replace_extension(".json");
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
        const std::string locked = savesLocked();
        runJob(id, [locked](std::string &) -> Value
        {
            Value result = Value::object();
            Value cards = Value::array();
            cards.push(cardJson(cardsDir() / "Mcd001.ps2", 1));
            cards.push(cardJson(cardsDir() / "Mcd002.ps2", 2));
            Value folders = Value::array();
            for (const char *name : {"mc0", "mc1"})
            {
                const fs::path folder = cardsDir() / name;
                if (!fileInfo(folder).directory)
                    continue;
                uint64_t files = 0;
                const uint64_t bytes = folderSize(folder, &files);
                folders.push(Value::object().set("name", std::string(name)).set("files", files).set("bytes", bytes));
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
            return set ? setJson(*set, g.exeDir / "backups" / pathFromUtf8(set->name)) : Value();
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
            if (!formatBlankCard(cardsDir() / (slot == 2 ? "Mcd002.ps2" : "Mcd001.ps2"), error))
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
        const auto set = saves::validBackupName(name) ? childPath(g.exeDir / "backups", name) : std::nullopt;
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
        const auto path = folder ? pickPath(true, @"Import PCSX2 saves: choose a folder card or a save folder", nil, fs::path())
                                 : pickPath(false, @"Import PCSX2 saves: choose a memory card or a .psu save", @[ @"ps2", @"psu" ], fs::path());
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
                               .set("place", item.place).set("reason", item.reason));
            return Value::object().set("source", utf8(source.filename())).set("items", std::move(items)).set("others", result.others)
                .set("cardInFolder", result.cardInFolder).set("backup", result.backup);
        });
    }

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
        const auto bytes = readFile(g.exeDir / "savedata" / release().serial / name, 512u * 1024u, error);
        static const unsigned char kSignature[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
        if (!bytes || bytes->size() < 64u || std::memcmp(bytes->data(), kSignature, sizeof(kSignature)) != 0)
        {
            reply(id, Value::object());
            return;
        }
        NSData *data = [NSData dataWithBytes:bytes->data() length:bytes->size()];
        reply(id, Value::object().set("png", std::string([data base64EncodedStringWithOptions:0].UTF8String)));
    }

    // The Cheats page's list: the built-in cheats and the player's .pnach files (cheats_json.h, the same reply as the
    // Windows and Linux launchers). The choice itself goes through saveSettings to toa.ini [Cheats] (config.cpp).
    void cmdCheats(double id, const Value &)
    {
        reply(id, cheats::pageJson(cheatsDir(), &release() == &jpRelease()));
    }

    // The Achievements page (achievements_json.h): the list and what the game wrote into achievements.json.
    void cmdAchievements(double id, const Value &) { reply(id, achievements::pageJson(cheatsDir().parent_path())); }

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
            path = g.exeDir / what;
        else if (what == "shaders")
            path = shaderCache();
        else if (what == "cheats") // made when missing (below), so a player has the folder to put .pnach files in
            path = cheatsDir();
        else if (what == "licenses")
        {
            const fs::path disc = discFolder();
            path = fileInfo(g.exeDir / "licenses").directory || disc.empty() ? g.exeDir / "licenses"
                                                                              : disc.parent_path() / "licenses";
        }
        else if (what == "log")
        {
            path = logsDir() / "last_run.log";
            file = true;
        }
        else if (what == "ini")
        {
            path = iniPath();
            file = true;
        }
        else if (what == "releases")
        {
            NSURL *url = [NSURL URLWithString:[NSString stringWithUTF8String:toa::quiver::kReleasePage]];
            if (!url || ![[NSWorkspace sharedWorkspace] openURL:url])
            {
                fail(id, "The release page could not be opened.");
                return;
            }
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
        if (!openInShell(path, file, error))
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
            return Value::object().set("bytes", bytes).set("files", files).set("path", utf8(shaderCache()));
        }, false);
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
        onMain(^{ [NSApp terminate:nil]; });
    }

    void capturePage();

    // Test hook (mac-launcher-shots e2e): the script runs in the page as the body of an async function, sends the
    // same commands bridge.js does through window.chrome.webview, and returns a string; the host writes it to
    // TOA_LAUNCHER_E2E_OUT and quits. Only with both variables set; the script is read from a file, never argv.
    void runE2e()
    {
        std::string error;
        const auto script = readFile(pathFromUtf8(g.e2ePath), 1u << 20, error);
        const std::string out = environmentValue("TOA_LAUNCHER_E2E_OUT");
        auto finish = [out](const std::string &text)
        {
            std::string writeError;
            writeFileAtomic(pathFromUtf8(out), text, writeError);
            g.quitConfirmed = true;
            [NSApp terminate:nil];
        };
        if (!script || out.empty())
        {
            finish("e2e: no script (" + error + ") or no TOA_LAUNCHER_E2E_OUT\n");
            return;
        }
        NSString *body = [[NSString alloc] initWithBytes:script->data() length:script->size() encoding:NSUTF8StringEncoding];
        [g.webview callAsyncJavaScript:body ?: @"return 'e2e: script is not UTF-8';" arguments:@{} inFrame:nil
                        inContentWorld:WKContentWorld.pageWorld completionHandler:^(id result, NSError *problem) {
            if (problem)
                finish(std::string("e2e: ") + problem.localizedDescription.UTF8String + "\n");
            else
                finish([result isKindOfClass:[NSString class]] ? std::string([(NSString *)result UTF8String]) : "e2e: no string\n");
        }];
    }

    void cmdReady(double id, const Value &)
    {
        reply(id, Value::object());
        if (!g.e2ePath.empty())
            onMain(^{ runE2e(); });
        else if (!g.capturePath.empty())
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 700 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ capturePage(); });
    }

    // The game's state, cheap (no disc check): the page asks after Stop and when it comes back into view, so a lost
    // gameExited event (a page reload, a hidden page) can never leave it on "In game".
    void cmdGame(double id, const Value &)
    {
        reply(id, Value::object().set("running", gameRunning()).set("lastRun", g.lastRun));
    }

    const std::pair<const char *, Command> kCommands[] = {
        {"init", cmdInit},         {"saveSettings", cmdSaveSettings}, {"savePad", cmdSavePad},       {"settings", cmdSettings}, {"chooseIso", cmdChooseIso},
        {"disc", cmdDisc},         {"play", cmdPlay},                 {"stop", cmdStop}, {"game", cmdGame},             {"saves", cmdSaves},
        {"backup", cmdBackup},     {"formatCard", cmdFormatCard}, {"restore", cmdRestore},
        {"open", cmdOpen},         {"thumb", cmdThumb},               {"swapSystem", cmdSwapSystem}, {"importSaves", cmdImportSaves}, {"shortcut", cmdShortcut},
        {"cacheInfo", cmdCacheInfo}, {"achievements", cmdAchievements}, {"cheats", cmdCheats},           {"clearCache", cmdClearCache},   {"page", cmdPage}, {"keepOpen", cmdKeepOpen},     {"quit", cmdQuit},
        {"ready", cmdReady},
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

    void onDrop(NSURL *url)
    {
        const fs::path file(url.path.fileSystemRepresentation);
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
        [g.webview takeSnapshotWithConfiguration:nil completionHandler:^(NSImage *image, NSError *) {
            NSData *png = nil;
            if (image)
            {
                CGImageRef cg = [image CGImageForProposedRect:nullptr context:nil hints:nil];
                if (cg)
                    png = [[[NSBitmapImageRep alloc] initWithCGImage:cg] representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
            }
            if (png)
                [png writeToFile:[NSString stringWithUTF8String:g.capturePath.c_str()] atomically:YES];
            [NSApp terminate:nil];
        }];
    }

    // window.chrome.webview for bridge.js: postMessage goes to the "toa" handler, replies come back through
    // __toaDeliver as a MessageEvent-like {data}.
    NSString *const kShim =
        @"(function () {\n"
         "  const listeners = new Set();\n"
         "  const handler = window.webkit.messageHandlers.toa;\n"
         "  window.chrome = window.chrome || {};\n"
         "  window.chrome.webview = {\n"
         "    postMessage(text) { handler.postMessage(String(text)); },\n"
         "    addEventListener(type, fn) { if (type === 'message') listeners.add(fn); },\n"
         "    removeEventListener(type, fn) { if (type === 'message') listeners.delete(fn); },\n"
         "  };\n"
         "  Object.defineProperty(window, '__toaDeliver', { value(data) {\n"
         "    for (const fn of listeners) { try { fn({ data }); } catch (e) { console.error(e); } }\n"
         "  } });\n"
         "})();\n";
}

// ---- WebKit glue ----------------------------------------------------------------------------------------------------

// Serves toa-app://app/<path> from the bundle's launcher-ui and toa-app://art/<name> from <root>/launcher-art; never
// a path outside them.
@interface ToaSchemeHandler : NSObject <WKURLSchemeHandler>
@end

@implementation ToaSchemeHandler
- (void)webView:(WKWebView *)webView startURLSchemeTask:(id<WKURLSchemeTask>)task
{
    NSURL *url = task.request.URL;
    fs::path base;
    if ([url.host isEqualToString:@"app"])
        base = g.uiDir;
    else if ([url.host isEqualToString:@"art"])
        base = artDir();
    std::string relative = url.path.length ? std::string(url.path.UTF8String) : std::string();
    while (!relative.empty() && relative.front() == '/')
        relative.erase(0, 1);
    if (relative.empty())
        relative = "index.html";
    std::optional<std::string> body;
    std::string mime = "application/octet-stream";
    bool inside = !base.empty() && relative.find('\\') == std::string::npos && relative.find('\0') == std::string::npos;
    for (const fs::path &part : fs::path(relative))
        if (part == ".." || part == ".")
            inside = false;
    if (inside)
    {
        std::error_code rootError, fileError;
        const fs::path root = fs::weakly_canonical(base, rootError);
        const fs::path file = fs::weakly_canonical(base / relative, fileError);
        const std::string rootText = utf8(root) + "/";
        if (!rootError && !fileError && utf8(file).compare(0, rootText.size(), rootText) == 0 && fileInfo(file).exists && !fileInfo(file).directory)
        {
            std::string error;
            body = readFile(file, kMaxServedBytes, error);
            const std::string extension = lowerPath(file.extension());
            static const std::pair<const char *, const char *> kTypes[] = {
                {".html", "text/html; charset=utf-8"}, {".js", "text/javascript; charset=utf-8"},
                {".css", "text/css; charset=utf-8"},   {".svg", "image/svg+xml"},
                {".png", "image/png"},                 {".jpg", "image/jpeg"},
                {".jpeg", "image/jpeg"},               {".webp", "image/webp"},
                {".json", "application/json"},         {".woff2", "font/woff2"},
                {".ttf", "font/ttf"},                  {".otf", "font/otf"}};
            for (const auto &[ext, type] : kTypes)
                if (extension == ext)
                    mime = type;
        }
    }
    const NSInteger status = body ? 200 : 404;
    NSDictionary *headers = @{
        @"Content-Type" : [NSString stringWithUTF8String:mime.c_str()],
        @"X-Content-Type-Options" : @"nosniff",
        @"Cache-Control" : @"no-store",
    };
    NSHTTPURLResponse *response = [[NSHTTPURLResponse alloc] initWithURL:url statusCode:status HTTPVersion:@"HTTP/1.1"
                                                            headerFields:headers];
    [task didReceiveResponse:response];
    if (body)
        [task didReceiveData:[NSData dataWithBytes:body->data() length:body->size()]];
    [task didFinish];
}

- (void)webView:(WKWebView *)webView stopURLSchemeTask:(id<WKURLSchemeTask>)task
{
}
@end

@interface ToaHost : NSObject <NSApplicationDelegate, NSWindowDelegate, WKScriptMessageHandler, WKNavigationDelegate, WKUIDelegate>
@end

@implementation ToaHost
// Only the launcher's own page, in its main frame, may send commands.
- (void)userContentController:(WKUserContentController *)controller didReceiveScriptMessage:(WKScriptMessage *)message
{
    WKSecurityOrigin *origin = message.frameInfo.securityOrigin;
    if (!message.frameInfo.mainFrame || ![origin.protocol isEqualToString:kScheme] || ![origin.host isEqualToString:@"app"])
        return;
    if (![message.body isKindOfClass:[NSString class]])
        return;
    g.pageLoaded = true; // the page is there and waits for the reply, also when didFinishNavigation comes later (issue 16)
    onMessage(std::string([(NSString *)message.body UTF8String] ?: ""));
}

// The page stays on toa-app:; a file dropped on the window arrives as a navigation to it.
- (void)webView:(WKWebView *)webView decidePolicyForNavigationAction:(WKNavigationAction *)action
    decisionHandler:(void (^)(WKNavigationActionPolicy))decisionHandler
{
    NSURL *url = action.request.URL;
    if ([url.scheme isEqualToString:kScheme])
    {
        decisionHandler(WKNavigationActionPolicyAllow);
        return;
    }
    decisionHandler(WKNavigationActionPolicyCancel);
    if (url.fileURL)
        onDrop(url);
}

- (void)webView:(WKWebView *)webView didFinishNavigation:(WKNavigation *)navigation
{
    g.pageLoaded = true;
}

- (void)webViewWebContentProcessDidTerminate:(WKWebView *)webView
{
    g.pageLoaded = false;
    [webView reload]; // the page asks init again
}

// window.open / target=_blank: nothing opens.
- (WKWebView *)webView:(WKWebView *)webView createWebViewWithConfiguration:(WKWebViewConfiguration *)configuration
    forNavigationAction:(WKNavigationAction *)action windowFeatures:(WKWindowFeatures *)features
{
    return nil;
}

- (BOOL)windowShouldClose:(NSWindow *)window
{
    if (g.uiStarted && g.webview && g.pageLoaded && !g.quitConfirmed && !g.closeAsked && (gameRunning() || g.busy))
    {
        g.closeAsked = true;
        emit("closeRequested", Value::object().set("running", gameRunning()).set("busy", g.busy.load()));
        if (window.miniaturized)
            [window deminiaturize:nil];
        return NO;
    }
    g.quitConfirmed = true;
    return YES;
}

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)sender
{
    if (g.managedPlay && gameRunning())
        return NSTerminateCancel;
    if (g.window && !g.quitConfirmed && ![self windowShouldClose:g.window])
        return NSTerminateCancel;
    return NSTerminateNow;
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)sender
{
    return YES;
}

- (void)applicationWillTerminate:(NSNotification *)notification
{
    if (g.game.reader.joinable())
        g.game.reader.detach(); // the game goes on without the launcher
}

// Dock icon clicked while the window is hidden (--play): show it.
- (BOOL)applicationShouldHandleReopen:(NSApplication *)sender hasVisibleWindows:(BOOL)visible
{
    if (g.managedPlay)
        return NO;
    if (!g.uiStarted)
        startUi();
    [g.window makeKeyAndOrderFront:nil];
    return YES;
}

// toa-launcher://play (the desktop shortcut), also when the launcher already runs.
- (void)handleURL:(NSAppleEventDescriptor *)event withReply:(NSAppleEventDescriptor *)replyEvent
{
    NSURL *url = [NSURL URLWithString:[event paramDescriptorForKeyword:keyDirectObject].stringValue];
    if (![url.scheme isEqualToString:kUrlScheme] || ![url.host isEqualToString:@"play"])
        return;
    if (!gameRunning())
    {
        std::string error;
        if (startGame(false, {}, error))
            emit("gameStarted", Value::object().set("pid", static_cast<double>(g.game.pid)));
        else if (g.uiStarted)
            emit("notice", Value::object().set("text", error));
        else
        {
            g.lastRun = Value::object().set("failed", true).set("message", error).set("code", -1).set("seconds", 0);
            [g.window makeKeyAndOrderFront:nil];
            startUi();
        }
    }
}
@end

namespace
{
    ToaHost *g_host = nil;

    void fatal(NSString *text)
    {
        NSAlert *alert = [[NSAlert alloc] init];
        alert.alertStyle = NSAlertStyleCritical;
        alert.messageText = @"Tales of the Abyss";
        alert.informativeText = text;
        [alert runModal];
    }

    void startUi()
    {
        if (g.uiStarted)
            return;
        g.uiStarted = true;
        if (!fileInfo(g.uiDir / "index.html").exists)
        {
            fatal([NSString stringWithFormat:@"The launcher's page is missing: %s", (g.uiDir / "index.html").c_str()]);
            [NSApp terminate:nil];
            return;
        }
        WKWebViewConfiguration *configuration = [[WKWebViewConfiguration alloc] init];
        configuration.websiteDataStore = [WKWebsiteDataStore nonPersistentDataStore];
        [configuration setURLSchemeHandler:[[ToaSchemeHandler alloc] init] forURLScheme:kScheme];
        WKUserContentController *content = configuration.userContentController;
        [content addUserScript:[[WKUserScript alloc] initWithSource:kShim injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                                                   forMainFrameOnly:YES]];
        [content addScriptMessageHandler:g_host name:@"toa"];
        g.webview = [[WKWebView alloc] initWithFrame:g.window.contentView.bounds configuration:configuration];
        g.webview.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        g.webview.navigationDelegate = g_host;
        g.webview.UIDelegate = g_host;
        g.webview.allowsBackForwardNavigationGestures = NO;
        g.webview.allowsMagnification = NO;
        [g.webview setValue:@NO forKey:@"drawsBackground"]; // the window's surface colour until the page draws
        if (@available(macOS 13.3, *))
            g.webview.inspectable = environmentValue("TOA_LAUNCHER_DEVTOOLS") == "1";
        [g.window.contentView addSubview:g.webview];
        [g.webview loadRequest:[NSURLRequest requestWithURL:[NSURL URLWithString:@"toa-app://app/index.html"]]];
    }

    NSRect initialRect()
    {
        NSRect work = NSScreen.mainScreen.visibleFrame;
        CGFloat width = 1180, height = 760;
        const std::string size = environmentValue("TOA_LAUNCHER_SIZE");
        if (int w = 0, h = 0; std::sscanf(size.c_str(), "%dx%d", &w, &h) == 2 && w >= 640 && h >= 480 && w <= 4096 && h <= 4096)
            width = w, height = h;
        width = std::min(width, work.size.width * 0.95);
        height = std::min(height, work.size.height * 0.95);
        return NSMakeRect(work.origin.x + (work.size.width - width) / 2, work.origin.y + (work.size.height - height) / 2,
                          width, height);
    }

    // The data root: TOA_LAUNCHER_ROOT, else the folder that holds the .app. Empty while macOS runs the app from a
    // translocated copy (downloaded, not yet moved), where that folder is a temporary one.
    fs::path dataRoot(std::string &error)
    {
        if (const std::string root = environmentValue("TOA_LAUNCHER_ROOT"); !root.empty())
            return pathFromUtf8(root);
        const std::string bundle = NSBundle.mainBundle.bundlePath.fileSystemRepresentation;
        if (bundle.find("/AppTranslocation/") != std::string::npos)
        {
            error = "macOS runs this copy from a temporary folder (App Translocation), away from the game's files. "
                    "Quit, then in Terminal run once: xattr -dr com.apple.quarantine <the game folder>, "
                    "and open Tales of the Abyss.app again.";
            return {};
        }
        return fs::path(bundle).parent_path();
    }
}

int main(int argc, const char *argv[])
{
    @autoreleasepool
    {
        signal(SIGPIPE, SIG_IGN); // a closed page or pipe is an error code, not the end of the launcher
        [NSApplication sharedApplication];
        NSApp.activationPolicy = NSApplicationActivationPolicyRegular;
        g_host = [[ToaHost alloc] init];
        NSApp.delegate = g_host;
        [[NSAppleEventManager sharedAppleEventManager] setEventHandler:g_host andSelector:@selector(handleURL:withReply:)
                                                         forEventClass:kInternetEventClass andEventID:kAEGetURL];
        for (int i = 1; i < argc; ++i)
            if (std::strcmp(argv[i], "--play") == 0)
                g.playOnly = true;

        std::string error;
        if (recomp::managed() && !environmentValue("TOA_LAUNCHER_ROOT").empty())
        {
            fatal(@"Remove TOA_LAUNCHER_ROOT to use the installed game folder.");
            return 1;
        }
        g.exeDir = dataRoot(error);
        if (g.exeDir.empty())
        {
            fatal([NSString stringWithUTF8String:error.c_str()]);
            return 1;
        }
        g.uiDir = fs::path(NSBundle.mainBundle.resourcePath.fileSystemRepresentation) / "launcher-ui";

        // One launcher per data root (two would write toa.ini and the saves together). macOS brings a running app
        // forward on a second open, so a second process only happens from a terminal.
        g.lockFd = ::open((g.exeDir / ".toa_launcher.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        g.managedPlay = recomp::managed() && g.playOnly;
        if (g.lockFd < 0 && recomp::managed())
        {
            fatal(@"Cannot lock the game folder. Check that you can write to it.");
            return 1;
        }
        if (g.lockFd >= 0 && ::flock(g.lockFd, LOCK_EX | LOCK_NB) != 0)
        {
            if (recomp::managed())
            {
                fatal(@"Close the other launcher first.");
                return 1;
            }
            fprintf(stderr, "toa_launcher: another launcher uses %s\n", g.exeDir.c_str());
            return 0;
        }

        if (g.managedPlay)
        {
            const fs::path image = argc >= 3 && std::strcmp(argv[1], "--play") == 0 ? argv[2] : "";
            error = recomp::prepare(g.exeDir, image, g_release, [] { return otherGameProcess() != 0; });
            if (!error.empty())
            {
                fatal([NSString stringWithUTF8String:error.c_str()]);
                return 1;
            }
        }
        g.capturePath = environmentValue("TOA_LAUNCHER_CAPTURE");
        g.e2ePath = environmentValue("TOA_LAUNCHER_E2E");
        const config::Loaded ini = config::load(iniPath());
        g.theme = settingValue(ini, "Launcher", "Theme", "system");
        if (const std::string theme = environmentValue("TOA_LAUNCHER_THEME"); !g.capturePath.empty() && !theme.empty())
            g.theme = theme;

        g.window = [[NSWindow alloc] initWithContentRect:initialRect()
                                               styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                         NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
                                                 backing:NSBackingStoreBuffered defer:NO];
        g.window.title = @"Tales of the Abyss";
        g.window.contentMinSize = NSMakeSize(860, 580);
        g.window.delegate = g_host;
        g.window.releasedWhenClosed = NO;
        g.window.frameAutosaveName = @"";
        applyTheme();

        // The app menu: Quit (Cmd+Q) and the edit keys the page's text fields need.
        NSMenu *bar = [[NSMenu alloc] init];
        NSMenuItem *appItem = [bar addItemWithTitle:@"" action:nil keyEquivalent:@""];
        NSMenu *appMenu = [[NSMenu alloc] init];
        [appMenu addItemWithTitle:@"Hide Tales of the Abyss" action:@selector(hide:) keyEquivalent:@"h"];
        [appMenu addItemWithTitle:@"Quit Tales of the Abyss" action:@selector(terminate:) keyEquivalent:@"q"];
        appItem.submenu = appMenu;
        NSMenuItem *editItem = [bar addItemWithTitle:@"Edit" action:nil keyEquivalent:@""];
        NSMenu *editMenu = [[NSMenu alloc] initWithTitle:@"Edit"];
        [editMenu addItemWithTitle:@"Cut" action:@selector(cut:) keyEquivalent:@"x"];
        [editMenu addItemWithTitle:@"Copy" action:@selector(copy:) keyEquivalent:@"c"];
        [editMenu addItemWithTitle:@"Paste" action:@selector(paste:) keyEquivalent:@"v"];
        [editMenu addItemWithTitle:@"Select All" action:@selector(selectAll:) keyEquivalent:@"a"];
        editItem.submenu = editMenu;
        NSApp.mainMenu = bar;

        if (g.playOnly)
        {
            if (!startGame(false, {}, error))
            {
                if (g.managedPlay)
                {
                    fatal([NSString stringWithUTF8String:error.c_str()]);
                    return 1;
                }
                g.lastRun = Value::object().set("failed", true).set("message", error).set("code", -1).set("seconds", 0);
                [g.window makeKeyAndOrderFront:nil];
                startUi();
            }
        }
        else
        {
            if (g.capturePath.empty())
                [g.window makeKeyAndOrderFront:nil];
            else
                [g.window orderFront:nil];
            startUi();
            if (g.capturePath.empty())
                [NSApp activateIgnoringOtherApps:YES];
        }
        [NSApp run];
    }
    return g.playStatus;
}
