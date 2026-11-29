#!/usr/bin/env python3
"""Generates src/button_icons_data.h: the port's own Xbox and keyboard button icons (btn-icons-1123).

The game draws each PS button icon from a small 4bpp texture (two states: up and pressed) with its own 16-colour CLUT:
the same colours for the four face buttons (PALETTE), another, grey one for the rest (PALETTE_GREY).
The runtime (ps2_button_icons.h + gs_frontend.cpp) recognises the game's upload of such a texture by its hash and sends
ours instead. Everything here is drawn from scratch (discs, rounded keys, a pixel font made for the port): no game art,
no console maker art. The art uses the game's 16 colours; only Triangle's own CLUT changes, one entry and only in the Xbox
set: 15 (pink, which Triangle's and our Xbox art do not use) becomes the yellow of Y. Face CLUT:
  0 transparent, 1 dark 25 %, 2 dark, 3 outline grey, 4 face grey, 5 teal, 6 brick, 7 mid grey, 8 blue, 9 red,
  10 mauve, 11 green, 12 light grey, 13 light violet, 14 lighter grey, 15 pink (yellow on Y).
Usage: python3 tools/gen_button_icons.py [--out src/button_icons_data.h]   (also importable: the review sheet uses it)
"""
import argparse, math, os

# ---- the game's textures this replaces: FNV-1a 64 of the CT16 upload (LE qwords, then xor size), texel size, button
# (ToA USA SLUS-21386; measured from the resident menu texture set, identical in every scene checked)
BUTTONS = ['Cross', 'Circle', 'Square', 'Triangle', 'L1', 'R1', 'L2', 'R2', 'L3', 'R3', 'Select', 'Start']
ORIGINALS = [  # (button, hash, width, height)
    ('Cross', 0xa67b9627d10f30df, 64, 32), ('Circle', 0x87900699c09013e7, 64, 32),
    ('Square', 0x09a6e2bf3a7becdf, 64, 32), ('Triangle', 0xbad53062b0b6a1d5, 64, 32),
    ('L1', 0x7f5d9deacf4b6256, 64, 32), ('R1', 0xaf6b6edcf0450256, 64, 32),
    ('L2', 0xadaae3f62e2a094a, 64, 32), ('R2', 0xb1fdf3891b76014a, 64, 32),
    ('L3', 0x67a2c4552d664027, 64, 32), ('R3', 0x6ebe9aba61dea527, 64, 32),
    ('Select', 0xa4f5bd7acfb01381, 64, 64), ('Start', 0x058e77e42f77a542, 64, 64),
]
# The face CLUT (alpha 0x80 = opaque on the GS, 255 here) and the yellow of Y (Triangle's CLUT in the Xbox set, entry Y_ENTRY).
PALETTE = [(0x2d, 0x2d, 0x2d, 0), (0x2d, 0x2d, 0x2d, 0x82), (0x2d, 0x2d, 0x2d, 255), (0x49, 0x49, 0x49, 255),
           (0x59, 0x59, 0x59, 255), (0x30, 0x83, 0x65, 255), (0x9c, 0x57, 0x57, 255), (0x6d, 0x6d, 0x6d, 255),
           (0x69, 0x64, 0xa9, 255), (0xf9, 0x4b, 0x4b, 255), (0x99, 0x75, 0x97, 255), (0x0c, 0xca, 0x83, 255),
           (0x89, 0x89, 0x89, 255), (0x91, 0x8a, 0xff, 255), (0xb0, 0xb0, 0xb0, 255), (0xe4, 0x93, 0xcb, 255)]
PALETTE_GS_ALPHA = [0x00, 0x41] + [0x80] * 14
Y_ENTRY, Y_COLOR = 15, (0xf7, 0xc6, 0x31)
# The other icons' CLUT (review sheet only): index 2 is half transparent there. Alphas as on the GS.
PALETTE_GREY = [(0x1e, 0x1e, 0x1e, 0x00), (0x1e, 0x1e, 0x1e, 0x36), (0x1e, 0x1e, 0x1e, 0x4f), (0x1e, 0x1e, 0x1e, 0x80),
                (0x33, 0x33, 0x33, 0x80), (0x3d, 0x3d, 0x3d, 0x80), (0x41, 0x41, 0x41, 0x80), (0x4b, 0x4b, 0x4b, 0x80),
                (0x52, 0x52, 0x52, 0x80), (0x5c, 0x5c, 0x5c, 0x80), (0x63, 0x63, 0x63, 0x80), (0x68, 0x68, 0x68, 0x80),
                (0x86, 0x86, 0x86, 0x80), (0xaa, 0xaa, 0xaa, 0x7f), (0xaa, 0xaa, 0xaa, 0x80), (0xaf, 0xaf, 0xaf, 0x80)]

