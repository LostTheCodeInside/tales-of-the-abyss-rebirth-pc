#!/usr/bin/env python3
# Writes the macOS icon (.icns) of Tales of the Abyss.app from the same mark as resources/toa.ico (tools/make_toa_ico.py):
# the tile at the size of the macOS icon grid (824 of 1024) on a transparent canvas with a soft shadow. An original mark,
# no game art. The .icns is written here, not by iconutil (it adds sRGB + eXIf chunks to every PNG entry): each entry is
# a PNG with IHDR/IDAT/IEND only (checked before writing).
# Usage: python3 -I make_toa_icns.py <out.icns> [<preview.png>]
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import make_toa_ico as mark  # noqa: E402

from PIL import Image, ImageFilter  # noqa: E402

# icns PNG entry types (macOS 10.7+): pixel size of each
ICNS_TYPES = [(b'icp4', 16), (b'ic11', 32), (b'icp5', 32), (b'ic12', 64), (b'ic07', 128), (b'ic13', 256),
              (b'ic08', 256), (b'ic14', 512), (b'ic09', 512), (b'ic10', 1024)]
TILE = 944.0  # the tile's width in make_toa_ico's 1024 grid (margin 40 each side)


def render(px):
    body = round(px * 824 / 1024)
    tile = mark.render(max(1, round(body * 1024 / TILE)))  # the whole 1024 grid scaled so the tile is `body` wide
    canvas = Image.new('RGBA', (px, px), (0, 0, 0, 0))
    x = (px - tile.width) // 2
    y = (px - tile.height) // 2
    if px >= 64:  # soft shadow under the tile (macOS grid: offset down, blurred)
        shadow = Image.new('RGBA', (px, px), (0, 0, 0, 0))
        alpha = tile.getchannel('A').point(lambda v: v * 70 // 255)
        shadow.paste((0, 0, 0, 255), (x, y + round(px * 0.01)), alpha)
        shadow = shadow.filter(ImageFilter.GaussianBlur(px * 0.012))
        canvas.alpha_composite(shadow)
    canvas.alpha_composite(tile, (x, y))
    return canvas


def icns_bytes(entries):
    body = b''.join(kind + struct.pack('>I', 8 + len(data)) + data for kind, data in entries)
    return b'icns' + struct.pack('>I', 8 + len(body)) + body


def main():
    if len(sys.argv) not in (2, 3):
        raise SystemExit('usage: make_toa_icns.py <out.icns> [<preview.png>]')
    cache, entries = {}, []
    for kind, px in ICNS_TYPES:
        if px not in cache:
            cache[px] = mark.png_bytes(render(px))
        entries.append((kind, cache[px]))
    mark.write_atomic(sys.argv[1], icns_bytes(entries))
    if len(sys.argv) == 3:
        preview = Image.new('RGBA', (1024, 1024), (243, 243, 243, 255))
        preview.alpha_composite(render(1024))
        mark.write_atomic(sys.argv[2], mark.png_bytes(preview.convert('RGB')))


if __name__ == '__main__':
    main()
