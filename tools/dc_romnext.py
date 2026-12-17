#!/usr/bin/env python3
"""Makes the Dreamcast's table of which block of the ROM is read after which.

Usage: dc_romnext.py TRACE... > port/rt/rom_next.h
  TRACE  a file written by rh_pc with RH_ROMTRACE=FILE

A jump is a block that does not continue any of the last four runs (same rule as next_touch in
port/rt/boot.c). For each jump the table has the two most common next jumps.
"""
import collections
import sys

RUNS = 4
BLOCKS = 4096


def jumps(path):
    runs = [None] * RUNS
    clock = [0] * RUNS
    t = 0
    last = None
    out = []
    for line in open(path):
        line = line.strip()
        if not line:
            continue
        blk = int(line)
        if blk == last:
            continue
        last = blk
        t += 1
        for i in range(RUNS):
            if runs[i] is not None and blk in (runs[i], runs[i] + 1):
                runs[i] = blk
                clock[i] = t
                break
        else:
            old = min(range(RUNS), key=lambda i: clock[i])
            runs[old] = blk
            clock[old] = t
            out.append(blk)
    return out


def main():
    after = collections.defaultdict(collections.Counter)
    total = 0
    for path in sys.argv[1:]:
        j = jumps(path)
        total += len(j)
        for a, b in zip(j, j[1:]):
            if a < BLOCKS and b < BLOCKS and a != b:
                after[a][b] += 1
    print("/* Made by tools/dc_romnext.py from %d traces (%d jumps): for the block of a jump, the two" % (len(sys.argv) - 1, total))
    print(" * blocks that most often were the next jump (port/rt/boot.c). */")
    print("static const u16 kRomNext[][3] = {")
    for a in sorted(after):
        best = [b for b, _ in after[a].most_common(2)]
        if len(best) < 2:
            best.append(0xFFFF)
        print("    {%u, %u, %u}," % (a, best[0], best[1]))
    print("    {0xFFFF, 0xFFFF, 0xFFFF},")
    print("};")


if __name__ == "__main__":
    main()
