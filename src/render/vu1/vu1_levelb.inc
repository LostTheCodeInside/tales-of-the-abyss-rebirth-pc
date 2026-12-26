// Level B, the VU side (included by vu1_verify.cpp after vu1_levelb_count.inc; shared state in runtime/gs/gs_levelb.h).
// Default off. Debug modes PS2X_LEVELB_GPU=1|2|3: a run observer of its own (the counter's tables and clocks are not
// used); before each VU1 run (phase 0) it classifies the run with the counter's rule; a level B run gets the VU memory
// vs_vu1 reads copied into the shared ring and a begin marker in the PATH1 stream, and after the run (phase 1 or 2) an
// end marker. The run itself is unchanged. PS2X_LEVELB=1 (mode 4, namespace real below) skips the run instead.
#include "runtime/gs/gs_levelb.h"

#include <memory>
#include <new>

namespace
{
    namespace lbg
    {
        using namespace lbc;

        std::atomic<uint32_t> g_seq{0u};
        // vs_vu1's kind for a program family classify() takes, and the families with the field program's light list and morph.
        uint8_t kindOf(Family family)
        {
            return family == kField ? 0u : family == kSkinned ? 1u : family == kTwoPass ? 2u : family == kFieldTwice ? 4u : 3u;
        }
        bool fieldLights(Family family) { return family == kField || family == kSkinned || family == kFieldTwice; }

        thread_local uint32_t t_open = 0u; // the begin marker sent for the run in progress (0: none)
        std::atomic<uint64_t> g_runsMarked{0u}, g_qwords{0u}, g_seen{0u}, g_dropLights{0u}, g_dropMorph{0u};

        // A GIF packet of one A+D write (PACKED, NLOOP 1, EOP) of `value` to the marker register.
        void mark(PS2Memory *memory, uint64_t value)
        {
            alignas(16) uint8_t packet[32];
            const uint64_t tagLo = 1ull | (1ull << 15) | (1ull << 60); // NLOOP 1, EOP, FLG PACKED, NREG 1
            const uint64_t tagHi = 0xEull;                              // REGS[0] = A+D
            const uint64_t adHi = toa_lbgpu::kMarkerReg;
            std::memcpy(packet, &tagLo, 8);
            std::memcpy(packet + 8, &tagHi, 8);
            std::memcpy(packet + 16, &value, 8);
            std::memcpy(packet + 24, &adHi, 8);
            memory->submitGifPacket(GifPathId::Path1, packet, sizeof(packet));
        }

        void addRange(toa_lbgpu::Run &r, uint32_t lo, uint32_t hi)
        {
            hi = std::min(hi, 0x400u);
            if (lo >= hi || r.ranges >= toa_lbgpu::kMaxRanges)
                return;
            r.lo[r.ranges] = static_cast<uint16_t>(lo);
            r.hi[r.ranges] = static_cast<uint16_t>(hi);
            ++r.ranges;
            r.qwords += hi - lo;
        }

        toa_lbgpu::Run &fillRun(uint32_t seq, const uint8_t *data, uint8_t kind, uint32_t top, uint32_t itop, bool cut);

