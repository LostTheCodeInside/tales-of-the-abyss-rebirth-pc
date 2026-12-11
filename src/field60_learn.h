#pragma once
// field60 l26: the load guard's learned ratio per machine and the maps it keeps at 30, kept across sessions.
//
// prediction = the EE thread CPU per tick at 30 without the IOP join spin + the IOP join wait a 60-tick frame of this map
// pays (measured at 60 on an earlier visit, else the mean of the measured maps). The join cannot be read at 30: there
// the EE's idle field is spent in the same join. ratio = the EE's wall work per 60-tick frame / that prediction. The prediction counts only the EE's own CPU; on a machine whose
// cores are busy (render / present threads at 144 Hz, a 4-core laptop at base clock) the real 60-tick frame is longer.
// The guard steps up only when prediction x ratio stays under its limit. One ratio per present-rate class (<=75 /
// <=165 / >165 Hz): a higher present rate loads the cores more; a map that has fallen back also keeps its own ratio, and
// the larger of the two counts for it (a light map's good windows never pull a heavy map's ratio down).
//
// File (text, at most kMaxBytes; anything unexpected = ignored and rebuilt from defaults):
//   toa-field60-learn 4
//   exe <16 hex>              the exe's identity (size + write time); another exe = start again
//   session <n>               sessions that loaded this file
//   ratio <class> <r> <falls> one line per class
//   lock <map> <session>      a map kept at 30 (two fall-backs in one visit) in that session, at most kMaxLocks
//   joindef <ms>              the IOP join wait per 60-tick frame for a map not measured yet (mean over measured maps)
//   map <map> <join> <r0> <r1> <r2> <session>  per map (at most kMaxMaps, the oldest go): its IOP join wait per 60-tick
//                             frame (-1 = not measured) and its own ratio per class (0 = none yet), last changed then
//   sum <16 hex>              FNV-1a 64 of every line above (with their newlines)
// Written by temp file + rename (atomic) on a writer thread: the game thread never waits for the disk.

#include <algorithm>
#include <array>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace toa::field60::learn
{
constexpr int kClasses = 3;
constexpr double kRatioMin = 1.0, kRatioMax = 2.5;
constexpr uint32_t kLockSessions = 3; // a kept map may step up again from the third session after its lock
constexpr size_t kMaxLocks = 256;
constexpr size_t kMaxMaps = 512;
constexpr double kJoinMax = 30.0; // ms per frame: a larger measure is a stall, not a join
constexpr double kJoinWeight = 0.3;
constexpr size_t kMaxBytes = 32768;
constexpr double kSessionFade = 0.95; // each session: class ratio = 1 + (ratio - 1) x 0.95 (a faster machine relearns)
constexpr uint32_t kMapForgetSessions = 10; // a map entry not updated for this many sessions is dropped (one probe)
constexpr double kFallWeight = 0.5, kEarlyFallWeight = 0.25, kGoodWeight = 0.1;

inline int rateClass(double hz) { return !(hz > 0.0) || hz > 165.0 ? 2 : hz > 75.0 ? 1 : 0; }
inline const char *className(int c) { return c == 0 ? "<=75 Hz" : c == 1 ? "<=165 Hz" : ">165 Hz"; }

struct State
{
    uint64_t exe = 0u;
    uint32_t session = 0u;
    std::array<double, kClasses> ratio{1.0, 1.0, 1.0};
    std::array<uint32_t, kClasses> falls{};
    std::map<uint32_t, uint32_t> locks; // map -> session it was kept at 30 in
    double joinDef = 0.0;
    struct MapInfo
    {
        double join = -1.0;  // IOP join ms per 60-tick frame; < 0 = not measured
        std::array<double, kClasses> ratio{}; // the map's own ratio per class; 0 = none yet
        uint32_t session = 0u;
    };
    std::map<uint32_t, MapInfo> maps;
};

// +inf (a frame with no prediction under it) counts as the largest ratio; NaN (no measure) as the smallest.
inline double clampRatio(double r) { return std::isnan(r) ? kRatioMin : std::clamp(r, kRatioMin, kRatioMax); }

inline uint64_t fnv(const std::string &s)
{
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : s)
        h = (h ^ c) * 1099511628211ull;
    return h;
}

