#!/usr/bin/env python3
"""Guest addresses that the JP build would take over unchanged from the USA source.

  python3 tools/region_lint.py [--root <repo>] [--allow tools/region_lint_allow.txt] [--list]

Scans the host sources of toa (src/, launcher/disc.*) and runtime/ (C/C++ only; comments and string literals are
skipped) for
  - hex literals in the EE guest range 0x100000..0x1FFFFFF that are not inside TOA_A(...),
  - sub_XXXXXXXX names (recompiled functions) without an alias in src/region/region_jp.h,
  - distances from the game's data pointer ($gp: "gp - 0x5AE8", "GPR_U32(ctx, 28) + 0x120") that are not inside
    TOA_A(...): they differ between the releases as addresses do. Allowlist value: GP and the hex digits, e.g. GP5AE8.
    The same distances written as 32-bit numbers ("gp, 0xFFFFAB20") count too: GPFFFFAB20,
  - in src/*: offsets into the game's objects that lie elsewhere in the Japanese release (tools/region_shifts.txt).
    They pass inside an #if on TOA_REGION_JP (both values are there) and as "0x4BC8u - kLower", where kLower is the
    difference. Allowlist value: AT and the hex digits, e.g. AT2000.
A hit passes only when tools/region_lint_allow.txt lists it ("<path> <hex value> <reason>", one per line; '*' as the
value allows every literal of that file). Exit code 1 on any other hit: the JP configure stops (src/CMakeLists.txt),
so a missed address never falls back to the USA one quietly. --list prints every hit with its state.
"""
import argparse
import os
import re
import sys

LO, HI = 0x100000, 0x2000000
EXT = ('.cpp', '.h', '.hpp', '.inc', '.c', '.cc', '.mm')
SCAN = ['src', 'runtime', 'launcher/disc.cpp', 'launcher/disc.h']
SKIP_DIRS = ('/tests', '/thirdparty', '/generated', '/region')
LIT = re.compile(r'\b0[xX]([0-9A-Fa-f]{5,8})(?:[uU]?[lL]{0,2}|[lL]{1,2}[uU]?)\b')
SUB = re.compile(r'\b(?:(?:btl|field|sfd|skit)_)?sub_([0-9A-F]{8})(?:_0x[0-9a-f]+)?\b')
GPREL = re.compile(r'(?:\bgp\b|GPR_[USV]\w*\([^;]*?,\s*28\))\s*(?:[-+]\s*0[xX]([0-9A-Fa-f]{2,4})|[-+,]\s*0[xX]([Ff]{4}[89A-Fa-f][0-9A-Fa-f]{3}))[uUlL]*\b')
SHORT = re.compile(r'\b0[xX]([0-9A-Fa-f]{4,5})[uUlL]*\b(?!\s*-\s*k\w*(?:Lower|Less|Shift)\b)')
REGION_IF = re.compile(r'\s*#\s*if.*\bTOA_REGION_JP\b')
WRAP = re.compile(r'TOA_A\(\s*0[xX][0-9A-Fa-f]+[uUlL]*\s*\)')


def strip(text):
    """Comments and string / char literals become spaces (newlines kept, so line numbers stay)."""
    out = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if text.startswith('//', i):
            j = text.find('\n', i)
            j = n if j < 0 else j
            out.append(' ' * (j - i))
            i = j
        elif text.startswith('/*', i):
            j = text.find('*/', i + 2)
            j = n if j < 0 else j + 2
            out.append(re.sub(r'[^\n]', ' ', text[i:j]))
            i = j
        elif c == 'R' and text.startswith('R"', i):
            m = re.match(r'R"([^(\s]*)\(', text[i:])
            if m:
                end = text.find(')' + m.group(1) + '"', i)
                end = n if end < 0 else end + len(m.group(1)) + 2
                out.append(re.sub(r'[^\n]', ' ', text[i:end]))
                i = end
            else:
                out.append(c)
                i += 1
        elif c in '"\'':
            j = i + 1
            while j < n and text[j] != c and text[j] != '\n':
                j += 2 if text[j] == '\\' else 1
            out.append(' ' * (j + 1 - i))
            i = j + 1
        else:
            out.append(c)
            i += 1
    return ''.join(out)


def shifts(path):
    """tools/region_shifts.txt: {offset: what it belongs to}"""
    out, what = {}, ''
    for line in open(path, encoding='utf-8'):
        line = line.split('#', 1)[0].strip()
        if line.startswith('['):
            what = line.strip('[]')
            continue
        for t in line.split():
            a, _, b = t.partition('-')
            for v in range(int(a, 16), int(b or a, 16) + 1, 4):
                out.setdefault(v, what)
    return out


