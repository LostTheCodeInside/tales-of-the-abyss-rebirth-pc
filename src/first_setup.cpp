// First start without the launcher (handheld-setup-1209); see first_setup.h.
#include "first_setup.h"

#include "../launcher/disc.h"
#include "../launcher/util.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <iostream>
#include <optional>
#include <system_error>

#if defined(_WIN32)
#include <windows.h>
#include <commdlg.h>
#include <objbase.h>
#else
#if defined(TOA_SETUP_SDL_BOX)
#include <SDL3/SDL.h>
#endif
#include <cstdlib>
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;
#endif

namespace toa::setup
{
    namespace
    {
        constexpr const char *kDiscImage = "Tales of the Abyss (USA).iso"; // the default name toa.exe and the launcher use
        constexpr size_t kMaxScan = 256u;                                    // folder entries looked at for *.iso
        constexpr const char *kTitle = "Tales of the Abyss";

        std::string lower(std::string text)
        {
            std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return text;
        }

        // Why an image does not fit, or empty when it does.
        std::string imageProblem(const fs::path &image)
        {
            const DiscInfo info = inspectDisc(image);
            if (!info.exists)
                return utf8(image) + " is not there";
            if (info.serial.empty())
            {
                std::string detail = info.error;
                while (!detail.empty() && (detail.back() == '.' || detail.back() == ' '))
                    detail.pop_back();
                return utf8(image) + " is not a PS2 disc image it can read" + (detail.empty() ? "" : " (" + detail + ")");
            }
            if (info.serial != kSerial)
                return utf8(image) + " is " + info.serial + ", not the USA disc (" + kSerial + ")";
            return {};
        }

#if !defined(_WIN32)
        // kdialog reads its text as Qt rich text when it looks like markup ("--iso <file>" would lose "<file>"): given as
        // escaped rich text on purpose, so every character shows as it is.
        std::string kdialogText(const std::string &text)
        {
            std::string out = "<qt>";
            for (const char c : text)
            {
                switch (c)
                {
                case '<': out += "&lt;"; break;
                case '>': out += "&gt;"; break;
                case '&': out += "&amp;"; break;
                case '"': out += "&quot;"; break;
                case '\n': out += "<br>"; break;
                default: out += c;
                }
            }
            return out + "</qt>";
        }

        // A desktop's own dialog tool (zenity with markup off; KDE's kdialog, as on SteamOS), started without a shell.
        bool desktopDialog(const std::string &text)
        {
            if (!std::getenv("DISPLAY") && !std::getenv("WAYLAND_DISPLAY"))
                return false;
            const std::string title = kTitle;
            const std::vector<std::vector<std::string>> tools = {
                {"zenity", "--error", "--no-markup", "--title", title, "--text", text},
                {"kdialog", "--title", title, "--error", kdialogText(text)},
            };
            for (const std::vector<std::string> &tool : tools)
            {
                std::vector<char *> argv;
                for (const std::string &arg : tool)
                    argv.push_back(const_cast<char *>(arg.c_str()));
                argv.push_back(nullptr);
                pid_t pid = 0;
                if (posix_spawnp(&pid, argv[0], nullptr, nullptr, argv.data(), environ) != 0)
                    continue; // not installed
                int status = 0;
                while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
                {
                }
                if (WIFEXITED(status) && WEXITSTATUS(status) != 127)
                    return true; // shown (closed with OK or the window's close)
            }
            return false;
        }
#endif