        void observe(VU1Interpreter &vu, const uint8_t *code, const uint8_t *data, uint32_t dataSize, PS2Memory *memory,
                     uint32_t, bool, int phase)
        {
            if (phase != 0)
            {
                if (t_open && memory)
                    mark(memory, toa_lbgpu::kMagic | t_open);
                t_open = 0u;
                return;
            }
            t_open = 0u;
            if (dataSize < 0x4000u || !memory)
                return;
            g_seen.fetch_add(1u, std::memory_order_relaxed);
            Image *image = imageFor(counter(), code, memory);
            const VU1State &state = vu.state();
            const uint32_t pc = state.pc;
            if (pc == 0u)
                return; // a setup run stays on the CPU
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
            const Family family = image->best >= 0 ? familyOfEntry(image->pcs[image->best]) : kOther;
            const bool scroll = (image->traceHash >> 48) == 0xDFCCu;
            const Kind fits = classify(data, family, scroll, state.top, state.itop);
            const bool cut = (fits == kNear || fits == kLevelB) && toa_lbgpu::cutTakes(data, kindOf(family), state.itop) && (fits == kNear || leavesBox(data, state.top, state.itop));
            if (fits != kLevelB && !cut)
                return;
            if (fieldLights(family))
            {
                // vs_vu1 models the field / skinned programs' light list with one ambient
                // entry (0x3D4.w = 2) and no morph. A second entry (0x3D5.w = 1, 2, 0x80, 0x81, 0x82: the programs'
                // light types) or a morph factor 0x3FC.w != 0 keeps the run on level A.
                uint32_t next;
                float morph;
                std::memcpy(&next, data + 0x3D5u * 16u + 12u, 4);
                std::memcpy(&morph, data + 0x3FCu * 16u + 12u, 4);
                if (next == 1u || next == 2u || next == 0x80u || next == 0x81u || next == 0x82u)
                {
                    g_dropLights.fetch_add(1u, std::memory_order_relaxed);
                    return;
                }
                if (morph != 0.0f)
                {
                    g_dropMorph.fetch_add(1u, std::memory_order_relaxed);
                    return;
                }
            }
            if ((family == kField || family == kSkinned) && std::getenv("PS2X_LEVELB_REGCHECK"))
            {
                // diagnostic (PS2X_LEVELB_REGCHECK): the camera registers the program uses (set by its pc 0 setup) against the ones
                // its setup would derive from VU memory now (vf28-vf31 from 0x3F0-0x3F3, vf02 from 0x3F8 / 0x3F9)
                float m[16][4];
                for (uint32_t i = 0; i < 16; ++i)
                    std::memcpy(m[i], data + (0x3F0u + i) * 16u, 16);
                float d[5][4];
                for (int r = 0; r < 4; ++r)
                {
                    const float hw = m[r][3] * 0.5f;
                    d[r][0] = (m[r][0] - hw) * m[7][0];
                    d[r][1] = (m[r][1] - hw) * m[7][1];
                    d[r][2] = r == 3 ? m[7][2] : 0.0f;
                    d[r][3] = m[r][3];
                }
                d[4][0] = m[8][0] + m[9][0], d[4][1] = m[8][1] + m[9][1], d[4][2] = m[8][2], d[4][3] = 0.0f;
                const float *reg[5] = {state.vf[28], state.vf[29], state.vf[30], state.vf[31], state.vf[2]};
                float worst = 0.0f;
                int wr = -1, wc = -1;
                for (int r = 0; r < 5; ++r)
                    for (int c = 0; c < (r == 4 ? 3 : 4); ++c)
                    {
                        const float e = std::fabs(reg[r][c] - d[r][c]) / std::max(1e-3f, std::fabs(d[r][c]));
                        if (e > worst)
                            worst = e, wr = r, wc = c;
                    }
                static std::atomic<uint64_t> same{0u}, diff{0u};
                static std::atomic<int> shown{0};
                const bool bad = worst > 1e-6f;
                (bad ? diff : same).fetch_add(1u, std::memory_order_relaxed);
                if (bad && shown.fetch_add(1) < 12)
                    std::fprintf(stderr, "[lbgpu] regcheck kind %u pc %04x: row %d.%d reg %g derived %g (rel %.4g); runs same %llu differ %llu\n",
                                 family == kField ? 0u : 1u, pc, wr, wc, wr >= 0 ? reg[wr][wc] : 0.0f, wr >= 0 ? d[wr][wc] : 0.0f,
                                 worst, static_cast<unsigned long long>(same.load()), static_cast<unsigned long long>(diff.load()));
                if (((same.load() + diff.load()) & 0x3FFFu) == 0u)
                    std::fprintf(stderr, "[lbgpu] regcheck runs same %llu differ %llu\n", static_cast<unsigned long long>(same.load()),
                                 static_cast<unsigned long long>(diff.load()));
            }
            const uint32_t seq = g_seq.fetch_add(1u, std::memory_order_relaxed) + 1u;
            if (seq == 0u)
                return; // wrapped (2^32 runs): 0 stays "none"
            toa_lbgpu::Run &r = fillRun(seq, data, kindOf(family), state.top, state.itop, cut);
            g_runsMarked.fetch_add(1u, std::memory_order_relaxed);
            g_qwords.fetch_add(r.qwords, std::memory_order_relaxed);
            mark(memory, toa_lbgpu::kBegin | toa_lbgpu::kMagic | seq);
            t_open = seq;
        }

        // The ring entry of run seq: the VU memory vs_vu1 reads for this kind (the vertices, kind 1's bone matrices, kind
        // 3's scroll qword, the light and camera qwords), published with its seq.
        toa_lbgpu::Run &fillRun(uint32_t seq, const uint8_t *data, uint8_t kind, uint32_t top, uint32_t itop, bool cut)
        {
            toa_lbgpu::Run &r = toa_lbgpu::g_runs[seq % toa_lbgpu::kRuns];
            r.seq.store(0u, std::memory_order_release);
            std::atomic_thread_fence(std::memory_order_release);
            r.kind = kind;
            r.cut = cut;
            r.top = top & 0x3FFu;
            r.itop = std::min<uint32_t>(itop, 256u);
            r.ranges = 0;
            r.qwords = 0;
            const uint32_t stride = r.kind == 1u ? 5u : 4u;
            addRange(r, r.top, r.top + r.itop * stride);
            if (r.kind == 1u)
            {
                // the bone matrices the vertices name (0x2B8 + bone & 0xFF, 4 qwords each)
                uint32_t lo = 0x100u, hi = 0u;
                for (uint32_t k = 0; k < r.itop; ++k)
                {
                    uint32_t bones[4];
                    std::memcpy(bones, data + ((r.top + 5u * k + 4u) & 0x3FFu) * 16u, 16);
                    for (uint32_t b : bones)
                        if (b != 0u)
                        {
                            lo = std::min(lo, b & 0xFFu);
                            hi = std::max(hi, (b & 0xFFu) + 4u);
                        }
                }
                if (lo < hi)
                    addRange(r, 0x2B8u + lo, 0x2B8u + hi);
            }
            if (r.kind == 3u)
                addRange(r, 0x3BEu, 0x3BFu);
            addRange(r, 0x3D4u, 0x3D5u);
            addRange(r, 0x3F0u, 0x400u); // 0x3FF: its flags say how the program divides (vp_fogQ)
            for (uint32_t i = 0; i < r.ranges; ++i)
                std::memcpy(r.mem + r.lo[i] * 16u, data + r.lo[i] * 16u, (r.hi[i] - r.lo[i]) * 16u);
            r.seq.store(seq, std::memory_order_release);
            return r;
        }

