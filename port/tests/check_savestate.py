#!/usr/bin/env python3
"""Checks that save states resume the game exactly.

    python port/tests/check_savestate.py RH_PC ROM [--script FILE] [--at F1,F2,...]
                                         [--to FRAME] [--every N] [--work DIR]

One run plays the script to --to and saves a state at each frame of --at. Then each state is
loaded and played to --to. Screenshots (every --every frames) and instruction counts must be the
same. The default is the first battle (scripts/first_battle_recorded.txt).
"""
from __future__ import annotations

import argparse
import filecmp
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
FIXED_TIME = "1764644400"  # the time first_battle_recorded.txt was recorded with
SAVED = re.compile(r"save state: wrote (\S+) at frame (\d+)")
INSTRS = re.compile(r"^frame (\d+): arm9 (\d+) instrs .* arm7 (\d+) at", re.M)


def run(exe: str, args: list[str], cwd: Path) -> str:
    env = dict(os.environ, RH_FIXED_TIME=FIXED_TIME)
    p = subprocess.run([exe] + args, cwd=cwd, env=env, stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, text=True)
    if p.returncode != 0:
        sys.stdout.write(p.stdout[-4000:])
        raise SystemExit("rh_pc failed (%d): %s" % (p.returncode, " ".join(args)))
    return p.stdout


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("rh_pc")
    ap.add_argument("rom")
    ap.add_argument("--script", default=str(ROOT / "port/tests/scripts/first_battle_recorded.txt"))
    ap.add_argument("--at", default="29500,31000,32500", help="frames to save states at")
    ap.add_argument("--to", type=int, default=33400, help="last frame of every run")
    ap.add_argument("--every", type=int, default=50, help="screenshot interval")
    ap.add_argument("--work", default=None, help="work directory (default: build/savestate_test)")
    a = ap.parse_args()

    exe = str(Path(a.rh_pc).resolve())
    rom = str(Path(a.rom).resolve())
    script = str(Path(a.script).resolve())
    at = sorted(int(x) for x in a.at.split(","))
    work = Path(a.work) if a.work else ROOT / "build/savestate_test"
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    common = ["--rom", rom, "--fast", "1", "--script", script, "--run-frames", str(a.to),
              "--shot-every", str(a.every), "--shot-from", str(at[0])]

    args = common + ["--save", "full.sav", "--shot", "full"]
    for f in at:
        args += ["--save-state-at", str(f), "at%d.state" % f]
    print("continuous run to frame %d, states at %s" % (a.to, ", ".join(map(str, at))))
    out = run(exe, args, work)
    saved = {int(m.group(2)): m.group(1) for m in SAVED.finditer(out)}
    want = {int(m.group(1)): m.groups()[1:] for m in INSTRS.finditer(out)}
    if len(saved) != len(at):
        print(out[-4000:])
        print("FAIL: expected %d states, got %d" % (len(at), len(saved)))
        return 1

    failures = 0
    for frame, state in sorted(saved.items()):
        prefix = "from%d" % frame
        out = run(exe, common + ["--save", prefix + ".sav", "--shot", prefix, "--load-state", state], work)
        got = {int(m.group(1)): m.groups()[1:] for m in INSTRS.finditer(out)}
        shots = sorted(p.name for p in work.glob("full_*.bmp") if int(p.stem.split("_")[1]) >= frame)
        bad = [s for s in shots
               if not (work / s.replace("full_", prefix + "_")).exists()
               or not filecmp.cmp(work / s, work / s.replace("full_", prefix + "_"), shallow=False)]
        badInstrs = [f for f in want if f > frame and got.get(f) != want[f]]
        ok = shots and not bad and not badInstrs
        print("state at frame %d: %d screenshots %s, instruction counts %s" % (
            frame, len(shots), "identical" if not bad else "DIFFER from %s" % bad[0],
            "identical" if not badInstrs else "DIFFER at frame %d" % badInstrs[0]))
        if not ok:
            failures += 1
    print("PASS" if not failures else "FAIL")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
