// The mwPly* functions of the SFD overlay (CRI MWSFD 3.50, overlay id 4) that the game's movie module
// (0x002AD3D0-0x002AE1A0) calls, served by the native player when TOA_FMV=native (docs/findings/010-fmv-native.md).
//
// mwPlyCreateSofdec then hands out a handle of its own (kHandleTag, never a guest address) instead of creating CRI's,
// so the work area the game allocated for CRI holds the frame buffer, and every later call with that handle goes to
// the native player. A wrapper can hand a call to the original function only as its last act (the EE scheduler may
// unwind a guest function midway and resume it later through the function table), so native or CRI is decided in
// Create, before the file is known: a movie that fails later reports status 4 and the game ends it, as on a Sofdec
// error. Calls with CRI's handles, and every call with TOA_FMV=ipu, run the original code.
#include "fmv.h"

#include "audio_out.h"
#include "bars.h"
#include "disc.h"
#include "player.h"

#include "ps2_runtime.h"
#include "runtime/ps2_movie_view.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

extern const uint32_t g_ps2RecompiledFunctionTableBase_sfd;
extern const uint32_t g_ps2RecompiledFunctionTableEnd_sfd;
extern PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable_sfd[];

namespace toa::fmv
{
    namespace
    {
        using Function = PS2Runtime::RecompiledFunction;

        // The entries the movie module calls (finding 010, "How a movie plays now"). mwPlyCalcWorkCprmSfd (0x0065A158)
        // always runs the original code: the game allocates the work area that size. mwPlyInitSfdFx and
        // mwPlyFinishSfdFx run CRI's code only with TOA_FMV=ipu: with the native player CRI's library is never started,
        // so its server procs (MWSFSVR_VsyncThrdProc, MainThrdProc, IdleThrdProc) never run and the IPU is not set up.
        enum Entry
        {
            kCreate,
            kStart,
            kSetFrameSync,
            kGetFrame,
            kReleaseFrame,
            kGetStatus,
            kTotalFrames,
            kDestroy,
            kFinish,
            kInit,
            kEntryCount
        };
        constexpr uint32_t kEntryAddress[kEntryCount] = {
            TOA_A(0x0065B0B0u), // mwPlyCreateSofdec(cprm)
            TOA_A(0x0065DE50u), // mwPlyStartFname(ply, fname)
            TOA_A(0x0065BE50u), // mwPlySetFrmSync(ply, mode)
            TOA_A(0x0065C008u), // mwPlyGetCurFrm(ply, frm)
            TOA_A(0x0065C928u), // mwPlyRelCurFrm(ply)
            TOA_A(0x0065F318u), // mwPlyGetStat(ply)
            TOA_A(0x0065CB80u), // the movie's frame count ("total frame %d"; fades relative to the end)
            TOA_A(0x0065B630u), // mwPlyDestroy(ply)
            TOA_A(0x0065D5F8u), // mwPlyFinishSfdFx()
            TOA_A(0x0065D240u), // mwPlyInitSfdFx(iprm)
        };
        // mwPlyInitSfdFx's count (+1 per Init, -1 per Finish; 0: CRI's library is not started), in the SFD overlay's
        // data. Read rather than tracked, so a save state from the other mode finishes CRI's library correctly.
        constexpr uint32_t kSofdecInitCount = TOA_A(0x006875B0u);
        constexpr uint32_t kUploadFrame = TOA_A(0x002ADBC0u); // the movie module's frame upload(buffer, width, height)
        constexpr uint32_t kFrameRecordBytes = 0x90u;
        constexpr uint32_t kHandleTag = 0x7FF00000u; // above RAM: never one of CRI's handles
        constexpr uint32_t kHandleMask = 0xFFF00000u;
        constexpr const char *kMovieArchive = "TO7MOV.CVM"; // the game's "mov/" folder

        Function g_original[kEntryCount] = {};
        Function g_originalUpload = nullptr;
        bool g_native = false;

