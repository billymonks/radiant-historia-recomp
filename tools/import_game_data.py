#!/usr/bin/env python3
"""Refreshes game_data/funcs9.txt, the ARM9's function list, from a checkout with symbol tables.

    python tools/import_game_data.py --from CHECKOUT [--out game_data]

Runs that checkout's `recomp.py --write-bundle` and keeps each function's address, kind (arm or
thumb) and size. Names become func_ADDR. game_data/hooks.txt is not touched.
"""
from __future__ import annotations

import argparse
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def anonymize(src: Path, out: Path) -> None:
    funcs9 = []
    for line in (src / "funcs9.txt").read_text().splitlines():
        a, kind, size, _ = line.split()
        funcs9.append("%s %s %s func_%08x" % (a, kind, size, int(a, 16)))
    out.mkdir(parents=True, exist_ok=True)
    (out / "funcs9.txt").write_text("\n".join(funcs9) + "\n", newline="\n")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--from", dest="checkout", metavar="CHECKOUT", type=Path,
                    help="a checkout whose tools/recomp/recomp.py has --write-bundle")
    ap.add_argument("--bundle", type=Path, help="a folder that --write-bundle already wrote, instead of --from")
    ap.add_argument("--out", type=Path, default=ROOT / "game_data")
    a = ap.parse_args()
    if bool(a.checkout) == bool(a.bundle):
        ap.error("give --from or --bundle")
    if a.bundle:
        anonymize(a.bundle, a.out)
    else:
        with tempfile.TemporaryDirectory() as tmp:
            subprocess.run([sys.executable, "-B", str(a.checkout / "tools/recomp/recomp.py"),
                            "--write-bundle", tmp], check=True, cwd=a.checkout)
            anonymize(Path(tmp), a.out)
    print("%s written" % (a.out / "funcs9.txt"))


if __name__ == "__main__":
    main()
