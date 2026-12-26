#include "runtime/ps2_vu1.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"
#include "ps2_vu1_detail.h"
#define VU1_FORCE_INLINE inline
#include "ps2_vu1_impl.inl"
#include "runtime/gs/gs_levelb.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cfenv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <vector>
#include <ps2_log.h>

namespace
{
    uint64_t fnv1a64(const uint8_t *data, size_t size)
    {
        uint64_t hash = 0xCBF29CE484222325ull;
        for (size_t i = 0; i < size; ++i)
        {
            hash ^= data[i];
            hash *= 0x100000001B3ull;
        }
        return hash;
    }

    // PS2X_VU1_STATS=1: every 5 s, the VU1 programs that took the most host time, by image and entry address (calls,
    // VU cycles, host time): the ones worth a native version.
    struct Vu1ProgramStats
    {
        struct Entry
        {
            uint64_t image = 0;
            uint32_t pc = 0;
            uint32_t key = 0; // PS2X_VU1_STATS_KEY's word
            bool compiled = false;
            uint64_t base = 0; // a variant: the compiled image it runs as
            uint64_t calls = 0;
            uint64_t vuCycles = 0;
            double hostUs = 0.0;
        };
        std::mutex mutex;
        std::unordered_map<uint64_t, Entry> entries;
        std::chrono::steady_clock::time_point windowStart = std::chrono::steady_clock::now();
        const PS2Memory *memory = nullptr;
        uint64_t generation = ~0ull;
        uint64_t imageHash = 0;
    };

    Vu1ProgramStats *vu1ProgramStats()
    {
        static Vu1ProgramStats *stats = []() -> Vu1ProgramStats *
        {
            const char *value = std::getenv("PS2X_VU1_STATS");
            return value && *value && *value != '0' ? new Vu1ProgramStats() : nullptr;
        }();
        return stats;
    }

    // PS2X_VU1_STATS_KEY=<qword>.<x|y|z|w>: a word of VU memory at the start of each run that tells runs of one entry
    // apart (a renderer's mode), e.g. 1023.y; negative when unset.
    int32_t vu1StatsKeyOffset()
    {
        static const int32_t offset = []
        {
            const char *value = std::getenv("PS2X_VU1_STATS_KEY");
            if (!value || !*value)
                return -1;
            char *end = nullptr;
            const long qword = std::strtol(value, &end, 0);
            const char *lanes = "xyzw";
            const char *lane = end && *end == '.' ? std::strchr(lanes, end[1]) : nullptr;
            if (qword < 0 || qword >= 1024 || !lane || !end[1])
                return -1;
            return static_cast<int32_t>(qword * 16 + (lane - lanes) * 4);
        }();
        return offset;
    }

    void recordVu1Run(Vu1ProgramStats &stats, const uint8_t *vuCode, uint32_t codeSize, const PS2Memory *memory, uint32_t pc,
                      uint32_t key, bool compiled, uint64_t base, uint64_t vuCycles, std::chrono::steady_clock::time_point start)
    {
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lock(stats.mutex);
        const uint64_t generation = memory ? memory->getVU1CodeGeneration() : 0u;
        if (stats.memory != memory || stats.generation != generation)
        {
            stats.memory = memory;
            stats.generation = generation;
            stats.imageHash = fnv1a64(vuCode, codeSize);
        }
        Vu1ProgramStats::Entry &entry =
            stats.entries[stats.imageHash ^ (uint64_t{pc} * 0x9E3779B97F4A7C15ull) ^ (uint64_t{key} * 0xC2B2AE3D27D4EB4Full)];
        entry.image = stats.imageHash;
        entry.pc = pc;
        entry.key = key;
        entry.compiled = compiled;
        entry.base = base;
        ++entry.calls;
        entry.vuCycles += vuCycles;
        entry.hostUs += std::chrono::duration<double, std::micro>(now - start).count();
        const double windowUs = std::chrono::duration<double, std::micro>(now - stats.windowStart).count();
        if (windowUs < 5e6)
            return;
        std::vector<const Vu1ProgramStats::Entry *> sorted;
        double totalUs = 0.0;
        for (const auto &[key, value] : stats.entries)
        {
            sorted.push_back(&value);
            totalUs += value.hostUs;
        }
        std::sort(sorted.begin(), sorted.end(), [](const auto *a, const auto *b) { return a->hostUs > b->hostUs; });
        std::fprintf(stderr, "[vu1-stats] %.1f s: VU1 took %.0f%% of the time\n", windowUs / 1e6, 100.0 * totalUs / windowUs);
        for (size_t i = 0; i < std::min<size_t>(sorted.size(), 10u); ++i)
        {
            const auto &e = *sorted[i];
            char kind[32] = "compiled";
            if (!e.compiled)
                std::snprintf(kind, sizeof(kind), "interpreted");
            else if (e.base != 0u)
                std::snprintf(kind, sizeof(kind), "as %016llx", static_cast<unsigned long long>(e.base));
            std::fprintf(stderr, "[vu1-stats]   image %016llx pc 0x%04x key %08x %s: %llu calls, %.1f M VU cycles, %.0f ms host (%.0f%%)\n",
                         static_cast<unsigned long long>(e.image), e.pc, e.key, kind,
                         static_cast<unsigned long long>(e.calls), static_cast<double>(e.vuCycles) / 1e6, e.hostUs / 1e3,
                         100.0 * e.hostUs / windowUs);
        }
        stats.entries.clear();
        stats.windowStart = now;
    }

    // VU1 pairs the interpreter ran in images not compiled as themselves (runLoopWith): pairs no compiled image holds,
    // and in a variant (matchVu1Variant) the pairs between its compiled images' blocks. vu1VariantRuns: runLoopWith
    // calls that ran a variant. The capture keeps every image that has either. Counted only with PS2X_VU1_CAPTURE
    // (vu1CaptureCounting, set when the capture starts, before the first run).
    uint64_t vu1InterpretedPairs = 0;
    uint64_t vu1VariantRuns = 0;
    bool vu1CaptureCounting = false;
    constexpr uint32_t kVu1CaptureMaxImages = 1024u; // images one game run writes at most

    struct Vu1ProgramCapture
    {
        std::filesystem::path directory;
        const PS2Memory *memory = nullptr;
        uint64_t generation = ~0ull;
        uint64_t imageHash = 0;
        bool pending = false; // the image is not in the directory yet
        uint64_t interpretedBefore = 0; // vu1InterpretedPairs when the run started
        uint64_t variantBefore = 0;     // vu1VariantRuns when the run started
        std::unordered_map<uint64_t, uint64_t> entryCalls;
        uint64_t calls = 0;
        // Per image hash: runs that interpreted any pair, and those pairs (interpreted.txt, beside calls.txt).
        std::unordered_map<uint64_t, std::pair<uint64_t, uint64_t>> interpreted;
        // Per image hash: whether its file is in the directory (looked up once; the code generation changes many times
        // a field, and a file check each time cost the game thread several percent).
        std::unordered_map<uint64_t, bool> stored;
        uint32_t written = 0; // images this run wrote (kVu1CaptureMaxImages)
    };

    Vu1ProgramCapture *vu1ProgramCapture()
    {
        static Vu1ProgramCapture *capture = []() -> Vu1ProgramCapture *
        {
            const char *value = std::getenv("PS2X_VU1_CAPTURE");
            if (!value || !*value)
                return nullptr;
            auto *result = new Vu1ProgramCapture();
            result->directory = value;
            std::error_code error;
            std::filesystem::create_directories(result->directory, error);
            vu1CaptureCounting = true;
            return result;
        }();
        return capture;
    }

    // A compiled image a variant runs as (matchVu1Variant), and per pair of the code memory whether the block table
    // entry there may run code that differs from it (Vu1RunArgs::interpret; also set past the image's table).
    struct Vu1Candidate
    {
        uint64_t hash = 0;
        VU1InterpreterAccess::CompiledProgram program = nullptr;
        VU1InterpreterAccess::CompiledProgram noNative = nullptr;
        std::vector<uint8_t> interpret;
    };

    constexpr uint8_t kNoCandidate = 0xFFu;

    struct Vu1ImageCacheEntry
    {
        std::vector<uint8_t> image;
        VU1InterpreterAccess::CompiledProgram program = nullptr;
        VU1InterpreterAccess::CompiledProgram noNative = nullptr; // the same image without native routines, if it has any
        // A variant: the compiled images it runs as, closest first (program and noNative are the first one's), and per
        // pair the candidate entered there, kNoCandidate where none holds the code (the interpreter runs it).
        std::vector<Vu1Candidate> candidates;
        std::vector<uint8_t> choice;
        uint32_t differing = 0; // pairs that differ from the closest
        // PS2X_VU1_VARIANT_VERIFY: an image with its own compiled code as a variant of the other compiled images.
        std::unique_ptr<Vu1ImageCacheEntry> verify;
        uint64_t key = 0;     // vu1ImageKey of the image: its slot in Vu1CompiledRegistry::images
        uint64_t lastUse = 0; // Vu1CompiledRegistry::useClock when last selected
    };

    // The key of an image in the registry's cache: a hash over 64-bit words (a quarter of fnv1a64's cost; the
    // compiled programs keep fnv1a64, vu1_recomp's hash). A match is confirmed by comparing the image.
    uint64_t vu1ImageKey(const uint8_t *data, size_t size)
    {
        uint64_t hash = 0x9E3779B97F4A7C15ull ^ size;
        size_t i = 0;
        for (; i + 8u <= size; i += 8u)
        {
            uint64_t word;
            std::memcpy(&word, data + i, 8u);
            hash = (hash ^ word) * 0xFF51AFD7ED558CCDull;
            hash ^= hash >> 29;
        }
        for (; i < size; ++i)
            hash = (hash ^ data[i]) * 0x100000001B3ull;
        return hash;
    }

    // vu1_recomp registers an image with native routines also under hash ^ this tag, without them.
    constexpr uint64_t kNoNativeTag = 0x4E4F4E4154495645ull; // "NONATIVE"; same constant in ps2xTest/tools/vu1_recomp.cpp

    // PS2X_VU1_NATIVE=0: run the images that have native routines (src/vu1_native.cpp of the game) without them.
    bool vu1NativeEnabled()
    {
        static const bool enabled = []
        {
            const char *value = std::getenv("PS2X_VU1_NATIVE");
            return !(value && std::strcmp(value, "0") == 0);
        }();
        return enabled;
    }

    // PS2X_VU1_NATIVE_VERIFY=1: run such images twice, with and without the native routines, and report differences.
    bool vu1NativeVerifyEnabled()
    {
        static const bool enabled = []
        {
            const char *value = std::getenv("PS2X_VU1_NATIVE_VERIFY");
            return value && *value && std::strcmp(value, "0") != 0;
        }();
        return enabled;
    }

    // PS2X_VU1_VARIANT_VERIFY=1: run each image that has its own compiled code twice, with it and as a variant of the
    // other compiled images (matchVu1Variant), and report differences.
    bool vu1VariantVerifyEnabled()
    {
        static const bool enabled = []
        {
            const char *value = std::getenv("PS2X_VU1_VARIANT_VERIFY");
            return value && *value && std::strcmp(value, "0") != 0;
        }();
        return enabled;
    }

    struct Vu1VerifyCounts
    {
        uint64_t runs = 0u;
        uint64_t mismatches = 0u;
        int64_t cycleDelta = 0; // VU cycles the first run took more than the second
    };

