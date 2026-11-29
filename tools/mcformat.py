#!/usr/bin/env python3
"""Write a formatted, empty PS2 memory card image: 8 MB with ECC, the raw layout the runtime and PCSX2 use.

  python tools/mcformat.py build/bin/Release/memcards/Mcd001.ps2 [--force]

The runtime creates a new card unformatted (all 0xFF), like PCSX2, and the game's start-up check reports an
unformatted card as "No memory card (PS2)". This writes what a format leaves on a card: the superblock, the
indirect FAT and the FAT, and a root directory holding "." and "..". Every other page stays erased. The layout
follows mymc's ps2mc.py and PCSX2's FolderMemoryCard. An existing card is only replaced when it is blank, or with
--force (that deletes its saves).
"""
import argparse
import os
import struct
import sys
import time

PAGE = 512
SPARE = 16
PAGES_PER_CLUSTER = 2
PAGES_PER_BLOCK = 16
PAGES = 16384
CLUSTER = PAGE * PAGES_PER_CLUSTER
CLUSTERS = PAGES // PAGES_PER_CLUSTER  # 8192
BLOCKS = PAGES // PAGES_PER_BLOCK  # 1024
ENTRIES = CLUSTER // 4  # FAT entries per cluster

FIRST_IFC = 0x2000 // CLUSTER  # cluster 8: the indirect FAT
FAT_CLUSTERS = -(-(CLUSTERS - (FIRST_IFC + 2)) // ENTRIES)  # 32
IFC_CLUSTERS = -(-FAT_CLUSTERS // ENTRIES)  # 1
ALLOC_OFFSET = FIRST_IFC + IFC_CLUSTERS + FAT_CLUSTERS  # 41: cluster of allocatable cluster 0
BACKUP1, BACKUP2 = BLOCKS - 1, BLOCKS - 2
ALLOC_END = BACKUP2 * (PAGES_PER_BLOCK // PAGES_PER_CLUSTER) - ALLOC_OFFSET  # 8135

FAT_FREE = 0x7FFFFFFF
FAT_END = 0xFFFFFFFF
DF_RWX, DF_WRITE, DF_EXECUTE, DF_DIR, DF_0400, DF_HIDDEN, DF_EXISTS = 0x7, 0x2, 0x4, 0x20, 0x400, 0x2000, 0x8000


def _parity(value):
    return bin(value).count('1') & 1


PARITY = [_parity(b) for b in range(256)]
COLUMN = [sum(_parity(b & mask) << i for i, mask in enumerate((0x55, 0x33, 0x0F, 0x00, 0xAA, 0xCC, 0xF0)))
          for b in range(256)]


def ecc(chunk):
    """The card's Hamming code of 128 bytes: column parity, then the two line parities."""
    column, line0, line1 = 0x77, 0x7F, 0x7F
    for i, b in enumerate(chunk):
        column ^= COLUMN[b]
        if PARITY[b]:
            line0 ^= ~i & 0x7F
            line1 ^= i
    return bytes((column & 0x77, line0, line1))


def written(data):
    """A programmed page: the data, 12 bytes of ECC and 4 zero bytes, as MCMAN writes them."""
    assert len(data) == PAGE
    return data + b''.join(ecc(data[i:i + 128]) for i in range(0, PAGE, 128)) + bytes(SPARE - 12)


def superblock():
    head = struct.pack('<28s12sHHHHIIIIII8x', b'Sony PS2 Memory Card Format ', b'1.2.0.0', PAGE, PAGES_PER_CLUSTER,
                       PAGES_PER_BLOCK, 0xFF00, CLUSTERS, ALLOC_OFFSET, ALLOC_END, 0, BACKUP1, BACKUP2)
    ifc = struct.pack('<32I', *([FIRST_IFC + i for i in range(IFC_CLUSTERS)] + [0] * (32 - IFC_CLUSTERS)))
    bad = struct.pack('<32i', *([-1] * 32))
    data = head + ifc + bad + struct.pack('<BB2x', 2, 0x52)  # PS2 card; flags as the card reports them
    return data + b'\xff' * (PAGE - len(data))


def dirent(mode, length, name, now):
    tod = struct.pack('<xBBBBBH', now.tm_sec, now.tm_min, now.tm_hour, now.tm_mday, now.tm_mon, now.tm_year)
    entry = struct.pack('<HHI8sII8sI28x32s', mode, 0, length, tod, 0, 0, tod, 0, name)
    return entry + bytes(PAGE - len(entry))


def image():
    pages = {0: superblock()}
    fat_first = FIRST_IFC + IFC_CLUSTERS
    words = [fat_first + i for i in range(FAT_CLUSTERS)]
    ifc = struct.pack('<%dI' % ENTRIES, *(words + [FAT_END] * (ENTRIES - len(words))))
    fat = [FAT_END] + [FAT_FREE] * (ALLOC_END - 1) + [FAT_END] * (FAT_CLUSTERS * ENTRIES - ALLOC_END)
    clusters = {FIRST_IFC: ifc}
    for i in range(FAT_CLUSTERS):
        clusters[fat_first + i] = struct.pack('<%dI' % ENTRIES, *fat[i * ENTRIES:(i + 1) * ENTRIES])
    now = time.localtime()
    clusters[ALLOC_OFFSET] = (dirent(DF_RWX | DF_DIR | DF_0400 | DF_EXISTS, 2, b'.', now) +
                              dirent(DF_WRITE | DF_EXECUTE | DF_DIR | DF_0400 | DF_HIDDEN | DF_EXISTS, 0, b'..', now))
    for cluster, data in clusters.items():
        for p in range(PAGES_PER_CLUSTER):
            pages[cluster * PAGES_PER_CLUSTER + p] = data[p * PAGE:(p + 1) * PAGE]
    erased = b'\xff' * (PAGE + SPARE)
    return b''.join(written(pages[p]) if p in pages else erased for p in range(PAGES))


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('card', help='card image to write, e.g. build/bin/Release/memcards/Mcd001.ps2')
    ap.add_argument('--force', action='store_true', help='replace a card that holds data')
    a = ap.parse_args()
    if os.path.exists(a.card) and not a.force:
        with open(a.card, 'rb') as f:
            if f.read().strip(b'\xff'):
                sys.exit('error: %s is not blank; --force replaces it and its saves' % a.card)
    os.makedirs(os.path.dirname(os.path.abspath(a.card)), exist_ok=True)
    temporary = a.card + '.tmp'
    with open(temporary, 'wb') as f:
        f.write(image())
    os.replace(temporary, a.card)
    print('%s: formatted, %d KB free' % (a.card, (ALLOC_END - 1) * CLUSTER // 1024))
    return 0


if __name__ == '__main__':
    sys.exit(main())
