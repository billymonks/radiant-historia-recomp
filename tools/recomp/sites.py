#!/usr/bin/env python3
"""Merges the files of RT_SITES runs (port/rt/bus.c) into game_data/io_sites.txt. They list the ARM9's
instructions whose accesses went elsewhere than to plain memory.
    python tools/recomp/sites.py RUN.txt ..."""
import sys
from pathlib import Path

OUT = Path(__file__).resolve().parents[2] / "game_data/io_sites.txt"
HEAD = """# The ARM9's instructions (USA) whose loads and stores reach registers, video memory or the ITCM
# and so keep the accessors' calls in a translation with direct memory accesses (recomp.py
# --direct: the Dreamcast's RT_DIRECT build). Made by tools/recomp/sites.py from runs of the
# game. One missing here costs time, not correctness: its access is finished by a fault
# (port/dc/dc_mmu.c).
"""


def read(path):
    return set(int(ln.split("#")[0], 16) for ln in Path(path).read_text().splitlines() if ln.split("#")[0].strip())


sites = read(OUT) if OUT.exists() else set()
for p in sys.argv[1:]:
    sites |= read(p)
OUT.write_text(HEAD + "".join("%08X\n" % a for a in sorted(sites)), newline="\n")
print("%d instructions in %s" % (len(sites), OUT))
