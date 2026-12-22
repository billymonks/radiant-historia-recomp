#!/usr/bin/env python3
"""Translates the game's ARM9 and ARM7 code to C. See docs/pc_runtime.md.

    python tools/recomp/recomp.py [--rom baserom.nds] [--out build/recomp]

The function list and the tv layer's hooks come from game_data/, or with --bundle from a
release's folder (--write-bundle DIR makes one). The output comes from the game's code, so never
commit it.
"""
from __future__ import annotations

import argparse
import os
import re
import struct
import sys
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(1, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))  # blz.py (beside it in a release)
import armgen  # noqa: E402
from armgen import (FLAG_ENTRY, FLAG_RET, FLAG_STATS, FLAG_VIOLATIONS, HOST_HOOKS, PATCHES, V_ALL,  # noqa: E402
                    V_IN, V_IND_IN, V_RET,
                    V_TAIL, V_TAKEN, V_THRU,
                    FuncGen, Image, block_helpers)

_HERE = Path(__file__).resolve()
ROOT = _HERE.parents[2] if len(_HERE.parents) > 2 else _HERE.parent  # (the checkout; a release has none)
EXTRACT = ROOT / "extract/usa"
CONFIG = ROOT / "config/usa/arm9"
FUNC_RE = re.compile(r"^(\S+) kind:function\((\w+),size=(0x[0-9a-f]+)[^)]*\) addr:(0x[0-9a-f]+)")

FUNCS_PER_FILE = 150

ROM = None  # --rom: the cartridge image the code is read from, instead of extract/usa
BUNDLE = None  # --bundle: a release's folder (write_bundle), instead of config/usa and game_data
GAME_DATA = ROOT / "game_data"  # the bundle a checkout without config/usa uses
DEFAULT_ROM = ROOT / "baserom.nds"  # the ROM a checkout without extract/usa uses
ARM9_PARAMS_END = bytes.fromhex("2106c0de")  # the word after the ARM9's module parameters
CODE_SHA1 = "b3fa9c1e60ca67904dddcdf6d24513ad6735f480"  # the USA dump's ARM9 and ARM7 as stored


class Progress:
    """Prints "@progress PERMILLE TEXT" lines on stdout for a program showing a progress bar
    (build_game.py). A stage is a share of the whole, and step(done, total) moves within it.
    Silent unless switched on."""

    def __init__(self):
        self.on = False
        self.base, self.span = 0.0, 1.0  # the part of the bar this translation is (build_game.py)
        self.lo, self.hi, self.text, self.last = 0.0, 0.0, "", -1

    def stage(self, share, text):
        self.lo, self.hi, self.text = self.hi, min(1.0, self.hi + share), text
        self.step(0, 1)

    def step(self, done, total):
        v = self.lo + (self.hi - self.lo) * (done / total if total else 1.0)
        v = int(1000 * (self.base + self.span * v))
        if self.on and v != self.last:
            self.last = v
            sys.stdout.write("@progress %d %s\n" % (v, self.text))
            sys.stdout.flush()


PROGRESS = Progress()


