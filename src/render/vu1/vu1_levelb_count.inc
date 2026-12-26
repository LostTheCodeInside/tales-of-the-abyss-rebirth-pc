// Level B counter (included by vu1_verify.cpp; debug, default off): PS2X_LEVELB_COUNT=1 counts, for every VU1 run of
// the game, whether level B (finding 011: vs_vu1 draws the run's batch from VU memory, the CPU skips the run) could
// take it under the level B rule (kind below), and how long the run took on this machine. The run itself is
// unchanged: the observer only reads VU memory, the registers and the XGKICK state.
//   family: the image's most common continuation entry pc (0x2D78 skinned #68, 0x2AA8 field #46, 0x2768 two-pass,
//           0x2B50 field 44-vertex, 0x3968 character, else other); a model exists for skinned, field, two-pass and the
//           dfcc image of the 44-vertex family (trace FNV-1a 64 of the 16 KB image starts with dfcc);
//   kind:   no model; else other lights (0x3D4.w != 2); else near plane (a vertex of TOP, min(ITOP, 256) has W <= 0 or
//           W <= near, near = -0x3FD.z / (1 + 0x3FE.z)); else level B. "kicked" (any XGKICK activity in the run) is
//           kept apart: a run without packets counts as "no packets"; a planner decides before the run.
//   setup:  runs that start at pc 0 (the object's setup run stays on the CPU).
// Output: stderr [levelb] lines every PS2X_LEVELB_COUNT_MS (default 5000) ms of wall time and at exit (cumulative):
// ms of VU time per emulated field (GS vsync ticks) per family and kind, per-field percentiles, observer overhead.
#include <limits>
#include <unordered_map>
#include <vector>
#include "runtime/gs/gs_levelb.h"

namespace lbc_rob
{
    auto xgkickMember();
    template <auto Member>
    struct Rob
    {
        friend auto xgkickMember() { return Member; }
    };
    template struct Rob<&VU1Interpreter::m_xgkick>;
}

namespace
{
    namespace lbc
    {
        enum Family : uint8_t
        {
            kSkinned,
            kField,
            kTwoPass,
            kField44,
            kCharacter,
            kFieldTwice,
            kOther,
            kFamilies
        };
        enum Kind : uint8_t
        {
            kLevelB,
            kNear,
            kLights,
            kNoModel,
            kKinds
        };
        const char *const kFamilyName[kFamilies] = {"skinned", "field", "two-pass", "field44", "character", "field-twice", "other"};
        const char *const kKindName[kKinds] = {"B", "near", "lights", "nomodel"};
        constexpr uint32_t kImageBytes = 0x4000u;
        constexpr uint32_t kEntrySlots = 8u;
        constexpr size_t kFieldCap = 4096u; // per-field records kept per window

        Family familyOfEntry(uint32_t pc)
        {
            switch (pc)
            {
            case 0x2D78u: return kSkinned;
            case 0x2AA8u: return kField;
            case 0x2768u: return kTwoPass;
            case 0x2B50u: return kField44;
            case 0x3968u: return kCharacter;
            case 0x36F0u: return kFieldTwice;
            default: return kOther;
            }
        }

        struct Image
        {
            uint64_t traceHash = 0;  // FNV-1a 64 of the 16 KB image, as the trace recorder names images
            uint32_t pcs[kEntrySlots] = {};
            uint64_t counts[kEntrySlots] = {};
            uint32_t used = 0;
            int best = -1;           // slot of the most common continuation entry (first seen wins a tie)
        };

        struct Cell
        {
            uint64_t ns = 0;
            uint64_t runs = 0;
        };

        // [setup][family][kind][kicked]
        struct Table
        {
            Cell c[2][kFamilies][kKinds][2];
            void clear() { *this = Table{}; }
            void add(const Table &o)
            {
                for (int s = 0; s < 2; ++s)
                    for (int f = 0; f < kFamilies; ++f)
                        for (int k = 0; k < kKinds; ++k)
                            for (int x = 0; x < 2; ++x)
                            {
                                c[s][f][k][x].ns += o.c[s][f][k][x].ns;
                                c[s][f][k][x].runs += o.c[s][f][k][x].runs;
                            }
            }
        };

