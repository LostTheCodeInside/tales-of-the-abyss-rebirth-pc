// First start without the launcher (handheld-setup-1209): Proton has no WebView2 and SteamOS usually no WebKitGTK, so
// toa_launcher cannot run there. When toa finds no disc folder (and none was given with --disc / TOA_DISC), it sets itself
// up the way the launcher's Play page does: the disc image is checked (serial SLUS-21386), the 11 files the game boots
// from are extracted into <game folder>/disc (launcher/disc.cpp, all or nothing), and toa.ini [Game] Iso names the image.
#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace toa::setup
{
    namespace fs = std::filesystem;

    struct Found
    {
        fs::path iso;      // the image to use; empty when none fits
        std::string why;   // what was looked at and why it did not fit (empty when iso is set)
        bool ambiguous = false;
    };

    // The disc image for the first start, in this order:
    //   given (--iso, TOA_ISO or toa.ini [Game] Iso; givenSource names which) - used as it is, no fallback;
    //   "Tales of the Abyss (USA).iso" in the game folder, then in the folder above it (where toa.exe looks by default);
    //   the one *.iso in the game folder whose serial is SLUS-21386 (two or more of them: none is picked).
    Found findImage(const fs::path &gameDir, const fs::path &given, const std::string &givenSource);

    // toa.ini with [Game] Iso=<iso>: the file is created, or only that line is changed / added (every other line kept
    // byte for byte, CRLF kept); written to a temporary file and renamed over the old one.
    bool writeIsoSetting(const fs::path &ini, const fs::path &iso, std::string &error);

    // The folder of the running program (GetModuleFileNameW / /proc/self/exe) when it is argvDir, the folder main() took
    // from argv[0]; else empty, and no setup runs. A start through PATH or a link, or a folder name outside the ANSI code
    // page in argv, would otherwise set up some other folder.
    fs::path gameFolder(const fs::path &argvDir);

    struct Result
    {
        bool ok = false;
        fs::path disc; // <game folder>/disc
        fs::path iso;
    };

    // The whole first start: find the image (Windows: ask with the open-file dialog when none fits; elsewhere: a message
    // that says where to put it), extract the files, write toa.ini. Every failure has been shown to the player (message
    // box and stderr) when ok is false. interactive=false: no dialog or message box (tests).
    Result run(const fs::path &gameDir, const fs::path &given, const std::string &givenSource, bool interactive);
}
