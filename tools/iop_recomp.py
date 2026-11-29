"""Compile IOP modules (IRX, R3000A code) of the disc ahead of time into C++ for the IOP emulator (IOP AOT,
docs/findings/014-sound-sdm-spu2.md; runtime side: runtime/ps2xIOP/src/emulator/native/iop_aot.h).

    python3 tools/iop_recomp.py --out build/recomp-out/iop libsd modhsyn modmidi modsein cei pfm sdm

Modules by name: an entry of disc/IRXARC.BIN without ".irx" (libsd, modhsyn, ...) or a disc/<NAME>.IRX in lower case
(cei, pfm, sdm). Per module `iop_<name>.cpp`, plus `iop_modules.cpp` that registers them all at start-up.

The code has IopCpuCore::executeInstruction's semantics instruction for instruction: registers are read before a
pending load commits, the instruction's own write wins over the pending load, a load becomes pending for the next
instruction; branch and jump delay slots; overflow and address-error exceptions; the module's relocations (R_MIPS_26,
HI16/LO16) applied to the base the module is loaded at, at run time. Every instruction can be entered (a switch per
function); control goes back to the emulator at calls, returns, register jumps, jumps out of the function, import
stubs (not code: the emulator runs the import), exceptions, hardware and COP0 accesses and at the end of the budget
(checked before every instruction outside delay slots). The module binds where its image (text with the relocated
fields cleared, then every relocated field) matches.
"""
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
import hle_scan  # noqa: E402


def disc_modules():
    disc = os.path.join(ROOT, 'disc')
    out = {}
    for name, blob in hle_scan.irxarc(os.path.join(disc, 'IRXARC.BIN')):
        out[name[:-4] if name.lower().endswith('.irx') else name] = blob
    for f in sorted(os.listdir(disc)):
        if f.upper().endswith('.IRX'):
            out[f[:-4].lower()] = open(os.path.join(disc, f), 'rb').read()
    return out


def segment(blob):
    """The loadable bytes at address 0 (text, data)."""
    phoff, phnum = struct.unpack_from('<I', blob, 0x1C)[0], struct.unpack_from('<H', blob, 0x2C)[0]
    for i in range(phnum):
        p_type, p_off, p_vaddr, _, p_filesz = struct.unpack_from('<5I', blob, phoff + 32 * i)
        if p_type == 1 and p_vaddr == 0:
            return blob[p_off:p_off + p_filesz]
    sys.exit('no loadable segment at address 0')


_MODULES = None


def module_blob(name):
    global _MODULES
    if _MODULES is None:
        _MODULES = disc_modules()
    if name not in _MODULES:
        sys.exit('unknown module %s (have: %s)' % (name, ' '.join(sorted(_MODULES))))
    return _MODULES[name]

R_MIPS_32, R_MIPS_26, R_MIPS_HI16, R_MIPS_LO16 = 2, 4, 5, 6
# The interface of runtime/ps2xIOP/src/emulator/native/iop_aot.h the generated code is written for (PS2X_IOP_AOT_ABI):
# raise both together when the macros or helpers change.
ABI = 3


def s16(v):
    return v - 0x10000 if v & 0x8000 else v


