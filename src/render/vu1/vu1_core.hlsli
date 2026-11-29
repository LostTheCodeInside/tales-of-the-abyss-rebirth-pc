// The VU1 as the port's runtime models it (ps2_vu1_impl.inl: stepPair, execUpper, execLower, the pipelines and
// XGKICK), one run per invocation, in the common subset of HLSL and C++ (vu1_common.hlsli). Its timing and arithmetic
// are the runtime's, so that a run leaves the registers, VU memory, GIF packets and cycle count the compiled VU1
// code leaves (docs/findings/016-vu1-gpu.md).
//
// Before including this file the platform defines VU1_STATE (static in HLSL; empty when the file is included inside
// a C++ struct) and the I/O functions, all byte addressed: vu_io_prog_ld (the decoded program), vu_io_run_ld/_st
// (the run records), vu_io_mem_ld/_st (VU memories) and vu_io_out_st (packet areas).
//
// Writes go to the registers at once; the runtime queues them and commits them when ready, but every read of a
// register waits for its pending write (the stall), so a read never sees the difference. The flags, Q and P are real
// pipelines here as there: their readers do not wait.
#ifndef VU1_CORE_HLSLI
#define VU1_CORE_HLSLI

#include "vu1_layout.hlsli"
#include "vu1_softfloat.hlsli"
#include "vu1_fmac.hlsli"

VU1_STATE uint m_vf[128]; // vf[reg * 4 + lane], lane 0 = x
VU1_STATE uint m_vfReady[128];
VU1_STATE uint m_vi[16]; // sign-extended 16-bit values
VU1_STATE uint m_viReady[16];
VU1_STATE uint m_acc[4];
VU1_STATE uint m_accReady[4];
VU1_STATE uint m_q;
VU1_STATE uint m_p;
VU1_STATE uint m_i;
VU1_STATE uint m_r;
VU1_STATE uint m_pc;
VU1_STATE uint m_mac;
VU1_STATE uint m_clip;
VU1_STATE uint m_status;
VU1_STATE uint m_top;
VU1_STATE uint m_itop;
VU1_STATE uint m_branchPending;
VU1_STATE uint m_branchTarget;
VU1_STATE uint m_branchDelay;
VU1_STATE uint m_ebit;
VU1_STATE uint m_haltAfterDs;
VU1_STATE uint m_dBitEnabled;
VU1_STATE uint m_tBitEnabled;
VU1_STATE uint m_stoppedD;
VU1_STATE uint m_stoppedT;
VU1_STATE uint m_pendingHaltD;
VU1_STATE uint m_pendingHaltT;
VU1_STATE uint m_fdivValid;
VU1_STATE uint m_fdivReady;
VU1_STATE uint m_fdivValue;
VU1_STATE uint m_fdivDi;
VU1_STATE uint m_efuValid[2];
VU1_STATE uint m_efuReady[2];
VU1_STATE uint m_efuValue[2];
VU1_STATE uint m_efuResReady;
VU1_STATE uint m_workingClip;
VU1_STATE uint m_vibValid;
VU1_STATE uint m_vibReg;
VU1_STATE uint m_vibValue;
// MAC/status/clip writes in flight, oldest first (the runtime's slots commit in this order).
VU1_STATE uint m_flagCount;
VU1_STATE uint m_flagReady[kMaxFlagEntries];
VU1_STATE uint m_flagIssue[kMaxFlagEntries];
VU1_STATE uint m_flagMac[kMaxFlagEntries];
VU1_STATE uint m_flagStatus[kMaxFlagEntries];
VU1_STATE uint m_flagExtra[kMaxFlagEntries];
VU1_STATE uint m_flagClip[kMaxFlagEntries];
VU1_STATE uint m_flagWrites[kMaxFlagEntries];
VU1_STATE uint m_cycle;
// The latest cycle any register write issued so far becomes ready at: the runtime's flushPipelines waits for those
// too, so the cycle a run ends at depends on it.
VU1_STATE uint m_regReadyMax;
VU1_STATE uint m_endMode;
// Loop kernels: the pc a run stops at for one (0: none), whether the kernel declined it, whether this pass stops.
VU1_STATE uint m_kernelPc;
VU1_STATE uint m_kernelSkip;
VU1_STATE uint m_kernelsOn;
VU1_STATE uint m_budget;
VU1_STATE uint m_stop;
VU1_STATE uint m_result;
VU1_STATE uint m_error;
// Where this run's things are.
VU1_STATE uint m_runBase;
VU1_STATE uint m_progBase;
VU1_STATE uint m_memBase;
VU1_STATE uint m_outBase;
VU1_STATE uint m_outCap;
VU1_STATE uint m_outUsed;
VU1_STATE uint m_packets;
// XGKICK in flight: PATH1 copies a qword of VU memory every second cycle.
VU1_STATE uint m_xgActive;
VU1_STATE uint m_xgSrc;
VU1_STATE uint m_xgOut;
VU1_STATE uint m_xgCopied;
VU1_STATE uint m_xgTagEnd;
VU1_STATE uint m_xgEop;
VU1_STATE uint m_xgTotal;
VU1_STATE uint m_xgCredit;
// One pair's results before they are written.
VU1_STATE uint m_ures[4];
VU1_STATE uint m_lres[4];
VU1_STATE uint m_lvi;

VU1_FN void vu_fail(uint code)
{
    if (m_stop == 0u)
    {
        m_result = RESULT_ERROR;
        m_error = code | (m_pc << 8);
    }
    m_stop = 1u;
}

// ---- VU memory (16 KB, byte addresses wrap) -------------------------------------------------------------------

VU1_FN uint vu_ld(uint address)
{
    return vu_io_mem_ld(m_memBase + (address & 0x3FFCu));
}

VU1_FN void vu_st(uint address, uint value)
{
    vu_io_mem_st(m_memBase + (address & 0x3FFCu), value);
}

// SQ and friends: the lanes of dest (x = 8) of four words at a qword address.
VU1_FN void vu_st_lanes(uint qwordByte, uint dest, uint x, uint y, uint z, uint w)
{
    if ((dest & 8u) != 0u)
        vu_st(qwordByte, x);
    if ((dest & 4u) != 0u)
        vu_st(qwordByte + 4u, y);
    if ((dest & 2u) != 0u)
        vu_st(qwordByte + 8u, z);
    if ((dest & 1u) != 0u)
        vu_st(qwordByte + 12u, w);
}

VU1_FN uint vu_first_lane(uint dest)
{
    if ((dest & 8u) != 0u)
        return 0u;
    if ((dest & 4u) != 0u)
        return 1u;
    if ((dest & 2u) != 0u)
        return 2u;
    return 3u;
}

// ---- Flags, Q and P in flight --------------------------------------------------------------------------------------

VU1_FN void vu_flag_push(uint mac, uint status, uint extra, uint clip, uint writes)
{
    if (m_flagCount >= kMaxFlagEntries)
    {
        vu_fail(ERR_FLAG_FULL);
        return;
    }
    const uint k = m_flagCount;
    m_flagReady[k] = m_cycle + 4u;
    m_flagIssue[k] = m_cycle;
    m_flagMac[k] = mac;
    m_flagStatus[k] = status;
    m_flagExtra[k] = extra;
    m_flagClip[k] = clip;
    m_flagWrites[k] = writes;
    m_flagCount = k + 1u;
}

// FSSET/FCSET take the place of what an instruction of the same cycle wrote to the same flag.
VU1_FN void vu_flag_drop_same_cycle(uint writes)
{
    for (uint k = 0u; k < m_flagCount; ++k)
        if (m_flagIssue[k] == m_cycle)
            m_flagWrites[k] &= ~writes;
}

