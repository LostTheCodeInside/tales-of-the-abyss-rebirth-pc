#!/usr/bin/env python3
"""The game's VU1 microprograms as code images for vu1_recomp, from the files tools/disc.py extract writes.

  python tools/vu1_scan.py <disc dir> <out dir> [<capture dir>]

The game sends each VU1 program as one DMA packet from its executable: a DMA tag (cnt, ret or end) followed by a
VIF stream of MPG uploads and a few control codes. Every such packet found in the files becomes one 16 KB image: the
code its MPG codes write, zero elsewhere. On the console the rest of VU1 code memory still holds what an earlier
program left there; the runtime runs an image that differs from the compiled ones only there as a variant of the
closest compiled image (ps2_vu1_core.cpp, matchVu1Variant), and a program never runs that leftover code.
<capture dir>: also take the images recorded with PS2X_VU1_CAPTURE (docs/BUILDING.md), when that folder exists.

<out dir> then holds exactly this set as vu1_<FNV-1a 64 of the image>.bin, the names vu1_recomp and the capture
use: other vu1_*.bin files there are removed. Exit code 0 = OK.
"""
import os
import re
import struct
import sys

CODE_SIZE = 16 * 1024
PAIRS = CODE_SIZE // 8
MAIN_ELF = 'SLUS_213.86'
# DMA tag IDs whose data follows the tag: cnt, ret, end.
DATA_TAG_IDS = (1, 6, 7)
# VIF codes an upload packet may hold besides MPG (0x4A), with the words that follow each code.
VIF_EXTRA_WORDS = {0x00: 0, 0x01: 0, 0x02: 0, 0x03: 0, 0x04: 0, 0x05: 0, 0x06: 0, 0x07: 0, 0x10: 0, 0x11: 0,
                   0x13: 0, 0x14: 0, 0x15: 0, 0x17: 0, 0x20: 1, 0x30: 4, 0x31: 4}
VIF_MPG = 0x4A
IMAGE_NAME = re.compile(r'^vu1_[0-9a-f]{16}\.bin$')


class ScanError(Exception):
    pass


def fnv1a64(data):
    h = 0xCBF29CE484222325
    for byte in data:
        h = ((h ^ byte) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def parse_upload(data, start, end):
    """The MPG writes [(pair address, code)] of the VIF stream data[start:end], or None when it is not an upload
    packet: an unknown code, a code with the interrupt bit, a write past code memory or a stream that does not end
    exactly at end."""
    writes = []
    i = start
    while i < end:
        code = struct.unpack_from('<I', data, i)[0]
        if code & 0x80000000:
            return None
        cmd = (code >> 24) & 0x7F
        if cmd == VIF_MPG:
            pairs = (code >> 16) & 0xFF or 256
            addr = code & 0xFFFF
            if addr + pairs > PAIRS or i + 4 + pairs * 8 > end:
                return None
            writes.append((addr, data[i + 4:i + 4 + pairs * 8]))
            i += 4 + pairs * 8
        elif cmd in VIF_EXTRA_WORDS:
            i += 4 + VIF_EXTRA_WORDS[cmd] * 4
        else:
            return None
    return writes if i == end and writes else None


def scan_file(data):
    """[(file offset, writes)] of every upload packet in data (DMA tags are 16-byte aligned)."""
    found = []
    off = 0
    while off + 16 <= len(data):
        tag = struct.unpack_from('<Q', data, off)[0]
        qwc = tag & 0xFFFF
        end = off + 16 + qwc * 16
        if qwc and (tag >> 16) & 0x3FF == 0 and (tag >> 28) & 7 in DATA_TAG_IDS and end <= len(data):
            # The VIF stream: the tag's upper 64 bits, then the qwc quadwords after the tag.
            writes = parse_upload(data, off + 8, end)
            if writes:
                found.append((off, writes))
                off = end
                continue
        off += 16
    return found


def image_of(writes):
    image = bytearray(CODE_SIZE)
    for addr, code in writes:
        image[addr * 8:addr * 8 + len(code)] = code
    return bytes(image)


def write_atomic(path, data):
    tmp = path + '.tmp'
    with open(tmp, 'wb') as out:
        out.write(data)
    os.replace(tmp, path)


def main(argv):
    if len(argv) not in (3, 4):
        print(__doc__.strip().split('\n\n')[1], file=sys.stderr)
        return 2
    disc_dir, out_dir = argv[1], argv[2]
    capture_dir = argv[3] if len(argv) == 4 else None
    try:
        if not os.path.isfile(os.path.join(disc_dir, MAIN_ELF)):
            raise ScanError('%s has no %s: extract your disc first (python tools/disc.py extract <image.iso> %s)'
                            % (disc_dir, MAIN_ELF, disc_dir))
        images = {}
        packets = 0
        for name in sorted(os.listdir(disc_dir)):
            path = os.path.join(disc_dir, name)
            if not os.path.isfile(path):
                continue
            with open(path, 'rb') as f:
                data = f.read()
            found = scan_file(data)
            packets += len(found)
            for _, writes in found:
                image = image_of(writes)
                images[fnv1a64(image)] = image
        if not images:
            raise ScanError('no VU1 upload packet in the files of %s: not the files of SLUS-21386?' % disc_dir)
        scanned = len(images)
        captured = 0
        if capture_dir is not None and os.path.isdir(capture_dir):
            for name in sorted(os.listdir(capture_dir)):
                if not IMAGE_NAME.match(name):
                    continue
                with open(os.path.join(capture_dir, name), 'rb') as f:
                    image = f.read()
                if len(image) != CODE_SIZE:
                    raise ScanError('%s: %d bytes, a captured image has %d'
                                    % (os.path.join(capture_dir, name), len(image), CODE_SIZE))
                h = fnv1a64(image)
                if h not in images:
                    captured += 1
                images[h] = image
        os.makedirs(out_dir, exist_ok=True)
        keep = {'vu1_%016x.bin' % h for h in images}
        for name in sorted(os.listdir(out_dir)):
            if IMAGE_NAME.match(name) and name not in keep:
                os.remove(os.path.join(out_dir, name))
        for h in sorted(images):
            path = os.path.join(out_dir, 'vu1_%016x.bin' % h)
            if not os.path.isfile(path) or os.path.getsize(path) != CODE_SIZE:
                write_atomic(path, images[h])
            else:
                with open(path, 'rb') as f:
                    if f.read() != images[h]:
                        write_atomic(path, images[h])
    except (ScanError, OSError) as ex:
        print('error: %s' % ex, file=sys.stderr)
        return 1
    print('%d upload packets, %d programs; %d more images from the capture; %d images in %s'
          % (packets, scanned, captured, len(images), out_dir))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
