#!/usr/bin/env python3
"""Disassembles ARM9 code from the ROM, for writing the tv layer's patches. Needs `pip install
capstone`.

    python tools/disasm_rom.py 0x020a7194            # one function (size from game_data/funcs9.txt)
    python tools/disasm_rom.py 0x020a7194 0x020a7200 # an address range
    python tools/disasm_rom.py --rom FILE ...        # (default baserom.nds)
"""
from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

import capstone

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/recomp"))
sys.path.insert(1, str(ROOT / "tools"))
import recomp  # noqa: E402


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("start", type=lambda s: int(s, 0))
    ap.add_argument("end", nargs="?", type=lambda s: int(s, 0))
    ap.add_argument("--rom", default=str(ROOT / "baserom.nds"))
    a = ap.parse_args()
    arm9, itcm = recomp.rom_code(a.rom)[:2]
    parts = [(0x02000000, arm9), (0x01FF8000, itcm)]
    funcs = {}
    for line in (ROOT / "game_data/funcs9.txt").read_text().splitlines():
        f = line.split()
        funcs[int(f[0], 16)] = (f[1] == "thumb", None if f[2] == "-" else int(f[2], 16), f[3])
    thumb, size, _ = funcs.get(a.start, (False, None, None))
    end = a.end or (a.start + size if size else a.start + 0x100)

    def word(addr):
        for base, data in parts:
            if base <= addr and addr + 4 <= base + len(data):
                return struct.unpack_from("<I", data, addr - base)[0]
        return None

    base, data = next((b, d) for b, d in parts if b <= a.start < b + len(d))
    md = capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_THUMB if thumb else capstone.CS_MODE_ARM)
    md.skipdata = True
    for ins in md.disasm(data[a.start - base:end - base], a.start):
        note = ""
        if ins.mnemonic.startswith("ldr") and "[pc, #" in ins.op_str:
            off = int(ins.op_str.split("#")[-1].rstrip("]"), 0)
            lit = ((ins.address + (4 if thumb else 8)) & ~3) + off
            w = word(lit)
            if w is not None:
                note = "  ; =%08X" % w
        elif ins.mnemonic in ("bl", "blx", "b") and ins.op_str.startswith("#"):
            t = int(ins.op_str[1:], 0)
            if t in funcs:
                note = "  ; %s" % funcs[t][2]
        print("%08X  %08X  %-8s %s%s" % (ins.address, word(ins.address) or 0, ins.mnemonic, ins.op_str, note))


if __name__ == "__main__":
    main()