        struct Movie
        {
            uint32_t frameBuffer = 0; // in the work area the game allocated for CRI
            uint32_t width = 0;
            uint32_t height = 0;
            std::string file;
            std::string error;
            std::unique_ptr<Player> player;
            Player::Status reported = Player::Status::Preparing;
            uint32_t frames = 0; // handed to the game
            ps2_movie_view::Rows picture{0, ps2_movie_view::kFrameRows}; // the rows that are not black bars
            // A file whose bars are looked at first (bars.h): the player starts once they are known.
            DiscFile disc;
            std::string name;
            std::unique_ptr<BarScan> scan;
            std::chrono::steady_clock::time_point scanStart;
        };

        // The rows of the 512x448 frames that hold the picture; the rest is black in every frame. Measured over the
        // USA and Japanese discs' files. A file of another size (an undub, a translation) is cut to them only when a look
        // through it finds its bars black too (bars.h): subtitles in the bars stay. AS_009, the ending, is not here: the
        // game draws the staff roll over it.
        struct PictureRows
        {
            const char *name;
            uint64_t usa, japan; // file size in bytes
            uint16_t first, last;
        };
        constexpr PictureRows kPictureRows[] = {
            {"AS_001.SFD", 91332608u, 91256832u, 55, 393}, {"AS_002.SFD", 37468160u, 37470208u, 55, 391},
            {"AS_003.SFD", 20928512u, 20930560u, 55, 393}, {"AS_004.SFD", 22964224u, 22972416u, 55, 393},
            {"AS_005.SFD", 49664000u, 49664000u, 55, 393}, {"AS_006.SFD", 83867648u, 83871744u, 49, 398},
            {"AS_007.SFD", 47884288u, 47888384u, 53, 391}, {"AS_008.SFD", 83339264u, 83347456u, 55, 391},
            {"S_101.SFD", 12863488u, 12863488u, 45, 418},  {"S_102.SFD", 9328640u, 9328640u, 45, 418},
            {"S_103.SFD", 16988160u, 16988160u, 45, 418},  {"S_104.SFD", 6119424u, 6119424u, 45, 418},
            {"S_105.SFD", 11163648u, 11163648u, 45, 418},  {"S_106.SFD", 10573824u, 10573824u, 45, 418},
            {"S_107.SFD", 11001856u, 11001856u, 45, 418},  {"S_108.SFD", 7718912u, 7718912u, 45, 418},
            {"S_109.SFD", 4083712u, 4083712u, 45, 418},    {"OP.SFD", 108126208u, 108126208u, 48, 399},
        };

        const PictureRows *pictureRows(const std::string &name)
        {
            for (const PictureRows &p : kPictureRows)
                if (name == p.name)
                    return &p;
            return nullptr;
        }

        // The look through a movie's file takes 0.1 to 1 s (a black screen before the movie); past this the movie plays
        // whole. The rows are settled before its first frame, so the picture never changes its shape on screen.
        constexpr auto kScanLimit = std::chrono::milliseconds(4000);

        // TOA_MOVIE_VIEW=0 (tests): the movies as the game's own picture, bars and the aspect setting included.
        bool movieView()
        {
            static const bool on = []
            {
                const char *v = std::getenv("TOA_MOVIE_VIEW");
                return !v || *v != '0';
            }();
            return on;
        }

        std::mutex g_mutex; // the wrappers run on guest threads
        std::map<uint32_t, Movie> g_movies;
        std::map<std::pair<std::string, uint64_t>, ps2_movie_view::Rows> g_scanned; // this session's, by name and size
        uint32_t g_serial = 0;

        // TOA_FMV_DUMP=<folder> (TOA_FMV_DUMP_EVERY=<n>, default 30): every n-th frame the movie module uploads, in
        // either mode, as <folder>/<movie>-<native|ipu>-<upload>.ppm.
        std::filesystem::path g_dumpDir;
        uint32_t g_dumpEvery = 30u;
        std::string g_currentMovie = "movie";
        bool g_currentNative = false;
        uint32_t g_uploads = 0;
        bool g_countUploads = false; // the upload wrapper is installed (TOA_FMV_DUMP or TOA_FMV_TEST)