# ---- pixel fonts drawn for the port. '#' = ink. Codes 1-4 = arrows up, right, down, left.
FONT7 = {  # 5x7, single-character key labels and the VIEW / MENU words
    'A': ['.###.', '#...#', '#...#', '#####', '#...#', '#...#', '#...#'],
    'B': ['####.', '#...#', '#...#', '####.', '#...#', '#...#', '####.'],
    'C': ['.###.', '#...#', '#....', '#....', '#....', '#...#', '.###.'],
    'D': ['####.', '#...#', '#...#', '#...#', '#...#', '#...#', '####.'],
    'E': ['#####', '#....', '#....', '####.', '#....', '#....', '#####'],
    'F': ['#####', '#....', '#....', '####.', '#....', '#....', '#....'],
    'G': ['.###.', '#...#', '#....', '#.###', '#...#', '#...#', '.####'],
    'H': ['#...#', '#...#', '#...#', '#####', '#...#', '#...#', '#...#'],
    'I': ['.###.', '..#..', '..#..', '..#..', '..#..', '..#..', '.###.'],
    'J': ['..###', '...#.', '...#.', '...#.', '...#.', '#..#.', '.##..'],
    'K': ['#...#', '#..#.', '#.#..', '##...', '#.#..', '#..#.', '#...#'],
    'L': ['#....', '#....', '#....', '#....', '#....', '#....', '#####'],
    'M': ['#...#', '##.##', '#.#.#', '#.#.#', '#...#', '#...#', '#...#'],
    'N': ['#...#', '##..#', '#.#.#', '#..##', '#...#', '#...#', '#...#'],
    'O': ['.###.', '#...#', '#...#', '#...#', '#...#', '#...#', '.###.'],
    'P': ['####.', '#...#', '#...#', '####.', '#....', '#....', '#....'],
    'Q': ['.###.', '#...#', '#...#', '#...#', '#.#.#', '#..#.', '.##.#'],
    'R': ['####.', '#...#', '#...#', '####.', '#.#..', '#..#.', '#...#'],
    'S': ['.####', '#....', '#....', '.###.', '....#', '....#', '####.'],
    'T': ['#####', '..#..', '..#..', '..#..', '..#..', '..#..', '..#..'],
    'U': ['#...#', '#...#', '#...#', '#...#', '#...#', '#...#', '.###.'],
    'V': ['#...#', '#...#', '#...#', '#...#', '#...#', '.#.#.', '..#..'],
    'W': ['#...#', '#...#', '#...#', '#.#.#', '#.#.#', '##.##', '#...#'],
    'X': ['#...#', '#...#', '.#.#.', '..#..', '.#.#.', '#...#', '#...#'],
    'Y': ['#...#', '#...#', '.#.#.', '..#..', '..#..', '..#..', '..#..'],
    'Z': ['#####', '....#', '...#.', '..#..', '.#...', '#....', '#####'],
    '0': ['.###.', '#...#', '#..##', '#.#.#', '##..#', '#...#', '.###.'],
    '1': ['..#..', '.##..', '..#..', '..#..', '..#..', '..#..', '.###.'],
    '2': ['.###.', '#...#', '....#', '...#.', '..#..', '.#...', '#####'],
    '3': ['####.', '....#', '....#', '.###.', '....#', '....#', '####.'],
    '4': ['...#.', '..##.', '.#.#.', '#..#.', '#####', '...#.', '...#.'],
    '5': ['#####', '#....', '####.', '....#', '....#', '#...#', '.###.'],
    '6': ['.###.', '#....', '#....', '####.', '#...#', '#...#', '.###.'],
    '7': ['#####', '....#', '...#.', '..#..', '.#...', '.#...', '.#...'],
    '8': ['.###.', '#...#', '#...#', '.###.', '#...#', '#...#', '.###.'],
    '9': ['.###.', '#...#', '#...#', '.####', '....#', '....#', '.###.'],
    ',': ['.....', '.....', '.....', '.....', '.##..', '..#..', '.#...'],
    '-': ['.....', '.....', '.....', '#####', '.....', '.....', '.....'],
    '.': ['.....', '.....', '.....', '.....', '.....', '.##..', '.##..'],
    '/': ['....#', '....#', '...#.', '..#..', '.#...', '#....', '#....'],
    ';': ['.....', '.##..', '.##..', '.....', '.##..', '..#..', '.#...'],
    '=': ['.....', '.....', '#####', '.....', '#####', '.....', '.....'],
    '[': ['.###.', '.#...', '.#...', '.#...', '.#...', '.#...', '.###.'],
    '\\': ['#....', '#....', '.#...', '..#..', '...#.', '....#', '....#'],
    ']': ['.###.', '...#.', '...#.', '...#.', '...#.', '...#.', '.###.'],
    "'": ['..#..', '..#..', '.#...', '.....', '.....', '.....', '.....'],
    '`': ['.#...', '..#..', '.....', '.....', '.....', '.....', '.....'],
    '\x01': ['..#..', '.###.', '#.#.#', '..#..', '..#..', '..#..', '..#..'],
    '\x02': ['.....', '..#..', '...#.', '#####', '...#.', '..#..', '.....'],
    '\x03': ['..#..', '..#..', '..#..', '..#..', '#.#.#', '.###.', '..#..'],
    '\x04': ['.....', '..#..', '.#...', '#####', '.#...', '..#..', '.....'],
}
FONT5 = {  # 3x5, multi-character key labels (TAB, ENT, F12, K5 ...)
    'A': ['###', '#.#', '###', '#.#', '#.#'], 'B': ['##.', '#.#', '##.', '#.#', '##.'],
    'C': ['###', '#..', '#..', '#..', '###'], 'D': ['##.', '#.#', '#.#', '#.#', '##.'],
    'E': ['###', '#..', '##.', '#..', '###'], 'F': ['###', '#..', '##.', '#..', '#..'],
    'G': ['###', '#..', '#.#', '#.#', '###'], 'H': ['#.#', '#.#', '###', '#.#', '#.#'],
    'I': ['###', '.#.', '.#.', '.#.', '###'], 'J': ['..#', '..#', '..#', '#.#', '###'],
    'K': ['#.#', '#.#', '##.', '#.#', '#.#'], 'L': ['#..', '#..', '#..', '#..', '###'],
    'M': ['#.#', '###', '###', '#.#', '#.#'], 'N': ['##.', '#.#', '#.#', '#.#', '#.#'],
    'O': ['###', '#.#', '#.#', '#.#', '###'], 'P': ['###', '#.#', '###', '#..', '#..'],
    'Q': ['###', '#.#', '#.#', '###', '..#'], 'R': ['##.', '#.#', '##.', '#.#', '#.#'],
    'S': ['###', '#..', '###', '..#', '###'], 'T': ['###', '.#.', '.#.', '.#.', '.#.'],
    'U': ['#.#', '#.#', '#.#', '#.#', '###'], 'V': ['#.#', '#.#', '#.#', '#.#', '.#.'],
    'W': ['#.#', '#.#', '###', '###', '#.#'], 'X': ['#.#', '#.#', '.#.', '#.#', '#.#'],
    'Y': ['#.#', '#.#', '.#.', '.#.', '.#.'], 'Z': ['###', '..#', '.#.', '#..', '###'],
    '0': ['###', '#.#', '#.#', '#.#', '###'], '1': ['.#.', '##.', '.#.', '.#.', '###'],
    '2': ['##.', '..#', '.#.', '#..', '###'], '3': ['##.', '..#', '.#.', '..#', '##.'],
    '4': ['#.#', '#.#', '###', '..#', '..#'], '5': ['###', '#..', '##.', '..#', '##.'],
    '6': ['.##', '#..', '###', '#.#', '###'], '7': ['###', '..#', '.#.', '.#.', '.#.'],
    '8': ['###', '#.#', '###', '#.#', '###'], '9': ['###', '#.#', '###', '..#', '##.'],
    '+': ['...', '.#.', '###', '.#.', '...'], '-': ['...', '...', '###', '...', '...'],
    '*': ['#.#', '.#.', '#.#', '...', '...'], '/': ['..#', '..#', '.#.', '#..', '#..'],
    '.': ['...', '...', '...', '...', '.#.'],
}
FONT_CODES = [chr(c) for c in range(1, 5)] + [chr(c) for c in range(0x20, 0x7f)]