class Irx:
    def __init__(self, name):
        self.name = name
        self.blob = module_blob(name)
        self.seg = segment(self.blob)
        b = self.blob
        phoff, phnum = struct.unpack_from('<I', b, 0x1C)[0], struct.unpack_from('<H', b, 0x2C)[0]
        self.text_size = len(self.seg)
        for i in range(phnum):
            p_type, p_off = struct.unpack_from('<2I', b, phoff + 32 * i)
            if p_type == 0x70000080:
                self.text_size = struct.unpack_from('<I', b, p_off + 12)[0]
        self.relocs = self._relocs()
        self.info = hle_scan.parse_irx(b)
        self.data = self._data_ranges()

    def word(self, a):
        return struct.unpack_from('<I', self.seg, a)[0]

    def _relocs(self):
        """offset -> (type, value): value is the addend AHL for HI16/LO16, the addend for R_MIPS_26."""
        b = self.blob
        shoff, shentsize, shnum = struct.unpack_from('<I', b, 0x20)[0], *struct.unpack_from('<HH', b, 0x2E)
        entries = []
        for i in range(shnum):
            sh_type, _, _, sh_off, sh_size = struct.unpack_from('<5I', b, shoff + i * shentsize + 4)
            if sh_type == 9:
                for r in range(sh_off, sh_off + sh_size, 8):
                    off, info = struct.unpack_from('<2I', b, r)
                    entries.append((off, info & 0xFF))
        out, pending_hi, last_hi = {}, [], None
        for off, typ in entries:
            if off >= self.text_size:
                continue
            w = self.word(off)
            if typ == R_MIPS_HI16:
                pending_hi.append(off)
            elif typ == R_MIPS_LO16:
                lo = s16(w & 0xFFFF)
                if pending_hi:
                    # every HI16 before this LO16 pairs with it (AHL = hi << 16 + signed lo)
                    for h in pending_hi:
                        out[h] = (R_MIPS_HI16, ((self.word(h) & 0xFFFF) << 16) + lo)
                    last_hi = (self.word(pending_hi[-1]) & 0xFFFF) << 16
                    pending_hi = []
                if last_hi is None:
                    sys.exit('%s: LO16 without HI16 at 0x%x' % (self.name, off))
                out[off] = (R_MIPS_LO16, last_hi + lo)
            elif typ == R_MIPS_26:
                out[off] = (R_MIPS_26, (w & 0x03FFFFFF) << 2)
            elif typ == R_MIPS_32:
                out[off] = (R_MIPS_32, w)
        if pending_hi:
            sys.exit('%s: HI16 without LO16 at %s' % (self.name, ', '.join('0x%x' % h for h in pending_hi)))
        return out

    def _data_ranges(self):
        """Import and export tables inside the text: not code."""
        data = set()
        seg = self.seg
        for off in range(0, self.text_size - 0x14, 4):
            magic = self.word(off)
            if magic not in (0x41E00000, 0x41C00000) or self.word(off + 4):
                continue
            end = off + 0x14
            if magic == 0x41E00000:
                while end + 8 <= self.text_size and self.word(end) == 0x03E00008 and self.word(end + 4) >> 16 == 0x2400:
                    end += 8
                end += 4  # the terminating zero word
            else:
                while end + 4 <= self.text_size and (self.word(end) or self.relocs.get(end, (0,))[0] == R_MIPS_32):
                    end += 4
                end += 4
            data.update(range(off, min(end, self.text_size), 4))
        return data

    def starts(self):
        s = {0}
        for off, (typ, val) in self.relocs.items():
            if typ == R_MIPS_26 and (self.word(off) >> 26) == 3 and val < self.text_size:
                s.add(val)
            if typ == R_MIPS_32 and val < self.text_size and val % 4 == 0:
                s.add(val)
        # the code after each data range starts a function
        for d in sorted(self.data):
            if d + 4 < self.text_size and d + 4 not in self.data:
                s.add(d + 4)
        return sorted(x for x in s if x not in self.data)


R = ['zero', 'at', 'v0', 'v1', 'a0', 'a1', 'a2', 'a3', 't0', 't1', 't2', 't3', 't4', 't5', 't6', 't7',
     's0', 's1', 's2', 's3', 's4', 's5', 's6', 's7', 't8', 't9', 'k0', 'k1', 'gp', 'sp', 'fp', 'ra']


def reg(n):
    return '0u' if n == 0 else 'r[%d]' % n