        struct FieldRec
        {
            uint64_t total = 0; // ns, all runs
            uint64_t taken = 0; // ns, level B by the rule (kicked, not setup)
        };

        struct KickSnap
        {
            uint32_t sourceAddress, totalBytes, copiedBytes, cycleCredit;
            uint64_t issueCycle;
            bool active;
            bool operator==(const KickSnap &o) const
            {
                return sourceAddress == o.sourceAddress && totalBytes == o.totalBytes && copiedBytes == o.copiedBytes &&
                       cycleCredit == o.cycleCredit && issueCycle == o.issueCycle && active == o.active;
            }
        };

        KickSnap kickSnap(VU1Interpreter &vu)
        {
            const auto &x = vu.*lbc_rob::xgkickMember();
            return {x.sourceAddress, x.totalBytes, x.copiedBytes, x.cycleCredit, x.issueCycle, x.active};
        }

        struct Counter
        {
            std::mutex lock;
            std::unordered_map<uint64_t, Image> images; // by a fast key hash of the image; under lock
            // the rest: under lock
            Table window, total;
            std::vector<FieldRec> fields;
            FieldRec field;
            uint64_t fieldTick = ~0ull;
            uint64_t windowTick0 = ~0ull;
            uint64_t totalFields = 0;
            uint64_t hashNs = 0, hashes = 0;
            uint64_t sampledObsNs = 0, sampledRuns = 0, windowRuns = 0;
            uint64_t resumed = 0, budget = 0, uncaptured = 0;
            std::chrono::steady_clock::time_point start, windowStart;
            uint32_t windowMs = 5000u;
            uint32_t windowIndex = 0;
            bool open = false;
        };

        Counter &counter()
        {
            static Counter c;
            return c;
        }

        struct Pending
        {
            bool valid = false;
            bool setup = false;
            bool clean = false;
            Family family = kOther;
            Kind kind = kNoModel;
            KickSnap kick{};
            std::chrono::steady_clock::time_point t0;
        };
        thread_local Pending t_pending;
        thread_local const PS2Memory *t_memory = nullptr;
        thread_local uint64_t t_generation = ~0ull;
        thread_local Image *t_image = nullptr;
        thread_local uint32_t t_sample = 0;

        uint64_t fastKey(const uint8_t *code)
        {
            uint64_t h = 0x9E3779B97F4A7C15ull;
            for (uint32_t i = 0; i < kImageBytes; i += 8u)
            {
                uint64_t w;
                std::memcpy(&w, code + i, 8);
                h = (h ^ w) * 0xFF51AFD7ED558CCDull;
                h ^= h >> 29;
            }
            return h;
        }

        uint64_t traceFnv(const uint8_t *code)
        {
            uint64_t hash = 0xCBF29CE484222325ull;
            for (uint32_t i = 0; i < kImageBytes; ++i)
            {
                hash ^= code[i];
                hash *= 0x100000001B3ull;
            }
            return hash;
        }

        void f4(const uint8_t *mem, uint32_t qword, double out[4])
        {
            float v[4];
            std::memcpy(v, mem + (qword & 0x3FFu) * 16u, 16);
            for (int i = 0; i < 4; ++i)
                out[i] = v[i];
        }

        // The vertex's W as the programs project it, and the level B rule: W > 0 and 1/(1/W) > near (in double).
        bool vertexInFront(const double pos[3], const double c[4][4], double near)
        {
            const double w = pos[0] * c[0][3] + pos[1] * c[1][3] + pos[2] * c[2][3] + c[3][3];
            if (!(w > 0.0))
                return false;
            const double q = 1.0 / w;
            return q != 0.0 && 1.0 / q > near;
        }