VU1_FN void vu_queue_q(uint value, uint latency, uint di)
{
    m_fdivValid = 1u;
    m_fdivReady = m_cycle + latency;
    m_fdivValue = sf_norm(value);
    m_fdivDi = di & 0x30u;
}

VU1_FN void vu_queue_p(uint value, uint latency)
{
    uint slot = 2u;
    if (m_efuValid[0] == 0u)
        slot = 0u;
    else if (m_efuValid[1] == 0u)
        slot = 1u;
    if (slot == 2u)
    {
        vu_fail(ERR_EFU_FULL);
        return;
    }
    m_efuValid[slot] = 1u;
    m_efuReady[slot] = m_cycle + latency;
    m_efuValue[slot] = sf_norm(value);
    m_efuResReady = m_cycle + latency - 1u;
}

// The MAC/status/clip writes due by this cycle, oldest first.
VU1_FN void vu_commit_flags_due()
{
    uint done = 0u;
    while (done < m_flagCount && m_flagReady[done] <= m_cycle)
    {
        const uint writes = m_flagWrites[done];
        if ((writes & FW_MAC) != 0u)
            m_mac = m_flagMac[done];
        if ((writes & FW_STATUS) != 0u)
        {
            const uint current = m_flagStatus[done] & 0xFu;
            m_status = (m_status & 0xFF0u) | current | ((current | m_flagExtra[done]) << 6);
        }
        if ((writes & FW_STICKY) != 0u)
            m_status = (m_status & 0x03Fu) | (m_flagStatus[done] & 0xFC0u);
        if ((writes & FW_CLIP) != 0u)
            m_clip = m_flagClip[done];
        ++done;
    }
    if (done != 0u)
    {
        for (uint k = done; k < m_flagCount; ++k)
        {
            m_flagReady[k - done] = m_flagReady[k];
            m_flagIssue[k - done] = m_flagIssue[k];
            m_flagMac[k - done] = m_flagMac[k];
            m_flagStatus[k - done] = m_flagStatus[k];
            m_flagExtra[k - done] = m_flagExtra[k];
            m_flagClip[k - done] = m_flagClip[k];
            m_flagWrites[k - done] = m_flagWrites[k];
        }
        m_flagCount -= done;
    }
}

// commitReadyPipelines: what is due by this cycle becomes visible.
VU1_FN void vu_commit()
{
    vu_commit_flags_due();
    if (m_fdivValid != 0u && m_fdivReady <= m_cycle)
    {
        m_q = m_fdivValue;
        const uint di = m_fdivDi & 0x30u;
        m_status = (m_status & 0xFCFu) | di | (di << 6);
        m_fdivValid = 0u;
    }
    for (uint e = 0u; e < 2u; ++e)
    {
        if (m_efuValid[e] != 0u && m_efuReady[e] <= m_cycle)
        {
            m_p = m_efuValue[e];
            m_efuValid[e] = 0u;
        }
    }
}

VU1_FN uint vu_next_commit()
{
    uint next = 0xFFFFFFFFu;
    if (m_flagCount != 0u)
        next = m_flagReady[0];
    if (m_fdivValid != 0u)
        next = umin2(next, m_fdivReady);
    if (m_efuValid[0] != 0u)
        next = umin2(next, m_efuReady[0]);
    if (m_efuValid[1] != 0u)
        next = umin2(next, m_efuReady[1]);
    return next;
}

// ---- XGKICK (progressXgkick): the packet is read from VU memory as PATH1 gets to it ----------------------------

VU1_FN void vu_xg_start(uint qwordAddress)
{
    m_xgSrc = (qwordAddress * 16u) & 0x3FFFu;
    m_xgOut = m_outUsed;
    m_xgCopied = 0u;
    m_xgTagEnd = 0u;
    m_xgEop = 0u;
    m_xgTotal = 0u;
    m_xgCredit = 1u; // XGKICK's issue cycle counts toward PATH1
    m_xgActive = 1u;
}

VU1_FN void vu_xg_finish()
{
    if (m_packets >= kMaxPackets)
    {
        vu_fail(ERR_OUT_FULL);
        m_xgActive = 0u;
        return;
    }
    vu_io_run_st(m_runBase + (RS_PACKET_TABLE + m_packets * 2u) * 4u, m_xgOut);
    vu_io_run_st(m_runBase + (RS_PACKET_TABLE + m_packets * 2u + 1u) * 4u, m_xgTotal);
    m_packets += 1u;
    m_outUsed = m_xgOut + m_xgTotal;
    m_xgActive = 0u;
}

// One qword of PATH1's transfer.
VU1_FN void vu_xg_copy()
{
    if (m_xgCopied > 0x10000u - 16u)
    {
        vu_fail(ERR_PACKET_SIZE);
        m_xgActive = 0u;
        return;
    }
    if (m_xgOut + m_xgCopied + 16u > m_outCap)
    {
        vu_fail(ERR_OUT_FULL);
        m_xgActive = 0u;
        return;
    }
    const uint qwordOffset = m_xgCopied;
    const uint src = (m_xgSrc + m_xgCopied) & 0x3FFFu;
    const uint w0 = vu_ld(src);
    const uint w1 = vu_ld(src + 4u);
    const uint dst = m_outBase + m_xgOut + m_xgCopied;
    vu_io_out_st(dst, w0);
    vu_io_out_st(dst + 4u, w1);
    vu_io_out_st(dst + 8u, vu_ld(src + 8u));
    vu_io_out_st(dst + 12u, vu_ld(src + 12u));
    m_xgCopied += 16u;
    if (m_xgTagEnd == 0u)
    {
        const uint nloop = w0 & 0x7FFFu;
        const uint format = (w1 >> 26) & 3u;
        uint nreg = (w1 >> 28) & 0xFu;
        if (nreg == 0u)
            nreg = 16u;
        uint tagBytes = 16u;
        if (format == 0u)
            tagBytes += nloop * nreg * 16u;
        else if (format == 1u)
            tagBytes += ((nloop * nreg + 1u) & ~1u) * 8u;
        else // IMAGE, and FLG 3 ("disable") that works as IMAGE
            tagBytes += nloop * 16u;
        if (tagBytes > 0x10000u - qwordOffset)
        {
            vu_fail(ERR_PACKET_SIZE);
            m_xgActive = 0u;
            return;
        }
        m_xgTagEnd = qwordOffset + tagBytes;
        m_xgEop = (w0 >> 15) & 1u;
        if (m_xgEop != 0u)
            m_xgTotal = m_xgTagEnd;
    }
    if (m_xgCopied >= m_xgTagEnd)
    {
        if (m_xgEop != 0u)
            vu_xg_finish();
        else
        {
            m_xgTagEnd = 0u;
            m_xgEop = 0u;
        }
    }
}

VU1_FN void vu_xg_progress()
{
    if (m_xgActive == 0u)
        return;
    m_xgCredit += 1u;
    while (m_xgActive != 0u && m_xgCredit >= 2u && m_stop == 0u)
    {
        m_xgCredit -= 2u;
        vu_xg_copy();
    }
}

// ---- Time ------------------------------------------------------------------------------------------------------

VU1_FN void vu_advance_one()
{
    m_cycle += 1u;
    vu_commit();
    vu_xg_progress();
}

