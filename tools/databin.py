#!/usr/bin/env python3
"""Unpack the game's Data/Data.bin virtual file system.

    python tools/databin.py extract [--src extract/usa/files/Data] [--out assets_raw]
    python tools/databin.py list    [--src extract/usa/files/Data]

Format:

Data.ndx  Directory tree, used only to recover names (the game never reads it).
          listing := u16 count, count * (u16 name_len, name, u32 child_listing_offset)
          child_listing_offset == 0 means a file (or an empty directory).

Data.idx  Hash table that the game loads at boot (func_0210a014) and searches with
          func_0210a0f4.
          u32 bucket_count (2048), u32 0, then bucket_count * 6-byte buckets.
          bucket bytes 0-3 = w0, bytes 4-5 = w1 (u16)
            w0 bit 0      : 1 = collision chain, 0 = single file
            w0 bits 1..25 : single -> file offset / 4 in Data.bin
                            chain  -> byte offset of the chain inside Data.idx
            size          = (w1 << 6) | (w0 >> 26)   (chain: size of entry 0)
          chain := u8 count, then per entry:
            u32 offset/4, [u32 size  -- only for entries after the first],
            (u8 char, u8 pos)* , u8 0
          An entry matches when path[pos] == char for every pair.

Path hash (func_0210a080): lowercase, '\\' -> '/', a leading '/' counts as 0,
          h = h * 37 + c (u32 wraparound), bucket = h & (bucket_count - 1).
"""
from __future__ import annotations

import argparse
import struct
import sys
from collections import Counter
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def norm(c: int) -> int:
    if c == 0x5C:
        c = 0x2F
    if 0x41 <= c <= 0x5A:
        c += 0x20
    return c


def path_hash(path: bytes) -> int:
    h = norm(path[0])
    if h == 0x2F:
        h = 0
    for c in path[1:]:
        h = (h * 37 + norm(c)) & 0xFFFFFFFF
    return h


class DataIndex:
    def __init__(self, idx: bytes):
        self.idx = idx
        self.bucket_count, _ = struct.unpack_from("<II", idx, 0)

    def lookup(self, path: str) -> tuple[int, int] | None:
        """Return (offset, size) in Data.bin, or None. Mirrors func_0210a0f4."""
        p = path.encode("ascii")
        b = path_hash(p) & (self.bucket_count - 1)
        w0, w1 = struct.unpack_from("<IH", self.idx, 8 + b * 6)
        size = (w1 << 6) + (w0 >> 26)
        field = (w0 << 6 & 0xFFFFFFFF) >> 7
        if not (w0 & 1):
            return field << 2, size

        idx = self.idx
        count = idx[field]
        pos = field + 1
        for i in range(count):
            entry = pos
            pos += 8 if i else 4
            match = True
            while idx[pos]:
                ch, at = idx[pos], idx[pos + 1]
                if at >= len(p) or norm(p[at]) != ch:
                    match = False
                pos += 2
            pos += 1
            if match:
                off = struct.unpack_from("<I", idx, entry)[0] << 2
                if i:
                    size = struct.unpack_from("<I", idx, entry + 4)[0]
                return off, size
        return None


def walk_ndx(ndx: bytes) -> list[str]:
    out: list[str] = []

    def walk(off: int, prefix: str) -> None:
        n = struct.unpack_from("<H", ndx, off)[0]
        p = off + 2
        for _ in range(n):
            ln = struct.unpack_from("<H", ndx, p)[0]
            name = ndx[p + 2:p + 2 + ln].decode("latin-1")
            child = struct.unpack_from("<I", ndx, p + 2 + ln)[0]
            p += 6 + ln
            if child:
                walk(child, prefix + name + "/")
            else:
                out.append(prefix + name)

    walk(0, "")
    return out


def classify(blob: bytes) -> str:
    if len(blob) >= 4 and blob[:4].isalpha():
        return blob[:4].decode()
    if blob[:1] in (b"\x10", b"\x11") and len(blob) >= 4:
        return "lz1" + blob[0:1].hex()[1]
    if blob[:1] in (b"\x24", b"\x28"):
        return "huff"
    return "?"


def resolve(src: Path):
    idx = DataIndex((src / "Data.idx").read_bytes())
    names = walk_ndx((src / "Data.ndx").read_bytes())
    binsize = (src / "Data.bin").stat().st_size
    found, missing = [], []
    for n in names:
        r = idx.lookup(n)
        if r is None or r[0] + r[1] > binsize:
            missing.append(n)
        else:
            found.append((n, r[0], r[1]))
    return found, missing, binsize


def report(found, missing, binsize) -> None:
    by_off = Counter((o, s) for _, o, s in found)
    dupes = sum(1 for v in by_off.values() if v > 1)
    covered = 0
    end = 0
    for o, s in sorted(by_off):
        covered += max(0, o + s - max(o, end))
        end = max(end, o + s)
    print(f"names: {len(found) + len(missing)}  resolved: {len(found)}  "
          f"unresolved: {len(missing)} (mostly empty directories)")
    print(f"distinct (offset,size): {len(by_off)}  shared by several names: {dupes}")
    print(f"Data.bin coverage: {covered}/{binsize} bytes ({100 * covered / binsize:.2f}%)")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("cmd", choices=["list", "extract"])
    ap.add_argument("--src", default=str(ROOT / "extract/usa/files/Data"))
    ap.add_argument("--out", default=str(ROOT / "assets_raw"))
    a = ap.parse_args()
    src = Path(a.src)
    found, missing, binsize = resolve(src)

    if a.cmd == "list":
        for n, o, s in found:
            print(f"{o:08x} {s:8d}  {n}")
        report(found, missing, binsize)
        return

    out = Path(a.out)
    kinds = Counter()
    with open(src / "Data.bin", "rb") as f:
        for n, o, s in found:
            f.seek(o)
            blob = f.read(s)
            dst = out / n
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_bytes(blob)
            kinds[classify(blob)] += 1
    (out / "_unresolved.txt").write_text("\n".join(missing) + "\n")
    report(found, missing, binsize)
    print("leading magic:", ", ".join(f"{k}={v}" for k, v in kinds.most_common(15)))
    print(f"-> {out}")


if __name__ == "__main__":
    sys.exit(main())