        Kind classify(const uint8_t *mem, Family family, bool scroll, uint32_t top, uint32_t itop)
        {
            const bool model = family == kSkinned || family == kField || family == kTwoPass || (family == kField44 && scroll) ||
                               (family == kFieldTwice && toa_lbgpu::fieldTwice() && toa_lbgpu::sidesKnown(mem));
            if (!model)
                return kNoModel;
            uint32_t ambient;
            std::memcpy(&ambient, mem + 0x3D4u * 16u + 12u, 4);
            if (ambient != 2u)
                return kLights;
            float mClip, cClip;
            std::memcpy(&mClip, mem + 0x3FEu * 16u + 8u, 4);
            std::memcpy(&cClip, mem + 0x3FDu * 16u + 8u, 4);
            const double denom = 1.0 + static_cast<double>(mClip);
            const double near = denom != 0.0 ? -static_cast<double>(cClip) / denom : std::numeric_limits<double>::infinity();
            double c[4][4];
            for (uint32_t i = 0; i < 4; ++i)
            {
                float v[4];
                std::memcpy(v, mem + (0x3F0u + i) * 16u, 16);
                for (int j = 0; j < 4; ++j)
                    c[i][j] = v[j];
            }
            const uint32_t n = std::min(itop, 256u);
            if (n == 0u)
                return kNear;
            for (uint32_t k = 0; k < n; ++k)
            {
                double pos[3];
                if (family == kSkinned)
                {
                    const uint32_t b = top + 5u * k;
                    double p[4], weights[4];
                    f4(mem, b, p);
                    f4(mem, b + 4u, weights);
                    uint32_t bones[4];
                    std::memcpy(bones, mem + ((b + 4u) & 0x3FFu) * 16u, 16);
                    pos[0] = pos[1] = pos[2] = 0.0;
                    for (int j = 0; j < 4; ++j)
                    {
                        if (bones[j] == 0u)
                            continue;
                        double m[4][4];
                        for (uint32_t i = 0; i < 4; ++i)
                            f4(mem, 0x2B8u + (bones[j] & 0xFFu) + i, m[i]);
                        for (int a = 0; a < 3; ++a)
                            pos[a] += weights[j] * (m[0][a] * p[0] + m[1][a] * p[1] + m[2][a] * p[2] + m[3][a]);
                    }
                }
                else
                {
                    double p[4];
                    f4(mem, top + 4u * k, p);
                    pos[0] = p[0];
                    pos[1] = p[1];
                    pos[2] = p[2];
                }
                if (!vertexInFront(pos, c, near))
                    return kNear;
            }
            return kLevelB;
        }