    struct Vu1CompiledRegistry
    {
        struct ImageMap
        {
            uint64_t hash = 0;
            const uint64_t *pairs = nullptr;
            const uint16_t *extents = nullptr;
            uint32_t entries = 0;
        };
        std::unordered_map<uint64_t, VU1InterpreterAccess::CompiledProgram> programs;
        std::vector<ImageMap> maps; // registerVu1ImageMap
        // Every image met (up to kCachedImages, the least recently used dropped), by vu1ImageKey; the entries never
        // move (select() keeps pointers into them). recent: the last few, most recent first, compared byte for byte
        // before any hash is taken.
        std::unordered_map<uint64_t, std::unique_ptr<Vu1ImageCacheEntry>> images;
        std::vector<Vu1ImageCacheEntry *> recent;
        uint64_t useClock = 0;
        struct
        {
            uint64_t lookups = 0;    // code changes (findCompiledVu1Image)
            uint64_t recentHits = 0; // found in recent
            uint64_t cacheHits = 0;  // found in images
            uint64_t built = 0;      // looked up and matched (matchVu1Variant) anew
        } counts;
        const PS2Memory *memory = nullptr;
        const uint8_t *code = nullptr;
        uint64_t generation = ~0ull;
        VU1InterpreterAccess::CompiledProgram current = nullptr;
        VU1InterpreterAccess::CompiledProgram currentNoNative = nullptr;
        const Vu1ImageCacheEntry *currentVariant = nullptr; // the current image, when it runs as a variant
        const Vu1ImageCacheEntry *currentVerify = nullptr;  // PS2X_VU1_VARIANT_VERIFY: the current image as one
        bool enabled = true;
    };

    // PS2X_VU1_VARIANTS=0: an image without its own compiled code runs in the interpreter, as before variants.
    bool vu1VariantsEnabled()
    {
        static const bool enabled = []
        {
            const char *value = std::getenv("PS2X_VU1_VARIANTS");
            return !(value && std::strcmp(value, "0") == 0);
        }();
        return enabled;
    }

    // PS2X_VU1_VARIANT_FAR=0: a variant takes its code from the closest images only (matchVu1Variant).
    bool vu1VariantFarEnabled()
    {
        static const bool enabled = []
        {
            const char *value = std::getenv("PS2X_VU1_VARIANT_FAR");
            const bool off = value && std::strcmp(value, "0") == 0;
            if (off)
                std::fprintf(stderr, "[vu1] variants from the closest images only (PS2X_VU1_VARIANT_FAR=0)\n");
            return !off;
        }();
        return enabled;
    }

    // The game composes its VU1 code memory from several uploads: a renderer's program, and after its end whatever an
    // earlier one left there (the field renderer ends at 0x2AB8, the character renderer at 0x3968). Such an image hashes
    // differently from every captured one though it runs the same code. It runs as compiled images instead, block by
    // block: each block table entry whose code (as vu1_recomp's map lists it: from the entry to where it returns to
    // the table, and a native routine's ranges) holds no pair that differs from a compiled image is entered in that
    // image, the closest first; where none holds it, the interpreter runs the pair. The registers and pipelines are in
    // the interpreter's form between table entries, so a run can move between images, and the interpreter, there.
    bool matchVu1Variant(const Vu1CompiledRegistry &registry, const uint8_t *vuCode, uint32_t codeSize, Vu1ImageCacheEntry &entry,
                         uint64_t exclude = 0u)
    {
        // 16: with only the images found on the disc, a leftover-heavy image's own program can rank 14th by differing pairs.
        constexpr size_t kMaxCandidates = 16u;
        const uint32_t pairs = codeSize / 8u;
        if (codeSize != VU1InterpreterAccess::kFastCodeSize || registry.maps.empty() || !vu1VariantsEnabled())
            return false;
        std::vector<uint64_t> code(pairs);
        std::memcpy(code.data(), vuCode, codeSize);
        std::vector<std::pair<uint32_t, const Vu1CompiledRegistry::ImageMap *>> closest;
        for (const Vu1CompiledRegistry::ImageMap &map : registry.maps)
        {
            if (map.hash == exclude)
                continue;
            uint32_t differing = 0u;
            for (uint32_t index = 0; index < pairs; ++index)
                differing += code[index] != map.pairs[index] ? 1u : 0u;
            closest.emplace_back(differing, &map);
        }
        std::stable_sort(closest.begin(), closest.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
        std::vector<uint32_t> before(pairs + 1u, 0u); // pairs that differ before each index
        const auto addCandidate = [&](uint32_t differing, const Vu1CompiledRegistry::ImageMap *map, VU1InterpreterAccess::CompiledProgram program)
        {
            for (uint32_t index = 0; index < pairs; ++index)
                before[index + 1u] = before[index] + (code[index] != map->pairs[index] ? 1u : 0u);
            Vu1Candidate candidate;
            candidate.hash = map->hash;
            candidate.program = program;
            const auto plain = registry.programs.find(map->hash ^ kNoNativeTag);
            candidate.noNative = plain == registry.programs.end() ? nullptr : plain->second;
            if (candidate.noNative && !vu1NativeEnabled())
                candidate.program = candidate.noNative;
            candidate.interpret.assign(pairs, 1u);
            for (uint32_t index = 0; index < map->entries && index < pairs; ++index)
            {
                const uint32_t first = std::min<uint32_t>(map->extents[2u * index], pairs - 1u);
                const uint32_t last = std::min<uint32_t>(map->extents[2u * index + 1u], pairs - 1u);
                candidate.interpret[index] = before[last + 1u] != before[first] ? 1u : 0u;
            }
            if (entry.candidates.empty())
                entry.differing = differing;
            entry.candidates.push_back(std::move(candidate));
        };
        size_t next = 0;
        for (; next < closest.size() && entry.candidates.size() < kMaxCandidates; ++next)
            if (const auto program = registry.programs.find(closest[next].second->hash); program != registry.programs.end())
                addCandidate(closest[next].first, closest[next].second, program->second);
        if (entry.candidates.empty())
            return false;
        entry.choice.assign(pairs, kNoCandidate);
        for (uint32_t index = 0; index < pairs; ++index)
            for (size_t c = 0; c < entry.candidates.size(); ++c)
                if (entry.candidates[c].interpret[index] == 0u)
                {
                    entry.choice[index] = static_cast<uint8_t>(c);
                    break;
                }
        // Code none of the closest images holds, from the others: with many compiled images around one program, the
        // image that holds the rest of the code can be far down the list (a fight's skinned program with another start
        // of the code memory ran 98 pairs in the interpreter, a third of the VU thread's time there).
        constexpr size_t kMaxFarCandidates = 64u;
        std::vector<uint32_t> missing;
        if (vu1VariantFarEnabled())
            for (uint32_t index = 0; index < pairs; ++index)
                if (entry.choice[index] == kNoCandidate && code[index] != 0u)
                    missing.push_back(index);
        const auto holds = [&](const Vu1CompiledRegistry::ImageMap &map, uint32_t index)
        {
            if (index >= map.entries || code[index] != map.pairs[index])
                return false;
            const uint32_t first = std::min<uint32_t>(map.extents[2u * index], pairs - 1u);
            const uint32_t last = std::min<uint32_t>(map.extents[2u * index + 1u], pairs - 1u);
            return std::equal(code.begin() + first, code.begin() + last + 1u, map.pairs + first);
        };
        for (; next < closest.size() && !missing.empty() && entry.candidates.size() < kMaxFarCandidates; ++next)
        {
            const Vu1CompiledRegistry::ImageMap *map = closest[next].second;
            const auto program = registry.programs.find(map->hash);
            if (program == registry.programs.end() ||
                std::none_of(missing.begin(), missing.end(), [&](uint32_t index) { return holds(*map, index); }))
                continue;
            addCandidate(closest[next].first, map, program->second);
            const std::vector<uint8_t> &interpret = entry.candidates.back().interpret;
            std::erase_if(missing, [&](uint32_t index)
            {
                if (interpret[index] != 0u)
                    return false;
                entry.choice[index] = static_cast<uint8_t>(entry.candidates.size() - 1u);
                return true;
            });
        }
        // The limit again: a compiled image past it holds code that now runs in the interpreter. Said once, so that it cannot hide.
        static std::atomic<bool> said{false};
        if (vu1VariantFarEnabled() && entry.candidates.size() >= kMaxFarCandidates && !said.load(std::memory_order_relaxed))
            for (; next < closest.size(); ++next)
                if (std::any_of(missing.begin(), missing.end(), [&](uint32_t index) { return holds(*closest[next].second, index); }))
                {
                    if (!said.exchange(true))
                        std::fprintf(stderr, "[vu1] a VU1 image needs more than %zu compiled images: some of its code runs in the interpreter (slow)\n", kMaxFarCandidates);
                    break;
                }
        entry.program = entry.candidates[0].program;
        entry.noNative = entry.candidates[0].noNative;
        return true;
    }

    VU1InterpreterAccess::CompiledProgram findCompiledVu1Image(Vu1CompiledRegistry &registry, const uint8_t *vuCode, uint32_t codeSize)
    {
        constexpr size_t kRecentImages = 8u;
        constexpr size_t kCachedImages = 256u;
        auto &counts = registry.counts;
        ++counts.lookups;
        // One line at 4096 code changes and every power of two after: how often an image had to be matched anew.
        if (counts.lookups >= 4096u && (counts.lookups & (counts.lookups - 1u)) == 0u)
            std::fprintf(stderr, "[vu1] code changes %llu: %llu found in the recent images, %llu cached, %llu built (%zu cached)\n",
                         static_cast<unsigned long long>(counts.lookups), static_cast<unsigned long long>(counts.recentHits),
                         static_cast<unsigned long long>(counts.cacheHits), static_cast<unsigned long long>(counts.built),
                         registry.images.size());
        const auto select = [&registry](Vu1ImageCacheEntry &entry, size_t recentIndex)
        {
            auto &recent = registry.recent;
            if (recentIndex < recent.size())
                std::rotate(recent.begin(), recent.begin() + static_cast<std::ptrdiff_t>(recentIndex),
                            recent.begin() + static_cast<std::ptrdiff_t>(recentIndex) + 1);
            else
            {
                recent.insert(recent.begin(), &entry);
                if (recent.size() > kRecentImages)
                    recent.pop_back();
            }
            entry.lastUse = ++registry.useClock;
            registry.currentNoNative = entry.noNative;
            registry.currentVariant = entry.candidates.empty() ? nullptr : &entry;
            registry.currentVerify = entry.verify.get();
            return entry.program;
        };
        const auto sameImage = [&](const Vu1ImageCacheEntry &entry)
        { return entry.image.size() == codeSize && std::memcmp(entry.image.data(), vuCode, codeSize) == 0; };
        for (size_t index = 0; index < registry.recent.size(); ++index)
            if (sameImage(*registry.recent[index]))
            {
                ++counts.recentHits;
                return select(*registry.recent[index], index);
            }
        const uint64_t key = vu1ImageKey(vuCode, codeSize);
        const auto cached = registry.images.find(key);
        if (cached != registry.images.end() && sameImage(*cached->second))
        {
            ++counts.cacheHits;
            return select(*cached->second, kRecentImages);
        }
        ++counts.built;
        auto entry = std::make_unique<Vu1ImageCacheEntry>();
        entry->key = key;
        entry->image.assign(vuCode, vuCode + codeSize);
        const uint64_t hash = fnv1a64(vuCode, codeSize);
        // PS2X_VU1_RECOMP_SKIP=<hash>[,<hash>...]: these images run in the interpreter (to find which one's compiled
        // code is wrong).
        static const std::vector<uint64_t> skipped = []
        {
            std::vector<uint64_t> result;
            if (const char *value = std::getenv("PS2X_VU1_RECOMP_SKIP"))
            {
                const std::string list(value);
                for (size_t begin = 0; begin < list.size();)
                {
                    const size_t end = std::min(list.find(',', begin), list.size());
                    if (end > begin)
                        result.push_back(std::strtoull(list.substr(begin, end - begin).c_str(), nullptr, 16));
                    begin = end + 1;
                }
            }
            return result;
        }();
        if (std::find(skipped.begin(), skipped.end(), hash) == skipped.end())
        {
            const auto it = registry.programs.find(hash);
            const auto plain = registry.programs.find(hash ^ kNoNativeTag);
            entry->program = it == registry.programs.end() ? nullptr : it->second;
            entry->noNative = plain == registry.programs.end() ? nullptr : plain->second;
            if (entry->noNative && !vu1NativeEnabled())
                entry->program = entry->noNative;
            if (entry->program && vu1VariantVerifyEnabled())
            {
                auto verify = std::make_unique<Vu1ImageCacheEntry>();
                if (matchVu1Variant(registry, vuCode, codeSize, *verify, hash))
                    entry->verify = std::move(verify);
            }
            const auto searchFrom = std::chrono::steady_clock::now();
            if (!entry->program && matchVu1Variant(registry, vuCode, codeSize, *entry))
            {
                static uint32_t reported = 0u;
                if (++reported <= 64u)
                {
                    // The compiled images it runs as, with the number of table entries entered in each.
                    std::vector<uint32_t> uses(entry->candidates.size(), 0u);
                    for (const uint8_t pick : entry->choice)
                        if (pick != kNoCandidate)
                            ++uses[pick];
                    const double searchMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - searchFrom).count();
                    std::string text;
                    for (size_t c = 0; c < entry->candidates.size(); ++c)
                        if (uses[c] != 0u)
                        {
                            char item[48];
                            std::snprintf(item, sizeof(item), " %016llx (%u)", static_cast<unsigned long long>(entry->candidates[c].hash),
                                          uses[c]);
                            text += item;
                        }
                    std::fprintf(stderr, "[vu1] image %016llx runs as%s; %u pairs differ from the closest (found in %.1f ms)\n",
                                 static_cast<unsigned long long>(hash), text.c_str(), entry->differing, searchMs);
                }
            }
        }
        // Into the cache: in place of an entry with the same key (another image), else of the least recently used one
        // (never one in recent: the current image is recent[0]) when the cache is full.
        const auto dropFromRecent = [&registry](const Vu1ImageCacheEntry *old)
        { registry.recent.erase(std::remove(registry.recent.begin(), registry.recent.end(), old), registry.recent.end()); };
        if (cached != registry.images.end())
        {
            dropFromRecent(cached->second.get());
            registry.images.erase(cached);
        }
        else if (registry.images.size() >= kCachedImages)
        {
            auto oldest = registry.images.end();
            for (auto it = registry.images.begin(); it != registry.images.end(); ++it)
                if (std::find(registry.recent.begin(), registry.recent.end(), it->second.get()) == registry.recent.end() &&
                    (oldest == registry.images.end() || it->second->lastUse < oldest->second->lastUse))
                    oldest = it;
            if (oldest != registry.images.end())
                registry.images.erase(oldest);
        }
        Vu1ImageCacheEntry &stored = *registry.images.emplace(key, std::move(entry)).first->second;
        return select(stored, kRecentImages);
    }