        // PS2X_LEVELB=1 (default off): level B itself, mode 4. A level B run (the level B rule, an ambient-only light list,
        // no morph, the image's main entry, ITOP 1-256) is not executed on the VU: this observer
        // copies the VU memory vs_vu1 reads into the ring and sends the run's GS state packets (PRIM, kind 2's A+D
        // packets) with begin / pass / end markers where its vertex packets would be; the native back end draws the
        // run with vs_vu1 there. The run's registers and VU memory writes do not happen (measured: no later level A
        // packet reads them in Grand Chokmah and Engeve; sai_t00e has one reader object a field, an open item).
        // What a run does on the CPU depends on its data: the programs drop a batch that is off screen whole (no kick,
        // a short run), and kind 2 kicks its batch in pieces. So the GPU draws every candidate (an off-screen batch gives
        // no pixels), and the VU1 time the EE is charged for a skipped run is an estimate: the running mean of the cycle
        // counts of its key's checked runs (key = image, entry, ITOP, kind, the program's parameter qwords). A key is
        // checked on the CPU on its first run and on every kRecheck-th one: the run must end at its entry with vi15
        // unchanged, inside its cycle budget, and kick only what the skip stands for (vertex packets of the program's
        // templates, kind 2's two A+D packets); a failed check keeps the key on level A for good.
        // Debug: PS2X_LEVELB_LEARN_ONLY=1 (check every run, skip none: the numbers), PS2X_LEVELB_EXACT=1 (a skipped run's
        // cycle count and end pc from a throwaway CPU run of a copy, packets dropped: the EE timeline of the knob off).
        namespace real
        {
            constexpr uint32_t kSlots = 4096u, kRecheck = 64u, kRingSlack = 1024u;
            enum : uint8_t { kEmpty = 0, kLearning, kReady, kBad };
            enum : uint8_t { kWhyEnd = 1, kWhyScript = 2, kWhyBudget = 4 };
            struct Key
            {
                uint64_t hash = 0;
                uint64_t cycles16 = 0; // the mean cycle count of the checked runs, x 16
                uint32_t endPc = 0, seen = 0, uses = 0;
                uint8_t state = kEmpty;
            };
            struct Table
            {
                Key keys[kSlots];
                uint32_t used = 0;
            };
            struct Pending
            {
                bool active = false;
                uint8_t kind = 0;
                uint32_t pc = 0, top = 0, itop = 0, vi15 = 0;
                Key *key = nullptr;
                bool away = false; // offScreen() said so: must kick nothing
            };
            thread_local std::unique_ptr<Table> t_table;
            thread_local std::unique_ptr<uint8_t[]> t_mem0; // VU memory before a checked run
            thread_local Pending t_pending;
            thread_local uint32_t t_helloTick = 0u;
            std::atomic<uint32_t> g_seq{0u};
            bool g_learnOnly = false, g_exact = false;

            // A field batch (4 qwords a vertex) that lies outside one of the program's planes whole (behind the camera, or past one side of the
            // clipper's area), with a margin for the VU's rounding: none of its triangles leaves anything after the clipper.
            bool offScreen(const uint8_t *mem, uint32_t top, uint32_t itop)
            {
                float rows[4][4], scale[4], clipX[4], clipY[4];
                std::memcpy(rows, mem + 0x3F0u * 16u, sizeof rows);
                std::memcpy(scale, mem + 0x3F7u * 16u, 16);
                std::memcpy(clipX, mem + 0x3FDu * 16u, 16);
                std::memcpy(clipY, mem + 0x3FEu * 16u, 16);
                for (auto &row : rows)
                {
                    row[0] = (row[0] - row[3] * 0.5f) * scale[0] * clipX[1];
                    row[1] = (row[1] - row[3] * 0.5f) * scale[1] * clipY[1];
                }
                const float nearW = -clipX[2] / (1.0f + clipY[2]);
                if (!(nearW > 0.0f))
                    return false;
                uint32_t outside = 31u; // near, -x, +x, -y, +y: every vertex so far
                for (uint32_t k = 0; k < itop && outside; ++k)
                {
                    float p[4];
                    std::memcpy(p, mem + ((top + 4u * k) & 0x3FFu) * 16u, 16);
                    const float x = rows[3][0] + p[0] * rows[0][0] + p[1] * rows[1][0] + p[2] * rows[2][0];
                    const float y = rows[3][1] + p[0] * rows[0][1] + p[1] * rows[1][1] + p[2] * rows[2][1];
                    const float w = rows[3][3] + p[0] * rows[0][3] + p[1] * rows[1][3] + p[2] * rows[2][3];
                    const float margin = 1e-3f * (std::fabs(x) + std::fabs(y) + std::fabs(w)) + 0.01f;
                    outside &= (w < nearW - margin ? 1u : 0u) | (w + x < -margin ? 2u : 0u) | (w - x < -margin ? 4u : 0u) | (w + y < -margin ? 8u : 0u) |
                               (w - y < -margin ? 16u : 0u);
                }
                return outside != 0u;
            }