inline std::string format(const State &s)
{
    std::string out = "toa-field60-learn 4\n";
    char line[96];
    std::snprintf(line, sizeof line, "exe %016llx\nsession %u\n", static_cast<unsigned long long>(s.exe), s.session);
    out += line;
    for (int c = 0; c < kClasses; ++c)
    {
        std::snprintf(line, sizeof line, "ratio %d %.4f %u\n", c, clampRatio(s.ratio[c]), s.falls[c]);
        out += line;
    }
    for (const auto &[map, session] : s.locks)
    {
        std::snprintf(line, sizeof line, "lock %u %u\n", map, session);
        out += line;
    }
    std::snprintf(line, sizeof line, "joindef %.3f\n", s.joinDef);
    out += line;
    for (const auto &[map, m] : s.maps)
    {
        std::snprintf(line, sizeof line, "map %u %.3f %.4f %.4f %.4f %u\n", map, m.join < 0.0 ? -1.0 : m.join, m.ratio[0] > 0.0 ? clampRatio(m.ratio[0]) : 0.0,
                      m.ratio[1] > 0.0 ? clampRatio(m.ratio[1]) : 0.0, m.ratio[2] > 0.0 ? clampRatio(m.ratio[2]) : 0.0, m.session);
        out += line;
    }
    std::snprintf(line, sizeof line, "sum %016llx\n", static_cast<unsigned long long>(fnv(out)));
    return out + line;
}

// The whole text or nothing: false on any line, value or sum that is not exactly as format() writes it.
inline bool parse(const std::string &text, State &out)
{
    if (text.size() > kMaxBytes)
        return false;
    State s;
    std::array<bool, kClasses> seen{};
    bool exe = false, session = false, sum = false, joindef = false;
    size_t at = 0;
    while (at < text.size())
    {
        const size_t nl = text.find('\n', at);
        if (nl == std::string::npos || sum)
            return false; // every line ends in a newline; nothing after the sum
        const std::string line = text.substr(at, nl - at);
        const std::string before = text.substr(0, at);
        at = nl + 1;
        char extra = 0;
        unsigned long long u = 0;
        unsigned a = 0, b = 0;
        double r = 0.0;
        int c = 0;
        if (before.empty())
        {
            if (line != "toa-field60-learn 4")
                return false;
        }
        else if (std::sscanf(line.c_str(), "exe %16llx%c", &u, &extra) == 1 && !exe && line.size() == 20u)
            s.exe = u, exe = true;
        else if (std::sscanf(line.c_str(), "session %u%c", &a, &extra) == 1 && !session)
            s.session = a, session = true;
        else if (std::sscanf(line.c_str(), "ratio %d %lf %u%c", &c, &r, &a, &extra) == 3 && c >= 0 && c < kClasses && !seen[c] &&
                 std::isfinite(r) && r >= kRatioMin && r <= kRatioMax)
            s.ratio[c] = r, s.falls[c] = a, seen[c] = true;
        else if (std::sscanf(line.c_str(), "lock %u %u%c", &a, &b, &extra) == 2 && s.locks.size() < kMaxLocks && !s.locks.count(a) &&
                 b <= s.session)
            s.locks[a] = b;
        else if (std::sscanf(line.c_str(), "joindef %lf%c", &r, &extra) == 1 && !joindef && std::isfinite(r) && r >= 0.0 && r <= kJoinMax)
            s.joinDef = r, joindef = true;
        else if (std::array<double, kClasses> q{}; std::sscanf(line.c_str(), "map %u %lf %lf %lf %lf %u%c", &a, &r, &q[0], &q[1], &q[2], &b, &extra) == 6 &&
                 s.maps.size() < kMaxMaps && !s.maps.count(a) && std::isfinite(r) && (r == -1.0 || (r >= 0.0 && r <= kJoinMax)) &&
                 std::all_of(q.begin(), q.end(), [](double x) { return std::isfinite(x) && (x == 0.0 || (x >= kRatioMin && x <= kRatioMax)); }) &&
                 (r >= 0.0 || q[0] > 0.0 || q[1] > 0.0 || q[2] > 0.0) && b <= s.session)
            s.maps[a] = {r, q, b};
        else if (std::sscanf(line.c_str(), "sum %16llx%c", &u, &extra) == 1 && line.size() == 20u)
        {
            if (u != fnv(before))
                return false;
            sum = true;
        }
        else
            return false;
    }
    if (!exe || !session || !sum || !joindef || !seen[0] || !seen[1] || !seen[2])
        return false;
    out = s;
    return true;
}