# ---- drawing on an index map (list of rows)
def canvas(w, h):
    return [[0] * w for _ in range(h)]


def put(c, x, y, v):
    if 0 <= y < len(c) and 0 <= x < len(c[0]):
        c[y][x] = v


def disc(c, cx, cy, r, face, rim=3):
    """Filled disc with an outline ring and a soft dark edge (indices 2, 1)."""
    for y in range(len(c)):
        for x in range(len(c[0])):
            d = math.hypot(x + 0.5 - cx, y + 0.5 - cy)
            if d <= r - 1.0:
                c[y][x] = face
            elif d <= r:
                c[y][x] = rim
            elif d <= r + 0.7:
                c[y][x] = 2
            elif d <= r + 1.2 and c[y][x] == 0:
                c[y][x] = 1


def rrect(c, x0, y0, x1, y1, rad, face, rim=3):
    """Rounded rectangle x0..x1, y0..y1 inclusive: outline `rim`, inside `face`."""
    for y in range(y0, y1 + 1):
        for x in range(x0, x1 + 1):
            dx = max(x0 + rad - x, 0, x - (x1 - rad)) if rad else 0
            dy = max(y0 + rad - y, 0, y - (y1 - rad)) if rad else 0
            if rad and dx and dy and math.hypot(dx - 0.5, dy - 0.5) > rad:
                continue
            edge = x in (x0, x1) or y in (y0, y1) or (rad and dx and dy and math.hypot(dx - 0.5, dy - 0.5) > rad - 1)
            put(c, x, y, rim if edge else face)


