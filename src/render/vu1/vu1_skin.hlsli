// The skinned renderers' vertex loop as a kernel (docs/findings/016-vu1-gpu.md, approach B): images 7c830d1530c39ac7
// and 8d50140db708f8af, 0x0268-0x0350, 30 pairs a vertex. Per vertex: the four bone matrices whose rows 696-699 the
// vertex's indices pick, blended by its weights, transform its position and normal; position, two qwords as they came
// and the normal go out four qwords a vertex (vi08) over the five it came in (vi03), up to vi10. The loop loads the
// next vertex while it works on this one, so a vertex's inputs are its record in VU memory (the first vertex's: the
// registers the set-up loaded). One workgroup takes one run that stopped at 0x0268 (RESULT_KERNEL), one thread a
// vertex (up to four each); the thread of the last vertex also writes the registers, flags in flight and ready cycles
// the loop leaves, and the run goes on at 0x0358 in the interpreter, 30 cycles a vertex later. Results, flags and
// cycles are those of the interpreter core (vu1_core.hlsli) pair by pair. A run whose bone rows or records the loop's
// own stores would reach is handed back unchanged and runs the loop in the interpreter (RS_KERNEL_SKIP).
//
// The includer defines the I/O of vu1_exec.hlsl (vu_io_*) and runs the four phases in order, all threads of a group
// through each before the next (a barrier between them).
#ifndef VU1_SKIN_HLSLI
#define VU1_SKIN_HLSLI

#include "vu1_fmac.hlsli"

#define SK_THREADS 64u
#define SK_MAX_VERTICES 256u
#define SK_LOOP_PC 0x0268u
#define SK_EXIT_PC 0x0358u
#define SK_PAIRS 30u
#define SK_ONE 0x3F800000u

VU1_GROUPSHARED uint gs_rec[SK_MAX_VERTICES * 20u]; // records 1..n of the run's vertices as they were (5 qwords each)
VU1_GROUPSHARED uint gs_reg[40]; // the first vertex's registers: vf13-vf16, vf18, vf24-vf27, then vi05, vi09, vi06, vi07
VU1_GROUPSHARED uint gs_active;
VU1_GROUPSHARED uint gs_in;      // vi03, vi08 and the vertex count at the loop's top
VU1_GROUPSHARED uint gs_out;
VU1_GROUPSHARED uint gs_n;
VU1_GROUPSHARED uint gs_top;     // the cycle at the loop's top
VU1_GROUPSHARED uint gs_memBase;
VU1_GROUPSHARED uint gs_i;
VU1_GROUPSHARED uint gs_conflict;
VU1_GROUPSHARED uint gs_nextBone[4];  // the indices of the vertex after the last
VU1_GROUPSHARED uint gs_nextRow[16];  // its bones' rows 699 before any store
VU1_GROUPSHARED uint gs_sticky; // the class flags (and product flags) of every flag write the loop commits
VU1_GROUPSHARED uint gs_lastMac;
VU1_GROUPSHARED uint gs_lastStatus;

VU1_FN uint sk_rd(uint run, uint word)
{
    return vu_io_run_ld((run * kRunWords + word) * 4u);
}

VU1_FN void sk_wr(uint run, uint word, uint value)
{
    vu_io_run_st((run * kRunWords + word) * 4u, value);
}

VU1_FN uint4 sk_ldq(uint memBase, uint qword)
{
    const uint at = memBase + (qword & 0x3FFu) * 16u;
    return uint4(vu_io_mem_ld(at), vu_io_mem_ld(at + 4u), vu_io_mem_ld(at + 8u), vu_io_mem_ld(at + 12u));
}

VU1_FN void sk_stq(uint memBase, uint qword, uint4 value)
{
    const uint at = memBase + (qword & 0x3FFu) * 16u;
    vu_io_mem_st(at, value[0]);
    vu_io_mem_st(at + 4u, value[1]);
    vu_io_mem_st(at + 8u, value[2]);
    vu_io_mem_st(at + 12u, value[3]);
}

VU1_FN uint4 sk_rdq(uint run, uint word)
{
    return uint4(sk_rd(run, word), sk_rd(run, word + 1u), sk_rd(run, word + 2u), sk_rd(run, word + 3u));
}

