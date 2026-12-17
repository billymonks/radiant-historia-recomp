#!/usr/bin/env python3
"""Prints a table from port/dc/bench.sh's logs: one line a scene, the mean of all windows but the
first three.

  fps, work       frames a second, and a frame's time without the waits
  long, short     frames longer than the mean (those that make a new picture), and the others
  icache, dcache  time a frame lost to cache misses
  log             time a frame spent printing these lines, not in the other figures
"""
import re
import sys


def mean(v):
    return sum(v) / len(v) if v else float('nan')


def parse(path):
    fps, work, long_, short, parts = [], [], [], [], {}
    stall = {'icache': [], 'dcache': []}
    log = []
    for line in open(path, encoding='utf-8', errors='replace'):
        m = re.search(r'\[hud\] fps ([\d.]+)\s+work ([\d.]+)', line)
        if m:
            fps.append(float(m.group(1)))
            work.append(float(m.group(2)))
        m = re.search(r'\[hud\] stall ms: icache (-?[\d.]+)\s+dcache (-?[\d.]+)', line)
        if m:
            stall['icache'].append(float(m.group(1)))
            stall['dcache'].append(float(m.group(2)))
        m = re.search(r'\[hud\] log ([\d.]+) ms', line)
        if m:
            log.append(float(m.group(1)) / 60)
        m = re.search(r'\[hud\] (long|short) (\d+) frames ([\d.]+) ms:(.*)', line)
        if m:
            (long_ if m.group(1) == 'long' else short).append(float(m.group(3)))
            for name, value in re.findall(r'(\w+) ([\d.]+)', m.group(4)):
                parts.setdefault((m.group(1), name), []).append(float(value))
    skip = 3
    return {
        'windows': len(fps),
        'fps': mean(fps[skip:]),
        'work': mean(work[skip:]),
        'long': mean(long_[skip:]),
        'short': mean(short[skip:]),
        'icache': mean([v for v in stall['icache'][skip:] if v >= 0]),
        'dcache': mean([v for v in stall['dcache'][skip:] if v >= 0]),
        'log': mean(log[skip:]),
        'parts': {k: mean(v[skip:]) for k, v in parts.items()},
    }


def main():
    label, paths = sys.argv[1], sys.argv[2:]
    print('%-22s %5s %6s %6s %6s %7s %7s %5s %4s' % (label, 'fps', 'work', 'long', 'short', 'icache', 'dcache', 'log',
                                                     'win'))
    total = 0.0
    for path in paths:
        r = parse(path)
        name = re.search(r'(scene\d+)', path).group(1)
        print('%-22s %5.1f %6.1f %6.1f %6.1f %7.1f %7.1f %5.1f %4d' % (name, r['fps'], r['work'], r['long'], r['short'],
                                                                   r['icache'], r['dcache'], r['log'], r['windows']))
        total += r['work']
        names = sorted({n for (_, n) in r['parts']}, key=lambda n: -r['parts'].get(('long', n), 0))
        if '-v' in sys.argv or any(r['parts'].get(('long', n), 0) for n in ('arm9', 'arm7')):
            for kind in ('long', 'short'):
                print('    %-5s %s' % (kind, '  '.join('%s %.1f' % (n, r['parts'].get((kind, n), 0)) for n in names)))
    print('%-22s       %6.1f' % ('sum of work', total))


if __name__ == '__main__':
    main()
