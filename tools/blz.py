#!/usr/bin/env python3
"""Nintendo DS backward-LZ (BLZ) decompression, used for arm9.bin and overlays.

    python tools/blz.py decompress IN OUT [--prefix N]

--prefix N: the first N bytes of IN are stored uncompressed and the compressed
stream covers the rest (arm9.bin: N=0, the footer says where the stream starts).
"""
from __future__ import annotations

import argparse
import struct


def decompress(data: bytes) -> bytes:
    """Decompress a BLZ blob. Bytes before the encoded region pass through unchanged."""
    top_bottom, inc_len = struct.unpack_from("<II", data, len(data) - 8)
    enc_len = top_bottom & 0xFFFFFF
    hdr_len = top_bottom >> 24
    if inc_len == 0:
        return bytes(data)

    out = bytearray(data) + bytearray(inc_len)
    src = len(data) - hdr_len
    dst = len(out)
    stop = len(data) - enc_len

    while src > stop:
        src -= 1
        flags = out[src]
        for _ in range(8):
            if src <= stop:
                break
            if flags & 0x80:
                src -= 2
                b2, b1 = out[src], out[src + 1]
                length = (b1 >> 4) + 3
                disp = (((b1 & 0x0F) << 8) | b2) + 3
                for _ in range(length):
                    dst -= 1
                    out[dst] = out[dst + disp]
            else:
                src -= 1
                dst -= 1
                out[dst] = out[src]
            flags = (flags << 1) & 0xFF

    if dst != stop:
        raise ValueError(f"BLZ stream ended at {dst:#x}, expected {stop:#x}")
    return bytes(out)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest="cmd", required=True)
    d = sub.add_parser("decompress")
    d.add_argument("src")
    d.add_argument("dst")
    a = ap.parse_args()
    with open(a.src, "rb") as f:
        raw = f.read()
    out = decompress(raw)
    with open(a.dst, "wb") as f:
        f.write(out)
    print(f"{a.src}: {len(raw):#x} -> {len(out):#x} bytes")


if __name__ == "__main__":
    main()