VU1_FN void sk_wrq(uint run, uint word, uint4 value)
{
    sk_wr(run, word, value[0]);
    sk_wr(run, word + 1u, value[1]);
    sk_wr(run, word + 2u, value[2]);
    sk_wr(run, word + 3u, value[3]);
}

VU1_FN uint4 sk_rec(uint vertex, uint q) // vertex >= 1
{
    const uint base = ((vertex - 1u) * 5u + q) * 4u;
    return uint4(gs_rec[base], gs_rec[base + 1u], gs_rec[base + 2u], gs_rec[base + 3u]);
}

VU1_FN uint4 sk_splat(uint value)
{
    return uint4(value, value, value, value);
}

// An FMAC on all four lanes (operands as the registers hold them; a: the ACC), and its flag write.
VU1_FN uint4 sk_fmac(uint kind, uint4 s, uint4 t, uint4 a, OUT(uint) mac, OUT(uint) status, OUT(uint) extra)
{
    uint4 r = uint4(0u, 0u, 0u, 0u);
    mac = 0u;
    status = 0u;
    extra = 0u;
    VU1_UNROLL for (uint c = 0u; c < 4u; ++c)
    {
        uint flags;
        uint productFlags;
        r[c] = vu_fmac_lane(kind, sf_norm(s[c]), sf_norm(t[c]), sf_norm(a[c]), flags, productFlags);
        mac |= vu_mac_bits(flags, 8u >> c);
        status |= flags;
        if (kind == UK_MADD)
            extra |= productFlags;
    }
    return r;
}

VU1_FN uint4 sk_itof0(uint4 raw)
{
    return uint4(sf_itof(raw[0], 0u), sf_itof(raw[1], 0u), sf_itof(raw[2], 0u), sf_itof(raw[3], 0u));
}

// What the loop holds at its top for a vertex, from the vertex's record (pairs 0x0330-0x0350 of the loop before).
struct SkVertex
{
    uint4 pos;    // vf13: ADDx of the record's qword 0
    uint4 q14;    // vf14: ADDx of qword 1
    uint4 q15;    // vf15: ITOF0 of qword 2
    uint4 nrm;    // vf16: MULi of ITOF0 of qword 3
    uint4 weight; // vf18: qword 4 as loaded
    uint4 row0;   // vf24-vf27: row 699 of the four bones
    uint4 row1;
    uint4 row2;
    uint4 row3;
    uint4 bone;   // vi05, vi09, vi06, vi07: the indices in qword 4
    // The flag writes of the ADDx at 0x0338, the ADDx at 0x0340 and the MULi at 0x0350 that made pos, q14 and nrm.
    uint mac0, status0, mac1, status1, mac2, status2;
};

VU1_FN SkVertex sk_from_record(uint vertex, uint memBase, uint iBits)
{
    SkVertex v;
    uint extra;
    v.pos = sk_fmac(UK_ADD, sk_rec(vertex, 0u), sk_splat(0u), sk_splat(0u), v.mac0, v.status0, extra);
    v.q14 = sk_fmac(UK_ADD, sk_rec(vertex, 1u), sk_splat(0u), sk_splat(0u), v.mac1, v.status1, extra);
    v.q15 = sk_itof0(sk_rec(vertex, 2u));
    v.nrm = sk_fmac(UK_MUL, sk_itof0(sk_rec(vertex, 3u)), sk_splat(iBits), sk_splat(0u), v.mac2, v.status2, extra);
    v.weight = sk_rec(vertex, 4u);
    VU1_UNROLL for (uint c = 0u; c < 4u; ++c)
        v.bone[c] = sext16(v.weight[c]);
    v.row0 = sk_ldq(memBase, v.bone[0] + 699u);
    v.row1 = sk_ldq(memBase, v.bone[1] + 699u);
    v.row2 = sk_ldq(memBase, v.bone[2] + 699u);
    v.row3 = sk_ldq(memBase, v.bone[3] + 699u);
    return v;
}

