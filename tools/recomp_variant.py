#!/usr/bin/env python3
# Writes a copy of a ps2_recomp toml with ram_fast = "off" and another output folder (tools/generate.sh, build.bat).
# ee_native.cpp's routines (tools/gen_local.py) are made from the exact form of their functions, also when the
# game itself is recompiled with ram_fast = "fast".
# Usage: python3 -I tools/recomp_variant.py <in.toml> <out.toml> <output folder>
import os
import re
import sys


def main(argv):
    if len(argv) != 3:
        print('usage: recomp_variant.py <in.toml> <out.toml> <output folder>', file=sys.stderr)
        return 2
    src, dst, out_dir = argv
    if '"' in out_dir or '\\' in out_dir or '\n' in out_dir:
        print('recomp_variant: the output folder must be a plain path with / separators', file=sys.stderr)
        return 2
    with open(src, encoding='utf-8', newline='') as f:
        text = f.read()
    text, outputs = re.subn(r'(?m)^output = "[^"\n]*"', 'output = "%s"' % out_dir, text)
    if outputs != 1:
        print('recomp_variant: %s needs exactly one output = "..." line (found %d)' % (src, outputs), file=sys.stderr)
        return 2
    # No ram_fast line means "off" already (the recompiler's default).
    text = re.sub(r'(?m)^ram_fast = "[^"\n]*"', 'ram_fast = "off"', text)
    tmp = dst + '.tmp'
    with open(tmp, 'w', encoding='utf-8', newline='') as f:
        f.write(text)
    os.replace(tmp, dst)
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
