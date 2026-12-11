// toa.exe: Tales of the Abyss (USA, SLUS-21386) on the PS2Recomp runtime. Boots the recompiled main executable
// from the files tools/disc.py extracted and reads the game's data from the disc image.
//
//   toa.exe [--iso <image.iso>] [--disc <folder>]
//
// Defaults: the TOA_ISO and TOA_DISC environment variables, then [Game] Iso in toa.ini, else disc\ in the repository
// (found from the executable's folder) and "Tales of the Abyss (USA).iso" next to the repository.
//
// toa.ini next to the program (toa_launcher.exe writes it) holds the settings and the controls; see applySettings.
#include "fmv/fmv.h"
#include "cri_audio/cri_audio.h"
#include "ee_native.h"
#include "fast_load.h"
#include "game_icon.h"
#include "skip_intro.h"
#include "first_setup.h"
#include "field60.h"
#include "ps2x/iop/toasave.h"
#include "save_thumb.h"
#include "se_bank_guard.h"
#include "se_bank_ready.h"
#include "hle.h"
#include "button_icons_data.h"
#include "overlays.h"
#include "status.h"
#include "cheats.h"

#include "ps2_runtime.h"
#include "ps2_host_backend.h"
#include "runtime/ps2_display_options.h"
#include "runtime/gs/gs_pcsx2_backend.h" // TexturePackFolder(): the texture pack folder for both renderers
#if defined(PS2X_ENABLE_DEBUG_UI)
#include "ps2_debug_panel.h"
#include "runtime/gs/gs_pcsx2_backend.h"
#if defined(TOA_HOST_UI)
#include "host_ui.h"
#endif
#endif
#if defined(TOA_NATIVE_RENDERER)
#include "render/gs_native_backend.h"
#include "render/gs_tex_prebake.h"
#include "runtime/gs/gs_threaded_backend.h"
#endif

#if defined(TOA_LEVELB)
#include "runtime/gs/gs_levelb.h"
#endif

#include <cctype>
#include <chrono>
#include <cstdio>
#include <thread>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <vector>
#include <system_error>
// After ps2_runtime.h: display_auto.h includes <windows.h> on Windows, whose EXCEPTION_BREAKPOINT macro clashes with that header's enum.
#include "display_auto.h"
#if defined(__APPLE__) && defined(__has_include)
#if __has_include(<SDL3/SDL.h>)
#define TOA_DISPLAY_AUTO_SDL3 1
#include <SDL3/SDL.h>
#endif
#endif

#if defined(__linux__)
#include <pthread.h>
#endif

namespace fs = std::filesystem;

#ifdef TOA_VU1_PROGRAMS
// generated/vu1/vu1_programs.cpp (vu1_recomp): the VU1 microprograms (tools/vu1_scan.py) as C++, found by image hash.
void registerGeneratedVu1Programs();
#endif

namespace
{
    // The window and taskbar icon while the game runs: Mieu, read from the player's disc image (src/game_icon.h). It is
    // read beside the runtime's start (about 75 ms) and set once the window is open. The executable's own icon
    // (resources/toa.ico) stays when the image is missing, the picture does not decode or the window takes no icon.
    struct DiscIcons
    {
        std::vector<toa::game_icon::Image> icons;
        std::string error; // why there are none
    };

    DiscIcons readDiscIcons(const fs::path &iso)
    {
        DiscIcons read;
        toa::game_icon::load(iso, read.icons, read.error); // leaves icons empty when it fails
        return read;
    }

    // On the main thread, the window open. One [icon] line.
    void setWindowIcon(const DiscIcons &read)
    {
        if (read.icons.empty())
        {
            std::cerr << "[icon] the disc's picture is not available (" << read.error << "); the built-in icon stays\n";
            return;
        }
        std::vector<HostIconImage> images;
        for (const toa::game_icon::Image &icon : read.icons)
            images.push_back({icon.size, icon.rgba.data()});
        if (hostWindowSetIcon(images.data(), static_cast<int>(images.size())))
            std::cerr << "[icon] window icon from the disc (" << images.size() << " sizes)\n";
        else
            std::cerr << "[icon] the window takes no icon; the built-in icon stays\n";
    }

    constexpr const char *kBootElf = "SLUS_213.86";
    constexpr const char *kDiscImage = "Tales of the Abyss (USA).iso";

    void printUsage()
    {
        std::cout << "usage: toa [--iso <image.iso>] [--disc <folder with " << kBootElf << ">]\n"
                  << "       toa --export-card <new.ps2>   (savedata/SLUS-21386 -> a PCSX2 memory card image)\n"
                  << "       toa --prebake-textures [--iso <image.iso>] [--background]   (AI texture upscaling: the disc's textures into the texture cache ahead of play)\n"
                  << "Needs your own USA disc (SLUS-21386) and the files tools\\disc.py extract writes from it.\n";
    }

    // The repository root: the folder whose disc\ holds the boot executable, searched upwards from the program.
    fs::path findRoot(const fs::path &exeDir)
    {
        std::error_code error;
        fs::path dir = exeDir;
        for (int level = 0; level < 4 && !dir.empty(); ++level, dir = dir.parent_path())
        {
            if (fs::exists(dir / "disc" / kBootElf, error))
            {
                return dir;
            }
        }
        return {};
    }

    // A path as UTF-8 text. path::string() on Windows converts to the ANSI code page and throws for a character outside
    // it (a folder name the disc image dialog of the first start can give: handheld-setup-1209).
    std::string pathUtf8(const fs::path &path)
    {
        const std::u8string text = path.u8string();
        return std::string(text.begin(), text.end());
    }

    const char *environment(const char *name)
    {
        const char *value = std::getenv(name);
        return value && *value ? value : nullptr;
    }

    void setEnvironment(const char *name, const char *value)
    {
#if defined(_WIN32)
        _putenv_s(name, value);
#else
        setenv(name, value, 1);
#endif
    }

    // The monitor the game window opens on, for [Display] Scale / FrameRate = auto: the primary monitor (the game keeps no saved
    // window position). Windows: the display configuration; macOS: SDL3's current display mode (pixels = points * density); Linux and
    // anything else: no information, the callers fall back to Scale 1 / FrameRate 60.
    toa::display_auto::Monitor detectGameMonitor()
    {
#if defined(_WIN32)
        return toa::display_auto::detectMonitor(nullptr);
#elif defined(TOA_DISPLAY_AUTO_SDL3)
        toa::display_auto::Monitor monitor;
        if (SDL_Init(SDL_INIT_VIDEO))
        {
            const SDL_DisplayID display = SDL_GetPrimaryDisplay();
            if (const SDL_DisplayMode *mode = display ? SDL_GetCurrentDisplayMode(display) : nullptr)
            {
                const float density = mode->pixel_density > 0.0f ? mode->pixel_density : 1.0f;
                monitor.ok = mode->w > 0 && mode->h > 0;
                monitor.width = static_cast<int>(static_cast<float>(mode->w) * density + 0.5f);
                monitor.height = static_cast<int>(static_cast<float>(mode->h) * density + 0.5f);
                monitor.hz = mode->refresh_rate;
            }
            SDL_QuitSubSystem(SDL_INIT_VIDEO);
        }
        return monitor;
#else
        return {};
#endif
    }

