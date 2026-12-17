#!/usr/bin/env python3
"""Names the places of a Dreamcast run's cache misses, from the miss map of
port/dc/docker/flycast-cache (RH_MISSMAP=1 with RH_SAMPLE).

Usage: dc_missmap.py MISSMAP SYMBOLS [FRAMES [TOP]]
  SYMBOLS  `sh-elf-nm -n --defined-only build/dc/rh-dc.elf` output
  FRAMES   the frames the map covers (RH_SAMPLE's count): prints misses a frame
I: instruction cache, by the code missed. P: operand cache, by the code that made the access. D:
operand cache, by the data's address.
"""
import bisect
import collections
import re
import sys


def category(name):
    n = name.lstrip('_')
    if n.startswith('R9_'):
        return 'translated arm9'
    if n.startswith('R7_'):
        return 'translated arm7'
    if re.match(r'rt_x[79]_|bus[79]_|rt_ldm|rt_stm|rt_dtcm|map[79]|io_read|io_write', n):
        return 'accessors and i/o'
    if re.match(r'gpu3d|gx_|rt_native_g3d|mat_|emit_|vertex_|clip_|fifo_|ring_|poly|hw_ext_render3d', n):
        return 'geometry'
    if re.match(r'sound|snd_|aica|mix', n):
        return 'sound'
    if re.match(r'pvr|Pvr|draw_|view_|palette_|tex_|conv_|hdr_|r3_|obj_|bg_', n):
        return 'powervr side'
    if re.match(r'rt_|sched|run_|io_|timers|dc_fiber|hle|interp|switch_mode|hw_irq', n):
        return 'runtime'
    if re.match(r'gpu2d|vram', n):
        return '2d model'
    return 'kos, libc, other'


def main():
    path, syms = sys.argv[1], sys.argv[2]
    frames = float(sys.argv[3]) if len(sys.argv) > 3 else 1.0
    top = int(sys.argv[4]) if len(sys.argv) > 4 else 25
    addrs, names, kinds = [], [], []
    for line in open(syms, errors='replace'):
        p = line.split()
        if len(p) >= 3:
            addrs.append(int(p[0], 16))
            names.append(p[2])
            kinds.append(p[1])

    def name_of(a):
        i = bisect.bisect_right(addrs, a) - 1
        return names[i] if i >= 0 else '?'

    by = {k: collections.Counter() for k in 'IPD'}
    cats = {k: collections.Counter() for k in 'IP'}
    for line in open(path):
        kind, addr, n = line.split()
        a, n = int(addr, 16), int(n)
        nm = name_of(a)
        if kind == 'D':
            nm = '%s (%08x)' % (nm, a) if nm.lstrip('_') in ('hw_main_ram', 'end', '_end') else nm
        by[kind][nm] += n
        if kind in cats:
            cats[kind][category(nm)] += n
    for kind, title in (('I', 'instruction cache misses, by the code missed'),
                        ('P', 'operand cache misses, by the code that made the access'),
                        ('D', 'operand cache misses, by the data')):
        total = sum(by[kind].values())
        print('%s: %.0f a frame' % (title, total / frames))
        if kind in cats:
            for c, n in cats[kind].most_common():
                print('    %-20s %5.1f%%  %7.0f' % (c, 100.0 * n / total, n / frames))
        for nm, n in by[kind].most_common(top):
            print('  %5.2f%% %7.0f  %s' % (100.0 * n / total, n / frames, nm))
        print()


if __name__ == '__main__':
    main()
