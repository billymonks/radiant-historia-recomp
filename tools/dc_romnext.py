#!/usr/bin/env python3
"""Makes the Dreamcast's table of which block of the ROM is read after which.

Usage: dc_romnext.py TRACE... > port/rt/rom_next.h
       dc_romnext.py --map USA.nds IMAGE.nds [TRACE...] > port/rt/rom_next_<code>.h
       dc_romnext.py --code IMAGE.nds
  TRACE  a file written by rh_pc with RH_ROMTRACE=FILE

A jump is a block that does not continue any of the last four runs (same rule as next_touch in
port/rt/boot.c). For each jump the table has the two most common next jumps.

--map writes the table of a patched image, such as a fan translation's, without playing it
through again: the same game reads the same things in the same order whatever the image, so each
block of port/rt/rom_next.h is mapped by what it holds -- a file, or an asset of Data.bin -- to
the block holding the same thing in IMAGE. Traces of IMAGE itself, if any are given, win over
the mapping. --code prints the name the Makefile looks for the result under.
"""
import bisect
import collections
import hashlib
import re
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import databin

RUNS = 4
BLOCKS = 4096
BLOCK = 32768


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


class Image:
    """What an image holds where: its files, and the assets packed in Data/Data.bin."""

    def __init__(self, path):
        self.f = open(path, "rb")
        h = self.rd(0, 0x200)
        self.a9 = struct.unpack_from("<I", h, 0x20)[0], struct.unpack_from("<I", h, 0x2C)[0]
        self.a7 = struct.unpack_from("<I", h, 0x30)[0], struct.unpack_from("<I", h, 0x3C)[0]
        self.fnt, self.fnts, self.fat, self.fats = struct.unpack_from("<IIII", h, 0x40)
        self.novl = (struct.unpack_from("<I", h, 0x54)[0] + struct.unpack_from("<I", h, 0x5C)[0]) // 32
        fatb = self.rd(self.fat, self.fats)
        self.ents = [struct.unpack_from("<II", fatb, i * 8) for i in range(self.fats // 8)]
        self.names = {}
        self.walk(self.rd(self.fnt, self.fnts), 0, "")
        self.byname = {n: i for i, n in self.names.items()}

    def rd(self, off, n):
        self.f.seek(off)
        return self.f.read(n)

    def code(self):
        """The SHA-1 of the programs as the image stores them, as the rest of the port keys an
        image by (game_data/variants.txt)."""
        return hashlib.sha1(self.rd(*self.a9) + self.rd(*self.a7)).hexdigest()

    def walk(self, b, d, prefix):
        off, first, _ = struct.unpack_from("<IHH", b, (d & 0xFFF) * 8)
        p, fid = off, first
        while True:
            t = b[p]
            p += 1
            if t == 0:
                return
            ln = t & 0x7F
            nm = b[p:p + ln].decode("ascii", "replace")
            p += ln
            if t & 0x80:
                self.walk(b, struct.unpack_from("<H", b, p)[0], prefix + nm + "/")
                p += 2
            else:
                self.names[fid] = prefix + nm
                fid += 1

    def file(self, name):
        return self.ents[self.byname[name]]

    def assets(self):
        ist, ien = self.file("Data/Data.idx")
        nst, nen = self.file("Data/Data.ndx")
        idx = databin.DataIndex(self.rd(ist, ien - ist))
        out = {}
        for n in databin.walk_ndx(self.rd(nst, nen - nst)):
            r = idx.lookup(n)
            if r:
                out[n] = r
        return out


class Map:
    """Which block of image b holds what a block of image a holds."""

    def __init__(self, a, b):
        self.a, self.b = a, b
        self.ds1 = a.file("Data/Data.bin")[0]
        self.ds2 = b.file("Data/Data.bin")[0]
        self.as2 = b.assets()
        self.aoff = sorted((o, n) for n, (o, _) in a.assets().items() if n in self.as2)
        self.akeys = [o for o, _ in self.aoff]

    def block(self, blk):
        """The asset a jump reads usually begins in its block, so a block is mapped by the first
        asset that begins in it, and otherwise by where its first byte went."""
        lo = blk * BLOCK - self.ds1
        i = bisect.bisect_left(self.akeys, lo)
        if 0 <= i < len(self.akeys) and lo <= self.akeys[i] < lo + BLOCK:
            return (self.ds2 + self.as2[self.aoff[i][1]][0]) // BLOCK
        for at in range(blk * BLOCK, (blk + 1) * BLOCK, 0x200):
            o = self.byte(at)
            if o is not None:
                return o // BLOCK
        return None

    def byte(self, off):
        a, b = self.a, self.b
        for fid, name in a.names.items():
            st, en = a.ents[fid]
            if st <= off < en:
                if name == "Data/Data.bin":
                    i = bisect.bisect_right(self.akeys, off - self.ds1) - 1
                    if i < 0:
                        return self.ds2
                    o, n = self.aoff[i]
                    o2, s2 = self.as2[n]
                    return self.ds2 + o2 + min(off - self.ds1 - o, max(0, s2 - 1))
                if name not in b.byname:
                    return None
                st2, en2 = b.file(name)
                return st2 + min(off - st, max(0, en2 - st2 - 1))
        for i in range(min(a.novl, b.novl)):
            st, en = a.ents[i]
            if st <= off < en:
                st2, en2 = b.ents[i]
                return st2 + min(off - st, max(0, en2 - st2 - 1))
        for (s1, n1), (s2, n2) in ((a.a9, b.a9), (a.a7, b.a7)):
            if s1 <= off < s1 + n1:
                return s2 + (off - s1 if n1 == n2 else (off - s1) * n2 // n1)
        for (s1, n1), (s2, n2) in (((a.fnt, a.fnts), (b.fnt, b.fnts)), ((a.fat, a.fats), (b.fat, b.fats))):
            if s1 <= off < s1 + n1:
                return s2 + min(off - s1, n2 - 1)
        return None


def read_table(path):
    out = []
    for line in Path(path).read_text(encoding="utf-8").splitlines():
        m = re.match(r"\s*\{(\d+),\s*(\d+),\s*(\d+)\}", line)
        if m:
            out.append(tuple(int(x) for x in m.groups()))
    return out


def write_table(after, head):
    print(head)
    print("static const u16 kRomNext[][3] = {")
    for a in sorted(after):
        best = [b for b, _ in after[a].most_common(2)]
        if len(best) < 2:
            best.append(0xFFFF)
        print("    {%u, %u, %u}," % (a, best[0], best[1]))
    print("    {0xFFFF, 0xFFFF, 0xFFFF},")
    print("};")


def mapped(usa, image, traces):
    a, b = Image(usa), Image(image)
    m = Map(a, b)
    after = collections.defaultdict(collections.Counter)
    kept = 0
    for src, n1, n2 in read_table(Path(__file__).resolve().parents[1] / "port/rt/rom_next.h"):
        at = m.block(src)
        if at is None or at >= BLOCKS:
            continue
        kept += 1
        for w, nxt in ((2, n1), (1, n2)):
            to = m.block(nxt) if nxt != 0xFFFF else None
            if to is not None and to < BLOCKS and to != at:
                after[at][to] += w
    for path in traces:  # a trace of the image itself beats the mapping
        j = jumps(path)
        for x, y in zip(j, j[1:]):
            if x < BLOCKS and y < BLOCKS and x != y:
                after[x][y] += 1000
    write_table(after, "/* Made by tools/dc_romnext.py --map from port/rt/rom_next.h (%d of its blocks\n"
                " * mapped) and %d trace%s of this image: for the block of a jump, the two blocks that\n"
                " * most often were the next jump (port/rt/boot.c). */"
                % (kept, len(traces), "" if len(traces) == 1 else "s"))


def main():
    if len(sys.argv) > 2 and sys.argv[1] == "--map":
        return mapped(sys.argv[2], sys.argv[3], sys.argv[4:])
    if len(sys.argv) == 3 and sys.argv[1] == "--code":
        return print(Image(sys.argv[2]).code()[:16])
    after = collections.defaultdict(collections.Counter)
    total = 0
    for path in sys.argv[1:]:
        j = jumps(path)
        total += len(j)
        for a, b in zip(j, j[1:]):
            if a < BLOCKS and b < BLOCKS and a != b:
                after[a][b] += 1
    write_table(after, "/* Made by tools/dc_romnext.py from %d traces (%d jumps): for the block of a jump, the two\n"
                " * blocks that most often were the next jump (port/rt/boot.c). */" % (len(sys.argv) - 1, total))


if __name__ == "__main__":
    main()