VU1_FN uint4 sk_reg(uint index)
{
    return uint4(gs_reg[index * 4u], gs_reg[index * 4u + 1u], gs_reg[index * 4u + 2u], gs_reg[index * 4u + 3u]);
}

VU1_FN SkVertex sk_from_registers()
{
    SkVertex v;
    v.pos = sk_reg(0u);
    v.q14 = sk_reg(1u);
    v.q15 = sk_reg(2u);
    v.nrm = sk_reg(3u);
    v.weight = sk_reg(4u);
    v.row0 = sk_reg(5u);
    v.row1 = sk_reg(6u);
    v.row2 = sk_reg(7u);
    v.row3 = sk_reg(8u);
    v.bone = sk_reg(9u);
    v.mac0 = 0u;
    v.status0 = 0u;
    v.mac1 = 0u;
    v.status1 = 0u;
    v.mac2 = 0u;
    v.status2 = 0u;
    return v;
}

// One blended row: ACC = a * w.x + b * w.y + c * w.z, then a * ... + d * w.w (four pairs); sticky collects the flags.
VU1_FN uint4 sk_blend(SkVertex v, uint4 a, uint4 b, uint4 c, uint4 d, INOUT(uint) sticky)
{
    uint mac;
    uint status;
    uint extra;
    uint4 acc = sk_fmac(UK_MUL, a, sk_splat(v.weight[0]), sk_splat(0u), mac, status, extra);
    sticky |= status | extra;
    acc = sk_fmac(UK_MADD, b, sk_splat(v.weight[1]), acc, mac, status, extra);
    sticky |= status | extra;
    acc = sk_fmac(UK_MADD, c, sk_splat(v.weight[2]), acc, mac, status, extra);
    sticky |= status | extra;
    const uint4 row = sk_fmac(UK_MADD, d, sk_splat(v.weight[3]), acc, mac, status, extra);
    sticky |= status | extra;
    return row;
}

// ---- Phases ---------------------------------------------------------------------------------------------------------

// What the threads read of the record, read once: the last vertex's thread overwrites it while the others work.
VU1_FN void sk_phase_init(uint run, uint thread, bool valid)
{
    if (thread != 0u)
        return;
    gs_active = valid && sk_rd(run, RS_RESULT) == RESULT_KERNEL ? 1u : 0u;
    gs_conflict = 0u;
    gs_sticky = 0u;
    gs_lastMac = 0u;
    gs_lastStatus = 0u;
    if (gs_active == 0u)
        return;
    gs_in = sk_rd(run, RS_VI + 3u);
    gs_out = sk_rd(run, RS_VI + 8u);
    gs_n = (sk_rd(run, RS_VI + 10u) - gs_out) / 4u;
    gs_top = sk_rd(run, RS_CYCLE);
    gs_memBase = sk_rd(run, RS_MEM);
    gs_i = sk_rd(run, RS_I);
    const uint regs[9] = {13u, 14u, 15u, 16u, 18u, 24u, 25u, 26u, 27u};
    for (uint r = 0u; r < 9u; ++r)
        for (uint c = 0u; c < 4u; ++c)
            gs_reg[r * 4u + c] = sk_rd(run, RS_VF + regs[r] * 4u + c);
    gs_reg[36] = sk_rd(run, RS_VI + 5u);
    gs_reg[37] = sk_rd(run, RS_VI + 9u);
    gs_reg[38] = sk_rd(run, RS_VI + 6u);
    gs_reg[39] = sk_rd(run, RS_VI + 7u);
}