    using Ini = std::map<std::string, std::map<std::string, std::string>>;

    // "[Section]" and "Key=Value" lines; ';' and '#' start comments. Missing file: no settings.
    Ini readIni(const fs::path &path)
    {
        Ini ini;
        std::ifstream file(path);
        std::string line;
        std::string section;
        const auto trim = [](std::string text)
        {
            const size_t first = text.find_first_not_of(" \t\r");
            const size_t last = text.find_last_not_of(" \t\r");
            return first == std::string::npos ? std::string() : text.substr(first, last - first + 1u);
        };
        bool first = true;
        while (std::getline(file, line))
        {
            if (first && line.compare(0, 3, "\xEF\xBB\xBF") == 0)
                line.erase(0, 3); // a UTF-8 byte order mark (Notepad)
            first = false;
            line = trim(line);
            if (line.empty() || line[0] == ';' || line[0] == '#')
                continue;
            if (line.front() == '[' && line.back() == ']')
            {
                section = trim(line.substr(1u, line.size() - 2u));
                continue;
            }
            const size_t equals = line.find('=');
            if (equals != std::string::npos && !section.empty())
                ini[section][trim(line.substr(0u, equals))] = trim(line.substr(equals + 1u));
        }
        return ini;
    }

    // A setting from toa.ini becomes the runtime's environment variable unless that is already set, so a test run can
    // still override the file.
    void setDefault(const std::string &name, const std::string &value)
    {
        if (!value.empty() && !environment(name.c_str()))
            setEnvironment(name.c_str(), value.c_str());
    }