        // guardbox-1226: how far the card's colours or fog would be off for a field batch in front of the camera that leaves the program's clip box (x, y or
        // far), in steps of 255. The program cuts such a triangle and gives each new corner the colour and fog of that place in space; the card, given the
        // whole triangle, blends them straight across the screen. Between corners both are straight, so the largest difference is at a new corner.
        // Jade's Mystic Arte showed it: glow triangles far larger than the screen, up to 16 steps off. Stops at the first difference above the limit.
        float boxError(const uint8_t *mem, uint32_t top, uint32_t itop, float limit)
        {
            const uint32_t n = std::min(itop, 256u);
            const auto vertex = [&](uint32_t k, uint32_t part) { return mem + ((top + 4u * k + part) & 0x3FFu) * 16u; };
            uint64_t tag;
            std::memcpy(&tag, mem + 0x3FAu * 16u, 8);
            const bool fogged = ((tag >> 52) & 1u) != 0u; // the vertex packet's PRIM
            bool varies = fogged;
            for (uint32_t k = 1u; k < n && !varies; ++k)
                varies = std::memcmp(vertex(0u, 2u), vertex(k, 2u), 16) != 0;
            if (!varies)
                return 0.0f; // one colour comes out the same either way
            float rows[4][4], scale[4], clipX[4], clipY[4], fogK[4], light[4], tint[4], extra[4];
            const auto load = [&](float *to, uint32_t qword, size_t bytes = 16u) { std::memcpy(to, mem + qword * 16u, bytes); };
            load(rows[0], 0x3F0u, sizeof rows), load(scale, 0x3F7u), load(clipX, 0x3FDu), load(clipY, 0x3FEu);
            load(fogK, 0x3F6u), load(light, 0x3D4u), load(tint, 0x3FBu), load(extra, 0x3FCu);
            for (auto &row : rows)
            {
                row[0] = (row[0] - row[3] * 0.5f) * scale[0] * clipX[1];
                row[1] = (row[1] - row[3] * 0.5f) * scale[1] * clipY[1];
            }
            struct Corner
            {
                float x, y, z, w;
            };
            Corner at[256];
            uint8_t out[256], any = 0u; // bits: +x, -x, +y, -y, far
            for (uint32_t k = 0; k < n; ++k)
            {
                float p[4];
                std::memcpy(p, vertex(k, 0u), 16);
                Corner &c = at[k];
                c.x = rows[3][0] + p[0] * rows[0][0] + p[1] * rows[1][0] + p[2] * rows[2][0];
                c.y = rows[3][1] + p[0] * rows[0][1] + p[1] * rows[1][1] + p[2] * rows[2][1];
                c.w = rows[3][3] + p[0] * rows[0][3] + p[1] * rows[1][3] + p[2] * rows[2][3];
                c.z = clipX[2] + clipY[2] * c.w;
                out[k] = static_cast<uint8_t>((c.x > c.w) | (c.x < -c.w) << 1 | (c.y > c.w) << 2 | (c.y < -c.w) << 3 | (c.z > c.w) << 4);
                any |= out[k];
            }
            if (!any)
                return 0.0f;
            float worst = 0.0f;
            for (uint32_t t = 0; t + 2u < n; ++t)
            {
                const uint32_t cross = out[t] | out[t + 1u] | out[t + 2u];
                if (!cross || (out[t] & out[t + 1u] & out[t + 2u]))
                    continue; // whole, or nothing of it left
                float value[5][3]; // r, g, b, a, fog (before its clamp) at the three vertices
                for (uint32_t i = 0; i < 3u; ++i)
                {
                    int32_t own[4];
                    std::memcpy(own, vertex(t + i, 2u), 16);
                    for (uint32_t c = 0; c < 4u; ++c)
                        value[c][i] = std::min(static_cast<float>(own[c]) + (c < 3u ? light[c] * extra[0] : 0.0f), 255.0f) * tint[c];
                    value[4][i] = fogged ? (at[t + i].w - fogK[3]) * fogK[2] : 0.0f;
                }
                float span = 0.0f;
                for (const auto &v : value)
                    span = std::max(span, std::max({v[0], v[1], v[2]}) - std::min({v[0], v[1], v[2]}));
                const float w0 = std::min({at[t].w, at[t + 1u].w, at[t + 2u].w}), w1 = std::max({at[t].w, at[t + 1u].w, at[t + 2u].w});
                const float ratio = std::sqrt(w1 / w0);
                const float *fog = value[4];
                const auto inside = [](float f) { return f >= 0.0f && f <= 255.0f; };
                if (span * (ratio - 1.0f) <= std::max(limit, worst) * (ratio + 1.0f) && ((inside(fog[0]) && inside(fog[1]) && inside(fog[2])) || span <= limit))
                    continue; // the most two such blends can differ by
                // Cut at the planes a vertex is outside of; b: the share of each of the three vertices in a corner.
                struct Part
                {
                    float b[3];
                } poly[2][9];
                uint32_t count = 3u, from = 0u;
                for (uint32_t i = 0; i < 3u; ++i)
                    for (uint32_t c = 0; c < 3u; ++c)
                        poly[0][i].b[c] = i == c ? 1.0f : 0.0f;
                for (uint32_t plane = 0; plane < 5u && count >= 3u; ++plane)
                {
                    if (!(cross & (1u << plane)))
                        continue;
                    float side[3];
                    for (uint32_t i = 0; i < 3u; ++i)
                    {
                        const Corner &c = at[t + i];
                        side[i] = c.w - (plane == 0u ? c.x : plane == 1u ? -c.x : plane == 2u ? c.y : plane == 3u ? -c.y : c.z);
                    }
                    const auto dist = [&](const Part &p) { return p.b[0] * side[0] + p.b[1] * side[1] + p.b[2] * side[2]; };
                    const Part *in = poly[from];
                    Part *to = poly[from ^= 1u];
                    uint32_t made = 0u;
                    for (uint32_t i = 0; i < count; ++i)
                    {
                        const Part &a = in[i], &b = in[(i + 1u) % count];
                        const float da = dist(a), db = dist(b);
                        if (da >= 0.0f && made < 9u)
                            to[made++] = a;
                        if ((da >= 0.0f) != (db >= 0.0f) && made < 9u)
                        {
                            const float s = da / (da - db);
                            for (uint32_t c = 0; c < 3u; ++c)
                                to[made].b[c] = a.b[c] + (b.b[c] - a.b[c]) * s;
                            ++made;
                        }
                    }
                    count = made;
                }
                for (uint32_t i = 0; count >= 3u && i < count; ++i)
                {
                    const float *b = poly[from][i].b;
                    const float w = b[0] * at[t].w + b[1] * at[t + 1u].w + b[2] * at[t + 2u].w;
                    for (uint32_t c = 0; c < 5u; ++c)
                    {
                        float own = 0.0f, card = 0.0f;
                        for (uint32_t k = 0; k < 3u; ++k)
                        {
                            const float v = c == 4u ? std::clamp(value[c][k], 0.0f, 255.0f) : value[c][k];
                            own += b[k] * value[c][k];
                            card += b[k] * at[t + k].w / w * v;
                        }
                        worst = std::max(worst, std::fabs((c == 4u ? std::clamp(own, 0.0f, 255.0f) : own) - card));
                    }
                }
                if (worst > limit)
                    return worst;
            }
            return worst;
        }