def rom_code(path):
    """The game's code straight from a cartridge image, as dsd extracts it: the ARM9
    decompressed and without its autoload blocks, the ITCM block, and the ARM7. Also the
    SHA-1 of the ARM9 and ARM7 as the image stores them."""
    import hashlib
    import blz
    rom = Path(path).read_bytes()
    if len(rom) < 0x4000 or rom[0x0C:0x10] != b"BRJE":
        sys.exit("%s is not Radiant Historia (USA): its game code is not BRJE" % path)
    a9_off, _, a9_base, a9_size = struct.unpack_from("<IIII", rom, 0x20)
    a7_off, _, _, a7_size = struct.unpack_from("<IIII", rom, 0x30)
    raw, arm7 = rom[a9_off:a9_off + a9_size], rom[a7_off:a7_off + a7_size]
    sha = hashlib.sha1(raw + arm7).hexdigest()
    # the module parameters: autoload list start and end, autoload data start, bss start and
    # end, the end of the compressed image (0: not compressed), the SDK version, then the mark
    at = raw.find(ARM9_PARAMS_END)
    if at < 0x1C or at % 4:
        sys.exit("%s: no ARM9 module parameters" % path)
    params = at - 0x1C
    ls, le, src, _, _, comp_end = struct.unpack_from("<6I", raw, params)
    arm9 = raw
    if comp_end:
        arm9 = bytearray(blz.decompress(raw[:comp_end - a9_base]))
        arm9[params + 0x14:params + 0x18] = bytes(4)  # as dsd leaves it: decompressed
        arm9 = bytes(arm9)
    itcm = None
    p, at = ls - a9_base, src - a9_base
    while p < le - a9_base:
        dst, size, _ = struct.unpack_from("<III", arm9, p)
        if dst == 0x01FF8000:
            itcm = arm9[at:at + size]
        at += size
        p += 12
    if itcm is None:
        sys.exit("%s: no ITCM block in the ARM9's autoload list" % path)
    return arm9[:src - a9_base], itcm, arm7, sha


def rom_parts():
    if not hasattr(rom_parts, "got"):
        rom_parts.got = rom_code(ROM)
    return rom_parts.got


def load_dsd_funcs(path):
    out = []
    for line in path.read_text().splitlines():
        m = FUNC_RE.match(line)
        if m:
            out.append((int(m.group(4), 16), m.group(2) == "thumb", int(m.group(3), 16), m.group(1)))
    return out


def repo_funcs9():
    """The ARM9's functions (address, thumb, size or None, name) from the symbol tables."""
    funcs = load_dsd_funcs(CONFIG / "symbols.txt") + load_dsd_funcs(CONFIG / "itcm/symbols.txt")
    extra = ROOT / "tools/recomp/arm9_extra.txt"
    if extra.exists():
        for line in extra.read_text().splitlines():
            f = line.split("#")[0].split()
            if len(f) >= 2:
                funcs.append((int(f[0], 16), f[1] == "thumb", None, "func_%s" % f[0][2:].lower()))
    return funcs


def arm9_setup():
    if ROM:
        arm9, itcm = rom_parts()[:2]
    else:
        arm9 = (EXTRACT / "arm9/arm9.bin").read_bytes()
        itcm = (EXTRACT / "arm9/itcm.bin").read_bytes()
    img = Image([(0x02000000, arm9), (0x01FF8000, itcm)])
    if BUNDLE:
        funcs = []
        for line in (BUNDLE / "funcs9.txt").read_text().splitlines():
            f = line.split()
            funcs.append((int(f[0], 16), f[1] == "thumb", None if f[2] == "-" else int(f[2], 16), f[3]))
    else:
        funcs = repo_funcs9()
    return img, funcs


def load_hooks():
    """Reads hooks.txt, the places where the translated code calls the runtime's tv layer (port/tv,
    armgen.HOST_HOOKS, armgen.PATCHES). "hook ADDR" is a function whose entry asks it first.
    "patch ADDR EXIT..." is a place inside a function where it is asked, followed by the
    addresses where its answer may continue."""
    for line in ((BUNDLE or GAME_DATA) / "hooks.txt").read_text().splitlines():
        f = line.split("#")[0].split()
        if not f:
            continue
        try:
            at = [int(x, 16) for x in f[1:]]
        except ValueError:
            at = []
        if f[0] not in ("hook", "patch") or not at or (f[0] == "hook" and len(at) != 1):
            sys.exit("hooks.txt: expected hook ADDR or patch ADDR EXIT... in: %s" % line.strip())
        if f[0] == "hook":
            HOST_HOOKS.add((9, at[0]))
        else:
            PATCHES[(9, at[0])] = tuple(at[1:])