    void applySettings(const Ini &ini)
    {
        const auto get = [&](const char *section, const char *key) -> std::string
        {
            const auto found = ini.find(section);
            if (found == ini.end())
                return {};
            const auto value = found->second.find(key);
            return value == found->second.end() ? std::string() : value->second;
        };
        // Internal resolution (Scale 1-8 | auto) and frame rate (60 | 120 | auto): "auto" is chosen from the monitor (src/display_auto.h); the
        // environment still wins. No Scale key = auto (default since disp-auto), and where the monitor is unknown (Linux, no
        // information) that leaves PS2X_GS_SCALE unset: the old default Scale 1. FrameRate: no key = 60 (PS2X_FRAME_RATE unset); 120 = PS2X_FRAME_RATE=120 on any monitor.
        std::string scale = get("Display", "Scale");
        std::string frameRate = get("Display", "FrameRate");
        const bool scaleByDefault = scale.empty();
        if (scaleByDefault)
            scale = "auto";
        if (!frameRate.empty() && frameRate != "60" && frameRate != "120" && frameRate != "auto")
        {
            std::fprintf(stderr, "[display] FrameRate=%s is not 60, 120 or auto: 60\n", frameRate.c_str());
            frameRate.clear();
        }
        // A value the environment already gives (a packet, a test tool) is not looked up: it wins anyway.
        const bool needScale = scale == "auto" && !environment("PS2X_GS_SCALE");
        const bool needFrameRate = frameRate == "auto" && !environment("PS2X_FRAME_RATE");
        if (needScale || needFrameRate)
        {
            const toa::display_auto::Resolved auto_ = toa::display_auto::resolve(detectGameMonitor());
            if (auto_.monitor.ok)
                std::fprintf(stderr, "[display] auto: monitor %dx%d %.3f Hz -> Scale %d, FrameRate %d\n", auto_.monitor.width,
                             auto_.monitor.height, auto_.monitor.hz, auto_.scale, auto_.frameRate);
            else
                std::fprintf(stderr, "[display] auto: no monitor information on this system -> Scale 1, FrameRate 60\n");
            if (needScale)
                scale = auto_.monitor.ok || !scaleByDefault ? std::to_string(auto_.scale) : std::string();
            if (needFrameRate)
                frameRate = std::to_string(auto_.frameRate);
        }
        else if (scale == "auto")
            scale.clear(); // PS2X_GS_SCALE is already set (setDefault keeps it); never pass the word "auto" on
        if (frameRate == "60")
            frameRate.clear(); // 60 is the game's own rate: PS2X_FRAME_RATE stays unset
        if (needScale || needFrameRate)
        {
            // What the run uses (the line above says only what the monitor allows): the environment and a number in toa.ini win.
            const char *scaleEnv = environment("PS2X_GS_SCALE");
            const char *rateEnv = environment("PS2X_FRAME_RATE");
            std::fprintf(stderr, "[display] applied: Scale %s, FrameRate %s\n",
                         scaleEnv ? scaleEnv : (scale.empty() ? "1" : scale.c_str()),
                         rateEnv ? rateEnv : (frameRate.empty() ? "60" : frameRate.c_str()));
        }
        setDefault("PS2X_GS_SCALE", scale);                                    // internal resolution, 1-8
        setDefault("PS2X_FRAME_RATE", frameRate);                              // 120 / 144 / 240: in-between frames (finding 021)
        setDefault("PS2X_PCSX2_VSYNC", get("Display", "Vsync"));               // 0 off, 1 FIFO, 2 mailbox
        setDefault("PS2X_ASPECT", get("Display", "Aspect"));                   // 4:3, 16:9, stretch
        setDefault("PS2X_PCSX2_FXAA", get("Display", "FXAA"));
        setDefault("PS2X_PCSX2_ANISOTROPY", get("Display", "Anisotropy"));
        // Native (Vulkan) edge smoothing and anisotropic filter (own keys, default off; a missing key, 0 or anything but the
        // allowed values leaves the variable unset; the environment wins). PCSX2 GS keeps Display.FXAA / Display.Anisotropy above.
        if (get("Display", "NativeFXAA") == "1")
            setDefault("PS2X_NATIVE_FXAA", "1");
        const std::string nativeAniso = get("Display", "NativeAnisotropy");
        if (nativeAniso == "2" || nativeAniso == "4" || nativeAniso == "8" || nativeAniso == "16")
            setDefault("PS2X_NATIVE_ANISOTROPY", nativeAniso);
        // Native (Vulkan) sharp text edges and bicubic magnification (own keys, default off; the environment wins).
        if (get("Display", "NativeHdText") == "1")
            setDefault("PS2X_NATIVE_HD_TEXT", "1");
        if (get("Display", "NativeTexFilter") == "cubic")
            setDefault("PS2X_NATIVE_TEX_FILTER", "cubic");
        // Native (Vulkan) HD button icons (own key; the environment wins). With the native Vulkan renderer on by default (set in
        // that group below; btn-hd-1130), "0" turns them off.
        const std::string hdIcons = get("Display", "NativeHdIcons");
        if (hdIcons == "0" || hdIcons == "1")
            setDefault("PS2X_NATIVE_HD_ICONS", hdIcons);
        // AI texture cache size cap in MB (texcache-size-1203, launcher Settings; default 2048 in gs_tex_upscale.cpp): a whole
        // number 1024..65536, anything else is left out (one log line). Read by the game and by --prebake-textures.
        if (const std::string cacheMb = get("Display", "NativeTexCacheMB"); !cacheMb.empty())
        {
            const bool digits = cacheMb.size() <= 5 && cacheMb[0] != '0' && cacheMb.find_first_not_of("0123456789") == std::string::npos;
            if (digits && std::stoi(cacheMb) >= 1024 && std::stoi(cacheMb) <= 65536)
                setDefault("PS2X_NATIVE_TEX_CACHE_MB", cacheMb);
            else
                std::fprintf(stderr, "[display] NativeTexCacheMB=%s is not a whole number from 1024 to 65536: left out\n", cacheMb.c_str());
        }
        // Native (Vulkan) texture upscaling (own key, default off; the environment wins).
        const std::string texUpscale = get("Display", "NativeTexUpscale");
        if (texUpscale == "xbrz2" || texUpscale == "hybrid2" || texUpscale == "esrgan")
            setDefault("PS2X_NATIVE_TEX_UPSCALE", texUpscale);
        // Native (Vulkan): the window present shrinks the picture with Lanczos-3 ("Sharp scaling"). "1" sets it as before; with the
        // native Vulkan renderer it is on by default (sharp-default-1128, on the user's word; set in that group below; macOS too
        // since the Mac A/B of 11-28: about 0.02-0.03 ms GPU per present, no cost above the noise) and only "0" turns it off.
        // The environment wins.
        const std::string presentSharp = get("Display", "NativePresentSharp");
        const bool presentSharpFromEnv = environment("PS2X_NATIVE_PRESENT_SHARP") != nullptr; // before any default is set
        if (presentSharp == "1")
            setDefault("PS2X_NATIVE_PRESENT_SHARP", "1");
        setDefault("PS2X_SHOW_FPS", get("Display", "FpsCounter"));
        // The renderer (renderer-default-1128, on the user's word): toa.ini [Display] Renderer = native-vk, pcsx2 or builtin; without
        // the key the native Vulkan renderer. The environment wins and is taken as given. native-vk from the default or toa.ini is
        // tried here, before anything is made: vulkanDeviceUsable() runs the renderer's own device start (loader, instance, the GPU
        // pick with its Vulkan 1.3 / dynamic rendering / dual-source blending checks, the device, shaders and pipelines), so a GPU
        // that lacks a feature fails here like one that is missing. Without a usable device the run uses PCSX2 GS on Windows
        // (Direct3D 11, so not the same cause; if pcsx2gs.dll does not load the runtime says so and uses the built-in GS) and the
        // built-in GS elsewhere (libpcsx2gs.so needs Vulkan too; macOS has no PCSX2 GS). A device that passes here and fails when
        // the back end makes its own a moment later leaves the built-in GS, with the back end's line.
        // "renderer" selects the knob group below. On macOS native-vk (the default or toa.ini) leaves it empty, so the Mac's own
        // measured group runs (as when the Mac launcher passes PS2X_GS_RENDERER=native-vk) and the PC group never does.
        const std::string rendererIni = get("Display", "Renderer");
        const char *rendererEnv = environment("PS2X_GS_RENDERER");
        std::string renderer = rendererIni;
        std::string rendererUse = rendererIni; // what the environment gets
        const char *rendererSource = rendererEnv ? "set by the environment" : rendererIni.empty() ? "the runtime's default" : "toa.ini Renderer";
        double rendererCheckMs = -1.0;
#if defined(TOA_NATIVE_RENDERER)
        if (rendererUse.empty() && !rendererEnv)
        {
            rendererUse = "native-vk";
            rendererSource = "default";
#ifndef __APPLE__
            renderer = rendererUse;
#endif
        }
        if (rendererUse == "native-vk" && !rendererEnv)
        {
            std::string why;
            const auto checkStart = std::chrono::steady_clock::now();
            const bool usable = toa::render::vulkanDeviceUsable(why);
            rendererCheckMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - checkStart).count();
            if (!usable)
            {
#ifdef _WIN32
                rendererUse = "pcsx2";
                const char *instead = "using PCSX2 GS (Direct3D 11)";
#elif defined(__APPLE__)
                rendererUse = "builtin";
                const char *instead = "using the built-in GS (there is no PCSX2 GS on macOS)";
#else
                rendererUse = "builtin";
                const char *instead = "using the built-in GS (PCSX2 GS needs Vulkan here too)";
#endif
                std::fprintf(stderr, "[gs] renderer chosen: native-vk (%s) has no usable Vulkan device (%s); %s\n", rendererSource, why.c_str(), instead);
                renderer = rendererUse;
                rendererSource = "fallback";
            }
        }
#endif
#ifdef __APPLE__
        if (renderer == "native-vk") // a toa.ini Renderer=native-vk on macOS: the Mac's own group below, never the PC one
            renderer.clear();
#endif
        setDefault("PS2X_GS_RENDERER", rendererUse == "builtin" ? "nativo" : rendererUse);
        {
            const char *now = environment("PS2X_GS_RENDERER");
            if (now && std::string(now) == "nativo") // the built-in GS's old name, kept in the variable
                now = "builtin";
            if (rendererCheckMs >= 0.0)
                std::fprintf(stderr, "[gs] renderer chosen: %s (%s; the Vulkan device check took %.0f ms)\n", now ? now : "pcsx2", rendererSource, rendererCheckMs);
            else
                std::fprintf(stderr, "[gs] renderer chosen: %s (%s)\n", now ? now : "pcsx2", rendererSource);
        }
        // Native (Vulkan): the knobs of the PC's "Play native 144.bat" (2026-11-24; "Play native.bat" is the same without RT_SCALE),
        // so the launcher's choice looks like those bats: the SDL3 window it presents on, the PC-confirmed native knobs, RT_SCALE=1
        // (the off-screen targets follow Scale), the VU job pool (not on macOS: no measurement there yet) and the GIF producer lock.
        // Not in the bats: PS2X_NATIVE_PRESENT_AT_VSYNC=1 (each field's present queued at the EE's vsync, not by the main loop;
        // n6b on the PC, 2026-11-24: lower latency and present interval p99; not on macOS, not measured there). It does nothing
        // with PS2X_FRAME_RATE: that wrapper is presented from the vblank's VSync already.
        // PS2X_FRAME_RATE and PS2X_GS_SCALE are not set here (the ini / the bats choose them), nor is the diagnostic
        // PS2X_NATIVE_WAIT_STATS. Without a Vulkan device it falls back to the built-in GS; every value the environment
        // already gives wins, the renderer included.
        // With a frame rate above 60 (the ini's, or PS2X_FRAME_RATE in the environment) the rest of the PC's "Play 144 warp.bat"
        // (2026-11-24, 1cf0c992) is set too: warp in-between frames drawn straight to the screen by the show thread, and the flips
        // stored by the GIF stage (PS2X_GS_FLIP_INBAND=3, also set at 60 by the list above). At 60 nothing else of it is set.
        // Not on macOS: not measured there.
        const char *chosen = environment("PS2X_GS_RENDERER"); // what the run uses: an environment setting (a packet) wins
        const bool nativeChosen = chosen && std::string(chosen) == "native-vk";
        const auto setKnob = [&](const char *knob)
        {
            const std::string setting(knob);
            const std::size_t equals = setting.find('=');
            setDefault(setting.substr(0, equals), setting.substr(equals + 1));
        };
        // Sharp scaling: on unless toa.ini says NativePresentSharp=0 (sharp-default-1128); one start line names the source. A macOS
        // build whose prebuilt SPIR-V lacks gs_sharp_cs (TOA_RENDER_NO_SHARP_SPIRV, src/render/CMakeLists.txt) sets no default and
        // says so (the knob would only print "not built in, ignored").
        const auto presentSharpDefault = [&]
        {
#ifdef TOA_RENDER_NO_SHARP_SPIRV
            (void)presentSharpFromEnv;
            std::fprintf(stderr, "[gs] native present sharp: off (not built in: the prebuilt SPIR-V has no gs_sharp_cs)\n");
#else
            if (presentSharp != "0")
                setDefault("PS2X_NATIVE_PRESENT_SHARP", "1");
            const char *sharpNow = environment("PS2X_NATIVE_PRESENT_SHARP");
            std::fprintf(stderr, "[gs] native present sharp: %s (%s)\n", sharpNow && sharpNow[0] == '1' ? "on" : "off",
                         presentSharpFromEnv ? "set by the environment" : presentSharp == "0" ? "toa.ini NativePresentSharp=0"
                                             : presentSharp == "1" ? "toa.ini NativePresentSharp=1" : "default");
#endif
        };
        if (renderer == "native-vk" && nativeChosen)
        {
            presentSharpDefault();
            if (hdIcons != "0") // HD button icons (btn-hd-1130): on unless toa.ini says NativeHdIcons=0
                setDefault("PS2X_NATIVE_HD_ICONS", "1");
            for (const char *knob : {"PS2X_HOST_WINDOW=sdl3", "PS2X_NATIVE_MASKED_WRITE=1", "PS2X_NATIVE_CLUT_CPU=1",
                                     "PS2X_NATIVE_FAST_UPLOAD=1", "PS2X_NATIVE_PALETTE_CACHE=1", "PS2X_GS_WAKE_BATCH=1",
                                     "PS2X_NATIVE_VERTEX_DIRECT=1", "PS2X_NATIVE_VERTEX_SPAN=1", "PS2X_NATIVE_SWAP_KEEP=1",
                                     "PS2X_NATIVE_RT_SCALE=1", "PS2X_GS_PACKET_LOCK=1",
#ifndef __APPLE__
                                     // PS2X_VIF_UNPACK_WIDE=1: the straight loop for evenly spaced UNPACKs (gc-vu-a; fuzz and
                                     // the game's verify mode 0 differ; Grand Chokmah's unpack share of the VU thread 6.8 -> 1.5 %)
                                     "PS2X_MTVU_POOL=1", "PS2X_VIF_UNPACK_WIDE=1", "PS2X_NATIVE_PRESENT_AT_VSYNC=1",
                                     // PS2X_GS_FLIP_INBAND=3 at every rate: DISPFB1/2 travel in band, equal-value writes do not wait
                                     // (perf-1126a, PC, 60: intervals over 25 ms per minute Grand Chokmah 236 -> 74, sai_t00e
                                     // 178 -> 72, all 3 rounds). Above 60 the group below sets it as well.
                                     "PS2X_GS_FLIP_INBAND=3",
#endif
                                 })
                setKnob(knob);
#ifndef __APPLE__
            const char *rate = environment("PS2X_FRAME_RATE"); // the resolved one: set above from the ini, or the environment's
            // Level B (levelb-default-1128, on the user's word): PS2X_LEVELB=1 above 60, with PS2X_FRAME_RATE_COOKED60=0 in place of
            // the list's COOKED60=1 below (level B needs the raw GIF stream on the GS thread). PC at 144, chain90: Grand Chokmah
            // presents/s +13.9 with the VU thread 85 -> 54 % busy, sai_t00e +4.8 with 91 -> 34 %, 0 CPU check fails. Off at 60 and
            // below, and when COOKED60 other than 0 is in the environment; PS2X_LEVELB in the environment (0 or 1) = no default, but
            // with 1 the list still sets COOKED60=0 where it is unset. Level B itself starts in main() after this list
            // (toa_lbgpu::start). Not on macOS: not measured there.
            {
                const int rateNow = rate ? std::atoi(rate) : 60;
                const char *levelbEnv = environment("PS2X_LEVELB");
                const char *cookedEnv = environment("PS2X_FRAME_RATE_COOKED60");
                const bool cookedOn = cookedEnv && std::atoi(cookedEnv) != 0;
                if (levelbEnv)
                {
                    std::fprintf(stderr, "[lbgpu] level B: set by the environment (PS2X_LEVELB=%s), no default\n", levelbEnv);
                    if (rateNow > 60 && std::string(levelbEnv) == "1")
                        setDefault("PS2X_FRAME_RATE_COOKED60", "0");
                }
                else if (rateNow <= 60)
                    std::fprintf(stderr, "[lbgpu] level B: default off at %d fps (on above 60)\n", rateNow);
                else if (cookedOn)
                    std::fprintf(stderr, "[lbgpu] level B: off: PS2X_FRAME_RATE_COOKED60=%s set by the environment\n", cookedEnv);
                else
                {
                    setDefault("PS2X_LEVELB", "1");
                    setDefault("PS2X_FRAME_RATE_COOKED60", "0");
                    std::fprintf(stderr, "[lbgpu] level B: default on at %d fps (PS2X_LEVELB=1, PS2X_FRAME_RATE_COOKED60=0)\n", rateNow);
                }
            }
            if (rate && std::atoi(rate) > 60)
                for (const char *knob : {"PS2X_FRAME_RATE_COOKED60=1", "PS2X_FRAME_RATE_OBSERVE_MEDIAN=1", "PS2X_FRAME_RATE_WARP_FORCE=1",
                                         "PS2X_FRAME_RATE_WARP_DIRECT=1", "PS2X_NATIVE_PRESENT_SLOTS=6", "PS2X_FRAME_RATE_WARP_SHOWTHREAD=1",
                                         "PS2X_FRAME_RATE_WARP_SHOWREFILL=1", "PS2X_FRAME_RATE_WARP_LATESKIP=1", "PS2X_GS_FLIP_INBAND=3"})
                    setKnob(knob);
            // C1nd (c1nd2-default-1127, on the user's word): L1's submits every 1 ms of recording together with every draw recorded
            // at once (scope defer off), at the resolved Scale 3 and below and a resolved frame rate above 60: the GPU gets the field
            // while the GS thread still records it (PC at 120, c1nd-sweep-1127: flush to end 1.9-5.1 ms shorter, presents/s +10..+29
            // on 11 of 13 maps, none worse), but every field costs the GPU 13-20 % more (the render scope restarts), too much at
            // Scale 4; at 60 it gains no presents (chain87: Grand Chokmah intervals over 25 ms per minute +27.6, GS thread +12-17
            // points). The pair is set only when neither variable is in the environment: one set there keeps both as given (A/B;
            // PS2X_NATIVE_SUBMIT_CHUNK_MS=0 alone is the off of before). Not on macOS: not measured there.
            {
                const char *scaleEnv = environment("PS2X_GS_SCALE"); // the resolved one: set above from the ini, or the environment's
                const int scaleNow = scaleEnv ? std::atoi(scaleEnv) : 1;
                const int rateNow = rate ? std::atoi(rate) : 60;
                const char *chunkEnv = environment("PS2X_NATIVE_SUBMIT_CHUNK_MS");
                const char *deferEnv = environment("PS2X_NATIVE_SCOPE_DEFER");
                if (chunkEnv || deferEnv)
                    std::fprintf(stderr, "[native] submit chunks: set by the environment (PS2X_NATIVE_SUBMIT_CHUNK_MS=%s, "
                                         "PS2X_NATIVE_SCOPE_DEFER=%s), no default\n",
                                 chunkEnv ? chunkEnv : "unset", deferEnv ? deferEnv : "unset");
                else if (scaleNow > 3)
                    std::fprintf(stderr, "[native] submit chunks: default off at Scale %d (on at Scale 3 and below)\n", scaleNow);
                else if (rateNow <= 60)
                    std::fprintf(stderr, "[native] submit chunks: default off at %d fps (on above 60)\n", rateNow);
                else
                {
                    setDefault("PS2X_NATIVE_SUBMIT_CHUNK_MS", "1");
                    setDefault("PS2X_NATIVE_SCOPE_DEFER", "0");
                    std::fprintf(stderr, "[native] submit chunks: default on at Scale %d, %d fps (PS2X_NATIVE_SUBMIT_CHUNK_MS=1, "
                                         "PS2X_NATIVE_SCOPE_DEFER=0)\n", scaleNow, rateNow);
                }
            }
            // Sprite cover (top-edge-1126 fix A rev4; default on since 2026-11-28 on the user's word): PS2X_NATIVE_SPRITE_COVER=1 at a
            // resolved Scale above 1 (a sprite or a flat half of an axis-aligned quad draws the subpixels of the 1x pixels the GS
            // covers: no dark first row / column, no tile-seam dashes; PC at 144: Grand Chokmah GS thread 59 -> 65 % of a core,
            // presents unchanged). The variable in the environment (0 or 1) = no default. Scale 1 draws those pixels already. Not
            // on macOS: no A/B there yet.
            {
                const char *scaleEnv = environment("PS2X_GS_SCALE"); // the resolved one, as above
                const int scaleNow = scaleEnv ? std::atoi(scaleEnv) : 1;
                const char *coverEnv = environment("PS2X_NATIVE_SPRITE_COVER");
                if (coverEnv)
                    std::fprintf(stderr, "[native] sprite cover: set by the environment (PS2X_NATIVE_SPRITE_COVER=%s), no default\n", coverEnv);
                else if (scaleNow <= 1)
                    std::fprintf(stderr, "[native] sprite cover: default off at Scale %d (on above Scale 1)\n", scaleNow);
                else
                {
                    setDefault("PS2X_NATIVE_SPRITE_COVER", "1");
                    std::fprintf(stderr, "[native] sprite cover: default on at Scale %d (PS2X_NATIVE_SPRITE_COVER=1)\n", scaleNow);
                }
            }
#endif
        }
#ifdef __APPLE__
        // macOS without a Renderer key (the play toa.ini has none; the Mac launcher, launcher/macos/host.mm, passes
        // PS2X_GS_RENDERER=native-vk in the environment): only the knobs measured on the Mac (mac-knobs-1126, exe 803f183f,
        // Scale 3: the same picture as without them in 5 scenes, 2-5 points less CPU, the GS thread behind 37 times instead of
        // 195 at 120). RT_SCALE (changes the picture, no gain), the VU job pool and PRESENT_AT_VSYNC (slower there) and the
        // > 60 group (wrong on a 60 Hz display) stay off. One knob per entry; the environment still wins. Sharp scaling and HD
        // button icons as above.
        else if (renderer.empty() && nativeChosen)
        {
            presentSharpDefault();
            if (hdIcons != "0")
                setDefault("PS2X_NATIVE_HD_ICONS", "1");
            for (const char *knob : {"PS2X_GS_WAKE_BATCH=1", "PS2X_NATIVE_VERTEX_DIRECT=1", "PS2X_NATIVE_VERTEX_SPAN=1",
                                     "PS2X_NATIVE_SWAP_KEEP=1", "PS2X_GS_PACKET_LOCK=1"})
                setKnob(knob);
        }
#endif
        setDefault("PS2X_AUDIO_MUTE", get("Audio", "Mute"));
        // HD audio, on when empty or absent: Interp = PS2X_SPU2_INTERP (sinc16 default; gauss = the SPU2's table, the
        // sound before B3.3.8; hermite, sinc8), AdxResample = PS2X_ADX_RESAMPLE (sinc default: the 32-tap upsampler
        // for CRI voices below 48 kHz; off = CRI's converter).
        setDefault("PS2X_SPU2_INTERP", get("Audio", "Interp"));
        setDefault("PS2X_ADX_RESAMPLE", get("Audio", "AdxResample"));
        setDefault("PS2X_AUDIO_LATENCY_MS", get("Audio", "Latency")); // ms of queued sound (40..300), empty: off
        setDefault("PS2X_AUDIO_LOWLAT", get("Audio", "LowLat")); // 1: small adaptive queue, our own low-latency sound device (empty: off)
        setDefault("PS2X_FF_KEY", get("Input", "FastForwardKey"));           // hold-to-fast-forward key, default Tab
        // Button icons (btn-icons-1123): playstation (default, the game's own), auto (last device used), xbox, keyboard.
        setDefault("PS2X_BUTTON_ICONS", get("Input", "ButtonIcons"));
        setDefault("PS2X_FAST_LOAD", get("Game", "FastLoad"));      // 0 off, log: with diagnostics; empty: on (since 2026-11-14)
        setDefault("PS2X_SKIP_INTRO", get("Game", "SkipIntro"));    // 1: logos, and the movie when a save exists
        // Save format: one file per save (savedata/SLUS-21386, with save-NN.json) is the default since 2026-11-17.
        // [Game] SaveFormat = card keeps the card file memcards/Mcd001.ps2 (hidden option: no row in the launcher);
        // toasave is the same as no key. Anything else is the default. The environment still wins.
        const std::string format = get("Game", "SaveFormat");
        if (!format.empty() && format != "card" && format != "toasave")
            std::fprintf(stderr, "[config] SaveFormat=%s is not card or toasave: toasave\n", format.c_str());
        if (format != "card")
        {
            setDefault("PS2X_SAVE_FORMAT", "toasave");
            setDefault("PS2X_SAVE_JSON", "1");
        }
        // Display mode: [Display] Mode = windowed | borderless | exclusive; without it the old Fullscreen=1 is borderless.
        // F11 switches a window to the chosen full-screen mode (borderless when the mode is windowed).
        if (const std::string mode = get("Display", "Mode"); mode == "borderless")
            ps2_host_display::setScreenMode(ps2_host_display::ScreenMode::Borderless);
        else if (mode == "exclusive")
            ps2_host_display::setScreenMode(ps2_host_display::ScreenMode::Exclusive);
        else if (mode.empty() || mode == "windowed")
        {
            if (mode.empty() && get("Display", "Fullscreen") == "1")
                ps2_host_display::setScreenMode(ps2_host_display::ScreenMode::Borderless);
        }
        else
            std::fprintf(stderr, "[display] Mode=%s is not windowed, borderless or exclusive: windowed\n", mode.c_str());
        // [Pad1]: player 1's bindings in PCSX2's syntax (Cross=Keyboard/Down;SDL-0/FaceSouth). With PS2X_PAD1 set
        // the runtime takes every binding from PS2X_PAD1_<KEY>, so the launcher writes the whole section.
        const auto pad = ini.find("Pad1");
        if (pad != ini.end() && !pad->second.empty() && !environment("PS2X_PAD1"))
        {
            setEnvironment("PS2X_PAD1", "1");
            for (const auto &[key, value] : pad->second)
            {
                std::string name = "PS2X_PAD1_";
                for (char ch : key)
                    name += static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
                setDefault(name, value);
            }
        }
    }
}