        // The card cuts a batch at the box (vs_vu1_cut: 21 heavy vertices for each triangle, 3 to 7 ns a vertex on the card) only where the picture would be off without it.
        // By itself only in a fight at 60 (g_boxCut). PS2X_LEVELB_BOX (test): 0 = never, 1 = everywhere.
        bool leavesBox(const uint8_t *mem, uint32_t top, uint32_t itop)
        {
            static const float limit = [] { const char *v = std::getenv("PS2X_LEVELB_BOX_STEPS"); return v && *v ? static_cast<float>(std::atof(v)) : 1.0f; }();
            static const int knob = [] { const char *v = std::getenv("PS2X_LEVELB_BOX"); return v && *v ? std::atoi(v) : -1; }();
            return (knob < 0 ? toa_lbgpu::g_boxCut.load(std::memory_order_relaxed) : knob != 0) && boxError(mem, top, itop, limit) > limit;
        }

        double ms(uint64_t ns) { return static_cast<double>(ns) / 1e6; }

        uint64_t pct(std::vector<uint64_t> &v, double p)
        {
            if (v.empty())
                return 0u;
            const size_t i = std::min(v.size() - 1u, static_cast<size_t>(p * static_cast<double>(v.size() - 1u) + 0.5));
            std::nth_element(v.begin(), v.begin() + static_cast<ptrdiff_t>(i), v.end());
            return v[i];
        }