def load_variants(path):
    """variants.txt (game_data/variants.txt): {program code SHA-1: (name, [(func, at, size)])}, the
    cartridge images this translation covers besides the USA dump."""
    out, code = {}, None
    if not path.exists():
        return out
    for line in path.read_text().splitlines():
        f = line.split("#")[0].split()
        if not f:
            continue
        if f[0] == "code" and len(f) == 2:
            code = f[1].lower()
            out.setdefault(code, ["", []])
        elif code is None:
            sys.exit("variants.txt: a line before the first code: %s" % line.strip())
        elif f[0] == "name":
            out[code][0] = " ".join(f[1:])
        elif f[0] == "range" and len(f) == 4:
            out[code][1].append((int(f[1], 16), int(f[2], 16), int(f[3], 16)))
        else:
            sys.exit("variants.txt: expected code SHA1, name TEXT or range FUNC AT SIZE in: %s" % line.strip())
    return {k: (v[0], v[1]) for k, v in out.items()}


def variant_name(sha, bundle=None):
    """What variants.txt calls the image with that program code, or None for the USA dump."""
    v = load_variants(Path(bundle or BUNDLE or GAME_DATA) / "variants.txt").get(sha.lower())
    return v[0] if v else None


def load_variant():
    """Tells armgen what the function list does not say about this ROM's code: the code that
    belongs to a function but lies outside it (armgen.EXTRA_CODE). Nothing for the USA dump."""
    armgen.EXTRA_CODE.clear()
    if not ROM:
        return
    v = load_variants((BUNDLE or GAME_DATA) / "variants.txt").get(rom_parts()[3])
    for func, at, size in v[1] if v else ():
        armgen.EXTRA_CODE.setdefault((9, func), []).append((at, size))


def write_bundle(out):
    """Writes what a release needs beside the ROM to translate it (--bundle): the ARM9's function
    list, the tv layer's places (hooks.txt) and the patched images it covers (variants.txt). Only
    addresses and sizes, no game code."""
    out.mkdir(parents=True, exist_ok=True)
    if CONFIG.exists():  # a checkout with the symbol tables: the list from them
        lines = ["%08X %s %s %s" % (a, "thumb" if th else "arm", "-" if size is None else "%X" % size, name)
                 for a, th, size, name in sorted(repo_funcs9(), key=lambda f: (f[0], f[3]))]
        (out / "funcs9.txt").write_text("\n".join(lines) + "\n")
    else:
        (out / "funcs9.txt").write_bytes((GAME_DATA / "funcs9.txt").read_bytes())
    (out / "hooks.txt").write_bytes((GAME_DATA / "hooks.txt").read_bytes())
    (out / "variants.txt").write_bytes((GAME_DATA / "variants.txt").read_bytes())


def arm7_setup():
    d = rom_parts()[2] if ROM else (EXTRACT / "arm7/arm7.bin").read_bytes()
    base = 0x02380000

    def w(a):
        return struct.unpack_from("<I", d, a - base)[0]

    # module params: autoload list start/end, first autoload source
    params = 0x023802AC
    ls, le, src = w(params), w(params + 4), w(params + 8)
    parts = [(base, d[: src - base])]
    a = ls
    while a < le:
        dst, size = w(a), w(a + 4)
        parts.append((dst, d[src - base: src - base + size]))
        src += size
        a += 12
    return Image(parts), parts


