"""Check native movie framing against the user's disc without saving any video.

Requires NumPy and FFmpeg. Run from a source checkout with
python tools/check_movie_rows.py "path/to/disc.iso"
"""
import argparse
from pathlib import Path
import re
import subprocess
import sys

import numpy as np

import disc


def framing_table():
    # Use the player's size checks, including its full-frame fallback for the ending.
    source = Path(__file__).resolve().parents[1] / 'src/fmv/sofdec.cpp'
    entries = re.findall(r'\{\s*"(\w+\.SFD)",\s*(\d+)u,\s*(\d+)u,\s*(\d+),\s*(\d+)\s*\}',
                         source.read_text(encoding='utf-8'))
    if not entries:
        raise ValueError('Could not find the native movie row table')
    return {(name, int(size)): (int(first), int(last))
            for name, usa, japan, first, last in entries for size in (usa, japan)}


def decode(image, offset, size):
    # Bound FFmpeg to this one SFD. Reset timestamps because some retail clips repeat a DTS.
    source = f'subfile,,start,{offset},end,{offset + size},,:{image}'
    cmd = ['ffmpeg', '-nostdin', '-v', 'error', '-xerror', '-f', 'mpeg', '-i', source,
           '-map', '0:v:0', '-vf', 'extractplanes=y,settb=1/30,setpts=N', '-enc_time_base', '1:30', '-fps_mode',
           'passthrough', '-f', 'rawvideo', 'pipe:1']
    peak = np.zeros(448, dtype=np.uint8)
    count = 0
    with subprocess.Popen(cmd, stdout=subprocess.PIPE) as player:
        while block := player.stdout.read(16 * 448 * 512):
            frames = np.frombuffer(block, dtype=np.uint8).reshape(-1, 448, 512)
            np.maximum(peak, frames.max(axis=(0, 2)), out=peak)
            count += len(frames)
    if player.returncode or not count:
        raise ValueError(f'Decoding failed at byte {offset}')
    return count, peak


def check(image):
    table = framing_table()
    stream, _, files, profile = disc.open_disc(image)
    problems = total = expanded = 0
    with stream:
        lba, length = files['TO7MOV.CVM']
        base = lba * disc.SEC + disc.CVM_ISO_OFF
        limit = lba * disc.SEC + length
        movies = disc.volume(stream, base, limit)
        print(profile['serial'], '     frames   retained rows   max removed luma')
        for name, (sector, size) in sorted(movies.items()):
            if not name.endswith('.SFD'):
                continue
            offset = base + sector * disc.SEC
            if offset + size > limit:
                raise ValueError(f'{name} exceeds the movie archive')
            header = disc.read_at(stream, base, limit, sector, min(size, 65536))
            marker = header.find(b'SofdecStream')
            expected = int.from_bytes(header[marker + 160:marker + 164], 'little') if marker >= 0 else 0
            count, peak = decode(image, offset, size)
            first, last = table.get((name, size), (0, 447))
            if not 0 <= first <= last < 448:
                raise ValueError(f'Invalid crop for {name}')
            removed = np.concatenate((peak[:first], peak[last + 1:]))
            highest = int(removed.max()) if removed.size else None
            # Studio black is 16. Allow the faint compression fringe in AS_006 (up to 39).
            issues = []
            if expected and expected != count:
                issues.append(f'expected {expected} frames')
            if highest is not None and highest > 40:
                issues.append('check for clipped content')
            if name == 'AS_009.SFD' and removed.size:
                issues.append('credits require the full frame')
            print(f'{name:16} {count:6}    {first:3}-{last:3}          '
                  f'{highest if highest is not None else "-"}', *issues, flush=True)
            problems += bool(issues)
            total += count
            expanded += bool(removed.size)
    if not total:
        raise ValueError('No movie frames found')
    print(f'{total} frames, {expanded} expanded clips, {problems} warnings')
    return int(bool(problems))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path)
    try:
        sys.exit(check(parser.parse_args().image.resolve()))
    except (OSError, ValueError, KeyError, disc.DiscError) as error:
        sys.exit(str(error))
