#!/usr/bin/env python3
"""Checks rh_pc's frame rate interpolation: compares pictures at 60 fps with the game's own frames.

    python port/tests/check_framerate.py RH_PC ROM [STATE[:KIND[:SCRIPT]] ...]
                                         [--frames N] [--seed N] [--aspect A] [--work DIR]
                                         [--api opengl|vulkan|direct3d]
                                         [--keep]

Each state is run twice with the same presses, at frame_rate 0 and 60. Without a SCRIPT the
presses are random (--seed). Then, going by what the runtime says of each frame (RH_IPLOG):

- Not interpolated: the picture equals the reference's of the same frame or the next.
- Interpolated: pixels with nothing moving within --radius stay the same, and every color is one
  the reference has nearby.

KIND `menu`: no frame may be interpolated. Default: `any`.

Without states it uses the checkout's (build/dcscenes/scene1-9.state and rh*.state).

When the whole picture scrolls only colors are checked, so a polygon slightly out of place can
pass.
"""
from __future__ import annotations

import argparse
import os
import random
import re
import shutil
import subprocess
import sys
import zlib
from pathlib import Path

import numpy as np
from PIL import Image

ROOT = Path(__file__).resolve().parents[2]
LOADED = re.compile(r"save state: loaded .* \(frame (\d+)\)")
IPLOG = re.compile(r"^interp frame (\d+): frames (interpolated|as they are)", re.M)
KEYS = ["up", "down", "left", "right", "a", "b", "x", "y", "l", "r"]
WINDOW = 5      # reference frames a picture is held against: its own and the four before
SAME = 2        # colour steps two pictures of the same thing may differ by
RANGE = 40      # ... a colour may lie outside the reference's range (filtering, blending)
LIMIT = 40      # pixels of a picture that may break a rule (single texels at edges)
EXTRA = []      # more arguments for rh_pc (--api)