int main(int argc, char *argv[])
{
    // stdout is fully buffered when the launcher (or a test tool) reads it through a pipe, so its lines reached
    // last_run.log only when 4 KB had piled up or the game ended (a log that stayed at 0 bytes during play). A flush
    // every 250 ms puts every line on disk within 1 s; stderr is unbuffered and needs none.
    std::thread([]
                {
                    for (;;)
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(250));
                        std::fflush(stdout);
                    } })
        .detach();
#if defined(__linux__)
    // Deep guest call chains run on the host stack of the game thread (a std::thread): 16 MB, as toa.exe's /STACK
    // gives every thread on Windows. glibc's default is the 8 MB of RLIMIT_STACK.
    pthread_attr_t threadAttributes;
    if (pthread_attr_init(&threadAttributes) == 0)
    {
        pthread_attr_setstacksize(&threadAttributes, 16u << 20);
        pthread_setattr_default_np(&threadAttributes);
        pthread_attr_destroy(&threadAttributes);
    }
#endif
    ps2x::btnicons::registerTable(&toa_button_icons::kTable); // used only with [Input] ButtonIcons other than playstation
    std::error_code error;
    const fs::path exeDir = fs::absolute(fs::path(argv[0]), error).parent_path();

    fs::path iso;
    std::string isoSource; // where iso came from, for the first-start setup's messages
    fs::path disc;
    bool prebake = false;
    bool prebakeBackground = false;
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--export-card" && i + 1 < argc)
        {
            // savedata/SLUS-21386 (PS2X_SAVE_FORMAT=toasave) -> a PCSX2 memory card image, then exit
            const fs::path folder = ps2x::toasave::folderFor(exeDir / "memcards");
            const fs::path out = fs::absolute(fs::path(argv[++i]), error);
            if (fs::exists(out, error))
            {
                std::cerr << "error: " << out.string() << " exists; pass a new file name (nothing is overwritten)\n";
                return 2;
            }
            std::string why;
            size_t count = 0u;
            if (!ps2x::toasave::exportCard(folder, out, why, &count))
            {
                std::cerr << "error: export failed: " << why << "\n";
                return 1;
            }
            std::cout << "exported " << count << " save director" << (count == 1u ? "y" : "ies") << " from "
                      << folder.string() << " to " << out.string() << "\n";
            return 0;
        }
        if (arg == "--iso" && i + 1 < argc)
        {
            iso = argv[++i];
            isoSource = "--iso";
        }
        else if (arg == "--disc" && i + 1 < argc)
        {
            disc = argv[++i];
        }
        else if (arg == "--prebake-textures")
        {
            prebake = true;
        }
        else if (arg == "--background")
        {
            prebakeBackground = true; // with --prebake-textures: the bake goes on after the launcher closed (pauses, tray)
        }
        else if (arg == "--help" || arg == "-h")
        {
            printUsage();
            return 0;
        }
        else
        {
            std::cerr << "error: unknown argument " << arg << "\n";
            printUsage();
            return 2;
        }
    }
    if (iso.empty() && environment("TOA_ISO"))
    {
        iso = environment("TOA_ISO");
        isoSource = "TOA_ISO";
    }
    const Ini settings = readIni(exeDir / "toa.ini");
    applySettings(settings);
    // The network's pictures kept on disk (gs_tex_cache.h) in the player's data folder (PS2X_DATA_DIR, else next to the exe,
    // as the shader cache), a folder the updater never touches; toa.ini [Display] NativeTexCache=0 turns it off.
    const char *dataEnv = std::getenv("PS2X_DATA_DIR");
    const fs::path dataDir = dataEnv && *dataEnv ? fs::path(dataEnv) : exeDir;
    const auto displaySection = settings.find("Display");
    const bool texCacheOff = displaySection != settings.end() && displaySection->second.count("NativeTexCache") &&
                             displaySection->second.at("NativeTexCache") == "0";
    const fs::path texCache = dataDir / "texcache";
    // PCSX2 GS texture packs (texpack-ui-1208), toa.ini [Display]; the environment still wins. TexturePack 0/1 ->
    // PS2X_PCSX2_TEXTURES (the backend's default is on), TexturePrecache 0/1 -> PS2X_PCSX2_TEXTURE_PRECACHE, TextureDump=1 ->
    // PS2X_PCSX2_TEXTURE_DUMP = the pack folder (GSPcsx2Backend::TexturePackFolder(), the one lookup), so
    // dumps/ sits beside replacements/ (PCSX2 uses one folder for both). The folder is made here: PCSX2 makes only dumps/.
    if (displaySection != settings.end())
    {
        const auto key = [&](const char *name)
        {
            const auto found = displaySection->second.find(name);
            return found == displaySection->second.end() ? std::string() : found->second;
        };
        const std::string pack = key("TexturePack"), precache = key("TexturePrecache");
        if (pack == "0" || pack == "1")
            setDefault("PS2X_PCSX2_TEXTURES", pack);
        if (precache == "0" || precache == "1")
            setDefault("PS2X_PCSX2_TEXTURE_PRECACHE", precache);
        if (key("TextureDump") == "1" && !environment("PS2X_PCSX2_TEXTURE_DUMP"))
        {
            // The GS backend copies the value as-is into PCSX2's option string ("texture_dump=<dir>;"), read as UTF-8:
            // so UTF-8 here (path::string() throws on Windows for a name the ANSI code page cannot hold), and a folder
            // with a ';' (it would end the option early) gets no dump. Neither stops the game.
            try
            {
                const fs::path dumpDir = GSPcsx2Backend::TexturePackFolder();
                const std::u8string text = dumpDir.u8string();
                const std::string value(text.begin(), text.end());
                if (value.find(';') != std::string::npos)
                    std::fprintf(stderr, "[textures] TextureDump=1 left out: the folder name has a ';' (%s)\n", value.c_str());
                else
                {
                    std::error_code ec;
                    fs::create_directories(dumpDir, ec);
                    setDefault("PS2X_PCSX2_TEXTURE_DUMP", value);
                }
            }
            catch (const std::exception &e)
            {
                std::fprintf(stderr, "[textures] TextureDump=1 left out: %s\n", e.what());
            }
        }
    }
    // The native (Vulkan) renderer reads the same pack (texpack-native-1208): toa.ini [Display] TexturePack=0 turns it off
    // there too; otherwise PS2X_NATIVE_TEXTURE_PACK = GSPcsx2Backend::TexturePackFolder() (the PCSX2 GS's own lookup, so
    // both renderers always take the same folder), when it holds replacements/. The environment wins. The renderer reads
    // the value as a native narrow path: a folder name the Windows code page cannot hold is left out with a line (the
    // PCSX2 GS still gets it), never a stop.
    {
        bool packOff = false;
        if (displaySection != settings.end())
        {
            const auto packKey = displaySection->second.find("TexturePack");
            packOff = packKey != displaySection->second.end() && packKey->second == "0";
        }
        if (!packOff && !environment("PS2X_NATIVE_TEXTURE_PACK"))
        {
            try
            {
                std::error_code ec;
                const fs::path folder = GSPcsx2Backend::TexturePackFolder();
                if (fs::is_directory(folder / "replacements", ec))
                    setDefault("PS2X_NATIVE_TEXTURE_PACK", folder.string());
            }
            catch (const std::exception &e)
            {
                std::fprintf(stderr, "[textures] native texture pack left out: %s\n", e.what());
            }
        }
    }
    // PS2X_NATIVE_TEX_UPSCALE=esrgan (from the environment or toa.ini): the network's weights next to the exe (the
    // environment wins) and the cache folder; any other mode sets nothing.
    if (const char *mode = std::getenv("PS2X_NATIVE_TEX_UPSCALE"); (mode && std::string(mode) == "esrgan") || prebake)
    {
        setDefault("PS2X_NATIVE_ESRGAN_WEIGHTS", (exeDir / "models" / "realesr-animevideov3.toaesr").string());
        setDefault("PS2X_NATIVE_TEX_CACHE", texCacheOff ? std::string("0") : texCache.string());
    }