// The records as they are before any vertex is stored, and whether a store would reach a record before the loop reads
// it, or any bone row.
VU1_FN void sk_phase_read(uint run, uint thread)
{
    if (gs_active == 0u)
        return;
    const uint memBase = gs_memBase;
    const uint inQ = gs_in;
    const uint outQ = gs_out;
    const uint n = gs_n;
    uint conflict = 0u;
    for (uint q = thread; q < n * 5u; q += SK_THREADS)
    {
        const uint qword = inQ + q;
        const uint4 value = sk_ldq(memBase, qword);
        gs_rec[q * 4u] = value[0];
        gs_rec[q * 4u + 1u] = value[1];
        gs_rec[q * 4u + 2u] = value[2];
        gs_rec[q * 4u + 3u] = value[3];
        // Record q / 5 + 1 is read in the loop of the vertex before it, after the stores of the vertices before that.
        if (((qword - outQ) & 0x3FFu) < (q / 5u) * 4u)
            conflict |= 1u;
    }
    for (uint vertex = thread; vertex <= n; vertex += SK_THREADS)
    {
        uint4 bone;
        if (vertex == 0u)
            bone = sk_reg(9u);
        else
        {
            const uint4 q4 = sk_ldq(memBase, inQ + (vertex - 1u) * 5u + 4u);
            bone = uint4(sext16(q4[0]), sext16(q4[1]), sext16(q4[2]), sext16(q4[3]));
        }
        if (vertex == n)
        {
            // Only their rows 699 are read, into the registers the loop leaves (sk_phase_finish).
            VU1_UNROLL for (uint b = 0u; b < 4u; ++b)
            {
                gs_nextBone[b] = bone[b];
                const uint4 row = sk_ldq(memBase, bone[b] + 699u);
                VU1_UNROLL for (uint c = 0u; c < 4u; ++c)
                    gs_nextRow[b * 4u + c] = row[c];
            }
            continue;
        }
        VU1_UNROLL for (uint b = 0u; b < 4u; ++b)
            for (uint row = 696u; row <= 699u; ++row)
                if (((bone[b] + row - outQ) & 0x3FFu) < n * 4u)
                    conflict |= 4u;
    }
    if (conflict != 0u)
        VU1_ATOMIC_OR(gs_conflict, conflict);
}

// The ready cycles the loop's last vertex leaves: each write of its 30 pairs, from the decoded program (vu_step).
VU1_FN void sk_ready_cycles(uint run, uint lastTop)
{
    const uint progBase = sk_rd(run, RS_PROG);
    uint readyMax = sk_rd(run, RS_REG_READY_MAX);
    for (uint p = 0u; p < SK_PAIRS; ++p)
    {
        const uint pairWord = (progBase + ((SK_LOOP_PC >> 3) + p) * kPairWords) * 4u;
        const uint w3 = vu_io_prog_ld(pairWord + 12u);
        const uint w4 = vu_io_prog_ld(pairWord + 16u);
        const uint w5 = vu_io_prog_ld(pairWord + 20u);
        const uint issue = lastTop + p;
        const uint upperWrite = (w3 >> 9) & 0x1FFu;
        const uint lowerWrite = (w3 >> 18) & 0x1FFu;
        const bool lowerSuppressed = ((w3 >> 27) & 1u) != 0u;
        const uint accWrite = (w5 >> 4) & 0xFu;
        const uint upperLatency = (w5 >> 8) & 0x3Fu;
        const uint lowerLatency = (w5 >> 14) & 0x3Fu;
        const uint viLatency = (w5 >> 20) & 0x3Fu;
        const uint viWrites = (w4 >> 16) & 0xFFFEu;
        for (uint c = 0u; c < 4u; ++c)
            if ((accWrite & (8u >> c)) != 0u)
            {
                sk_wr(run, RS_ACC_READY + c, issue + 1u);
                readyMax = umax2(readyMax, issue + 1u);
            }
        if ((lowerWrite & 31u) != 0u && !lowerSuppressed)
            for (uint c = 0u; c < 4u; ++c)
                if (((lowerWrite >> 5) & (8u >> c)) != 0u)
                {
                    sk_wr(run, RS_VF_READY + (lowerWrite & 31u) * 4u + c, issue + lowerLatency);
                    readyMax = umax2(readyMax, issue + lowerLatency);
                }
        if ((upperWrite & 31u) != 0u)
            for (uint c = 0u; c < 4u; ++c)
                if (((upperWrite >> 5) & (8u >> c)) != 0u)
                {
                    sk_wr(run, RS_VF_READY + (upperWrite & 31u) * 4u + c, issue + upperLatency);
                    readyMax = umax2(readyMax, issue + upperLatency);
                }
        if (viWrites != 0u)
        {
            sk_wr(run, RS_VI_READY + firstbitlow(viWrites), issue + viLatency);
            readyMax = umax2(readyMax, issue + viLatency);
        }
    }
    sk_wr(run, RS_REG_READY_MAX, readyMax);
}

