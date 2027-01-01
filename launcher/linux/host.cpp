// toa_launcher on Linux: the same page (launcher/ui) and the same commands as toa_launcher.exe (launcher.cpp) and the
// macOS app (macos/host.mm), in a WebKitGTK view (GTK 3, webkit2gtk-4.1). The data root is the launcher's folder (toa,
// toa.ini, launcher-ui/, memcards/, savedata/, states/, logs/, backups/), or TOA_LAUNCHER_ROOT.
//
// The command handlers mirror macos/host.mm one for one (same names, arguments, replies and events): a change there
// belongs here too. Platform pieces: /proc instead of libproc, GtkFileChooserNative instead of NSOpenPanel, the
// desktop's default app (GIO) instead of NSWorkspace, a .desktop file instead of an alias, GApplication's single
// instance (with a flock per data root) instead of the app's own.

#include <gtk/gtk.h>
#include <webkit2/webkit2.h>

#include "../achievements_json.h"
#include "../cheats_json.h"
#include "../../src/cpu_check.h"
#include "../config.h"
#include "../disc.h"
#include "../json.h"
#include "../memcard.h"
#include "../managed_play.h"
#include "../release.h"
#include "../save_import.h"
#include "../saves.h"
#include "../texpack.h"
#include "../theme.h"
#include "../util.h"
#include "display_auto.h"
#include "pad.h"