            uint64_t fnv(uint64_t h, const void *p, size_t n)
            {
                const auto *b = static_cast<const uint8_t *>(p);
                for (size_t i = 0; i < n; ++i)
                    h = (h ^ b[i]) * 0x100000001b3ull;
                return h;
            }

            Key *find(uint64_t hash)
            {
                if (!t_table)
                    t_table = std::make_unique<Table>();
                Table &t = *t_table;
                uint32_t i = static_cast<uint32_t>(hash) & (kSlots - 1u);
                for (uint32_t probe = 0; probe < 32u; ++probe, i = (i + 1u) & (kSlots - 1u))
                {
                    Key &k = t.keys[i];
                    if (k.state == kEmpty)
                    {
                        if (t.used >= kSlots / 2u)
                            return nullptr;
                        ++t.used;
                        k.hash = hash;
                        k.state = kLearning;
                        return &k;
                    }
                    if (k.hash == hash)
                        return &k;
                }
                return nullptr;
            }

            // One kicked packet of vertex data: PACKED GIF tags whose yzw (PRE, PRIM, FLG, NREG, REGS) are the program's
            // template qword's, vertex registers only (RGBAQ, ST, UV, XYZF2, XYZ2, FOG, NOP), ending at an EOP tag.
            bool vertexPacket(const std::vector<uint8_t> &p, const uint8_t *templ)
            {
                size_t at = 0;
                while (at + 16u <= p.size())
                {
                    uint64_t lo, regs;
                    std::memcpy(&lo, p.data() + at, 8);
                    std::memcpy(&regs, p.data() + at + 8, 8);
                    if (std::memcmp(p.data() + at + 4, templ + 4, 12) != 0 || ((lo >> 58) & 3u) != 0u)
                        return false;
                    const uint32_t nreg = ((lo >> 60) & 0xFu) ? static_cast<uint32_t>((lo >> 60) & 0xFu) : 16u;
                    for (uint32_t k = 0; k < nreg; ++k)
                    {
                        const uint32_t reg = static_cast<uint32_t>(regs >> (4u * k)) & 0xFu;
                        if (!(reg == 1u || reg == 2u || reg == 3u || reg == 4u || reg == 5u || reg == 0xAu || reg == 0xFu))
                            return false;
                    }
                    at += 16u + static_cast<size_t>(lo & 0x7FFFu) * nreg * 16u;
                    if (lo & 0x8000u)
                        return at <= p.size();
                }
                return false;
            }

            // The size (bytes) of the A+D packet the program kicks from VU address q (one PACKED A+D tag, EOP), 0 if it is not one.
            uint32_t adPacket(const uint8_t *mem, uint32_t q)
            {
                uint64_t lo, regs;
                std::memcpy(&lo, mem + q * 16u, 8);
                std::memcpy(&regs, mem + q * 16u + 8u, 8);
                const uint32_t nloop = static_cast<uint32_t>(lo & 0x7FFFu);
                if (!(lo & 0x8000u) || ((lo >> 58) & 3u) != 0u || ((lo >> 60) & 0xFu) != 1u || (regs & 0xFu) != 0xEu || nloop == 0u ||
                    nloop > 63u || q + 1u + nloop > 0x400u)
                    return 0u;
                return 16u * (1u + nloop);
            }

            bool samePacket(const std::vector<uint8_t> &p, const uint8_t *mem, uint32_t q)
            {
                const uint32_t size = adPacket(mem, q);
                return size && p.size() == size && std::memcmp(p.data(), mem + q * 16u, size) == 0;
            }

            // The index of the first kicked packet the skip does not stand for (-1: none). Kinds 0, 1, 3: vertex packets
            // of template 0x3FA. Kinds 2 and 4: also vertex packets of template 0x3BC and the A+D packets at 0x3BD and 0x3C0.
            // Any number of them, none too (a batch off screen). mem: VU memory before the run.
            int scriptFault(const std::vector<std::vector<uint8_t>> &packets, const uint8_t *mem, uint8_t kind)
            {
                for (size_t i = 0; i < packets.size(); ++i)
                {
                    const auto &p = packets[i];
                    if (vertexPacket(p, mem + 0x3FAu * 16u))
                        continue;
                    if (toa_lbgpu::twoPass(kind) && (vertexPacket(p, mem + 0x3BCu * 16u) || samePacket(p, mem, 0x3BDu) || samePacket(p, mem, 0x3C0u)))
                        continue;
                    return static_cast<int>(i);
                }
                return -1;
            }

            // A+D packet of PRIM (when the template's PRE is set) and the given markers.
            void sendMarkers(PS2Memory *memory, const uint8_t *templ, const uint64_t *marks, uint32_t count)
            {
                alignas(16) uint8_t packet[16 * 5];
                uint64_t ad[4][2];
                uint32_t n = 0;
                uint64_t lo;
                std::memcpy(&lo, templ, 8);
                if ((lo >> 46) & 1u)
                    ad[n][0] = (lo >> 47) & 0x7FFu, ad[n++][1] = 0x00u; // PRIM
                for (uint32_t i = 0; i < count && n < 4u; ++i)
                    ad[n][0] = marks[i], ad[n++][1] = toa_lbgpu::kMarkerReg;
                const uint64_t tagLo = n | (1ull << 15) | (1ull << 60), tagHi = 0xEull;
                std::memcpy(packet, &tagLo, 8);
                std::memcpy(packet + 8, &tagHi, 8);
                std::memcpy(packet + 16, ad, 16u * n);
                memory->submitGifPacket(GifPathId::Path1, packet, 16u * (1u + n));
            }

