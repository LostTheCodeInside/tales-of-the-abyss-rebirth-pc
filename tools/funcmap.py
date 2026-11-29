#!/usr/bin/env python3
"""Function map for the recompiler (its general.ghidra_output CSV: Name,Start,End,Size).

  python tools/funcmap.py <prepared.elf> <out.csv> [<other.elf> ...] [--rejected <report.tsv>]

The recompiler finds functions from calls, but one that is only reached through a pointer (a C++ virtual method,
a callback) gets merged into the function before it and has no entry in the dispatch table, so a call through the
pointer stops the game. This map lists, from the ELF's sections:
  - the entry point and every jal target in .text;
  - every word in the data sections, and every lui/addiu or lui/ori pair in .text, whose value is in .text and
    looks like a function start: the first instruction after the previous function's jr/j and its delay slot
    (and any zero padding), or a stack frame set-up (addiu sp, sp, -N);
  - every stack frame set-up right after the previous function's jr/j, delay slot and padding, pointed at or not.
Never a delay slot: a split there would cut the slot off its branch.
--rejected writes the pointer and call targets that were not taken as starts, with where they came from and the words
before them: the place to look when the game stops at a missing target (the map itself does not change).
The other ELFs are searched for pointers and calls into this one too (the overlays' data and code point at and
call the main executable's functions, and back). Each function runs up to the next start. Works for the main executable
(tools/prep_elf.py) and the overlays (tools/ovl2elf.py).
"""
import collections
import os
import struct
import sys

SHF_EXECINSTR = 4


def sections(data):
    shoff = struct.unpack_from('<I', data, 32)[0]
    shentsize, shnum, shstrndx = struct.unpack_from('<HHH', data, 46)
    hdrs = [struct.unpack_from('<10I', data, shoff + i * shentsize) for i in range(shnum)]
    strtab = hdrs[shstrndx]
    out = []
    for h in hdrs:
        name = data[strtab[4] + h[0]:].split(b'\0')[0].decode()
        if h[1] == 1 and h[3]:  # PROGBITS with an address
            out.append((name, h[3], h[3] + h[5], h[4], bool(h[2] & SHF_EXECINSTR) and name == '.text'))
    return out