def discover_arm7(img, parts, roots):
    """Recursive descent from roots plus prologue-checked pointers found in the images."""
    entries = {}
    for r, th in roots:
        entries[r & ~1] = th
    lo_hi = [(b, b + len(data)) for b, data in parts]

    def in_code(v):
        return any(lo <= v < hi for lo, hi in lo_hi)

    thumb_cands = set()
    arm_cands = set()
    # pointer candidates
    for b, data in parts:
        for off in range(0, len(data) - 3, 4):
            v = struct.unpack_from("<I", data, off)[0]
            if not in_code(v & ~1):
                continue
            if v & 1:
                thumb_cands.add(v - 1)
            elif (v & 3) == 0:
                ww = img.u32(v)
                if ww is not None and (ww & 0xFFFF4000) == 0xE92D4000:
                    entries.setdefault(v, False)
                elif ww is not None:
                    arm_cands.add(v)
    done = set()
    covered = set()

    def fixpoint():
        changed = True
        while changed:
            changed = False
            for e in sorted(entries):
                if e in done:
                    continue
                done.add(e)
                g = FuncGen(7, img, set(entries), lambda x: "R7_%08X" % x, e, entries[e])
                g.run()
                covered.update(g.insns.keys())
                for t, th in g.unknown_calls:
                    if t not in entries:
                        entries[t] = th
                        changed = True

    fixpoint()
    bad = ("undefined", "lone", "outside image", "label without code", "test op without S", "computed jump")
    for cnd, th in sorted([(x, True) for x in thumb_cands] + [(x, False) for x in arm_cands]):
        if cnd in entries or cnd in covered:
            continue
        g = FuncGen(7, img, set(entries), lambda x: "R7_%08X" % x, cnd, th)
        g.run()
        if any(k in p for p in g.problems for k in bad):
            continue
        if covered.intersection(g.insns.keys()):
            continue
        entries[cnd] = th
        covered.update(g.insns.keys())
    fixpoint()
    return entries


def load_only(paths):
    """Coverage lists (RH_COVERAGE, docs/dreamcast.md): lines "9 ADDR" / "7 ADDR"."""
    only = {9: set(), 7: set()}
    for path in paths:
        for line in Path(path).read_text().splitlines():
            f = line.split("#")[0].split()
            if len(f) >= 2 and f[0] in ("9", "7"):
                a = int(f[1], 16) & ~1
                if a not in only[int(f[0])]:
                    only[int(f[0])].add(a)
                    ONLY_RANK[(int(f[0]), a)] = len(ONLY_RANK)
    return only


# The position of each function in the coverage lists. Code is written in the lists' order, not by
# address, so adding a function at the end moves none of the others. On the Dreamcast moving code
# changes the speed (docs/dreamcast.md). Functions not listed (hooked and patched ones) go by
# address to r9x_NNN.c, linked after the listed ones.
ONLY_RANK = {}