inline bool readFile(const std::filesystem::path &path, std::string &text)
{
    std::ifstream f(path, std::ios::binary);
    if (!f)
        return false;
    text.assign(kMaxBytes + 1u, '\0');
    f.read(text.data(), static_cast<std::streamsize>(text.size()));
    text.resize(static_cast<size_t>(f.gcount()));
    return true;
}

// The state for this exe: the file's when it parses and names this exe, else the defaults. `why` says which.
inline State load(const std::filesystem::path &path, uint64_t exe, std::string &why)
{
    State s;
    s.exe = exe;
    std::string text;
    if (!readFile(path, text))
        why = "no file yet";
    else if (!parse(text, s))
    {
        s = State{};
        s.exe = exe;
        why = "file not readable (corrupt, too big or another version): rebuilt";
    }
    else if (s.exe != exe)
    {
        s = State{};
        s.exe = exe;
        why = "another exe: started again";
    }
    else
        why = "loaded";
    return s;
}

inline void joinMean(State &s);

// A new session: locks from kLockSessions sessions back are dropped, the class ratios fade a little toward 1 (a faster PC
// relearns), and a map entry not updated for kMapForgetSessions sessions is dropped: a map held at 30 has no 60 window
// that could lower its own ratio or join, so it steps up once more (at most one hitch per that many game starts) and
// learns again. Within that span a map's own ratio and join stay as learned.
inline void startSession(State &s)
{
    ++s.session;
    for (auto it = s.locks.begin(); it != s.locks.end();)
        it = s.session - it->second >= kLockSessions ? s.locks.erase(it) : std::next(it);
    for (double &r : s.ratio)
        r = clampRatio(1.0 + (r - 1.0) * kSessionFade);
    for (auto it = s.maps.begin(); it != s.maps.end();)
        it = s.session - it->second.session >= kMapForgetSessions ? s.maps.erase(it) : std::next(it);
    joinMean(s);
}

// The default IOP join for a map not measured yet: the mean of the measured maps (0 with none).
inline void joinMean(State &s)
{
    double sum = 0.0;
    size_t n = 0;
    for (const auto &[map, m] : s.maps)
        if (m.join >= 0.0)
            sum += m.join, ++n;
    s.joinDef = n ? sum / static_cast<double>(n) : 0.0;
}

inline void capMaps(State &s)
{
    while (s.maps.size() > kMaxMaps)
    {
        auto oldest = std::min_element(s.maps.begin(), s.maps.end(), [](const auto &a, const auto &b) { return a.second.session < b.second.session; });
        s.maps.erase(oldest);
    }
}

// The ratio that counts for `map` in class `c`: the larger of the class's and the map's own in that class.
inline double ratioFor(const State &s, int c, uint32_t map)
{
    const auto it = s.maps.find(map);
    return it != s.maps.end() && it->second.ratio[c] > s.ratio[c] ? it->second.ratio[c] : s.ratio[c];
}

// A fall-back for the EE's work (not one for the GS / present or the sound): the window's real ratio can only raise the
// class's ratio (an early fall-back, 3+ frames, by half as much) and the map's own in that class (its first fall-back
// sets it, an early one half way from 1). A lower reading is a load that dropped, not news: good windows lower ratios.
inline double learnFall(State &s, int c, uint32_t map, double observed, bool early)
{
    const double w = early ? kEarlyFallWeight : kFallWeight, o = clampRatio(observed);
    if (o > s.ratio[c])
        s.ratio[c] = clampRatio(s.ratio[c] + w * (o - s.ratio[c]));
    ++s.falls[c];
    State::MapInfo &m = s.maps[map];
    double &r = m.ratio[c];
    const double first = early ? clampRatio(1.0 + 0.5 * (o - 1.0)) : o;
    if (!(r > 0.0))
        r = first;
    else if (o > r)
        r = clampRatio(r + w * (o - r));
    m.session = s.session;
    capMaps(s);
    return ratioFor(s, c, map);
}