def main():
    argv = sys.argv[1:]
    report = None
    if '--rejected' in argv[:-1]:
        at = argv.index('--rejected')
        report = argv[at + 1]
        del argv[at:at + 2]
    if len(argv) < 2:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    data = open(argv[0], 'rb').read()
    if data[:4] != b'\x7fELF':
        print('error: %s is not an ELF file' % argv[0], file=sys.stderr)
        return 1
    secs = sections(data)
    text = [(lo, hi, off) for name, lo, hi, off, code in secs if code]
    other = [(lo, hi, off) for name, lo, hi, off, code in secs if not code and name != '.vutext']

    def in_text(v):
        return any(lo <= v < hi for lo, hi, _ in text)

    def word(a):
        for lo, hi, off in text + other:
            if lo <= a < hi:
                return struct.unpack_from('<I', data, off + a - lo)[0]
        return None

    def is_jump(w):  # jr / jalr-less returns and plain jumps that end a function
        return (w >> 26 == 0 and (w & 0x3F) == 0x08) or w >> 26 == 0x02

    def has_delay_slot(w):  # every jump and branch, including the likely and coprocessor ones
        op = w >> 26
        if op == 0:
            return (w & 0x3F) in (0x08, 0x09)  # jr, jalr
        if op == 1:
            return (w >> 16) & 0x1F in (0x00, 0x01, 0x02, 0x03, 0x10, 0x11, 0x12, 0x13)  # bltz ... bgezall
        if op in (0x10, 0x11, 0x12):
            return (w >> 21) & 0x1F == 0x08  # bc0x, bc1x, bc2x
        return op in (0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x14, 0x15, 0x16, 0x17)

    def is_prologue(w):  # addiu sp, sp, -N
        return w >> 16 == 0x27BD and bool(w & 0x8000)

    rejected = collections.defaultdict(set)  # --rejected: candidate -> where it came from

    def looks_like_start(v, source=None):
        start = is_start(v)
        if not start and source and not v & 3 and in_text(v) and word(v):
            rejected[v].add(source)
        return start

    def is_start(v):
        if v & 3 or not in_text(v) or not word(v):
            return False
        if any(v == lo for lo, _, _ in text):
            return True
        # Never in a delay slot: a split there cuts the slot (often the stack pointer restore) off its branch.
        if has_delay_slot(word(v - 4) or 0):
            return False
        if is_prologue(word(v)):
            return True
        return after_jump(v)

    def after_jump(v):  # v follows the previous function's last jump, its delay slot and any padding
        # Only zeros between the start of v's code section and v: v is the section's first function. An overlay's
        # text starts with 0x40 bytes of zeros, more padding than the walk below skips, and SKIT's first function
        # (0x0064B900, called through a pointer the main executable builds for every overlay) is a leaf: no
        # stack frame set-up either.
        a = v - 4
        while in_text(a) and word(a) == 0:
            a -= 4
        if a < v - 4 and not in_text(a):
            return True
        a = v - 4
        skipped = 0
        for _ in range(9):  # skip zero padding (and a nop delay slot) back to the previous function's end
            prev = word(a)
            if prev is None:
                return False
            if prev != 0:
                break
            a -= 4
            skipped += 1
        # a is the last non-zero word: the previous function's last jump when its delay slot is a nop (skipped
        # with the padding), else that delay slot, with the jump before it.
        if is_jump(prev):
            return skipped > 0
        j = word(a - 4)
        return j is not None and is_jump(j)

    def in_data(v):
        return any(lo <= v < hi for lo, hi, _ in other)

    # A switch: the base of a table of code addresses built by lui/addiu (or folded into the lw that reads it),
    # loaded and jumped to through a register; the count comes from the bounds check (sltiu) when there is one. Its
    # entries are case labels inside one function, never function starts (the first case often follows the jr).
    def jump_table(window, jr_address):
        values = {}
        bases = []
        count = None
        for iw in window:
            iop, rs, rt = iw >> 26, (iw >> 21) & 31, (iw >> 16) & 31
            simm = ((iw & 0xFFFF) ^ 0x8000) - 0x8000
            if iop == 0x0F:
                values[rt] = (iw & 0xFFFF) << 16
            elif iop == 0x09 and rs in values:
                values[rt] = (values[rs] + simm) & 0xFFFFFFFF
                bases.append(values[rt])
            elif iop == 0x0B:
                count = iw & 0xFFFF
            elif iop == 0x23 and rs in values:
                bases.append((values[rs] + simm) & 0xFFFFFFFF)
        for base in bases:
            if not in_data(base) or base & 3:
                continue
            entries = 0
            limit = count if count and count <= 1024 else 256
            while entries < limit:
                target = word(base + 4 * entries)
                if target is None or not in_text(target) or abs(target - jr_address) > 0x40000:
                    break
                entries += 1
            if entries:
                return base, base + 4 * entries
        return None

    jump_tables = []
    starts = {struct.unpack_from('<I', data, 24)[0]}
    for lo, hi, off in text:
        regs = {}
        window = collections.deque(maxlen=16)
        for a in range(lo, hi, 4):
            w = struct.unpack_from('<I', data, off + a - lo)[0]
            op = w >> 26
            window.append(w)
            if op == 0 and (w & 0x3F) == 0x08 and (w >> 21) & 31 != 31:  # jr through a register: a switch?
                table = jump_table(window, a)
                if table:
                    jump_tables.append(table)
            # A stack frame set-up right after the previous function's end starts a function even when no pointer
            # to it is found (vtables built at run time, lui/addiu pairs far apart): merged into the function
            # before it, a call through such a pointer would silently run that function from its start.
            if is_prologue(w) and after_jump(a):
                starts.add(a)
            if op == 0x03:
                t = (a & 0xF0000000) | ((w & 0x3FFFFFF) << 2)
                if in_text(t):
                    starts.add(t)
            elif op == 0x0F:
                regs[(w >> 16) & 31] = ((w & 0xFFFF) << 16, a)
            elif op in (0x09, 0x0D) and (w >> 21) & 31 in regs:
                hi16, at = regs[(w >> 21) & 31]
                if a - at <= 32:
                    v = (hi16 + ((((w & 0xFFFF) ^ 0x8000) - 0x8000) if op == 0x09 else (w & 0xFFFF))) & 0xFFFFFFFF
                    if looks_like_start(v, 'pair'):
                        starts.add(v)
    data_blobs = [(data, other)]
    for path in argv[2:]:
        extra = open(path, 'rb').read()
        extra_sections = sections(extra)
        data_blobs.append((extra, [(lo, hi, off) for name, lo, hi, off, code in extra_sections
                                   if not code and name != '.vutext']))
        # The other module's code calls into this one (an overlay calls the main executable's functions) and takes
        # the address of its functions: jal targets and lui/addiu pairs, as in this module's own code.
        for name, lo, hi, off, code in extra_sections:
            if not code:
                continue
            extra_regs = {}
            for a in range(lo, hi, 4):
                w = struct.unpack_from('<I', extra, off + a - lo)[0]
                op = w >> 26
                if op in (0x02, 0x03):  # j (a tail call) and jal
                    # Checked like a pointer: the main executable's calls into the overlay range may be meant for
                    # another overlay.
                    t = (a & 0xF0000000) | ((w & 0x3FFFFFF) << 2)
                    if looks_like_start(t, 'call from ' + os.path.basename(path)):
                        starts.add(t)
                elif op == 0x0F:
                    extra_regs[(w >> 16) & 31] = ((w & 0xFFFF) << 16, a)
                elif op in (0x09, 0x0D) and (w >> 21) & 31 in extra_regs:
                    hi16, at = extra_regs[(w >> 21) & 31]
                    if a - at <= 32:
                        v = (hi16 + ((((w & 0xFFFF) ^ 0x8000) - 0x8000) if op == 0x09 else (w & 0xFFFF))) & 0xFFFFFFFF
                        if looks_like_start(v, 'pair in ' + os.path.basename(path)):
                            starts.add(v)
    tables = sorted(jump_tables)
    for (blob, secs_), name in zip(data_blobs, [None] + [os.path.basename(p) for p in argv[2:]]):
        own = blob is data
        for lo, hi, off in secs_:
            for a in range(lo, hi - 3, 4):
                if own and any(start <= a < end for start, end in tables):
                    continue
                v = struct.unpack_from('<I', blob, off + a - lo)[0]
                if looks_like_start(v, 'data' if own else 'data in ' + name):
                    starts.add(v)

    ends = sorted(hi for _, hi, _ in text)
    order = sorted(s for s in starts if in_text(s))
    tmp = argv[1] + '.tmp'
    with open(tmp, 'w', newline='\n') as o:
        o.write('Name,Start,End,Size\n')
        for i, s in enumerate(order):
            sec_end = next(e for e in ends if e > s)
            e = min(order[i + 1], sec_end) if i + 1 < len(order) else sec_end
            o.write('sub_%08X,0x%08X,0x%08X,%d\n' % (s, s, e, e - s))
    os.replace(tmp, argv[1])
    print('%s: %d functions' % (argv[1], len(order)))
    if report:
        with open(report, 'w', newline='\n') as o:
            o.write('address\tfrom\twhy\tzero words before\twords before | word\n')
            for v in sorted(set(rejected) - starts):
                zeros, a = 0, v - 4
                while in_text(a) and word(a) == 0:
                    zeros, a = zeros + 1, a - 4
                before = [word(a - 4) or 0, word(a) or 0] if in_text(a) else []
                why = ('delay slot' if has_delay_slot(word(v - 4) or 0) else
                       'padding' if zeros > 9 else 'no jump before, no stack frame set-up')
                o.write('%08X\t%s\t%s\t%d\t%s | %08X\n' % (v, ', '.join(sorted(rejected[v])), why, zeros,
                                                            ' '.join('%08X' % w for w in before), word(v)))
        print('%s: %d rejected candidates' % (report, len(set(rejected) - starts)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