#if defined(TOA_LEVELB)
    toa_lbgpu::start(); // level B (PS2X_LEVELB): after the knob list above, before the game threads start
#endif
#if defined(TOA_NATIVE_RENDERER)
    // PS2X_GS_RENDERER=native-vk (experimental, finding 011): the native renderer instead of PCSX2's GS.
    GSThreadedBackend::SetFactory(&toa::render::makeGsBackend);
#endif
    if (iso.empty() && settings.count("Game") && settings.at("Game").count("Iso"))
    {
        const std::string &path = settings.at("Game").at("Iso");
        iso = fs::path(std::u8string(path.begin(), path.end()));
        isoSource = "toa.ini [Game] Iso";
    }
    if (disc.empty() && environment("TOA_DISC"))
    {
        disc = environment("TOA_DISC");
    }
    const bool discGiven = !disc.empty(); // --disc or TOA_DISC, not the disc\ folder searched for below
    fs::path root = findRoot(exeDir);
#if defined(TOA_SOURCE_ROOT)
    // A build folder outside the repository (Linux: ~/toa/build-linux-game): the repository it was configured from.
    if (root.empty())
    {
        root = findRoot(fs::path(TOA_SOURCE_ROOT));
    }
#endif
    if (disc.empty() && !root.empty())
    {
        disc = root / "disc";
    }
    if (iso.empty() && !root.empty())
    {
        iso = root.parent_path() / kDiscImage;
    }