    struct Vu1Trace
    {
        FILE *file = nullptr;
        std::filesystem::path directory;
        uint64_t first = 0;
        uint64_t last = 0;
        const PS2Memory *memory = nullptr;
        uint64_t generation = ~0ull;
        uint64_t imageHash = 0;
        std::vector<uint8_t> previous;
        uint64_t records = 0;
        uint64_t skipped = 0;
    };

    Vu1Trace *vu1Trace()
    {
        static Vu1Trace *trace = []() -> Vu1Trace *
        {
            const char *value = std::getenv("PS2X_VU1_TRACE");
            if (!value || !*value)
                return nullptr;
            std::string spec(value);
            const size_t second = spec.rfind(':');
            const size_t first = second == std::string::npos || second == 0u ? std::string::npos : spec.rfind(':', second - 1u);
            if (first == std::string::npos || first < 2u)
                return nullptr;
            auto *result = new Vu1Trace();
            const std::filesystem::path path = spec.substr(0, first);
            result->first = std::stoull(spec.substr(first + 1u, second - first - 1u));
            result->last = result->first + std::stoull(spec.substr(second + 1u));
            result->directory = path.parent_path();
            result->file = std::fopen(path.string().c_str(), "wb");
            if (!result->file)
            {
                delete result;
                return nullptr;
            }
            return result;
        }();
        return trace;
    }

    // F8 in the game window (ps2_runtime.cpp) asks for a trace of the next few fields without PS2X_VU1_TRACE.
    std::atomic<uint32_t> g_vu1TraceRequestFields{0u};
    Vu1Trace *g_vu1HotkeyTrace = nullptr;

    void traceVu1Run(VU1Interpreter &vu, const uint8_t *vuCode, uint32_t codeSize, const uint8_t *vuData, uint32_t dataSize,
                     PS2Memory *memory, uint32_t maxCycles)
    {
        if (const uint32_t fields = g_vu1TraceRequestFields.exchange(0u); fields != 0u && memory)
        {
            const uint64_t now = memory->gs().vsyncTick.load();
            char name[64];
            std::snprintf(name, sizeof(name), "vu1trace_%llu.bin", static_cast<unsigned long long>(now));
            auto *hotkey = new Vu1Trace();
            hotkey->directory = std::filesystem::current_path();
            hotkey->first = now;
            hotkey->last = now + fields;
            hotkey->file = std::fopen((hotkey->directory / name).string().c_str(), "wb");
            if (hotkey->file)
            {
                g_vu1HotkeyTrace = hotkey;
                std::fprintf(stderr, "[vu1-trace] recording %u field(s) from tick %llu to %s\n", fields,
                             static_cast<unsigned long long>(now), name);
            }
            else
                delete hotkey;
        }
        Vu1Trace *trace = g_vu1HotkeyTrace ? g_vu1HotkeyTrace : vu1Trace();
        if (!trace || !memory || dataSize != 0x4000u || codeSize != 0x4000u)
            return;
        const uint64_t tick = memory->gs().vsyncTick.load();
        if (tick < trace->first || tick >= trace->last)
        {
            if (tick >= trace->last && trace->file)
            {
                std::fclose(trace->file);
                trace->file = nullptr;
                std::fprintf(stderr, "[vu1-trace] %llu records, %llu skipped\n", static_cast<unsigned long long>(trace->records),
                             static_cast<unsigned long long>(trace->skipped));
                std::fflush(stderr);
            }
            return;
        }
        if (!trace->file)
            return;
        VU1InterpreterAccess::TraceState state;
        if (!VU1InterpreterAccess::traceCapture(vu, state))
        {
            ++trace->skipped;
            return;
        }
        const uint64_t generation = memory->getVU1CodeGeneration();
        if (trace->memory != memory || trace->generation != generation)
        {
            trace->memory = memory;
            trace->generation = generation;
            trace->imageHash = fnv1a64(vuCode, codeSize);
            char name[64];
            std::snprintf(name, sizeof(name), "vu1_%016llx.bin", static_cast<unsigned long long>(trace->imageHash));
            const std::filesystem::path path = trace->directory / name;
            std::error_code error;
            if (!std::filesystem::exists(path, error))
                if (FILE *file = std::fopen(path.string().c_str(), "wb"))
                {
                    std::fwrite(vuCode, 1, codeSize, file);
                    std::fclose(file);
                }
        }
        if (trace->previous.size() != dataSize)
            trace->previous.assign(dataSize, 0u);
        const uint32_t magic = 0x52543156u;
        std::fwrite(&magic, 4, 1, trace->file);
        std::fwrite(&maxCycles, 4, 1, trace->file);
        std::fwrite(&trace->imageHash, 8, 1, trace->file);
        std::fwrite(&tick, 8, 1, trace->file);
        std::fwrite(&state, sizeof(state), 1, trace->file);
        const uint32_t qwords = dataSize / 16u;
        for (uint32_t index = 0; index < qwords;)
        {
            if (std::memcmp(vuData + index * 16u, trace->previous.data() + index * 16u, 16u) == 0)
            {
                ++index;
                continue;
            }
            uint32_t end = index + 1u;
            while (end < qwords && end - index < 0xFFFFu &&
                   std::memcmp(vuData + end * 16u, trace->previous.data() + end * 16u, 16u) != 0)
                ++end;
            const uint16_t header[2] = {static_cast<uint16_t>(index), static_cast<uint16_t>(end - index)};
            std::fwrite(header, sizeof(header), 1, trace->file);
            std::fwrite(vuData + index * 16u, 16u, end - index, trace->file);
            index = end;
        }
        const uint16_t terminator[2] = {0xFFFFu, 0u};
        std::fwrite(terminator, sizeof(terminator), 1, trace->file);
        std::memcpy(trace->previous.data(), vuData, dataSize);
        ++trace->records;
    }

    bool vu1VerifyEnabled()
    {
        static const bool enabled = []
        {
            const char *value = std::getenv("PS2X_VU1_VERIFY");
            return value && *value && std::strcmp(value, "0") != 0;
        }();
        return enabled;
    }

    Vu1CompiledRegistry &vu1CompiledRegistry()
    {
        static Vu1CompiledRegistry registry = []
        {
            Vu1CompiledRegistry result;
            const char *value = std::getenv("PS2X_VU1_RECOMP");
            result.enabled = !(value && std::strcmp(value, "0") == 0);
            return result;
        }();
        return registry;
    }

    VU1InterpreterAccess::CompiledProgram lookupCompiledVu1Program(const uint8_t *vuCode, uint32_t codeSize, const PS2Memory *memory)
    {
        Vu1CompiledRegistry &registry = vu1CompiledRegistry();
        if (!registry.enabled || registry.programs.empty() || !memory)
            return nullptr;
        const uint64_t generation = memory->getVU1CodeGeneration();
        if (registry.memory != memory || registry.code != vuCode || registry.generation != generation)
        {
            registry.memory = memory;
            registry.code = vuCode;
            registry.generation = generation;
            registry.current = findCompiledVu1Image(registry, vuCode, codeSize);
        }
        return registry.current;
    }

    // VU0 micro mode, ahead-of-time compiled like VU1. The runtime backs the 4 KB VU0 code/data memories with 16 KB
    // (zero above 4 KB) and runs VU0 microprograms with the 16 KB sizes, so a VU0 image is captured, recompiled
    // (vu1_recomp, unchanged) and registered exactly like a VU1 image; it is found by its hash.
    // PS2X_VU0_CAPTURE=<dir> writes the images (vu1_<hash>.bin), PS2X_VU0_RECOMP=0 disables the compiled code and
    // PS2X_VU0_VERIFY=1 runs every call twice (compiled and interpreted) and reports differences.
    bool vu0VerifyEnabled()
    {
        static const bool enabled = []
        {
            const char *value = std::getenv("PS2X_VU0_VERIFY");
            return value && *value && std::strcmp(value, "0") != 0;
        }();
        return enabled;
    }

    VU1InterpreterAccess::CompiledProgram lookupCompiledVu0Program(const uint8_t *vuCode, uint32_t codeSize, const PS2Memory *memory)
    {
        static const bool enabled = []
        {
            const char *value = std::getenv("PS2X_VU0_RECOMP");
            return !(value && std::strcmp(value, "0") == 0);
        }();
        struct Cache
        {
            const PS2Memory *memory = nullptr;
            const uint8_t *code = nullptr;
            uint64_t generation = ~0ull;
            VU1InterpreterAccess::CompiledProgram program = nullptr;
        };
        static thread_local Cache cache;
        const auto &programs = vu1CompiledRegistry().programs;
        if (!enabled || programs.empty() || !memory || codeSize != VU1InterpreterAccess::kFastCodeSize)
            return nullptr;
        const uint64_t generation = memory->getVU0CodeGeneration();
        if (cache.memory != memory || cache.code != vuCode || cache.generation != generation)
        {
            cache.memory = memory;
            cache.code = vuCode;
            cache.generation = generation;
            // vu1_recomp emits a VU0 image twice: fast FMACs under its hash, exact FMACs under hash ^ "VU0EXACT".
            // PS2X_VU0_FAST=0 runs the exact one (older generated code only has the exact one, under the plain hash).
            static const bool exact = []
            {
                const char *value = std::getenv("PS2X_VU0_FAST");
                return value && std::strcmp(value, "0") == 0;
            }();
            constexpr uint64_t kVu0ExactTag = 0x5655304558414354ull; // same constant in ps2xTest/tools/vu1_recomp.cpp
            const uint64_t hash = fnv1a64(vuCode, codeSize);
            auto it = exact ? programs.find(hash ^ kVu0ExactTag) : programs.end();
            if (it == programs.end())
                it = programs.find(hash);
            cache.program = it == programs.end() ? nullptr : it->second;
        }
        return cache.program;
    }

