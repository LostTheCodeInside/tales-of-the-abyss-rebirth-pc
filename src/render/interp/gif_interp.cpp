// In-between frames on the PCSX2 GS path: see gif_interp.h and docs/findings/021-high-fps.md.
#include "gif_interp.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <cstdlib>

namespace toa::interp
{
// nft-warp (PS2X_FRAME_RATE_WARP): picture-only mode. The in-between images are made on the GPU from the kept real pictures, so the frame is
// not matched against the previous one and no pass is patched: the cut test uses the draw states only (the share of the area whose state the
// previous frame had). A process-wide flag (not a Config field: Config is built by other callers with their own copy of the header).
static std::atomic<bool> g_pictureOnly{false};
void SetPictureOnly(bool on) { g_pictureOnly.store(on, std::memory_order_relaxed); }

const char *WhyText(Why why)
{
    switch (why) // no default: a new code without a text is a -Wswitch warning
    {
    case Why::None: return "";
    case Why::NoPrevious: return "no previous frame";
    case Why::Continuation: return "partly sent before (flush)";
    case Why::Readback: return "read-back";
    case Why::Mixed: return "tag drew into both buffers";
    case Why::UnknownState: return "register not known at the start";
    case Why::NoInbetween: return "no in-between wanted";
    case Why::MatchOverBudget: return "match over budget";
    case Why::NoPresentSlot: return "no present slot before the frame";
    case Why::Count: break;
    }
    return "?";
}

namespace
{
// GS register addresses.
enum : uint8_t
{
    R_PRIM = 0x00, R_RGBAQ = 0x01, R_ST = 0x02, R_UV = 0x03, R_XYZF2 = 0x04, R_XYZ2 = 0x05, R_TEX0_1 = 0x06,
    R_CLAMP_1 = 0x08, R_FOG = 0x0A, R_XYZF3 = 0x0C, R_XYZ3 = 0x0D, R_TEX1_1 = 0x14, R_TEX2_1 = 0x16,
    R_XYOFFSET_1 = 0x18, R_PRMODECONT = 0x1A, R_PRMODE = 0x1B, R_TEXA = 0x3B, R_FOGCOL = 0x3D, R_TEXFLUSH = 0x3F,
    R_SCISSOR_1 = 0x40, R_ALPHA_1 = 0x42, R_DTHE = 0x45, R_COLCLAMP = 0x46, R_TEST_1 = 0x47, R_PABE = 0x49,
    R_FBA_1 = 0x4A, R_FRAME_1 = 0x4C, R_ZBUF_1 = 0x4E, R_BITBLTBUF = 0x50, R_TRXPOS = 0x51, R_TRXREG = 0x52, R_TRXDIR = 0x53,
    R_HWREG = 0x54, R_SIGNAL = 0x60, R_LABEL = 0x62, R_COUNT = 0x63,
};

// What a vertex attribute write looks like in the segment's bytes (packed: a qword; raw: a 64-bit register value).
enum WriteKind : uint8_t
{
    W_PXYZF2, W_PXYZ2, W_PST, W_PRGBA, W_PUV, W_PFOG, W_RXYZF2, W_RXYZ2, W_RST, W_RRGBAQ, W_RUV, W_RFOG,
    W_PSTONLY, W_PSTQ, // a packed ST whose S, T and Q belong to different vertices: S and T alone, Q alone
};

// Registers whose value at a segment's start matters only if the segment reads it before writing it (the transfer
// registers, read when TRXDIR starts a transfer); for the others any write needs the start value. Vertex attributes
// are not in this list: with UV handled this way fight-728 frame 34 left its next four real images different.
bool readTracked(uint8_t a)
{
    return a == 0x50 || a == 0x51 || a == 0x52;
}

bool restorable(uint8_t a)
{
    switch (a)
    {
    case 0x00: case 0x01: case 0x02: case 0x03: case 0x06: case 0x07: case 0x08: case 0x09: case 0x0A:
    case 0x14: case 0x15: case 0x16: case 0x17: case 0x18: case 0x19: case 0x1A: case 0x1B: case 0x1C: case 0x22:
    case 0x34: case 0x35: case 0x36: case 0x37: case 0x3B: case 0x3D: case 0x40: case 0x41: case 0x42:
    case 0x43: case 0x44: case 0x45: case 0x46: case 0x47: case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C:
    case 0x4D: case 0x4E: case 0x4F: case 0x50: case 0x51: case 0x52:
        return true;
    default:
        return false;
    }
}

inline uint64_t mix(uint64_t h, uint64_t v)
{
    h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    h ^= h >> 31;
    h *= 0xBF58476D1CE4E5B9ull;
    return h ^ (h >> 29);
}

inline uint64_t rd64(const uint8_t *p)
{
    uint64_t v;
    std::memcpy(&v, p, 8);
    return v;
}
inline uint32_t rd32(const uint8_t *p)
{
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}
inline void wr64(uint8_t *p, uint64_t v) { std::memcpy(p, &v, 8); }
inline void wr32(uint8_t *p, uint32_t v) { std::memcpy(p, &v, 4); }
inline float asFloat(uint32_t v)
{
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}
inline uint32_t asBits(float f)
{
    uint32_t v;
    std::memcpy(&v, &f, 4);
    return v;
}

bool clutFormat(uint32_t psm) { return psm == 0x13 || psm == 0x14 || psm == 0x1B || psm == 0x24 || psm == 0x2C; }

uint32_t transferBits(uint32_t psm)
{
    switch (psm)
    {
    case 0x01: case 0x31: return 24;
    case 0x02: case 0x0A: case 0x32: case 0x3A: return 16;
    case 0x13: case 0x1B: return 8;
    case 0x14: case 0x24: case 0x2C: return 4;
    default: return 32;
    }
}

double lerp(double a, double b, float t) { return a + (b - a) * t; }

int64_t clampRound(double v, int64_t lo, int64_t hi)
{
    if (!(v == v))
        return lo;
    const double r = std::floor(v + 0.5);
    return r < static_cast<double>(lo) ? lo : r > static_cast<double>(hi) ? hi : static_cast<int64_t>(r);
}

float lerpFloat(float a, float b, float t)
{
    if (!std::isfinite(a) || !std::isfinite(b))
        return b;
    return static_cast<float>(lerp(a, b, t));
}
} // namespace

void Interpolator::Fifo::Reset(size_t items)
{
    size_t cap = 64;
    while (cap < items * 2u)
        cap <<= 1;
    mask = cap - 1u;
    key.resize(cap);
    head.resize(cap);
    tail.resize(cap);
    occupied.assign(cap, 0);
    next.assign(items, -1);
}

size_t Interpolator::Fifo::Slot(uint64_t k) const
{
    size_t i = static_cast<size_t>(k ^ (k >> 31)) & mask;
    while (occupied[i] && key[i] != k)
        i = (i + 1u) & mask;
    return i;
}

void Interpolator::Fifo::Push(uint64_t k, uint32_t index)
{
    const size_t i = Slot(k);
    if (!occupied[i])
    {
        occupied[i] = 1;
        key[i] = k;
        head[i] = tail[i] = static_cast<int32_t>(index);
        return;
    }
    if (head[i] < 0)
        head[i] = static_cast<int32_t>(index);
    else
        next[static_cast<size_t>(tail[i])] = static_cast<int32_t>(index);
    tail[i] = static_cast<int32_t>(index);
}

int32_t Interpolator::Fifo::Peek(uint64_t k) const
{
    const size_t i = Slot(k);
    return occupied[i] ? head[i] : -1;
}

int32_t Interpolator::Fifo::Pop(uint64_t k)
{
    const size_t i = Slot(k);
    if (!occupied[i] || head[i] < 0)
        return -1;
    const int32_t index = head[i];
    head[i] = next[static_cast<size_t>(index)];
    return index;
}

template <typename Score>
int32_t Interpolator::Fifo::Take(uint64_t k, uint32_t window, float limit, Score score, const uint8_t *skip)
{
    const size_t i = Slot(k);
    if (!occupied[i] || head[i] < 0)
        return -1;
    int32_t best = -1, bestPrev = -1, prev = -1;
    float bestScore = limit;
    for (int32_t at = head[i]; at >= 0 && window > 0; prev = at, at = next[static_cast<size_t>(at)], --window)
    {
        while (skip && at >= 0 && skip[static_cast<size_t>(at)])
        {
            // Taken outside the table: unlinked here, as if the table had removed it then.
            const int32_t after = next[static_cast<size_t>(at)];
            if (prev < 0)
                head[i] = after;
            else
                next[static_cast<size_t>(prev)] = after;
            if (tail[i] == at)
                tail[i] = prev;
            at = after;
        }
        if (at < 0)
            break;
        const float s = score(static_cast<uint32_t>(at));
        if (s <= bestScore)
        {
            bestScore = s;
            best = at;
            bestPrev = prev;
            if (s <= 0.5f) // as good as unmoved
                break;
        }
    }
    if (best < 0)
        return -1;
    const int32_t after = next[static_cast<size_t>(best)];
    if (bestPrev < 0)
        head[i] = after;
    else
        next[static_cast<size_t>(bestPrev)] = after;
    if (tail[i] == best)
        tail[i] = bestPrev;
    return best;
}

void Interpolator::KeyCount::Reset(size_t items)
{
    size_t cap = 64;
    while (cap < items * 2u)
        cap <<= 1;
    mask = cap - 1u;
    key.resize(cap);
    count.resize(cap);
    occupied.assign(cap, 0);
}

uint32_t &Interpolator::KeyCount::At(uint64_t k)
{
    size_t i = static_cast<size_t>(k ^ (k >> 31)) & mask;
    while (occupied[i] && key[i] != k)
        i = (i + 1u) & mask;
    if (!occupied[i])
    {
        occupied[i] = 1;
        key[i] = k;
        count[i] = 0;
    }
    return count[i];
}

uint32_t Interpolator::KeyCount::Get(uint64_t k) const
{
    size_t i = static_cast<size_t>(k ^ (k >> 31)) & mask;
    while (occupied[i] && key[i] != k)
        i = (i + 1u) & mask;
    return occupied[i] ? count[i] : 0u;
}

Interpolator::Interpolator(Sink &sink, const Config &config) : m_sink(sink), m_config(config)
{
    m_queue.fill(-1);
    m_held.emplace_back();
    StartSegment(false);
}

void Interpolator::StartSegment(bool fromTagStart)
{
    Segment &seg = m_held.back();
    seg.start = m_regs;
    seg.startKnown = m_known;
    if (fromTagStart) // the registers as they were before the current tag
        for (auto it = m_undo.rbegin(); it != m_undo.rend(); ++it)
        {
            seg.start[it->addr] = it->value;
            seg.startKnown[it->addr] = it->known;
        }
}

// ---------------------------------------------------------------------------------------------------------------
// Parsing

void Interpolator::Gif(const uint8_t *data, uint32_t qwc)
{
    const auto t0 = std::chrono::steady_clock::now();
    const size_t size = static_cast<size_t>(qwc) * 16u;
    if (m_pending.empty())
    {
        const size_t used = Consume(data, size);
        m_pending.assign(data + used, data + size);
    }
    else
    {
        m_pending.insert(m_pending.end(), data, data + size);
        const size_t used = Consume(m_pending.data(), m_pending.size());
        m_pending.erase(m_pending.begin(), m_pending.begin() + static_cast<std::ptrdiff_t>(used));
    }
    m_totals.parseMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

size_t Interpolator::Consume(const uint8_t *data, size_t bytes)
{
    size_t at = 0;
    while (bytes - at >= 16u)
    {
        size_t size = 0;
        if (!ParseTag(data + at, bytes - at, size))
            break;
        at += size;
        ++m_totals.tags;
        m_totals.bytes += size;
        Segment &seg = m_held.back();
        if (!m_config.hold)
        {
            Emit(seg, true);
            seg.bytes.clear();
            seg.writes.clear();
            seg.verts.clear();
            seg.prims.clear();
            m_queue.fill(-1);
        }
        if (m_tagReadback)
        {
            // The caller reads the FIFO next: everything up to and including this tag must be in the GS.
            Flush();
            m_sink.Readback(m_readbackQwc);
            ++m_totals.readbacks;
            m_tagReadback = false;
        }
        else if (m_config.hold && m_held.size() > 0)
        {
            size_t held = 0;
            for (const Segment &s : m_held)
                held += s.bytes.size();
            if (held > m_config.maxHeldBytes)
                Flush();
        }
    }
    return at;
}

// One GIF tag and its data, appended to the open segment. size: its bytes; false: not all of it is here yet.
bool Interpolator::ParseTag(const uint8_t *tag, size_t avail, size_t &size)
{
    const uint64_t lo = rd64(tag), hi = rd64(tag + 8);
    const uint32_t nloop = static_cast<uint32_t>(lo & 0x7FFFu);
    const bool pre = (lo >> 46) & 1u;
    const uint32_t flg = static_cast<uint32_t>((lo >> 58) & 3u);
    uint32_t nreg = static_cast<uint32_t>((lo >> 60) & 0xFu);
    if (nreg == 0u)
        nreg = 16u;
    size_t qwords = flg == 0u ? static_cast<size_t>(nloop) * nreg
                  : flg == 1u ? (static_cast<size_t>(nloop) * nreg + 1u) / 2u
                              : nloop;
    size = 16u + qwords * 16u;
    if (avail < size)
        return false;

    Segment &seg = m_held.back();
    m_tagByte = seg.bytes.size();
    m_tagWrite = seg.writes.size();
    m_tagVert = seg.verts.size();
    m_tagPrim = seg.prims.size();
    m_undo.clear();
    m_tagWritten.fill(0);
    m_tagRead.fill(0);
    m_tagFirstDisplay = -1;
    m_tagMixed = false;
    seg.bytes.insert(seg.bytes.end(), tag, tag + size);
    const uint8_t *base = seg.bytes.data();
    const uint32_t off0 = static_cast<uint32_t>(m_tagByte);
    ++seg.tags;

    auto addWrite = [&](uint32_t off, uint8_t kind) {
        if (!m_config.hold)
            return -1;
        seg.writes.push_back({off, kind});
        return static_cast<int32_t>(seg.writes.size() - 1u);
    };

    if (flg == 0u)
    {
        if (pre)
            WriteReg(R_PRIM, (lo >> 47) & 0x7FFu, -1, seg);
        uint32_t off = off0 + 16u;
        // A packed ST sets S and T at once, its Q only with the tag's next RGBA (1 at the tag's start), as on the GS and in
        // gs_frontend.cpp (white-1222). The game's spray sprites are ST RGBA XYZ ST XYZ: the second ST's Q is never taken.
        uint32_t packedQ = asBits(1.0f), stOff = 0;
        int32_t packedWQ = -1;       // the write that holds packedQ
        bool taken = true;           // an RGBA has taken it
        size_t stVerts = 0;          // vertices there were when the ST came
        for (uint32_t loop = 0; loop < nloop; ++loop)
            for (uint32_t r = 0; r < nreg; ++r, off += 16u)
            {
                const uint32_t desc = static_cast<uint32_t>((hi >> (4u * r)) & 0xFu);
                const uint8_t *q = base + off;
                switch (desc)
                {
                case 0x0:
                    WriteReg(R_PRIM, rd64(q) & 0x7FFu, -1, seg);
                    break;
                case 0x1: // RGBA, and Q from the last ST
                {
                    const uint64_t rgba = (rd32(q) & 0xFFu) | ((rd32(q + 4) & 0xFFu) << 8) |
                                          ((rd32(q + 8) & 0xFFu) << 16) | (static_cast<uint64_t>(rd32(q + 12) & 0xFFu) << 24);
                    const int32_t w = addWrite(off, W_PRGBA);
                    if (!taken && packedWQ >= 0 && seg.verts.size() != stVerts)
                    {
                        // vertices between the ST and this RGBA have its S and T with the Q before: two writes
                        seg.writes[static_cast<size_t>(packedWQ)].kind = W_PSTONLY;
                        packedWQ = addWrite(stOff, W_PSTQ);
                    }
                    taken = true;
                    WriteReg(R_RGBAQ, rgba | (static_cast<uint64_t>(packedQ) << 32), w, seg);
                    m_cur.wQ = packedWQ; // Q is in the ST's bytes
                    break;
                }
                case 0x2: // ST, and Q for the next RGBA
                {
                    const int32_t w = addWrite(off, W_PST);
                    WriteReg(R_ST, rd64(q), w, seg);
                    packedQ = rd32(q + 8);
                    if (asFloat(packedQ) == 0.0f)
                        packedQ = asBits(1.0f);
                    packedWQ = w;
                    stOff = off;
                    stVerts = seg.verts.size();
                    taken = false;
                    break;
                }
                case 0x3:
                    WriteReg(R_UV, (rd32(q) & 0x3FFFu) | (static_cast<uint64_t>(rd32(q + 4) & 0x3FFFu) << 16),
                             addWrite(off, W_PUV), seg);
                    break;
                case 0x4: // XYZF2 (or XYZF3 with ADC)
                case 0xC:
                {
                    const bool adc = desc == 0xC || ((rd32(q + 12) >> 15) & 1u);
                    const uint64_t v = (rd32(q) & 0xFFFFu) | (static_cast<uint64_t>(rd32(q + 4) & 0xFFFFu) << 16) |
                                       (static_cast<uint64_t>((rd32(q + 8) >> 4) & 0xFFFFFFu) << 32) |
                                       (static_cast<uint64_t>((rd32(q + 12) >> 4) & 0xFFu) << 56);
                    WriteReg(adc ? R_XYZF3 : R_XYZF2, v, addWrite(off, W_PXYZF2), seg);
                    break;
                }
                case 0x5:
                case 0xD:
                {
                    const bool adc = desc == 0xD || ((rd32(q + 12) >> 15) & 1u);
                    const uint64_t v = (rd32(q) & 0xFFFFu) | (static_cast<uint64_t>(rd32(q + 4) & 0xFFFFu) << 16) |
                                       (static_cast<uint64_t>(rd32(q + 8)) << 32);
                    WriteReg(adc ? R_XYZ3 : R_XYZ2, v, addWrite(off, W_PXYZ2), seg);
                    break;
                }
                case 0x6: case 0x7: case 0x8: case 0x9:
                    WriteReg(static_cast<uint8_t>(desc), rd64(q), -1, seg);
                    break;
                case 0xA:
                    WriteReg(R_FOG, static_cast<uint64_t>((rd32(q + 12) >> 4) & 0xFFu) << 56, addWrite(off, W_PFOG), seg);
                    break;
                case 0xE: // A+D
                {
                    const uint8_t addr = q[8];
                    uint8_t kind = 0xFF;
                    switch (addr)
                    {
                    case R_RGBAQ: kind = W_RRGBAQ; break;
                    case R_ST: kind = W_RST; break;
                    case R_UV: kind = W_RUV; break;
                    case R_FOG: kind = W_RFOG; break;
                    case R_XYZF2: case R_XYZF3: kind = W_RXYZF2; break;
                    case R_XYZ2: case R_XYZ3: kind = W_RXYZ2; break;
                    default: break;
                    }
                    WriteReg(addr, rd64(q), kind == 0xFF ? -1 : addWrite(off, kind), seg);
                    break;
                }
                default: // 0xB reserved, 0xF NOP
                    break;
                }
            }
    }
    else if (flg == 1u)
    {
        uint32_t off = off0 + 16u;
        uint32_t index = 0;
        for (uint32_t loop = 0; loop < nloop; ++loop)
            for (uint32_t r = 0; r < nreg; ++r, ++index)
            {
                const uint32_t at = off + index * 8u;
                const uint8_t desc = static_cast<uint8_t>((hi >> (4u * r)) & 0xFu);
                if (desc == 0xE || desc == 0xF || desc == 0xB)
                    continue;
                uint8_t kind = 0xFF;
                switch (desc)
                {
                case R_RGBAQ: kind = W_RRGBAQ; break;
                case R_ST: kind = W_RST; break;
                case R_UV: kind = W_RUV; break;
                case R_FOG: kind = W_RFOG; break;
                case R_XYZF2: case R_XYZF3: kind = W_RXYZF2; break;
                case R_XYZ2: case R_XYZ3: kind = W_RXYZ2; break;
                default: break;
                }
                WriteReg(desc, rd64(base + at), kind == 0xFF ? -1 : addWrite(at, kind), seg);
            }
    }
    // IMAGE (2) and disabled (3): data only.

    if (m_tagFirstDisplay >= 0 && seg.buffer >= 0 && m_tagFirstDisplay != seg.buffer && m_config.hold)
    {
        SplitTail(); // seg is not valid after this
        return true;
    }
    for (size_t a = 0; a < R_COUNT; ++a)
    {
        seg.readFirst[a] |= m_tagRead[a] && !seg.written[a];
        seg.written[a] |= m_tagWritten[a];
    }
    seg.mixed |= m_tagMixed;
    if (seg.buffer < 0 && m_tagFirstDisplay >= 0)
        seg.buffer = m_tagFirstDisplay;
    return true;
}

void Interpolator::WriteReg(uint8_t addr, uint64_t value, int32_t write, Segment &seg)
{
    if (addr >= R_COUNT)
        return;
    m_undo.push_back({addr, m_known[addr], m_regs[addr]});
    m_regs[addr] = value;
    m_known[addr] = 1;
    m_tagWritten[addr] = 1;
    if (addr > R_UV && addr != R_FOG && !(addr >= R_XYZF2 && addr <= R_XYZ2) && addr != R_XYZF3 && addr != R_XYZ3)
        ++m_stateGen;
    switch (addr)
    {
    case R_PRIM:
        m_queued = 0;
        ++m_stateGen;
        break;
    case R_RGBAQ:
        for (int i = 0; i < 4; ++i)
            m_cur.rgba[i] = static_cast<uint8_t>(value >> (8 * i));
        m_cur.q = asFloat(static_cast<uint32_t>(value >> 32));
        m_cur.wRgba = write;
        m_cur.wQ = write;
        break;
    case R_ST:
        m_cur.s = asFloat(static_cast<uint32_t>(value));
        m_cur.t = asFloat(static_cast<uint32_t>(value >> 32));
        m_cur.wSt = write;
        break;
    case R_UV:
        m_cur.u = static_cast<uint16_t>(value & 0x3FFFu);
        m_cur.v = static_cast<uint16_t>((value >> 16) & 0x3FFFu);
        m_cur.wUv = write;
        break;
    case R_FOG:
        m_cur.fog = static_cast<uint8_t>(value >> 56);
        m_cur.wFog = write;
        break;
    case R_XYZF2: case R_XYZ2: case R_XYZF3: case R_XYZ3:
    {
        const uint64_t prim = m_regs[R_PRIM];
        const uint64_t attr = (m_regs[R_PRMODECONT] & 1u) || !m_known[R_PRMODECONT] ? prim : m_regs[R_PRMODE];
        const uint32_t ctxt = static_cast<uint32_t>((attr >> 9) & 1u);
        const uint64_t ofs = m_regs[R_XYOFFSET_1 + ctxt];
        m_cur.ox = static_cast<int32_t>(ofs & 0xFFFFu);
        m_cur.oy = static_cast<int32_t>((ofs >> 32) & 0xFFFFu);
        m_cur.x = static_cast<float>(static_cast<int32_t>(value & 0xFFFFu) - m_cur.ox) / 16.0f;
        m_cur.y = static_cast<float>(static_cast<int32_t>((value >> 16) & 0xFFFFu) - m_cur.oy) / 16.0f;
        m_cur.z = (addr == R_XYZF2 || addr == R_XYZF3) ? static_cast<double>((value >> 32) & 0xFFFFFFu)
                                                       : static_cast<double>(value >> 32);
        if (addr == R_XYZF2 || addr == R_XYZF3)
        {
            m_cur.fog = static_cast<uint8_t>(value >> 56);
            m_cur.wFog = -1; // the fog is in the XYZF write itself
        }
        m_cur.wXyz = write;
        PushVertex(seg, addr == R_XYZF2 || addr == R_XYZ2);
        break;
    }
    case R_TRXDIR:
        for (const uint8_t r : {R_BITBLTBUF, R_TRXPOS, R_TRXREG})
            m_tagRead[r] |= !m_tagWritten[r];
        if ((value & 3u) == 1u)
        {
            const uint64_t trxreg = m_regs[R_TRXREG];
            const uint64_t bits = (trxreg & 0xFFFu) * ((trxreg >> 32) & 0xFFFu) *
                                  transferBits(static_cast<uint32_t>((m_regs[R_BITBLTBUF] >> 24) & 0x3Fu));
            m_readbackQwc = static_cast<uint32_t>((bits + 127u) / 128u);
            m_tagReadback = true;
            seg.readback = true;
        }
        break;
    default:
        break;
    }
}

void Interpolator::PushVertex(Segment &seg, bool kick)
{
    int64_t index = -1;
    if (m_config.hold)
    {
        seg.verts.push_back(m_cur);
        index = static_cast<int64_t>(seg.verts.size() - 1u);
    }
    const uint32_t type = static_cast<uint32_t>(m_regs[R_PRIM] & 7u);
    static constexpr uint8_t kNeed[8] = {1, 2, 2, 3, 3, 3, 2, 0};
    const uint32_t need = kNeed[type];
    if (need == 0u)
        return;
    if (type == 5u && m_queued == 0u) // fan: the first vertex stays
        m_fanFirst = 0;
    m_queue[m_queued++] = index;
    if (m_queued < need)
        return;
    uint32_t vi[3];
    bool known = true;
    for (uint32_t i = 0; i < need; ++i)
    {
        known &= m_queue[i] >= 0;
        vi[i] = static_cast<uint32_t>(m_queue[i]);
    }
    if (kick)
    {
        if (known && m_config.hold)
            DrawPrim(seg, vi, static_cast<uint8_t>(need));
        else
        {
            // Still a draw: which buffer it goes to decides the frame.
            const uint64_t attr = (m_regs[R_PRMODECONT] & 1u) || !m_known[R_PRMODECONT] ? m_regs[R_PRIM] : m_regs[R_PRMODE];
            const uint32_t fbp = static_cast<uint32_t>(m_regs[R_FRAME_1 + ((attr >> 9) & 1u)] & 0x1FFu);
            if (std::find(m_display.begin(), m_display.end(), fbp) != m_display.end())
            {
                if (m_tagFirstDisplay < 0)
                    m_tagFirstDisplay = static_cast<int32_t>(fbp);
                else if (static_cast<int32_t>(fbp) != m_tagFirstDisplay)
                    m_tagMixed = true;
            }
        }
    }
    switch (type)
    {
    case 2: case 4: // strips: the last need-1 stay
        for (uint32_t i = 1; i < need; ++i)
            m_queue[i - 1] = m_queue[i];
        m_queued = need - 1u;
        break;
    case 5: // fan: the first and the last stay
        m_queue[1] = m_queue[2];
        m_queued = 2;
        break;
    default:
        m_queued = 0;
        break;
    }
}

uint64_t Interpolator::StateKey(Segment &seg, uint64_t &loose) const
{
    (void)seg;
    const uint64_t prim = m_regs[R_PRIM];
    const uint64_t attr = (m_regs[R_PRMODECONT] & 1u) || !m_known[R_PRMODECONT] ? prim : m_regs[R_PRMODE];
    const uint32_t c = static_cast<uint32_t>((attr >> 9) & 1u);
    const bool tme = (attr >> 4) & 1u;
    const bool fge = (attr >> 5) & 1u;
    uint64_t h = mix(0x51ED270B27u, (prim & 7u) | (attr & 0x7F8u));
    h = mix(h, m_regs[R_FRAME_1 + c] & ~0x1FFull);
    h = mix(h, m_regs[R_ZBUF_1 + c]);
    h = mix(h, m_regs[R_TEST_1 + c]);
    h = mix(h, m_regs[R_ALPHA_1 + c]);
    h = mix(h, m_regs[R_SCISSOR_1 + c]);
    h = mix(h, m_regs[R_FBA_1 + c]);
    h = mix(h, m_regs[R_PABE]);
    h = mix(h, m_regs[R_COLCLAMP]);
    h = mix(h, m_regs[R_DTHE]);
    if (fge)
        h = mix(h, m_regs[R_FOGCOL]);
    if (tme)
    {
        uint64_t tex0 = m_regs[R_TEX0_1 + c] & ~(7ull << 61); // CLD
        const uint32_t tbp0 = static_cast<uint32_t>(tex0 & 0x3FFFu);
        if (std::find(m_targets.begin(), m_targets.end(), tbp0) != m_targets.end())
            tex0 |= 0x3FFFu; // a frame buffer as a texture: the address alternates with the buffers
        if (!clutFormat(static_cast<uint32_t>((tex0 >> 20) & 0x3Fu)))
            tex0 &= (1ull << 37) - 1u; // CBP and the CLUT fields are the last paletted texture's
        const uint64_t rest = mix(mix(m_regs[R_TEX1_1 + c], m_regs[R_CLAMP_1 + c]), m_regs[R_TEXA]);
        // The same without the texture's and CLUT's addresses: the game moves its textures in GS memory now and then
        // (all of them at once when an effect needs room).
        loose = mix(mix(h, tex0 & ~((0x3FFFull << 37) | 0x3FFFull)), rest);
        return mix(mix(h, tex0), rest);
    }
    loose = h;
    return h;
}

void Interpolator::DrawPrim(Segment &seg, const uint32_t *vi, uint8_t n)
{
    const uint64_t attr = (m_regs[R_PRMODECONT] & 1u) || !m_known[R_PRMODECONT] ? m_regs[R_PRIM] : m_regs[R_PRMODE];
    const uint32_t c = static_cast<uint32_t>((attr >> 9) & 1u);
    const uint32_t fbp = static_cast<uint32_t>(m_regs[R_FRAME_1 + c] & 0x1FFu);
    if (std::find(m_display.begin(), m_display.end(), fbp) != m_display.end())
    {
        if (m_tagFirstDisplay < 0)
            m_tagFirstDisplay = static_cast<int32_t>(fbp);
        else if (static_cast<int32_t>(fbp) != m_tagFirstDisplay)
            m_tagMixed = true;
    }
    if (std::find(m_targets.begin(), m_targets.end(), fbp * 32u) == m_targets.end())
    {
        m_targets.push_back(fbp * 32u);
        ++m_stateGen;
    }
    if (m_stateGen != m_keyGen)
    {
        m_key = StateKey(seg, m_keyLoose);
        m_keyGen = m_stateGen;
    }

    Prim p;
    p.n = n;
    p.fbp = fbp;
    p.stateRaw = m_key;
    p.looseRaw = m_keyLoose;
    const bool tme = (attr >> 4) & 1u;
    const bool fst = (attr >> 8) & 1u;
    const uint64_t tex0 = m_regs[R_TEX0_1 + c];
    const double tw = static_cast<double>(4u << ((tex0 >> 26) & 0xFu));
    const double th = static_cast<double>(4u << ((tex0 >> 30) & 0xFu));
    uint64_t sig = n;
    float minx = 1e30f, maxx = -1e30f, miny = 1e30f, maxy = -1e30f, sx = 0, sy = 0;
    for (uint8_t i = 0; i < n; ++i)
    {
        p.v[i] = vi[i];
        const Vertex &v = seg.verts[vi[i]];
        if (!tme)
            sig = mix(sig, static_cast<uint64_t>(v.rgba[0]) | (v.rgba[1] << 8) | (v.rgba[2] << 16) |
                               (static_cast<uint64_t>(v.rgba[3]) << 24));
        else if (fst)
            sig = mix(sig, static_cast<uint64_t>(v.u >> 2) | (static_cast<uint64_t>(v.v >> 2) << 16));
        else if (v.q != 0.0f && std::isfinite(v.s / v.q) && std::isfinite(v.t / v.q) &&
                 std::fabs(v.s / v.q) < 1e6f && std::fabs(v.t / v.q) < 1e6f)
            sig = mix(sig, static_cast<uint64_t>(static_cast<int64_t>(std::llround(v.s / v.q * tw))) ^
                               (static_cast<uint64_t>(static_cast<int64_t>(std::llround(v.t / v.q * th))) << 32));
        else
            sig = mix(sig, static_cast<uint64_t>(asBits(v.s)) | (static_cast<uint64_t>(asBits(v.t)) << 32));
        minx = std::min(minx, v.x);
        maxx = std::max(maxx, v.x);
        miny = std::min(miny, v.y);
        maxy = std::max(maxy, v.y);
        sx += v.x;
        sy += v.y;
    }
    p.sig = sig;
    p.cx = sx / n;
    p.cy = sy / n;
    p.extent = std::sqrt((maxx - minx) * (maxx - minx) + (maxy - miny) * (maxy - miny));
    if (n == 3)
    {
        const Vertex &a = seg.verts[vi[0]], &b = seg.verts[vi[1]], &d = seg.verts[vi[2]];
        p.area = std::fabs((b.x - a.x) * (d.y - a.y) - (d.x - a.x) * (b.y - a.y)) * 0.5f;
    }
    else if (n == 2)
        p.area = (maxx - minx) * (maxy - miny);
    else
        p.area = 1.0f;
    // Only what the scissor lets through counts (the part of the bounding box inside it, for triangles an estimate):
    // effects draw large triangles mostly outside the picture.
    const uint64_t sc = m_regs[R_SCISSOR_1 + c];
    const float scx0 = static_cast<float>(sc & 0x7FFu), scx1 = static_cast<float>(((sc >> 16) & 0x7FFu) + 1u);
    const float scy0 = static_cast<float>((sc >> 32) & 0x7FFu), scy1 = static_cast<float>(((sc >> 48) & 0x7FFu) + 1u);
    const float bw = maxx - minx, bh = maxy - miny;
    if (n >= 2 && bw > 0.0f && bh > 0.0f)
    {
        const float iw = std::max(0.0f, std::min(maxx, scx1) - std::max(minx, scx0));
        const float ih = std::max(0.0f, std::min(maxy, scy1) - std::max(miny, scy0));
        p.area *= (iw * ih) / (bw * bh);
    }
    p.area = std::min(p.area, 640.0f * 448.0f);
    seg.prims.push_back(p);
}

// The current tag drew first into the other displayed buffer: it starts the next frame. Moves its bytes, writes,
// vertices and primitives into a new open segment.
void Interpolator::SplitTail()
{
    Segment &old = m_held.back();
    Segment next = TakeSegment();
    next.bytes.reserve(m_lastBytes + (m_lastBytes >> 3));
    next.writes.reserve(m_lastWrites + (m_lastWrites >> 3));
    next.verts.reserve(m_lastVerts + (m_lastVerts >> 3));
    next.prims.reserve(m_lastPrims + (m_lastPrims >> 3));
    next.bytes.assign(old.bytes.begin() + static_cast<std::ptrdiff_t>(m_tagByte), old.bytes.end());
    for (size_t i = m_tagWrite; i < old.writes.size(); ++i)
    {
        WriteRef w = old.writes[i];
        w.off -= static_cast<uint32_t>(m_tagByte);
        next.writes.push_back(w);
    }
    const auto rebaseWrite = [&](int32_t w) {
        return w >= static_cast<int32_t>(m_tagWrite) ? w - static_cast<int32_t>(m_tagWrite) : -1;
    };
    for (size_t i = m_tagVert; i < old.verts.size(); ++i)
    {
        Vertex v = old.verts[i];
        v.wXyz = rebaseWrite(v.wXyz);
        v.wSt = rebaseWrite(v.wSt);
        v.wRgba = rebaseWrite(v.wRgba);
        v.wQ = rebaseWrite(v.wQ);
        v.wUv = rebaseWrite(v.wUv);
        v.wFog = rebaseWrite(v.wFog);
        next.verts.push_back(v);
    }
    for (size_t i = m_tagPrim; i < old.prims.size(); ++i)
    {
        Prim p = old.prims[i];
        bool inside = true;
        for (uint8_t k = 0; k < p.n; ++k)
        {
            inside &= p.v[k] >= m_tagVert;
            p.v[k] -= static_cast<uint32_t>(m_tagVert);
        }
        if (inside) // a strip continued from the last frame's tag: dropped from the matching
            next.prims.push_back(p);
    }
    // The current attributes refer to writes in this tag or before it.
    m_cur.wXyz = rebaseWrite(m_cur.wXyz);
    m_cur.wSt = rebaseWrite(m_cur.wSt);
    m_cur.wRgba = rebaseWrite(m_cur.wRgba);
    m_cur.wQ = rebaseWrite(m_cur.wQ);
    m_cur.wUv = rebaseWrite(m_cur.wUv);
    m_cur.wFog = rebaseWrite(m_cur.wFog);
    for (auto &q : m_queue)
        q = q >= static_cast<int64_t>(m_tagVert) ? q - static_cast<int64_t>(m_tagVert) : -1;

    old.bytes.resize(m_tagByte);
    old.writes.resize(m_tagWrite);
    old.verts.resize(m_tagVert);
    old.prims.resize(m_tagPrim);
    --old.tags;
    next.buffer = m_tagFirstDisplay;
    next.tags = 1;
    next.mixed = m_tagMixed;
    for (size_t a = 0; a < R_COUNT; ++a)
    {
        next.written[a] = m_tagWritten[a];
        next.readFirst[a] = m_tagRead[a];
    }
    m_held.push_back(std::move(next));
    StartSegment(true);
}

// ---------------------------------------------------------------------------------------------------------------
// Output

Interpolator::Segment Interpolator::TakeSegment()
{
    Segment seg;
    if (!m_spare.empty())
    {
        Segment &spare = m_spare.back();
        seg.bytes.swap(spare.bytes);
        seg.writes.swap(spare.writes);
        seg.verts.swap(spare.verts);
        seg.prims.swap(spare.prims);
        m_spare.pop_back();
    }
    seg.bytes.clear();
    seg.writes.clear();
    seg.verts.clear();
    seg.prims.clear();
    return seg;
}

void Interpolator::GiveSegment(Segment &&seg)
{
    // Keeps the buffers of up to kSpareSegments segments (bounded); past that, the larger buffer of each kind in the
    // last spare. A flush or a passthrough hands back every held segment, so the next ones start with room and do not
    // grow (reallocate and copy) again.
    if (seg.bytes.capacity() == 0u && seg.writes.capacity() == 0u && seg.verts.capacity() == 0u && seg.prims.capacity() == 0u)
        return;
    if (m_spare.size() < kSpareSegments)
    {
        Segment &spare = m_spare.emplace_back();
        spare.bytes.swap(seg.bytes);
        spare.writes.swap(seg.writes);
        spare.verts.swap(seg.verts);
        spare.prims.swap(seg.prims);
        return;
    }
    Segment &spare = m_spare.back();
    if (seg.bytes.capacity() > spare.bytes.capacity())
        spare.bytes.swap(seg.bytes);
    if (seg.writes.capacity() > spare.writes.capacity())
        spare.writes.swap(seg.writes);
    if (seg.verts.capacity() > spare.verts.capacity())
        spare.verts.swap(seg.verts);
    if (seg.prims.capacity() > spare.prims.capacity())
        spare.prims.swap(seg.prims);
}

void Interpolator::Emit(Segment &seg, bool real)
{
    (void)real;
    if (!seg.bytes.empty())
        m_sink.Gif(seg.bytes.data(), static_cast<uint32_t>(seg.bytes.size() / 16u));
}

void Interpolator::Flush()
{
    if (!m_config.hold)
        return;
    ++m_totals.flushes;
    for (Segment &seg : m_held)
        Emit(seg, true);
    const int32_t buffer = m_held.back().buffer;
    for (Segment &seg : m_held)
        GiveSegment(std::move(seg));
    m_held.clear();
    m_held.push_back(TakeSegment());
    m_held.back().buffer = buffer;
    m_held.back().continuation = true;
    StartSegment(false);
    m_queue.fill(-1);
    m_cur.wXyz = m_cur.wSt = m_cur.wRgba = m_cur.wQ = m_cur.wUv = m_cur.wFog = -1;
}

void Interpolator::EmitHeldBefore(size_t index)
{
    for (size_t i = 0; i < index; ++i)
    {
        Emit(m_held[i], true);
        ++m_totals.passthrough;
        GiveSegment(std::move(m_held[i]));
    }
    m_held.erase(m_held.begin(), m_held.begin() + static_cast<std::ptrdiff_t>(index));
}

void Interpolator::Finalize(Segment &seg) const
{
    // The displayed buffers alternate from frame to frame and count as one; any other target (blur, shadow, glow
    // buffers) by its address, so a target used for the first time does not change the others' keys.
    for (Prim &p : seg.prims)
    {
        const bool shown = std::find(m_display.begin(), m_display.end(), p.fbp) != m_display.end();
        p.state = mix(p.stateRaw, shown ? 0x200u : p.fbp);
        p.key = mix(p.state, p.sig);
        p.looseKey = mix(mix(p.looseRaw, shown ? 0x200u : p.fbp), p.sig);
    }
    for (size_t a = 0; a < R_COUNT; ++a)
        if (seg.written[a] && restorable(static_cast<uint8_t>(a)) && !seg.startKnown[a] && !seg.unknownState &&
            (!readTracked(static_cast<uint8_t>(a)) || seg.readFirst[a]))
        {
            seg.unknownState = true;
            seg.unknownReg = static_cast<int32_t>(a);
        }
}

void Interpolator::VSync(const VSyncRegs &regs, const float *ts, uint32_t count)
{
    const uint64_t pmode = regs.regset1[0];
    const bool en1 = pmode & 1u, en2 = (pmode >> 1) & 1u;
    const uint32_t fb1 = static_cast<uint32_t>(regs.regset1[7] & 0x1FFu);
    const uint32_t fb2 = static_cast<uint32_t>(regs.regset1[9] & 0x1FFu);
    bool newBuffer = false;
    for (uint32_t fb : {en1 ? fb1 : ~0u, en2 ? fb2 : ~0u})
        if (fb != ~0u && std::find(m_display.begin(), m_display.end(), fb) == m_display.end())
        {
            m_display.push_back(fb);
            newBuffer = true;
        }
    const bool first = m_display.empty() || m_lastShown < 0;
    const int32_t shown = static_cast<int32_t>(en2 ? fb2 : fb1);
    const bool flip = shown != m_lastShown;
    m_lastShown = shown;
    if (!m_config.hold)
    {
        m_sink.VSync(regs, false, 1.0f);
        return;
    }
    if (first || newBuffer)
    {
        // The frames could not be told apart before the first vsync (no displayed buffer known), nor the draws into a
        // buffer before it was first shown (held in no frame of its own).
        Flush();
        m_sink.VSync(regs, false, 1.0f);
        return;
    }
    // The newest held segment that draws into the shown buffer.
    size_t found = m_held.size();
    for (size_t i = m_held.size(); i-- > 0;)
        if (m_held[i].buffer == shown)
        {
            found = i;
            break;
        }
    const size_t open = m_held.size() - 1u;
    if (found < open)
    {
        EmitHeldBefore(found);
        Segment frame = std::move(m_held.front());
        m_held.erase(m_held.begin());
        ShowFrame(frame, regs, ts, count);
        return;
    }
    if (found == open && !m_held[open].bytes.empty())
    {
        if (flip)
        {
            // A 30 frames a second scene: the game flips to the buffer it was drawing (no draw into the other one
            // yet): that is the frame.
            EmitHeldBefore(open);
            Segment frame = std::move(m_held.front());
            m_held.clear();
            m_held.push_back(TakeSegment());
            StartSegment(false);
            m_queue.fill(-1);
            m_cur.wXyz = m_cur.wSt = m_cur.wRgba = m_cur.wQ = m_cur.wUv = m_cur.wFog = -1;
            ShowFrame(frame, regs, ts, count);
            return;
        }
        Flush(); // draws into the buffer on screen
    }
    m_sink.VSync(regs, false, 1.0f);
}

void Interpolator::ShowFrame(Segment &seg, const VSyncRegs &regs, const float *ts, uint32_t count)
{
    Finalize(seg);
    FrameStats st;
    st.index = m_shownCount++;
    st.bytes = static_cast<uint32_t>(seg.bytes.size());
    st.tags = seg.tags;
    st.vertices = static_cast<uint32_t>(seg.verts.size());
    st.prims = static_cast<uint32_t>(seg.prims.size());
    st.unknownReg = seg.unknownReg;
    ++m_totals.frames;
    Why why = !m_prevValid ? Why::NoPrevious
            : seg.continuation ? Why::Continuation
            : seg.readback ? Why::Readback
            : seg.mixed ? Why::Mixed
            : seg.unknownState ? Why::UnknownState
            : count == 0u ? Why::NoInbetween
            : Why::None;
    std::vector<int32_t> &pair = m_pair;
    pair.clear();
    static const bool check = std::getenv("GIF_INTERP_CHECK") && std::getenv("GIF_INTERP_CHECK")[0] == '1';
    const bool pictureOnly = g_pictureOnly.load(std::memory_order_relaxed);
    if (pictureOnly && m_prevValid && !seg.continuation && (count > 0u || m_config.keepFrames))
    {
        // No matching: the area of the primitives whose draw state the previous frame had counts as known and matched.
        Fifo &left = m_byState;
        left.Reset(m_prev.prims.size());
        for (uint32_t j = 0; j < m_prev.prims.size(); ++j)
            left.Push(m_prev.prims[j].state, j);
        for (const Prim &p : seg.prims)
        {
            st.area += p.area;
            if (left.Has(p.state))
            {
                ++st.matched;
                st.areaMatched += p.area;
                st.areaKnown += p.area;
            }
        }
    }
    else if (m_prevValid && !seg.continuation && (count > 0u || m_config.keepFrames))
    {
        Match(m_prev, seg, pair, st);
        if (check && st.matchDone < 1.0)
            ++m_totals.checkBudgetSkipped;
        else if (check)
        {
            std::vector<int32_t> ref;
            MatchReference(m_prev, seg, ref);
            uint64_t diff = 0;
            for (size_t i = 0; i < ref.size(); ++i)
                diff += i >= pair.size() || pair[i] != ref[i] ? 1u : 0u;
            diff += pair.size() > ref.size() ? pair.size() - ref.size() : 0u;
            ++m_totals.checkFrames;
            m_totals.checkPairDiff += diff;
            m_totals.checkPairDiffFrames += diff ? 1u : 0u;
            if (diff)
                std::fprintf(stderr, "[interp check] frame %llu: %llu of %zu pairs differ from the reference matcher\n",
                             static_cast<unsigned long long>(m_shownCount), static_cast<unsigned long long>(diff), ref.size());
        }
    }
    const auto checkPass = [&](float t, const std::vector<uint8_t> &bytes) {
        if (!check)
            return;
        std::vector<uint8_t> ref;
        uint32_t refPatched = 0;
        MovedReference(m_prev, seg, pair, t, refPatched, ref);
        ++m_totals.checkPasses;
        if (ref != bytes)
        {
            ++m_totals.checkPassDiff;
            std::fprintf(stderr, "[interp check] frame %llu t %.4f: pass bytes differ from the reference patch\n",
                         static_cast<unsigned long long>(m_shownCount), t);
        }
    };
    if (why == Why::None && m_config.matchBudgetMs > 0.0 && st.matchMs > m_config.matchBudgetMs)
        why = Why::MatchOverBudget;
    if (why == Why::None)
    {
        st.interpolated = true;
        // A cut: what was there before is mostly not found again (moved too far), or the picture is mostly new.
        st.cut = st.area > 0.0 && (st.areaMatched < m_config.cutArea * st.areaKnown ||
                                   st.areaKnown < m_config.cutKnown * st.area);
        const std::vector<uint8_t> restore = RestorePacket(seg);
        uint32_t sent = 0;
        if (count == kAskSink)
        {
            // M3: each pass's t from the sink, asked right before the pass (its present time decides it).
            float t = 0.0f;
            while (sent < kMaxAsked && m_sink.Between(t))
            {
                const auto t0 = std::chrono::steady_clock::now();
                uint32_t patched = 0;
                if (m_passes.empty())
                    m_passes.emplace_back();
                const bool move = m_config.move && !st.cut && !pictureOnly;
                if (move && sent == 0u)
                {
                    Moved(m_prev, seg, pair, t, patched, m_passes[0]);
                    st.patchedWrites = patched;
                }
                else if (move)
                    MovedAgain(m_prev, seg, t, m_passes[0]); // in place: the frame's last pass, same bytes elsewhere
                const std::vector<uint8_t> &pass = move ? m_passes[0] : seg.bytes;
                st.patchMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                if (move)
                    checkPass(t, m_passes[0]);
                m_sink.Pass(true);
                if (sent > 0u && !restore.empty())
                    m_sink.Gif(restore.data(), static_cast<uint32_t>(restore.size() / 16u));
                m_sink.Gif(pass.data(), static_cast<uint32_t>(pass.size() / 16u));
                m_sink.VSync(regs, true, t);
                ++sent;
                // A cut sends the frame itself, and with no moving write (Moved keeps them in m_moving) every pass has
                // the first one's bytes: the rest would present the same image again.
                if (sent == 1u && m_config.skipSame && (pictureOnly ? st.cut : (m_config.move && (st.cut || m_moving.empty()))) && m_sink.SameAsReal())
                    break;
            }
        }
        else
        {
            const auto t0 = std::chrono::steady_clock::now();
            const bool move = m_config.move && !st.cut && !pictureOnly;
            if (m_passes.size() < count)
                m_passes.resize(count);
            for (uint32_t i = 0; i < count && move; ++i)
            {
                if (i == 0u)
                {
                    uint32_t patched = 0;
                    Moved(m_prev, seg, pair, ts[i], patched, m_passes[0]);
                    st.patchedWrites = patched;
                }
                else
                {
                    m_passes[i].assign(m_passes[0].begin(), m_passes[0].end());
                    MovedAgain(m_prev, seg, ts[i], m_passes[i]);
                }
            }
            st.patchMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            for (uint32_t i = 0; i < count && move; ++i)
                checkPass(ts[i], m_passes[i]);
            for (uint32_t i = 0; i < count; ++i)
            {
                m_sink.Pass(true);
                if (i > 0u && !restore.empty())
                    m_sink.Gif(restore.data(), static_cast<uint32_t>(restore.size() / 16u));
                const std::vector<uint8_t> &pass = move ? m_passes[i] : seg.bytes;
                m_sink.Gif(pass.data(), static_cast<uint32_t>(pass.size() / 16u));
                m_sink.VSync(regs, true, ts[i]);
            }
            sent = count;
        }
        m_sink.Pass(false);
        if (sent > 0u && !restore.empty())
            m_sink.Gif(restore.data(), static_cast<uint32_t>(restore.size() / 16u));
        if (sent > 0u)
            ++m_totals.interpolated;
        else
        {
            st.interpolated = false;
            st.cut = false;
            why = Why::NoPresentSlot;
            ++m_totals.passthrough;
        }
    }
    else
    {
        ++m_totals.passthrough;
        m_sink.Pass(false);
    }
    st.whyCode = why;
    st.why = WhyText(why);
    Emit(seg, true);
    m_sink.VSync(regs, false, 1.0f);
    if (!m_config.keepFrames)
        m_frameStats.clear(); // bounded: the game reads Last() after each vsync
    m_frameStats.push_back(st);
    m_lastBytes = seg.bytes.size();
    m_lastWrites = seg.writes.size();
    m_lastVerts = seg.verts.size();
    m_lastPrims = seg.prims.size();
    // The bytes and writes are not needed for the match against the next frame: their buffers go to the next
    // segment, with those of the frame m_benchPrev drops.
    Segment spent;
    spent.bytes.swap(seg.bytes);
    spent.writes.swap(seg.writes);
    GiveSegment(std::move(spent));
    GiveSegment(std::move(m_benchPrev));
    m_benchPrev = std::move(m_prev);
    m_prev = std::move(seg);
    m_prevValid = !m_prev.continuation && !m_prev.mixed;
}

void Interpolator::Match(const Segment &prev, const Segment &cur, std::vector<int32_t> &pair, FrameStats &st) const
{
    const auto t0 = std::chrono::steady_clock::now();
    pair.assign(cur.prims.size(), -1);
    Fifo &table = m_byKey;
    std::vector<uint8_t> &used = m_used;
    used.assign(prev.prims.size(), 0);
    const auto moved = [&](const Prim &a, const Prim &b) {
        float d = 0.0f;
        for (uint8_t k = 0; k < a.n; ++k)
        {
            const Vertex &va = prev.verts[a.v[k]], &vb = cur.verts[b.v[k]];
            d = std::max(d, (va.x - vb.x) * (va.x - vb.x) + (va.y - vb.y) * (va.y - vb.y));
        }
        return std::sqrt(d);
    };
    // Over the budget: stop (ShowFrame then passes the frame through), so a heavy frame wastes about the budget, not
    // the whole match. The clock every 256 primitives.
    const double budget = m_config.matchBudgetMs;
    const auto over = [&](uint32_t pass, uint32_t i) {
        if (budget <= 0.0 || (i & 255u) != 255u)
            return false;
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (ms <= budget)
            return false;
        st.matchMs += ms;
        st.matchDone = (static_cast<double>(pass) * cur.prims.size() + i + 1u) / (3.0 * cur.prims.size());
        return true;
    };
    // The nearest of the next few with the same key (identical sprites drawn in a changing order: clouds sorted by
    // depth); stops at one that moved at most half a pixel, so a static scene costs one test per primitive.
    // D3: draw order mostly repeats, so first the previous frame's primitive after the last pair. It is what the key
    // table would give when it is its key's first entry not taken (no such key among the ones not taken behind the
    // cursor) and moved at most half a pixel; the table (built at the first miss, from the ones not taken) for the
    // rest. Same pairs as the table alone (GIF_INTERP_CHECK=1 compares; GIF_INTERP_REFERENCE=1: the table alone).
    static const bool reference = std::getenv("GIF_INTERP_REFERENCE") && std::getenv("GIF_INTERP_REFERENCE")[0] == '1';
    const bool inOrder = !reference && (!m_orderPoor || (++m_orderRetry & 7u) == 0u);
    bool built = false;
    KeyCount &behind = m_behind;
    if (inOrder)
        behind.Reset(prev.prims.size());
    uint32_t cursor = 0, hits = 0;
    int32_t last = -1;
    for (uint32_t i = 0; i < cur.prims.size(); ++i)
    {
        if (over(0u, i))
            return;
        const Prim &p = cur.prims[i];
        const float limit = std::max(m_config.gate, 0.5f * p.extent);
        int32_t found = -1;
        if (inOrder)
        {
            const uint32_t j = static_cast<uint32_t>(last + 1);
            if (j == cursor && j < prev.prims.size() && prev.prims[j].key == p.key && behind.Get(p.key) == 0u)
            {
                const float score = moved(prev.prims[j], p);
                if (score <= limit && score <= 0.5f)
                {
                    found = static_cast<int32_t>(j);
                    ++hits;
                }
            }
        }
        if (found < 0)
        {
            if (!built)
            {
                table.Reset(prev.prims.size());
                for (uint32_t j = 0; j < prev.prims.size(); ++j)
                    if (!used[j])
                        table.Push(prev.prims[j].key, j);
                built = true;
            }
            found = table.Take(p.key, std::max(m_config.window, 1u), limit,
                               [&](uint32_t j) { return moved(prev.prims[j], p); }, used.data());
        }
        if (found < 0)
            continue;
        pair[i] = found;
        used[static_cast<uint32_t>(found)] = 1;
        if (inOrder)
        {
            const uint32_t at = static_cast<uint32_t>(found);
            if (at < cursor)
            {
                uint32_t &c = behind.At(prev.prims[at].key);
                c -= c > 0u ? 1u : 0u;
            }
            else
            {
                for (uint32_t q = cursor; q < at; ++q)
                    if (!used[q])
                        ++behind.At(prev.prims[q].key);
                cursor = at + 1u;
            }
            last = found;
        }
    }
    if (inOrder)
        m_orderPoor = static_cast<uint64_t>(hits) * 4u < cur.prims.size();
    // Textures moved in GS memory: the same, without their addresses.
    table.Reset(prev.prims.size());
    for (uint32_t j = 0; j < prev.prims.size(); ++j)
        if (!used[j])
            table.Push(prev.prims[j].looseKey, j);
    for (uint32_t i = 0; i < cur.prims.size(); ++i)
    {
        if (over(1u, i))
            return;
        if (pair[i] >= 0)
            continue;
        const Prim &p = cur.prims[i];
        const int32_t found = table.Take(p.looseKey, std::max(m_config.window, 1u), std::max(m_config.gate, 0.5f * p.extent),
                                         [&](uint32_t j) { return moved(prev.prims[j], p); });
        if (found < 0)
            continue;
        pair[i] = found;
        used[static_cast<uint32_t>(found)] = 1;
    }
    // Left over (texture coordinates that change: scrolling textures, particles): draw order within the draw state.
    Fifo &left = m_byState;
    left.Reset(prev.prims.size());
    for (uint32_t j = 0; j < prev.prims.size(); ++j)
        left.Push(prev.prims[j].state, j); // the used ones too (Has: the state is known), skipped below
    for (uint32_t i = 0; i < cur.prims.size(); ++i)
    {
        if (over(2u, i))
            return;
        if (pair[i] >= 0)
            continue;
        const Prim &p = cur.prims[i];
        int32_t front = left.Peek(p.state);
        while (front >= 0 && used[static_cast<uint32_t>(front)])
        {
            left.Pop(p.state);
            front = left.Peek(p.state);
        }
        if (front < 0 || prev.prims[static_cast<uint32_t>(front)].n != p.n)
            continue;
        const uint32_t j = static_cast<uint32_t>(left.Pop(p.state));
        if (moved(prev.prims[j], p) <= std::max(m_config.gate, 0.5f * p.extent))
            pair[i] = static_cast<int32_t>(j);
    }
    // Debug (offline): GIF_INTERP_WHY=<min area> lists the unmatched primitives at least that large.
    static const char *why = std::getenv("GIF_INTERP_WHY");
    const float whyArea = why ? static_cast<float>(std::atof(why)) : 0.0f;
    for (uint32_t i = 0; i < cur.prims.size(); ++i)
    {
        st.area += cur.prims[i].area;
        if (pair[i] >= 0)
        {
            ++st.matched;
            st.areaMatched += cur.prims[i].area;
            st.areaKnown += cur.prims[i].area;
        }
        else if (left.Has(cur.prims[i].state))
            st.areaKnown += cur.prims[i].area;
        if (pair[i] < 0 && why && cur.prims[i].area >= whyArea)
        {
            const Prim &p = cur.prims[i];
            // The nearest of the previous frame's primitives with the same draw state (by centre).
            int32_t sameState = -1;
            float best = 1e30f;
            for (uint32_t j = 0; j < prev.prims.size(); ++j)
                if (prev.prims[j].state == p.state)
                {
                    const float d = std::fabs(prev.prims[j].cx - p.cx) + std::fabs(prev.prims[j].cy - p.cy);
                    if (d < best)
                    {
                        best = d;
                        sameState = static_cast<int32_t>(j);
                    }
                }
            std::fprintf(stderr, "unmatched frame %llu prim %u n %u fbp %x state %016llx sig %016llx at %.0f,%.0f extent %.0f "
                                 "area %.0f; same state in prev: %d",
                         static_cast<unsigned long long>(m_shownCount), i, p.n, p.fbp,
                         static_cast<unsigned long long>(p.stateRaw), static_cast<unsigned long long>(p.sig), p.cx, p.cy,
                         p.extent, p.area, sameState);
            if (sameState >= 0)
            {
                const Prim &q = prev.prims[static_cast<uint32_t>(sameState)];
                std::fprintf(stderr, " (sig %016llx at %.0f,%.0f, moved %.0f)", static_cast<unsigned long long>(q.sig), q.cx,
                             q.cy, q.n == p.n ? moved(q, p) : -1.0f);
            }
            for (uint8_t k = 0; k < p.n; ++k)
            {
                const Vertex &v = cur.verts[p.v[k]];
                std::fprintf(stderr, " | v%u %.1f,%.1f st/q %g,%g uv %u,%u", k, v.x, v.y, v.s / v.q, v.t / v.q, v.u, v.v);
            }
            if (sameState >= 0)
                for (uint8_t k = 0; k < prev.prims[static_cast<uint32_t>(sameState)].n; ++k)
                {
                    const Vertex &v = prev.verts[prev.prims[static_cast<uint32_t>(sameState)].v[k]];
                    std::fprintf(stderr, " | prev v%u %.1f,%.1f st/q %g,%g uv %u,%u", k, v.x, v.y, v.s / v.q, v.t / v.q, v.u, v.v);
                }
            std::fprintf(stderr, "\n");
        }
    }
    st.matchMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

void Interpolator::MatchReference(const Segment &prev, const Segment &cur, std::vector<int32_t> &pair) const
{
    pair.assign(cur.prims.size(), -1);
    Fifo table;
    table.Reset(prev.prims.size());
    for (uint32_t i = 0; i < prev.prims.size(); ++i)
        table.Push(prev.prims[i].key, i);
    std::vector<uint8_t> used;
    used.assign(prev.prims.size(), 0);
    const auto moved = [&](const Prim &a, const Prim &b) {
        float d = 0.0f;
        for (uint8_t k = 0; k < a.n; ++k)
        {
            const Vertex &va = prev.verts[a.v[k]], &vb = cur.verts[b.v[k]];
            d = std::max(d, (va.x - vb.x) * (va.x - vb.x) + (va.y - vb.y) * (va.y - vb.y));
        }
        return std::sqrt(d);
    };
    for (uint32_t i = 0; i < cur.prims.size(); ++i)
    {
        // The nearest of the next few with the same key (identical sprites drawn in a changing order: clouds sorted by
        // depth); stops at one that moved at most half a pixel, so a static scene costs one test per primitive.
        const Prim &p = cur.prims[i];
        const int32_t found = table.Take(p.key, std::max(m_config.window, 1u), std::max(m_config.gate, 0.5f * p.extent),
                                         [&](uint32_t j) { return moved(prev.prims[j], p); });
        if (found < 0)
            continue;
        pair[i] = found;
        used[static_cast<uint32_t>(found)] = 1;
    }
    // Textures moved in GS memory: the same, without their addresses.
    table.Reset(prev.prims.size());
    for (uint32_t j = 0; j < prev.prims.size(); ++j)
        if (!used[j])
            table.Push(prev.prims[j].looseKey, j);
    for (uint32_t i = 0; i < cur.prims.size(); ++i)
    {
        if (pair[i] >= 0)
            continue;
        const Prim &p = cur.prims[i];
        const int32_t found = table.Take(p.looseKey, std::max(m_config.window, 1u), std::max(m_config.gate, 0.5f * p.extent),
                                         [&](uint32_t j) { return moved(prev.prims[j], p); });
        if (found < 0)
            continue;
        pair[i] = found;
        used[static_cast<uint32_t>(found)] = 1;
    }
    // Left over (texture coordinates that change: scrolling textures, particles): draw order within the draw state.
    Fifo left;
    left.Reset(prev.prims.size());
    for (uint32_t j = 0; j < prev.prims.size(); ++j)
        left.Push(prev.prims[j].state, j); // the used ones too (Has: the state is known), skipped below
    for (uint32_t i = 0; i < cur.prims.size(); ++i)
    {
        if (pair[i] >= 0)
            continue;
        const Prim &p = cur.prims[i];
        int32_t front = left.Peek(p.state);
        while (front >= 0 && used[static_cast<uint32_t>(front)])
        {
            left.Pop(p.state);
            front = left.Peek(p.state);
        }
        if (front < 0 || prev.prims[static_cast<uint32_t>(front)].n != p.n)
            continue;
        const uint32_t j = static_cast<uint32_t>(left.Pop(p.state));
        if (moved(prev.prims[j], p) <= std::max(m_config.gate, 0.5f * p.extent))
            pair[i] = static_cast<int32_t>(j);
    }
}

void Interpolator::MovedReference(const Segment &prev, const Segment &cur, const std::vector<int32_t> &pair, float t,
                                  uint32_t &patched, std::vector<uint8_t> &out) const
{
    out.assign(cur.bytes.begin(), cur.bytes.end());
    std::vector<uint8_t> done;
    done.assign(cur.writes.size(), 0);
    patched = 0;
    for (uint32_t i = 0; i < cur.prims.size(); ++i)
    {
        if (pair[i] < 0)
            continue;
        const Prim &cp = cur.prims[i];
        const Prim &pp = prev.prims[static_cast<uint32_t>(pair[i])];
        for (uint8_t k = 0; k < cp.n; ++k)
        {
            const Vertex &c = cur.verts[cp.v[k]];
            const Vertex &p = prev.verts[pp.v[k]];
            for (int32_t w : {c.wXyz, c.wSt, c.wRgba, c.wQ, c.wUv, c.wFog})
            {
                if (w < 0 || done[static_cast<size_t>(w)])
                    continue;
                done[static_cast<size_t>(w)] = 1;
                ++patched;
                const WriteRef &ref = cur.writes[static_cast<size_t>(w)];
                uint8_t *q = out.data() + ref.off;
                const int64_t x = c.ox + clampRound(lerp(p.x, c.x, t) * 16.0, -c.ox, 0xFFFF - c.ox);
                const int64_t y = c.oy + clampRound(lerp(p.y, c.y, t) * 16.0, -c.oy, 0xFFFF - c.oy);
                uint8_t rgba[4];
                for (int n = 0; n < 4; ++n)
                    rgba[n] = static_cast<uint8_t>(clampRound(lerp(p.rgba[n], c.rgba[n], t), 0, 255));
                const float s = lerpFloat(p.s, c.s, t), tt = lerpFloat(p.t, c.t, t), qq = lerpFloat(p.q, c.q, t);
                const uint32_t u = static_cast<uint32_t>(clampRound(lerp(p.u, c.u, t), 0, 0x3FFF));
                const uint32_t v = static_cast<uint32_t>(clampRound(lerp(p.v, c.v, t), 0, 0x3FFF));
                const uint32_t fog = static_cast<uint32_t>(clampRound(lerp(p.fog, c.fog, t), 0, 255));
                switch (ref.kind)
                {
                case W_PXYZF2:
                    wr32(q, (rd32(q) & ~0xFFFFu) | static_cast<uint32_t>(x));
                    wr32(q + 4, (rd32(q + 4) & ~0xFFFFu) | static_cast<uint32_t>(y));
                    wr32(q + 8, (rd32(q + 8) & ~(0xFFFFFFu << 4)) |
                                    (static_cast<uint32_t>(clampRound(lerp(p.z, c.z, t), 0, 0xFFFFFF)) << 4));
                    wr32(q + 12, (rd32(q + 12) & ~(0xFFu << 4)) | (fog << 4));
                    break;
                case W_PXYZ2:
                    wr32(q, (rd32(q) & ~0xFFFFu) | static_cast<uint32_t>(x));
                    wr32(q + 4, (rd32(q + 4) & ~0xFFFFu) | static_cast<uint32_t>(y));
                    wr32(q + 8, static_cast<uint32_t>(clampRound(lerp(p.z, c.z, t), 0, 0xFFFFFFFFll)));
                    break;
                case W_PST:
                    wr32(q, asBits(s));
                    wr32(q + 4, asBits(tt));
                    wr32(q + 8, asBits(qq));
                    break;
                case W_PSTONLY:
                    wr32(q, asBits(s));
                    wr32(q + 4, asBits(tt));
                    break;
                case W_PSTQ:
                    wr32(q + 8, asBits(qq));
                    break;
                case W_PRGBA:
                    for (int n = 0; n < 4; ++n)
                        wr32(q + 4 * n, (rd32(q + 4 * n) & ~0xFFu) | rgba[n]);
                    break;
                case W_PUV:
                    wr32(q, (rd32(q) & ~0x3FFFu) | u);
                    wr32(q + 4, (rd32(q + 4) & ~0x3FFFu) | v);
                    break;
                case W_PFOG:
                    wr32(q + 12, (rd32(q + 12) & ~(0xFFu << 4)) | (fog << 4));
                    break;
                case W_RXYZF2:
                    wr64(q, static_cast<uint64_t>(x) | (static_cast<uint64_t>(y) << 16) |
                                (static_cast<uint64_t>(clampRound(lerp(p.z, c.z, t), 0, 0xFFFFFF)) << 32) |
                                (static_cast<uint64_t>(fog) << 56));
                    break;
                case W_RXYZ2:
                    wr64(q, static_cast<uint64_t>(x) | (static_cast<uint64_t>(y) << 16) |
                                (static_cast<uint64_t>(clampRound(lerp(p.z, c.z, t), 0, 0xFFFFFFFFll)) << 32));
                    break;
                case W_RST:
                    wr64(q, asBits(s) | (static_cast<uint64_t>(asBits(tt)) << 32));
                    break;
                case W_RRGBAQ:
                    wr64(q, rgba[0] | (rgba[1] << 8) | (rgba[2] << 16) | (static_cast<uint64_t>(rgba[3]) << 24) |
                                (static_cast<uint64_t>(asBits(qq)) << 32));
                    break;
                case W_RUV:
                    wr64(q, u | (static_cast<uint64_t>(v) << 16));
                    break;
                case W_RFOG:
                    wr64(q, static_cast<uint64_t>(fog) << 56);
                    break;
                default:
                    break;
                }
            }
        }
    }
}

void Interpolator::PatchWrite(const WriteRef &ref, uint8_t *q, const Vertex &c, const Vertex &p, float t)
{
    // Only the fields this write's kind holds are computed (the same expressions as MovedReference's).
    const auto X = [&] { return c.ox + clampRound(lerp(p.x, c.x, t) * 16.0, -c.ox, 0xFFFF - c.ox); };
    const auto Y = [&] { return c.oy + clampRound(lerp(p.y, c.y, t) * 16.0, -c.oy, 0xFFFF - c.oy); };
    const auto C = [&](int n) { return static_cast<uint8_t>(clampRound(lerp(p.rgba[n], c.rgba[n], t), 0, 255)); };
    const auto U = [&] { return static_cast<uint32_t>(clampRound(lerp(p.u, c.u, t), 0, 0x3FFF)); };
    const auto V = [&] { return static_cast<uint32_t>(clampRound(lerp(p.v, c.v, t), 0, 0x3FFF)); };
    const auto F = [&] { return static_cast<uint32_t>(clampRound(lerp(p.fog, c.fog, t), 0, 255)); };
    switch (ref.kind)
    {
    case W_PXYZF2:
    {
        const int64_t x = X(), y = Y();
        const uint32_t fog = F();
        wr32(q, (rd32(q) & ~0xFFFFu) | static_cast<uint32_t>(x));
        wr32(q + 4, (rd32(q + 4) & ~0xFFFFu) | static_cast<uint32_t>(y));
        wr32(q + 8, (rd32(q + 8) & ~(0xFFFFFFu << 4)) |
                        (static_cast<uint32_t>(clampRound(lerp(p.z, c.z, t), 0, 0xFFFFFF)) << 4));
        wr32(q + 12, (rd32(q + 12) & ~(0xFFu << 4)) | (fog << 4));
        break;
    }
    case W_PXYZ2:
    {
        const int64_t x = X(), y = Y();
        wr32(q, (rd32(q) & ~0xFFFFu) | static_cast<uint32_t>(x));
        wr32(q + 4, (rd32(q + 4) & ~0xFFFFu) | static_cast<uint32_t>(y));
        wr32(q + 8, static_cast<uint32_t>(clampRound(lerp(p.z, c.z, t), 0, 0xFFFFFFFFll)));
        break;
    }
    case W_PST:
        wr32(q, asBits(lerpFloat(p.s, c.s, t)));
        wr32(q + 4, asBits(lerpFloat(p.t, c.t, t)));
        wr32(q + 8, asBits(lerpFloat(p.q, c.q, t)));
        break;
    case W_PSTONLY:
        wr32(q, asBits(lerpFloat(p.s, c.s, t)));
        wr32(q + 4, asBits(lerpFloat(p.t, c.t, t)));
        break;
    case W_PSTQ:
        wr32(q + 8, asBits(lerpFloat(p.q, c.q, t)));
        break;
    case W_PRGBA:
        for (int n = 0; n < 4; ++n)
            wr32(q + 4 * n, (rd32(q + 4 * n) & ~0xFFu) | C(n));
        break;
    case W_PUV:
    {
        const uint32_t u = U(), v = V();
        wr32(q, (rd32(q) & ~0x3FFFu) | u);
        wr32(q + 4, (rd32(q + 4) & ~0x3FFFu) | v);
        break;
    }
    case W_PFOG:
        wr32(q + 12, (rd32(q + 12) & ~(0xFFu << 4)) | (F() << 4));
        break;
    case W_RXYZF2:
    {
        const int64_t x = X(), y = Y();
        const uint32_t fog = F();
        wr64(q, static_cast<uint64_t>(x) | (static_cast<uint64_t>(y) << 16) |
                    (static_cast<uint64_t>(clampRound(lerp(p.z, c.z, t), 0, 0xFFFFFF)) << 32) |
                    (static_cast<uint64_t>(fog) << 56));
        break;
    }
    case W_RXYZ2:
    {
        const int64_t x = X(), y = Y();
        wr64(q, static_cast<uint64_t>(x) | (static_cast<uint64_t>(y) << 16) |
                    (static_cast<uint64_t>(clampRound(lerp(p.z, c.z, t), 0, 0xFFFFFFFFll)) << 32));
        break;
    }
    case W_RST:
        wr64(q, asBits(lerpFloat(p.s, c.s, t)) | (static_cast<uint64_t>(asBits(lerpFloat(p.t, c.t, t))) << 32));
        break;
    case W_RRGBAQ:
    {
        const uint8_t r0 = C(0), r1 = C(1), r2 = C(2), r3 = C(3);
        wr64(q, r0 | (r1 << 8) | (r2 << 16) | (static_cast<uint64_t>(r3) << 24) |
                    (static_cast<uint64_t>(asBits(lerpFloat(p.q, c.q, t))) << 32));
        break;
    }
    case W_RUV:
    {
        const uint32_t u = U(), v = V();
        wr64(q, u | (static_cast<uint64_t>(v) << 16));
        break;
    }
    case W_RFOG:
        wr64(q, static_cast<uint64_t>(F()) << 56);
        break;
    default:
        break;
    }
}

// The frame's first pass: as MovedReference, and the writes whose two vertices differ are kept for MovedAgain (equal
// vertices: lerp(a, a, t) is a for every t, so their bytes are the same in every pass).
void Interpolator::Moved(const Segment &prev, const Segment &cur, const std::vector<int32_t> &pair, float t,
                         uint32_t &patched, std::vector<uint8_t> &out) const
{
    out.assign(cur.bytes.begin(), cur.bytes.end());
    std::vector<uint8_t> &done = m_done;
    done.assign(cur.writes.size(), 0);
    std::vector<MovingWrite> &moving = m_moving;
    moving.clear();
    patched = 0;
    const auto same = [](const Vertex &a, const Vertex &b) {
        const auto bits = [](float f) { return asBits(f); };
        uint64_t za, zb;
        std::memcpy(&za, &a.z, 8);
        std::memcpy(&zb, &b.z, 8);
        return bits(a.x) == bits(b.x) && bits(a.y) == bits(b.y) && za == zb && bits(a.s) == bits(b.s) &&
               bits(a.t) == bits(b.t) && bits(a.q) == bits(b.q) && std::memcmp(a.rgba, b.rgba, 4) == 0 && a.u == b.u &&
               a.v == b.v && a.fog == b.fog && std::isfinite(a.x) && std::isfinite(a.y) && std::isfinite(a.z) &&
               std::isfinite(a.s) && std::isfinite(a.t) && std::isfinite(a.q);
    };
    for (uint32_t i = 0; i < cur.prims.size(); ++i)
    {
        if (pair[i] < 0)
            continue;
        const Prim &cp = cur.prims[i];
        const Prim &pp = prev.prims[static_cast<uint32_t>(pair[i])];
        for (uint8_t k = 0; k < cp.n; ++k)
        {
            const Vertex &c = cur.verts[cp.v[k]];
            const Vertex &p = prev.verts[pp.v[k]];
            const bool still = same(c, p);
            for (int32_t w : {c.wXyz, c.wSt, c.wRgba, c.wQ, c.wUv, c.wFog})
            {
                if (w < 0 || done[static_cast<size_t>(w)])
                    continue;
                done[static_cast<size_t>(w)] = 1;
                ++patched;
                const WriteRef &ref = cur.writes[static_cast<size_t>(w)];
                PatchWrite(ref, out.data() + ref.off, c, p, t);
                if (!still)
                    moving.push_back({static_cast<uint32_t>(w), cp.v[k], pp.v[k]});
            }
        }
    }
}

void Interpolator::MovedAgain(const Segment &prev, const Segment &cur, float t, std::vector<uint8_t> &out) const
{
    for (const MovingWrite &m : m_moving)
    {
        const WriteRef &ref = cur.writes[m.write];
        PatchWrite(ref, out.data() + ref.off, cur.verts[m.cur], prev.verts[m.prev], t);
    }
}

// A+D packet: every register the segment writes, back to its value at the segment's start (no CLUT load).
std::vector<uint8_t> Interpolator::RestorePacket(const Segment &seg) const
{
    std::vector<uint8_t> out;
    uint32_t n = 0;
    out.resize(16);
    for (size_t a = 0; a < R_COUNT; ++a)
    {
        if (!seg.written[a] || !restorable(static_cast<uint8_t>(a)) || !seg.startKnown[a])
            continue;
        uint64_t value = seg.start[a];
        if (a == 0x06 || a == 0x07 || a == 0x16 || a == 0x17)
            value &= ~(7ull << 61);
        uint8_t q[16]{};
        wr64(q, value);
        q[8] = static_cast<uint8_t>(a);
        out.insert(out.end(), q, q + 16);
        ++n;
    }
    if (n == 0u)
        return {};
    const uint64_t lo = n | (1ull << 15) | (1ull << 60);
    wr64(out.data(), lo);
    wr64(out.data() + 8, 0xEull);
    return out;
}

double Interpolator::BenchMatch(uint32_t prims, uint32_t *matched)
{
    if (m_benchPrev.prims.empty() || m_prev.prims.empty())
        return -1.0;
    Segment a, b;
    const auto grow = [prims](const Segment &src, Segment &dst) {
        while (dst.prims.size() < prims)
        {
            const uint32_t base = static_cast<uint32_t>(dst.verts.size());
            dst.verts.insert(dst.verts.end(), src.verts.begin(), src.verts.end());
            for (Prim p : src.prims)
            {
                for (uint8_t k = 0; k < p.n; ++k)
                    p.v[k] += base;
                dst.prims.push_back(p);
            }
        }
    };
    grow(m_benchPrev, a);
    grow(m_prev, b);
    std::vector<int32_t> pair;
    FrameStats st;
    Match(a, b, pair, st);
    if (matched)
        *matched = st.matched;
    return st.matchMs;
}
} // namespace toa::interp
