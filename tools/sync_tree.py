#!/usr/bin/env python3
"""Make <dst> a copy of <src>, touching only what differs.

  python tools/sync_tree.py <src> <dst>

Files whose bytes are unchanged keep their timestamps, so the build recompiles only the generated files that
really changed. Files missing from <src> are deleted from <dst>.
"""
import filecmp
import os
import shutil
import sys


def sync(src, dst):
    copied = removed = kept = 0
    os.makedirs(dst, exist_ok=True)
    src_entries = set(os.listdir(src))
    for name in sorted(src_entries):
        s, d = os.path.join(src, name), os.path.join(dst, name)
        if os.path.isdir(s):
            if os.path.isfile(d):
                os.remove(d)
            c, r, k = sync(s, d)
            copied, removed, kept = copied + c, removed + r, kept + k
        elif os.path.isfile(d) and filecmp.cmp(s, d, shallow=False):
            kept += 1
        else:
            if os.path.isdir(d):
                shutil.rmtree(d)
            tmp = d + '.tmp'
            shutil.copyfile(s, tmp)
            os.replace(tmp, d)
            copied += 1
    for name in sorted(set(os.listdir(dst)) - src_entries):
        d = os.path.join(dst, name)
        if os.path.isdir(d):
            shutil.rmtree(d)
        else:
            os.remove(d)
        removed += 1
    return copied, removed, kept


def main():
    if len(sys.argv) != 3 or not os.path.isdir(sys.argv[1]):
        print(__doc__.strip(), file=sys.stderr)
        return 2
    copied, removed, kept = sync(sys.argv[1], sys.argv[2])
    print('%s: %d changed, %d removed, %d unchanged' % (sys.argv[2], copied, removed, kept))
    return 0


if __name__ == '__main__':
    sys.exit(main())