    void captureVu0Program(const uint8_t *vuCode, uint32_t codeSize, const PS2Memory *memory)
    {
        static const std::filesystem::path directory = []
        {
            const char *value = std::getenv("PS2X_VU0_CAPTURE");
            std::filesystem::path path = value && *value ? value : "";
            if (!path.empty())
            {
                std::error_code error;
                std::filesystem::create_directories(path, error);
            }
            return path;
        }();
        static thread_local uint64_t lastGeneration = ~0ull;
        if (directory.empty() || !memory || codeSize != VU1InterpreterAccess::kFastCodeSize)
            return;
        const uint64_t generation = memory->getVU0CodeGeneration();
        if (generation == lastGeneration)
            return;
        lastGeneration = generation;
        char name[64];
        std::snprintf(name, sizeof(name), "vu1_%016llx.bin", static_cast<unsigned long long>(fnv1a64(vuCode, codeSize)));
        const std::filesystem::path path = directory / name;
        std::error_code error;
        if (!std::filesystem::exists(path, error))
        {
            if (FILE *file = std::fopen(path.string().c_str(), "wb"))
            {
                std::fwrite(vuCode, 1, codeSize, file);
                std::fclose(file);
            }
        }
    }

    // interpreted.txt: per image, the runs that interpreted pairs and those pairs (every 10,000 runs and at an image's
    // first such run, so an image that interpreted once is listed even if the game stops before the next write).
    void writeInterpretedCounts(const Vu1ProgramCapture *capture)
    {
        if (FILE *file = std::fopen((capture->directory / "interpreted.txt").string().c_str(), "w"))
        {
            std::fprintf(file, "calls %llu\n", static_cast<unsigned long long>(capture->calls));
            for (const auto &[image, count] : capture->interpreted)
                std::fprintf(file, "%016llx runs %llu pairs %llu\n", static_cast<unsigned long long>(image),
                             static_cast<unsigned long long>(count.first), static_cast<unsigned long long>(count.second));
            std::fclose(file);
        }
    }

    void captureVu1Program(const uint8_t *vuCode, uint32_t codeSize, const PS2Memory *memory, uint32_t pc)
    {
        Vu1ProgramCapture *capture = vu1ProgramCapture();
        if (!capture || !memory)
            return;
        const uint64_t generation = memory->getVU1CodeGeneration();
        if (capture->memory != memory || capture->generation != generation)
        {
            capture->memory = memory;
            capture->generation = generation;
            capture->imageHash = fnv1a64(vuCode, codeSize);
            const auto known = capture->stored.find(capture->imageHash);
            if (known != capture->stored.end())
                capture->pending = !known->second;
            else
            {
                char name[64];
                std::snprintf(name, sizeof(name), "vu1_%016llx.bin", static_cast<unsigned long long>(capture->imageHash));
                std::error_code error;
                capture->pending = !std::filesystem::exists(capture->directory / name, error);
                capture->stored.emplace(capture->imageHash, !capture->pending);
            }
        }
        capture->interpretedBefore = vu1InterpretedPairs;
        capture->variantBefore = vu1VariantRuns;
        const uint64_t key = (capture->imageHash & ~0x3FFFull) ^ pc;
        if (capture->entryCalls[key]++ == 0u)
        {
            if (FILE *file = std::fopen((capture->directory / "entries.txt").string().c_str(), "a"))
            {
                std::fprintf(file, "%016llx %04x\n", static_cast<unsigned long long>(capture->imageHash), pc);
                std::fclose(file);
            }
        }
        if (++capture->calls % 100000u == 0u)
        {
            if (FILE *file = std::fopen((capture->directory / "calls.txt").string().c_str(), "w"))
            {
                std::fprintf(file, "calls %llu entries %zu\n", static_cast<unsigned long long>(capture->calls), capture->entryCalls.size());
                std::fclose(file);
            }
        }
        if (capture->calls % 10000u == 0u && !capture->interpreted.empty())
            writeInterpretedCounts(capture);
    }

    // The entry pc of the VU1 run in progress (VU1Interpreter::run), for reports.
    thread_local uint32_t vu1RunEntry = 0u;

    // A VU1 run reached a reserved instruction (it stops there): which image and entry, once per pair of them, and the
    // image into the capture directory (PS2X_VU1_CAPTURE) so that it can be looked at.
    void noteVu1ReservedRun(const uint8_t *vuCode, uint32_t codeSize, uint32_t pc)
    {
        static std::mutex mutex;
        static std::vector<std::pair<uint64_t, uint32_t>> reported;
        const uint64_t hash = fnv1a64(vuCode, codeSize);
        std::lock_guard<std::mutex> lock(mutex);
        const std::pair<uint64_t, uint32_t> key{hash, (vu1RunEntry << 16) | pc};
        if (std::find(reported.begin(), reported.end(), key) != reported.end() || reported.size() > 64u)
            return;
        reported.push_back(key);
        std::fprintf(stderr, "[vu1] reserved instruction in image %016llx at pc 0x%04x, run entered at 0x%04x\n",
                     static_cast<unsigned long long>(hash), pc, vu1RunEntry);
        if (Vu1ProgramCapture *capture = vu1ProgramCapture())
        {
            char name[64];
            std::snprintf(name, sizeof(name), "vu1_%016llx.bin", static_cast<unsigned long long>(hash));
            std::error_code error;
            if (!std::filesystem::exists(capture->directory / name, error))
                if (FILE *file = std::fopen((capture->directory / name).string().c_str(), "wb"))
                {
                    std::fwrite(vuCode, 1, codeSize, file);
                    std::fclose(file);
                }
        }
    }

    // After a VU1 run: the image goes into the capture directory once a run of it interpreted code, i.e. no compiled
    // image held it, or only a variant whose differing code the run reached (a variant that never runs its
    // differing code needs no code of its own).
    void finishVu1Capture(const uint8_t *vuCode, uint32_t codeSize)
    {
        Vu1ProgramCapture *capture = vu1ProgramCapture();
        if (!capture || !vuCode ||
            (vu1InterpretedPairs == capture->interpretedBefore && vu1VariantRuns == capture->variantBefore))
            return;
        auto &interpreted = capture->interpreted[capture->imageHash];
        interpreted.second += vu1InterpretedPairs - capture->interpretedBefore;
        if (++interpreted.first == 1u)
            writeInterpretedCounts(capture);
        if (!capture->pending)
            return;
        capture->pending = false;
        if (capture->written >= kVu1CaptureMaxImages)
        {
            if (capture->written++ == kVu1CaptureMaxImages)
                std::fprintf(stderr, "[vu1] capture: %u images written, the most one run writes; later images are left out\n",
                             kVu1CaptureMaxImages);
            return;
        }
        char name[64];
        std::snprintf(name, sizeof(name), "vu1_%016llx.bin", static_cast<unsigned long long>(capture->imageHash));
        if (FILE *file = std::fopen((capture->directory / name).string().c_str(), "wb"))
        {
            const bool written = std::fwrite(vuCode, 1, codeSize, file) == codeSize;
            if (std::fclose(file) == 0 && written)
            {
                capture->stored[capture->imageHash] = true;
                ++capture->written;
            }
        }
    }
}

// PS2X_VU1_GPU=verify (src/render/vu1/vu1_verify.cpp, finding 016): an observer the game registers sees each VU1 run
// before it (phase 0) and after it (1: the program ended, 2: the cycle budget ran out); the run itself is unchanged.
using Vu1RunObserver = void (*)(VU1Interpreter &vu, const uint8_t *code, const uint8_t *data, uint32_t dataSize,
                                PS2Memory *memory, uint32_t maxCycles, bool compiled, int phase);
static std::atomic<Vu1RunObserver> g_vu1RunObserver{nullptr};

void ps2xSetVu1RunObserver(Vu1RunObserver observer)
{
    g_vu1RunObserver.store(observer, std::memory_order_release);
}

void VU1Interpreter::addVfRead(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (lanes == 0u)
        return;
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
        {
            usage.vfRead[index].lanes |= lanes;
            return;
        }
    }
    if (usage.vfReadCount < usage.vfRead.size())
        usage.vfRead[usage.vfReadCount++] = {reg, lanes};
}

void VU1Interpreter::addVfWrite(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (reg == 0u || lanes == 0u)
        return;
    if (usage.vfWrite.reg == 0u)
        usage.vfWrite = {reg, lanes};
    else if (usage.vfWrite.reg == reg)
        usage.vfWrite.lanes |= lanes;
}

uint8_t VU1Interpreter::vfReadLanes(const InstructionUsage &usage, uint8_t reg)
{
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
            return usage.vfRead[index].lanes;
    }
    return 0u;
}

VU1Interpreter::VU1Interpreter(Unit unit)
    : m_unit(unit)
{
    reset();
}

void VU1Interpreter::resetScheduler()
{
    std::memset(m_flagPipeline.data(), 0, sizeof(m_flagPipeline));
    std::memset(&m_fdiv, 0, sizeof(m_fdiv));
    std::memset(m_efu.data(), 0, sizeof(m_efu));
    std::memset(m_storePipeline.data(), 0, sizeof(m_storePipeline));
    std::memset(m_vfWritePipeline.data(), 0, sizeof(m_vfWritePipeline));
    std::memset(m_viWritePipeline.data(), 0, sizeof(m_viWritePipeline));
    std::memset(m_accWritePipeline.data(), 0, sizeof(m_accWritePipeline));
    m_flagValid = 0u;
    m_storeValid = 0u;
    m_vfWriteValid = 0u;
    m_viWriteValid = 0u;
    m_accWriteValid = 0u;
    m_nextCommitCycle = std::numeric_limits<uint64_t>::max();
    resetXgkick();
    std::memset(m_vfReady.data(), 0, sizeof(m_vfReady));
    std::memset(m_viReady.data(), 0, sizeof(m_viReady));
    std::memset(m_accReady.data(), 0, sizeof(m_accReady));
    std::memset(m_vfLatestWrite.data(), 0, sizeof(m_vfLatestWrite));
    std::memset(m_viLatestWrite.data(), 0, sizeof(m_viLatestWrite));
    std::memset(m_accLatestWrite.data(), 0, sizeof(m_accLatestWrite));
    m_nextWriteSequence = 0;
    m_efuResourceReady = 0;
    m_workingClip = m_state.clip;
    m_viBranchBackupValue = 0;
    m_viBranchBackupReg = 0;
    m_viBranchBackupValid = false;
    m_stopRequested = false;
    m_pendingHaltD = false;
    m_pendingHaltT = false;
}

void VU1Interpreter::reset()
{
    std::memset(&m_state, 0, sizeof(m_state));
    m_state.vf[0][3] = 1.0f;
    m_state.q = 1.0f;
    m_state.r = 0x3F800000u;
    m_cycle = 0;
    resetScheduler();
    if (m_unit == Unit::VU1)
        vu1NormShadow.valid = false;
    else
        vu0NormShadow.valid = false;
}

// See VU1InterpreterAccess::resetStateOnly, which also invalidates this unit's normalized-register shadow like reset().
void ps2xVuResetStateForExecute(VU1Interpreter &vu)
{
    VU1InterpreterAccess::resetStateOnly(vu);
}

// PS2X_VU0_LEAN (ps2_runtime.cpp, executeVU0Microprogram): see VU1InterpreterAccess::loadVu0Registers/executeVu0Lean.
void ps2xVu0LoadRegisters(VU1Interpreter &vu, const __m128 *vf, __m128 acc)
{
    VU1InterpreterAccess::loadVu0Registers(vu, vf, acc);
}

void ps2xVu0ExecuteLean(VU1Interpreter &vu, uint8_t *vuCode, uint32_t codeSize, uint8_t *vuData, uint32_t dataSize, GS &gs,
                        PS2Memory *memory, uint32_t startPC, uint32_t itop, uint32_t maxCycles)
{
    VU1InterpreterAccess::executeVu0Lean(vu, vuCode, codeSize, vuData, dataSize, gs, memory, startPC, itop, maxCycles);
}

bool VU1Interpreter::pipelinesPending() const
{
    if (m_fdiv.valid || m_xgkick.active)
        return true;
    for (const ScalarPipelineEntry &entry : m_efu)
        if (entry.valid)
            return true;
    return (m_flagValid | m_storeValid | m_vfWriteValid | m_viWriteValid | m_accWriteValid) != 0u;
}