        // Under c.lock.
        void report(Counter &c, const Table &t, uint64_t fieldCount, std::vector<FieldRec> *fields, const char *label,
                    double seconds)
        {
            uint64_t all = 0, taken = 0, plan = 0, setupNs = 0, kickless = 0;
            uint64_t famNs[kFamilies] = {};
            for (int s = 0; s < 2; ++s)
                for (int f = 0; f < kFamilies; ++f)
                    for (int k = 0; k < kKinds; ++k)
                        for (int x = 0; x < 2; ++x)
                        {
                            const uint64_t ns = t.c[s][f][k][x].ns;
                            all += ns;
                            famNs[f] += ns;
                            if (s)
                                setupNs += ns;
                            else if (k == kLevelB)
                            {
                                plan += ns;
                                if (x)
                                    taken += ns;
                                else
                                    kickless += ns;
                            }
                        }
            const double per = fieldCount ? 1.0 / static_cast<double>(fieldCount) : 0.0;
            const double share = all ? 100.0 / static_cast<double>(all) : 0.0;
            std::fprintf(stderr,
                         "[levelb] %s %.1fs: %llu fields, VU %.3f ms/field; level B (kicked, not setup) %.3f ms/field = "
                         "%.1f %%; + kickless %.1f %% (planner view %.1f %%); setup runs %.1f %%\n",
                         label, seconds, static_cast<unsigned long long>(fieldCount), ms(all) * per, ms(taken) * per,
                         static_cast<double>(taken) * share, static_cast<double>(kickless) * share,
                         static_cast<double>(plan) * share, static_cast<double>(setupNs) * share);
            for (int f = 0; f < kFamilies; ++f)
            {
                if (!famNs[f])
                    continue;
                char line[640];
                int len = std::snprintf(line, sizeof(line), "[levelb] %s   %-9s %5.1f %%:", label, kFamilyName[f],
                                        static_cast<double>(famNs[f]) * share);
                for (int s = 0; s < 2 && len > 0 && len < static_cast<int>(sizeof(line)); ++s)
                    for (int k = 0; k < kKinds && len < static_cast<int>(sizeof(line)); ++k)
                    {
                        const Cell &kick = t.c[s][f][k][1], &none = t.c[s][f][k][0];
                        if (!kick.ns && !none.ns)
                            continue;
                        len += std::snprintf(line + len, sizeof(line) - static_cast<size_t>(len), " %s%s %.2f/%.2f",
                                             s ? "setup-" : "", kKindName[k], static_cast<double>(kick.ns) * share,
                                             static_cast<double>(none.ns) * share);
                    }
                std::fprintf(stderr, "%s   (%% kicked/kickless)\n", line);
            }
            if (fields && !fields->empty())
            {
                std::vector<uint64_t> tot, tak;
                tot.reserve(fields->size());
                tak.reserve(fields->size());
                for (const FieldRec &r : *fields)
                {
                    tot.push_back(r.total);
                    tak.push_back(r.taken);
                }
                std::fprintf(stderr,
                             "[levelb] %s   per field (%zu): VU ms p50 %.3f p90 %.3f max %.3f; level B ms p10 %.3f p50 %.3f "
                             "p90 %.3f\n",
                             label, fields->size(), ms(pct(tot, 0.5)), ms(pct(tot, 0.9)), ms(pct(tot, 1.0)),
                             ms(pct(tak, 0.1)), ms(pct(tak, 0.5)), ms(pct(tak, 0.9)));
            }
            if (fields)
                std::fprintf(stderr,
                         "[levelb] %s   observer: classify ~%.3f ms/field (sampled 1/32), image hash %.3f ms total (%llu "
                         "images seen, %llu hashed); resumed runs %llu, budget-ended %llu\n",
                         label,
                         c.sampledRuns ? ms(c.sampledObsNs) * static_cast<double>(c.windowRuns) /
                                             static_cast<double>(c.sampledRuns) * per
                                       : 0.0,
                         ms(c.hashNs), static_cast<unsigned long long>(c.images.size()),
                         static_cast<unsigned long long>(c.hashes), static_cast<unsigned long long>(c.resumed),
                         static_cast<unsigned long long>(c.budget));
        }