#if !defined(__APPLE__)
    // First start without the launcher (handheld-setup-1209: Proton has no WebView2, SteamOS usually no WebKitGTK): no
    // disc folder anywhere and none given with --disc / TOA_DISC -> set up from the disc image into the game's folder, as
    // the launcher's Play page does. A folder that already has disc/ never gets here. (macOS: the app's launcher uses
    // the system's web view, and the game folder is outside the app bundle.)
    if (root.empty() && !discGiven && !prebake)
    {
        if (const fs::path gameDir = toa::setup::gameFolder(exeDir); !gameDir.empty())
        {
            const toa::setup::Result setup = toa::setup::run(gameDir, iso, isoSource, true);
            if (!setup.ok)
            {
                return 2;
            }
            disc = setup.disc;
            iso = setup.iso;
        }
    }
#endif
#if defined(TOA_NATIVE_RENDERER)
    // toa.ini [Display] PrebakeWhilePlaying (default 1): the game bakes the disc's textures not on disk yet while it plays,
    // with the GPU time the frames leave (gs_tex_upscale.h); PS2X_NATIVE_TEX_BAKE names the disc image or folder.
    if (const char *mode = std::getenv("PS2X_NATIVE_TEX_UPSCALE"); !prebake && mode && std::string(mode) == "esrgan" && !texCacheOff)
    {
        const bool whilePlaying = !(displaySection != settings.end() && displaySection->second.count("PrebakeWhilePlaying") &&
                                    displaySection->second.at("PrebakeWhilePlaying") == "0");
        std::error_code bakeError;
#ifdef __APPLE__
        (void)whilePlaying; // no network on macOS (esrgan scales as xbrz2 there): nothing to bake
        if (true)
#else
        if (!whilePlaying)
#endif
            setDefault("PS2X_NATIVE_TEX_BAKE", "0");
        else if (!iso.empty() && fs::is_regular_file(iso, bakeError))
            setDefault("PS2X_NATIVE_TEX_BAKE", pathUtf8(iso)); // UTF-8: gs_tex_disc.h
        else if (!disc.empty() && fs::is_directory(disc, bakeError))
            setDefault("PS2X_NATIVE_TEX_BAKE", pathUtf8(disc));
    }
    if (prebake)
    {
        // The disc's textures at the scale the game will play at (toa.ini Scale, auto from the monitor as above), into the
        // cache folder the game reads; the launcher runs this and shows its progress lines.
        const char *cache = environment("PS2X_NATIVE_TEX_CACHE");
        if (!cache || !*cache || std::string(cache) == "0")
        {
            std::cout << "prebake end result=error why=cache-off" << std::endl;
            std::cerr << "error: the texture cache is off (toa.ini [Display] NativeTexCache=0 or PS2X_NATIVE_TEX_CACHE=0)\n";
            return 1;
        }
        if (iso.empty() || !fs::is_regular_file(iso, error))
        {
            std::cout << "prebake end result=error why=no-disc" << std::endl;
            std::cerr << "error: the disc image " << (iso.empty() ? std::string("(none)") : pathUtf8(iso)) << " is not there; pass --iso <image.iso>\n";
            return 1;
        }
        toa::render::PrebakeOptions options;
        options.background = prebakeBackground;
        options.iso = pathUtf8(iso);
        options.cache = cache;
        if (const char *weights = environment("PS2X_NATIVE_ESRGAN_WEIGHTS"))
            options.weights = weights;
        const char *scale = environment("PS2X_GS_SCALE");
        options.scale = static_cast<uint32_t>(scale && *scale ? std::strtoul(scale, nullptr, 10) : 1u);
        if (const char *cap = environment("PS2X_NATIVE_TEX_CACHE_MB"); cap && *cap)
        {
            char *end = nullptr;
            const unsigned long long mb = std::strtoull(cap, &end, 10);
            if (end && *end == '\0' && mb >= 1u && mb <= 65536u)
                options.capBytes = mb << 20u;
        }
        return toa::render::prebakeTextures(options);
    }
    // A running game ends a bake (gs_tex_prebake.h): the lock is held for the whole run where the cache folder is.
    // The folder is the one a bake would use: PS2X_NATIVE_TEX_CACHE when set (set above for esrgan), else <data>/texcache.
    static std::optional<toa::render::TexCacheGameLock> texCacheGameLock;
    const char *lockEnv = std::getenv("PS2X_NATIVE_TEX_CACHE");
    const fs::path lockFolder = lockEnv && *lockEnv ? fs::path(lockEnv) : texCache;
    if (!texCacheOff && lockFolder != "0" && fs::is_directory(lockFolder, error))
        texCacheGameLock.emplace(lockFolder.string());
