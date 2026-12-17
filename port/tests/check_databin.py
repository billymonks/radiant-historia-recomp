#!/usr/bin/env python3
"""Checks the port's Data.bin reader against tools/databin.py: same offset and size for every name.

    python port/tests/check_databin.py <databin_list executable> <Data dir>
"""
from __future__ import annotations

import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import databin  # noqa: E402


def main() -> int:
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    exe, src = sys.argv[1], Path(sys.argv[2])

    found, missing, _ = databin.resolve(src)
    want = {n: (o, s) for n, o, s in found}

    out = subprocess.run([exe, str(src)], check=True, stdout=subprocess.PIPE).stdout
    got: dict[str, tuple[int, int]] = {}
    got_missing: list[str] = []
    for line in out.decode("latin-1").splitlines():
        if line.startswith("UNRESOLVED "):
            got_missing.append(line[len("UNRESOLVED "):])
        else:
            got[line[19:]] = (int(line[0:8], 16), int(line[9:17]))

    errors = 0
    for name, ref in want.items():
        if got.get(name) != ref:
            errors += 1
            if errors <= 20:
                print(f"MISMATCH {name}: python {ref} port {got.get(name)}")
    extra = set(got) - set(want)
    for name in sorted(extra)[:20]:
        print(f"EXTRA (port resolved, python did not): {name}")
    if sorted(got_missing) != sorted(missing):
        print(f"unresolved sets differ: python {len(missing)} port {len(got_missing)}")
        errors += 1
    errors += len(extra)

    print(f"names checked: {len(want)} resolved + {len(missing)} unresolved; errors: {errors}")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