// advanceTo: cycle by cycle while PATH1 copies, otherwise straight to the next commit.
VU1_FN void vu_advance_to(uint target)
{
    while (m_cycle < target && m_stop == 0u)
    {
        if (m_xgActive == 0u)
        {
            const uint next = vu_next_commit();
            if (next > m_cycle + 1u)
            {
                const uint quiet = umin2(target, next) - 1u;
                if (quiet > m_cycle)
                    m_cycle = quiet;
            }
        }
        vu_advance_one();
    }
}

VU1_FN uint vu_vf_ready(uint access, uint ready)
{
    const uint base = (access & 31u) * 4u;
    const uint lanes = (access >> 5) & 15u;
    if ((lanes & 8u) != 0u)
        ready = umax2(ready, m_vfReady[base]);
    if ((lanes & 4u) != 0u)
        ready = umax2(ready, m_vfReady[base + 1u]);
    if ((lanes & 2u) != 0u)
        ready = umax2(ready, m_vfReady[base + 2u]);
    if ((lanes & 1u) != 0u)
        ready = umax2(ready, m_vfReady[base + 3u]);
    return ready;
}

// calculatePairReadyCycle: the cycle the pair can issue at.
VU1_FN uint vu_pair_ready(uint w2, uint w3, uint w4, uint w5)
{
    uint ready = m_cycle;
    ready = vu_vf_ready(w2 & 0x1FFu, ready);
    ready = vu_vf_ready((w2 >> 9) & 0x1FFu, ready);
    ready = vu_vf_ready((w2 >> 18) & 0x1FFu, ready);
    ready = vu_vf_ready(w3 & 0x1FFu, ready);
    const uint viRead = w4 & 0xFFFEu;
    for (uint v = 1u; v < 16u; ++v) // a fixed count: with constant words (vu1_image.hlsl) every index is constant
        if ((viRead & (1u << v)) != 0u)
            ready = umax2(ready, m_viReady[v]);
    const uint accRead = w5 & 0xFu;
    for (uint c = 0u; c < 4u; ++c)
        if ((accRead & (8u >> c)) != 0u)
            ready = umax2(ready, m_accReady[c]);
    const uint pipe = (w5 >> 26) & 7u;
    if (pipe == kPipeFdiv && m_fdivValid != 0u)
        ready = umax2(ready, m_fdivReady);
    if (pipe == kPipeEfu)
        ready = umax2(ready, m_efuResReady);
    if (((w5 >> 29) & 1u) != 0u && m_fdivValid != 0u)
        ready = umax2(ready, m_fdivReady);
    if (((w5 >> 30) & 1u) != 0u)
    {
        if (m_efuValid[0] != 0u)
            ready = umax2(ready, m_efuReady[0]);
        if (m_efuValid[1] != 0u)
            ready = umax2(ready, m_efuReady[1]);
    }
    if (pipe == kPipeXgkick && m_xgActive != 0u)
        ready = umax2(ready, m_cycle + 1u);
    return ready;
}

// ---- Upper instructions (execUpper) -----------------------------------------------------------------------------

VU1_FN uint vu_upper_operand(uint src, uint ft, uint c)
{
    if (src < 4u)
        return sf_norm(m_vf[ft * 4u + src]);
    if (src == US_VT)
        return sf_norm(m_vf[ft * 4u + c]);
    if (src == US_Q)
        return sf_norm(m_q);
    return sf_norm(m_i);
}

VU1_FN void vu_exec_upper(uint u, uint w6)
{
    const uint kind = (w6 >> 8) & 0xFu;
    const uint src = (w6 >> 12) & 7u;
    const uint shift = (w6 >> 17) & 0xFu;
    const bool productSum = ((w6 >> 21) & 1u) != 0u;
    const uint dest = (u >> 21) & 0xFu;
    const uint ft = (u >> 16) & 31u;
    const uint fs = (u >> 11) & 31u;
    if (kind == UK_NOP)
        return;
    if (kind == UK_CLIP)
    {
        const uint wBits = m_vf[ft * 4u + 3u];
        const int limit = (wBits & 0x7F800000u) != 0u ? int(wBits & 0x7FFFFFFFu) : 0x007FFFFF;
        uint flags = 0u;
        for (uint c = 0u; c < 3u; ++c)
        {
            const uint bits = m_vf[fs * 4u + c];
            if (int(bits) > limit)
                flags |= 1u << (c * 2u);
            if (int(bits ^ kSign) > limit)
                flags |= 2u << (c * 2u);
        }
        m_workingClip = ((m_workingClip << 6) | flags) & 0xFFFFFFu;
        vu_flag_push(0u, 0u, 0u, m_workingClip, FW_CLIP);
        return;
    }
    if (kind == UK_ITOF || kind == UK_FTOI || kind == UK_ABS)
    {
        for (uint c = 0u; c < 4u; ++c)
        {
            const uint raw = m_vf[fs * 4u + c];
            if (kind == UK_ITOF)
                m_ures[c] = sf_itof(raw, shift);
            else if (kind == UK_FTOI)
                m_ures[c] = sf_ftoi(sf_norm(raw), shift);
            else
                m_ures[c] = sf_norm(raw) & 0x7FFFFFFFu;
        }
        return;
    }
    if (kind == UK_MAX || kind == UK_MIN)
    {
        for (uint c = 0u; c < 4u; ++c)
        {
            const uint s = sf_norm(m_vf[fs * 4u + c]);
            const uint t = vu_upper_operand(src, ft, c);
            const bool takeS = kind == UK_MAX ? sf_gt(s, t) : sf_gt(t, s);
            m_ures[c] = takeS ? s : t;
        }
        return;
    }
    // FMAC: the float result rounded toward zero, replaced by +-0 or +-FLT_MAX where the exact value is below FLT_MIN
    // or above FLT_MAX (normalizeFmacResult), and the MAC/status flags of the exact values.
    const bool cross = kind == UK_OPMSUB || kind == UK_OPMULA;
    uint mac = 0u;
    uint status = 0u;
    uint extra = 0u;
    for (uint c = 0u; c < 4u; ++c)
    {
        const uint lane = 8u >> c;
        m_ures[c] = 0u;
        if ((dest & lane) == 0u)
            continue;
        // OPMULA/OPMSUB: x = y*z, y = z*x, z = x*y; w reads w*w for the product's sticky flags only.
        const uint left = cross ? (c == 0u ? 1u : (c == 1u ? 2u : (c == 2u ? 0u : 3u))) : c;
        const uint right = cross ? (c == 0u ? 2u : (c == 1u ? 0u : (c == 2u ? 1u : 3u))) : c;
        const uint s = sf_norm(m_vf[fs * 4u + left]);
        const uint t = cross ? sf_norm(m_vf[ft * 4u + right]) : vu_upper_operand(src, ft, c);
        const uint a = sf_norm(m_acc[c]);
        uint flags = 1u; // OPMULA/OPMSUB's w: zero
        uint productFlags = 0u;
        m_ures[c] = 0u;
        if (!(cross && c == 3u))
            m_ures[c] = vu_fmac_lane(kind, s, t, a, flags, productFlags);
        else if (productSum)
            productFlags = vu_product_flags(s, t);
        mac |= vu_mac_bits(flags, lane);
        status |= flags;
        if (productSum)
            extra |= productFlags;
    }
    if (dest != 0u)
        vu_flag_push(mac, status, extra, 0u, FW_MAC | FW_STATUS);
}

// ---- EFU functions (vuEatan, vuEsin, vuEexp) --------------------------------------------------------------------

