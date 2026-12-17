#!/usr/bin/env python3
"""Records the tv layout's frames in a set of runs, or compares two recordings.

    python port/tests/tv_compare.py record RH_PC ROM OUT [--states DIR] [--only NAME,...] [--jobs N]
    python port/tests/tv_compare.py compare A B

record: loads each DIR/*.state or plays a script from boot, and saves a screenshot every few
frames, in 4:3 and wide. compare: every screenshot must be the same.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import filecmp
import os
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
FIXED_TIME = "1764644400"
SCRIPTS = ROOT / "port/tests/scripts"
LOADED = re.compile(r"save state: loaded .* \(frame (\d+)\)")

# (name, script, frames to run, screenshot interval). Every state of --states runs STATE_FRAMES
# frames, with a screenshot every STATE_EVERY.
STATE_FRAMES, STATE_EVERY = 900, 30
SCRIPTED = [
    ("new_game", "new_game.txt", 4200, 30),
    ("first_battle", "first_battle_recorded.txt", 33400, 100),
    ("shop_buy", "shop_buy.txt", 6000, 30),
]
ASPECTS = [("43", ["--aspect", "4:3"]), ("169", ["--aspect", "16:9", "--ui", "expanded"]),
           ("219", ["--aspect", "21:9", "--ui", "standard"])]


def cases(states_dir: Path):
    for path in sorted(states_dir.glob("*.state")):
        for an, aargs in ASPECTS:
            yield ("%s_%s" % (path.stem, an), ["--load-state", str(path)], STATE_FRAMES, STATE_EVERY, aargs)
    for name, script, n, every in SCRIPTED:
        for an, aargs in ASPECTS[:2]:
            yield ("%s_%s" % (name, an), ["--script", str(SCRIPTS / script)], n, every, aargs)


def run_case(exe: str, rom: str, out: Path, case) -> str:
    name, src, n, every, aargs = case
    d = out / name
    d.mkdir(parents=True, exist_ok=True)
    for f in d.glob("*"):
        f.unlink()
    cfg = d / "empty.cfg"
    cfg.write_text("")
    env = dict(os.environ, RH_FIXED_TIME=FIXED_TIME)
    if os.environ.get("RH_COVERAGE_EACH"):  # a trace build: each case's functions in its folder
        env["RH_COVERAGE"] = str(d / "cover.txt")
    base = [exe, "--config", str(cfg), "--rom", rom, "--save", str(d / "rh.sav"), "--layout", "tv",
            "--renderer", "software", "--fast"] + aargs + src
    start = 0
    if src[0] == "--load-state":
        p = subprocess.run(base + ["--run-frames", "1"], env=env, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, text=True)
        m = LOADED.search(p.stdout)
        if not m:
            return "%s: no frame in the state's load: %s" % (name, p.stdout[-500:])
        start = int(m.group(1))
        (d / "rh.sav").unlink(missing_ok=True)
    p = subprocess.run(base + ["--run-frames", str(start + n), "--shot", str(d / "s"), "--shot-every", str(every),
                               "--shot-from", str(start)],
                       env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    (d / "log.txt").write_text(p.stdout)
    shots = len(list(d.glob("s_*.bmp")))
    return "%s: exit %d, %d screenshots" % (name, p.returncode, shots)


def record(a):
    out = Path(a.out)
    todo = [c for c in cases(Path(a.states)) if not a.only or c[0] in a.only.split(",")
            or c[0].rsplit("_", 1)[0] in a.only.split(",")]
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        for line in ex.map(lambda c: run_case(str(Path(a.rh_pc).resolve()), str(Path(a.rom).resolve()), out, c), todo):
            print(line, flush=True)


def compare(a):
    A, B = Path(a.a), Path(a.b)
    bad = total = 0
    for d in sorted(p for p in A.iterdir() if p.is_dir()):
        names = sorted(f.name for f in d.glob("s_*.bmp"))
        other = B / d.name
        diff = [n for n in names if not (other / n).exists() or not filecmp.cmp(d / n, other / n, shallow=False)]
        missing = sorted(set(f.name for f in other.glob("s_*.bmp")) - set(names)) if other.exists() else ["(no case)"]
        total += len(names)
        if diff or missing:
            bad += 1
            print("%-16s %d of %d differ%s: %s" % (d.name, len(diff), len(names),
                                                   (", %d only in B" % len(missing)) if missing else "",
                                                   " ".join(diff[:6])))
        else:
            print("%-16s %d same" % (d.name, len(names)))
    print("%d screenshots, %s" % (total, "all the same" if not bad else "%d cases differ" % bad))
    return 1 if bad else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("record")
    r.add_argument("rh_pc")
    r.add_argument("rom")
    r.add_argument("out")
    r.add_argument("--states", default=str(ROOT / "build/dcscenes"))
    r.add_argument("--only", default="")
    r.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) // 2))
    c = sub.add_parser("compare")
    c.add_argument("a")
    c.add_argument("b")
    a = ap.parse_args()
    if a.cmd == "record":
        record(a)
    else:
        sys.exit(compare(a))


if __name__ == "__main__":
    main()