            // Phase 1 / 2 of a checked run.
            void check(const Pending &p, const VU1State &state, const uint8_t *data, int phase)
            {
                toa_lbgpu::VuCounters &c = toa_lbgpu::g_vu;
                const toa_lbgpu::VuSkip &skip = toa_lbgpu::t_skip;
                Key &k = *p.key;
                c.checked.fetch_add(1u, std::memory_order_relaxed);
                const uint64_t cycles = state.cycles - skip.cycleStart;
                const size_t kicks = skip.packets ? skip.packets->size() : 0u;
                const int fault = skip.packets ? scriptFault(*skip.packets, t_mem0.get(), p.kind) : -1;
                const uint8_t why = (phase == 2 ? kWhyBudget : 0u) |
                                    (state.pc != p.pc || static_cast<uint32_t>(state.vi[15]) != p.vi15 ? kWhyEnd : 0u) |
                                    (fault >= 0 ? kWhyScript : 0u);
                if (!kicks)
                    c.noKick.fetch_add(1u, std::memory_order_relaxed);
                else if (p.away)
                    c.awayWrong.fetch_add(1u, std::memory_order_relaxed);
                const uint32_t stride = p.kind == 1u ? 5u : 4u;
                for (uint32_t q = 0; q < stride * p.itop; ++q)
                {
                    const uint32_t a = ((p.top + q) & 0x3FFu) * 16u;
                    if (std::memcmp(t_mem0.get() + a, data + a, 16) != 0)
                    {
                        c.inPlace.fetch_add(1u, std::memory_order_relaxed); // the run wrote its input block (not reproduced)
                        break;
                    }
                }
                if (why)
                {
                    static std::atomic<uint32_t> shown{0u};
                    if (shown.fetch_add(1u, std::memory_order_relaxed) < 24u)
                    {
                        uint64_t tag[2] = {0u, 0u};
                        if (fault >= 0 && (*skip.packets)[static_cast<size_t>(fault)].size() >= 16u)
                            std::memcpy(tag, (*skip.packets)[static_cast<size_t>(fault)].data(), 16);
                        std::fprintf(stderr, "[lbgpu] check failed (%s%s%s): key %016llx kind %u entry %04x top %03x itop %u: end pc %04x vi15 %x -> %x, "
                                             "%llu cycles, %zu packets, packet %d tag %016llx %016llx\n",
                                     (why & kWhyBudget) ? "cycle budget " : "", (why & kWhyEnd) ? "end pc / vi15 " : "",
                                     (why & kWhyScript) ? "kick packets" : "", static_cast<unsigned long long>(k.hash), p.kind, p.pc, p.top,
                                     p.itop, state.pc, p.vi15, static_cast<uint32_t>(state.vi[15]), static_cast<unsigned long long>(cycles), kicks,
                                     fault, static_cast<unsigned long long>(tag[0]), static_cast<unsigned long long>(tag[1]));
                    }
                    if (why & kWhyBudget)
                        c.fails[2].fetch_add(1u, std::memory_order_relaxed);
                    if (why & kWhyEnd)
                        c.fails[0].fetch_add(1u, std::memory_order_relaxed);
                    if (why & kWhyScript)
                        c.fails[1].fetch_add(1u, std::memory_order_relaxed);
                    if (!g_learnOnly)
                        k.state = kBad;
                    return;
                }
                // the estimate against this run (how far a skipped run's charged time is off), then the new mean
                if (k.seen)
                {
                    const uint64_t estimate = k.cycles16 >> 4;
                    c.checkedCycles.fetch_add(cycles, std::memory_order_relaxed);
                    c.estimateCycles.fetch_add(estimate, std::memory_order_relaxed);
                    c.estimateError.fetch_add(estimate > cycles ? estimate - cycles : cycles - estimate, std::memory_order_relaxed);
                    k.cycles16 = static_cast<uint64_t>(static_cast<int64_t>(k.cycles16) +
                                                       (static_cast<int64_t>(cycles << 4) - static_cast<int64_t>(k.cycles16)) / 8);
                }
                else
                    k.cycles16 = cycles << 4;
                k.endPc = state.pc;
                ++k.seen;
                if (k.state == kLearning && !g_learnOnly)
                    k.state = kReady;
            }