        // TOA_FMV_TEST=<NAME> (a test aid): every movie the game starts plays mov/<NAME>.sfd instead, so the boot's
        // opening can stand in for any of the 30. CRI's player gets the name written over the caller's string when it
        // fits there.
        std::string g_testMovie;

        // CRI's movies in the log: when each started, for its stop line, and the gaps over 50 ms between the movie
        // module's polls (mwPlyGetCurFrm, mwPlyGetStat), the native player's "game loop" figure, so both modes compare.
        std::string g_criFile;
        std::chrono::steady_clock::time_point g_criStart;
        std::chrono::steady_clock::time_point g_criLastPoll;
        bool g_criPolled = false;
        uint32_t g_criStalls = 0;
        double g_criLongestStall = 0.0;

        void criPoll()
        {
            const auto now = std::chrono::steady_clock::now();
            std::lock_guard<std::mutex> lock(g_mutex);
            if (g_criFile.empty())
                return;
            const double gap = std::chrono::duration<double>(now - g_criLastPoll).count();
            if (g_criPolled && gap > 0.05)
            {
                ++g_criStalls;
                g_criLongestStall = std::max(g_criLongestStall, gap);
            }
            g_criPolled = true;
            g_criLastPoll = now;
        }

        void returnToCaller(R5900Context *ctx, uint32_t value)
        {
            setReturnU32(ctx, value);
            ctx->pc = getRegU32(ctx, 31);
        }

        bool isNative(uint32_t handle) { return (handle & kHandleMask) == kHandleTag; }

        // `size` bytes of main RAM at `address`, or null.
        uint8_t *guestRange(uint8_t *rdram, uint32_t address, uint64_t size)
        {
            if (size == 0u || size > PS2_RAM_SIZE)
                return nullptr;
            uint8_t *first = getMemPtr(rdram, address);
            uint8_t *last = getMemPtr(rdram, address + static_cast<uint32_t>(size - 1u));
            if (!first || !last || last - first != static_cast<std::ptrdiff_t>(size - 1u) || first < rdram ||
                last >= rdram + PS2_RAM_SIZE)
                return nullptr;
            return first;
        }

        void put32(uint8_t *p, uint32_t value) { std::memcpy(p, &value, 4u); } // the guest is little-endian too

        // CRI's library is started (mwPlyInitSfdFx ran more often than mwPlyFinishSfdFx).
        bool criStarted(uint8_t *rdram)
        {
            int32_t count = 0;
            if (const uint8_t *p = guestRange(rdram, kSofdecInitCount, 4u))
                std::memcpy(&count, p, 4u);
            return count > 0;
        }

        std::string readString(uint8_t *rdram, uint32_t address, size_t max)
        {
            std::string text;
            for (size_t i = 0; i < max; ++i)
            {
                const uint8_t *p = getMemPtr(rdram, address + static_cast<uint32_t>(i));
                if (!p || *p == 0u)
                    break;
                text += static_cast<char>(*p);
            }
            return text;
        }

        // Where the folder part of a file name ends: after its last '/', '\\' or ':' (CRI's device syntax: the game
        // names its movies "mov:AS_001.sfd"); 0 without one.
        size_t nameStart(const std::string &file)
        {
            const size_t separator = file.find_last_of("/\\:");
            return separator == std::string::npos ? 0u : separator + 1u;
        }

        // "mov:AS_001.sfd" (or "mov/AS_001.sfd") -> "AS_001.SFD" in TO7MOV.CVM; empty for a file elsewhere.
        std::string archiveName(std::string file)
        {
            file = file.substr(0, file.find(';'));
            const size_t start = nameStart(file);
            if (start == 0u || start >= file.size())
                return {};
            std::string folder = file.substr(0, start - 1u);
            folder = folder.substr(nameStart(folder));
            std::string name = file.substr(start);
            for (char &c : folder)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            for (char &c : name)
                c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            return folder == "mov" ? name : std::string();
        }

        std::string baseName(const std::string &file)
        {
            const std::string name = file.substr(nameStart(file));
            return name.substr(0, name.find_first_of(".;"));
        }

