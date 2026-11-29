#!/usr/bin/env python3
# Draws the launcher's macOS icon: the Play page's disc (grooves, label ring, hole, one index mark) on a light
# surface in the macOS icon grid (1024 canvas, 824 body, soft shadow). An original mark: no game art.
# Colours are the light tokens of ../../ui/css/tokens.css. Sizes up to 32 px drop the grooves (noise at that size).
# Usage: python3 -I make_icon.py <out dir>   -> <out dir>/AppIcon.icns + AppIcon-1024.png
# The .icns is written here, not by iconutil: iconutil/actool add sRGB + eXIf chunks to every PNG entry, and the files
# we hand over carry no EXIF. Each entry is a PNG with IHDR/IDAT/IEND only (checked before writing).
import io
import os
import struct
import sys

from PIL import Image, ImageDraw, ImageFilter

SURFACE = (246, 250, 248)            # surface
OUTLINE_VARIANT = (189, 201, 199)    # outline-variant
GROOVE_A = (223, 227, 226)           # surface-container-highest
GROOVE_B = (189, 201, 199)           # outline-variant (the groove line)
RIM = (229, 233, 231)                # surface-container-high
HUB = (235, 239, 237)                # surface-container
PRIMARY = (0, 106, 100)              # primary
PRIMARY_CONTAINER = (112, 200, 192)  # primary-container
TERTIARY = (175, 46, 30)             # tertiary
OUTLINE = (110, 121, 120)            # outline

# icns PNG entry types (macOS 10.7+): pixel size of each
ICNS_TYPES = [(b'icp4', 16), (b'ic11', 32), (b'icp5', 32), (b'ic12', 64), (b'ic07', 128), (b'ic13', 256),
              (b'ic08', 256), (b'ic14', 512), (b'ic09', 512), (b'ic10', 1024)]
PNG_SIG = b'\x89PNG\r\n\x1a\n'
ALLOWED_CHUNKS = {b'IHDR', b'IDAT', b'IEND'}


def circle(draw, c, r, fill):
    draw.ellipse((c - r, c - r, c + r, c + r), fill=fill)


def render(px):
    ss = 4 if px <= 256 else 2
    n = px * ss
    u = n / 1024.0  # one grid unit
    img = Image.new('RGBA', (n, n), (0, 0, 0, 0))

    # body shadow (macOS grid: about 12 down, 28 blur, 30% black)
    shadow = Image.new('RGBA', (n, n), (0, 0, 0, 0))
    ImageDraw.Draw(shadow).rounded_rectangle((100 * u, 112 * u, 924 * u, 936 * u), radius=185 * u, fill=(0, 0, 0, 76))
    img = Image.alpha_composite(img, shadow.filter(ImageFilter.GaussianBlur(14 * u)))

    body = Image.new('RGBA', (n, n), (0, 0, 0, 0))
    d = ImageDraw.Draw(body)
    d.rounded_rectangle((100 * u, 100 * u, 924 * u, 924 * u), radius=185 * u, fill=SURFACE + (255,))
    c = 512 * u
    r = 330 * u
    detailed = px > 32
    circle(d, c, r + 4 * u, OUTLINE)
    circle(d, c, r, RIM)
    inner = r - 22 * u
    if detailed:
        step = 13 * u
        k = 0
        rr = inner
        while rr > r * 0.52:
            circle(d, c, rr, GROOVE_B if k % 2 else GROOVE_A)
            rr -= step * (0.25 if k % 2 else 0.75)
            k += 1
    else:
        circle(d, c, inner, GROOVE_A)
    label = r * 0.52
    circle(d, c, label, PRIMARY_CONTAINER)
    circle(d, c, label * 0.33, PRIMARY)
    circle(d, c, label * 0.30, HUB)
    circle(d, c, label * 0.20, OUTLINE_VARIANT)
    circle(d, c, label * 0.18, SURFACE)
    # index mark on the label: shows the turn on the Play page
    w = max(label * 0.09, 1.6 * ss)
    top = c - label * 0.86
    d.rounded_rectangle((c - w / 2, top, c + w / 2, top + label * 0.40), radius=w / 2, fill=TERTIARY)
    img = Image.alpha_composite(img, body)
    return img.resize((px, px), Image.LANCZOS)


def png_bytes(img):
    buf = io.BytesIO()
    img.save(buf, 'PNG', optimize=True)
    data = buf.getvalue()
    check_png(data)
    return data


def check_png(data):
    """Refuse a PNG with any chunk other than IHDR/IDAT/IEND (no sRGB/eXIf/text/XMP/C2PA)."""
    if data[:8] != PNG_SIG:
        raise SystemExit('not a PNG')
    i = 8
    while i < len(data):
        if i + 12 > len(data):
            raise SystemExit('truncated PNG chunk')
        n, kind = struct.unpack('>I4s', data[i:i + 8])
        if kind not in ALLOWED_CHUNKS:
            raise SystemExit(f'PNG chunk {kind!r} not allowed')
        i += 12 + n
    if i != len(data):
        raise SystemExit('trailing bytes after IEND')


def icns_bytes(entries):
    body = b''.join(kind + struct.pack('>I', 8 + len(data)) + data for kind, data in entries)
    return b'icns' + struct.pack('>I', 8 + len(body)) + body


def write_atomic(path, data):
    tmp = path + '.tmp'
    with open(tmp, 'wb') as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, path)


def main():
    out = sys.argv[1]
    cache = {}
    entries = []
    for kind, px in ICNS_TYPES:
        if px not in cache:
            cache[px] = png_bytes(render(px))
        entries.append((kind, cache[px]))
    write_atomic(os.path.join(out, 'AppIcon.icns'), icns_bytes(entries))
    write_atomic(os.path.join(out, 'AppIcon-1024.png'), cache[1024])


if __name__ == '__main__':
    main()