#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <clocale>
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
    constexpr const char *kScheme = "toa-app"; // toa-app://app/ = launcher-ui, toa-app://art/ = <root>/launcher-art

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
                                          "PS2X_NATIVE_ANISOTROPY", "PS2X_PCSX2_TEXTURES",
                                          "PS2X_PCSX2_TEXTURE_PRECACHE", "PS2X_PCSX2_TEXTURE_DUMP",
                                          "PS2X_NATIVE_TEXTURE_PACK", "PS2X_WIDESCREEN"};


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
        GtkWindow *window = nullptr;
        WebKitWebView *webview = nullptr;
        guint logTimer = 0;
        gboolean systemPrefersDark = FALSE; // GTK's own setting before the launcher's theme changed it
        bool playOnly = false;
        bool uiStarted = false;
        bool pageLoaded = false;
        Game game;
        std::atomic<bool> busy{false};
        bool quitConfirmed = false;
        bool closeAsked = false;
        std::string theme = "system";
        std::string page = "play"; // the open page (cmdPage)
        toa::Pad pad;
        toa::PadState padSent; // what the page knows
        bool padAsked = false; // the page is there and listens (cmdInit)
        guint padTimer = 0;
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

    // Work for the main loop (GTK and the web view live there), from any thread.
    void onMain(std::function<void()> work)
    {
        g_idle_add([](gpointer data) -> gboolean
        {
            std::unique_ptr<std::function<void()>> job(static_cast<std::function<void()> *>(data));
            (*job)();
            return G_SOURCE_REMOVE;
        }, new std::function<void()>(std::move(work)));
    }

    void after(unsigned milliseconds, std::function<void()> work)
    {
        g_timeout_add(milliseconds, [](gpointer data) -> gboolean
        {
            std::unique_ptr<std::function<void()>> job(static_cast<std::function<void()> *>(data));
            (*job)();
            return G_SOURCE_REMOVE;
        }, new std::function<void()>(std::move(work)));
    }

    double nowSeconds() { return static_cast<double>(g_get_monotonic_time()) / 1e6; }

    void quitApp();
    void showWindow();

    // Whether the Vulkan loader is there (toa loads it at run time; without it the game falls back to its slow
    // built-in renderer). Looked up once.
    bool vulkanLoader()
    {
        static const bool present = []
        {
            void *library = ::dlopen("libvulkan.so.1", RTLD_LAZY | RTLD_LOCAL);
            if (library)
                ::dlclose(library);
            return library != nullptr;
        }();
        return present;
    }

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
    fs::path launcherExe() { return exeDirectory() / "toa_launcher"; }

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

    // The PCSX2 GS texture pack folder toa reads by default (gs_pcsx2_backend.cpp): a fixed path, never one from toa.ini.
    fs::path texPackDir()
    {
        const std::string dataDir = environmentValue("PS2X_DATA_DIR");
        const fs::path base = dataDir.empty() ? g.exeDir : pathFromUtf8(dataDir);
        return base / "textures" / release().serial / "replacements";
    }

    // The player's own .pnach files (cheats-1211, src/cheats.cpp): toa reads them from here.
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
    // executable path (/proc/<pid>/exe), never signalled.
    pid_t otherGameProcess()
    {
        const std::string wanted = realPath(gameExe());
        DIR *proc = ::opendir("/proc");
        if (!proc)
            return 0;
        pid_t found = 0;
        while (const dirent *entry = ::readdir(proc))
        {
            char *end = nullptr;
            const long pid = std::strtol(entry->d_name, &end, 10);
            if (pid <= 0 || *end != '\0' || pid == g.game.pid)
                continue;
            char link[64];
            std::snprintf(link, sizeof(link), "/proc/%ld/exe", pid);
            char image[PATH_MAX];
            const ssize_t length = ::readlink(link, image, sizeof(image) - 1u);
            if (length > 0 && wanted == std::string(image, static_cast<size_t>(length)))
            {
                found = static_cast<pid_t>(pid);
                break;
            }
        }
        ::closedir(proc);
        return found;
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
    void tellFault(const std::string &text)
    {
        Value message = Value::object();
        message.set("fault", text);
        const std::string script = "window.__toaDeliver(" + json::dump(message) + ")";
        webkit_web_view_evaluate_javascript(g.webview, script.c_str(), static_cast<gssize>(script.size()), nullptr, nullptr,
                                            nullptr, nullptr, nullptr);
    }

    void onDelivered(GObject *view, GAsyncResult *result, gpointer)
    {
        GError *problem = nullptr;
        if (JSCValue *value = webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(view), result, &problem))
            g_object_unref(value);
        if (problem)
        {
            std::fprintf(stderr, "toa_launcher: message to the page failed: %s\n", problem->message);
            tellFault(problem->message);
        }
        g_clear_error(&problem);
    }

    // The shim in the page (kShim) hands the object to bridge.js as event.data, like PostWebMessageAsJson.
    // A message that does not arrive leaves a line on stderr (only its start: the id or the event name).
    void postToPage(const std::string &message)
    {
        if (!g.webview || !g.pageLoaded)
        {
            std::fprintf(stderr, "toa_launcher: message to the page dropped, no page yet: %.32s\n", message.c_str());
            return;
        }
        const std::string script = "window.__toaDeliver(" + message + ")";
        webkit_web_view_evaluate_javascript(g.webview, script.c_str(), static_cast<gssize>(script.size()), nullptr, nullptr,
                                            nullptr, onDelivered, nullptr);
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

    // ---- Gamepad (pad.h) ------------------------------------------------------------------------------------------------

    // The page gets the pad's state when it changes ("pad"), only while the window is in front and no game runs.
    void sendPad(const toa::PadState &now)
    {
        if (now == g.padSent || !g.pageLoaded)
            return;
        g.padSent = now;
        Value pad; // null: no pad
        if (now.connected)
        {
            Value buttons = Value::array(), axes = Value::array();
            for (int i = 0; i < 17; ++i)
            {
                const bool pressed = now.buttons >> i & 1;
                buttons.push(Value::object().set("pressed", pressed).set("value", pressed ? 1 : 0));
            }
            for (const int axis : now.axes)
                axes.push(axis / 8.0);
            pad = Value::object().set("id", validUtf8(now.id) ? now.id : "Gamepad (STANDARD GAMEPAD)").set("connected", true);
            pad.set("buttons", std::move(buttons)).set("axes", std::move(axes));
        }
        emit("pad", Value::object().set("pad", std::move(pad)));
    }

    gboolean onPadTimer(gpointer)
    {
        g.padTimer = 0;
        if (!g.padAsked || !g.pad.usable() || !g.window)
            return G_SOURCE_REMOVE;
        if (gameRunning())
        {
            g.pad.stop(); // the game gets it for itself
            sendPad({});
            g.padTimer = g_timeout_add(500, onPadTimer, nullptr);
            return G_SOURCE_REMOVE;
        }
        toa::PadState now = g.padSent;
        if (gtk_window_is_active(g.window))
        {
            now = g.pad.read(utf8(exeDirectory()));
            g.padTimer = g_timeout_add(now.connected ? 16 : 200, onPadTimer, nullptr);
        }
        else // onWindowActive goes on; nothing stays held meanwhile
        {
            now.buttons = 0;
            std::fill(std::begin(now.axes), std::end(now.axes), 0);
        }
        sendPad(now);
        return G_SOURCE_REMOVE;
    }

    void wakePad()
    {
        if (!g.padTimer)
            g.padTimer = g_timeout_add(16, onPadTimer, nullptr);
    }

    void onWindowActive(GObject *, GParamSpec *, gpointer) { wakePad(); }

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
            onMain([text] { postToPage(*text); });
        }).detach();
    }

    // ---- Theme ----------------------------------------------------------------------------------------------------

    bool systemDark()
    {
        GtkSettings *settings = gtk_settings_get_default();
        if (!settings)
            return false;
        gboolean preferDark = FALSE;
        gchar *theme = nullptr;
        g_object_get(settings, "gtk-application-prefer-dark-theme", &preferDark, "gtk-theme-name", &theme, nullptr);
        std::string name = theme ? theme : "";
        g_free(theme);
        for (char &ch : name)
            ch = static_cast<char>(ch >= 'A' && ch <= 'Z' ? ch + 32 : ch);
        return preferDark || name.find("dark") != std::string::npos;
    }

    // GTK's dark preference (WebKitGTK's prefers-color-scheme follows it) and the page's surface colour
    // (theme.h) behind the page, so no white flash on start.
    void applyTheme()
    {
        GtkSettings *settings = gtk_settings_get_default();
        if (settings)
        {
            const gboolean dark = g.theme == "system" ? g.systemPrefersDark : toa::look::colours(g.theme, g.page, false).dark;
            g_object_set(settings, "gtk-application-prefer-dark-theme", dark, nullptr);
        }
        const std::uint32_t rgb = toa::look::colours(g.theme, g.page, systemDark()).surface;
        const GdkRGBA surface{(rgb >> 16 & 0xFF) / 255.0, (rgb >> 8 & 0xFF) / 255.0, (rgb & 0xFF) / 255.0, 1};
        if (g.webview)
            webkit_web_view_set_background_color(g.webview, &surface);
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

    Value releaseJson(const Release &r)
    {
        return Value::object().set("id", r.id).set("label", r.label).set("serial", r.serial).set("game", r.game).set("cardFolder", r.cardFolder);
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
        status.set("release", releaseJson(release()));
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
        if (!vulkanLoader())
            status.set("vulkanMissing", std::string("Vulkan is not installed: toa needs the Vulkan loader (libvulkan.so.1) and "
                                                    "your graphics driver's Vulkan support. Install them with your "
                                                    "distribution's package manager (PLAYING.md lists them)."));
        return status;
    }

    // An event for the page from a worker thread: posted on the main queue, where the web view lives.
    void emitFromWorker(const char *event, Value data)
    {
        Value message = Value::object();
        message.set("event", event).set("data", std::move(data));
        auto text = std::make_shared<std::string>(json::dump(message));
        onMain([text] { postToPage(*text); });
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
    // The monitor the window is on, in pixels, and what "Auto (monitor)" picks there (src/display_auto.h).
    Value displayJson()
    {
        display_auto::Monitor monitor;
        GdkDisplay *display = gdk_display_get_default();
        GdkWindow *window = g.window ? gtk_widget_get_window(GTK_WIDGET(g.window)) : nullptr;
        GdkMonitor *screen = !display ? nullptr : window ? gdk_display_get_monitor_at_window(display, window)
                                                         : gdk_display_get_primary_monitor(display);
        if (!screen && display && gdk_display_get_n_monitors(display) > 0)
            screen = gdk_display_get_monitor(display, 0);
        if (screen)
        {
            GdkRectangle area{};
            gdk_monitor_get_geometry(screen, &area);
            const int factor = std::max(1, gdk_monitor_get_scale_factor(screen));
            monitor.ok = area.width > 0 && area.height > 0;
            monitor.width = area.width * factor;
            monitor.height = area.height * factor;
            monitor.hz = gdk_monitor_get_refresh_rate(screen) / 1000.0;
        }
        const display_auto::Resolved resolved = display_auto::resolve(monitor);
        Value display_ = Value::object();
        display_.set("ok", resolved.monitor.ok);
        if (resolved.monitor.ok)
        {
            display_.set("width", resolved.monitor.width).set("height", resolved.monitor.height);
            display_.set("hz", resolved.monitor.hz);
            display_.set("scale", resolved.scale).set("frameRate", resolved.frameRate);
        }
        return display_;
    }

    std::string webkitVersion()
    {
        return "WebKitGTK " + std::to_string(webkit_get_major_version()) + "." + std::to_string(webkit_get_minor_version()) +
               "." + std::to_string(webkit_get_micro_version());
    }

    // No Renderer key: toa starts with native-vk on Linux, so the page shows that, not config.cpp's pcsx2.
    // Display only: toa.ini gets the key when the user picks a renderer.
    const char *settingFallback(const config::Setting &setting)
    {
        return std::string(setting.section) == "Display" && std::string(setting.key) == "Renderer" ? "native-vk" : setting.fallback;
    }

    // The settings as the pages show them (init, and settings: toa.ini again after the game's own panel wrote it).
    Value settingsJson(const config::Loaded &ini)
    {
        Value settings = Value::object();
        for (const config::Setting &setting : config::settings())
            settings.set(std::string(setting.section) + "." + setting.key, settingValue(ini, setting.section, setting.key, settingFallback(setting)));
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
            defaults.set(std::string(setting.section) + "." + setting.key, settingFallback(setting));
        Value rejected = Value::array();
        for (const std::string &entry : ini.rejected)
            rejected.push(entry);
        Value overrides = Value::array();
        for (const char *name : kOverrides)
            if (!environmentValue(name).empty())
                overrides.push(name);

        Value init = Value::object();
        init.set("version", kVersion).set("platform", std::string("linux")).set("webview", webkitVersion());
        init.set("exeDir", utf8(g.exeDir)).set("ini", utf8(iniPath()));
        if (!recomp::managed() && toa::quiver::manages(exeDirectory())) // Quiver writes its marker beside the program, not into a data root
            init.set("updatesBy", std::string("quiver"));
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

    // Reads toa's output until it closes, into logs/last_run.log and the page's queue. The caller reaps it.
    void readGameLog(int pipe, FILE *log, pid_t pid)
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

    // The child's environment: ours, PS2X_STATE_LOAD_AT for a resume only (toa sets its own defaults on Linux).
    std::vector<std::string> childEnvironment(const std::string &loadAt)
    {
        std::vector<std::string> entries;
        for (char **entry = environ; entry && *entry; ++entry)
            if (std::strncmp(*entry, "PS2X_STATE_LOAD_AT=", 19) != 0)
                entries.emplace_back(*entry);
        if (!loadAt.empty())
            entries.push_back("PS2X_STATE_LOAD_AT=" + loadAt);
        return entries;
    }

    bool startGame(bool resume, const std::string &state, std::string &error, bool waitForExit = false)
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
        if (::access(gameExe().c_str(), X_OK) != 0)
        {
            error = utf8(gameExe().filename()) + " is missing: it belongs next to toa_launcher (" + utf8(g.exeDir) + ").";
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
        if (::pipe2(fds, O_CLOEXEC) != 0)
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
        posix_spawn_file_actions_addchdir_np(&actions, g.exeDir.c_str()); // glibc 2.29
        posix_spawnattr_t attributes;
        posix_spawnattr_init(&attributes);
        // In its own process group (a Ctrl+C meant for the launcher's terminal does not reach it), with default signal
        // handling. The launcher's own descriptors are close-on-exec (pipe2, "e" opens, GLib's).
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
        posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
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
        if (waitForExit)
        {
            // Managed play has no application loop. Drain the same bounded log here, then reap below.
            recomp::passStopTo(pid);
            readGameLog(fds[0], log, pid);
            return true;
        }
        wakePad(); // also with the window behind others: lets go of the pad
        g.game.startedAt = nowSeconds();
        g.game.stoppedByUser = false;
        {
            std::lock_guard<std::mutex> lock(g.game.mutex);
            g.game.pending.clear();
            g.game.tail.clear();
            g.game.dropped = 0;
        }
        g.game.reader = std::thread([pipe = fds[0], log, pid] {
            readGameLog(pipe, log, pid);
            onMain([pid] { onGameExited(pid); });
        });
        g.logTimer = g_timeout_add(200, [](gpointer) -> gboolean { flushLog(); return G_SOURCE_CONTINUE; }, nullptr);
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
            char text[96];
            switch (signal)
            {
            case SIGSEGV: return "toa crashed (segmentation fault, SIGSEGV).";
            case SIGBUS: return "toa crashed (bus error, SIGBUS).";
            case SIGILL:
            {
                const std::string text = toa::cpu::message(toa::cpu::check());
                return text.empty() ? "toa crashed (illegal instruction, SIGILL)." : text;
            }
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
        case toa::cpu::kExitCode: // toa's processor check (src/cpu_check.h)
        {
            const std::string text = toa::cpu::message(toa::cpu::check());
            return text.empty() ? "toa stopped at its processor check (exit code 76) though this launcher finds the processor fine. The log has the details." : text;
        }
        case 127:
            if (tailHas("error while loading shared libraries"))
                return "A system library toa needs is missing; the log names it. PLAYING.md lists the packages for Linux.";
            [[fallthrough]];
        default: return "toa ended with code " + std::to_string(code) + ".";
        }
    }

    void startUi();

    void onGameExited(pid_t pid)
    {
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR)
        {
        }
        if (g.logTimer)
            g_source_remove(g.logTimer);
        g.logTimer = 0;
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
        const double seconds = std::floor(nowSeconds() - g.game.startedAt);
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
            if (code == 0 || g.game.stoppedByUser)
            {
                quitApp();
                return;
            }
            startUi();
            return;
        }
        emit("gameExited", run);
        showWindow();
    }

    // ---- Dialogs and the desktop ----------------------------------------------------------------------------------

    std::optional<fs::path> pickIso(const fs::path &start)
    {
        GtkFileChooserNative *dialog = gtk_file_chooser_native_new("Choose your Tales of the Abyss disc image (USA or Japan)", g.window,
                                                                   GTK_FILE_CHOOSER_ACTION_OPEN, "_Open", "_Cancel");
        GtkFileChooser *chooser = GTK_FILE_CHOOSER(dialog);
        GtkFileFilter *filter = gtk_file_filter_new();
        gtk_file_filter_set_name(filter, "Disc images (.iso)");
        gtk_file_filter_add_pattern(filter, "*.[iI][sS][oO]");
        gtk_file_chooser_add_filter(chooser, filter);
        if (!start.empty() && fileInfo(start).directory)
            gtk_file_chooser_set_current_folder(chooser, start.c_str());
        std::optional<fs::path> result;
        if (gtk_native_dialog_run(GTK_NATIVE_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT)
            if (gchar *file = gtk_file_chooser_get_filename(chooser))
            {
                result = fs::path(file);
                g_free(file);
            }
        g_object_unref(dialog);
        return result;
    }

    // The desktop's default app for the folder or file (xdg-open's choice).
    bool openInShell(const fs::path &path, bool, std::string &error)
    {
        GError *problem = nullptr;
        gchar *uri = g_filename_to_uri(path.c_str(), nullptr, &problem);
        const bool opened = uri && g_app_info_launch_default_for_uri(uri, nullptr, &problem);
        g_free(uri);
        if (!opened)
        {
            error = utf8(path) + " could not be opened" + (problem ? std::string(": ") + problem->message : std::string(".")) +
                    "";
            if (problem)
                g_error_free(problem);
            return false;
        }
        return true;
    }

    // A desktop entry string (the spec's escapes for \ and line breaks).
    std::string desktopString(const std::string &text)
    {
        std::string out;
        for (char ch : text)
        {
            if (ch == '\\')
                out += "\\\\";
            else if (ch == '\n')
                out += "\\n";
            else if (ch != '\r')
                out += ch;
        }
        return out;
    }

    // One Exec argument: quoted, with ", `, $ and \ escaped (the Exec rules), then as a desktop entry string.
    std::string execArgument(const std::string &text)
    {
        std::string quoted = "\"";
        for (char ch : text)
        {
            if (ch == '"' || ch == '`' || ch == '$' || ch == '\\')
                quoted += '\\';
            quoted += ch;
        }
        return desktopString(quoted + "\"");
    }

    // "launcher": a desktop entry that opens the launcher; "play": one that starts the game (toa_launcher --play),
    // on the Desktop (XDG_DESKTOP_DIR). Marked executable and, where GNOME asks for it, trusted.
    std::optional<fs::path> createShortcut(bool play, std::string &error)
    {
        const char *desktopDir = g_get_user_special_dir(G_USER_DIRECTORY_DESKTOP);
        if (!desktopDir || !fileInfo(desktopDir).directory)
        {
            error = "This account has no Desktop folder.";
            return std::nullopt;
        }
        const fs::path target = fs::path(desktopDir) / (play ? "tales-of-the-abyss.desktop" : "tales-of-the-abyss-launcher.desktop");
        std::string text = "[Desktop Entry]\nType=Application\nVersion=1.0\n";
        text += std::string("Name=") + (play ? "Tales of the Abyss" : "Tales of the Abyss Launcher") + "\n";
        text += "Exec=" + execArgument(utf8(launcherExe())) + (play ? " --play" : "") + "\n";
        text += "Path=" + desktopString(utf8(g.exeDir)) + "\n";
        if (fileInfo(g.exeDir / "toa.png").exists)
            text += "Icon=" + desktopString(utf8(g.exeDir / "toa.png")) + "\n";
        text += "Terminal=false\nCategories=Game;\nStartupWMClass=toa_launcher\n";
        if (!writeFileAtomic(target, text, error))
        {
            error = utf8(target) + " could not be written: " + error;
            return std::nullopt;
        }
        ::chmod(target.c_str(), 0755);
        GFile *file = g_file_new_for_path(target.c_str());
        g_file_set_attribute_string(file, "metadata::trusted", "true", G_FILE_QUERY_INFO_NONE, nullptr, nullptr);
        g_object_unref(file);
        return target;
    }


    // ---- Commands from the page (launcher.cpp, one for one) ------------------------------------------------------

    using Command = void (*)(double id, const Value &args);

    void cmdInit(double id, const Value &)
    {
        const gint64 start = g_get_monotonic_time();
        Value init = initJson();
        std::fprintf(stderr, "toa_launcher: start data ready in %d ms\n", static_cast<int>((g_get_monotonic_time() - start) / 1000));
        reply(id, std::move(init));
        g.padAsked = true; // a page that was loaded again asks again
        g.padSent = {};
        wakePad();
    }

    // toa.ini's settings and bindings again (the game's settings panel writes them while the launcher is open, overlay-1212).
    void cmdSettings(double id, const Value &)
    {
        const config::Loaded ini = config::load(iniPath());
        reply(id, Value::object().set("settings", settingsJson(ini)).set("pad", padJson(ini, false)));
    }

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

    // The file dialog runs from the main loop, not inside WebKit's message signal (a nested loop there is fragile).
    void cmdChooseIso(double id, const Value &)
    {
        onMain([id]
        {
            const IsoChoice current = effectiveIso(config::load(iniPath()));
            const auto path = pickIso(current.path.parent_path());
            if (!path)
            {
                reply(id, Value::object().set("cancelled", true));
                return;
            }
            reply(id, useIso(*path));
        });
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
        if (g.window)
            gtk_window_iconify(g.window);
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
        after(16000, [pid] {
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

    std::optional<fs::path> pickSaves(bool folder)
    {
        GtkFileChooserNative *dialog = gtk_file_chooser_native_new(
            folder ? "Import PCSX2 saves: choose a folder card or a save folder" : "Import PCSX2 saves: choose a memory card or a .psu save",
            g.window, folder ? GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER : GTK_FILE_CHOOSER_ACTION_OPEN, "_Open", "_Cancel");
        GtkFileChooser *chooser = GTK_FILE_CHOOSER(dialog);
        gtk_file_chooser_set_current_folder(chooser, g_get_home_dir()); // not the Recent list
        if (!folder)
        {
            GtkFileFilter *filter = gtk_file_filter_new();
            gtk_file_filter_set_name(filter, "PS2 saves (.ps2, .psu)");
            gtk_file_filter_add_pattern(filter, "*.[pP][sS]2");
            gtk_file_filter_add_pattern(filter, "*.[pP][sS][uU]");
            gtk_file_chooser_add_filter(chooser, filter);
        }
        std::optional<fs::path> result;
        if (gtk_native_dialog_run(GTK_NATIVE_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT)
            if (gchar *file = gtk_file_chooser_get_filename(chooser))
            {
                result = fs::path(file);
                g_free(file);
            }
        g_object_unref(dialog);
        return result;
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
        const auto path = pickSaves(folder);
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
        gchar *base64 = g_base64_encode(reinterpret_cast<const guchar *>(bytes->data()), bytes->size());
        reply(id, Value::object().set("png", std::string(base64)));
        g_free(base64);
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
            path = g.exeDir / what;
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
            GError *problem = nullptr;
            if (!g_app_info_launch_default_for_uri(toa::quiver::kReleasePage, nullptr, &problem))
            {
                fail(id, std::string("The release page could not be opened") +
                             (problem ? std::string(": ") + problem->message : std::string(".")));
                if (problem)
                    g_error_free(problem);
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

    // A GS built without libpng says so in its replacement loader's message ("... built without libpng"): such a build
    // loads DDS replacements only. "unknown" when libpcsx2gs.so is missing or unreadable.
    std::string scanPngSupport(const fs::path &library)
    {
        static const std::string marker = "built without libpng";
        FILE *file = std::fopen(library.c_str(), "rb");
        if (!file)
            return "unknown";
        std::vector<char> buffer(1u << 20);
        std::string carry;
        bool found = false, readError = false;
        for (;;)
        {
            const size_t got = std::fread(buffer.data(), 1, buffer.size(), file);
            if (got == 0)
            {
                readError = std::ferror(file) != 0;
                break;
            }
            std::string chunk = carry;
            chunk.append(buffer.data(), got);
            if (chunk.find(marker) != std::string::npos)
            {
                found = true;
                break;
            }
            carry = chunk.substr(chunk.size() > marker.size() ? chunk.size() - marker.size() : 0);
        }
        std::fclose(file);
        return found ? "no" : readError ? "unknown" : "yes";
    }

    // The page asks on every redraw: the library is read again only when its size or modification time changed.
    std::string pcsx2PngSupport()
    {
        static std::mutex lock;
        static bool known = false;
        static off_t size = 0;
        static struct timespec mtime = {};
        static std::string answer;
        const fs::path library = g.exeDir / "libpcsx2gs.so";
        struct stat info = {};
        if (::stat(library.c_str(), &info) != 0)
            return "unknown";
        std::lock_guard<std::mutex> guard(lock);
        if (!known || info.st_size != size || info.st_mtim.tv_sec != mtime.tv_sec || info.st_mtim.tv_nsec != mtime.tv_nsec)
        {
            answer = scanPngSupport(library);
            size = info.st_size;
            mtime = info.st_mtim;
            known = answer != "unknown"; // a read error is tried again next time
        }
        return answer;
    }

    // texpack-ui-1208: how many replacement pictures (.png / .dds, any depth, as PCSX2 reads them) the pack folder holds.
    // texpack::countFiles caches the walk (the page asks on every redraw); an import or Open folder forgets it.
    void cmdCheats(double id, const Value &)
    {
        reply(id, cheats::pageJson(cheatsDir(), &release() == &jpRelease()));
    }

    // The Achievements page (achievements_json.h): the list and what the game wrote into achievements.json.
    void cmdAchievements(double id, const Value &) { reply(id, achievements::pageJson(cheatsDir().parent_path())); }

    void cmdTexPackInfo(double id, const Value &)
    {
        runJob(id, [](std::string &) -> Value
        {
            const texpack::Count count = texpack::countFiles(texPackDir());
            // Read the flag before and after: an import starting or ending meanwhile owns .import-tmp, not a crash.
            const bool writingBefore = g_texWriting;
            const bool staging = texpack::interrupted(texPackDir().parent_path());
            const bool interrupted = staging && !writingBefore && !g_texWriting;
            return Value::object()
                .set("files", count.files)
                .set("capped", count.capped)
                .set("path", utf8(texPackDir()))
                .set("png", pcsx2PngSupport())
                .set("interrupted", interrupted);
        }, false);
    }

    // texpack-ui-1208 import: the page asks for a zip or a folder; the picked path and its checked plan stay here, so
    // the page never names a path. texpack.cpp copies through a staging folder into replacements.
    std::mutex g_texImportLock;
    std::shared_ptr<texpack::Plan> g_texImport;
    std::shared_ptr<texpack::Progress> g_texProgress; // the running import's, under g_texImportLock

    fs::path texRootDir() { return texPackDir().parent_path(); }

    std::optional<fs::path> pickTexturePack(bool zip)
    {
        GtkFileChooserNative *dialog = gtk_file_chooser_native_new(
            zip ? "Import Texture Pack: choose a .zip file" : "Import Texture Pack: choose the pack's folder", g.window,
            zip ? GTK_FILE_CHOOSER_ACTION_OPEN : GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER, "_Open", "_Cancel");
        GtkFileChooser *chooser = GTK_FILE_CHOOSER(dialog);
        if (zip)
        {
            GtkFileFilter *filter = gtk_file_filter_new();
            gtk_file_filter_set_name(filter, "Zip files (.zip)");
            gtk_file_filter_add_pattern(filter, "*.[zZ][iI][pP]");
            gtk_file_chooser_add_filter(chooser, filter);
        }
        std::optional<fs::path> result;
        if (gtk_native_dialog_run(GTK_NATIVE_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT)
            if (gchar *file = gtk_file_chooser_get_filename(chooser))
            {
                result = fs::path(file);
                g_free(file);
            }
        g_object_unref(dialog);
        return result;
    }

    void cmdTexImportPick(double id, const Value &args)
    {
        const bool zip = args["kind"].string() == "zip";
        onMain([id, zip]
        {
            const auto path = pickTexturePack(zip);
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
        });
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
        if (!fs::exists(fs::symlink_status(texRootDir() / ".import-tmp", ec)) || g.busy.exchange(true))
            return;
        std::thread([]
        {
            std::string note;
            {
                TexWriting writing;
                texpack::recover(texRootDir(), note);
            }
            if (!note.empty())
                std::fprintf(stderr, "toa_launcher: %s\n", note.c_str());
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
        onMain([] { quitApp(); });
    }

    void capturePage();

    // Test hook (TOA_LAUNCHER_E2E): the script runs in the page as the body of an async function, sends the
    // same commands bridge.js does through window.chrome.webview, and returns a string; the host writes it to
    // TOA_LAUNCHER_E2E_OUT and quits. Only with both variables set; the script is read from a file, never argv.
    void onE2eDone(GObject *view, GAsyncResult *result, gpointer)
    {
        GError *problem = nullptr;
        JSCValue *value = webkit_web_view_call_async_javascript_function_finish(WEBKIT_WEB_VIEW(view), result, &problem);
        std::string text;
        if (problem)
        {
            text = std::string("e2e: ") + problem->message + "\n";
            g_error_free(problem);
        }
        else if (value && jsc_value_is_string(value))
        {
            gchar *string = jsc_value_to_string(value);
            text = string ? string : "";
            g_free(string);
        }
        else
            text = "e2e: no string\n";
        if (value)
            g_object_unref(value);
        std::string writeError;
        writeFileAtomic(pathFromUtf8(environmentValue("TOA_LAUNCHER_E2E_OUT")), text, writeError);
        g.quitConfirmed = true;
        quitApp();
    }

    void runE2e()
    {
        std::string error;
        const auto script = readFile(pathFromUtf8(g.e2ePath), 1u << 20, error);
        const std::string out = environmentValue("TOA_LAUNCHER_E2E_OUT");
        if (!script || out.empty())
        {
            std::string writeError;
            writeFileAtomic(pathFromUtf8(out), "e2e: no script (" + error + ") or no TOA_LAUNCHER_E2E_OUT\n", writeError);
            g.quitConfirmed = true;
            quitApp();
            return;
        }
        const std::string body = validUtf8(*script) ? *script : std::string("return 'e2e: script is not UTF-8';");
        webkit_web_view_call_async_javascript_function(g.webview, body.c_str(), static_cast<gssize>(body.size()), nullptr,
                                                       nullptr, nullptr, nullptr, onE2eDone, nullptr);
        // TOA_LAUNCHER_E2E_DROP=<file>: 1 s later the view is sent to that file's URL, the navigation a file dropped on
        // the window makes (the page itself may not navigate to file:).
        if (const std::string drop = environmentValue("TOA_LAUNCHER_E2E_DROP"); !drop.empty())
            after(1000, [drop]
            {
                if (gchar *uri = g_filename_to_uri(drop.c_str(), nullptr, nullptr))
                {
                    webkit_web_view_load_uri(g.webview, uri);
                    g_free(uri);
                }
            });
    }

    void cmdReady(double id, const Value &)
    {
        reply(id, Value::object());
        if (!g.e2ePath.empty())
            onMain([] { runE2e(); });
        else if (!g.capturePath.empty())
            after(700, [] { capturePage(); });
    }

    // The game's state, cheap (no disc check): the page asks after Stop and when it comes back into view, so a lost
    // gameExited event (a page reload, a hidden page) can never leave it on "In game".
    void cmdGame(double id, const Value &)
    {
        reply(id, Value::object().set("running", gameRunning()).set("lastRun", g.lastRun));
    }

    const std::pair<const char *, Command> kCommands[] = {
        {"init", cmdInit},         {"settings", cmdSettings},         {"saveSettings", cmdSaveSettings}, {"savePad", cmdSavePad},       {"chooseIso", cmdChooseIso},
        {"disc", cmdDisc},         {"play", cmdPlay},                 {"stop", cmdStop}, {"game", cmdGame},             {"saves", cmdSaves},
        {"backup", cmdBackup},     {"formatCard", cmdFormatCard}, {"restore", cmdRestore},
        {"open", cmdOpen},         {"thumb", cmdThumb},               {"swapSystem", cmdSwapSystem}, {"importSaves", cmdImportSaves}, {"shortcut", cmdShortcut},
        {"cacheInfo", cmdCacheInfo}, {"texPackInfo", cmdTexPackInfo}, {"achievements", cmdAchievements}, {"cheats", cmdCheats}, {"texImportPick", cmdTexImportPick}, {"texImportRun", cmdTexImportRun}, {"texImportCancel", cmdTexImportCancel}, {"texImportProgress", cmdTexImportProgress}, {"texImportDiscard", cmdTexImportDiscard}, {"clearCache", cmdClearCache},   {"page", cmdPage}, {"keepOpen", cmdKeepOpen},     {"quit", cmdQuit},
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

    void onDrop(const fs::path &file)
    {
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

    void onSnapshot(GObject *view, GAsyncResult *result, gpointer)
    {
        GError *problem = nullptr;
        if (cairo_surface_t *surface = webkit_web_view_get_snapshot_finish(WEBKIT_WEB_VIEW(view), result, &problem))
        {
            cairo_surface_write_to_png(surface, g.capturePath.c_str());
            cairo_surface_destroy(surface);
        }
        if (problem)
            g_error_free(problem);
        quitApp();
    }

    void capturePage()
    {
        webkit_web_view_get_snapshot(g.webview, WEBKIT_SNAPSHOT_REGION_VISIBLE, WEBKIT_SNAPSHOT_OPTIONS_NONE, nullptr,
                                     onSnapshot, nullptr);
    }

    // window.chrome.webview for bridge.js: postMessage goes to the "toa" handler, replies come back through
    // __toaDeliver as a MessageEvent-like {data}.
    const char *const kShim =
        "(function () {\n"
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

    // ---- WebKitGTK glue -----------------------------------------------------------------------------------------------

    // Serves toa-app://app/<path> from <root>/launcher-ui and toa-app://art/<name> from <root>/launcher-art; never a
    // path outside them.
    void onSchemeRequest(WebKitURISchemeRequest *request, gpointer)
    {
        GUri *uri = g_uri_parse(webkit_uri_scheme_request_get_uri(request), G_URI_FLAGS_NONE, nullptr);
        const std::string hostName = uri && g_uri_get_host(uri) ? g_uri_get_host(uri) : "";
        std::string relative = uri && g_uri_get_path(uri) ? g_uri_get_path(uri) : "";
        if (uri)
            g_uri_unref(uri);
        fs::path base;
        if (hostName == "app")
            base = g.uiDir;
        else if (hostName == "art")
            base = artDir();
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
            if (!rootError && !fileError && utf8(file).compare(0, rootText.size(), rootText) == 0 && fileInfo(file).exists &&
                !fileInfo(file).directory)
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
        const std::string data = body ? *body : std::string();
        GInputStream *stream = g_memory_input_stream_new_from_data(g_memdup2(data.data(), data.size()),
                                                                   static_cast<gssize>(data.size()), g_free);
        WebKitURISchemeResponse *response = webkit_uri_scheme_response_new(stream, static_cast<gint64>(data.size()));
        webkit_uri_scheme_response_set_status(response, body ? 200 : 404, nullptr);
        webkit_uri_scheme_response_set_content_type(response, mime.c_str());
        SoupMessageHeaders *headers = soup_message_headers_new(SOUP_MESSAGE_HEADERS_RESPONSE);
        soup_message_headers_append(headers, "Content-Type", mime.c_str()); // the headers replace set_content_type's
        soup_message_headers_append(headers, "X-Content-Type-Options", "nosniff");
        soup_message_headers_append(headers, "Cache-Control", "no-store");
        webkit_uri_scheme_response_set_http_headers(response, headers); // takes the headers
        webkit_uri_scheme_request_finish_with_response(request, response);
        g_object_unref(response);
        g_object_unref(stream);
    }

    // Only the launcher's own page may send commands (the view never leaves toa-app://app/, see onDecidePolicy).
    void onScriptMessage(WebKitUserContentManager *, WebKitJavascriptResult *result, gpointer)
    {
        const char *page = g.webview ? webkit_web_view_get_uri(g.webview) : nullptr;
        if (!page || !g_str_has_prefix(page, "toa-app://app/"))
        {
            std::fprintf(stderr, "toa_launcher: message ignored, not from the launcher's page\n");
            return;
        }
        JSCValue *value = webkit_javascript_result_get_js_value(result);
        if (!value || !jsc_value_is_string(value))
        {
            std::fprintf(stderr, "toa_launcher: message ignored, not a text\n");
            return;
        }
        g.pageLoaded = true; // the page is there and waits for the reply, also when LOAD_FINISHED comes later (issue 16)
        gchar *text = jsc_value_to_string(value);
        if (text)
            onMessage(text);
        g_free(text);
    }

    // The page stays on toa-app:; a file dropped on the window arrives as a navigation to it; nothing opens new windows.
    gboolean onDecidePolicy(WebKitWebView *, WebKitPolicyDecision *decision, WebKitPolicyDecisionType type, gpointer)
    {
        if (type == WEBKIT_POLICY_DECISION_TYPE_NEW_WINDOW_ACTION)
        {
            webkit_policy_decision_ignore(decision);
            return TRUE;
        }
        if (type != WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION)
            return FALSE;
        WebKitNavigationAction *action = webkit_navigation_policy_decision_get_navigation_action(WEBKIT_NAVIGATION_POLICY_DECISION(decision));
        const char *uri = webkit_uri_request_get_uri(webkit_navigation_action_get_request(action));
        if (uri && g_str_has_prefix(uri, "toa-app://app/"))
            return FALSE; // the default: load it
        webkit_policy_decision_ignore(decision);
        if (uri && g_str_has_prefix(uri, "file:"))
            if (gchar *file = g_filename_from_uri(uri, nullptr, nullptr))
            {
                onDrop(fs::path(file));
                g_free(file);
            }
        return TRUE;
    }

    void onLoadChanged(WebKitWebView *, WebKitLoadEvent event, gpointer)
    {
        if (event == WEBKIT_LOAD_FINISHED)
            g.pageLoaded = true;
    }

    void onWebProcessTerminated(WebKitWebView *view, WebKitWebProcessTerminationReason, gpointer)
    {
        g.pageLoaded = false;
        webkit_web_view_reload(view); // the page asks init again
    }

    GtkWidget *onCreate(WebKitWebView *, WebKitNavigationAction *, gpointer) { return nullptr; }

    bool windowShouldClose()
    {
        if (g.uiStarted && g.webview && g.pageLoaded && !g.quitConfirmed && !g.closeAsked && (gameRunning() || g.busy))
        {
            g.closeAsked = true;
            emit("closeRequested", Value::object().set("running", gameRunning()).set("busy", g.busy.load()));
            showWindow();
            return false;
        }
        g.quitConfirmed = true;
        return true;
    }

    gboolean onDeleteEvent(GtkWidget *, GdkEvent *, gpointer) { return windowShouldClose() ? FALSE : TRUE; }

    GtkApplication *g_app = nullptr;

    void quitApp()
    {
        g.quitConfirmed = true;
        if (g_app)
            g_application_quit(G_APPLICATION(g_app));
    }

    void showWindow()
    {
        if (!g.window)
            return;
        gtk_window_deiconify(g.window);
        gtk_window_present(g.window);
    }

    void fatal(const std::string &text)
    {
        std::fprintf(stderr, "toa_launcher: %s\n", text.c_str());
        GtkWidget *dialog = gtk_message_dialog_new(g.window, GTK_DIALOG_MODAL, GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE, "%s",
                                                   "Tales of the Abyss");
        gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog), "%s", text.c_str());
        gtk_dialog_run(GTK_DIALOG(dialog));
        gtk_widget_destroy(dialog);
    }

    void startUi()
    {
        if (g.uiStarted)
        {
            showWindow();
            return;
        }
        g.uiStarted = true;
        if (!fileInfo(g.uiDir / "index.html").exists)
        {
            fatal("The launcher's page is missing: " + utf8(g.uiDir / "index.html"));
            quitApp();
            return;
        }
        std::fprintf(stderr, "toa_launcher: %s, %s\n", kVersion, webkitVersion().c_str());
        WebKitWebContext *context = webkit_web_context_new_ephemeral();
        webkit_web_context_register_uri_scheme(context, kScheme, onSchemeRequest, nullptr, nullptr);
        WebKitSecurityManager *security = webkit_web_context_get_security_manager(context);
        webkit_security_manager_register_uri_scheme_as_secure(security, kScheme);
        webkit_security_manager_register_uri_scheme_as_cors_enabled(security, kScheme);
        WebKitUserContentManager *content = webkit_user_content_manager_new();
        WebKitUserScript *shim = webkit_user_script_new(kShim, WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
                                                        WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, nullptr, nullptr);
        webkit_user_content_manager_add_script(content, shim);
        webkit_user_script_unref(shim);
        g_signal_connect(content, "script-message-received::toa", G_CALLBACK(onScriptMessage), nullptr);
        webkit_user_content_manager_register_script_message_handler(content, "toa");
        g.webview = WEBKIT_WEB_VIEW(g_object_new(WEBKIT_TYPE_WEB_VIEW, "web-context", context, "user-content-manager", content,
                                                 nullptr));
        g_object_unref(context);
        g_object_unref(content);
        WebKitSettings *settings = webkit_web_view_get_settings(g.webview);
        webkit_settings_set_enable_developer_extras(settings, environmentValue("TOA_LAUNCHER_DEVTOOLS") == "1");
        webkit_settings_set_enable_back_forward_navigation_gestures(settings, FALSE);
        webkit_settings_set_javascript_can_open_windows_automatically(settings, FALSE);
        g_signal_connect(g.webview, "decide-policy", G_CALLBACK(onDecidePolicy), nullptr);
        g_signal_connect(g.webview, "load-changed", G_CALLBACK(onLoadChanged), nullptr);
        g_signal_connect(g.webview, "web-process-terminated", G_CALLBACK(onWebProcessTerminated), nullptr);
        g_signal_connect(g.webview, "create", G_CALLBACK(onCreate), nullptr);
        applyTheme();
        gtk_container_add(GTK_CONTAINER(g.window), GTK_WIDGET(g.webview));
        gtk_widget_show_all(GTK_WIDGET(g.window));
        if (g.capturePath.empty())
            gtk_window_present(g.window);
        webkit_web_view_load_uri(g.webview, "toa-app://app/index.html");
    }

    // The first window size: 1180 x 760 (TOA_LAUNCHER_SIZE=WxH for tests), at most 95 % of the monitor.
    void initialSize(int &width, int &height)
    {
        width = 1180;
        height = 760;
        const std::string size = environmentValue("TOA_LAUNCHER_SIZE");
        if (int w = 0, h = 0; std::sscanf(size.c_str(), "%dx%d", &w, &h) == 2 && w >= 640 && h >= 480 && w <= 4096 && h <= 4096)
            width = w, height = h;
        GdkDisplay *display = gdk_display_get_default();
        GdkMonitor *monitor = display ? gdk_display_get_primary_monitor(display) : nullptr;
        if (!monitor && display && gdk_display_get_n_monitors(display) > 0)
            monitor = gdk_display_get_monitor(display, 0);
        if (monitor)
        {
            GdkRectangle work{};
            gdk_monitor_get_workarea(monitor, &work);
            if (work.width > 0 && work.height > 0)
            {
                width = std::min(width, static_cast<int>(work.width * 0.95));
                height = std::min(height, static_cast<int>(work.height * 0.95));
            }
        }
    }

    // --play (the desktop entry), in the first launcher or forwarded from a second one: start the game.
    void playFromShortcut()
    {
        if (gameRunning())
        {
            showWindow();
            return;
        }
        std::string error;
        if (startGame(false, {}, error))
        {
            if (g.uiStarted)
                emit("gameStarted", Value::object().set("pid", static_cast<double>(g.game.pid)));
        }
        else if (g.uiStarted)
        {
            emit("notice", Value::object().set("text", error));
            showWindow();
        }
        else
        {
            g.lastRun = Value::object().set("failed", true).set("message", error).set("code", -1).set("seconds", 0);
            startUi();
        }
    }

    // GTK's accessibility bridge (libatk-bridge) leaves its hooks behind when its connection to the accessibility bus fails at the
    // start. WebKit's page process may get its own connection all the same, hands the window its part, and the hook then reads
    // the bridge's missing data: a crash at the start, seen when the bus drops the first client. Without data the hooks go; with it
    // nothing changes, so screen readers keep working.
    void dropDeadBridge()
    {
        void *bridge = dlopen("libatk-bridge-2.0.so.0", RTLD_NOW | RTLD_NOLOAD);
        if (!bridge)
            return;
        if (void **data = static_cast<void **>(dlsym(bridge, "spi_global_app_data")); data && !*data)
        {
            ATK_PLUG_CLASS(g_type_class_ref(ATK_TYPE_PLUG))->get_object_id = nullptr; // the classes stay referenced: so do the changes
            ATK_SOCKET_CLASS(g_type_class_ref(ATK_TYPE_SOCKET))->embed = nullptr;
            std::fprintf(stderr, "toa_launcher: no accessibility bus: screen readers cannot read this window\n");
        }
        dlclose(bridge);
    }

    int onCommandLine(GApplication *, GApplicationCommandLine *commandLine, gpointer)
    {
        gint argc = 0;
        gchar **argv = g_application_command_line_get_arguments(commandLine, &argc);
        bool play = false;
        for (int i = 1; i < argc; ++i)
            if (std::strcmp(argv[i], "--play") == 0)
                play = true;
        g_strfreev(argv);
        static bool first = true;
        if (first)
        {
            first = false;
            dropDeadBridge();
            // GTK runs from here on (the application's startup): the theme, and GTK's own dark preference to go back to.
            const config::Loaded ini = config::load(iniPath());
            g.theme = settingValue(ini, "Launcher", "Theme", "system");
            if (const std::string theme = environmentValue("TOA_LAUNCHER_THEME"); !g.capturePath.empty() && !theme.empty())
                g.theme = theme;
            if (GtkSettings *settings = gtk_settings_get_default())
                g_object_get(settings, "gtk-application-prefer-dark-theme", &g.systemPrefersDark, nullptr);
            int width = 0, height = 0;
            initialSize(width, height);
            g.window = GTK_WINDOW(gtk_application_window_new(g_app));
            gtk_window_set_title(g.window, "Tales of the Abyss");
            gtk_window_set_default_size(g.window, width, height);
            gtk_window_set_position(g.window, GTK_WIN_POS_CENTER);
            GdkGeometry minimum{};
            minimum.min_width = 860;
            minimum.min_height = 580;
            gtk_window_set_geometry_hints(g.window, nullptr, &minimum, GDK_HINT_MIN_SIZE);
            if (fileInfo(g.exeDir / "toa.png").exists)
                gtk_window_set_icon_from_file(g.window, (g.exeDir / "toa.png").c_str(), nullptr);
            g_signal_connect(g.window, "delete-event", G_CALLBACK(onDeleteEvent), nullptr);
            g_signal_connect(g.window, "notify::is-active", G_CALLBACK(onWindowActive), nullptr);
            if (play)
                playFromShortcut();
            else
                startUi();
            return 0;
        }
        if (play)
            playFromShortcut();
        else
            startUi();
        return 0;
    }

    // The data root: TOA_LAUNCHER_ROOT, else the launcher's own folder.
    fs::path dataRoot()
    {
        if (const std::string root = environmentValue("TOA_LAUNCHER_ROOT"); !root.empty())
            return pathFromUtf8(root);
        return exeDirectory();
    }

    // A managed start must never hand its request to a process with a different RL_SESSION.
    std::string lockFolder()
    {
        g.lockFd = ::open((g.exeDir / ".toa_launcher.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (g.lockFd < 0 && recomp::managed())
            return "Cannot lock the game folder. Check that you can write to it.";
        if (g.lockFd >= 0 && ::flock(g.lockFd, LOCK_EX | LOCK_NB) != 0)
            return "Close the other launcher first.";
        return {};
    }

    std::string managedPlay(const fs::path &image)
    {
        if (auto error = lockFolder(); !error.empty())
            return error;
        auto error = recomp::prepare(g.exeDir, image, g_release, [] { return otherGameProcess() != 0; });
        if (!error.empty())
            return error;
        if (!texpack::recover(texRootDir(), error))
            return "Could not finish restoring the texture pack. " + error;
        if (!startGame(false, {}, error, true))
            return error;
        int status = 0;
        while (::waitpid(g.game.pid, &status, 0) < 0)
            if (errno != EINTR)
                return "Could not read the game's exit status.";
        recomp::stopTarget.store(0); // reaped: the number may belong to another process from here on
        if (recomp::stopAsked.load())
            return {};
        return status == 0 ? std::string() : describeExit(status) + "\nSee logs/last_run.log.";
    }

    // One application id per data root, so a second launcher of the same folder hands its --play to the first.
    std::string applicationId(const fs::path &root)
    {
        uint32_t hash = 2166136261u;
        for (unsigned char ch : realPath(root))
            hash = (hash ^ ch) * 16777619u;
        char id[64];
        std::snprintf(id, sizeof(id), "local.toa.launcher.r%08x", hash);
        return id;
    }
}

int main(int argc, char *argv[])
{
    signal(SIGPIPE, SIG_IGN); // a closed page or pipe is an error code, not the end of the launcher
    // WebKitGTK's DMA-BUF renderer shows a blank page with some drivers (NVIDIA's); the launcher's page needs none of it.
    setenv("WEBKIT_DISABLE_DMABUF_RENDERER", "1", 0);
    g_set_prgname("toa_launcher");
    const auto failStart = [](const std::string &message) {
        if (gtk_init_check(nullptr, nullptr))
            fatal(message);
        else
            std::fprintf(stderr, "toa_launcher: %s\n", message.c_str());
        return 1;
    };
    if (recomp::managed() && !environmentValue("TOA_LAUNCHER_ROOT").empty())
        return failStart("Remove TOA_LAUNCHER_ROOT to use the installed game folder.");
    g.exeDir = dataRoot();
    if (g.exeDir.empty())
    {
        std::fprintf(stderr, "toa_launcher: its own folder is not known (/proc/self/exe)\n");
        return 1;
    }
    if (recomp::managed() && argc > 1 && std::strcmp(argv[1], "--play") == 0)
    {
        const auto error = managedPlay(argc >= 3 ? argv[2] : "");
        return error.empty() ? 0 : failStart(error);
    }
    g.uiDir = exeDirectory() / "launcher-ui";
    g.capturePath = environmentValue("TOA_LAUNCHER_CAPTURE");
    g.e2ePath = environmentValue("TOA_LAUNCHER_E2E");

    const std::string id = applicationId(g.exeDir);
    // Tests (capture, e2e) run on their own: no single instance there.
    const GApplicationFlags flags = static_cast<GApplicationFlags>(
        G_APPLICATION_HANDLES_COMMAND_LINE | (!recomp::managed() && g.capturePath.empty() && g.e2ePath.empty() ? 0 : G_APPLICATION_NON_UNIQUE));
    g_app = gtk_application_new(id.c_str(), flags);
    g_signal_connect(g_app, "command-line", G_CALLBACK(onCommandLine), nullptr);
    GError *problem = nullptr;
    if (!g_application_register(G_APPLICATION(g_app), nullptr, &problem))
    {
        std::fprintf(stderr, "toa_launcher: %s\n", problem ? problem->message : "no application");
        if (problem)
            g_error_free(problem);
        return 1;
    }
    // GTK has set the user's locale by now. Its dialogs keep the language; numbers are read and written with a '.'.
    setlocale(LC_NUMERIC, "C");
    if (!g_application_get_is_remote(G_APPLICATION(g_app)))
    {
        if (const auto error = lockFolder(); !error.empty())
        {
            if (recomp::managed())
                fatal(error);
            else
                std::fprintf(stderr, "toa_launcher: another launcher uses %s\n", g.exeDir.c_str());
            return recomp::managed() ? 1 : 0;
        }
    }
    startTexImportRecover(); // after the lock: only one launcher touches the textures folder
    const int status = g_application_run(G_APPLICATION(g_app), argc, argv);
    if (g.game.reader.joinable())
    {
        g.game.reader.detach(); // the game goes on without the launcher
        std::fflush(nullptr);
        std::_Exit(status);
    }
    g_object_unref(g_app);
    return status;
}