        void destroyPlayer(std::unique_ptr<Player> player)
        {
            if (!player)
                return;
            audio::detach(*player);
            player.reset(); // joins its threads
        }

        void create(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_native)
            {
                // cprm (finding 010): +0x08 width, +0x0C height, +0x18 the work area the game allocated, +0x1C its size.
                uint32_t cprm[8] = {};
                if (const uint8_t *p = guestRange(rdram, getRegU32(ctx, 4), sizeof(cprm)))
                    std::memcpy(cprm, p, sizeof(cprm));
                const uint32_t width = cprm[2], height = cprm[3], work = cprm[6], workSize = cprm[7];
                const uint32_t buffer = (work + 63u) & ~63u;
                const uint64_t bytes = uint64_t(width) * height * 4u;
                if (width != 0u && width % 16u == 0u && width <= 1024u && height != 0u && height <= 1024u &&
                    buffer >= work && uint64_t(buffer - work) + bytes <= workSize && guestRange(rdram, buffer, bytes))
                {
                    std::vector<std::unique_ptr<Player>> stale;
                    uint32_t handle = 0;
                    {
                        std::lock_guard<std::mutex> lock(g_mutex);
                        // One movie at a time: one still here was left behind (a loaded save state).
                        for (auto &[old, movie] : g_movies)
                            stale.push_back(std::move(movie.player));
                        g_movies.clear();
                        ps2_movie_view::clear();
                        g_serial = (g_serial + 1u) & 0xFFFFu;
                        handle = kHandleTag | g_serial << 4u;
                        Movie &movie = g_movies[handle];
                        movie.frameBuffer = buffer;
                        movie.width = width;
                        movie.height = height;
                    }
                    for (auto &player : stale)
                        destroyPlayer(std::move(player));
                    returnToCaller(ctx, handle);
                    return;
                }
                const bool cri = criStarted(rdram); // only from a save state of TOA_FMV=ipu
                std::cerr << "[fmv] movie work area 0x" << std::hex << work << " (0x" << workSize << " bytes) holds no "
                          << std::dec << width << "x" << height << " frame: "
                          << (cri ? "CRI's player plays this movie" : "the movie is skipped (TOA_FMV=ipu plays it)")
                          << std::endl;
                if (!cri)
                {
                    // A handle without a player: its status is 4 (error), and the movie module ends the movie.
                    std::lock_guard<std::mutex> lock(g_mutex);
                    g_serial = (g_serial + 1u) & 0xFFFFu;
                    const uint32_t handle = kHandleTag | g_serial << 4u;
                    g_movies[handle].error = "the work area holds no frame";
                    returnToCaller(ctx, handle);
                    return;
                }
            }
            g_original[kCreate](rdram, ctx, runtime);
        }

        void init(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (!g_native)
            {
                g_original[kInit](rdram, ctx, runtime);
                return;
            }
            static std::atomic<bool> logged{false};
            if (!logged.exchange(true))
            {
                std::cout << "[fmv] CRI's Sofdec library is not started: no server procs, no IPU set-up" << std::endl;
            }
            returnToCaller(ctx, 0u);
        }

        void openPlayer(Movie &movie, const std::filesystem::path &image)
        {
            const bool sound = audio::available();
            Player::Config config;
            config.image = image;
            config.file = movie.disc;
            config.name = movie.name;
            config.frameCapacity = size_t(movie.width) * movie.height * 4u;
            config.audioRate = sound ? audio::kRate : 0u;
            config.audioLatency = audio::kLatency;
            try // nothing may throw into the recompiled caller
            {
                movie.player = std::make_unique<Player>(std::move(config));
            }
            catch (const std::exception &e)
            {
                movie.error = e.what();
                std::cerr << "[fmv] " << movie.file << ": " << movie.error << std::endl;
                return;
            }
            // Without the stream (another movie still holds it) the player's clock gives up on the sound
            // after 0.5 s and runs on its own.
            const bool attached = audio::available() && audio::attach(*movie.player);
            std::cout << "[fmv] " << movie.file << ": native player (" << movie.name << ", " << movie.disc.size << " bytes, sound "
                      << (attached ? "on" : "off") << ")" << std::endl;
        }