def run(exe, rom, state, script, first, last, rate, aspect, cwd):
    cwd.mkdir(parents=True, exist_ok=True)
    args = [exe, "--rom", str(rom), "--load-state", str(state), "--save", "scratch.sav", "--fast", "1",
            "--layout", "tv", "--aspect", aspect, "--renderer", "hardware", "--frame-rate", str(rate),
            "--run-frames", str(last), "--shot", "f", "--shot-every", "1"]
    args += EXTRA
    if script:
        args += ["--script", str(script)]
    env = dict(os.environ, RH_IPLOG="1000000", RH_FIXED_TIME="1764644400")
    p = subprocess.run(args, cwd=cwd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if p.returncode != 0:
        sys.stdout.write(p.stdout[-3000:])
        raise SystemExit("rh_pc failed (%d) on %s" % (p.returncode, state))
    return p.stdout


def state_frame(exe, rom, state, cwd):
    cwd.mkdir(parents=True, exist_ok=True)
    p = subprocess.run([exe, "--rom", str(rom), "--load-state", str(state), "--save", "scratch.sav", "--fast", "1",
                        "--renderer", "software", "--run-frames", "1"],
                       cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    m = LOADED.search(p.stdout)
    if not m:
        sys.stdout.write(p.stdout[-3000:])
        raise SystemExit("no frame for %s" % state)
    return int(m.group(1))


def random_script(path, first, last, seed):
    """Random presses: 3 frames long, one every 20 to 45 frames, from frame 30 on."""
    rnd = random.Random(seed)
    lines = []
    f = first + 30
    while f < last - 10:
        lines.append("%d %d %s" % (f, f + 2, rnd.choice(KEYS)))
        f += rnd.randint(20, 45)
    path.write_text("\n".join(lines) + "\n")


def shifted_script(src, dst, first):
    """Moves a script written from frame 0 to the state's frame."""
    out = []
    for line in Path(src).read_text().splitlines():
        t = line.split()
        if len(t) >= 3 and t[0].isdigit():
            t[0] = str(int(t[0]) + first)
            t[1] = str(int(t[1]) + first)
            out.append(" ".join(t))
    dst.write_text("\n".join(out) + "\n")


def load(d, frame):
    return np.asarray(Image.open(d / ("f_%06d.bmp" % frame)).convert("RGB")).astype(np.int16)


BLOCK = 8       # the neighbourhoods are taken in blocks of this many pixels


def spread(a, radius, lo):
    """Each channel's minimum (lo) or maximum within `radius`, in steps of BLOCK pixels."""
    f = np.minimum if lo else np.maximum
    h, w = a.shape[:2]
    c = a.reshape(h, w, -1)
    c = np.pad(c, ((0, -h % BLOCK), (0, -w % BLOCK), (0, 0)), mode="edge")
    H, W = c.shape[0] // BLOCK, c.shape[1] // BLOCK
    c = c.reshape(H, BLOCK, W, BLOCK, -1)
    c = (c.min(axis=(1, 3)) if lo else c.max(axis=(1, 3)))
    k = -(-radius // BLOCK)
    for axis in (0, 1):
        pad = [(0, 0)] * 3
        pad[axis] = (k, k)
        q = np.pad(c, pad, mode="edge")
        n = c.shape[axis]
        out = c
        for i in range(2 * k + 1):
            out = f(out, q.take(range(i, i + n), axis=axis))
        c = out
    c = c.repeat(BLOCK, axis=0).repeat(BLOCK, axis=1)[:h, :w]
    return c.reshape(a.shape)


def interpolated_frames(log, first, last):
    """Maps each frame of the runtime's log to True while its frames are interpolated."""
    on = {}
    cur = False
    marks = {int(f): k == "interpolated" for f, k in IPLOG.findall(log)}
    for f in sorted(marks):
        if f < first:
            cur = marks[f]
    for f in range(first, last + 1):
        if f in marks:
            cur = marks[f]
        on[f] = cur
    return on


def check(name, kind, ref_dir, ip_dir, log, first, last, radius):
    lerp = interpolated_frames(log, first, last)
    bad = []
    refs = {}
    counts = {"as they are": 0, "interpolated": 0}
    for t in range(first + WINDOW, last - 1):
        # The reference frames a picture is compared with: the same frame, the four before and
        # the one after. A list that is not interpolated is shown as soon as it is rendered, a
        # frame before the game shows it.
        for k in range(-1, WINDOW):
            if t - k not in refs:
                refs[t - k] = load(ref_dir, t - k)
        refs.pop(t - WINDOW, None)
        m = load(ip_dir, t)
        r = refs[t]
        if m.shape != r.shape:
            raise SystemExit("%s: pictures of different sizes" % name)
        # A list rendered at frame t moves from the places of the one before from t on, so the
        # picture of frame t is interpolated if the runtime was interpolating at the frame
        # before, at t or after it.
        on = lerp[t - 1] or lerp[t] or lerp[t + 1]
        if not on:
            counts["as they are"] += 1
            n = min(int((np.abs(m - x).max(axis=2) > SAME).sum()) for x in (r, refs[t + 1]))
            if n > 0:
                bad.append((t, "not interpolated, and not the game's frame", n))
            continue
        counts["interpolated"] += 1
        if kind == "menu":
            bad.append((t, "a menu's frame interpolated", m.shape[0] * m.shape[1]))
            continue
        stack = np.stack([refs[t - k] for k in range(-1, WINDOW)])
        lo, hi = stack.min(axis=0), stack.max(axis=0)
        still = spread(((hi - lo).max(axis=2) == 0).astype(np.int16), radius, True) > 0
        moved = (np.abs(m - r).max(axis=2) > SAME) & still
        lo, hi = spread(lo, radius, True), spread(hi, radius, False)
        out = ((m < lo - RANGE) | (m > hi + RANGE)).any(axis=2)
        n1, n2 = int(moved.sum()), int(out.sum())
        if n1 > LIMIT:
            bad.append((t, "something drawn where nothing moved", n1))
        if n2 > LIMIT:
            bad.append((t, "a colour its surroundings do not have", n2))
    print("%-28s %-5s %4d frames as they are, %4d interpolated: %s" %
          (name, kind, counts["as they are"], counts["interpolated"],
           "ok" if not bad else "%d FAILED" % len(bad)), flush=True)
    for t, why, n in bad[:12]:
        print("    frame %d: %s (%d pixels)" % (t, why, n))
    if len(bad) > 12:
        print("    ... and %d more" % (len(bad) - 12))
    return not bad


def default_states():
    out = []
    for p in sorted((ROOT / "build/dcscenes").glob("scene*.state")) + sorted(ROOT.glob("rh*.state")):
        if p.name == "scene8.state":
            out.append("%s:menu:%s" % (p, ROOT / "port/tests/scripts/shop_buy.txt"))
        out.append(str(p))
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("exe")
    ap.add_argument("rom")
    ap.add_argument("states", nargs="*")
    ap.add_argument("--frames", type=int, default=600)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--aspect", default="4:3")
    ap.add_argument("--radius", type=int, default=40, help="pixels of the picture (default 40)")
    ap.add_argument("--work", default=str(ROOT / "build/framerate_check"))
    ap.add_argument("--api", help="the hardware renderer's API: opengl, vulkan or direct3d")
    ap.add_argument("--keep", action="store_true", help="keep the failed states' pictures")
    a = ap.parse_args()
    if a.api:
        EXTRA.extend(["--api", a.api])
    exe = str(Path(a.exe).resolve())
    rom = Path(a.rom).resolve()
    work = Path(a.work)
    ok = True
    for i, spec in enumerate(a.states or default_states()):
        # STATE[:KIND[:SCRIPT]], where the paths may have drive letters
        m = re.match(r"^(.*?\.state)(?::(menu|any))?(?::(.*))?$", spec)
        if not m:
            raise SystemExit("not STATE[:KIND[:SCRIPT]]: %s" % spec)
        state, kind, script = Path(m.group(1)).resolve(), m.group(2) or "any", m.group(3)
        d = work / ("%02d" % i)
        shutil.rmtree(d, ignore_errors=True)
        first = state_frame(exe, rom, state, d)
        last = first + a.frames
        sc = d / "script.txt"
        if script:
            shifted_script(script, sc, first)
        else:
            random_script(sc, first, last, a.seed + zlib.crc32(state.stem.encode()))
        run(exe, rom, state, sc, first, last, 0, a.aspect, d / "ref")
        log = run(exe, rom, state, sc, first, last, 60, a.aspect, d / "ip")
        name = state.stem + (" (script)" if script else "")
        good = check(name, kind, d / "ref", d / "ip", log, first, last, a.radius)
        ok = ok and good
        if good or not a.keep:
            shutil.rmtree(d, ignore_errors=True)
    print("frame rate check: %s" % ("passed" if ok else "FAILED"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