void VU1Interpreter::flushPipelines()
{
    while (pipelinesPending())
    {
        if (!m_xgkick.active && m_nextCommitCycle != std::numeric_limits<uint64_t>::max() &&
            m_nextCommitCycle > m_cycle + 1u)
        {
            m_cycle = m_nextCommitCycle - 1u;
        }
        advanceOneCycle();
    }
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeUpperUsage(uint32_t upper) const
{
    InstructionUsage usage;
    usage.pipeline = PipelineFmac;
    usage.latency = kFmacLatency;

    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t dest = DEST(upper);
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);
    const uint8_t fd = FD(upper);

    if (op <= 0x2Fu)
    {
        addVfRead(usage, fs, dest);
        addVfWrite(usage, fd, dest);
        if (op <= 0x1Bu)
            addVfRead(usage, ft, laneForComponent(op & 3u));
        else if (op >= 0x28u)
            addVfRead(usage, ft, op == 0x2Eu ? 0xEu : dest);
        if (op == 0x08u || op == 0x09u || op == 0x0Au || op == 0x0Bu ||
            op == 0x0Cu || op == 0x0Du || op == 0x0Eu || op == 0x0Fu ||
            op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
            op == 0x29u || op == 0x2Du || op == 0x2Eu)
        {
            usage.accRead = dest;
        }
        return usage;
    }

    if (op >= 0x3Cu)
    {
        const uint8_t special = static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu));
        const bool writesAcc =
            special <= 0x0Fu ||
            (special >= 0x18u && special <= 0x1Cu) ||
            special == 0x1Eu ||
            (special >= 0x20u && special <= 0x2Au) ||
            (special >= 0x2Cu && special <= 0x2Eu);
        if (writesAcc)
        {
            addVfRead(usage, fs, dest);
            if (special <= 0x1Bu)
                addVfRead(usage, ft, laneForComponent(special & 3u));
            else if ((special >= 0x28u && special <= 0x2Eu))
                addVfRead(usage, ft, special == 0x2Eu ? 0xEu : dest);
            usage.accWrite = dest;
            if ((special >= 0x08u && special <= 0x0Fu) ||
                special == 0x21u || special == 0x23u || special == 0x25u ||
                special == 0x27u || special == 0x29u || special == 0x2Du)
            {
                usage.accRead = dest;
            }
        }
        else if (special >= 0x10u && special <= 0x17u)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Du)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Fu)
        {
            addVfRead(usage, fs, 0xEu);
            addVfRead(usage, ft, 0x1u);
            usage.writesClip = true;
        }
        else if (special != 0x2Fu && special != 0x30u)
        {
            usage.reserved = true;
        }
        return usage;
    }

    usage.reserved = true;
    return usage;
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeLowerUsage(uint32_t lower) const
{
    InstructionUsage usage;
    if (lower == 0u || lower == 0x8000033Cu)
        return usage;

    const uint8_t opHi = static_cast<uint8_t>((lower >> 25) & 0x7Fu);
    const uint8_t vfT = FT(lower);
    const uint8_t vfS = FS(lower);
    const uint8_t viT = VIT(lower);
    const uint8_t viS = VIS(lower);
    const uint8_t viD = VID(lower);
    const uint8_t dest = DEST(lower);
    auto readVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viRead |= static_cast<uint16_t>(1u << reg);
    };
    auto writeVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viWrite |= static_cast<uint16_t>(1u << reg);
    };

    switch (opHi)
    {
    case 0x00:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        return usage;
    case 0x01:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viT);
        addVfRead(usage, vfS, dest);
        return usage;
    case 0x04:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x05:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x08:
    case 0x09:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x10:
    case 0x12:
    case 0x13:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(1u);
        return usage;
    case 0x11:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        usage.writesClip = true;
        return usage;
    case 0x14:
    case 0x16:
    case 0x17:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x15:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        return usage;
    case 0x18:
    case 0x1A:
    case 0x1B:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x1C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(viT);
        return usage;
    case 0x20:
        usage.pipeline = PipelineBranch;
        return usage;
    case 0x21:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x24:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x25:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x28:
    case 0x29:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x2C:
    case 0x2D:
    case 0x2E:
    case 0x2F:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x40:
        break;
    default:
        usage.reserved = true;
        return usage;
    }

    const uint8_t direct = static_cast<uint8_t>(lower & 0x3Fu);
    if (direct == 0x30u || direct == 0x31u || direct == 0x34u || direct == 0x35u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        readVi(viT);
        writeVi(viD);
        return usage;
    }
    if (direct == 0x32u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    }
    if (direct < 0x3Cu)
    {
        usage.reserved = true;
        return usage;
    }

    const uint8_t special = static_cast<uint8_t>((lower & 3u) | ((lower >> 4) & 0x7Cu));
    switch (special)
    {
    case 0x30:
    case 0x31:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfRead(usage, vfS, special == 0x31u ? 0xFu : dest);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x34:
    case 0x36:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        usage.viLatency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x35:
    case 0x37:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viT);
        writeVi(viT);
        addVfRead(usage, vfS, dest);
        break;
    case 0x38:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x39:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3A:
        usage.pipeline = PipelineFdiv;
        usage.latency = 13u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3B:
        usage.pipeline = PipelineFdiv;
        usage.waitQ = true;
        break;
    case 0x3C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        writeVi(viT);
        break;
    case 0x3D:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x3E:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        break;
    case 0x3F:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        break;
    case 0x40:
    case 0x41:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x42:
    case 0x43:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x64:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x68:
    case 0x69:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        break;
    case 0x6C:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineXgkick;
        usage.latency = 2u;
        readVi(viS);
        break;
    case 0x70:
    case 0x71:
    case 0x72:
    case 0x73:
    case 0x74:
    case 0x75:
    case 0x76:
    case 0x77:
    case 0x78:
    case 0x79:
    case 0x7A:
    case 0x7C:
    case 0x7D:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        switch (special)
        {
        case 0x70:
            usage.latency = 11u;
            break;
        case 0x71:
        case 0x72:
        case 0x77:
            usage.latency = 18u;
            break;
        case 0x73:
            usage.latency = 24u;
            break;
        case 0x74:
        case 0x75:
        case 0x7C:
            usage.latency = 54u;
            break;
        case 0x76:
        case 0x78:
        case 0x7A:
            usage.latency = 12u;
            break;
        case 0x79:
            usage.latency = 29u;
            break;
        case 0x7D:
            usage.latency = 44u;
            break;
        default:
            break;
        }
        if (special >= 0x70u && special <= 0x73u)
            addVfRead(usage, vfS, 0xEu);
        else if (special == 0x74u)
            addVfRead(usage, vfS, 0xCu);
        else if (special == 0x75u)
            addVfRead(usage, vfS, 0xAu);
        else if (special == 0x76u)
            addVfRead(usage, vfS, 0xFu);
        else
            addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x7B:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        usage.waitP = true;
        break;
    default:
        usage.reserved = true;
        break;
    }
    return usage;
}

VU1Interpreter::DecodedInstructionPair VU1Interpreter::decodeInstructionPair(const uint8_t *vuCode, uint32_t pc) const
{
    DecodedInstructionPair decoded;
    std::memcpy(&decoded.lower, vuCode + pc, sizeof(decoded.lower));
    std::memcpy(&decoded.upper, vuCode + pc + sizeof(decoded.lower), sizeof(decoded.upper));
    decoded.iBit = (decoded.upper & 0x80000000u) != 0u;
    decoded.eBit = (decoded.upper & 0x40000000u) != 0u;
    decoded.mBit = (decoded.upper & 0x20000000u) != 0u;
    decoded.dBit = (decoded.upper & 0x10000000u) != 0u;
    decoded.tBit = (decoded.upper & 0x08000000u) != 0u;
    decoded.upperUsage = decodeUpperUsage(decoded.upper);
    if (!decoded.iBit)
        decoded.lowerUsage = decodeLowerUsage(decoded.lower);

    const uint8_t upperWriteReg = decoded.upperUsage.vfWrite.reg;
    if (upperWriteReg != 0u && (vfReadLanes(decoded.lowerUsage, upperWriteReg) != 0u || decoded.lowerUsage.vfWrite.reg == upperWriteReg))
    {
        decoded.upperVfShadowReg = upperWriteReg;
        if (decoded.lowerUsage.vfWrite.reg == upperWriteReg)
            decoded.suppressedLowerVf = upperWriteReg;
    }
    return decoded;
}

void VU1Interpreter::rebuildDecodedCodeCache(const uint8_t *vuCode, uint32_t codeSize,
                                             const PS2Memory *memory, uint64_t generation)
{
    const uint32_t pairCount = std::min<uint32_t>(codeSize / 8u, kMaxDecodedPairs);
    for (uint32_t i = 0; i < pairCount; ++i)
        m_decodedCodeCache[i] = decodeInstructionPair(vuCode, i * 8u);

    m_cachedVuCode = vuCode;
    m_cachedMemory = memory;
    m_cachedCodeSize = codeSize;
    m_cachedCodeGeneration = generation;
    m_decodedCodeCacheValid = true;
}

const VU1Interpreter::DecodedInstructionPair &VU1Interpreter::getDecodedInstructionPairForPc(
    const uint8_t *vuCode, uint32_t codeSize, PS2Memory *memory, uint32_t pc)
{
    if ((pc & 7u) != 0u)
    {
        m_fallbackDecoded = decodeInstructionPair(vuCode, pc);
        return m_fallbackDecoded;
    }

    const bool trackedVu1Code = memory != nullptr &&
                                ((m_unit == Unit::VU1 && vuCode == memory->getVU1Code()) ||
                                 (m_unit == Unit::VU0 && vuCode == memory->getVU0Code()));
    if (!trackedVu1Code)
    {
        m_fallbackDecoded = decodeInstructionPair(vuCode, pc);
        return m_fallbackDecoded;
    }

    const uint64_t generation = m_unit == Unit::VU1 ? memory->getVU1CodeGeneration() : memory->getVU0CodeGeneration();
    if (!m_decodedCodeCacheValid ||
        m_cachedVuCode != vuCode ||
        m_cachedMemory != memory ||
        m_cachedCodeSize != codeSize ||
        m_cachedCodeGeneration != generation)
    {
        rebuildDecodedCodeCache(vuCode, codeSize, memory, generation);
    }
    const uint32_t pairIndex = pc / 8u;
    if (pairIndex >= kMaxDecodedPairs)
    {
        m_fallbackDecoded = decodeInstructionPair(vuCode, pc);
        return m_fallbackDecoded;
    }
    return m_decodedCodeCache[pairIndex];
}

void VU1Interpreter::reportReservedInstruction(bool upper, uint32_t instruction)
{
    RUNTIME_ERROR(
        "[VU" << (m_unit == Unit::VU1 ? "1" : "0")
              << " reserved " << (upper ? "upper" : "lower")
              << "] cycle=" << m_cycle
              << " pc=0x" << std::hex << m_state.pc
              << " instruction=0x" << instruction
              << std::dec << '\n');
    m_stopRequested = true;
}

void VU1Interpreter::execute(uint8_t *vuCode, uint32_t codeSize,
                             uint8_t *vuData, uint32_t dataSize,
                             GS &gs, PS2Memory *memory,
                             uint32_t startPC, uint32_t top, uint32_t itop,
                             uint32_t maxCycles)
{
    resetScheduler();
    m_state.pc = startPC & microAddressMask();
    m_state.ebit = false;
    m_state.haltAfterDelaySlot = false;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    m_state.top = top;
    m_state.itop = itop;
    m_state.branchPending = false;
    m_state.branchTarget = 0;
    m_state.branchDelay = 0;
    m_state.vf[0][0] = 0.0f;
    m_state.vf[0][1] = 0.0f;
    m_state.vf[0][2] = 0.0f;
    m_state.vf[0][3] = 1.0f;
    run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
}

void VU1Interpreter::resume(uint8_t *vuCode, uint32_t codeSize,
                            uint8_t *vuData, uint32_t dataSize,
                            GS &gs, PS2Memory *memory,
                            uint32_t top, uint32_t itop, uint32_t maxCycles)
{
    m_state.top = top;
    m_state.itop = itop;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
}