VU1_FN void sk_flag_entry(uint run, uint slot, uint issue, uint mac, uint status)
{
    const uint base = RS_FLAGS + slot * kFlagWords;
    sk_wr(run, base, issue + 4u);
    sk_wr(run, base + 1u, issue);
    sk_wr(run, base + 2u, mac);
    sk_wr(run, base + 3u, status);
    sk_wr(run, base + 4u, 0u);
    sk_wr(run, base + 5u, 0u);
    sk_wr(run, base + 6u, FW_MAC | FW_STATUS);
}

VU1_FN void sk_phase_vertices(uint run, uint thread)
{
    if (gs_active == 0u || gs_conflict != 0u)
        return;
    const uint memBase = gs_memBase;
    const uint inQ = gs_in;
    const uint outQ = gs_out;
    const uint n = gs_n;
    const uint iBits = gs_i;
    const uint top = gs_top;
    uint sticky = 0u;
    for (uint k = thread; k < n; k += SK_THREADS)
    {
        SkVertex v;
        if (k == 0u)
            v = sk_from_registers();
        else
            v = sk_from_record(k, memBase, iBits);
        // 0x0268-0x02E0: the blended matrix, rows 699, 696, 697, 698 of the four bones (each pair loads the next row).
        const uint4 m0 = sk_blend(v, v.row0, v.row1, v.row2, v.row3, sticky);
        const uint4 m1 = sk_blend(v, sk_ldq(memBase, v.bone[0] + 696u), sk_ldq(memBase, v.bone[1] + 696u),
                                  sk_ldq(memBase, v.bone[2] + 696u), sk_ldq(memBase, v.bone[3] + 696u), sticky);
        const uint4 m2 = sk_blend(v, sk_ldq(memBase, v.bone[0] + 697u), sk_ldq(memBase, v.bone[1] + 697u),
                                  sk_ldq(memBase, v.bone[2] + 697u), sk_ldq(memBase, v.bone[3] + 697u), sticky);
        const uint4 m3 = sk_blend(v, sk_ldq(memBase, v.bone[0] + 698u), sk_ldq(memBase, v.bone[1] + 698u),
                                  sk_ldq(memBase, v.bone[2] + 698u), sk_ldq(memBase, v.bone[3] + 698u), sticky);
        // 0x02E8-0x0300: the position; 0x0308-0x0318: the normal.
        uint mac;
        uint status;
        uint extra;
        uint4 acc = sk_fmac(UK_MUL, m0, sk_splat(SK_ONE), sk_splat(0u), mac, status, extra);
        sticky |= status | extra;
        acc = sk_fmac(UK_MADD, m1, sk_splat(v.pos[0]), acc, mac, status, extra);
        sticky |= status | extra;
        acc = sk_fmac(UK_MADD, m2, sk_splat(v.pos[1]), acc, mac, status, extra);
        sticky |= status | extra;
        const uint4 position = sk_fmac(UK_MADD, m3, sk_splat(v.pos[2]), acc, mac, status, extra);
        sticky |= status | extra;
        acc = sk_fmac(UK_MUL, m1, sk_splat(v.nrm[0]), sk_splat(0u), mac, status, extra);
        sticky |= status | extra;
        acc = sk_fmac(UK_MADD, m2, sk_splat(v.nrm[1]), acc, mac, status, extra);
        sticky |= status | extra;
        const uint4 normal = sk_fmac(UK_MADD, m3, sk_splat(v.nrm[2]), acc, mac, status, extra);
        sticky |= status | extra;
        // 0x0320-0x0338
        sk_stq(memBase, outQ + k * 4u, position);
        sk_stq(memBase, outQ + k * 4u + 1u, v.q14);
        sk_stq(memBase, outQ + k * 4u + 2u, v.q15);
        sk_stq(memBase, outQ + k * 4u + 3u, normal);
        // 0x0338, 0x0340, 0x0350 prepare the next vertex; the last vertex's are still in flight at the end.
        const SkVertex next = sk_from_record(k + 1u, memBase, iBits);
        if (k + 1u < n)
        {
            sticky |= next.status0 | next.status1 | next.status2;
            continue;
        }
        gs_lastMac = mac;
        gs_lastStatus = status;
        const uint lastTop = top + (n - 1u) * SK_PAIRS;
        sk_wrq(run, RS_VF + 20u * 4u, m0);
        sk_wrq(run, RS_VF + 21u * 4u, m1);
        sk_wrq(run, RS_VF + 22u * 4u, m2);
        sk_wrq(run, RS_VF + 23u * 4u, m3);
        sk_wrq(run, RS_ACC, acc);
        sk_wrq(run, RS_VF + 4u * 4u, sk_rec(n, 0u));
        sk_wrq(run, RS_VF + 5u * 4u, sk_rec(n, 1u));
        sk_wrq(run, RS_VF + 6u * 4u, sk_rec(n, 2u));
        sk_wrq(run, RS_VF + 13u * 4u, next.pos);
        sk_wrq(run, RS_VF + 14u * 4u, next.q14);
        sk_wrq(run, RS_VF + 15u * 4u, next.q15);
        sk_wrq(run, RS_VF + 16u * 4u, next.nrm);
        sk_wrq(run, RS_VF + 18u * 4u, next.weight);
        sk_wr(run, RS_VI + 3u, sext16(inQ + n * 5u));
        sk_wr(run, RS_VI + 8u, sext16(outQ + n * 4u));
        sk_wr(run, RS_VI + 5u, next.bone[0]);
        sk_wr(run, RS_VI + 9u, next.bone[1]);
        sk_wr(run, RS_VI + 6u, next.bone[2]);
        sk_wr(run, RS_VI + 7u, next.bone[3]);
        sk_flag_entry(run, 0u, lastTop + 26u, next.mac0, next.status0);
        sk_flag_entry(run, 1u, lastTop + 27u, next.mac1, next.status1);
        sk_flag_entry(run, 2u, lastTop + 29u, next.mac2, next.status2);
        sk_wr(run, RS_FLAG_COUNT, 3u);
        sk_wr(run, RS_VIB_VALID, 0u);
        sk_wr(run, RS_CYCLE, top + n * SK_PAIRS);
        sk_ready_cycles(run, lastTop);
    }
    if (sticky != 0u)
        VU1_ATOMIC_OR(gs_sticky, sticky);
}

