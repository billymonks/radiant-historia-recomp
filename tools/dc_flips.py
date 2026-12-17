#!/usr/bin/env python3
"""Measures how even the motion is in a Dreamcast run with RH_FLIPLOG (port/dc/dc_flip.c).
    python tools/dc_flips.py LOG ...

For each two pictures with new 3D it compares the refreshes between them with the game's frames
between them. Equal means even. Leave RH_HUD_LOG off, printing delays frames.
"""
import re
import sys
from collections import Counter

REFRESH = 59.94


def report(path):
    with open(path, encoding='utf-8', errors='replace') as f:
        text = f.read()
    pics = [tuple(map(int, m)) for m in
            re.findall(r'pic (\d+) sent \d+ us \d+ ready \d+ shown (\d+) 3d (\d)', text)]
    new = [(frame, shown) for frame, shown, is_new in pics if is_new]
    if len(new) < 2:
        print('%s: no pictures logged' % path)
        return
    off = Counter((b[1] - a[1]) - (b[0] - a[0]) for a, b in zip(new, new[1:]))
    steps = sum(off.values())
    uneven = steps - off[0]
    seconds = (new[-1][1] - new[0][1]) / REFRESH
    delay = re.findall(r'flip delay.*', text)
    print('%s: %d pictures of new 3D, %d uneven (%.1f%%, %.1f a second)  off by %s  %s' % (
        path, len(new), uneven, 100.0 * uneven / steps, uneven / seconds if seconds else 0.0,
        ' '.join('%+d:%d' % (k, v) for k, v in sorted(off.items()) if k), delay[-1] if delay else ''))


if len(sys.argv) < 2:
    sys.exit(__doc__)
for name in sys.argv[1:]:
    report(name)