void VU1Interpreter::run(uint8_t *vuCode, uint32_t codeSize,
                         uint8_t *vuData, uint32_t dataSize,
                         GS &gs, PS2Memory *memory, uint32_t maxCycles)
{
    struct CaptureAfterRun
    {
        const uint8_t *code;
        uint32_t size;
        ~CaptureAfterRun() { finishVu1Capture(code, size); }
    } captureAfterRun{m_unit == Unit::VU1 ? vuCode : nullptr, codeSize};
    if (m_unit == Unit::VU1)
    {
        vu1RunEntry = m_state.pc;
        captureVu1Program(vuCode, codeSize, memory, m_state.pc);
        traceVu1Run(*this, vuCode, codeSize, vuData, dataSize, memory, maxCycles);
        if (const Vu1RunObserver observer = g_vu1RunObserver.load(std::memory_order_acquire);
            observer && codeSize == 0x4000u && dataSize == 0x4000u)
        {
            const bool compiled = lookupCompiledVu1Program(vuCode, codeSize, memory) != nullptr;
            // Level B (PS2X_LEVELB=1 only, default off): the observer may take the run for the GPU (skip.take:
            // the run is not executed; its learned cycle count and end pc stand in for it) or ask for its XGKICK
            // packets (skip.capture: forwarded as always, and kept for the observer's phase 1 / 2 check).
            toa_lbgpu::VuSkip &skip = toa_lbgpu::t_skip;
            skip.cycleStart = m_cycle;
            skip.take = false;
            skip.capture = false;
            observer(*this, vuCode, vuData, dataSize, memory, maxCycles, compiled, 0);
            if (skip.take)
            {
                skip.take = false;
                if (skip.exact)
                {
                    // debug (PS2X_LEVELB_EXACT=1): the run's own cycle count and end pc from a throwaway copy of the VU and
                    // its memory, packets dropped; this VU's registers and memory stay as a skip leaves them
                    static thread_local std::unique_ptr<VU1Interpreter> shadow;
                    static thread_local std::vector<uint8_t> shadowData;
                    if (!shadow)
                        shadow = std::make_unique<VU1Interpreter>(Unit::VU1);
                    *shadow = *this;
                    shadowData.assign(vuData, vuData + dataSize);
                    vu1_impl::Vu1PacketSink drop;
                    drop.forward = false;
                    vu1_impl::packetSink = &drop;
                    VU1InterpreterAccess::runLoop(*shadow, vuCode, codeSize, shadowData.data(), dataSize, gs, memory, maxCycles, true);
                    vu1_impl::packetSink = nullptr;
                    skip.cycles = shadow->m_cycle - m_cycle;
                    skip.endPc = shadow->m_state.pc;
                }
                m_cycle += skip.cycles;
                m_state.cycles = m_cycle;
                m_state.pc = skip.endPc;
                observer(*this, vuCode, vuData, dataSize, memory, maxCycles, compiled, 3);
                return;
            }
            vu1_impl::Vu1PacketSink sink;
            if (skip.capture)
                vu1_impl::packetSink = &sink; // forward stays true: the GS gets every packet as before
            const bool ended = VU1InterpreterAccess::runLoop(*this, vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles, true);
            if (skip.capture)
            {
                vu1_impl::packetSink = nullptr;
                skip.packets = &sink.packets;
            }
            observer(*this, vuCode, vuData, dataSize, memory, maxCycles, compiled, ended ? 1 : 2);
            skip.packets = nullptr;
            skip.capture = false;
            return;
        }
        if (vu1VerifyEnabled() && lookupCompiledVu1Program(vuCode, codeSize, memory))
        {
            VU1InterpreterAccess::runVerified(*this, vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
            return;
        }
        if (vu1NativeVerifyEnabled() || vu1VariantVerifyEnabled())
        {
            // The run that counts with runFirst; a copy with runSecond, its GS packets kept back. What later code can
            // observe is compared: registers, VU memory, packets.
            const auto verifyRuns = [&](const char *tag, Vu1VerifyCounts &counts, auto &&runFirst, auto &&runSecond)
            {
                static thread_local std::unique_ptr<VU1Interpreter> shadow;
                static thread_local std::vector<uint8_t> shadowData;
                if (!shadow)
                    shadow = std::make_unique<VU1Interpreter>(Unit::VU1);
                *shadow = *this;
                shadowData.assign(vuData, vuData + dataSize);
                const uint32_t startPc = m_state.pc;
                const uint64_t startCycle = m_cycle;
                vu1_impl::Vu1PacketSink realSink;
                realSink.forward = true;
                vu1_impl::packetSink = &realSink;
                const bool realEnded = runFirst(*this, vuData);
                vu1_impl::Vu1PacketSink shadowSink;
                shadowSink.forward = false;
                vu1_impl::packetSink = &shadowSink;
                const bool shadowEnded = runSecond(*shadow, shadowData.data());
                vu1_impl::packetSink = nullptr;

                std::string diff;
                const auto note = [&diff](const std::string &text)
                {
                    if (diff.size() < 1200u)
                        diff += " " + text;
                };
                // Words equal, or both a NaN pattern: the payload a NaN operand leaves depends on the operand order the
                // compiler chose at each FMAC's call site (fmacExact keeps the SSE result in NaN lanes), the compiled
                // code's included, so it is not compared.
                const auto sameWords = [](const void *x, const void *y, size_t bytes)
                {
                    for (size_t i = 0; i + 4u <= bytes; i += 4u)
                    {
                        uint32_t u = 0u, v = 0u;
                        std::memcpy(&u, static_cast<const uint8_t *>(x) + i, 4u);
                        std::memcpy(&v, static_cast<const uint8_t *>(y) + i, 4u);
                        const bool nanU = (u & 0x7F800000u) == 0x7F800000u && (u & 0x007FFFFFu) != 0u;
                        const bool nanV = (v & 0x7F800000u) == 0x7F800000u && (v & 0x007FFFFFu) != 0u;
                        if (u != v && !(nanU && nanV))
                            return false;
                    }
                    return true;
                };
                const VU1State a = VU1InterpreterAccess::effectiveState(*this);
                const VU1State b = VU1InterpreterAccess::effectiveState(*shadow);
                for (uint32_t reg = 0; reg < 32u; ++reg)
                    if (!sameWords(a.vf[reg], b.vf[reg], 16u))
                    {
                        uint32_t x[4], y[4];
                        std::memcpy(x, a.vf[reg], 16u);
                        std::memcpy(y, b.vf[reg], 16u);
                        char text[120];
                        std::snprintf(text, sizeof(text), "vf%u=%08x,%08x,%08x,%08x/%08x,%08x,%08x,%08x", reg, x[0], x[1], x[2], x[3],
                                      y[0], y[1], y[2], y[3]);
                        note(text);
                    }
                for (uint32_t reg = 0; reg < 16u; ++reg)
                    if (a.vi[reg] != b.vi[reg])
                        note("vi" + std::to_string(reg) + "=" + std::to_string(a.vi[reg]) + "/" + std::to_string(b.vi[reg]));
                if (!sameWords(a.acc, b.acc, 16u))
                    note("acc");
                if (std::memcmp(&a.q, &b.q, sizeof(a.q)) != 0)
                    note("q");
                if (a.clip != b.clip)
                {
                    char text[40];
                    std::snprintf(text, sizeof(text), "clip=%06x/%06x", static_cast<unsigned>(a.clip), static_cast<unsigned>(b.clip));
                    note(text);
                }
                if (a.pc != b.pc || realEnded != shadowEnded)
                    note("pc=" + std::to_string(a.pc) + "/" + std::to_string(b.pc));
                for (uint32_t offset = 0; offset < dataSize; offset += 16u)
                    if (!sameWords(vuData + offset, shadowData.data() + offset, 16u))
                    {
                        char text[24];
                        std::snprintf(text, sizeof(text), "mem@%04x", offset);
                        note(text);
                        break;
                    }
                if (realSink.packets.size() != shadowSink.packets.size())
                    note("packets=" + std::to_string(realSink.packets.size()) + "/" + std::to_string(shadowSink.packets.size()));
                else
                    for (size_t p = 0; p < realSink.packets.size(); ++p)
                        if (realSink.packets[p].size() != shadowSink.packets[p].size() ||
                            !sameWords(realSink.packets[p].data(), shadowSink.packets[p].data(), realSink.packets[p].size()))
                        {
                            const auto &x = realSink.packets[p];
                            const auto &y = shadowSink.packets[p];
                            size_t at = 0;
                            while (at < x.size() && at < y.size() && x[at] == y[at])
                                ++at;
                            note("packet" + std::to_string(p) + "@" + std::to_string(at) + " size " + std::to_string(x.size()) + "/" +
                                 std::to_string(y.size()));
                            break;
                        }
                ++counts.runs;
                counts.cycleDelta += static_cast<int64_t>(m_cycle - startCycle) - static_cast<int64_t>(shadow->m_cycle - startCycle);
                if (!diff.empty() && (++counts.mismatches <= 20u || counts.mismatches % 1000u == 0u))
                    std::fprintf(stderr, "[%s] mismatch #%llu run %llu image %016llx entry %04x:%s\n", tag,
                                 static_cast<unsigned long long>(counts.mismatches), static_cast<unsigned long long>(counts.runs),
                                 static_cast<unsigned long long>(fnv1a64(vuCode, codeSize)), startPc, diff.c_str());
                if (counts.runs % 2000u == 0u)
                    std::fprintf(stderr, "[%s] %llu runs checked, %llu differ; the first runs %.1f VU cycles longer on average\n", tag,
                                 static_cast<unsigned long long>(counts.runs), static_cast<unsigned long long>(counts.mismatches),
                                 static_cast<double>(counts.cycleDelta) / static_cast<double>(counts.runs));
            };
            const auto program = lookupCompiledVu1Program(vuCode, codeSize, memory);
            Vu1CompiledRegistry &registry = vu1CompiledRegistry();
            const auto plain = registry.currentNoNative;
            const Vu1ImageCacheEntry *variant = registry.currentVerify;
            const auto runWith = [&](VU1InterpreterAccess::CompiledProgram with)
            {
                return [&, with](VU1Interpreter &vu, uint8_t *data)
                { return VU1InterpreterAccess::runLoopWith(vu, vuCode, codeSize, data, dataSize, gs, memory, maxCycles, with); };
            };
            // PS2X_VU1_NATIVE_VERIFY: with the native routines, against the compiled code alone.
            if (vu1NativeVerifyEnabled() && program && plain && program != plain)
            {
                static Vu1VerifyCounts counts;
                verifyRuns("vu1-native", counts, runWith(program), runWith(plain));
                return;
            }
            // PS2X_VU1_VARIANT_VERIFY: with the image's own compiled code, against the image run as a variant of the
            // others, which runLoopWith takes from the registry's current image.
            if (vu1VariantVerifyEnabled() && program && variant)
            {
                static Vu1VerifyCounts counts;
                verifyRuns("vu1-variant", counts, runWith(program), [&](VU1Interpreter &vu, uint8_t *data)
                {
                    const auto current = registry.current;
                    const auto currentNoNative = registry.currentNoNative;
                    const auto currentVariant = registry.currentVariant;
                    registry.current = variant->program;
                    registry.currentNoNative = variant->noNative;
                    registry.currentVariant = variant;
                    const bool ended = VU1InterpreterAccess::runLoopWith(vu, vuCode, codeSize, data, dataSize, gs, memory, maxCycles,
                                                                         variant->program);
                    registry.current = current;
                    registry.currentNoNative = currentNoNative;
                    registry.currentVariant = currentVariant;
                    return ended;
                });
                return;
            }
        }
        if (Vu1ProgramStats *stats = vu1ProgramStats())
        {
            const uint32_t pc = m_state.pc;
            uint32_t key = 0u;
            if (const int32_t offset = vu1StatsKeyOffset(); offset >= 0 && static_cast<uint32_t>(offset) + 4u <= dataSize)
                std::memcpy(&key, vuData + offset, sizeof(key));
            const uint64_t cycleBefore = m_cycle;
            const bool compiled = lookupCompiledVu1Program(vuCode, codeSize, memory) != nullptr;
            const Vu1ImageCacheEntry *variant = vu1CompiledRegistry().currentVariant;
            const uint64_t base = compiled && variant ? variant->candidates[0].hash : 0u;
            const auto start = std::chrono::steady_clock::now();
            VU1InterpreterAccess::runLoop(*this, vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles, true);
            recordVu1Run(*stats, vuCode, codeSize, memory, pc, key, compiled, base, m_cycle - cycleBefore, start);
            return;
        }
    }
    else
    {
        captureVu0Program(vuCode, codeSize, memory);
        if (vu0VerifyEnabled())
        {
            if (const auto compiled = lookupCompiledVu0Program(vuCode, codeSize, memory))
            {
                VU1InterpreterAccess::runVerifiedWith(*this, vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles, compiled, true);
                return;
            }
        }
    }
    VU1InterpreterAccess::runLoop(*this, vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles, true);
}

bool VU1InterpreterAccess::runLoop(VU1Interpreter &vu, uint8_t *vuCode, uint32_t codeSize, uint8_t *vuData, uint32_t dataSize,
                                   GS &gs, PS2Memory *memory, uint32_t maxCycles, bool allowCompiled)
{
    const CompiledProgram compiled =
        !allowCompiled ? nullptr
        : vu.m_unit == VU1Interpreter::Unit::VU1 ? lookupCompiledVu1Program(vuCode, codeSize, memory)
                                                  : lookupCompiledVu0Program(vuCode, codeSize, memory);
    return runLoopWith(vu, vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles, compiled);
}

bool VU1InterpreterAccess::runLoopWith(VU1Interpreter &vu, uint8_t *vuCode, uint32_t codeSize, uint8_t *vuData, uint32_t dataSize,
                                       GS &gs, PS2Memory *memory, uint32_t maxCycles, CompiledProgram compiled)
{
    vu.m_activeVuData = vuData;
    vu.m_activeVuDataSize = dataSize;
    vu.m_activeGs = &gs;
    vu.m_activeMemory = memory;

    // VU arithmetic: round toward zero, plus FTZ|DAZ (0x8040) because the VU has no denormals and vu1_recomp's fast FMACs
    // (fmacFastImpl) rely on SSE flushing them; with round toward zero alone they leaked denormals (finding 016).
    constexpr unsigned kVuCsr = 0x6000u | 0x8040u;
    const unsigned previousCsr = _mm_getcsr();
    const bool changeRounding = (previousCsr & kVuCsr) != kVuCsr;
    if (changeRounding)
        _mm_setcsr(previousCsr | kVuCsr);
    const uint64_t budgetEnd = vu.m_cycle + maxCycles;
    bool programEnded = false;
    // A variant (matchVu1Variant) enters at each pc the compiled image its choice names, with that image's mask; where
    // no image holds the code, the interpreter runs it pair by pair.
    const bool vu1 = vu.m_unit == VU1Interpreter::Unit::VU1;
    const Vu1CompiledRegistry &registry = vu1CompiledRegistry();
    const Vu1ImageCacheEntry *variant = compiled && vu1 && codeSize == kFastCodeSize &&
                                                (compiled == registry.current || compiled == registry.currentNoNative)
                                            ? registry.currentVariant
                                            : nullptr;
    const bool counting = vu1 && vu1CaptureCounting;
    if (counting && variant)
        ++vu1VariantRuns;
    const bool plain = variant && compiled != registry.current; // PS2X_VU1_NATIVE_VERIFY's run without native routines
    Vu1RunArgs compiledArgs{vuData, dataSize, &gs, memory, codeSize, budgetEnd};
    bool interpretNextPair = false;
    while (vu.m_cycle < budgetEnd && !vu.m_stopRequested)
    {
        CompiledProgram program = compiled;
        if (variant)
        {
            const uint32_t index = vu.m_state.pc >> 3;
            const uint8_t pick = index < variant->choice.size() ? variant->choice[index] : kNoCandidate;
            if (pick == kNoCandidate)
                program = nullptr;
            else
            {
                const Vu1Candidate &candidate = variant->candidates[pick];
                program = plain && candidate.noNative ? candidate.noNative : candidate.program;
                compiledArgs.interpret = candidate.interpret.data();
            }
        }
        if (counting && (!program || (variant && interpretNextPair)))
            ++vu1InterpretedPairs; // for the capture: this image is not compiled as itself
        if (program && !interpretNextPair)
        {
            const StepResult result = program(vu, compiledArgs);
            if (result == StepResult::Budget)
                break;
            if (result == StepResult::Ended)
            {
                programEnded = true;
                break;
            }
            interpretNextPair = true;
            continue;
        }
        interpretNextPair = false;
        if (vu.m_unit == VU1Interpreter::Unit::VU1)
            vu1NormShadow.valid = false;
        else
        {
            vu0NormShadow.valid = false;
            vu0SchedulerClean = false; // the interpreter fills the scheduler arrays (PS2X_VU0_LEAN)
        }

        vu.commitReadyPipelines();
        if (vu.m_state.pc + 8u > codeSize)
            break;

        const Decoded &decoded = vu.getDecodedInstructionPairForPc(vuCode, codeSize, memory, vu.m_state.pc);
        if (decoded.upperUsage.reserved || decoded.lowerUsage.reserved)
        {
            if (vu1)
                noteVu1ReservedRun(vuCode, codeSize, vu.m_state.pc);
            vu.reportReservedInstruction(decoded.upperUsage.reserved, decoded.upperUsage.reserved ? decoded.upper : decoded.lower);
            break;
        }

        const StepResult step = stepPair(vu, decoded, vuData, dataSize, gs, memory, codeSize, budgetEnd);
        if (step == StepResult::Budget)
            break;
        if (step == StepResult::Ended)
        {
            programEnded = true;
            break;
        }
    }

    if (programEnded)
    {
        vu.flushPipelines();
        vu.m_state.ebit = false;
        vu.m_state.haltAfterDelaySlot = false;
        vu.m_pendingHaltD = false;
        vu.m_pendingHaltT = false;
    }
    vu.m_state.cycles = vu.m_cycle;
    if (changeRounding)
        _mm_setcsr((_mm_getcsr() & ~kVuCsr) | (previousCsr & kVuCsr));
    return programEnded;
}

VU1State VU1InterpreterAccess::effectiveState(const VU1Interpreter &vu)
{
    VU1State state = vu.m_state;
    for (uint32_t mask = vu.m_vfWriteValid; mask != 0u; mask &= mask - 1u)
    {
        const auto &write = vu.m_vfWritePipeline[static_cast<size_t>(std::countr_zero(mask))];
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((write.laneMask & laneForComponent(component)) != 0u &&
                vu.m_vfLatestWrite[write.reg][component] == write.sequence)
                state.vf[write.reg][component] = write.value[component];
        }
    }
    for (uint32_t mask = vu.m_viWriteValid; mask != 0u; mask &= mask - 1u)
    {
        const auto &write = vu.m_viWritePipeline[static_cast<size_t>(std::countr_zero(mask))];
        if (vu.m_viLatestWrite[write.reg] == write.sequence)
            state.vi[write.reg] = static_cast<int16_t>(write.value);
    }
    for (uint32_t mask = vu.m_accWriteValid; mask != 0u; mask &= mask - 1u)
    {
        const auto &write = vu.m_accWritePipeline[static_cast<size_t>(std::countr_zero(mask))];
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((write.laneMask & laneForComponent(component)) != 0u &&
                vu.m_accLatestWrite[component] == write.sequence)
                state.acc[component] = write.value[component];
        }
    }
    return state;
}