def flag_sets(cpu, img, funcs):
    """Finds the functions that return flags to their callers or read the flags they are entered
    with (armgen.py FLAG_RET, FLAG_ENTRY), over all of the CPU's code. fuse_flags reports them one
    layer at a time, so it runs until none is left. A function that reads flags after a call through
    a pointer is not supported, and the translation stops there."""
    entries = set(a for a, _, _, _ in funcs)
    gens = []
    ROUNDS = 7  # as many as there are, or one fewer: the bar's share of the rounds assumes it
    for i, (addr, thumb, size, name) in enumerate(sorted(funcs)):
        g = FuncGen(cpu, img, entries, lambda x: "R%d_%08X" % (cpu, x), addr, thumb, addr + size if size else None)
        g.run()
        gens.append(g)
        PROGRESS.step(i + 1, len(funcs) * (1 + ROUNDS))
    V_ALL[0] = False  # each CPU's own (the ARM9's code is written out before the ARM7's is analysed)
    V_IND_IN[0] = False
    # the functions a pointer may reach: those whose address (bit 0 set for Thumb) is stored as
    # a word anywhere
    for base, data in img.parts:
        for off in range(0, len(data) - 3, 4):
            w = int.from_bytes(data[off:off + 4], "little")
            if (w & ~1) in entries:
                V_TAKEN.add((cpu, w & ~1))
    taken = [k for k in V_TAKEN if k[0] == cpu]
    rounds = 0
    while True:
        del FLAG_VIOLATIONS[:]
        before = (len(V_IN), len(V_RET), len(V_THRU), bool(V_ALL[0]), V_IND_IN[0])
        for i, g in enumerate(gens):
            g.fuse_flags(rewrite=False)
            if i % 64 == 0:
                PROGRESS.step(len(gens) * (1 + min(rounds, ROUNDS - 1)) + i, len(gens) * (1 + ROUNDS))
        if V_ALL[0]:
            V_RET.update(taken)
        V_IND_IN[0] = any(k in V_IN for k in taken)
        grew = True
        while grew:  # a function jumped to returns to its jumper's callers
            grew = False
            for c_, f, h in list(V_TAIL):
                if c_ == cpu and (cpu, f) in V_RET and (cpu, h) not in V_RET:
                    V_RET.add((cpu, h))
                    grew = True
        rounds += 1
        if not FLAG_VIOLATIONS and (len(V_IN), len(V_RET), len(V_THRU), bool(V_ALL[0]), V_IND_IN[0]) == before:
            break
        if os.environ.get("RECOMP_FLAGLOG"):
            for v in FLAG_VIOLATIONS:
                print("flags:", v[0], v[1], " ".join("%08X" % x if isinstance(x, int) and x > 15 else str(x) for x in v[2:]))
            print("flags: --")
        bad = [v for v in FLAG_VIOLATIONS if v[0] == "ret" and v[2] is None]
        if bad:
            sys.exit("flags read after a call through a pointer, at %s: armgen.py fuse_flags cannot leave flags out"
                     % ", ".join("%08X" % v[3] for v in bad[:20]))
        for v in FLAG_VIOLATIONS:
            if v[0] == "entry":
                FLAG_ENTRY[(v[1], v[2])] = FLAG_ENTRY.get((v[1], v[2]), 0) | v[3]
            else:
                FLAG_RET.add((v[1], v[2]))
    del FLAG_VIOLATIONS[:]
    print("flags: arm%d, V read on entry by %d functions, after a call by the callers of %d, %d reached by "
          "pointers%s (%d rounds)%s" % (
              cpu, sum(1 for k in V_IN if k[0] == cpu), sum(1 for k in V_RET if k[0] == cpu), len(taken),
              ", some of which read it" if V_IND_IN[0] else "", rounds,
              "; their returns keep V: %s" % V_ALL[0] if V_ALL[0] else ""))