class Gen:
    def __init__(self, irx):
        self.m = irx
        self.lines = []

    def emit(self, text):
        self.lines.append(text)

    def imm_expr(self, off, kind):
        """The immediate of the instruction at off as C++: relocated ones depend on B."""
        w = self.m.word(off)
        rel = self.m.relocs.get(off)
        if rel and rel[0] == R_MIPS_HI16:
            return 'hi16(B + 0x%xu)' % (rel[1] & 0xFFFFFFFF)
        if rel and rel[0] == R_MIPS_LO16:
            v = 'lo16(B + 0x%xu)' % (rel[1] & 0xFFFFFFFF)
            return v if kind == 'u' else 'sx16(%s)' % v
        imm = w & 0xFFFF
        if kind == 'u':
            return '0x%xu' % imm
        return '0x%xu' % (s16(imm) & 0xFFFFFFFF)

    def target_expr(self, off):
        rel = self.m.relocs.get(off)
        if rel and rel[0] == R_MIPS_26:
            return rel[1], 'AOT_PC(0x%xu)' % rel[1]
        w = self.m.word(off)
        t = (w & 0x03FFFFFF) << 2
        return None, '((AOT_PC(0x%xu)) & 0xF0000000u) | 0x%xu' % (off + 4, t)

    def insn(self, off, delay, fn_lo, fn_hi, bail):
        """C++ for one instruction. Returns (code lines, control) where control describes a branch/jump. `bail` leaves
        before the instruction, in the interpreter's state, for anything the generated code does not do itself: an
        access outside RAM, COP0 writes and rfe, syscall, break, reserved instructions, and the cases that raise an
        exception (overflow, misalignment), which the interpreter then raises."""
        m = self.m
        w = m.word(off)
        op, rs, rt, rd, sa, fn = w >> 26, (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31, w & 63
        pc = 'AOT_PC(0x%xu)' % off
        dl = 'true' if delay else 'false'
        L = []
        wr = None      # register written (C++ expression or int)
        val = None     # value written
        load = None    # (reg, value expr)
        exc = None     # (code, extra)
        ctrl = None
        pre = []

        def write(r_, v):
            nonlocal wr, val
            wr, val = r_, v

        if w == 0:
            return ['/* nop */ AOT_COMMIT(0);'], None
        if op == 0:
            if fn == 0x00:
                write(rd, '%s << %d' % (reg(rt), sa))
            elif fn == 0x02:
                write(rd, '%s >> %d' % (reg(rt), sa))
            elif fn == 0x03:
                write(rd, 'u32(s32(%s) >> %d)' % (reg(rt), sa))
            elif fn == 0x04:
                write(rd, '%s << (%s & 31u)' % (reg(rt), reg(rs)))
            elif fn == 0x06:
                write(rd, '%s >> (%s & 31u)' % (reg(rt), reg(rs)))
            elif fn == 0x07:
                write(rd, 'u32(s32(%s) >> (%s & 31u))' % (reg(rt), reg(rs)))
            elif fn == 0x08:
                ctrl = ('jr', reg(rs))
            elif fn == 0x09:
                write(rd if rd else 31, 'AOT_PC(0x%xu)' % (off + 8))
                ctrl = ('jalr', reg(rs))
            elif fn == 0x0C:
                exc = 8
            elif fn == 0x0D:
                exc = 9
            elif fn == 0x10:
                write(rd, 'c.cpu.hi')
            elif fn == 0x11:
                pre.append('c.cpu.hi = %s;' % reg(rs))
            elif fn == 0x12:
                write(rd, 'c.cpu.lo')
            elif fn == 0x13:
                pre.append('c.cpu.lo = %s;' % reg(rs))
            elif fn == 0x18:
                pre.append('mult(c.cpu, %s, %s);' % (reg(rs), reg(rt)))
            elif fn == 0x19:
                pre.append('multu(c.cpu, %s, %s);' % (reg(rs), reg(rt)))
            elif fn == 0x1A:
                pre.append('div(c.cpu, %s, %s);' % (reg(rs), reg(rt)))
            elif fn == 0x1B:
                pre.append('divu(c.cpu, %s, %s);' % (reg(rs), reg(rt)))
            elif fn == 0x20:
                exc = ('add', reg(rs), reg(rt), rd)
            elif fn == 0x21:
                write(rd, '%s + %s' % (reg(rs), reg(rt)))
            elif fn == 0x22:
                exc = ('sub', reg(rs), reg(rt), rd)
            elif fn == 0x23:
                write(rd, '%s - %s' % (reg(rs), reg(rt)))
            elif fn == 0x24:
                write(rd, '%s & %s' % (reg(rs), reg(rt)))
            elif fn == 0x25:
                write(rd, '%s | %s' % (reg(rs), reg(rt)))
            elif fn == 0x26:
                write(rd, '%s ^ %s' % (reg(rs), reg(rt)))
            elif fn == 0x27:
                write(rd, '~(%s | %s)' % (reg(rs), reg(rt)))
            elif fn == 0x2A:
                write(rd, '(s32(%s) < s32(%s) ? 1u : 0u)' % (reg(rs), reg(rt)))
            elif fn == 0x2B:
                write(rd, '(%s < %s ? 1u : 0u)' % (reg(rs), reg(rt)))
            else:
                exc = 10
        elif op == 1:
            cond = {0x00: 's32(%s) < 0', 0x01: 's32(%s) >= 0', 0x10: 's32(%s) < 0', 0x11: 's32(%s) >= 0'}.get(rt)
            if cond is None:
                exc = 10
            else:
                if rt & 0x10:
                    write(31, 'AOT_PC(0x%xu)' % (off + 8))
                ctrl = ('b', cond % reg(rs), off + 4 + (s16(w & 0xFFFF) << 2))
        elif op in (2, 3):
            known, expr = self.target_expr(off)
            if op == 3:
                write(31, 'AOT_PC(0x%xu)' % (off + 8))
            ctrl = ('j', expr, known, op == 3)
        elif op in (4, 5, 6, 7):
            cond = {4: '%s == %s' % (reg(rs), reg(rt)), 5: '%s != %s' % (reg(rs), reg(rt)),
                    6: 's32(%s) <= 0' % reg(rs), 7: 's32(%s) > 0' % reg(rs)}[op]
            ctrl = ('b', cond, off + 4 + (s16(w & 0xFFFF) << 2))
        elif op == 8:
            exc = ('addi', reg(rs), self.imm_expr(off, 's'), rt)
        elif op == 9:
            write(rt, '%s + %s' % (reg(rs), self.imm_expr(off, 's')))
        elif op == 10:
            write(rt, '(s32(%s) < s32(%s) ? 1u : 0u)' % (reg(rs), self.imm_expr(off, 's')))
        elif op == 11:
            write(rt, '(%s < %s ? 1u : 0u)' % (reg(rs), self.imm_expr(off, 's')))
        elif op == 12:
            write(rt, '%s & %s' % (reg(rs), self.imm_expr(off, 'u')))
        elif op == 13:
            write(rt, '%s | %s' % (reg(rs), self.imm_expr(off, 'u')))
        elif op == 14:
            write(rt, '%s ^ %s' % (reg(rs), self.imm_expr(off, 'u')))
        elif op == 15:
            rel = self.m.relocs.get(off)
            if rel and rel[0] == R_MIPS_HI16:
                write(rt, '(%s << 16)' % self.imm_expr(off, 'u'))
            else:
                write(rt, '0x%xu' % ((w & 0xFFFF) << 16))
        elif op == 16:
            if rs == 0:
                load = (rt, 'c.cpu.cop0[%d]' % rd)
            elif rs == 4:
                exc = 'bail'
            elif rs == 0x10 and fn == 0x10:
                exc = 'bail'
            else:
                exc = 10
        elif op in (0x20, 0x24):
            a = '%s + %s' % (reg(rs), self.imm_expr(off, 's'))
            exc = ('lb', a, op, rt)
        elif op in (0x21, 0x25):
            a = '%s + %s' % (reg(rs), self.imm_expr(off, 's'))
            exc = ('lh', a, op, rt)
        elif op == 0x23:
            a = '%s + %s' % (reg(rs), self.imm_expr(off, 's'))
            exc = ('lw', a, op, rt)
        elif op in (0x22, 0x26):
            a = '%s + %s' % (reg(rs), self.imm_expr(off, 's'))
            exc = ('lwlr', a, op, rt)
        elif op == 0x28:
            exc = ('sb', '%s + %s' % (reg(rs), self.imm_expr(off, 's')), reg(rt))
        elif op == 0x29:
            exc = ('sh', '%s + %s' % (reg(rs), self.imm_expr(off, 's')), reg(rt))
        elif op == 0x2B:
            exc = ('sw', '%s + %s' % (reg(rs), self.imm_expr(off, 's')), reg(rt))
        elif op == 0x2A:
            exc = ('swlr', '%s + %s' % (reg(rs), self.imm_expr(off, 's')), reg(rt), 'AOT_SWL')
        elif op == 0x2E:
            exc = ('swlr', '%s + %s' % (reg(rs), self.imm_expr(off, 's')), reg(rt), 'AOT_SWR')
        else:
            exc = 10

        if isinstance(exc, int) or exc == 'bail':
            L.append('{ %s }' % bail)
            return L, None
        if isinstance(exc, tuple):
            kind = exc[0]
            if kind in ('add', 'sub', 'addi'):
                opn = '+' if kind != 'sub' else '-'
                L.append('{ const int64_t t = int64_t(s32(%s)) %s int64_t(s32(%s));' % (exc[1], opn, exc[2]))
                L.append('  if (t > INT32_MAX || t < INT32_MIN) { %s }' % bail)
                L.append('  const uint32_t v = u32(s32(t)); AOT_WRITE(%d, v); }' % exc[3])
                return L, ctrl
            if kind in ('lb', 'lh', 'lw'):
                size = {'lb': 1, 'lh': 2, 'lw': 4}[kind]
                L.append('{ const uint32_t a = %s;' % exc[1])
                cond = '!AOT_RAM(a, %d)' % size if size == 1 else '(a & %du) || !AOT_RAM(a, %d)' % (size - 1, size)
                L.append('  if (%s) { %s }' % (cond, bail))
                val = {(0x20): 'u32(s32(s8(AOT_LD8(a))))', 0x24: 'u32(AOT_LD8(a))', 0x21: 'u32(s32(s16v(AOT_LD16(a))))',
                       0x25: 'u32(AOT_LD16(a))', 0x23: 'AOT_LD32(a)'}[exc[2]]
                L.append('  const uint32_t v = %s; AOT_COMMIT(0); AOT_LOAD(%d, v); }' % (val, exc[3]))
                return L, None
            if kind == 'lwlr':
                L.append('{ const uint32_t a = %s;' % exc[1])
                L.append('  if (!AOT_RAM(a & ~3u, 4)) { %s }' % bail)
                L.append('  const uint32_t v = %s(a, (plr == %du && plr != 0u) ? plv : %s); AOT_COMMIT(0); AOT_LOAD(%d, v); }'
                         % ('AOT_LWL' if exc[2] == 0x22 else 'AOT_LWR', exc[3], reg(exc[3]), exc[3]))
                return L, None
            if kind in ('sb', 'sh', 'sw'):
                size = {'sb': 1, 'sh': 2, 'sw': 4}[kind]
                L.append('{ const uint32_t a = %s;' % exc[1])
                cond = '!AOT_RAM(a, %d)' % size if size == 1 else '(a & %du) || !AOT_RAM(a, %d)' % (size - 1, size)
                L.append('  if (%s) { %s }' % (cond, bail))
                st = {'sb': 'c.mem.write8(a, u8(%s))', 'sh': 'c.mem.write16(a, u16(%s))', 'sw': 'c.mem.write32(a, %s)'}[kind]
                L.append('  %s; AOT_COMMIT(0); }' % (st % exc[2]))
                return L, None
            if kind == 'swlr':
                L.append('{ const uint32_t a = %s;' % exc[1])
                L.append('  if (!AOT_RAM(a & ~3u, 4)) { %s }' % bail)
                L.append('  %s(a, %s); AOT_COMMIT(0); }' % (exc[3], exc[2]))
                return L, None
        body = ' '.join(pre)
        if load is not None:
            L.append('{ %s const uint32_t v = %s; AOT_COMMIT(0); AOT_LOAD(%d, v); }' % (body, load[1], load[0]))
        elif wr is not None:
            L.append('{ %s const uint32_t v = %s; AOT_WRITE(%d, v); }' % (body, val, wr))
        else:
            L.append('{ %s AOT_COMMIT(0); }' % body)
        return L, ctrl

    def function(self, lo, hi):
        m = self.m
        name = 'f_%x' % lo
        self.emit('static void %s(Ctx &c)' % name)
        self.emit('{')
        self.emit('    auto &r = c.cpu.gpr; const uint32_t B = c.base; (void)B;')
        self.emit('    uint32_t plr = 0u, plv = 0u;')
        self.emit('    uint64_t clk = c.now, end = c.end;')
        self.emit('    switch (c.cpu.pc - c.pcBase)')
        self.emit('    {')
        for off in range(lo, hi, 4):
            if off not in m.data:
                self.emit('    case 0x%x: goto L_%x;' % (off, off))
        self.emit('    default: return;')
        self.emit('    }')
        off = lo
        while off < hi:
            if off in m.data:
                off += 4
                continue
            self.emit('L_%x:' % off)
            self.emit('    AOT_STEP(0x%xu);' % off)
            code, ctrl = self.insn(off, False, lo, hi, 'AOT_BAIL(0x%xu);' % off)
            if ctrl is None:
                for c_ in code:
                    self.emit('    ' + c_)
                off += 4
                continue
            # A branch or jump: its own effects, then the delay slot, then the transfer.
            kind = ctrl[0]
            if kind == 'b':
                self.emit('    { const bool take = %s;' % ctrl[1])
                for c_ in code:
                    self.emit('      ' + c_)
            elif kind in ('jr', 'jalr'):
                self.emit('    { const uint32_t target = %s;' % ctrl[1])
                for c_ in code:
                    self.emit('      ' + c_)
            else:
                self.emit('    {')
                for c_ in code:
                    self.emit('      ' + c_)
            ds = off + 4
            # Leaving between the branch and its delay slot (the budget ends there, or the delay slot is not in this
            # function): the interpreter's state after a branch, which runs the delay slot and makes the transfer.
            if kind == 'b':
                pend = 'if (take) { c.cpu.branchPending = true; c.cpu.branchTarget = AOT_PC(0x%xu); }' % (ctrl[2] & 0xFFFFFFFF)
            elif kind in ('jr', 'jalr'):
                pend = 'c.cpu.branchPending = true; c.cpu.branchTarget = target;'
            else:
                pend = 'c.cpu.branchPending = true; c.cpu.branchTarget = %s;' % ctrl[1]
            leave = 'c.cpu.pc = AOT_PC(0x%xu); %s goto out;' % (ds, pend)
            if ds < hi and ds not in m.data:
                dcode, dctrl = self.insn(ds, True, lo, hi, '--clk; end = clk; %s' % leave)
                self.emit('      if (clk >= end) { %s }' % leave)
                self.emit('      AOT_DELAY();')
                for c_ in dcode:
                    self.emit('      ' + c_)
            else:
                self.emit('      %s' % leave)
            # transfer
            if kind == 'b':
                t = ctrl[2]
                if lo <= t < hi and t not in m.data:
                    self.emit('      if (take) goto L_%x;' % t)
                else:
                    self.emit('      if (take) { c.cpu.pc = AOT_PC(0x%xu); goto out; }' % (t & 0xFFFFFFFF))
                self.emit('    }')
                if ds + 4 < hi:
                    self.emit('    goto L_%x;' % (ds + 4) if (ds + 4) not in m.data else '    c.cpu.pc = AOT_PC(0x%xu); goto out;' % (ds + 4))
                else:
                    self.emit('    c.cpu.pc = AOT_PC(0x%xu); goto out;' % (ds + 4))
            elif kind in ('jr', 'jalr'):
                self.emit('      c.cpu.pc = target; goto out; }')
            else:
                known, expr, link = ctrl[2], ctrl[1], ctrl[3]
                if known is not None and not link and lo <= known < hi and known not in m.data:
                    self.emit('      goto L_%x; }' % known)
                else:
                    self.emit('      c.cpu.pc = %s; goto out; }' % expr)
            off += 4
        self.emit('    c.cpu.pc = AOT_PC(0x%xu);' % hi)
        self.emit('out:')
        self.emit('    c.cpu.pendingLoad = plr != 0u; c.cpu.pendingLoadReg = plr; c.cpu.pendingLoadValue = plv;')
        self.emit('    c.now = clk; c.end = end;')
        self.emit('    return;')
        self.emit('out_exc:')
        self.emit('    c.now = clk; c.end = end;')
        self.emit('    return;')
        self.emit('}')
        self.emit('')
        return name

    def image_hash(self):
        text = bytearray(self.m.seg[:self.m.text_size])
        masks = {R_MIPS_32: 0xFFFFFFFF, R_MIPS_26: 0x03FFFFFF, R_MIPS_HI16: 0xFFFF, R_MIPS_LO16: 0xFFFF}
        for off, (typ, _) in self.m.relocs.items():
            w = struct.unpack_from('<I', text, off)[0] & ~masks[typ] & 0xFFFFFFFF
            struct.pack_into('<I', text, off, w)
        h = 0xcbf29ce484222325
        for b in text:
            h = ((h ^ b) * 0x100000001b3) & 0xFFFFFFFFFFFFFFFF
        return h

    def module(self):
        m = self.m
        starts = m.starts()
        bounds = []
        for i, s in enumerate(starts):
            e = starts[i + 1] if i + 1 < len(starts) else m.text_size
            for d in range(s, e, 4):  # a function never spans a data range
                if d in m.data:
                    e = d
                    break
            if e > s:
                bounds.append((s, e))
        ident = self.ident = ''.join(ch if ch.isalnum() else '_' for ch in m.name)
        self.emit('// Generated by tools/iop_recomp.py from the disc\'s %s (%s): do not edit.' % (m.name, m.info['name']))
        self.emit('#include "emulator/native/iop_aot.h"')
        self.emit('')
        self.emit('static_assert(PS2X_IOP_AOT_ABI == %d, "generated/iop is out of date: run tools/iop_recomp.py (tools/generate.sh)");' % ABI)
        self.emit('')
        self.emit('namespace ps2x::iop::detail::aot::gen_%s' % ident)
        self.emit('{')
        self.emit('namespace')
        self.emit('{')
        names = []
        for s_, e in bounds:
            names.append((s_, e, self.function(s_, e)))
        self.emit('const Function kFunctions[] = {')
        for s_, e, n in names:
            self.emit('    {0x%xu, 0x%xu, %s},' % (s_, e, n))
        self.emit('};')
        self.emit('const Relocation kRelocations[] = {')
        for off in sorted(m.relocs):
            typ, val = m.relocs[off]
            self.emit('    {0x%xu, %du, 0x%xu},' % (off, typ, val & 0xFFFFFFFF))
        self.emit('};')
        self.emit('}')
        self.emit('extern const Module kModule;')
        self.emit('const Module kModule{"%s", 0x%xu, kFunctions, sizeof(kFunctions) / sizeof(kFunctions[0]), kRelocations,'
                  % (m.info['name'], m.text_size))
        self.emit('                     sizeof(kRelocations) / sizeof(kRelocations[0]), 0x%016xull};' % self.image_hash())
        self.emit('}')
        return '\n'.join(self.lines) + '\n'


def write_if_changed(path, text):
    if os.path.exists(path) and open(path).read() == text:
        return
    with open(path, 'w') as f:
        f.write(text)


def main():
    args = sys.argv[1:]
    out = None
    if '--out' in args:
        i = args.index('--out')
        out = args[i + 1]
        del args[i:i + 2]
    if not out or not args:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    os.makedirs(out, exist_ok=True)
    idents = []
    for name in args:
        irx = Irx(name)
        gen = Gen(irx)
        code = gen.module()
        write_if_changed(os.path.join(out, 'iop_%s.cpp' % gen.ident), code)
        idents.append(gen.ident)
        print('iop_recomp: %s (%s): %d bytes of code, %d relocations, %d functions' % (
            name, irx.info['name'], irx.text_size, len(irx.relocs), code.count('static void f_')))
    reg = ['// Generated by tools/iop_recomp.py: registers the IOP modules compiled ahead of time. Do not edit.',
           '#include "emulator/native/iop_aot.h"', '']
    for i in idents:
        reg.append('namespace ps2x::iop::detail::aot::gen_%s { extern const Module kModule; }' % i)
    reg += ['', 'namespace', '{', 'const bool kRegistered = []', '{']
    for i in idents:
        reg.append('    ps2x::iop::detail::aot::registerModule(ps2x::iop::detail::aot::gen_%s::kModule);' % i)
    reg += ['    return true;', '}();', '}', '']
    write_if_changed(os.path.join(out, 'iop_modules.cpp'), '\n'.join(reg))
    return 0


if __name__ == '__main__':
    sys.exit(main())