        void logRows(const Movie &movie, const std::string &why)
        {
            std::cout << "[fmv] " << movie.name << ": ";
            if (movie.picture.count < ps2_movie_view::kFrameRows)
                std::cout << "picture rows " << movie.picture.top << ".." << movie.picture.top + movie.picture.count - 1u << " of "
                          << ps2_movie_view::kFrameRows;
            else
                std::cout << "shown whole";
            std::cout << " (" << why << ")" << std::endl;
        }

        // The rows of the frame to show. True: the file is being looked through first (finishScan).
        bool findRows(Movie &movie, const std::filesystem::path &image)
        {
            const PictureRows *const table = pictureRows(movie.name);
            if (!movieView() || movie.width != 512u || movie.height != ps2_movie_view::kFrameRows || !table)
            {
                logRows(movie, !movieView() ? "TOA_MOVIE_VIEW=0" : "no black bars to cut known for this movie");
                return false;
            }
            const uint64_t size = movie.disc.size;
            if (size == table->usa || size == table->japan)
            {
                movie.picture = {table->first, table->last - table->first + 1u};
                logRows(movie, "the disc's own file");
                return false;
            }
            if (const auto known = g_scanned.find({movie.name, size}); known != g_scanned.end())
            {
                movie.picture = known->second;
                logRows(movie, "another file than the original disc's, looked through before");
                return false;
            }
            try
            {
                movie.scan = std::make_unique<BarScan>(image, movie.disc, movie.width, movie.height, table->first, table->last);
                movie.scanStart = std::chrono::steady_clock::now();
                return true;
            }
            catch (const std::exception &e)
            {
                logRows(movie, std::string("another file than the original disc's, not looked through: ") + e.what());
                return false;
            }
        }

        // Every call of the game for the movie: starts the player once the look through its file is over.
        void finishScan(Movie &movie)
        {
            if (!movie.scan)
                return;
            const bool done = movie.scan->done();
            if (!done && std::chrono::steady_clock::now() - movie.scanStart < kScanLimit)
                return;
            std::string why = "another file than the original disc's, ";
            if (done)
            {
                const BarScan::Result &r = movie.scan->result();
                if (r.black)
                    movie.picture = {r.first, r.last - r.first + 1u};
                g_scanned[{movie.name, movie.disc.size}] = movie.picture;
                why += (r.black ? std::string("its bars are black") : r.why) + ": " + std::to_string(r.pictures) + " key pictures in " +
                       std::to_string(r.ms) + " ms";
            }
            else
            {
                why += "not looked through in time";
            }
            movie.scan.reset(); // joins its thread
            logRows(movie, why);
            openPlayer(movie, PS2Runtime::getIoPaths().cdImage);
        }