        void show(const std::string &text, bool interactive)
        {
            std::cerr << "setup: " << text << std::endl;
            if (!interactive)
                return;
#if defined(_WIN32)
            MessageBoxW(nullptr, widen(text).c_str(), widen(kTitle).c_str(), MB_OK | MB_ICONERROR | MB_SETFOREGROUND | MB_TOPMOST);
#else
            // Steam's Game Mode has no terminal: without a window the player would see nothing at all.
#if defined(TOA_SETUP_SDL_BOX)
            if (SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, kTitle, text.c_str(), nullptr))
                return;
#endif
            desktopDialog(text);
#endif
        }

#if defined(_WIN32)
        // The open-file dialog (also under Wine / Proton); empty when the player cancels.
        fs::path askForImage(const fs::path &gameDir)
        {
            std::wstring file(32768, L'\0');
            const std::wstring folder = gameDir.native();
            OPENFILENAMEW dialog{};
            dialog.lStructSize = sizeof(dialog);
            dialog.lpstrFilter = L"Disc images (*.iso)\0*.iso\0All files\0*.*\0";
            dialog.lpstrFile = file.data();
            dialog.nMaxFile = static_cast<DWORD>(file.size());
            dialog.lpstrInitialDir = folder.c_str();
            dialog.lpstrTitle = L"Choose your Tales of the Abyss disc image (USA, SLUS-21386)";
            dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR | OFN_DONTADDTORECENT | OFN_EXPLORER;
            // The Explorer-style dialog hosts shell extensions: it wants COM on this thread (single-threaded apartment).
            const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            const BOOL chosen = GetOpenFileNameW(&dialog);
            if (SUCCEEDED(com))
                CoUninitialize();
            if (!chosen)
                return {};
            return fs::path(file.c_str());
        }
#endif

        void progress(void *, int index, int count, const char *name)
        {
            std::cout << "setup: extracting " << name << " (" << (index + 1) << "/" << count << ")" << std::endl;
        }

        bool validIniPath(const std::string &value)
        {
            if (value.size() < 4u || value.size() > 1024u || value.find_first_of("\r\n") != std::string::npos)
                return false;
#if defined(_WIN32)
            const bool drive = std::isalpha(static_cast<unsigned char>(value[0])) && value[1] == ':' && value[2] == '\\';
            const bool unc = value[0] == '\\' && value[1] == '\\' && value[2] != '\\';
            return drive || unc;
#else
            return value[0] == '/';
#endif
        }

        // What to do about an image that was named (no fallback is taken for it).
        std::string givenHint(const std::string &source, const fs::path &gameDir)
        {
            if (source == "--iso")
                return "Check the file named after --iso.";
            if (source == "TOA_ISO")
                return "Check the TOA_ISO environment variable, or unset it.";
            return "Fix or delete the Iso line under [Game] in " + utf8(gameDir / "toa.ini") + ", then start the game again.";
        }

