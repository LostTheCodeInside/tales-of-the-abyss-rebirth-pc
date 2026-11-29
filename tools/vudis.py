#!/usr/bin/env python3
"""Disassemble VU microcode (a VU1 code image, e.g. one PS2X_VU1_CAPTURE wrote).

  python tools/vudis.py <image.bin> [start] [end]
  python tools/vudis.py <image.bin> --follow <entry>

Each 64-bit instruction is printed as address, upper and lower instruction, and its I/E/M/D/T bits; with the I bit
the lower word is the float loaded into I. --follow prints the instructions reachable from <entry> (branches
followed, up to the E bit and its delay slot), in address order, with the branch targets marked.
"""
import argparse
import struct
import sys

DEST = 'xyzw'
FIELD = 'xyzw'


def dest(code):
    d = (code >> 21) & 0xF
    return '.' + ''.join(c for i, c in enumerate(DEST) if d & (8 >> i)) if d != 0xF else '.xyzw'


def sext(value, bits):
    return value - (1 << bits) if value & (1 << (bits - 1)) else value


UPPER_BC = ['ADD', 'SUB', 'MADD', 'MSUB', 'MAX', 'MINI', 'MUL']
UPPER_MISC = {0x1C: ('MULq', 'q'), 0x1D: ('MAXi', 'i'), 0x1E: ('MULi', 'i'), 0x1F: ('MINIi', 'i'),
              0x20: ('ADDq', 'q'), 0x21: ('MADDq', 'q'), 0x22: ('ADDi', 'i'), 0x23: ('MADDi', 'i'),
              0x24: ('SUBq', 'q'), 0x25: ('MSUBq', 'q'), 0x26: ('SUBi', 'i'), 0x27: ('MSUBi', 'i'),
              0x28: ('ADD', 'ft'), 0x29: ('MADD', 'ft'), 0x2A: ('MUL', 'ft'), 0x2B: ('MAX', 'ft'),
              0x2C: ('SUB', 'ft'), 0x2D: ('MSUB', 'ft'), 0x2E: ('OPMSUB', 'ft'), 0x2F: ('MINI', 'ft')}
# The 0x3C-0x3F group, by bits 10-6, for bits 1-0 = 00, 01, 10, 11.
UPPER_FD = [
    ['ADDAx', 'SUBAx', 'MADDAx', 'MSUBAx', 'ITOF0', 'FTOI0', 'MULAx', 'MULAq', 'ADDAq', 'SUBAq', 'ADDA', 'SUBA'],
    ['ADDAy', 'SUBAy', 'MADDAy', 'MSUBAy', 'ITOF4', 'FTOI4', 'MULAy', 'ABS', 'MADDAq', 'MSUBAq', 'MADDA', 'MSUBA'],
    ['ADDAz', 'SUBAz', 'MADDAz', 'MSUBAz', 'ITOF12', 'FTOI12', 'MULAz', 'MULAi', 'ADDAi', 'SUBAi', 'MULA', 'OPMULA'],
    ['ADDAw', 'SUBAw', 'MADDAw', 'MSUBAw', 'ITOF15', 'FTOI15', 'MULAw', 'CLIP', 'MADDAi', 'MSUBAi', None, 'NOP'],
]


def upper(code):
    op = code & 0x3F
    ft, fs, fd = (code >> 16) & 0x1F, (code >> 11) & 0x1F, (code >> 6) & 0x1F
    d = dest(code)
    if op < 0x1C:
        name = UPPER_BC[op >> 2] + FIELD[op & 3]
        return '%s%s vf%02d%s, vf%02d%s, vf%02d%s' % (name, d, fd, d, fs, d, ft, FIELD[op & 3])
    if op in UPPER_MISC:
        name, kind = UPPER_MISC[op]
        tail = {'q': 'Q', 'i': 'I', 'ft': 'vf%02d%s' % (ft, d)}[kind]
        return '%s%s vf%02d%s, vf%02d%s, %s' % (name, d, fd, d, fs, d, tail)
    if op >= 0x3C:
        index = (code >> 6) & 0x1F
        table = UPPER_FD[op & 3]
        name = table[index] if index < len(table) else None
        if name is None:
            return 'upper?? %08x' % code
        if name == 'NOP':
            return 'NOP'
        if name == 'CLIP':
            return 'CLIPw.xyz vf%02d.xyz, vf%02d.w' % (fs, ft)
        if name.startswith(('ITOF', 'FTOI')) or name == 'ABS':
            return '%s%s vf%02d%s, vf%02d%s' % (name, d, ft, d, fs, d)
        if name[-1] in 'xyzw' and name[:-1] in ('ADDA', 'SUBA', 'MADDA', 'MSUBA', 'MULA'):
            return '%s%s ACC%s, vf%02d%s, vf%02d%s' % (name, d, d, fs, d, ft, name[-1])
        if name[-1] in 'qi':
            return '%s%s ACC%s, vf%02d%s, %s' % (name, d, d, fs, d, name[-1].upper())
        return '%s%s ACC%s, vf%02d%s, vf%02d%s' % (name, d, d, fs, d, ft, d)
    return 'upper?? %08x' % code


