#!/usr/bin/env python3
# Draws the Windows icon of toa.exe and toa_launcher.exe: a fonstone in a gold ring of the seven fonons over the
# abyss. An original mark from the story's motifs: no game art, logo or official symbol. The crystal's colours are the
# launcher's M3 primary tokens; the tile has a lighter edge so it does not melt into a dark taskbar.
# Small sizes are drawn at 8x and scaled down.
# Usage: python3 -I make_toa_ico.py <out.ico> [<preview.png>]
# Every PNG (icon entries and the preview) carries IHDR/IDAT/IEND only (checked before writing).
import io
import math
import os
import struct
import sys

from PIL import Image, ImageDraw

GOLD = (214, 170, 84)
GOLD_DARK = (150, 110, 40)
WHITE = (244, 242, 236)
NIGHT = (22, 20, 40)
NIGHT_EDGE = (70, 62, 100)
ABYSS = ((58, 36, 86), (44, 26, 66), (30, 18, 46))
FACET_LIT = (112, 200, 192)    # primary-container
FACET_DARK = (0, 106, 100)     # primary
FACET_CENTRE = (168, 236, 228)
# the seven fonons around the stone (own colour choice): shadow, earth, wind, water, fire, light, sound
FONONS = [(92, 64, 140), (196, 150, 60), (80, 170, 110), (60, 130, 200), (205, 70, 50), (240, 236, 210), (200, 120, 190)]

SIZES = [16, 20, 24, 32, 40, 48, 64, 256]
PNG_SIG = b'\x89PNG\r\n\x1a\n'
ALLOWED = {b'IHDR', b'IDAT', b'IEND'}


def render(px):
    ss = 8 if px <= 64 else 2
    n = px * ss
    u = n / 1024.0
    img = Image.new('RGBA', (n, n), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    m = 40 * u
    d.rounded_rectangle((m, m, n - m, n - m), radius=170 * u, fill=NIGHT + (255,), outline=NIGHT_EDGE,
                        width=max(round(14 * u), ss))
    c = n / 2
    # the abyss below: three flat purple bands, clipped inside the tile's edge
    ab = Image.new('RGBA', (n, n), (0, 0, 0, 0))
    a = ImageDraw.Draw(ab)
    for i, col in enumerate(ABYSS):
        y = (640 + 90 * i) * u
        a.ellipse((c - 620 * u, y, c + 620 * u, y + 700 * u), fill=col + (255,))
    clip = Image.new('L', (n, n), 0)
    e = 14 * u
    ImageDraw.Draw(clip).rounded_rectangle((m + e, m + e, n - m - e, n - m - e), radius=170 * u - e, fill=255)
    img.paste(ab, (0, 0), Image.composite(ab.getchannel('A'), Image.new('L', (n, n), 0), clip))
    d = ImageDraw.Draw(img)
    # gold ring with the seven fonons (dropped at 24 px and below: noise at that size)
    cy, rr = 470 * u, 330 * u
    d.ellipse((c - rr, cy - rr, c + rr, cy + rr), outline=GOLD, width=max(round(22 * u), ss))
    if px > 24:
        for i, col in enumerate(FONONS):
            ang = -math.pi / 2 + i * 2 * math.pi / 7
            x, y = c + rr * math.cos(ang), cy + rr * math.sin(ang)
            r = 44 * u
            d.ellipse((x - r, y - r, x + r, y + r), fill=col, outline=GOLD_DARK, width=max(round(8 * u), 1))
    # the fonstone: lit left facet, shaded right facet, bright centre, white tip
    h, w = 470 * u, 140 * u
    top, bot = cy - h / 2, cy + h / 2
    m1, m2 = top + h * 0.26, bot - h * 0.26
    d.polygon([(c, top), (c - w, m1), (c - w, m2), (c, bot)], fill=FACET_LIT)
    d.polygon([(c, top), (c + w, m1), (c + w, m2), (c, bot)], fill=FACET_DARK)
    k = w * 0.38
    d.polygon([(c, top), (c - k, m1), (c - k, m2), (c, bot), (c + k, m2), (c + k, m1)], fill=FACET_CENTRE)
    d.polygon([(c, top), (c - k, m1), (c, m1 + h * 0.08), (c + k, m1)], fill=WHITE)
    return img.resize((px, px), Image.LANCZOS)


def check_png(data):
    if data[:8] != PNG_SIG:
        raise SystemExit('not a PNG')
    i = 8
    while i < len(data):
        if i + 12 > len(data):
            raise SystemExit('truncated PNG chunk')
        n, kind = struct.unpack('>I4s', data[i:i + 8])
        if kind not in ALLOWED:
            raise SystemExit(f'PNG chunk {kind!r} not allowed')
        i += 12 + n
    if i != len(data):
        raise SystemExit('trailing bytes after IEND')


def png_bytes(img):
    buf = io.BytesIO()
    img.save(buf, 'PNG', optimize=True)
    data = buf.getvalue()
    check_png(data)
    return data


def ico_bytes(pngs):
    # ICONDIR + one ICONDIRENTRY per size, PNG payloads (read by Windows Vista and later at every size).
    head = struct.pack('<HHH', 0, 1, len(pngs))
    off = 6 + 16 * len(pngs)
    dirs, body = b'', b''
    for px, data in pngs:
        b = 0 if px >= 256 else px
        dirs += struct.pack('<BBBBHHII', b, b, 0, 0, 1, 32, len(data), off + len(body))
        body += data
    return head + dirs + body


def write_atomic(path, data):
    tmp = path + '.partial'
    with open(tmp, 'wb') as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, path)


def main():
    if len(sys.argv) not in (2, 3):
        raise SystemExit('usage: make_toa_ico.py <out.ico> [<preview.png>]')
    imgs = {px: render(px) for px in SIZES}
    write_atomic(sys.argv[1], ico_bytes([(px, png_bytes(imgs[px])) for px in SIZES]))
    if len(sys.argv) == 3:
        sheet = Image.new('RGBA', (300 + 8 * 80, 600), (0, 0, 0, 0))
        for row, bg in enumerate(((243, 243, 243, 255), (32, 32, 32, 255))):
            band = Image.new('RGBA', (sheet.width, 300), bg)
            band.alpha_composite(imgs[256], (22, 22))
            x = 300
            for px in (64, 48, 32, 24, 16):
                band.alpha_composite(imgs[px], (x, 40))
                if px <= 32:
                    band.alpha_composite(imgs[px].resize((px * 3, px * 3), Image.NEAREST), (x, 140))
                x += 110
            sheet.alpha_composite(band, (0, row * 300))
        write_atomic(sys.argv[2], png_bytes(sheet.convert('RGB')))


if __name__ == '__main__':
    main()