namespace
{
    std::atomic<uint64_t> g_vu1WindowAccesses{0u};
}

void ps2xVu1RegisterWindowAccess(uint32_t qword) noexcept
{
    const uint64_t n = g_vu1WindowAccesses.fetch_add(1u, std::memory_order_relaxed);
    if (n < 20u)
    {
        const char *what = qword < 0x420u ? "VF" : qword < 0x430u ? "VI" : qword == 0x430u ? "STATUS" : "control";
        std::fprintf(stderr, "[vu1-window] VU0 accessed VU1 register window qword %03x (%s)%s\n", qword, what,
                     qword == 0x430u ? ": VU1 status read from outside VU1, rebuild with VU1_RECOMP_STICKY=1" : "");
        std::fflush(stderr);
    }
}

namespace
{
    struct Vu1VerifyStats
    {
        uint64_t runs = 0;
        uint64_t mismatches = 0;
        uint64_t unobservableStatus = 0;
        uint64_t vu0StatusOnly = 0; // VU0: final status differences only the EE's CFC2 vi16/vi17 could read
    };

    // True when some instruction of the loaded microcode reads or sets the status flags (FSEQ/FSSET/FSAND/FSOR).
    // When none does, a VU1 program's final status register cannot be observed by later microprograms, nor by the EE
    // (which only reads VU0's), so PS2X_VU1_VERIFY=obs counts a difference there separately instead of as a mismatch.
    bool microcodeReadsStatus(const uint8_t *code, uint32_t codeSize)
    {
        for (uint32_t pc = 0; pc + 8u <= codeSize; pc += 8u)
        {
            uint32_t lower, upper;
            std::memcpy(&lower, code + pc, 4u);
            std::memcpy(&upper, code + pc + 4u, 4u);
            if (upper & 0x80000000u) // I bit: the lower word is an immediate
                continue;
            const uint32_t opHi = (lower >> 25) & 0x7Fu;
            if (opHi >= 0x14u && opHi <= 0x17u)
                return true;
        }
        return false;
    }

    template <typename T>
    bool sameBits(const T &a, const T &b)
    {
        return std::memcmp(&a, &b, sizeof(T)) == 0;
    }
}

void VU1InterpreterAccess::runVerified(VU1Interpreter &vu, uint8_t *vuCode, uint32_t codeSize, uint8_t *vuData, uint32_t dataSize,
                                       GS &gs, PS2Memory *memory, uint32_t maxCycles)
{
    runVerifiedWith(vu, vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles, lookupCompiledVu1Program(vuCode, codeSize, memory), true);
}