        void start(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t handle = getRegU32(ctx, 4);
            const uint32_t nameAddress = getRegU32(ctx, 5);
            std::string file = readString(rdram, nameAddress, 128u);
            if (!g_testMovie.empty())
            {
                // The caller's folder part ("mov:") with the test movie's name.
                const std::string replacement = file.substr(0, nameStart(file)) + g_testMovie;
                if (isNative(handle))
                {
                    std::cout << "[fmv] TOA_FMV_TEST: " << file << " -> " << replacement << std::endl;
                    file = replacement;
                }
                else if (uint8_t *text = guestRange(rdram, nameAddress, file.size() + 1u);
                         text && replacement.size() <= file.size())
                {
                    std::memcpy(text, replacement.c_str(), replacement.size() + 1u);
                    std::cout << "[fmv] TOA_FMV_TEST: " << file << " -> " << replacement << std::endl;
                    file = replacement;
                }
                else
                {
                    std::cerr << "[fmv] TOA_FMV_TEST: " << replacement << " does not fit over " << file
                              << ", which CRI's player plays" << std::endl;
                }
            }
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                g_currentMovie = baseName(file);
                g_currentNative = isNative(handle);
                g_uploads = 0u;
                if (!isNative(handle))
                {
                    g_criFile = file;
                    g_criStart = std::chrono::steady_clock::now();
                    g_criPolled = false;
                    g_criStalls = 0u;
                    g_criLongestStall = 0.0;
                }
            }
            if (!isNative(handle))
            {
                std::cout << "[fmv] " << file << ": CRI's player" << std::endl;
                g_original[kStart](rdram, ctx, runtime);
                return;
            }
            std::lock_guard<std::mutex> lock(g_mutex);
            const auto found = g_movies.find(handle);
            if (found != g_movies.end() && !found->second.player && !found->second.error.empty())
                std::cerr << "[fmv] " << file << ": " << found->second.error << std::endl;
            else if (found != g_movies.end() && !found->second.player && !found->second.scan)
            {
                Movie &movie = found->second;
                movie.file = file;
                const std::string name = archiveName(file);
                DiscFile disc;
                std::string error = name.empty() ? "not in the movie folder" : std::string();
                const std::filesystem::path image = PS2Runtime::getIoPaths().cdImage;
                if (!name.empty() && findCvmFile(image, kMovieArchive, name, disc, error))
                {
                    movie.disc = disc;
                    movie.name = name;
                    if (!findRows(movie, image))
                        openPlayer(movie, image);
                }
                else
                {
                    movie.error = error;
                    std::cerr << "[fmv] " << file << ": " << error << std::endl;
                }
            }
            returnToCaller(ctx, 0u);
        }

        void setFrameSync(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (!isNative(getRegU32(ctx, 4)))
            {
                g_original[kSetFrameSync](rdram, ctx, runtime);
                return;
            }
            returnToCaller(ctx, 0u); // the native player always follows the audio clock
        }

        void getFrame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t handle = getRegU32(ctx, 4);
            if (!isNative(handle))
            {
                criPoll();
                g_original[kGetFrame](rdram, ctx, runtime);
                return;
            }
            // The frame record: +0x00 the frame's address (0: none yet), +0x04 frame id, +0x0C width, +0x10 height;
            // the game reads +0x00, +0x0C and +0x10.
            uint8_t *record = guestRange(rdram, getRegU32(ctx, 5), kFrameRecordBytes);
            if (record)
                std::memset(record, 0, kFrameRecordBytes);
            std::lock_guard<std::mutex> lock(g_mutex);
            const auto found = g_movies.find(handle);
            if (found != g_movies.end())
                finishScan(found->second);
            if (record && found != g_movies.end() && found->second.player)
            {
                Movie &movie = found->second;
                const size_t capacity = size_t(movie.width) * movie.height * 4u;
                uint8_t *buffer = guestRange(rdram, movie.frameBuffer, capacity);
                Player::Frame frame;
                ps2_movie_view::touch();
                if (buffer && movie.player->takeFrame(buffer, capacity, frame))
                {
                    if (++movie.frames == 1u && movieView())
                        ps2_movie_view::set(movie.picture.top, movie.picture.count);
                    put32(record + 0x00, movie.frameBuffer);
                    put32(record + 0x04, movie.frames);
                    put32(record + 0x0C, frame.width);
                    put32(record + 0x10, frame.height);
                }
            }
            returnToCaller(ctx, 0u);
        }

        void releaseFrame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (!isNative(getRegU32(ctx, 4)))
            {
                g_original[kReleaseFrame](rdram, ctx, runtime);
                return;
            }
            returnToCaller(ctx, 0u); // the guest buffer is rewritten only by the next mwPlyGetCurFrm
        }

        void getStatus(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t handle = getRegU32(ctx, 4);
            if (!isNative(handle))
            {
                criPoll();
                g_original[kGetStatus](rdram, ctx, runtime);
                return;
            }
            // A handle this session never made (a save state taken during a native movie): the movie ends.
            uint32_t status = static_cast<uint32_t>(Player::Status::Ended);
            std::lock_guard<std::mutex> lock(g_mutex);
            const auto found = g_movies.find(handle);
            if (found != g_movies.end())
            {
                Movie &movie = found->second;
                finishScan(movie);
                const Player::Status now = movie.player ? movie.player->status()
                                           : movie.scan ? Player::Status::Preparing
                                                        : Player::Status::Error;
                if (now != movie.reported && movie.player)
                {
                    if (now == Player::Status::Error)
                        std::cerr << "[fmv] " << movie.file << ": " << movie.player->error() << std::endl;
                    else if (now == Player::Status::Ended)
                        std::cout << "[fmv] " << movie.file << " ended: " << movie.player->summary() << std::endl;
                }
                movie.reported = now;
                status = static_cast<uint32_t>(now);
            }
            returnToCaller(ctx, status);
        }

        void totalFrames(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t handle = getRegU32(ctx, 4);
            if (!isNative(handle))
            {
                g_original[kTotalFrames](rdram, ctx, runtime);
                return;
            }
            uint32_t frames = 0u;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                const auto found = g_movies.find(handle);
                if (found != g_movies.end())
                    finishScan(found->second);
                if (found != g_movies.end() && found->second.player)
                    frames = found->second.player->totalFrames();
            }
            returnToCaller(ctx, frames);
        }

        void destroy(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t handle = getRegU32(ctx, 4);
            if (!isNative(handle))
            {
                {
                    std::lock_guard<std::mutex> lock(g_mutex);
                    if (!g_criFile.empty())
                    {
                        const double seconds =
                            std::chrono::duration<double>(std::chrono::steady_clock::now() - g_criStart).count();
                        std::cout << "[fmv] " << g_criFile << ": CRI's player stopped after " << seconds << " s";
                        if (g_countUploads)
                            std::cout << ", " << g_uploads << " frames uploaded";
                        std::cout << "; game loop: " << g_criStalls << " stalls over 50 ms, longest "
                                  << std::lround(g_criLongestStall * 1e3) << " ms" << std::endl;
                        g_criFile.clear();
                    }
                }
                g_original[kDestroy](rdram, ctx, runtime);
                return;
            }
            std::unique_ptr<Player> player;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                const auto found = g_movies.find(handle);
                if (found != g_movies.end())
                {
                    Movie &movie = found->second;
                    if (movie.player && movie.reported != Player::Status::Ended)
                        std::cout << "[fmv] " << movie.file << " stopped: " << movie.player->summary() << std::endl;
                    player = std::move(movie.player);
                    g_movies.erase(found);
                    ps2_movie_view::clear();
                }
            }
            destroyPlayer(std::move(player));
            returnToCaller(ctx, 0u);
        }

        void finish(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            std::vector<std::unique_ptr<Player>> players;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                for (auto &[handle, movie] : g_movies)
                    players.push_back(std::move(movie.player));
                g_movies.clear();
                ps2_movie_view::clear();
            }
            for (auto &player : players)
                destroyPlayer(std::move(player));
            if (criStarted(rdram)) // TOA_FMV=ipu, or a save state of it
            {
                g_original[kFinish](rdram, ctx, runtime);
                return;
            }
            returnToCaller(ctx, 0u);
        }

        void dumpFrame(uint8_t *rdram, uint32_t upload, uint32_t buffer, uint32_t width, uint32_t height)
        {
            const uint8_t *strips = width % 16u == 0u && width <= 1024u && height <= 1024u
                                        ? guestRange(rdram, buffer, uint64_t(width) * height * 4u)
                                        : nullptr;
            if (!strips)
                return;
            std::string movie;
            bool native = false;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                movie = g_currentMovie;
                native = g_currentNative;
            }
            std::vector<uint8_t> rgb(size_t(width) * height * 3u);
            for (uint32_t y = 0; y < height; ++y)
            {
                for (uint32_t x = 0; x < width; ++x)
                    std::memcpy(&rgb[(size_t(y) * width + x) * 3u],
                                strips + (size_t(x / 16u) * height + y) * 64u + (x % 16u) * 4u, 3u);
            }
            char name[160];
            std::snprintf(name, sizeof(name), "%s-%s-%05u.ppm", movie.c_str(), native ? "native" : "ipu", upload);
            std::ofstream out(g_dumpDir / name, std::ios::binary);
            out << "P6\n" << width << " " << height << "\n255\n";
            out.write(reinterpret_cast<const char *>(rgb.data()), static_cast<std::streamsize>(rgb.size()));
        }

        void uploadFrame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            uint32_t upload = 0;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                upload = g_uploads++;
            }
            if (!g_dumpDir.empty() && upload % g_dumpEvery == 0u)
                dumpFrame(rdram, upload, getRegU32(ctx, 4), getRegU32(ctx, 5), getRegU32(ctx, 6));
            g_originalUpload(rdram, ctx, runtime);
        }

        constexpr Function kWrapper[kEntryCount] = {create,    start,       setFrameSync, getFrame, releaseFrame,
                                                    getStatus, totalFrames, destroy,      finish,   init};
    }

    void install()
    {
        const char *mode = std::getenv("TOA_FMV");
        const std::string value = mode ? mode : "";
        if (!value.empty() && value != "native" && value != "ipu")
            std::cerr << "[fmv] TOA_FMV=" << value << " is neither native nor ipu: native" << std::endl;
        const uint32_t base = g_ps2RecompiledFunctionTableBase_sfd;
        const uint32_t end = g_ps2RecompiledFunctionTableEnd_sfd;
        for (uint32_t address : kEntryAddress)
        {
            if (address < base || address >= end || !g_ps2RecompiledFunctionTable_sfd[(address - base) >> 2u])
            {
                std::cerr << "[fmv] the SFD overlay has no function at 0x" << std::hex << address << std::dec
                          << ": the movies play through CRI's player" << std::endl;
                return;
            }
        }
        // Installed in both modes: with TOA_FMV=ipu they only pass CRI's handles on, and end a native movie that a
        // save state brought along.
        for (int i = 0; i < kEntryCount; ++i)
        {
            PS2Runtime::RecompiledFunction &slot = g_ps2RecompiledFunctionTable_sfd[(kEntryAddress[i] - base) >> 2u];
            g_original[i] = slot;
            slot = kWrapper[i];
        }
        g_native = value != "ipu"; // the default since the PC listening test (finding 010)

        if (const char *test = std::getenv("TOA_FMV_TEST"); test && *test)
        {
            std::string name = test;
            name = name.substr(nameStart(name));
            if (name.find('.') == std::string::npos)
                name += ".sfd";
            g_testMovie = name;
        }
        const char *dump = std::getenv("TOA_FMV_DUMP");
        if ((dump && *dump) || !g_testMovie.empty())
        {
            const uint32_t slot = (kUploadFrame - g_ps2RecompiledFunctionTableBase) >> 2u;
            if (dump && *dump)
            {
                std::error_code error;
                g_dumpDir = dump;
                std::filesystem::create_directories(g_dumpDir, error);
                if (const char *every = std::getenv("TOA_FMV_DUMP_EVERY"); every && std::atoi(every) > 0)
                    g_dumpEvery = static_cast<uint32_t>(std::atoi(every));
            }
            if (kUploadFrame >= g_ps2RecompiledFunctionTableBase && slot < g_ps2RecompiledFunctionTableSlotCount &&
                g_ps2RecompiledFunctionTable[slot])
            {
                g_originalUpload = g_ps2RecompiledFunctionTable[slot];
                g_ps2RecompiledFunctionTable[slot] = uploadFrame;
                g_countUploads = true;
                if (!g_dumpDir.empty())
                    std::cout << "[fmv] dumping every " << g_dumpEvery << ". movie frame to " << g_dumpDir.string()
                              << std::endl;
            }
            else
            {
                g_dumpDir.clear();
            }
        }
        if (!g_testMovie.empty())
            std::cout << "[fmv] TOA_FMV_TEST: every movie plays mov/" << g_testMovie << std::endl;
        std::cout << "[fmv] movies: " << (g_native ? "native player" : "CRI's player and the IPU (TOA_FMV=ipu)")
                  << std::endl;
    }
}