LOWER_T3 = {
    0: {0x0C: 'MOVE', 0x0D: 'LQI', 0x0E: 'DIV', 0x0F: 'MTIR', 0x10: 'RNEXT', 0x19: 'MFP', 0x1A: 'XTOP', 0x1B: 'XGKICK',
        0x1C: 'ESADD', 0x1D: 'EATANxy', 0x1E: 'ESQRT', 0x1F: 'ESIN'},
    1: {0x0C: 'MR32', 0x0D: 'SQI', 0x0E: 'SQRT', 0x0F: 'MFIR', 0x10: 'RGET', 0x1A: 'XITOP', 0x1C: 'ERSADD',
        0x1D: 'EATANxz', 0x1E: 'ERSQRT', 0x1F: 'EATAN'},
    2: {0x0D: 'LQD', 0x0E: 'RSQRT', 0x0F: 'ILWR', 0x10: 'RINIT', 0x1C: 'ELENG', 0x1D: 'ESUM', 0x1E: 'ERCPR',
        0x1F: 'EEXP'},
    3: {0x0D: 'SQD', 0x0E: 'WAITQ', 0x0F: 'ISWR', 0x10: 'RXOR', 0x1C: 'ERLENG', 0x1E: 'WAITP'},
}
BRANCHES = {0x20: 'B', 0x21: 'BAL', 0x28: 'IBEQ', 0x29: 'IBNE', 0x2C: 'IBLTZ', 0x2D: 'IBGTZ', 0x2E: 'IBLEZ',
            0x2F: 'IBGEZ'}


def lower(code, pc):
    """Returns (text, branch target or None, kind): kind 'b' conditional/unconditional branch, 'j' jump register."""
    op = code >> 25
    it, is_, id_ = (code >> 16) & 0x1F, (code >> 11) & 0x1F, (code >> 6) & 0x1F
    ft, fs = it, is_
    d = dest(code)
    imm11 = sext(code & 0x7FF, 11)
    fsf, ftf = FIELD[(code >> 21) & 3], FIELD[(code >> 23) & 3]
    if op == 0x00:
        return 'LQ%s vf%02d%s, %d(vi%02d)' % (d, ft, d, imm11, is_), None, None
    if op == 0x01:
        return 'SQ%s vf%02d%s, %d(vi%02d)' % (d, fs, d, imm11, it), None, None
    if op == 0x04:
        return 'ILW%s vi%02d, %d(vi%02d)%s' % (d, it, imm11, is_, d), None, None
    if op == 0x05:
        return 'ISW%s vi%02d, %d(vi%02d)%s' % (d, it, imm11, is_, d), None, None
    if op in (0x08, 0x09):
        imm15 = ((code >> 10) & 0x7800) | (code & 0x7FF)
        return '%s vi%02d, vi%02d, 0x%x' % ('IADDIU' if op == 8 else 'ISUBIU', it, is_, imm15), None, None
    if 0x10 <= op <= 0x13:
        name = ['FCEQ vi01,', 'FCSET', 'FCAND vi01,', 'FCOR vi01,'][op - 0x10]
        return '%s 0x%06x' % (name, code & 0xFFFFFF), None, None
    if 0x14 <= op <= 0x17:
        imm12 = ((code >> 10) & 0x800) | (code & 0x7FF)
        name = ['FSEQ', 'FSSET', 'FSAND', 'FSOR'][op - 0x14]
        return ('%s vi%02d, 0x%03x' % (name, it, imm12)) if op != 0x15 else 'FSSET 0x%03x' % imm12, None, None
    if op in (0x18, 0x1A, 0x1B):
        return '%s vi%02d, vi%02d' % ({0x18: 'FMEQ', 0x1A: 'FMAND', 0x1B: 'FMOR'}[op], it, is_), None, None
    if op == 0x1C:
        return 'FCGET vi%02d' % it, None, None
    if op in BRANCHES:
        target = pc + 8 + imm11 * 8
        name = BRANCHES[op]
        if op == 0x20:
            text = 'B 0x%04x' % target
        elif op == 0x21:
            text = 'BAL vi%02d, 0x%04x' % (it, target)
        elif op in (0x28, 0x29):
            text = '%s vi%02d, vi%02d, 0x%04x' % (name, it, is_, target)
        else:
            text = '%s vi%02d, 0x%04x' % (name, is_, target)
        return text, target, 'b' if op not in (0x20, 0x21) else 'u'
    if op == 0x24:
        return 'JR vi%02d' % is_, None, 'j'
    if op == 0x25:
        return 'JALR vi%02d, vi%02d' % (it, is_), None, 'j'
    if op == 0x40:
        low = code & 0x3F
        if low in (0x30, 0x31, 0x34, 0x35):
            name = {0x30: 'IADD', 0x31: 'ISUB', 0x34: 'IAND', 0x35: 'IOR'}[low]
            return '%s vi%02d, vi%02d, vi%02d' % (name, id_, is_, it), None, None
        if low == 0x32:
            return 'IADDI vi%02d, vi%02d, %d' % (it, is_, sext(id_, 5)), None, None
        if low >= 0x3C:
            name = LOWER_T3[low & 3].get(id_)
            if name is None:
                return 'lower?? %08x' % code, None, None
            if name in ('MOVE', 'MR32'):
                return '%s%s vf%02d%s, vf%02d%s' % (name, d, ft, d, fs, d), None, None
            if name in ('LQI', 'LQD'):
                return '%s%s vf%02d%s, (%svi%02d%s)' % (name, d, ft, d, '--' if name == 'LQD' else '', is_,
                                                        '++' if name == 'LQI' else ''), None, None
            if name in ('SQI', 'SQD'):
                return '%s%s vf%02d%s, (%svi%02d%s)' % (name, d, fs, d, '--' if name == 'SQD' else '', it,
                                                        '++' if name == 'SQI' else ''), None, None
            if name in ('DIV', 'RSQRT'):
                return '%s Q, vf%02d.%s, vf%02d.%s' % (name, fs, fsf, ft, ftf), None, None
            if name == 'SQRT':
                return 'SQRT Q, vf%02d.%s' % (ft, ftf), None, None
            if name in ('WAITQ', 'WAITP'):
                return name, None, None
            if name == 'MTIR':
                return 'MTIR vi%02d, vf%02d.%s' % (it, fs, fsf), None, None
            if name == 'MFIR':
                return 'MFIR%s vf%02d%s, vi%02d' % (d, ft, d, is_), None, None
            if name in ('ILWR', 'ISWR'):
                return '%s%s vi%02d, (vi%02d)%s' % (name, d, it, is_, d), None, None
            if name in ('RNEXT', 'RGET', 'MFP'):
                return '%s%s vf%02d%s, %s' % (name, d, ft, d, 'P' if name == 'MFP' else 'R'), None, None
            if name in ('RINIT', 'RXOR'):
                return '%s R, vf%02d.%s' % (name, fs, fsf), None, None
            if name in ('XTOP', 'XITOP'):
                return '%s vi%02d' % (name, it), None, None
            if name == 'XGKICK':
                return 'XGKICK vi%02d' % is_, None, None
            if name in ('ESQRT', 'ERSQRT', 'ERCPR', 'ESIN', 'EATAN', 'EEXP'):
                return '%s P, vf%02d.%s' % (name, fs, fsf), None, None
            return '%s P, vf%02d' % (name, fs), None, None
    return 'lower?? %08x' % code, None, None