def per_release(lines):
    """The lines inside an #if that asks for the release: both values are written there."""
    stack, out = [], set()
    for ln, line in enumerate(lines, 1):
        t = line.lstrip()
        if re.match(r'#\s*if', t):
            stack.append(bool(REGION_IF.match(line)))
        elif re.match(r'#\s*endif', t) and stack:
            stack.pop()
        if any(stack):
            out.add(ln)
    return out


def files(root):
    for s in SCAN:
        p = os.path.join(root, s)
        if os.path.isfile(p):
            yield s
            continue
        for d, dirs, fs in os.walk(p):
            rel = os.path.relpath(d, root).replace(os.sep, '/')
            if any(x in '/' + rel for x in SKIP_DIRS):
                continue
            for f in sorted(fs):
                if f.endswith(EXT):
                    yield rel + '/' + f


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--root', default=os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
    ap.add_argument('--allow', default=None)
    ap.add_argument('--list', action='store_true')
    a = ap.parse_args()
    root = os.path.abspath(a.root)
    allow_path = a.allow or os.path.join(root, 'tools', 'region_lint_allow.txt')
    allow = set()
    for line in open(allow_path, encoding='utf-8'):
        line = line.split('#', 1)[0].strip()
        if line:
            p, v = line.split()[:2]
            allow.add((p, v.upper() if v != '*' else '*'))
    aliases = set(re.findall(r'#define\s+(\w*sub_[0-9A-F]{8}\w*)\s',
                             open(os.path.join(root, 'src/region/region_jp.h'), encoding='utf-8').read()))
    alias_addr = {re.search(r'sub_([0-9A-F]{8})', x).group(1) for x in aliases}
    shifted = shifts(os.path.join(root, 'tools', 'region_shifts.txt'))
    bad = 0
    used_allow = set()
    for rel in files(root):
        text = strip(open(os.path.join(root, rel), encoding='utf-8', errors='replace').read())
        both = per_release(text.split('\n')) if rel.count('/') == 1 and rel.startswith('src/') else None  # src/render and src/overlay never see the game's objects
        for ln, line in enumerate(text.split('\n'), 1):
            wrapped = [m.span() for m in WRAP.finditer(line)]
            for m in LIT.finditer(line):
                v = int(m.group(1), 16)
                if not LO <= v < HI or any(s <= m.start() < e for s, e in wrapped):
                    continue
                key = '%08X' % v
                ok = (rel, key) in allow or (rel, '*') in allow
                if ok:
                    used_allow.add((rel, key) if (rel, key) in allow else (rel, '*'))
                if a.list or not ok:
                    print('%s %s:%d 0x%s' % ('ok  ' if ok else 'FAIL', rel, ln, key))
                bad += not ok
            for m in GPREL.finditer(line):
                key = 'GP' + (m.group(1) or m.group(2)).upper()
                ok = (rel, key) in allow
                if ok:
                    used_allow.add((rel, key))
                if a.list or not ok:
                    print('%s %s:%d %s (distance from $gp)' % ('ok  ' if ok else 'FAIL', rel, ln, m.group(0)))
                bad += not ok
            for m in SHORT.finditer(line):
                v = int(m.group(1), 16)
                if both is None or ln in both or v not in shifted or any(s <= m.start() < e for s, e in wrapped):
                    continue
                key = 'AT%X' % v
                ok = (rel, key) in allow or (rel, 'AT*') in allow
                if ok:
                    used_allow.add((rel, key) if (rel, key) in allow else (rel, 'AT*'))
                if a.list or not ok:
                    print('%s %s:%d %s (%s in the Japanese release)' % ('ok  ' if ok else 'FAIL', rel, ln, m.group(0), shifted[v]))
                bad += not ok
            for m in SUB.finditer(line):
                ok = m.group(1) in alias_addr or (rel, 'SUB_' + m.group(1)) in allow
                if a.list or not ok:
                    print('%s %s:%d %s (no alias)' % ('ok  ' if ok else 'FAIL', rel, ln, m.group(0)))
                bad += not ok
    stale = sorted(allow - used_allow - {x for x in allow if x[1].startswith('SUB_')})
    for p, v in stale:
        print('note: allowlist entry not used: %s %s' % (p, v))
    print('region_lint: %d unreviewed guest address(es)' % bad)
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