def glyph_rows(font, ch):
    return font.get(ch) or font.get(ch.upper()) or font['-']


def text_width(font, s, gap=1):
    return sum(len(glyph_rows(font, ch)[0]) for ch in s) + gap * (len(s) - 1)


def text(c, x, y, s, font, ink, outline=None, gap=1):
    """Text at x, y (top left of the ink); optional 1-pixel outline drawn first."""
    pos = []
    cx = x
    for ch in s:
        rows = glyph_rows(font, ch)
        for gy, row in enumerate(rows):
            for gx, p in enumerate(row):
                if p == '#':
                    pos.append((cx + gx, y + gy))
        cx += len(rows[0]) + gap
    if outline is not None:
        for px, py in pos:
            for ox in (-1, 0, 1):
                for oy in (-1, 0, 1):
                    put(c, px + ox, py + oy, outline)
    for px, py in pos:
        put(c, px, py, ink)


def bold(c, x, y, ch, ink, shade):
    """A 5x7 glyph drawn 2 pixels wide (bold face letter) with a shade line under each stroke."""
    rows = glyph_rows(FONT7, ch)
    pts = {(x + gx + k, y + gy) for gy, row in enumerate(rows) for gx, p in enumerate(row) if p == '#' for k in (0, 1)}
    for px, py in pts:
        if (px, py + 1) not in pts:
            put(c, px, py + 1, shade)
    for px, py in pts:
        put(c, px, py, ink)


def blit(dst, src, ox, oy):
    for y, row in enumerate(src):
        for x, v in enumerate(row):
            if v:
                put(dst, ox + x, oy + y, v)


# ---- the art. Cells: 64x32 texture = two 32x32 cells side by side (up, pressed); 64x64 = two 64x32 cells stacked.
# The originals sit in x 0..19, y 0..23 of a small cell (pressed: 2 pixels lower); ours keep that box.
XBOX_FACE = {'Cross': ('A', 11), 'Circle': ('B', 9), 'Square': ('X', 13), 'Triangle': ('Y', Y_ENTRY)}
XBOX_PILL = {'L1': 'LB', 'R1': 'RB', 'L2': 'LT', 'R2': 'RT'}
XBOX_STICK = {'L3': 'LS', 'R3': 'RS'}