def write_out(cpu, img, funcs, outdir, prefix, only=None):
    """only: the entries to translate (None: all). The others stay in the function table without code,
    and the runtime interprets them."""
    entries = set(a for a, _, _, _ in funcs)
    full_name = lambda x: "%s_%08X" % (prefix, x)  # noqa: E731
    if only is None:
        name_of = full_name
    else:
        name_of = lambda x: full_name(x) if x in only else None  # noqa: E731
    problems = []
    files = []
    funcs = sorted(funcs)
    table_funcs = funcs
    if only is not None:
        funcs = [f for f in funcs if f[0] in only]
        funcs.sort(key=lambda f: (ONLY_RANK.get((cpu, f[0]), len(ONLY_RANK)), f[0]))
    listed = [f for f in funcs if only is None or (cpu, f[0]) in ONLY_RANK]
    chunks = [("%s_%03d.c" % (prefix.lower(), i // FUNCS_PER_FILE), listed[i:i + FUNCS_PER_FILE])
              for i in range(0, len(listed), FUNCS_PER_FILE)]
    rest = [f for f in funcs if not (only is None or (cpu, f[0]) in ONLY_RANK)]
    chunks += [("%sx_%03d.c" % (prefix.lower(), i // FUNCS_PER_FILE), rest[i:i + FUNCS_PER_FILE])
               for i in range(0, len(rest), FUNCS_PER_FILE)]
    written = 0
    for fname, chunk in chunks:
        lines = ['#include "rt.h"', '#include "%s_decls.h"' % prefix.lower(), ""]
        for addr, thumb, size, name in chunk:
            written += 1
            PROGRESS.step(written, len(funcs))
            end = addr + size if size else None
            g = FuncGen(cpu, img, entries, name_of, addr, thumb, end)
            body = g.emit(full_name(addr))
            lines.append("/* %s (%s) */" % (name, "thumb" if thumb else "arm"))
            lines += body
            lines.append("")
            problems += ["%s %s" % (name, p) for p in g.problems]
        fn = outdir / fname
        text = "\n".join(lines) + "\n"
        if not fn.exists() or fn.read_text() != text:
            fn.write_text(text)
        files.append(fn.name)
    decls = ["#ifndef %s_DECLS_H" % prefix, "#define %s_DECLS_H" % prefix, '#include "rt.h"']
    decls += ["u32 %s(Cpu *c) RT_FN_ATTR;" % full_name(a) for a, _, _, _ in funcs]
    decls.append('#include "%s_blk.h"' % prefix.lower())
    decls.append("#endif")
    digit = prefix[1]
    (outdir / ("%s_blk.h" % prefix.lower())).write_text("\n".join(block_helpers(digit)) + "\n")
    (outdir / ("%s_blk.c" % prefix.lower())).write_text(
        '#include "rt.h"\n#define RT_BLK_DEFINE\n#include "%s_decls.h"\n' % prefix.lower())
    files.append("%s_blk.c" % prefix.lower())
    (outdir / ("%s_decls.h" % prefix.lower())).write_text("\n".join(decls) + "\n")
    tab = ['#include "rt.h"', '#include "%s_decls.h"' % prefix.lower(),
           "const RtFunc %s_funcs[] = {" % prefix.lower()]
    tab += ["    { 0x%08Xu, %s, \"%s\", %d }," % (a, name_of(a) or "NULL", n, 1 if th else 0)
            for a, th, _, n in table_funcs]
    tab.append("};")
    tab.append("const int %s_func_count = %d;" % (prefix.lower(), len(table_funcs)))
    (outdir / ("%s_table.c" % prefix.lower())).write_text("\n".join(tab) + "\n")
    (outdir / ("%s_problems.txt" % prefix.lower())).write_text("\n".join(problems) + "\n")
    for pat in ("%s_[0-9][0-9][0-9].c", "%sx_[0-9][0-9][0-9].c"):
        for stale in outdir.glob(pat % prefix.lower()):
            if stale.name not in files:
                stale.unlink()
    return files, problems, len(funcs)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=str(ROOT / "build/recomp"))
    ap.add_argument("--only", action="append", default=[], metavar="FILE",
                    help="translate only the functions in these coverage lists (RH_COVERAGE); the "
                         "rest are interpreted. The hooked and patched functions are always translated. For the "
                         "Dreamcast, whose RAM cannot hold all of the code")
    ap.add_argument("--rom", metavar="FILE",
                    help="read the code from this cartridge image (default: baserom.nds)")
    ap.add_argument("--bundle", metavar="DIR",
                    help="the function list and hooks of a release (--write-bundle) "
                         "(default: game_data)")
    ap.add_argument("--direct", metavar="FILE",
                    help="the ARM9's memory accesses as plain loads and stores, but for the instructions "
                         "listed in FILE (armgen.py DIRECT_KEEP): the Dreamcast's RT_DIRECT build")
    ap.add_argument("--write-bundle", metavar="DIR", help="write that folder (game_data's files), and stop")
    ap.add_argument("--progress", action="store_true", help='print "@progress PERMILLE TEXT" lines as it goes')
    a = ap.parse_args()
    if a.write_bundle:
        write_bundle(Path(a.write_bundle))
        return
    if a.direct:
        armgen.DIRECT_KEEP = set(int(ln.split("#")[0], 16) for ln in Path(a.direct).read_text().splitlines()
                                 if ln.split("#")[0].strip())
    translate(Path(a.out), a.rom, a.bundle, a.only, a.progress)


def translate(out, rom=None, bundle=None, only_files=(), progress=False):
    """Writes the whole translation to `out`. The progress bar's shares are typical stage times."""
    global ROM, BUNDLE
    ROM, BUNDLE = rom, Path(bundle) if bundle else None
    if hasattr(rom_parts, "got"):
        del rom_parts.got  # another ROM in the same run (build_game.py bundle --rom A --rom B)
    if not BUNDLE and not CONFIG.exists():
        BUNDLE = GAME_DATA
    if not ROM and not EXTRACT.exists():
        if not DEFAULT_ROM.exists():
            sys.exit("no ROM: put Radiant Historia (USA) at %s or pass --rom" % DEFAULT_ROM)
        ROM = str(DEFAULT_ROM)
    PROGRESS.on = progress
    only = load_only(only_files) if only_files else None
    out.mkdir(parents=True, exist_ok=True)

    img9, f9 = arm9_setup()
    load_hooks()
    load_variant()
    stale = out / "r9_tv_image.c"  # left by an older version
    if stale.exists():
        stale.unlink()
    # hooked and patched functions are always translated, because the interpreter does not call
    # the tv layer
    only9 = None
    if only is not None:
        only9 = only[9] | set(a for _, a in HOST_HOOKS)
        for _, site in PATCHES:
            only9 |= set(a for a, _, size, _ in f9 if size and a <= site < a + size)
    PROGRESS.stage(0.68, "Reading the game's code")
    flag_sets(9, img9, f9)
    PROGRESS.stage(0.21, "Translating the game's code")
    files9, p9, n9 = write_out(9, img9, f9, out, "R9", only9)
    print("arm9: %d functions (%d hooked, %d patched places), %d translated, %d files, %d problems" % (
        len(f9), len(HOST_HOOKS), len(PATCHES), n9, len(files9), len(p9)))

    img7, parts7 = arm7_setup()
    roots = [(0x02380000, False), (0x037F8000, False), (0x037FB94C, False)]
    extra = ROOT / "tools/recomp/arm7_extra.txt"
    if not BUNDLE and extra.exists():
        for line in extra.read_text().splitlines():
            f = line.split("#")[0].split()
            if len(f) >= 2:
                roots.append((int(f[0], 16), f[1] == "thumb"))
    ent7 = discover_arm7(img7, parts7, roots)
    f7 = [(a, th, None, "arm7_%08x" % a) for a, th in sorted(ent7.items())]
    PROGRESS.stage(0.09, "Reading the sound processor's code")
    flag_sets(7, img7, f7)
    PROGRESS.stage(0.02, "Translating the sound processor's code")
    files7, p7, n7 = write_out(7, img7, f7, out, "R7", only=None if only is None else only[7])
    print("arm7: %d functions, %d translated, %d files, %d problems" % (len(f7), n7, len(files7), len(p7)))
    print("flags: %d compares, %d without N, Z and C worked out (%d of them keep V), %d tests from a compare's "
          "operands" % (FLAG_STATS[0], FLAG_STATS[1], FLAG_STATS[3], FLAG_STATS[2]))
    print("flags: %d results set N and Z, %d of them stored neither" % (FLAG_STATS[4], FLAG_STATS[5]))
    print("flags: %d functions return flags (%s), %d read the flags they are entered with (%s)" % (
        len(FLAG_RET), " ".join("%08X" % a for _, a in sorted(FLAG_RET)[:40]),
        len(FLAG_ENTRY), " ".join("%08X" % a for _, a in sorted(FLAG_ENTRY)[:40])))
    if FLAG_VIOLATIONS:
        sys.exit("flags: %d places left that read flags across a call: %r" % (len(FLAG_VIOLATIONS), FLAG_VIOLATIONS[:10]))
    # With a coverage list the ARM7's code comes first. Its list seldom grows, while the ARM9's
    # last functions are the hooked and patched ones, which change with game_data/hooks.txt.
    first, second = (files7, files9) if only is not None else (files9, files7)
    if only is not None:  # and the block helpers before both, not after the list's last function
        blk = [f for f in first + second if f.endswith("_blk.c")]
        first, second = blk + [f for f in first if f not in blk], [f for f in second if f not in blk]
    (out / "sources.txt").write_text("\n".join(first + second + ["r9_table.c", "r7_table.c"]) + "\n")


if __name__ == "__main__":
    main()