            void observe(VU1Interpreter &vu, const uint8_t *code, const uint8_t *data, uint32_t dataSize, PS2Memory *memory,
                         uint32_t, bool, int phase)
            {
                toa_lbgpu::VuCounters &c = toa_lbgpu::g_vu;
                toa_lbgpu::VuSkip &skip = toa_lbgpu::t_skip;
                const VU1State &state = vu.state();
                if (phase != 0)
                {
                    if (t_pending.active && phase != 3)
                    {
                        const Pending p = t_pending;
                        t_pending.active = false;
                        check(p, state, data, phase);
                    }
                    return;
                }
                t_pending.active = false;
                if (dataSize < 0x4000u || !memory)
                    return;
                if (!toa_lbgpu::g_take.load(std::memory_order_relaxed)) // PS2X_LEVELB_AT60=auto: not now
                    return void(c.gated.fetch_add(1u, std::memory_order_relaxed));
                c.runs.fetch_add(1u, std::memory_order_relaxed);
                Image *image = imageFor(counter(), code, memory);
                const uint32_t pc = state.pc;
                if (pc == 0u)
                    return; // a setup run stays on the CPU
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
                const Family family = image->best >= 0 ? familyOfEntry(image->pcs[image->best]) : kOther;
                const bool scroll = (image->traceHash >> 48) == 0xDFCCu;
                const Kind fits = classify(data, family, scroll, state.top, state.itop);
                const bool cut = (fits == kNear || fits == kLevelB) && toa_lbgpu::cutTakes(data, kindOf(family), state.itop) && (fits == kNear || leavesBox(data, state.top, state.itop));
                if (fits != kLevelB && !cut)
                    return;
                c.candidates.fetch_add(1u, std::memory_order_relaxed);
                if (fieldLights(family))
                {
                    uint32_t next;
                    float morph;
                    std::memcpy(&next, data + 0x3D5u * 16u + 12u, 4);
                    std::memcpy(&morph, data + 0x3FCu * 16u + 12u, 4);
                    if (next == 1u || next == 2u || next == 0x80u || next == 0x81u || next == 0x82u)
                        return void(c.lights.fetch_add(1u, std::memory_order_relaxed));
                    if (morph != 0.0f)
                        return void(c.morphs.fetch_add(1u, std::memory_order_relaxed));
                }
                if (pc != image->pcs[image->best])
                    return void(c.otherEntry.fetch_add(1u, std::memory_order_relaxed));
                const uint32_t top = state.top & 0x3FFu, itop = state.itop;
                if (itop == 0u || itop > 256u)
                    return void(c.bigItop.fetch_add(1u, std::memory_order_relaxed));
                const uint8_t kind = kindOf(family);
                uint64_t h = fnv(0xcbf29ce484222325ull, &image->traceHash, 8);
                const uint32_t words[3] = {pc, itop, kind | (cut ? 0x100u : 0u)};
                h = fnv(h, words, sizeof words);
                h = fnv(h, data + 0x3FFu * 16u, 16);
                h = fnv(h, data + 0x3FAu * 16u, 16);
                h = fnv(h, data + 0x3D4u * 16u + 12u, 4);
                h = fnv(h, data + 0x3D5u * 16u + 12u, 4);
                if (toa_lbgpu::twoPass(kind))
                {
                    h = fnv(h, data + 0x3BCu * 16u, 32); // the second template and the first A+D packet's tag
                    h = fnv(h, data + 0x3C0u * 16u, 16); // the second A+D packet's tag
                }
                Key *key = find(h);
                if (!key)
                    return void(c.tableFull.fetch_add(1u, std::memory_order_relaxed));
                if (key->state == kBad)
                    return void(c.badKey.fetch_add(1u, std::memory_order_relaxed));
                if (key->state == kReady && (++key->uses % kRecheck) != 0u)
                {
                    if (!toa_lbgpu::g_ready.load(std::memory_order_acquire))
                    {
                        if ((t_helloTick++ & 63u) == 0u)
                        {
                            c.hello.fetch_add(1u, std::memory_order_relaxed);
                            mark(memory, toa_lbgpu::realMarker(toa_lbgpu::kRealHello, 0u));
                        }
                        return void(c.notReady.fetch_add(1u, std::memory_order_relaxed));
                    }
                    if (cut && kind == 0u && offScreen(data, top, itop))
                    {
                        // the program kicks nothing for it: nothing goes to the card
                        skip.take = true;
                        skip.exact = g_exact;
                        skip.cycles = key->cycles16 >> 4;
                        skip.endPc = key->endPc;
                        c.taken.fetch_add(1u, std::memory_order_relaxed);
                        c.away.fetch_add(1u, std::memory_order_relaxed);
                        return;
                    }
                    const uint32_t seq = g_seq.load(std::memory_order_relaxed) + 1u;
                    const uint32_t ahead = seq - toa_lbgpu::g_consumed.load(std::memory_order_acquire);
                    if (seq == 0u || ahead >= toa_lbgpu::kRuns - kRingSlack)
                        return void(c.pressure.fetch_add(1u, std::memory_order_relaxed));
                    if (ahead > c.ahead.load(std::memory_order_relaxed)) // this thread is the only writer
                        c.ahead.store(ahead, std::memory_order_relaxed);
                    uint32_t ad0 = 0u, ad1 = 0u;
                    if (toa_lbgpu::twoPass(kind) && (!(ad0 = adPacket(data, 0x3BDu)) || !(ad1 = adPacket(data, 0x3C0u))))
                        return void(c.badKey.fetch_add(1u, std::memory_order_relaxed)); // not the packets the key was checked with
                    g_seq.store(seq, std::memory_order_relaxed);
                    fillRun(seq, data, kind, top, itop, cut);
                    c.cuts.fetch_add(cut ? 1u : 0u, std::memory_order_relaxed);
                    if (toa_lbgpu::twoPass(kind))
                    {
                        const uint64_t begin = toa_lbgpu::realMarker(toa_lbgpu::kRealBegin, seq);
                        const uint64_t passEnd[2] = {toa_lbgpu::realMarker(toa_lbgpu::kRealPass, seq), toa_lbgpu::realMarker(toa_lbgpu::kRealEnd, seq)};
                        memory->submitGifPacket(GifPathId::Path1, data + 0x3BDu * 16u, ad0);
                        sendMarkers(memory, data + 0x3FAu * 16u, &begin, 1u);
                        memory->submitGifPacket(GifPathId::Path1, data + 0x3C0u * 16u, ad1);
                        sendMarkers(memory, data + 0x3BCu * 16u, passEnd, 2u);
                    }
                    else
                    {
                        const uint64_t both[2] = {toa_lbgpu::realMarker(toa_lbgpu::kRealBegin, seq), toa_lbgpu::realMarker(toa_lbgpu::kRealEnd, seq)};
                        sendMarkers(memory, data + 0x3FAu * 16u, both, 2u);
                    }
                    skip.take = true;
                    skip.exact = g_exact;
                    skip.cycles = key->cycles16 >> 4;
                    skip.endPc = key->endPc;
                    c.taken.fetch_add(1u, std::memory_order_relaxed);
                    return;
                }
                // a key's first run, a recheck, or (learn only) every run: on the CPU, its packets kept, checked at phase 1 / 2
                if (!t_mem0)
                    t_mem0 = std::make_unique<uint8_t[]>(0x4000u);
                std::memcpy(t_mem0.get(), data, 0x4000u);
                t_pending = Pending{true, kind, pc, top, itop, static_cast<uint32_t>(state.vi[15]), key, cut && kind == 0u && offScreen(data, top, itop)};
                skip.capture = true;
            }