def decode(image, pc):
    lo, up = struct.unpack_from('<II', image, pc)
    flags = ''.join(f for bit, f in ((31, 'I'), (30, 'E'), (29, 'M'), (28, 'D'), (27, 'T')) if up & (1 << bit))
    if up & (1 << 31):
        low, target, kind = 'LOI %.9g (0x%08x)' % (struct.unpack('<f', struct.pack('<I', lo))[0], lo), None, None
    else:
        low, target, kind = lower(lo, pc)
    return upper(up), low, flags, target, kind, bool(up & (1 << 30))


def follow(image, entry):
    seen, work, targets = set(), [entry], set()
    while work:
        pc = work.pop()
        while 0 <= pc < len(image) and pc not in seen:
            seen.add(pc)
            _, _, _, target, kind, ebit = decode(image, pc)
            if target is not None:
                targets.add(target)
                work.append(target)
            if ebit:
                seen.add(pc + 8)  # the delay slot
                break
            if kind in ('u', 'j'):
                seen.add(pc + 8)  # the delay slot runs, the fall-through does not
                break
            pc += 8
    return sorted(seen), targets


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('image')
    ap.add_argument('start', nargs='?', default='0')
    ap.add_argument('end', nargs='?')
    ap.add_argument('--follow', help='entry address: print what is reachable from it')
    a = ap.parse_args()
    image = open(a.image, 'rb').read()
    if a.follow:
        pcs, targets = follow(image, int(a.follow, 0))
    else:
        start = int(a.start, 0)
        end = int(a.end, 0) if a.end else len(image)
        pcs, targets = list(range(start & ~7, min(end, len(image)), 8)), set()
    previous = None
    for pc in pcs:
        if previous is not None and pc != previous + 8:
            print('        ...')
        up, low, flags, _, _, _ = decode(image, pc)
        mark = '>' if pc in targets else ' '
        print('%s%04x  %-5s %-44s %s' % (mark, pc, flags, up, low))
        previous = pc
    return 0


if __name__ == '__main__':
    sys.exit(main())
