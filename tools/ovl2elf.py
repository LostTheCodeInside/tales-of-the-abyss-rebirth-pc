#!/usr/bin/env python3
"""Wrap a Metrowerks code overlay (MWo3) as an ELF executable for the recompiler.

  python tools/ovl2elf.py <OV_PDVD_*.OVL> <out.elf>

The game loads the whole overlay file, its 0x40-byte header included, at the address in the header (0x0064B880)
and clears the bss after it (finding 001). The ELF has one loadable segment with the same bytes at the same
address, and sections for the header, text, data and bss.
"""
import os
import struct
import sys

MAGIC = b'MWo3'
HEADER = 0x40
E_FLAGS = 0x20924000  # as in SLUS_213.86
SHT_PROGBITS, SHT_NOBITS, SHT_STRTAB = 1, 8, 3
SHF_WRITE, SHF_ALLOC, SHF_EXECINSTR = 1, 2, 4
SEG_OFF = 0x80  # file offset of the segment; the load address is a multiple of 0x80 too


def main():
    if len(sys.argv) != 3:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    src, dst = sys.argv[1], sys.argv[2]
    ovl = open(src, 'rb').read()
    if len(ovl) < HEADER or ovl[:4] != MAGIC:
        print('error: %s is not an MWo3 overlay' % src, file=sys.stderr)
        return 1
    oid, load, text, data, bss = struct.unpack_from('<5I', ovl, 4)
    name = ovl[0x20:0x40].split(b'\0')[0].decode('ascii', 'replace')
    if HEADER + text + data != len(ovl) or load % SEG_OFF:
        print('error: %s: header sizes do not match the file (0x40 + text 0x%X + data 0x%X != 0x%X)'
              % (src, text, data, len(ovl)), file=sys.stderr)
        return 1

    # Static initializers: Metrowerks puts the overlay's __sinit functions at the end of its data, just before the table
    # of their addresses (header words 6 and 7: the range the game's constructor loop at 0x003C2470 walks after
    # loading the overlay). That code gets an executable section of its own; as data the recompiler would skip it
    # (the BTL overlay's 288 initializers stopped the game when the first battle loaded).
    ctors_lo, ctors_hi = struct.unpack_from('<2I', ovl, 0x18)
    text_addr = load + HEADER
    data_addr = text_addr + text
    init_lo = init_hi = None
    if load <= ctors_lo <= ctors_hi <= data_addr + data and ctors_hi > ctors_lo:
        targets = [struct.unpack_from('<I', ovl, a - load)[0] for a in range(ctors_lo, ctors_hi, 4)]
        in_data = [t for t in targets if data_addr <= t < data_addr + data]
        if in_data:
            init_lo, init_hi = min(in_data), ctors_lo
            if init_lo % 4 or any(not init_lo <= t < init_hi for t in in_data):
                print('error: %s: static initializers %08X-%08X do not end at their table %08X'
                      % (src, init_lo, max(in_data), ctors_lo), file=sys.stderr)
                return 1

    names = b'\0'
    off = {}
    for n in ('.shstrtab', '.text', '.data', '.bss', '.mwo3'):
        off[n] = len(names)
        names += n.encode() + b'\0'

    out = bytearray(SEG_OFF)
    out += ovl
    strtab_off = len(out)
    out += names
    while len(out) % 4:
        out += b'\0'
    shoff = len(out)
    bss_addr = data_addr + data

    def progbits(name, flags, lo, hi, align):
        return (off[name], SHT_PROGBITS, SHF_ALLOC | flags, lo, SEG_OFF + lo - load, hi - lo, 0, 0, align, 0)

    sh = [
        (0, 0, 0, 0, 0, 0, 0, 0, 0, 0),
        (off['.mwo3'], SHT_PROGBITS, SHF_ALLOC, load, SEG_OFF, HEADER, 0, 0, 4, 0),
        progbits('.text', SHF_EXECINSTR, text_addr, data_addr, 8),
    ]
    if init_lo is None:
        sh.append(progbits('.data', SHF_WRITE, data_addr, bss_addr, 8))
    else:  # the data, the initializers (a second .text), the rest of the data with their table
        sh += [progbits('.data', SHF_WRITE, data_addr, init_lo, 8), progbits('.text', SHF_EXECINSTR, init_lo, init_hi, 4),
               progbits('.data', SHF_WRITE, init_hi, bss_addr, 4)]
    sh += [
        (off['.bss'], SHT_NOBITS, SHF_ALLOC | SHF_WRITE, bss_addr, SEG_OFF + len(ovl), bss, 0, 0, 16, 0),
        (off['.shstrtab'], SHT_STRTAB, 0, 0, strtab_off, len(names), 0, 0, 1, 0),
    ]
    for s in sh:
        out += struct.pack('<10I', *s)

    # ELF header: 32-bit little-endian MIPS executable, one program header at 52
    ident = b'\x7fELF' + bytes([1, 1, 1, 0]) + bytes(8)
    struct.pack_into('<16sHHIIIIIHHHHHH', out, 0, ident, 2, 8, 1, text_addr, 52, shoff, E_FLAGS,
                     52, 32, 1, 40, len(sh), len(sh) - 1)
    struct.pack_into('<8I', out, 52, 1, SEG_OFF, load, load, len(ovl), len(ovl) + bss, 7, SEG_OFF)

    tmp = dst + '.tmp'
    with open(tmp, 'wb') as o:
        o.write(out)
    os.replace(tmp, dst)
    print('%s: id %d, %s, text %08X-%08X, data to %08X, bss to %08X%s -> %s'
          % (os.path.basename(src), oid, name, text_addr, data_addr, bss_addr, bss_addr + bss,
             '' if init_lo is None else ', static initializers %08X-%08X' % (init_lo, init_hi), dst))
    return 0


if __name__ == '__main__':
    sys.exit(main())
