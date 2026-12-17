"""Finds how far one recorded mix (RH_SNDRAW) is shifted against another.

    python -I tools/dc_measure/mix_align.py REF.raw RUN.raw [RUN2.raw ...] [--first FRAME] [--base FRAME]

Every fifth frame from --first (115), two frames of RUN are searched for in REF within 6,000
samples. Prints the best offset: 0 is in step, -1536 is 1,536 samples late. * means more than 5%
of the energy does not match. --base is the save state's frame number, for the labels (27700).
"""
import sys

import numpy as np
from numpy.lib.stride_tricks import sliding_window_view

FRAME = 547  # samples a frame at 32,728 Hz


def load(path):
    return np.fromfile(path, dtype=np.int16).reshape(-1, 2).astype(np.float64).mean(1)


def main(argv):
    first, base, paths = 115, 27700, []
    it = iter(argv)
    for a in it:
        if a == "--first":
            first = int(next(it))
        elif a == "--base":
            base = int(next(it))
        else:
            paths.append(a)
    if len(paths) < 2:
        print(__doc__)
        return 1
    ref = load(paths[0])
    for path in paths[1:]:
        run = load(path)
        frames = len(run) // FRAME
        out = []
        for f in range(first, frames - 2, 5):
            s = f * FRAME
            blk = run[s:s + 2 * FRAME]
            if np.abs(blk).sum() < 1e3:
                out.append("    .")
                continue
            lo = max(0, s - 6000)
            hi = min(len(ref) - len(blk), s + 6000)
            if hi < lo:
                break
            err = ((sliding_window_view(ref[lo:hi + len(blk)], len(blk)) - blk) ** 2).sum(1)
            i = int(err.argmin())
            rel = err[i] / max((blk ** 2).sum(), 1)
            out.append(f"{lo + i - s:5d}{'*' if rel > 0.05 else ' '}")
        print(path)
        for i in range(0, len(out), 10):
            print(f"  {base + first + i * 5}: " + " ".join(out[i:i + 10]))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