VU1_FN void sk_phase_finish(uint run, uint thread)
{
    if (thread != 0u || gs_active == 0u)
        return;
    if (gs_conflict != 0u)
    {
        sk_wr(run, RS_KERNEL_SKIP, gs_conflict);
        sk_wr(run, RS_RESULT, RESULT_RUNNING);
        return;
    }
    // vf24-vf27: rows 699 of the next vertex's bones, loaded at 0x0310, 0x0318, 0x0340 and 0x0350 of the last vertex:
    // what a store of the loop put there before (a qword the stores of 0x0320-0x0338 reach), else what was there.
    const uint loadPair[4] = {21u, 22u, 27u, 29u};
    for (uint b = 0u; b < 4u; ++b)
    {
        const uint qword = gs_nextBone[b] + 699u;
        const uint rel = (qword - gs_out) & 0x3FFu;
        uint4 row = uint4(gs_nextRow[b * 4u], gs_nextRow[b * 4u + 1u], gs_nextRow[b * 4u + 2u], gs_nextRow[b * 4u + 3u]);
        if (rel < gs_n * 4u && (rel / 4u + 1u < gs_n || 23u + rel % 4u < loadPair[b]))
            row = sk_ldq(gs_memBase, qword);
        sk_wrq(run, RS_VF + (24u + b) * 4u, row);
    }
    const uint status = sk_rd(run, RS_STATUS);
    sk_wr(run, RS_MAC, gs_lastMac);
    sk_wr(run, RS_STATUS, (status & 0xFF0u) | (gs_sticky << 6) | (gs_lastStatus & 0xFu));
    sk_wr(run, RS_PC, SK_EXIT_PC);
    sk_wr(run, RS_RESULT, RESULT_RUNNING);
}

#endif