VU1_FN uint vu_eatan(uint value)
{
    const uint squared = sf_mul0(value, value);
    uint poly = 0xBB84D7E7u;
    poly = sf_add0(0x3CB31652u, sf_mul0(squared, poly));
    poly = sf_add0(0xBD6501C4u, sf_mul0(squared, poly));
    poly = sf_add0(0x3DC577DFu, sf_mul0(squared, poly));
    poly = sf_add0(0xBE0E6C63u, sf_mul0(squared, poly));
    poly = sf_add0(0x3E4C40A6u, sf_mul0(squared, poly));
    poly = sf_add0(0xBEAAA61Cu, sf_mul0(squared, poly));
    poly = sf_add0(0x3F7FFFF5u, sf_mul0(squared, poly));
    return sf_add0(0x3F490FDBu, sf_mul0(value, poly));
}

VU1_FN uint vu_esin(uint value)
{
    const uint squared = sf_mul0(value, value);
    uint poly = 0x362E9C14u;
    poly = sf_add0(0xB94FB21Fu, sf_mul0(squared, poly));
    poly = sf_add0(0x3C08873Eu, sf_mul0(squared, poly));
    poly = sf_add0(0xBE2AAAA4u, sf_mul0(squared, poly));
    poly = sf_add0(0x3F800000u, sf_mul0(squared, poly));
    return sf_mul0(value, poly);
}

VU1_FN uint vu_eexp(uint value)
{
    uint poly = 0x353961ACu;
    poly = sf_add0(0x36B63510u, sf_mul0(value, poly));
    poly = sf_add0(0x3933E553u, sf_mul0(value, poly));
    poly = sf_add0(0x3B29D3FFu, sf_mul0(value, poly));
    poly = sf_add0(0x3D0007F4u, sf_mul0(value, poly));
    poly = sf_add0(0x3E7FFFA8u, sf_mul0(value, poly));
    poly = sf_add0(0x3F800000u, sf_mul0(value, poly));
    poly = sf_mul0(poly, poly);
    poly = sf_mul0(poly, poly);
    return !sf_is_zero(poly) ? sf_div(0x3F800000u, poly) : kFltMax;
}

// x*x + y*y + z*z of the normalized lanes, in that order.
VU1_FN uint vu_sum_squares(uint fs)
{
    const uint x = sf_norm(m_vf[fs * 4u]);
    const uint y = sf_norm(m_vf[fs * 4u + 1u]);
    const uint z = sf_norm(m_vf[fs * 4u + 2u]);
    return sf_add0(sf_add0(sf_mul0(x, x), sf_mul0(y, y)), sf_mul0(z, z));
}

// std::sqrt for a value that is not negative (-0 stays -0).
VU1_FN uint vu_sqrt_keep_zero(uint value)
{
    return sf_is_zero(value) ? value : sf_sqrt(value);
}

// ---- Lower instructions (execLower) -----------------------------------------------------------------------------

// readBranchVi: a conditional branch right after the VI was written sees the value from before.
VU1_FN uint vu_branch_vi(uint reg)
{
    if (reg == 0u)
        return 0u;
    if (m_vibValid != 0u && m_vibReg == reg)
        return m_vibValue;
    return m_vi[reg];
}

VU1_FN void vu_branch(uint target)
{
    m_branchPending = 1u;
    m_branchTarget = target & 0x3FFFu;
    m_branchDelay = 1u;
}

VU1_FN void vu_load_lres(uint qwordByte)
{
    m_lres[0] = vu_ld(qwordByte);
    m_lres[1] = vu_ld(qwordByte + 4u);
    m_lres[2] = vu_ld(qwordByte + 8u);
    m_lres[3] = vu_ld(qwordByte + 12u);
}

VU1_FN void vu_set_lres(uint value)
{
    m_lres[0] = value;
    m_lres[1] = value;
    m_lres[2] = value;
    m_lres[3] = value;
}

