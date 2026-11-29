#!/usr/bin/env python3
"""Find the VU microprograms in the game's executables: the VIF MPG uploads (finding 006).

  python tools/vu_programs.py <out-dir> <elf> [<elf> ...] [--check <capture-dir>]

A program reaches VU code memory through VIF `MPG` codes (CMD 0x4A: NUM pairs of 64-bit instructions to the address
IMMEDIATE * 8), each at most 256 pairs, so a large program is several MPGs in a row. Every MPG code in the loadable
segments whose data starts 8-aligned and fits VU1's 16 KB is taken; MPGs that follow each other in the file (the next
code within 64 bytes after the previous data) form one upload. Each upload becomes a 16 KB image, its code at its
address and zeros around it (`<out-dir>/vu1_<hash>.bin`, the capture format of vu1_recomp), which vu1_recomp compiles
like a captured image; the runtime then runs the game's images as compositions of them (variants).

--check compares the uploads with images captured in the game: for each image, the share of its executed pairs (the
`entries.txt` of the capture and every pair the uploads cover there) that some upload holds at the same address.
"""
import argparse
import hashlib
import os
import struct
import sys

VU1_CODE = 0x4000
MPG = 0x4A


def fnv1a64(data):
    h = 0xCBF29CE484222325
    for b in data:
        h = ((h ^ b) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def loadable(path):
    """(address, bytes) of each loadable segment of an ELF with data."""
    d = open(path, 'rb').read()
    phoff = struct.unpack_from('<I', d, 28)[0]
    phentsize, phnum = struct.unpack_from('<HH', d, 42)
    out = []
    for i in range(phnum):
        p = struct.unpack_from('<8I', d, phoff + i * phentsize)
        if p[0] == 1 and p[4]:
            out.append((p[2], d[p[1]:p[1] + p[4]]))
    return out


def find_mpgs(base, data):
    """[(file address of the MPG code, VU address, pairs, code bytes)]"""
    found = []
    for i in range(0, len(data) - 8, 4):
        w = struct.unpack_from('<I', data, i)[0]
        if (w >> 24) & 0x7F != MPG or (i + 4) % 8:
            continue
        num = ((w >> 16) & 0xFF) or 256
        addr = (w & 0xFFFF) * 8
        end = i + 4 + num * 8
        if addr + num * 8 > VU1_CODE or end > len(data):
            continue
        found.append((base + i, addr, num, data[i + 4:end]))
    return found


def uploads(mpgs):
    """MPGs that follow each other in the file and continue each other's VU addresses, grouped:
    [[(address, code), ...], ...]"""
    groups = []
    last_end = None
    next_addr = None
    for at, addr, num, code in mpgs:
        if last_end is not None and at - last_end <= 64 and groups and addr == next_addr:
            groups[-1].append((addr, code))
        else:
            groups.append([(addr, code)])
        last_end = at + 4 + num * 8
        next_addr = addr + num * 8
    return groups


def code_ranges(path):
    """Address ranges of the executable sections named .text (instructions, not VIF data: MIPS COP2 instructions
    look like MPG codes)."""
    d = open(path, 'rb').read()
    shoff = struct.unpack_from('<I', d, 32)[0]
    shentsize, shnum, shstrndx = struct.unpack_from('<HHH', d, 46)
    if not shoff:
        return []
    hdrs = [struct.unpack_from('<10I', d, shoff + i * shentsize) for i in range(shnum)]
    strtab = hdrs[shstrndx]
    out = []
    for h in hdrs:
        name = d[strtab[4] + h[0]:].split(b'\0')[0]
        if name == b'.text' and h[2] & 4:
            out.append((h[3], h[3] + h[5]))
    return out


def image_of(group):
    image = bytearray(VU1_CODE)
    for addr, code in group:
        image[addr:addr + len(code)] = code
    return bytes(image)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('out')
    ap.add_argument('elfs', nargs='+')
    ap.add_argument('--check', help='a capture directory (vu1_<hash>.bin, entries.txt) to compare with')
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    groups = []
    for elf in a.elfs:
        code = code_ranges(elf)
        for base, data in loadable(elf):
            found = [m for m in find_mpgs(base, data) if not any(lo <= m[0] < hi for lo, hi in code)]
            groups += uploads(found)
            print('%s: %d MPG codes outside .text at 0x%X' % (os.path.basename(elf), len(found), base))
    written = {}
    for group in groups:
        image = image_of(group)
        h = fnv1a64(image)
        if h not in written:
            written[h] = group
            with open(os.path.join(a.out, 'vu1_%016x.bin' % h), 'wb') as out:
                out.write(image)
    print('%d uploads, %d distinct images in %s' % (len(groups), len(written), a.out))

    if a.check:
        # Every pair an upload writes, by address: the code that may be there.
        holders = {}
        for group in written.values():
            for addr, code in group:
                for k in range(0, len(code), 8):
                    holders.setdefault(addr + k, set()).add(code[k:k + 8])
        total_held = total_pairs = 0
        for name in sorted(os.listdir(a.check)):
            if not (name.startswith('vu1_') and name.endswith('.bin')):
                continue
            image = open(os.path.join(a.check, name), 'rb').read()
            if len(image) != VU1_CODE:
                continue
            pairs = [p for p in range(0, VU1_CODE, 8) if image[p:p + 8] != bytes(8)]
            held = [p for p in pairs if image[p:p + 8] in holders.get(p, ())]
            total_held += len(held)
            total_pairs += len(pairs)
            # The pairs no upload holds, as ranges.
            missing, start, prev = [], None, None
            for p in pairs:
                if p in held:
                    continue
                if start is None or p != prev + 8:
                    if start is not None:
                        missing.append((start, prev))
                    start = p
                prev = p
            if start is not None:
                missing.append((start, prev))
            print('%s: %d of %d non-zero pairs held; not held: %s' % (
                name[4:20], len(held), len(pairs), ' '.join('%04x-%04x' % r for r in missing[:6]) +
                (' ...' if len(missing) > 6 else '')))
        print('all: %d of %d non-zero pairs held (%.1f%%)' % (total_held, total_pairs,
                                                               100.0 * total_held / max(total_pairs, 1)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
