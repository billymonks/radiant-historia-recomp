#!/usr/bin/env python3
"""Names the functions in a Dreamcast sampling profile (port/dc/dc_sample.c, RH_SAMPLE).

Usage: dc_profile.py LOG SYMBOLS [TOP]
  LOG      the serial console of the run ("sample pc ADDR N" lines)
  SYMBOLS  `sh-elf-nm -n --defined-only build/dc/rh-dc.elf` output
Prints the functions the SH-4 was in, and the ones it would return to (PR).
"""
import bisect
import re
import sys


def load_symbols(path):
    addrs, names = [], []
    for line in open(path, errors="replace"):
        parts = line.split()
        if len(parts) >= 3 and parts[1] in "tTwW":
            addrs.append(int(parts[0], 16))
            names.append(parts[2])
    return addrs, names


def name_of(addrs, names, a):
    i = bisect.bisect_right(addrs, a) - 1
    return names[i] if i >= 0 else "?"


def main():
    log, syms = sys.argv[1], sys.argv[2]
    top = int(sys.argv[3]) if len(sys.argv) > 3 else 40
    addrs, names = load_symbols(syms)
    pc, pr, total, header = {}, {}, 0, ""
    for line in open(log, errors="replace"):
        m = re.match(r"sample (pc|pr) ([0-9a-f]+) (\d+)", line)
        if m:
            table = pc if m.group(1) == "pc" else pr
            fn = name_of(addrs, names, int(m.group(2), 16))
            table[fn] = table.get(fn, 0) + int(m.group(3))
        elif line.startswith("sample begin"):
            header = line.strip()
    total = sum(pc.values()) or 1
    print(header)
    for title, table in (("self", pc), ("return address (callers of leaves)", pr)):
        print(f"\n{title}:")
        for fn, n in sorted(table.items(), key=lambda kv: -kv[1])[:top]:
            print(f"  {100.0 * n / total:5.1f}%  {n:6d}  {fn}")


if __name__ == "__main__" and sys.argv[1:2] not in (["--lines"], ["--addrs"], ["--callers"]):
    main()


def lines_main():
    """dc_profile.py --lines LOG ADDR2LINE_OUT: per source line, from `addrs` and their lines.

    Step 1: dc_profile.py --addrs LOG > addrs.txt (the sampled addresses, most hit first)
    Step 2: sh-elf-addr2line -f -i -e build/dc/rh-dc.elf < addrs.txt > lines.txt (in the container)
    Step 3: dc_profile.py --lines LOG lines.txt
    """
    log, out = sys.argv[2], sys.argv[3]
    counts = {}
    for line in open(log, errors="replace"):
        m = re.match(r"sample pc ([0-9a-f]+) (\d+)", line)
        if m:
            counts[int(m.group(1), 16)] = int(m.group(2))
    total = sum(counts.values()) or 1
    addrs = [a for a, _ in sorted(counts.items(), key=lambda kv: -kv[1])][:3000]
    # addr2line -f -i prints pairs of lines (function, file:line) for each address, innermost
    # first, with no separator. With -a the address comes before each group.
    per_line, cur = {}, None
    rows = [l.rstrip("\n") for l in open(out, errors="replace")]
    i = 0
    while i < len(rows):
        r = rows[i]
        if r.startswith("0x"):
            cur = int(r, 16)
            i += 1
            first = True
            while i + 1 < len(rows) and not rows[i].startswith("0x"):
                fn, loc = rows[i], rows[i + 1]
                if first and cur in counts:
                    loc = re.sub(r".*/(port|tv)/", r"\1/", loc).split(" ")[0]
                    key = f"{loc} ({fn})"
                    per_line[key] = per_line.get(key, 0) + counts[cur]
                    first = False
                i += 2
        else:
            i += 1
    top = int(sys.argv[4]) if len(sys.argv) > 4 else 60
    for key, n in sorted(per_line.items(), key=lambda kv: -kv[1])[:top]:
        print(f"  {100.0 * n / total:5.1f}%  {key}")


def addrs_main():
    counts = {}
    for line in open(sys.argv[2], errors="replace"):
        m = re.match(r"sample pc ([0-9a-f]+) (\d+)", line)
        if m:
            counts[m.group(1)] = int(m.group(2))
    for a, _ in sorted(counts.items(), key=lambda kv: -kv[1])[:3000]:
        print("0x" + a)


def callers_main():
    """dc_profile.py --callers LOG SYMBOLS FUNC...: where the named functions were called from
    ("sample pair PC PR N" lines: the return address of each sample taken in them)."""
    log, syms, want = sys.argv[2], sys.argv[3], set(sys.argv[4:])
    addrs, names = load_symbols(syms)
    per, total = {}, 0
    for line in open(log, errors="replace"):
        m = re.match(r"sample pair ([0-9a-f]+) ([0-9a-f]+) (\d+)", line)
        if not m:
            continue
        fn = name_of(addrs, names, int(m.group(1), 16))
        if fn not in want:
            continue
        n = int(m.group(3))
        key = (fn, name_of(addrs, names, int(m.group(2), 16)))
        per[key] = per.get(key, 0) + n
        total += n
    for (fn, caller), n in sorted(per.items(), key=lambda kv: -kv[1])[:60]:
        print(f"  {n:6d}  {fn} <- {caller}")


if __name__ == "__main__" and sys.argv[1:2] == ["--callers"]:
    callers_main()
if __name__ == "__main__" and sys.argv[1:2] == ["--lines"]:
    lines_main()
if __name__ == "__main__" and sys.argv[1:2] == ["--addrs"]:
    addrs_main()
