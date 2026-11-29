#!/usr/bin/env python3
"""EE guest functions behind the late-field excess: the 'EE code' samples only (no IOP / sched / asleep), from a turn_heavy run's samples.txt.gz.

    python3 -I guestlead.py runs/wm-1 [runs/al-1 ...] [--top 25]

Per run: heavy (> 25 ms) vs normal (<= 19 ms) fields from game.log's [gap-field] ticks; each sample weighs the time to the next (cap 5 ms);
a sample counts when its stack bucket is 'EE code' (ee_split.bucket_of), keyed by the innermost guest sub_XXXXXXXX frame ('(host)' when none).
Prints ms per heavy field, ms per normal field, the excess, its share of the EE-code excess and the running share; then address clusters
(guest functions grouped by 0x1000 page) so a flat tail shows its families.
"""
import argparse
import bisect
import collections
import gzip
import os
import re
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'tools', 'local', 'host-profile'))
import ee_split as es  # noqa: E402

SUB = re.compile(r'(?:^|_)sub_([0-9A-Fa-f]{8})')


def ticks_of(path):
    t = []
    for line in open(path, errors='replace'):
        if line.startswith('[gap-field]'):
            p = line.split()
            try:
                t.append(int(p[1]))
            except (ValueError, IndexError):
                pass
    return t


def run(folder, top, over=25.0, normal=19.0):
    ticks = ticks_of(os.path.join(folder, 'game.log'))
    samples = []
    with gzip.open(os.path.join(folder, 'samples.txt.gz'), 'rt', errors='replace') as f:
        for line in f:
            p = line.rstrip('\n').split(' ', 3)
            if len(p) < 4:
                continue
            try:
                samples.append((int(p[0]), p[1], p[3]))
            except ValueError:
                pass
    samples.sort()
    ts = [s[0] for s in samples]
    weight = [min(5e6, ts[i + 1] - ts[i]) / 1e6 for i in range(len(ts) - 1)] + [0.0]
    lo, hi = ts[0], ts[-1]
    heavy, norm = [], []
    for i in range(len(ticks) - 1):
        a, b = ticks[i], ticks[i + 1]
        if a < lo or b > hi:
            continue
        w = (b - a) / 1e6
        (heavy if w > over else norm if w <= normal else []).append((a, b))
    tab = {'heavy': collections.defaultdict(float), 'norm': collections.defaultdict(float)}
    tot = {'heavy': 0.0, 'norm': 0.0}
    for g, wins in (('heavy', heavy), ('norm', norm)):
        for a, b in wins:
            for i in range(bisect.bisect_left(ts, a), bisect.bisect_left(ts, b)):
                st, frames = samples[i][1], samples[i][2].split(' <- ')
                if st != 'R':
                    continue
                bucket = next((x for x in map(es.bucket_of, frames) if x), 'other')
                tot[g] += weight[i]
                if bucket != 'EE code':
                    continue
                guest = next((m.group(1).upper() for m in map(SUB.search, frames) if m), None)
                tab[g][guest or '(host)'] += weight[i]
    nh, nn = len(heavy), len(norm)
    print('## %s: heavy fields %d, normal %d; EE-code ms per field: heavy %.2f, normal %.2f' % (
        folder, nh, nn, sum(tab['heavy'].values()) / nh, sum(tab['norm'].values()) / nn))
    rows = []
    for k in set(tab['heavy']) | set(tab['norm']):
        h, n = tab['heavy'].get(k, 0.0) / nh, tab['norm'].get(k, 0.0) / nn
        rows.append((h - n, h, n, k))
    rows.sort(reverse=True)
    total = sum(r[0] for r in rows if r[0] > 0)
    print('EE-code excess (positive sum) %.2f ms per heavy field' % total)
    print('excess  heavy  normal  share  cum    function')
    cum = 0.0
    for ex, h, n, k in rows[:top]:
        cum += ex
        print('%6.2f %6.2f %6.2f %5.1f%% %5.1f%%  %s' % (ex, h, n, 100 * ex / total, 100 * cum / total, k))
    pages = collections.defaultdict(float)
    count = collections.defaultdict(int)
    for ex, h, n, k in rows:
        if k != '(host)':
            pages[int(k, 16) >> 12] += ex
            count[int(k, 16) >> 12] += 1
    print('clusters (0x1000 pages of the guest function address), excess ms per heavy field:')
    for pg, ex in sorted(pages.items(), key=lambda kv: -kv[1])[:10]:
        print('  0x%06X..  %6.2f ms  %4.1f%%  %d functions' % (pg << 12, ex, 100 * ex / total, count[pg]))
    n_fn = sum(1 for r in rows if r[0] > 0.05)
    print('functions with excess > 0.05 ms: %d' % n_fn)
    return rows


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('folders', nargs='+')
    ap.add_argument('--top', type=int, default=25)
    a = ap.parse_args()
    for f in a.folders:
        run(f, a.top)
        print()


if __name__ == '__main__':
    sys.exit(main())