VU1_FN void vu_exec_lower(uint l, uint kind, uint pc)
{
    const uint ft = (l >> 16) & 31u;
    const uint fs = (l >> 11) & 31u;
    const uint it = (l >> 16) & 15u;
    const uint is = (l >> 11) & 15u;
    const uint dest = (l >> 21) & 0xFu;
    const int imm11 = int(l << 21) >> 21;
    const uint imm24 = l & 0xFFFFFFu;
    const uint imm12 = (((l >> 21) & 1u) << 11) | (l & 0x7FFu);
    const uint imm15 = (l & 0x7FFu) | ((l >> 10) & 0x7800u);
    const uint branchTarget = pc + 8u + uint(imm11 * 8);
    const uint fsf = (l >> 21) & 3u;
    const uint ftf = (l >> 23) & 3u;
    switch (kind)
    {
    case LK_NOP:
        break;
    case LK_LQ:
        vu_load_lres(uint(int(m_vi[is]) + imm11) * 16u);
        break;
    case LK_SQ:
    {
        const uint base = fs * 4u;
        vu_st_lanes((uint(int(m_vi[it]) + imm11) * 16u) & 0x3FF0u, dest, m_vf[base], m_vf[base + 1u], m_vf[base + 2u],
                    m_vf[base + 3u]);
        break;
    }
    case LK_ILW:
        m_lvi = vu_ld(uint(int(m_vi[is]) + imm11) * 16u + vu_first_lane(dest) * 4u);
        break;
    case LK_ISW:
    {
        const uint value = m_vi[it] & 0xFFFFu;
        vu_st_lanes((uint(int(m_vi[is]) + imm11) * 16u) & 0x3FF0u, dest, value, value, value, value);
        break;
    }
    case LK_IADDIU:
        m_lvi = m_vi[is] + imm15;
        break;
    case LK_ISUBIU:
        m_lvi = m_vi[is] - imm15;
        break;
    case LK_FCEQ:
        m_lvi = (m_clip & 0xFFFFFFu) == imm24 ? 1u : 0u;
        break;
    case LK_FCSET:
        m_workingClip = imm24;
        vu_flag_drop_same_cycle(FW_CLIP);
        vu_flag_push(0u, 0u, 0u, m_workingClip, FW_CLIP);
        break;
    case LK_FCAND:
        m_lvi = (m_clip & imm24) != 0u ? 1u : 0u;
        break;
    case LK_FCOR:
        m_lvi = ((m_clip | imm24) & 0xFFFFFFu) == 0xFFFFFFu ? 1u : 0u;
        break;
    case LK_FSEQ:
        m_lvi = (m_status & 0xFFFu) == imm12 ? 1u : 0u;
        break;
    case LK_FSSET:
        vu_flag_drop_same_cycle(FW_STATUS);
        vu_flag_push(0u, imm12 & 0xFC0u, 0u, 0u, FW_STICKY);
        break;
    case LK_FSAND:
        m_lvi = (m_status & 0xFFFu) & imm12;
        break;
    case LK_FSOR:
        m_lvi = (m_status & 0xFFFu) | imm12;
        break;
    case LK_FMEQ:
        m_lvi = (m_mac & 0xFFFFu) == (m_vi[is] & 0xFFFFu) ? 1u : 0u;
        break;
    case LK_FMAND:
        m_lvi = m_mac & (m_vi[is] & 0xFFFFu);
        break;
    case LK_FMOR:
        m_lvi = m_mac | (m_vi[is] & 0xFFFFu);
        break;
    case LK_FCGET:
        m_lvi = m_clip & 0x0FFFu;
        break;
    case LK_B:
        vu_branch(branchTarget);
        break;
    case LK_BAL:
        m_lvi = (pc + 16u) / 8u;
        vu_branch(branchTarget);
        break;
    case LK_JR:
        vu_branch((m_vi[is] & 0xFFFFu) * 8u);
        break;
    case LK_JALR:
        m_lvi = (pc + 16u) / 8u;
        vu_branch((m_vi[is] & 0xFFFFu) * 8u);
        break;
    case LK_IBEQ:
        if (sext16(vu_branch_vi(is)) == sext16(vu_branch_vi(it)))
            vu_branch(branchTarget);
        break;
    case LK_IBNE:
        if (sext16(vu_branch_vi(is)) != sext16(vu_branch_vi(it)))
            vu_branch(branchTarget);
        break;
    case LK_IBLTZ:
        if (int(sext16(vu_branch_vi(is))) < 0)
            vu_branch(branchTarget);
        break;
    case LK_IBGTZ:
        if (int(sext16(vu_branch_vi(is))) > 0)
            vu_branch(branchTarget);
        break;
    case LK_IBLEZ:
        if (int(sext16(vu_branch_vi(is))) <= 0)
            vu_branch(branchTarget);
        break;
    case LK_IBGEZ:
        if (int(sext16(vu_branch_vi(is))) >= 0)
            vu_branch(branchTarget);
        break;
    case LK_IADD:
        m_lvi = m_vi[is] + m_vi[it];
        break;
    case LK_ISUB:
        m_lvi = m_vi[is] - m_vi[it];
        break;
    case LK_IADDI:
        m_lvi = m_vi[is] + uint(int((l >> 6) & 0x1Fu) << 27 >> 27);
        break;
    case LK_IAND:
        m_lvi = m_vi[is] & m_vi[it];
        break;
    case LK_IOR:
        m_lvi = m_vi[is] | m_vi[it];
        break;
    case LK_MOVE:
        m_lres[0] = m_vf[fs * 4u];
        m_lres[1] = m_vf[fs * 4u + 1u];
        m_lres[2] = m_vf[fs * 4u + 2u];
        m_lres[3] = m_vf[fs * 4u + 3u];
        break;
    case LK_MR32:
        m_lres[0] = m_vf[fs * 4u + 1u];
        m_lres[1] = m_vf[fs * 4u + 2u];
        m_lres[2] = m_vf[fs * 4u + 3u];
        m_lres[3] = m_vf[fs * 4u];
        break;
    case LK_LQI:
        vu_load_lres((m_vi[is] & 0xFFFFu) * 16u);
        m_lvi = m_vi[is] + 1u;
        break;
    case LK_SQI:
    {
        const uint base = fs * 4u;
        vu_st_lanes(((m_vi[it] & 0xFFFFu) * 16u) & 0x3FF0u, dest, m_vf[base], m_vf[base + 1u], m_vf[base + 2u],
                    m_vf[base + 3u]);
        m_lvi = m_vi[it] + 1u;
        break;
    }
    case LK_LQD:
    {
        const uint decremented = is != 0u ? sext16(m_vi[is] - 1u) : 0u;
        vu_load_lres((decremented & 0xFFFFu) * 16u);
        m_lvi = decremented;
        break;
    }
    case LK_SQD:
    {
        const uint decremented = it != 0u ? sext16(m_vi[it] - 1u) : 0u;
        const uint base = fs * 4u;
        vu_st_lanes(((decremented & 0xFFFFu) * 16u) & 0x3FF0u, dest, m_vf[base], m_vf[base + 1u], m_vf[base + 2u],
                    m_vf[base + 3u]);
        m_lvi = decremented;
        break;
    }
    case LK_DIV:
    {
        const uint num = sf_norm(m_vf[fs * 4u + fsf]);
        const uint den = sf_norm(m_vf[ft * 4u + ftf]);
        if (sf_is_zero(den))
            vu_queue_q(((num ^ den) & kSign) | kFltMax, 7u, sf_is_zero(num) ? 0x10u : 0x20u);
        else
            vu_queue_q(sf_div(num, den), 7u, 0u);
        break;
    }
    case LK_SQRT:
    {
        const uint value = sf_norm(m_vf[ft * 4u + ftf]);
        vu_queue_q(sf_sqrt(value), 7u, sf_is_neg(value) ? 0x10u : 0u);
        break;
    }
    case LK_RSQRT:
    {
        const uint num = sf_norm(m_vf[fs * 4u + fsf]);
        const uint radicand = sf_norm(m_vf[ft * 4u + ftf]);
        const uint den = sf_sqrt(radicand);
        if (!sf_is_zero(den))
            vu_queue_q(sf_div(num, den), 13u, sf_is_neg(radicand) ? 0x10u : 0u);
        else
            vu_queue_q((num & kSign) | kFltMax, 13u, sf_is_zero(num) ? 0x10u : 0x20u);
        break;
    }
    case LK_MTIR:
        m_lvi = m_vf[fs * 4u + fsf];
        break;
    case LK_MFIR:
        vu_set_lres(sext16(m_vi[is]));
        break;
    case LK_ILWR:
        m_lvi = vu_ld((m_vi[is] & 0xFFFFu) * 16u + vu_first_lane(dest) * 4u);
        break;
    case LK_ISWR:
    {
        const uint value = m_vi[it] & 0xFFFFu;
        vu_st_lanes(((m_vi[is] & 0xFFFFu) * 16u) & 0x3FF0u, dest, value, value, value, value);
        break;
    }
    case LK_RNEXT:
    {
        const uint x = (m_r >> 4) & 1u;
        const uint y = (m_r >> 22) & 1u;
        m_r = (((m_r << 1) ^ x ^ y) & 0x007FFFFFu) | 0x3F800000u;
        vu_set_lres(m_r);
        break;
    }
    case LK_RGET:
        vu_set_lres(m_r);
        break;
    case LK_RINIT:
        m_r = 0x3F800000u | (m_vf[fs * 4u + fsf] & 0x007FFFFFu);
        break;
    case LK_RXOR:
        m_r = 0x3F800000u | ((m_r ^ m_vf[fs * 4u + fsf]) & 0x007FFFFFu);
        break;
    case LK_MFP:
        vu_set_lres(m_p);
        break;
    case LK_XTOP:
        m_lvi = m_top & 0x3FFu;
        break;
    case LK_XITOP:
        m_lvi = m_itop & 0x3FFu;
        break;
    case LK_XGKICK:
        vu_xg_start(m_vi[is] & 0xFFFFu);
        break;
    case LK_ESADD:
        vu_queue_p(vu_sum_squares(fs), 11u);
        break;
    case LK_ERSADD:
    {
        const uint sum = vu_sum_squares(fs);
        vu_queue_p(!sf_is_zero(sum) ? sf_div(0x3F800000u, sum) : sum, 18u);
        break;
    }
    case LK_ELENG:
        vu_queue_p(sf_sqrt(vu_sum_squares(fs)), 18u);
        break;
    case LK_ERLENG:
    {
        const uint length = sf_sqrt(vu_sum_squares(fs));
        vu_queue_p(!sf_is_zero(length) ? sf_div(0x3F800000u, length) : length, 24u);
        break;
    }
    case LK_EATANXY:
    case LK_EATANXZ:
    {
        const uint x = sf_norm(m_vf[fs * 4u]);
        const uint other = sf_norm(m_vf[fs * 4u + (kind == LK_EATANXY ? 1u : 2u)]);
        vu_queue_p(!sf_is_zero(x) ? vu_eatan(sf_div(other, x)) : 0u, 54u);
        break;
    }
    case LK_ESUM:
    {
        uint sum = 0u;
        for (uint c = 0u; c < 4u; ++c)
            sum = sf_add0(sum, sf_norm(m_vf[fs * 4u + c]));
        vu_queue_p(sum, 12u);
        break;
    }
    case LK_ERSQRT:
    {
        const uint value = sf_norm(m_vf[fs * 4u + fsf]);
        uint result = value;
        if (!sf_is_neg(value))
        {
            result = vu_sqrt_keep_zero(value);
            if (!sf_is_zero(result))
                result = sf_div(0x3F800000u, result);
        }
        vu_queue_p(result, 18u);
        break;
    }
    case LK_ESQRT:
    {
        const uint value = sf_norm(m_vf[fs * 4u + fsf]);
        vu_queue_p(!sf_is_neg(value) ? vu_sqrt_keep_zero(value) : value, 12u);
        break;
    }
    case LK_ESIN:
        vu_queue_p(vu_esin(sf_norm(m_vf[fs * 4u + fsf])), 29u);
        break;
    case LK_ERCPR:
    {
        const uint value = sf_norm(m_vf[fs * 4u + fsf]);
        vu_queue_p(!sf_is_zero(value) ? sf_div(0x3F800000u, value) : value, 12u);
        break;
    }
    case LK_EATAN:
        vu_queue_p(vu_eatan(sf_norm(m_vf[fs * 4u + fsf])), 54u);
        break;
    case LK_EEXP:
        vu_queue_p(vu_eexp(sf_norm(m_vf[fs * 4u + fsf])), 44u);
        break;
    default: // WAITQ, WAITP: their wait is in vu_pair_ready
        break;
    }
}