        Image *imageFor(Counter &c, const uint8_t *code, const PS2Memory *memory)
        {
            const uint64_t generation = memory ? memory->getVU1CodeGeneration() : 0u;
            if (t_image && memory == t_memory && generation == t_generation)
                return t_image;
            const auto h0 = std::chrono::steady_clock::now();
            const uint64_t key = fastKey(code);
            Image *image;
            {
                std::lock_guard<std::mutex> guard(c.lock);
                auto [it, fresh] = c.images.try_emplace(key);
                if (fresh)
                    it->second.traceHash = traceFnv(code);
                image = &it->second;
                c.hashNs += static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - h0).count());
                ++c.hashes;
            }
            t_memory = memory;
            t_generation = generation;
            t_image = image;
            return image;
        }

        void observe(VU1Interpreter &vu, const uint8_t *code, const uint8_t *data, uint32_t dataSize, PS2Memory *memory,
                     uint32_t, bool, int phase)
        {
            Counter &c = counter();
            Pending &p = t_pending;
            if (phase == 0)
            {
                const bool sample = (++t_sample & 31u) == 0u;
                const auto s0 = sample ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                p.valid = false;
                if (dataSize < 0x4000u)
                    return;
                Image *image = imageFor(c, code, memory);
                const VU1State &state = vu.state();
                const uint32_t pc = state.pc;
                if (pc != 0u)
                {
                    // the image's most common continuation entry (only this thread writes an image's counts)
                    uint32_t slot = 0;
                    while (slot < image->used && image->pcs[slot] != pc)
                        ++slot;
                    if (slot == image->used && image->used < kEntrySlots)
                        image->pcs[image->used++] = pc;
                    if (slot < image->used)
                    {
                        ++image->counts[slot];
                        if (image->best < 0 || image->counts[slot] > image->counts[image->best])
                            image->best = static_cast<int>(slot);
                    }
                }
                p.family = image->best >= 0 ? familyOfEntry(image->pcs[image->best]) : kOther;
                const bool scroll = (image->traceHash >> 48) == 0xDFCCu;
                p.kind = classify(data, p.family, scroll, state.top, state.itop);
                p.setup = pc == 0u;
                p.kick = kickSnap(vu);
                p.clean = !p.kick.active && p.kick.sourceAddress == 0u && p.kick.totalBytes == 0u &&
                          p.kick.copiedBytes == 0u && p.kick.cycleCredit == 0u && p.kick.issueCycle == 0u;
                p.valid = true;
                p.t0 = std::chrono::steady_clock::now();
                if (sample)
                {
                    std::lock_guard<std::mutex> guard(c.lock);
                    c.sampledObsNs += static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(p.t0 - s0).count());
                    ++c.sampledRuns;
                }
                return;
            }
            if (!p.valid)
                return;
            const auto t1 = std::chrono::steady_clock::now();
            p.valid = false;
            const uint64_t ns =
                static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - p.t0).count());
            const bool kicked = !(kickSnap(vu) == p.kick);
            const uint64_t tick = memory ? memory->gs().vsyncTick.load(std::memory_order_relaxed) : 0u;
            std::lock_guard<std::mutex> guard(c.lock);
            if (!c.open)
            {
                c.open = true;
                c.start = c.windowStart = t1;
                c.fieldTick = c.windowTick0 = tick;
            }
            if (tick != c.fieldTick)
            {
                if (c.fields.size() < kFieldCap)
                    c.fields.push_back(c.field);
                c.field = FieldRec{};
                c.fieldTick = tick;
            }
            Cell &cell = c.window.c[p.setup ? 1 : 0][p.family][p.kind][kicked ? 1 : 0];
            cell.ns += ns;
            ++cell.runs;
            c.field.total += ns;
            if (!p.setup && p.kind == kLevelB && kicked)
                c.field.taken += ns;
            ++c.windowRuns;
            if (!p.clean)
                ++c.resumed;
            if (phase == 2)
                ++c.budget;
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - c.windowStart).count();
            if (elapsed >= static_cast<long long>(c.windowMs))
            {
                const uint64_t fieldCount = tick - c.windowTick0;
                char label[32];
                std::snprintf(label, sizeof(label), "w%u", c.windowIndex++);
                report(c, c.window, fieldCount, &c.fields, label,
                       std::chrono::duration<double>(t1 - c.start).count());
                c.total.add(c.window);
                c.totalFields += fieldCount;
                c.window.clear();
                c.fields.clear();
                c.windowStart = t1;
                c.windowTick0 = tick;
                c.sampledObsNs = c.sampledRuns = c.windowRuns = 0;
                c.hashNs = c.hashes = 0;
                c.resumed = c.budget = 0;
            }
        }

        void reportAtExit()
        {
            ps2xSetVu1RunObserver(nullptr);
            Counter &c = counter();
            std::lock_guard<std::mutex> guard(c.lock);
            if (!c.open)
                return;
            std::fprintf(stderr, "[levelb] at exit: %u windows; the windows' sum follows (per-field lines are per window)\n",
                         c.windowIndex);
            report(c, c.total, c.totalFields, nullptr, "total", 0.0);
            for (const auto &[key, image] : c.images)
            {
                if (image.best < 0)
                    continue;
                std::fprintf(stderr, "[levelb] image %016llx: entry %04x (%s), %u entries\n",
                             static_cast<unsigned long long>(image.traceHash), image.pcs[image.best],
                             kFamilyName[familyOfEntry(image.pcs[image.best])], image.used);
            }
        }

        [[maybe_unused]] const bool g_counting = []
        {
            const char *value = std::getenv("PS2X_LEVELB_COUNT");
            if (!value || !*value || std::strcmp(value, "0") == 0)
                return false;
            if (g_started)
            {
                std::fprintf(stderr, "[levelb] PS2X_VU1_GPU=verify holds the VU1 run observer; nothing is counted\n");
                return false;
            }
            Counter &c = counter();
            if (const char *window = std::getenv("PS2X_LEVELB_COUNT_MS"); window && std::atoi(window) >= 500)
                c.windowMs = static_cast<uint32_t>(std::atoi(window));
            c.fields.reserve(kFieldCap);
            std::fprintf(stderr, "[levelb] counting VU1 runs for level B (level B rule), %u ms windows\n", c.windowMs);
            std::atexit(reportAtExit);
            ps2xSetVu1RunObserver(observe);
            return true;
        }();
    }
}