#else
    if (prebake)
    {
        std::cerr << "error: --prebake-textures needs the native renderer\n";
        return 2;
    }
#endif
    if (disc.empty() || !fs::exists(disc / kBootElf, error))
    {
        std::cerr << "error: " << kBootElf << " not found" << (disc.empty() ? "" : " in " + pathUtf8(disc))
                  << ". Run: python tools\\disc.py extract <image.iso> disc  (or pass --disc <folder>)\n";
#if defined(_WIN32)
        // Started from Explorer there is no console: say it in a window too, unless a folder was given on purpose
        // (--disc, TOA_DISC), where the line above is read.
        if (!discGiven)
        {
            MessageBoxW(nullptr, L"The game's files are missing: run toa_launcher.exe once and choose your disc image.",
                        L"Tales of the Abyss", MB_OK | MB_ICONERROR);
        }
#endif
        return 2;
    }
    if (iso.empty() || !fs::exists(iso, error))
    {
        std::cerr << "error: disc image not found" << (iso.empty() ? "" : ": " + pathUtf8(iso))
                  << ". Pass --iso <image.iso> (your own USA disc, SLUS-21386).\n";
        return 2;
    }

    // The game's padman reads both pad ports in one SIO2 transfer. With the runtime's default, one unanswered command
    // (the empty second port) marks the whole transfer as unanswered and the pad in port 1 is never found
    // (finding 005). Report a device as connected when any command was answered.
    if (!environment("PS2X_SIO2_RECV1"))
    {
        setEnvironment("PS2X_SIO2_RECV1", "2");
    }

    PS2Runtime::IoPaths paths;
    paths.elfPath = fs::absolute(disc / kBootElf, error);
    paths.elfDirectory = fs::absolute(disc, error);
    paths.hostRoot = paths.elfDirectory;
    paths.cdRoot = paths.elfDirectory;
    paths.mcRoot = exeDir / "memcards" / "mc0";
    // Test only (PS2X_MEMCARD_DIR=<folder>): the memory card folder instead of <exe>/memcards - the card file
    // <folder>/Mcd001.ps2 and, beside the folder, savedata/SLUS-21386. A test packet loads from its own copy and never
    // opens the player's card.
    if (const char *cardDir = environment("PS2X_MEMCARD_DIR"); cardDir && *cardDir)
    {
        paths.mcRoot = fs::absolute(fs::path(cardDir), error) / "mc0";
        std::fprintf(stderr, "[memcard] PS2X_MEMCARD_DIR: card folder %s (test only)\n", paths.mcRoot.parent_path().string().c_str());
    }
    paths.cdImage = fs::absolute(iso, error);
    // No folder is made here: the SIO2 card (memcards\Mcd001.ps2) and toasave make their own when they write.

    try
    {
        std::future<DiscIcons> discIcons = std::async(readDiscIcons, paths.cdImage); // set after initialize
        PS2Runtime runtime;
#if defined(PS2X_ENABLE_DEBUG_UI)
        static PS2DebugPanel debugPanel; // F1
        debugPanel.setVisible(environment("TOA_DEBUG_UI") && *environment("TOA_DEBUG_UI") == '1');
        runtime.setDebugUiCallbacks(
            [](PS2Runtime &, void *userData) { static_cast<PS2DebugPanel *>(userData)->initialize(); },
            [](PS2Runtime &rt, void *userData)
            {
                auto *panel = static_cast<PS2DebugPanel *>(userData);
                panel->draw(rt);
                GSPcsx2Backend::SetHostUiVisible(panel->isVisible());
            },
            [](PS2Runtime &, void *userData) { static_cast<PS2DebugPanel *>(userData)->shutdown(); },
            &debugPanel);
#if defined(TOA_HOST_UI)
        toaHostUiInstall(); // ImGui on the SDL3 window when the native renderer presents there (n3 S5b)
#endif
#endif
        // Before initialize: its IOP reset reads the card paths, and the runtime's default is the cwd (mac-mcdirs).
        // loadELF resets them to the ELF folder; set again below.
        PS2Runtime::setIoPaths(paths);
        if (!runtime.initialize("Tales of the Abyss"))
        {
            std::cerr << "error: runtime initialization failed\n";
            return 1;
        }
        setWindowIcon(discIcons.get()); // the window is open now
        if (!runtime.loadELF(paths.elfPath.string()))
        {
            std::cerr << "error: could not load " << paths.elfPath.string() << "\n";
            return 1;
        }
        PS2Runtime::setIoPaths(paths);
        const char *missing = environment("TOA_MISSING_FUNCTION");
        runtime.setMissingFunctionPolicy(missing && std::string(missing) == "continue"
                                             ? PS2Runtime::MissingFunctionPolicy::ContinueToTarget
                                             : PS2Runtime::MissingFunctionPolicy::Stop);
        toa::installOverlays();
        toa::fmv::install(); // the movies through src/fmv; TOA_FMV=ipu: CRI's player (finding 010)
        toa::cri_audio::install(); // TOA_CRI_AUDIO: CRI's music and voices (finding 013)
        toa::installHle(runtime);
        toa::ee_native::install(runtime); // TOA_EE_NATIVE: native LZSS, memcpy, memset (finding 019)
        toa::se_bank_guard::install(runtime); // sound banks in the decompression buffer (finding 020)
        toa::save_thumb::install(runtime);    // the picture of a save, taken when the game opens its menu (sf-thumb)
        toa::se_bank_ready::install(runtime); // the world map's sound bank wait (finding 022)
        toa::fast_load::install(runtime); // field map changes without the drive's pace (finding 009)
        toa::skip_intro::install(runtime, paths.mcRoot.parent_path() / "Mcd001.ps2"); // SkipIntro=1
        if (const char *f60 = std::getenv("PS2X_FIELD_60"); f60 && (std::string_view(f60) == "1" || std::string_view(f60) == "2"))
        {
            // l26: the guard's learning file in the data folder; PS2X_FIELD_60_LEARN_FILE (a test packet) wins.
            const char *lf = std::getenv("PS2X_FIELD_60_LEARN_FILE");
            toa::field60::setLearnFile(lf && *lf ? fs::path(lf) : dataDir / "field60-learn.txt");
        }
        toa::field60::install(runtime); // PS2X_FIELD_60: field scenes at 60 game ticks (field60-1208)
        // Cheats (cheats-1211): toa.ini [Cheats] (the launcher's Cheats page) or PS2X_PNACH; nothing when neither is set.
        const auto cheatsSection = settings.find("Cheats");
        toa::cheats::install(runtime, cheatsSection == settings.end() ? nullptr : &cheatsSection->second, dataDir);
#ifdef TOA_VU1_PROGRAMS
        registerGeneratedVu1Programs(); // PS2X_VU1_RECOMP=0 runs them in the interpreter instead
#endif
        std::cout << "disc image " << pathUtf8(paths.cdImage) << "\nstarting guest at 0x" << std::hex
                  << runtime.cpu().pc << std::dec << std::endl;
        toa::StatusReporter status(runtime); // TOA_STATUS=<seconds>
        runtime.run();
        std::cout << "runtime exited" << std::endl;
    }
    catch (const std::exception &e)
    {
        std::cerr << "fatal: " << e.what() << std::endl;
        return 1;
    }
    return 0;
}