// ---- One pair (stepPair) ------------------------------------------------------------------------------------------

#define STEP_CONTINUE 0u
#define STEP_ENDED 1u
#define STEP_BUDGET 2u
#define STEP_STOP 3u

// The pair at pc (m_pc), from its decoded words: vu_step reads them from the program buffer, an image compiled ahead
// (vu1_image.hlsl) passes them as constants, so that the compiler folds everything that depends on them.
VU1_FN uint vu_step_pair(uint pc, uint l, uint u, uint w2, uint w3, uint w4, uint w5, uint w6)
{
    vu_commit();
    if (((w6 >> 22) & 1u) != 0u)
    {
        vu_fail(ERR_RESERVED);
        return STEP_STOP;
    }

    uint ready = vu_pair_ready(w2, w3, w4, w5);
    while (ready > m_cycle)
    {
        if (ready >= m_budget)
        {
            vu_advance_to(m_budget);
            break;
        }
        vu_advance_to(ready);
        if (m_stop != 0u)
            return STEP_STOP;
        ready = vu_pair_ready(w2, w3, w4, w5);
    }
    if (m_cycle >= m_budget)
        return STEP_BUDGET;

    const bool iBit = ((w3 >> 28) & 1u) != 0u;
    const uint viWrites = (w4 >> 16) & 0xFFFEu;
    const uint writtenVi = viWrites != 0u ? firstbitlow(viWrites) : 0u;
    const uint oldVi = m_vi[writtenVi];
    m_lvi = oldVi; // an instruction that leaves its VI as it was writes it back

    // Both halves read the registers as they were before the pair.
    vu_exec_upper(u, w6);
    if (!iBit)
        vu_exec_lower(l, w6 & 0xFFu, pc);
    m_vibValid = 0u;

    const uint upperWrite = (w3 >> 9) & 0x1FFu;
    const uint lowerWrite = (w3 >> 18) & 0x1FFu;
    const bool lowerSuppressed = ((w3 >> 27) & 1u) != 0u;
    const uint accWrite = (w5 >> 4) & 0xFu;
    const uint upperLatency = (w5 >> 8) & 0x3Fu;
    const uint lowerLatency = (w5 >> 14) & 0x3Fu;
    const uint viLatency = (w5 >> 20) & 0x3Fu;
    if (accWrite != 0u)
    {
        for (uint c = 0u; c < 4u; ++c)
            if ((accWrite & (8u >> c)) != 0u)
            {
                m_acc[c] = m_ures[c];
                m_accReady[c] = m_cycle + 1u;
            }
        m_regReadyMax = umax2(m_regReadyMax, m_cycle + 1u);
    }
    const uint upperReg = upperWrite & 31u;
    const uint lowerReg = lowerWrite & 31u;
    if (lowerReg != 0u && !lowerSuppressed)
    {
        const uint lanes = (lowerWrite >> 5) & 15u;
        for (uint c = 0u; c < 4u; ++c)
            if ((lanes & (8u >> c)) != 0u)
            {
                m_vf[lowerReg * 4u + c] = m_lres[c];
                m_vfReady[lowerReg * 4u + c] = m_cycle + lowerLatency;
            }
        m_regReadyMax = umax2(m_regReadyMax, m_cycle + lowerLatency);
    }
    if (upperReg != 0u)
    {
        const uint lanes = (upperWrite >> 5) & 15u;
        for (uint c = 0u; c < 4u; ++c)
            if ((lanes & (8u >> c)) != 0u)
            {
                m_vf[upperReg * 4u + c] = m_ures[c];
                m_vfReady[upperReg * 4u + c] = m_cycle + upperLatency;
            }
        m_regReadyMax = umax2(m_regReadyMax, m_cycle + upperLatency);
    }
    if (writtenVi != 0u)
    {
        m_vi[writtenVi] = sext16(m_lvi);
        m_viReady[writtenVi] = m_cycle + viLatency;
        m_regReadyMax = umax2(m_regReadyMax, m_cycle + viLatency);
        if (((w5 >> 31) & 1u) != 0u)
        {
            m_vibValid = 1u;
            m_vibReg = writtenVi;
            m_vibValue = oldVi;
        }
    }
    if (iBit)
        m_i = sf_norm(l);

    m_pc = (pc + 8u) & 0x3FF8u;
    if (m_branchPending != 0u)
    {
        if (m_branchDelay == 0u)
        {
            m_pc = m_branchTarget & 0x3FFFu;
            m_branchPending = 0u;
        }
        else
            m_branchDelay -= 1u;
    }

    const bool dHalt = ((w3 >> 30) & 1u) != 0u && m_dBitEnabled != 0u;
    const bool tHalt = ((w3 >> 31) & 1u) != 0u && m_tBitEnabled != 0u;
    const bool haltBit = dHalt || tHalt;
    const bool haltBranch = haltBit && ((w5 >> 26) & 7u) == kPipeBranch;
    bool ended = false;
    if (m_haltAfterDs != 0u)
    {
        m_stoppedD = m_pendingHaltD;
        m_stoppedT = m_pendingHaltT;
        ended = true;
    }
    else if (m_ebit != 0u)
        ended = true;
    else if (haltBit && !haltBranch)
    {
        m_stoppedD = dHalt ? 1u : 0u;
        m_stoppedT = tHalt ? 1u : 0u;
        ended = true;
    }
    else if (((w3 >> 29) & 1u) != 0u)
        m_ebit = 1u;
    else if (haltBranch)
    {
        m_haltAfterDs = 1u;
        m_pendingHaltD = dHalt ? 1u : 0u;
        m_pendingHaltT = tHalt ? 1u : 0u;
    }
    vu_advance_one();
    if (m_stop != 0u)
        return STEP_STOP;
    return ended ? STEP_ENDED : STEP_CONTINUE;
}

VU1_FN uint vu_step()
{
    const uint pairWord = (m_progBase + (m_pc >> 3) * kPairWords) * 4u;
    return vu_step_pair(m_pc, vu_io_prog_ld(pairWord), vu_io_prog_ld(pairWord + 4u), vu_io_prog_ld(pairWord + 8u),
                        vu_io_prog_ld(pairWord + 12u), vu_io_prog_ld(pairWord + 16u), vu_io_prog_ld(pairWord + 20u),
                        vu_io_prog_ld(pairWord + 24u));
}