            void atExit()
            {
                ps2xSetVu1RunObserver(nullptr);
                const toa_lbgpu::VuCounters &c = toa_lbgpu::g_vu;
                const auto v = [](const std::atomic<uint64_t> &a) { return static_cast<unsigned long long>(a.load()); };
                const double est = c.checkedCycles.load() ? 100.0 / static_cast<double>(c.checkedCycles.load()) : 0.0;
                std::fprintf(stderr, "[lbgpu] level B at exit: %llu runs, %llu candidates, %llu taken (%llu cut at the camera, %llu behind it or beside the picture and not drawn, %llu such ones wrong); kept on A: %llu light lists, %llu morphs, "
                                     "%llu other entries, %llu ITOP, %llu not ready, %llu ring full, %llu table full, %llu bad keys; "
                                     "%llu checked on the CPU (%llu without a kick, %llu wrote their input block; fails: end %llu, packets %llu, "
                                     "budget %llu); cycle estimate %.1f %% of the checked runs' cycles, mean error %.1f %%; %llu hello, %llu lost; ring: at most %u of %u waiting\n",
                             v(c.runs), v(c.candidates), v(c.taken), v(c.cuts), v(c.away), v(c.awayWrong), v(c.lights), v(c.morphs), v(c.otherEntry), v(c.bigItop), v(c.notReady),
                             v(c.pressure), v(c.tableFull), v(c.badKey), v(c.checked), v(c.noKick), v(c.inPlace), v(c.fails[0]), v(c.fails[1]),
                             v(c.fails[2]), est * static_cast<double>(c.estimateCycles.load()), est * static_cast<double>(c.estimateError.load()),
                             v(c.hello), v(toa_lbgpu::g_lost), c.ahead.load(), toa_lbgpu::kRuns);
            }
        }

        void atExit()
        {
            ps2xSetVu1RunObserver(nullptr);
            std::fprintf(stderr, "[lbgpu] VU side at exit: %llu runs seen, %llu level B runs marked, %.1f qwords copied a run; level A by rule: %llu light lists, %llu morphs\n",
                         static_cast<unsigned long long>(g_seen.load()), static_cast<unsigned long long>(g_runsMarked.load()),
                         g_runsMarked.load() ? static_cast<double>(g_qwords.load()) / static_cast<double>(g_runsMarked.load()) : 0.0,
                         static_cast<unsigned long long>(g_dropLights.load()), static_cast<unsigned long long>(g_dropMorph.load()));
        }

