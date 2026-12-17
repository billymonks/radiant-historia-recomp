#!/usr/bin/env python3
"""Reads an RH_FNPROF file (docs/pc_runtime.md): guest instructions a frame by function, by owner
(ARM9) and by I/O register group.

Usage: fnprof.py PROFILE [TOP [SYMBOLS]]
  PROFILE  the file RH_FNPROF wrote
  TOP      rows in each table (30)
  SYMBOLS  ARM9 function list: game_data/funcs9.txt (the default) or a dsd symbol table

self: the function alone. incl: with everything it called. incl is wrong where a thread switch
happens inside the call (the scheduler, OS_SleepThread and their callers); use self there.
"""
import collections
import os
import re
import sys

prof = sys.argv[1]
top = int(sys.argv[2]) if len(sys.argv) > 2 else 30
symfile = sys.argv[3] if len(sys.argv) > 3 else os.path.join(
    os.path.dirname(os.path.abspath(__file__)), '..', '..', 'game_data', 'funcs9.txt')

names = {}
for line in open(symfile, errors='replace'):
    m = re.match(r'(\S+) kind:function\(.*?\) addr:0x([0-9a-fA-F]+)', line)
    if m:
        names[int(m.group(2), 16) & ~1] = m.group(1)
    m = re.match(r'([0-9A-Fa-f]{8}) (?:arm|thumb) \S+ (\S+)$', line.strip())
    if m:  # game_data/funcs9.txt
        names[int(m.group(1), 16) & ~1] = m.group(2)

fn, io = {}, collections.defaultdict(list)
cpu = frames = total = 0
for line in open(prof):
    p = line.split()
    if p[0] == 'cpu':
        cpu, frames, total = int(p[1]), int(p[3]), int(p[5])
    elif p[0] == 'fn':
        fn[int(p[1], 16)] = (int(p[2]), int(p[3]), int(p[4]))
    elif p[0] == 'io':
        io[int(p[1], 16)].append((int(p[2], 16), int(p[3]), int(p[4])))


def owner9(a):
    """The ARM9 binary's parts by address"""
    if a < 0x02000000: return 'ITCM (SDK)'
    if a < 0x0202119C: return 'NitroSDK/MSL'
    if a < 0x02113834: return 'GAME'
    if a < 0x02125524: return 'NNS'
    if a < 0x02139CDC: return 'CRI ADX'
    if a < 0x0213A394: return 'game CRI glue'
    return 'other'


def reg7(a):
    o = a & 0xFFFFFF
    if a >= 0x04800000: return 'wifi'
    if 0x400 <= o < 0x520: return 'sound'
    if o in (0x1C0, 0x1C4): return 'SPI (touch, power, firmware)'
    if o == 0x138: return 'RTC'
    if 0x180 <= o < 0x190 or a >= 0x04100000: return 'IPC fifo/sync'
    if 0x100 <= o < 0x110: return 'timers'
    if o < 0x08: return 'DISPSTAT/VCOUNT'
    if 0x130 <= o < 0x138: return 'keys/pen'
    if 0x208 <= o < 0x218: return 'IME/IE/IF'
    if 0xB0 <= o < 0xE0: return 'DMA'
    if 0x1A0 <= o < 0x1C0: return 'card'
    return 'other %03X' % o


def reg9(a):
    o = a & 0xFFFFFF
    if 0x400 <= o < 0x440: return 'GX fifo port'
    if 0x440 <= o < 0x600: return 'GX command ports'
    if o == 0x600 or 0x320 <= o < 0x3C0 or 0x600 < o < 0x6A4 or o == 0x60: return 'GX status/other'
    if o < 0x70 or 0x1000 <= o < 0x1070 or o == 0x304: return '2D engine regs'
    if 0x208 <= o < 0x218: return 'IME/IE/IF'
    if 0xB0 <= o < 0xE0: return 'DMA'
    if 0x100 <= o < 0x110: return 'timers'
    if 0x180 <= o < 0x190 or a >= 0x04100000: return 'IPC fifo/sync'
    if 0x240 <= o < 0x24A: return 'VRAMCNT'
    if 0x280 <= o < 0x2C0: return 'divider/sqrt'
    if 0x1A0 <= o < 0x1C0: return 'card'
    if 0x130 <= o < 0x138: return 'keys'
    return 'other %03X' % o


reg = reg7 if cpu == 7 else reg9
F = float(frames or 1)


def nm(a):
    return names.get(a, '') if cpu == 9 else ''


def iodesc(f):
    c = collections.Counter()
    for a, r, w in io.get(f, []):
        c[reg(a)] += r + w
    return ', '.join('%s %.1f' % (k, v / F) for k, v in c.most_common(3))


print('arm%d: %d frames, %.0f instructions a frame' % (cpu, frames, total / F))

if cpu == 9:
    own = collections.Counter()
    for a, (s, i, c) in fn.items():
        own[owner9(a)] += s
    print('\nby owner (self instructions a frame):')
    for k, v in own.most_common():
        print('  %8.0f  %5.1f%%  %s' % (v / F, 100.0 * v / total, k))

iosum = collections.Counter()
iofn = collections.defaultdict(collections.Counter)
for f, lst in io.items():
    for a, r, w in lst:
        iosum[reg(a)] += r + w
        iofn[reg(a)][f] += r + w
print('\nI/O accesses a frame by register group (the functions that make them, accesses a frame):')
for k, v in iosum.most_common(16):
    tops = ', '.join('%08X%s %.1f' % (f, ('/' + nm(f)) if nm(f) else '', n / F) for f, n in iofn[k].most_common(5))
    print('  %8.1f  %-28s %s' % (v / F, k, tops))

print('\nfunctions by self instructions a frame:')
for a, (s, i, c) in sorted(fn.items(), key=lambda kv: -kv[1][0])[:top]:
    print('  %08X %7.0f %5.1f%%  incl %7.0f  calls %7.1f  %-14s %s  [%s]' % (
        a, s / F, 100.0 * s / total, i / F, c / F, owner9(a) if cpu == 9 else '', nm(a), iodesc(a)))

print('\nfunctions by inclusive instructions a frame:')
for a, (s, i, c) in sorted(fn.items(), key=lambda kv: -kv[1][1])[:top]:
    print('  %08X incl %7.0f %5.1f%%  self %7.0f  calls %7.1f  %-14s %s  [%s]' % (
        a, i / F, 100.0 * i / total, s / F, c / F, owner9(a) if cpu == 9 else '', nm(a), iodesc(a)))