// flushPipelines: the program ended, everything in flight finishes (register writes, an XGKICK included).
VU1_FN void vu_flush_interpreter()
{
    while (((m_fdivValid | m_efuValid[0] | m_efuValid[1] | m_xgActive | m_flagCount) != 0u || m_cycle < m_regReadyMax) &&
           m_stop == 0u)
    {
        if (m_xgActive == 0u)
        {
            uint next = vu_next_commit();
            if (m_cycle < m_regReadyMax)
                next = umin2(next, m_regReadyMax);
            if (next != 0xFFFFFFFFu && next > m_cycle + 1u)
                m_cycle = next - 1u;
        }
        vu_advance_one();
    }
}

// The compiled code's end (runFast; runLoopWith's flushPipelines then finds nothing pending): the XGKICK's rest is
// copied, the flags, Q and P are committed and no cycle passes. Q comes after the flag records ready by its own ready
// cycle (foldStatusSlow: an FSSET record after it replaces its sticky D/I bits), P in the order its slots become ready.
VU1_FN void vu_flush_compiled()
{
    while (m_xgActive != 0u && m_stop == 0u)
        vu_xg_copy();
    const uint now = m_cycle;
    if (m_fdivValid != 0u)
    {
        m_cycle = m_fdivReady;
        vu_commit_flags_due();
        m_q = m_fdivValue;
        const uint di = m_fdivDi & 0x30u;
        m_status = (m_status & 0xFCFu) | di | (di << 6);
        m_fdivValid = 0u;
    }
    m_cycle = 0xFFFFFFFFu;
    vu_commit_flags_due();
    m_cycle = now;
    for (uint e = 0u; e < 2u; ++e)
    {
        uint first = 2u;
        for (uint slot = 0u; slot < 2u; ++slot)
            if (m_efuValid[slot] != 0u && (first == 2u || m_efuReady[slot] < m_efuReady[first]))
                first = slot;
        if (first != 2u)
        {
            m_p = m_efuValue[first];
            m_efuValid[first] = 0u;
        }
    }
}

// ---- Run records ----------------------------------------------------------------------------------------------

VU1_FN uint vu_rd(uint word)
{
    return vu_io_run_ld(m_runBase + word * 4u);
}

VU1_FN void vu_wr(uint word, uint value)
{
    vu_io_run_st(m_runBase + word * 4u, value);
}

VU1_FN void vu_load_state()
{
    for (uint k = 0u; k < 128u; ++k)
    {
        m_vf[k] = vu_rd(RS_VF + k);
        m_vfReady[k] = vu_rd(RS_VF_READY + k);
    }
    for (uint v = 0u; v < 16u; ++v)
    {
        m_vi[v] = vu_rd(RS_VI + v);
        m_viReady[v] = vu_rd(RS_VI_READY + v);
    }
    for (uint c = 0u; c < 4u; ++c)
    {
        m_acc[c] = vu_rd(RS_ACC + c);
        m_accReady[c] = vu_rd(RS_ACC_READY + c);
    }
    m_q = vu_rd(RS_Q);
    m_p = vu_rd(RS_P);
    m_i = vu_rd(RS_I);
    m_r = vu_rd(RS_R);
    m_pc = vu_rd(RS_PC);
    m_mac = vu_rd(RS_MAC);
    m_clip = vu_rd(RS_CLIP);
    m_status = vu_rd(RS_STATUS);
    m_top = vu_rd(RS_TOP);
    m_itop = vu_rd(RS_ITOP);
    m_branchPending = vu_rd(RS_BRANCH_PENDING);
    m_branchTarget = vu_rd(RS_BRANCH_TARGET);
    m_branchDelay = vu_rd(RS_BRANCH_DELAY);
    m_ebit = vu_rd(RS_EBIT);
    m_haltAfterDs = vu_rd(RS_HALT_AFTER_DS);
    m_dBitEnabled = vu_rd(RS_DBIT_ENABLED);
    m_tBitEnabled = vu_rd(RS_TBIT_ENABLED);
    m_stoppedD = vu_rd(RS_STOPPED_D);
    m_stoppedT = vu_rd(RS_STOPPED_T);
    m_pendingHaltD = vu_rd(RS_PENDING_HALT_D);
    m_pendingHaltT = vu_rd(RS_PENDING_HALT_T);
    m_fdivValid = vu_rd(RS_FDIV_VALID);
    m_fdivReady = vu_rd(RS_FDIV_READY);
    m_fdivValue = vu_rd(RS_FDIV_VALUE);
    m_fdivDi = vu_rd(RS_FDIV_DI);
    for (uint e = 0u; e < 2u; ++e)
    {
        m_efuValid[e] = vu_rd(RS_EFU_VALID + e);
        m_efuReady[e] = vu_rd(RS_EFU_READY + e);
        m_efuValue[e] = vu_rd(RS_EFU_VALUE + e);
    }
    m_efuResReady = vu_rd(RS_EFU_RES_READY);
    m_workingClip = vu_rd(RS_WORKING_CLIP);
    m_vibValid = vu_rd(RS_VIB_VALID);
    m_vibReg = vu_rd(RS_VIB_REG);
    m_vibValue = vu_rd(RS_VIB_VALUE);
    m_flagCount = umin2(vu_rd(RS_FLAG_COUNT), kMaxFlagEntries);
    for (uint f = 0u; f < kMaxFlagEntries; ++f)
    {
        const uint base = RS_FLAGS + f * kFlagWords;
        m_flagReady[f] = vu_rd(base);
        m_flagIssue[f] = vu_rd(base + 1u);
        m_flagMac[f] = vu_rd(base + 2u);
        m_flagStatus[f] = vu_rd(base + 3u);
        m_flagExtra[f] = vu_rd(base + 4u);
        m_flagClip[f] = vu_rd(base + 5u);
        m_flagWrites[f] = vu_rd(base + 6u);
    }
    m_cycle = vu_rd(RS_CYCLE);
    m_budget = vu_rd(RS_BUDGET);
    m_progBase = vu_rd(RS_PROG);
    m_memBase = vu_rd(RS_MEM);
    m_outBase = vu_rd(RS_OUT);
    m_outCap = vu_rd(RS_OUT_CAP);
    m_endMode = vu_rd(RS_END_MODE);
    m_kernelPc = vu_rd(RS_KERNEL_PC);
    m_kernelSkip = vu_rd(RS_KERNEL_SKIP);
    // A run handed back by a loop kernel goes on with its packets; it never stops with an XGKICK in flight.
    const bool resume = vu_rd(RS_RESUME) != 0u;
    m_regReadyMax = resume ? vu_rd(RS_REG_READY_MAX) : 0u;
    m_outUsed = resume ? vu_rd(RS_OUT_USED) : 0u;
    m_packets = resume ? vu_rd(RS_PACKETS) : 0u;
    m_xgActive = 0u;
    m_xgCredit = 0u;
    m_stop = 0u;
    m_result = RESULT_RUNNING;
    m_error = 0u;
    m_lvi = 0u;
}