bool VU1InterpreterAccess::runVerifiedWith(VU1Interpreter &vu, uint8_t *vuCode, uint32_t codeSize, uint8_t *vuData, uint32_t dataSize,
                                           GS &gs, PS2Memory *memory, uint32_t maxCycles, CompiledProgram compiled, bool forward)
{
    // thread_local: VU1 verifies on the VU worker, VU0 (PS2X_VU0_VERIFY) on the game thread.
    static thread_local std::unique_ptr<VU1Interpreter> shadow;
    static thread_local std::vector<uint8_t> shadowData;
    static thread_local Vu1VerifyStats stats;
    if (!shadow)
        shadow = std::make_unique<VU1Interpreter>(VU1Interpreter::Unit::VU1);
    *shadow = vu;
    shadowData.assign(vuData, vuData + dataSize);
    const uint32_t startPc = vu.m_state.pc;
    const uint64_t startCycle = vu.m_cycle;

    Vu1PacketSink realSink;
    realSink.forward = forward;
    packetSink = &realSink;
    const bool realEnded = runLoopWith(vu, vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles, compiled);
    Vu1PacketSink shadowSink;
    shadowSink.forward = false;
    packetSink = &shadowSink;
    const bool shadowEnded = runLoopWith(*shadow, vuCode, codeSize, shadowData.data(), dataSize, gs, memory, maxCycles, nullptr);
    packetSink = nullptr;

    std::string diff;
    const auto note = [&diff](const std::string &text)
    {
        if (diff.size() < 1500u)
            diff += " " + text;
    };
    // PS2X_VU1_VERIFY=obs (or PS2X_VU0_VERIFY=obs): compare only what later code can observe (VU memory, GS packets,
    // architectural registers with pipelined results resolved, final MAC/status/clip, cycles), not the internal
    // pipeline bookkeeping (register ready times, the queue of flag records) that optimized code no longer keeps.
    static const bool observableOnly = []
    {
        for (const char *name : {"PS2X_VU1_VERIFY", "PS2X_VU0_VERIFY"})
            if (const char *value = std::getenv(name); value && std::strcmp(value, "obs") == 0)
                return true;
        return false;
    }();
    const VU1State a = effectiveState(vu);
    const VU1State b = effectiveState(*shadow);
    for (uint32_t reg = 0; reg < 32u; ++reg)
        if (!sameBits(a.vf[reg], b.vf[reg]))
        {
            char text[160];
            uint32_t x[4], y[4];
            std::memcpy(x, a.vf[reg], 16u);
            std::memcpy(y, b.vf[reg], 16u);
            std::snprintf(text, sizeof(text), "vf%u=%08x,%08x,%08x,%08x/%08x,%08x,%08x,%08x", reg, x[0], x[1], x[2], x[3], y[0], y[1],
                          y[2], y[3]);
            note(text);
        }
    for (uint32_t reg = 0; reg < 16u; ++reg)
        if (a.vi[reg] != b.vi[reg])
            note("vi" + std::to_string(reg) + "=" + std::to_string(a.vi[reg]) + "/" + std::to_string(b.vi[reg]));
    if (!sameBits(a.acc, b.acc))
        note("acc");
    if (!sameBits(a.q, b.q))
        note("q");
    if (!sameBits(a.p, b.p))
        note("p");
    if (!sameBits(a.i, b.i))
        note("i");
    if (a.r != b.r)
        note("r");
    if (a.pc != b.pc)
        note("pc");
    if (observableOnly && !realEnded)
    {
        // Mid-program (budget exit) the committed flags depend on which records are still in flight, and optimized
        // code pushes fewer records by design. Compare what they resolve to once the pipelines drain, on copies.
        if (vu.m_storeValid == 0u && shadow->m_storeValid == 0u)
        {
            Vu1PacketSink drop;
            drop.forward = false;
            packetSink = &drop;
            auto drainedA = std::make_unique<VU1Interpreter>(vu);
            auto drainedB = std::make_unique<VU1Interpreter>(*shadow);
            drainedA->flushPipelines();
            drainedB->flushPipelines();
            packetSink = nullptr;
            if (drainedA->m_state.mac != drainedB->m_state.mac)
                note("mac(resolved)");
            if (drainedA->m_state.clip != drainedB->m_state.clip)
                note("clip(resolved)");
            if (drainedA->m_state.status != drainedB->m_state.status)
            {
                char text[56];
                std::snprintf(text, sizeof(text), "status(resolved)=%x/%x", static_cast<unsigned>(drainedA->m_state.status),
                              static_cast<unsigned>(drainedB->m_state.status));
                note(text);
            }
        }
    }
    else
    {
        if (a.mac != b.mac)
            note("mac");
        if (a.clip != b.clip)
            note("clip");
        if (a.status != b.status)
        {
            char text[48];
            std::snprintf(text, sizeof(text), "status=%x/%x", static_cast<unsigned>(a.status), static_cast<unsigned>(b.status));
            note(text);
        }
    }
    if (a.ebit != b.ebit || a.haltAfterDelaySlot != b.haltAfterDelaySlot || a.stoppedByD != b.stoppedByD ||
        a.stoppedByT != b.stoppedByT)
        note("halt");
    if (a.branchPending != b.branchPending || (a.branchPending && (a.branchTarget != b.branchTarget || a.branchDelay != b.branchDelay)))
        note("branch");
    if (realEnded != shadowEnded)
        note("ended");
    if (!realEnded && vu.m_cycle != shadow->m_cycle)
        note("cycle " + std::to_string(vu.m_cycle - startCycle) + "/" + std::to_string(shadow->m_cycle - startCycle));
    if (!observableOnly && (!sameBits(vu.m_vfReady, shadow->m_vfReady) || !sameBits(vu.m_viReady, shadow->m_viReady) ||
                            !sameBits(vu.m_accReady, shadow->m_accReady)))
        note("ready");
    if (vu.m_efuResourceReady != shadow->m_efuResourceReady)
        note("efuReady");
    if (vu.m_workingClip != shadow->m_workingClip)
        note("workingClip");
    if (vu.m_viBranchBackupValid != shadow->m_viBranchBackupValid ||
        (vu.m_viBranchBackupValid && (vu.m_viBranchBackupReg != shadow->m_viBranchBackupReg ||
                                      vu.m_viBranchBackupValue != shadow->m_viBranchBackupValue)))
        note("branchBackup");
    if (vu.m_stopRequested != shadow->m_stopRequested)
        note("stop");
    const auto flagEntries = [](const VU1Interpreter &unit)
    {
        std::vector<std::array<uint64_t, 8>> entries;
        for (uint32_t mask = unit.m_flagValid; mask != 0u; mask &= mask - 1u)
        {
            const auto &e = unit.m_flagPipeline[static_cast<size_t>(std::countr_zero(mask))];
            entries.push_back({e.readyCycle, e.issueCycle, e.mac, e.status, e.extraSticky, e.clip,
                               static_cast<uint64_t>(e.writesMac) | (static_cast<uint64_t>(e.writesStatus) << 1) |
                                   (static_cast<uint64_t>(e.writesSticky) << 2) | (static_cast<uint64_t>(e.writesClip) << 3),
                               0u});
        }
        std::sort(entries.begin(), entries.end());
        return entries;
    };
    if (!observableOnly && !realEnded && flagEntries(vu) != flagEntries(*shadow))
        note("flags");
    const auto scalarEqual = [](const auto &x, const auto &y)
    {
        return x.valid == y.valid && (!x.valid || (x.readyCycle == y.readyCycle && sameBits(x.value, y.value)));
    };
    if (!realEnded && (!scalarEqual(vu.m_fdiv, shadow->m_fdiv) || vu.m_fdiv.statusDi != shadow->m_fdiv.statusDi))
        note("fdiv");
    if (!realEnded && (!scalarEqual(vu.m_efu[0], shadow->m_efu[0]) || !scalarEqual(vu.m_efu[1], shadow->m_efu[1])))
        note("efu");
    if (vu.m_storeValid != 0u || shadow->m_storeValid != 0u)
        note("stores");
    const auto &xa = vu.m_xgkick;
    const auto &xb = shadow->m_xgkick;
    if (xa.active != xb.active || xa.sourceAddress != xb.sourceAddress || xa.totalBytes != xb.totalBytes ||
        xa.copiedBytes != xb.copiedBytes || xa.currentTagEnd != xb.currentTagEnd || xa.cycleCredit != xb.cycleCredit ||
        xa.issueCycle != xb.issueCycle || xa.currentTagEop != xb.currentTagEop ||
        std::memcmp(xa.packet.data(), xb.packet.data(), std::min<size_t>(xa.copiedBytes, xa.packet.size())) != 0)
        note("xgkick");
    if (std::memcmp(vuData, shadowData.data(), dataSize) != 0)
    {
        uint32_t first = 0;
        while (first < dataSize && vuData[first] == shadowData[first])
            ++first;
        char text[64];
        std::snprintf(text, sizeof(text), "mem@%04x", first);
        note(text);
    }
    if (realSink.packets != shadowSink.packets)
        note("packets " + std::to_string(realSink.packets.size()) + "/" + std::to_string(shadowSink.packets.size()));

    ++stats.runs;
    if (observableOnly && memory)
    {
        // Final status differences are unobservable when no instruction of the microcode reads status (see above).
        // For VU0 the EE can still read them with CFC2 vi16/vi17, so they get their own count instead: Urban Reign
        // never executes those (docs/PROGRESS.md §62), which is what lets its VU0 image use fast FMACs.
        const bool unitVu0 = vu.m_unit != VU1Interpreter::Unit::VU1;
        static thread_local const uint8_t *cachedCode = nullptr;
        static thread_local uint64_t cachedGeneration = ~0ull;
        static thread_local bool readsStatus = true;
        const uint64_t generation = unitVu0 ? memory->getVU0CodeGeneration() : memory->getVU1CodeGeneration();
        if (cachedCode != vuCode || cachedGeneration != generation)
        {
            cachedCode = vuCode;
            cachedGeneration = generation;
            readsStatus = microcodeReadsStatus(vuCode, codeSize);
        }
        if (!readsStatus)
        {
            // Strip the status notes; if that is all that differed, it is not a mismatch.
            std::string kept;
            size_t start = 0;
            bool stripped = false;
            while (start < diff.size())
            {
                size_t end = diff.find(' ', start + 1);
                if (end == std::string::npos)
                    end = diff.size();
                const std::string item = diff.substr(start, end - start);
                if (item.find("status") != std::string::npos)
                    stripped = true;
                else
                    kept += item;
                start = end;
            }
            if (stripped)
                ++(unitVu0 ? stats.vu0StatusOnly : stats.unobservableStatus);
            diff = kept;
        }
    }
    if (!diff.empty())
    {
        ++stats.mismatches;
        if (stats.mismatches <= 50u)
        {
            std::fprintf(stderr, "[vu1-verify] mismatch #%llu run %llu image %016llx entry %04x -> pc %04x/%04x:%s\n",
                         static_cast<unsigned long long>(stats.mismatches), static_cast<unsigned long long>(stats.runs),
                         static_cast<unsigned long long>(fnv1a64(vuCode, codeSize)), startPc, a.pc, b.pc, diff.c_str());
            std::fflush(stderr);
        }
    }
    if ((stats.runs & 0x3FFFu) == 0u && g_vu1WindowAccesses.load(std::memory_order_relaxed) != 0u)
        std::fprintf(stderr, "[vu1-verify] ERROR: %llu accesses to VU1's register window (see [vu1-window])\n",
                     static_cast<unsigned long long>(g_vu1WindowAccesses.load(std::memory_order_relaxed)));
    if ((stats.runs & 0x3FFFu) == 0u)
    {
        std::fprintf(stderr, "[vu1-verify] %llu runs, %llu mismatches (+%llu final status differences nothing can read, "
                             "+%llu VU0 final status differences only CFC2 vi16/vi17 could read)\n",
                     static_cast<unsigned long long>(stats.runs), static_cast<unsigned long long>(stats.mismatches),
                     static_cast<unsigned long long>(stats.unobservableStatus),
                     static_cast<unsigned long long>(stats.vu0StatusOnly));
        std::fflush(stderr);
    }
    return diff.empty();
}

VU1InterpreterAccess::CompiledProgram findCompiledVu1ProgramByHash(uint64_t imageHash)
{
    const auto &programs = vu1CompiledRegistry().programs;
    const auto it = programs.find(imageHash);
    return it == programs.end() ? nullptr : it->second;
}

void registerVu1CompiledProgram(uint64_t imageHash, VU1InterpreterAccess::CompiledProgram program)
{
    vu1CompiledRegistry().programs[imageHash] = program;
}

void registerVu1ImageMap(uint64_t imageHash, const uint64_t *pairs, const uint16_t *extents, uint32_t entries)
{
    vu1CompiledRegistry().maps.push_back({imageHash, pairs, extents, entries});
}

// Reads the image maps' pages (13 MB of the program file) once beside the game, called after their registration: the first
// search of matchVu1Variant touches all of them and took up to 16 ms of the VU thread in one go, the later ones about one.
void warmVu1ImageMaps()
{
    if (!vu1VariantsEnabled())
        return;
    try
    {
        std::thread([maps = vu1CompiledRegistry().maps]
        {
            const auto read = [](const void *data, size_t size)
            {
                const volatile uint8_t *bytes = static_cast<const uint8_t *>(data);
                for (size_t at = 0; at < size; at += 4096u)
                    (void)bytes[at];
                if (size != 0u)
                    (void)bytes[size - 1u];
            };
            for (const Vu1CompiledRegistry::ImageMap &map : maps)
            {
                read(map.pairs, VU1InterpreterAccess::kFastCodeSize);
                read(map.extents, size_t{map.entries} * 2u * sizeof(uint16_t));
            }
        }).detach(); // reads constant data only
    }
    catch (const std::system_error &)
    {
        // No thread: the first search is slow, as before.
    }
}

void saveVuState(VU1Interpreter &vu, ps2x::state::Writer &out)
{
    VU1InterpreterAccess::serializeState(vu, out);
}

void loadVuState(VU1Interpreter &vu, ps2x::state::Reader &in)
{
    VU1InterpreterAccess::serializeState(vu, in);
}

// Called on F8 (ps2_runtime.cpp): trace every VU1 run of the next `fields` fields to vu1trace_<tick>.bin.
void ps2xRequestVu1Trace(uint32_t fields)
{
    g_vu1TraceRequestFields.store(fields, std::memory_order_release);
}
