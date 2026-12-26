// Every texture on the game disc, decoded as the game's GS would decode it: RenderWare PS2 texture natives (their GIF
// uploads replayed into GSMemory, then the raster's TEX0 decoded) and TIM2 pictures (their data uploaded in its own
// format, the CLUT as CT32 / CT16 8x2 or 16x16), found inside the files of the disc's CVM archives - plain, packed with
// the game's LZSS (one blob or a chain of blobs at 2048-byte steps), or inside AFS archives.
//
// The source is the disc image (the CVMs are files in its ISO9660 root) or a folder holding the CVM files. Each CVM is
// an ISO9660 image at +0x1800; its files are read one at a time (seek + read), so memory stays bounded by the largest
// file and what unpacks from it. The disc's data is untrusted input: every read is bounds-checked, a file whose data
// does not parse is skipped and counted.

#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace toa::render
{
    struct DiscTexture
    {
        std::string cvm;  // the archive, as named in the call (e.g. "TO7SE.CVM")
        // The file inside the CVM, then per level ">lz" (it unpacked), ">c<k>" (blob k of a packed chain), ">k" (AFS
        // entry k): e.g. "CHT_000.SKT>lz".
        std::string path;
        std::string kind; // "rw", "tim2", or "tim2alt" (a T8 TIM2 picture with the other CLUT order, linear <-> CSM1)
        // RW: the texture's name (its Latin-1 bytes as UTF-8, tabs as spaces, "-" when empty); TIM2: the picture's index.
        std::string name;
        uint32_t width = 0, height = 0; // the raster / picture
        uint32_t tw = 0, th = 0;        // TEX0 TW/TH: the texels are (1 << tw) x (1 << th)
        uint32_t psm = 0;
        // decodeTexture's output, rows top down, R | G << 8 | B << 16 | A << 24 (alpha as the GS keeps it, 0x80 = 1.0;
        // TEXA TA0 0, TA1 0x80, AEM 0).
        std::vector<uint32_t> texels;
    };

    struct DiscTexStats
    {
        uint64_t files = 0;          // files read (not the kinds left out: ADX SFD SQ HD BD OVL TXT CNF ON)
        uint64_t unpacked = 0;       // LZSS blobs unpacked
        uint64_t unpackFail = 0;     // LZSS headers whose data did not unpack to the size they give
        uint64_t bytesIn = 0;        // packed bytes of the unpacked blobs
        uint64_t bytesOut = 0;       // their unpacked bytes
        uint64_t rw = 0;             // RW textures decoded
        uint64_t rwFail = 0;         // RW texture natives left out (no raster, a format, size or CLUT place not decoded)
        uint64_t tim2 = 0;           // TIM2 pictures decoded (the tim2alt ones not counted)
        uint64_t tim2Fail = 0;       // TIM2 files with a picture format not decoded (the whole file is left out)
        uint64_t corrupt = 0;        // directories or files reaching past their CVM, directory loops, files over the size cap
        uint64_t imageContinued = 0; // GIF IMAGE packets that went on with the transfer of the IMAGE before them
    };

    // Calls each() for every texture of the CVMs `cvms` (e.g. {"TO7SE.CVM", "TO7NPC.CVM"}), in that order, file by file
    // in the order of their directory tree; "TO7MAP.CVM/TITLE.PKB" is that file alone. `source`: a disc image, or a folder holding the CVM files, as UTF-8 text on
    // every platform (on Windows also a path outside the ANSI code page; error texts are UTF-8 too). each() returns
    // false to stop early (the call then returns true). Returns false with `error` set on an I/O failure (a source or
    // CVM that cannot be opened or read, no ISO9660 image where one belongs, out of memory); never throws.
    bool forEachDiscTexture(const std::string &source, const std::vector<std::string> &cvms,
                            const std::function<bool(DiscTexture &&)> &each, std::string &error,
                            DiscTexStats *stats = nullptr);
}