VU1_FN void vu_store_state()
{
    for (uint k = 0u; k < 128u; ++k)
    {
        vu_wr(RS_VF + k, m_vf[k]);
        vu_wr(RS_VF_READY + k, m_vfReady[k]);
    }
    for (uint v = 0u; v < 16u; ++v)
    {
        vu_wr(RS_VI + v, m_vi[v]);
        vu_wr(RS_VI_READY + v, m_viReady[v]);
    }
    for (uint c = 0u; c < 4u; ++c)
    {
        vu_wr(RS_ACC + c, m_acc[c]);
        vu_wr(RS_ACC_READY + c, m_accReady[c]);
    }
    vu_wr(RS_Q, m_q);
    vu_wr(RS_P, m_p);
    vu_wr(RS_I, m_i);
    vu_wr(RS_R, m_r);
    vu_wr(RS_PC, m_pc);
    vu_wr(RS_MAC, m_mac);
    vu_wr(RS_CLIP, m_clip);
    vu_wr(RS_STATUS, m_status);
    vu_wr(RS_BRANCH_PENDING, m_branchPending);
    vu_wr(RS_BRANCH_TARGET, m_branchTarget);
    vu_wr(RS_BRANCH_DELAY, m_branchDelay);
    vu_wr(RS_EBIT, m_ebit);
    vu_wr(RS_HALT_AFTER_DS, m_haltAfterDs);
    vu_wr(RS_STOPPED_D, m_stoppedD);
    vu_wr(RS_STOPPED_T, m_stoppedT);
    vu_wr(RS_PENDING_HALT_D, m_pendingHaltD);
    vu_wr(RS_PENDING_HALT_T, m_pendingHaltT);
    vu_wr(RS_FDIV_VALID, m_fdivValid);
    vu_wr(RS_FDIV_READY, m_fdivReady);
    vu_wr(RS_FDIV_VALUE, m_fdivValue);
    vu_wr(RS_FDIV_DI, m_fdivDi);
    for (uint e = 0u; e < 2u; ++e)
    {
        vu_wr(RS_EFU_VALID + e, m_efuValid[e]);
        vu_wr(RS_EFU_READY + e, m_efuReady[e]);
        vu_wr(RS_EFU_VALUE + e, m_efuValue[e]);
    }
    vu_wr(RS_EFU_RES_READY, m_efuResReady);
    vu_wr(RS_WORKING_CLIP, m_workingClip);
    vu_wr(RS_VIB_VALID, m_vibValid);
    vu_wr(RS_VIB_REG, m_vibReg);
    vu_wr(RS_VIB_VALUE, m_vibValue);
    vu_wr(RS_FLAG_COUNT, m_flagCount);
    for (uint f = 0u; f < kMaxFlagEntries; ++f)
    {
        const uint base = RS_FLAGS + f * kFlagWords;
        vu_wr(base, m_flagReady[f]);
        vu_wr(base + 1u, m_flagIssue[f]);
        vu_wr(base + 2u, m_flagMac[f]);
        vu_wr(base + 3u, m_flagStatus[f]);
        vu_wr(base + 4u, m_flagExtra[f]);
        vu_wr(base + 5u, m_flagClip[f]);
        vu_wr(base + 6u, m_flagWrites[f]);
    }
    vu_wr(RS_CYCLE, m_cycle);
    vu_wr(RS_REG_READY_MAX, m_regReadyMax);
    vu_wr(RS_KERNEL_SKIP, m_kernelSkip);
    vu_wr(RS_RESUME, 1u);
    vu_wr(RS_RESULT, m_result);
    vu_wr(RS_ERROR, m_error);
    vu_wr(RS_PACKETS, m_packets);
    vu_wr(RS_OUT_USED, m_outUsed);
    vu_wr(RS_XG_ACTIVE, m_xgActive);
}

// ---- Loop kernels -------------------------------------------------------------------------------------------------

// The flag writes in flight committed now, in their order. Before a kernel's loop, which reads no flag: the order of
// the commits, not their cycle, decides what the flags end as.
VU1_FN void vu_fold_flags()
{
    const uint now = m_cycle;
    m_cycle = 0xFFFFFFFFu;
    vu_commit_flags_due();
    m_cycle = now;
}

// Whether the run can stop for the skinning kernel (vu1_skin.hlsli) at the loop's top (0x0268): whole vertices up to
// vi10, the loop's first reads ready when it comes to them (so it does not stall), nothing in flight the loop's timing
// or the flags' order would depend on, and the cycles for it in the budget.
VU1_FN bool vu_skin_entry_ok()
{
    const int first = int(m_vi[8]);
    const int last = int(m_vi[10]);
    if (first >= last || ((last - first) & 3) != 0 || last - first > 0x400)
        return false;
    const uint vertices = uint(last - first) / 4u;
    if (m_cycle + 30u * vertices + 2u >= m_budget)
        return false;
    if (m_branchPending != 0u || m_ebit != 0u || m_haltAfterDs != 0u || m_xgActive != 0u)
        return false;
    // (register, the pair of the loop that first reads it before the loop writes it)
    const uint firstReads[9] = {24u, 18u, 25u, 26u, 27u, 13u, 16u, 14u, 15u};
    const uint firstPairs[9] = {0u, 0u, 1u, 2u, 3u, 17u, 20u, 24u, 25u};
    for (uint k = 0u; k < 9u; ++k)
        for (uint c = 0u; c < 4u; ++c)
            if (m_vfReady[firstReads[k] * 4u + c] > m_cycle + firstPairs[k])
                return false;
    const uint vis[7] = {3u, 5u, 6u, 7u, 8u, 9u, 10u};
    for (uint v = 0u; v < 7u; ++v)
        if (m_viReady[vis[v]] > m_cycle)
            return false;
    // An FSSET in flight replaces the sticky D/I bits a DIV in flight sets: their order is the cycle's.
    if (m_fdivValid != 0u)
        for (uint f = 0u; f < m_flagCount; ++f)
            if ((m_flagWrites[f] & FW_STICKY) != 0u)
                return false;
    return true;
}

// runLoopWith for one run: until the program ends (E bit, then its delay slot), the cycle budget runs out or an
// error stops it.
// The step vu_run takes: the interpreter's, or an image's own (vu1_image.hlsl).
#ifndef VU1_STEP
#define VU1_STEP vu_step
#endif

VU1_FN void vu_run(uint runIndex, bool kernels)
{
    m_runBase = runIndex * kRunWords * 4u;
    if (vu_rd(RS_RESULT) != RESULT_RUNNING)
        return; // ended, or waiting for a loop kernel
    vu_load_state();
    m_kernelsOn = kernels ? 1u : 0u;
    bool ended = false;
    bool suspended = false;
    VU1_LOOP while (m_cycle < m_budget && m_stop == 0u)
    {
        if (m_pc == m_kernelPc && m_kernelsOn != 0u && m_kernelSkip == 0u && vu_skin_entry_ok())
        {
            vu_fold_flags();
            suspended = true;
            break;
        }
        const uint stepPc = m_pc;
        const uint stepCycle = m_cycle;
        const uint step = VU1_STEP();
        VU1_PROFILE_PAIR(stepPc, m_cycle - stepCycle);
        if (step == STEP_ENDED)
        {
            ended = true;
            break;
        }
        if (step != STEP_CONTINUE)
            break;
    }
    if (ended)
    {
        if (m_endMode == END_INTERPRETER)
            vu_flush_interpreter();
        else
            vu_flush_compiled();
        m_ebit = 0u;
        m_haltAfterDs = 0u;
        m_pendingHaltD = 0u;
        m_pendingHaltT = 0u;
        if (m_stop == 0u)
            m_result = RESULT_ENDED;
    }
    else if (suspended)
        m_result = RESULT_KERNEL;
    else if (m_stop == 0u)
        m_result = RESULT_BUDGET;
    vu_store_state();
}

#endif