def xbox_small(button, pressed):
    c = canvas(32, 32)
    dy = 2 if pressed else 0
    if button in XBOX_FACE:
        letter, ink = XBOX_FACE[button]
        disc(c, 10.0, 11.0 + dy, 9.6, 3 if pressed else 4)
        bold(c, 7, 8 + dy, letter, ink, 2)
    elif button in XBOX_PILL:
        label = XBOX_PILL[button]
        trigger = label[1] == 'T'
        # bumpers: a flat pill; triggers: taller, rounder top (the shape a trigger has seen from the front)
        top = 3 if trigger else 5
        rrect(c, 0, top + dy, 19, 18 + dy, 5 if trigger else 3, 3 if pressed else 7)
        # two 5x7 letters with a 1-pixel gap = 11 pixels: fits the 18-pixel pill
        text(c, 4, top + 4 + dy if trigger else 8 + dy, label, FONT7, 14, outline=2, gap=1)
    elif button in XBOX_STICK:
        disc(c, 10.0, 11.0 + dy, 9.6, 3 if pressed else 4)
        disc(c, 10.0, 11.0 + dy, 6.2, 7, rim=3)
        text(c, 4, 8 + dy, XBOX_STICK[button], FONT7, 14, outline=2, gap=1)
    return c


def view_pict(c, x, y, ink, rim):
    # two overlapping windows: the "view" button's meaning, drawn as plain rectangles
    rrect(c, x, y, x + 9, y + 7, 1, 0, rim)
    rrect(c, x + 4, y + 3, x + 13, y + 10, 1, ink, rim)


def menu_pict(c, x, y, ink, rim):
    for k in range(3):
        rrect(c, x, y + k * 4, x + 13, y + k * 4 + 2, 1, ink, rim)