        // Level B's start: run by main() through toa_lbgpu::start() after src/main.cpp's toa.ini knob list, so the
        // list's above-60 default (PS2X_LEVELB=1 with PS2X_FRAME_RATE_COOKED60=0) counts. A program that does not call
        // start() has level B off.
        bool startLevelB()
        {
            if (const char *levelb = std::getenv("PS2X_LEVELB"); levelb && *levelb && std::strcmp(levelb, "0") != 0)
            {
                const char *gpuMode = std::getenv("PS2X_LEVELB_GPU");
                if (std::strcmp(levelb, "1") != 0)
                    std::fprintf(stderr, "[lbgpu] PS2X_LEVELB=%s: use 1; off\n", levelb);
                else if (gpuMode && *gpuMode && std::strcmp(gpuMode, "0") != 0)
                    std::fprintf(stderr, "[lbgpu] PS2X_LEVELB=1 with PS2X_LEVELB_GPU=%s: one of the two; off\n", gpuMode);
                else if (const char *output = toa_lbgpu::needsEveryRun())
                    std::fprintf(stderr, "[lbgpu] PS2X_LEVELB=1 with %s set: its output needs every VU1 run; level B off\n", output);
                else if (g_started || lbc::g_counting)
                    std::fprintf(stderr, "[lbgpu] the VU1 run observer is taken (PS2X_VU1_GPU=verify or PS2X_LEVELB_COUNT); level B off\n");
                else if (const char *cooked = std::getenv("PS2X_FRAME_RATE_COOKED60"); cooked && *cooked && std::strtol(cooked, nullptr, 10) != 0 && !toa_lbgpu::markBatchesAsked())
                    // With the cooked stream only the outer front end sees the markers, so nothing would be taken (at 60 it
                    // sends them on as batches: PS2X_LEVELB_AT60).
                    std::fprintf(stderr, "[lbgpu] PS2X_LEVELB=1 with PS2X_FRAME_RATE_COOKED60=%s set: level B needs COOKED60=0 (the GS "
                                         "thread's front end sees its markers only in the raw stream); level B off\n", cooked);
                else if (!(toa_lbgpu::g_runs = new (std::nothrow) toa_lbgpu::Run[toa_lbgpu::kRuns]))
                    std::fprintf(stderr, "[lbgpu] no memory for the %u-run ring (%zu MB); level B off\n", toa_lbgpu::kRuns,
                                 sizeof(toa_lbgpu::Run) * toa_lbgpu::kRuns >> 20);
                else
                {
                    // Level B brings COOKED60=0 when it is not set (main.cpp's above-60 list sets it to 0 already
                    // when level B is on; this covers 60 and the other renderers).
                    if ((!cooked || !*cooked) && !toa_lbgpu::markBatchesAsked())
                    {
#if defined(_WIN32)
                        _putenv_s("PS2X_FRAME_RATE_COOKED60", "0");
#else
                        setenv("PS2X_FRAME_RATE_COOKED60", "0", 1);
#endif
                        std::fprintf(stderr, "[lbgpu] PS2X_LEVELB=1: PS2X_FRAME_RATE_COOKED60=0 set (it was unset; level B needs the raw "
                                             "stream on the GS thread)\n");
                    }
                    const char *learn = std::getenv("PS2X_LEVELB_LEARN_ONLY");
                    real::g_learnOnly = learn && std::strcmp(learn, "1") == 0;
                    const char *exact = std::getenv("PS2X_LEVELB_EXACT");
                    real::g_exact = exact && std::strcmp(exact, "1") == 0;
                    if (toa_lbgpu::autoAsked() && toa_lbgpu::at60Asked())
                        toa_lbgpu::g_take.store(false, std::memory_order_relaxed); // the field60 guard opens it
                    toa_lbgpu::g_mode = 4;
                    std::fprintf(stderr, "[lbgpu] level B mode 4 (PS2X_LEVELB=1): level B runs drawn by vs_vu1, not run on the VU (a key's first "
                                         "run and every %u-th one checked on the CPU), %u-run ring%s%s\n",
                                 real::kRecheck, toa_lbgpu::kRuns,
                                 real::g_learnOnly ? "; PS2X_LEVELB_LEARN_ONLY=1: every run checked on the CPU, none skipped" : "",
                                 real::g_exact ? "; PS2X_LEVELB_EXACT=1: a skipped run's cycles from a throwaway CPU run" : "");
                    std::atexit(real::atExit);
                    ps2xSetVu1RunObserver(real::observe);
                    return true;
                }
                return false;
            }
            const char *value = std::getenv("PS2X_LEVELB_GPU");
            if (!value || !*value || std::strcmp(value, "0") == 0)
                return false;
            const int mode = std::atoi(value);
            if (mode < 1 || mode > 3)
            {
                std::fprintf(stderr, "[lbgpu] PS2X_LEVELB_GPU=%s: use 1 (mark), 2 (run) or 3 (merge); off\n", value);
                return false;
            }
            if (g_started || lbc::g_counting)
            {
                std::fprintf(stderr, "[lbgpu] the VU1 run observer is taken (PS2X_VU1_GPU=verify or PS2X_LEVELB_COUNT); off\n");
                return false;
            }
            toa_lbgpu::g_runs = new toa_lbgpu::Run[toa_lbgpu::kRuns];
            toa_lbgpu::g_mode = mode;
            std::fprintf(stderr, "[lbgpu] debug mode %d (%s): level B runs (level B rule) marked in the PATH1 stream, %u-run ring\n", mode,
                         mode == 1 ? "mark" : mode == 2 ? "run: vs_vu1 draws per run" : "merge: instanced vs_vu1 draws", toa_lbgpu::kRuns);
            std::atexit(atExit);
            ps2xSetVu1RunObserver(observe);
            return true;
        }
    }
}

void toa_lbgpu::start()
{
    static bool started = false; // once: a second call does nothing
    if (!started)
    {
        started = true;
        lbg::startLevelB();
    }
}
