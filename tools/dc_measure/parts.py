#!/usr/bin/env python3
"""Sums a Dreamcast sampling profile (RH_SAMPLE) by part of the program: the geometry engine, each
CPU's translated code, the accessors, the runtime, sound, the PowerVR side.

Usage: parts.py LOG MAP SYMBOLS [TOP]
  LOG      the serial console of the run ("sample pc ADDR N" lines)
  MAP      the linker map of the build that ran (build/dc/rh-dc.map)
  SYMBOLS  that build's `sh-elf-nm -n --defined-only` output (LABEL-syms.txt)
  TOP      functions named under each part (12)
"""
import bisect
import collections
import re
import sys


def load_map(path):
    """(start, end, object file) of every piece of code and data in RAM"""
    ranges = []
    for line in open(path, errors='replace'):
        m = re.match(r'^ (\.\S+)?\s+0x([0-9a-f]+)\s+0x([0-9a-f]+)\s+(\S+\.(?:o|a)\S*)', line)
        if m:
            a, n = int(m.group(2), 16), int(m.group(3), 16)
            if n and a >= 0x8C000000:
                ranges.append((a, a + n, re.sub(r'.*/', '', m.group(4))))
    ranges.sort()
    return ranges


def load_symbols(path):
    addrs, names = [], []
    for line in open(path, errors='replace'):
        p = line.split()
        if len(p) >= 3 and p[1] in 'tTwW':
            addrs.append(int(p[0], 16))
            names.append(p[2])
    return addrs, names


def part(obj, fn):
    if fn.startswith('_R9_') or re.match(r'r9_.*\.o', obj):
        return 'translated ARM9'
    if fn.startswith('_R7_') or re.match(r'r7_.*\.o', obj):
        return 'translated ARM7'
    if obj.startswith('gpu3d'):
        return 'geometry engine'
    if obj.startswith('g3d_interp'):
        return 'NitroSystem G3D as host code'
    if obj.startswith('bus') or obj.startswith('io.'):
        return 'accessors, registers, host loops (bus.c, io.c)'
    if obj.startswith('sound'):
        return 'sound mixer'
    if obj.startswith('pvr') or obj.startswith('gpu2d'):
        return 'PowerVR side, 2D model'
    if obj in ('sched.o', 'cpu.o', 'interp.o', 'boot.o', 'main.o', 'hle.o'):
        return 'scheduler and runtime'
    return obj


def main():
    log, mapf, syms = sys.argv[1], sys.argv[2], sys.argv[3]
    top = int(sys.argv[4]) if len(sys.argv) > 4 else 12
    ranges = load_map(mapf)
    starts = [r[0] for r in ranges]
    addrs, names = load_symbols(syms)
    total = 0
    by_part = collections.Counter()
    by_fn = collections.defaultdict(collections.Counter)
    for line in open(log, errors='replace'):
        m = re.match(r'sample pc ([0-9a-f]+) (\d+)', line)
        if not m:
            continue
        a, n = int(m.group(1), 16), int(m.group(2))
        i = bisect.bisect_right(starts, a) - 1
        obj = ranges[i][2] if i >= 0 and a < ranges[i][1] else '?'
        j = bisect.bisect_right(addrs, a) - 1
        fn = names[j] if j >= 0 else '?'
        p = part(obj, fn)
        by_part[p] += n
        by_fn[p][fn] += n
        total += n
    print('%d samples' % total)
    for p, n in by_part.most_common():
        if 1000 * n < total:
            break
        print('%5.1f%%  %s' % (100.0 * n / total, p))
        print('        ' + ', '.join('%s %.1f' % (f, 100.0 * k / total) for f, k in by_fn[p].most_common(top)))


if __name__ == '__main__':
    main()