def xbox_wide(button, pressed):
    c = canvas(64, 32)
    dy = 2 if pressed else 0
    word = 'VIEW' if button == 'Select' else 'MENU'
    rrect(c, 15, 1 + dy, 32, 13 + dy, 4, 3 if pressed else 7)
    if button == 'Select':
        view_pict(c, 17, 2 + dy, 14, 2)
    else:
        menu_pict(c, 17, 3 + dy, 14, 2)
    w = text_width(FONT7, word)
    text(c, 24 - w // 2, 16, word, FONT7, 15, outline=3, gap=1)
    return c


# Keyboard: a key cap (light top, darker side), the label drawn by the runtime into LABEL_BOX.
def key_small(pressed):
    c = canvas(32, 32)
    if pressed:
        rrect(c, 0, 4, 19, 23, 3, 7)          # side, pressed down: only 2 pixels left
        rrect(c, 0, 3, 19, 21, 3, 12)
    else:
        rrect(c, 0, 2, 19, 23, 3, 7)
        rrect(c, 0, 1, 19, 19, 3, 12)
        for x in range(3, 17):
            put(c, x, 2, 14)                   # top highlight
    return c


def key_wide(pressed):
    c = canvas(64, 32)
    if pressed:
        rrect(c, 6, 5, 41, 24, 4, 7)
        rrect(c, 6, 4, 41, 22, 4, 12)
    else:
        rrect(c, 6, 3, 41, 24, 4, 7)
        rrect(c, 6, 2, 41, 20, 4, 12)
        for x in range(10, 38):
            put(c, x, 3, 14)
    return c


# Label box per cell: x, y, w, h inside the cell (centred there), ink index.
LABEL_INK = 2
LABEL_SMALL = [(1, 3, 18, 15), (1, 5, 18, 15)]
LABEL_WIDE = [(7, 4, 34, 15), (7, 6, 34, 15)]


def compose(texture_w, texture_h, cell_fn):
    """Two cells -> one texture index map."""
    t = canvas(texture_w, texture_h)
    for state in (0, 1):
        cell = cell_fn(state == 1)
        if texture_h == 32:
            blit(t, cell, 32 * state, 0)
        else:
            blit(t, cell, 0, 32 * state)
    return t


def draw_label(t, texture_h, label):
    """The runtime's label drawing (C++ copy in ps2_button_icons.h): 1 character in the 5x7 font, else the 3x5 font,
    centred in each cell's box; labels that do not fit are cut to the box."""
    font = FONT7 if len(label) == 1 else FONT5
    boxes = LABEL_SMALL if texture_h == 32 else LABEL_WIDE
    for state, (bx, by, bw, bh) in enumerate(boxes):
        ox, oy = (32 * state, 0) if texture_h == 32 else (0, 32 * state)
        gh = len(glyph_rows(font, 'A'))
        w = text_width(font, label)
        x = ox + bx + (bw - w) // 2
        y = oy + by + (bh - gh) // 2
        cut = [[v for v in row] for row in t]
        text(cut, x, y, label, font, LABEL_INK)
        for yy in range(oy + by, oy + by + bh):
            for xx in range(ox + bx, ox + bx + bw):
                t[yy][xx] = cut[yy][xx]
    return t


def art(button, kind):
    w, h = (64, 64) if button in ('Select', 'Start') else (64, 32)
    if kind == 'xbox':
        return compose(w, h, (lambda p: xbox_wide(button, p)) if h == 64 else (lambda p: xbox_small(button, p)))
    return compose(w, h, key_wide if h == 64 else key_small)


def pack(t):
    """Index map -> bytes, two texels a byte (low nibble = even x), rows top to bottom."""
    out = bytearray()
    for row in t:
        for x in range(0, len(row), 2):
            out.append(row[x] | (row[x + 1] << 4))
    return bytes(out)


def font_table(font, cw, ch):
    """One byte per glyph row (bit 7 = left pixel), FONT_CODES order; absent glyphs empty."""
    out = bytearray()
    for code in FONT_CODES:
        rows = font.get(code) or ['.' * cw] * ch
        for row in rows:
            b = 0
            for i, p in enumerate(row):
                if p == '#':
                    b |= 0x80 >> i
            out.append(b)
    return bytes(out)


def c_bytes(name, data):
    lines = [f'    static constexpr uint8_t {name}[{len(data)}] = {{']
    for i in range(0, len(data), 24):
        lines.append('        ' + ', '.join(f'0x{b:02x}' for b in data[i:i + 24]) + ',')
    lines.append('    };')
    return '\n'.join(lines)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', default=os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'src', 'button_icons_data.h'))
    a = ap.parse_args()
    parts = ['// Generated by tools/gen_button_icons.py (btn-icons-1123): the port\'s own button icon art. Do not edit.',
             '#pragma once', '', '#include "runtime/ps2_button_icons.h"', '', 'namespace toa_button_icons', '{']
    entries = []
    names = {}  # identical maps (the key caps) once

    def array(name, data):
        if data not in names:
            names[data] = name
            parts.append(c_bytes(name, data))
        return names[data]
    for button, h, w, ht in ORIGINALS:
        xb = array(f'k{button}Xbox', pack(art(button, 'xbox')))
        kb = array('kKeyWide' if ht == 64 else 'kKeySmall', pack(art(button, 'key')))
        entries.append(f'        {{0x{h:016x}ull, {w}, {ht}, ps2x::btnicons::{button}, {xb}, {kb}}},')
    parts.append(c_bytes('kFont7', font_table(FONT7, 5, 7)))
    parts.append(c_bytes('kFont5', font_table(FONT5, 3, 5)))
    parts.append('    static constexpr ps2x::btnicons::Icon kIcons[] = {')
    parts += entries
    parts.append('    };')
    def boxes(name, b):
        return f'    static constexpr uint8_t {name}[2][4] = {{' + ', '.join('{%d, %d, %d, %d}' % x for x in b) + '};'
    parts.append(boxes('kLabelSmall', LABEL_SMALL))
    parts.append(boxes('kLabelWide', LABEL_WIDE))
    pal = [c[:3] + (al,) for c, al in zip(PALETTE, PALETTE_GS_ALPHA)]
    parts.append('    static constexpr ps2x::btnicons::Clut kClut{ps2x::btnicons::Triangle, {')
    for k in range(0, 16, 4):
        parts.append('        ' + ', '.join('0x%02x, 0x%02x, 0x%02x, 0x%02x' % c for c in pal[k:k + 4]) + ',')
    parts.append('    }, %d, {0x%02x, 0x%02x, 0x%02x, 0x80}};' % ((Y_ENTRY,) + Y_COLOR))
    parts.append('    inline constexpr ps2x::btnicons::Table kTable{kIcons, sizeof(kIcons) / sizeof(kIcons[0]), kFont7, kFont5,')
    parts.append(f'                                               kLabelSmall, kLabelWide, {LABEL_INK}, &kClut}};')
    parts.append('}')
    open(a.out, 'w').write('\n'.join(parts) + '\n')
    print('wrote', a.out)


if __name__ == '__main__':
    main()