// A good 60-tick window: only a lower real ratio moves the class's ratio and the map's own in that class (down), a
// little per window.
inline bool learnGood(State &s, int c, uint32_t map, double observed)
{
    if (std::isnan(observed))
        return false;
    const double o = clampRatio(observed);
    bool moved = false;
    if (o < s.ratio[c])
        s.ratio[c] = clampRatio(s.ratio[c] + kGoodWeight * (o - s.ratio[c])), moved = true;
    if (auto it = s.maps.find(map); it != s.maps.end() && it->second.ratio[c] > 0.0 && o < it->second.ratio[c])
        it->second.ratio[c] = clampRatio(it->second.ratio[c] + kGoodWeight * (o - it->second.ratio[c])), moved = true;
    return moved;
}

inline void lock(State &s, uint32_t map)
{
    s.locks[map] = s.session;
    while (s.locks.size() > kMaxLocks)
    {
        auto oldest = std::min_element(s.locks.begin(), s.locks.end(), [](const auto &a, const auto &b) { return a.second < b.second; });
        s.locks.erase(oldest);
    }
}

// The IOP join wait a 60-tick frame of `map` pays: its own measure, else the default. `known` says which.
inline double joinFor(const State &s, uint32_t map, bool &known)
{
    const auto it = s.maps.find(map);
    known = it != s.maps.end() && it->second.join >= 0.0;
    return known ? it->second.join : s.joinDef;
}

// A 60-tick window's measured IOP join wait per frame: the map's value and the default move toward it.
// True when the map entry is new or was last stamped in an earlier session (the caller saves the file then).
inline bool learnJoin(State &s, uint32_t map, double ms)
{
    if (!std::isfinite(ms) || ms < 0.0 || ms > kJoinMax)
        return false;
    const auto had = s.maps.find(map);
    const bool fresh = had == s.maps.end() || had->second.session != s.session;
    State::MapInfo &m = s.maps[map];
    m.join = m.join < 0.0 ? ms : m.join + kJoinWeight * (ms - m.join);
    m.session = s.session;
    capMaps(s);
    joinMean(s);
    return fresh;
}

// The running exe's identity: FNV of its size and write time (its own module path, not argv[0]); 0 when unknown.
inline uint64_t exeIdentity()
{
    std::error_code ec;
#if defined(_WIN32)
    std::wstring buf(32768, L'\0');
    const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (n == 0u || n >= buf.size())
        return 0u;
    buf.resize(n);
    const std::filesystem::path exe(buf);
#else
    const std::filesystem::path exe = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (ec)
        return 0u;
#endif
    const uintmax_t size = std::filesystem::file_size(exe, ec);
    if (ec)
        return 0u;
    const auto stamp = std::filesystem::last_write_time(exe, ec).time_since_epoch().count();
    if (ec)
        return 0u;
    char text[64];
    std::snprintf(text, sizeof text, "%llu:%lld", static_cast<unsigned long long>(size), static_cast<long long>(stamp));
    return fnv(text);
}

inline bool writeAtomic(const std::filesystem::path &path, const std::string &text)
{
    std::filesystem::path tmp = path;
    tmp += ".tmp";
    bool ok;
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        ok = f && f.write(text.data(), static_cast<std::streamsize>(text.size())) && f.flush();
    }
    std::error_code ec;
#if defined(_WIN32)
    // MoveFileEx with MOVEFILE_REPLACE_EXISTING replaces in one step on NTFS (wide path: any folder name).
    if (!ok || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
#else
    if (!ok || (std::filesystem::rename(tmp, path, ec), ec))
#endif
    {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
}

// One writer thread per process: post() hands over the newest text and returns at once; the thread writes it.
// Never destroyed (the process may end while it waits); a write cut by the process end leaves the old file whole.
class Writer
{
public:
    explicit Writer(std::filesystem::path path) : m_path(std::move(path))
    {
        std::thread([this] { run(); }).detach();
    }
    void post(std::string text)
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_text = std::move(text);
            m_has = true;
        }
        m_wake.notify_one();
    }

private:
    void run()
    {
        bool warned = false;
        for (;;)
        {
            std::string text;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_wake.wait(lock, [this] { return m_has; });
                text = std::move(m_text);
                m_has = false;
            }
            if (!writeAtomic(m_path, text) && !warned)
            {
                warned = true; // once per session: the guard goes on with what it learned in memory
                std::fprintf(stderr, "[field60] learn: cannot write %s (the folder is read-only or full): kept in memory only\n", m_path.filename().string().c_str());
            }
        }
    }
    std::filesystem::path m_path;
    std::string m_text;
    bool m_has = false;
    std::mutex m_mutex;
    std::condition_variable m_wake;
};
} // namespace toa::field60::learn