        std::string trim(const std::string &text)
        {
            const size_t first = text.find_first_not_of(" \t\r");
            const size_t last = text.find_last_not_of(" \t\r");
            return first == std::string::npos ? std::string() : text.substr(first, last - first + 1u);
        }
    }

    fs::path gameFolder(const fs::path &argvDir)
    {
        const fs::path dir = exeDirectory();
        std::error_code ec;
        if (dir.empty() || !fs::equivalent(dir, argvDir, ec) || ec)
            return {};
        return dir;
    }

    Found findImage(const fs::path &gameDir, const fs::path &given, const std::string &givenSource)
    {
        Found found;
        if (!given.empty())
        {
            const std::string problem = imageProblem(given);
            if (problem.empty())
                found.iso = given;
            else
                found.why = "The disc image from " + givenSource + ": " + problem + ".";
            return found;
        }
        for (const fs::path &image : {gameDir / kDiscImage, gameDir.parent_path() / kDiscImage})
        {
            std::error_code ec;
            if (!fs::is_regular_file(image, ec))
                continue;
            const std::string problem = imageProblem(image);
            if (problem.empty())
            {
                found.iso = image;
                return found;
            }
            found.why += problem + ". ";
        }
        std::vector<fs::path> matches;
        std::vector<std::string> others;
        std::error_code ec;
        size_t seen = 0;
        for (fs::directory_iterator it(gameDir, ec), end; !ec && it != end && seen < kMaxScan; it.increment(ec), ++seen)
        {
            std::error_code fileEc;
            if (lower(utf8(it->path().extension())) != ".iso" || !it->is_regular_file(fileEc))
                continue;
            if (it->path().filename() == kDiscImage)
                continue; // already looked at above
            const std::string problem = imageProblem(it->path());
            if (problem.empty())
                matches.push_back(it->path());
            else
                others.push_back(problem);
        }
        std::sort(matches.begin(), matches.end());
        if (matches.size() == 1u)
        {
            found.iso = matches.front();
            found.why.clear();
            return found;
        }
        for (const std::string &other : others)
            found.why += other + ". ";
        if (matches.size() > 1u)
        {
            found.ambiguous = true;
            std::string names;
            for (const fs::path &match : matches)
                names += (names.empty() ? "" : ", ") + utf8(match.filename());
            found.why += "More than one USA disc image in " + utf8(gameDir) + ": " + names + ". Keep one there, or start with --iso <file>.";
        }
        else
        {
            found.why += "No disc image of the USA release (" + std::string(kSerial) + ") in " + utf8(gameDir) + ".";
        }
        return found;
    }

    bool writeIsoSetting(const fs::path &ini, const fs::path &iso, std::string &error)
    {
        const std::string value = utf8(iso);
        if (!validIniPath(value))
        {
            error = "the image path cannot go into toa.ini: " + value;
            return false;
        }
        std::string text;
        std::error_code ec;
        if (fs::exists(ini, ec))
        {
            std::string readError;
            const std::optional<std::string> old = readFile(ini, 1u << 20, readError);
            if (!old)
            {
                error = "toa.ini could not be read: " + readError;
                return false;
            }
            text = *old;
        }
        // A UTF-8 byte order mark (Notepad) is kept in front, out of the way of the [Game] header on the first line.
        std::string bom;
        if (text.compare(0, 3, "\xEF\xBB\xBF") == 0)
        {
            bom = text.substr(0, 3);
            text.erase(0, 3);
        }
        const std::string eol = text.find("\r\n") != std::string::npos ? "\r\n" : "\n";
        const std::string line = "Iso=" + value;
        // Lines with their own endings, so every line not changed is written back as it was.
        std::vector<std::string> lines;
        for (size_t start = 0; start < text.size();)
        {
            const size_t nl = text.find('\n', start);
            const size_t end = nl == std::string::npos ? text.size() : nl + 1u;
            lines.push_back(text.substr(start, end - start));
            start = end;
        }
        std::string section;
        bool replaced = false;
        long lastGameHeader = -1;
        for (size_t i = 0; i < lines.size(); ++i)
        {
            const std::string t = trim(lines[i].back() == '\n' ? lines[i].substr(0, lines[i].size() - 1u) : lines[i]);
            if (t.size() >= 2u && t.front() == '[' && t.back() == ']')
            {
                section = trim(t.substr(1u, t.size() - 2u));
                if (section == "Game")
                    lastGameHeader = static_cast<long>(i);
                continue;
            }
            if (section != "Game" || t.empty() || t[0] == ';' || t[0] == '#')
                continue;
            const size_t equals = t.find('=');
            if (equals != std::string::npos && trim(t.substr(0, equals)) == "Iso")
            {
                const bool hadEnd = lines[i].back() == '\n';
                lines[i] = line + (hadEnd ? eol : "");
                replaced = true;
            }
        }
        if (!replaced && lastGameHeader >= 0)
        {
            std::string &header = lines[static_cast<size_t>(lastGameHeader)];
            if (header.back() != '\n')
                header += eol;
            lines.insert(lines.begin() + lastGameHeader + 1, line + eol);
        }
        else if (!replaced)
        {
            if (!lines.empty() && lines.back().back() != '\n')
                lines.back() += eol;
            if (!lines.empty())
                lines.push_back(eol);
            lines.push_back("[Game]" + eol);
            lines.push_back(line + eol);
        }
        std::string out = bom;
        for (const std::string &l : lines)
            out += l;
        if (out == bom + text)
            return true;
        std::string writeError;
        if (!writeFileAtomic(ini, out, writeError))
        {
            error = "toa.ini could not be written: " + writeError;
            return false;
        }
        return true;
    }

    Result run(const fs::path &gameDir, const fs::path &given, const std::string &givenSource, bool interactive)
    {
        Result result;
        std::cout << "setup: no disc folder: first start, setting up from the disc image (game folder " << utf8(gameDir) << ")" << std::endl;
        Found found = findImage(gameDir, given, givenSource);
#if defined(_WIN32)
        while (found.iso.empty() && interactive)
        {
            const std::string text = found.why + "\n\nChoose your Tales of the Abyss disc image (USA, " + kSerial +
                                     ") now? The game copies 11 small files from it into the disc folder next to toa.exe and "
                                     "remembers the image in toa.ini. Or put the .iso into this folder and start toa.exe again.";
            std::cerr << "setup: " << found.why << std::endl;
            if (MessageBoxW(nullptr, widen(text).c_str(), widen(kTitle).c_str(),
                            MB_OKCANCEL | MB_ICONINFORMATION | MB_SETFOREGROUND | MB_TOPMOST) != IDOK)
                return result;
            const fs::path chosen = askForImage(gameDir);
            if (chosen.empty())
                return result;
            found = findImage(gameDir, chosen, "the file you chose");
        }
#endif
        if (found.iso.empty())
        {
            show(found.why + "\n\n" +
                     (given.empty() ? "Put your Tales of the Abyss disc image (USA, " + std::string(kSerial) + ", .iso) into " +
                                          utf8(gameDir) + " and start the game again, or start it with --iso <file>."
                                    : givenHint(givenSource, gameDir)),
                 interactive);
            return result;
        }
        std::error_code ec;
        const fs::path iso = fs::absolute(found.iso, ec).lexically_normal();
        const fs::path disc = gameDir / "disc";
        std::cout << "setup: disc image " << utf8(iso) << std::endl;
        // toa.ini first: once disc/ exists this never runs again, and without [Game] Iso the next start would not find an
        // image that is not where toa.exe looks by default. Put back as it was if the files cannot be extracted.
        const fs::path ini = gameDir / "toa.ini";
        const bool hadIni = fs::exists(ini, ec);
        std::string oldIni, iniError;
        if (hadIni)
        {
            const std::optional<std::string> old = readFile(ini, 1u << 20, iniError);
            if (!old)
            {
                show("toa.ini could not be read: " + iniError, interactive);
                return result;
            }
            oldIni = *old;
        }
        if (!writeIsoSetting(ini, iso, iniError))
        {
            show("The game cannot set itself up in " + utf8(gameDir) + ": " + iniError, interactive);
            return result;
        }
        const bool hadDisc = fs::exists(disc, ec);
        const ExtractResult extracted = extractDiscFiles(iso, disc, kRetailFiles, sizeof(kRetailFiles) / sizeof(kRetailFiles[0]), progress, nullptr);
        if (!extracted.ok)
        {
            if (!hadDisc && fs::is_directory(disc, ec) && fs::is_empty(disc, ec))
                fs::remove(disc, ec); // nothing half-made is left behind
            std::string restoreError;
            if (hadIni ? !writeFileAtomic(ini, oldIni, restoreError) : !fs::remove(ini, ec))
                std::cerr << "setup: warning: toa.ini could not be put back as it was" << std::endl;
            show("The game's files could not be set up from " + utf8(iso) + ": " + extracted.error, interactive);
            return result;
        }
        std::cout << "setup: done: " << utf8(disc) << ", toa.ini [Game] Iso = " << utf8(iso) << std::endl;
        result.ok = true;
        result.disc = disc;
        result.iso = iso;
        return result;
    }
}
