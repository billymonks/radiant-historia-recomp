#!/usr/bin/env python3
"""Makes a release's game_build folder, or builds a game module from a ROM (docs/build_from_rom.md).

A release translates and compiles the game by itself (port/translate, port/frontend/gamebuild.c).
This is the developer's side:

    python tools/recomp/build_game.py bundle --out DIR [--tcc DIR] [--rom ROM]...

writes what a release carries: the runtime's headers, the function list, hooks and variants,
optionally a TinyCC, and a stamp. Each --rom also records the SHA-1 of recomp.py's output for that
image, which a player's translation of it must match: give one per image the release covers.

    python tools/recomp/build_game.py build --rom ROM --out DIR --bundle GAME_BUILD
                                            [--cc COMPILER] [--jobs N] [--keep-c]

makes a module with the Python translator, to try a compiler or compare.

  --cc    auto (default): $RH_CC, else the release's TinyCC (game_build/tcc), else clang, gcc or
          cc. Or a command, such as "clang".

Lines starting with "@" on stdout are for the program showing the build: "@progress PERMILLE
TEXT", then "@done PATH" or "@error TEXT".
"""
from __future__ import annotations

import argparse
import hashlib
import os
import shlex
import shutil
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import recomp  # noqa: E402

WINDOWS = os.name == "nt"
BUNDLE = HERE  # the game_build folder a build uses (--bundle)
MODULE_NAME = "rh_game.dll" if WINDOWS else "rh_game.so"
# What a module is compiled from beside the translated C, as (path in the checkout, path in
# the bundle's src). rt.h includes "../hw/hw.h", so the two folders stay side by side.
MODULE_SOURCES = [
    ("port/rt/rt.h", "rt/rt.h"),
    ("port/rt/rt_imports.h", "rt/rt_imports.h"),
    ("port/rt/rt_module.h", "rt/rt_module.h"),
    ("port/rt/rt_module.c", "rt/rt_module.c"),
    ("port/hw/hw.h", "hw/hw.h"),
    ("port/include/types.h", "include/types.h"),
]
# The program's translator. A change to it changes the stamp, so that players' modules are made
# again.
TRANSLATOR = ["port/translate/translate.cpp", "port/translate/armgen.inc", "port/translate/translate.h",
              "port/frontend/gamebuild.c"]


def say(kind, text):
    sys.stdout.write("@%s %s\n" % (kind, text))
    sys.stdout.flush()


def fail(text):
    say("error", text)
    sys.exit(1)


def progress(permille, text):
    say("progress", "%d %s" % (permille, text))


# ---- the release's folder ----

def bundle_stamp(root):
    """SHA-1 of everything in the bundle a module depends on (not the compiler or Python)."""
    h = hashlib.sha1()
    for sub in ("src", "data"):
        for p in sorted(p for p in (root / sub).rglob("*") if p.is_file()):
            if p.name == "expected_c.sha1":
                continue
            h.update(p.relative_to(root).as_posix().encode() + b"\0")
            h.update(p.read_bytes().replace(b"\r\n", b"\n"))
    return h.hexdigest()


def c_hash(cdir):
    """SHA-1 of the translation: the files of sources.txt, in its order, and the headers."""
    h = hashlib.sha1()
    names = (cdir / "sources.txt").read_text().split() + ["r9_decls.h", "r9_blk.h", "r7_decls.h", "r7_blk.h"]
    for n in names:
        h.update(n.encode() + b"\0")
        h.update((cdir / n).read_bytes().replace(b"\r\n", b"\n"))
    return h.hexdigest()


def expected_c(data, code):
    """The SHA-1 of the translation a release recorded for that program code, or None."""
    path = Path(data) / "expected_c.sha1"
    if not path.exists():
        return None
    for line in path.read_text().splitlines():
        f = line.split()
        if len(f) == 2 and f[0].lower() == code.lower():
            return f[1]
    return None


def cmd_bundle(a):
    root = HERE.parents[1]
    out = Path(a.out)
    if out.exists():
        for sub in ("src", "data"):
            shutil.rmtree(out / sub, ignore_errors=True)
    out.mkdir(parents=True, exist_ok=True)
    for old in out.glob("*.py"):  # left by older versions, which had the scripts in the folder
        old.unlink()
    for s, d in MODULE_SOURCES:
        (out / "src" / d).parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(root / s, out / "src" / d)
    h = hashlib.sha1()
    for s in TRANSLATOR:
        h.update(s.encode() + b"\0" + (root / s).read_bytes().replace(b"\r\n", b"\n"))
    (out / "src" / "translator.sha1").write_text(h.hexdigest() + "\n")
    recomp.write_bundle(out / "data")
    if a.tcc:
        shutil.rmtree(out / "tcc", ignore_errors=True)
        shutil.copytree(a.tcc, out / "tcc")
    stamp = bundle_stamp(out)
    (out / "stamp.txt").write_text(stamp + "\n")
    expected = out / "data" / "expected_c.sha1"
    lines = []
    for rom in a.rom or []:
        tmp = out / "_c"
        shutil.rmtree(tmp, ignore_errors=True)
        recomp.translate(tmp, rom, out / "data")
        code, got = recomp.rom_code(rom)[3], c_hash(tmp)
        lines.append("%s %s" % (code, got))
        shutil.rmtree(tmp)
        print("game_build: %s translates to %s" % (recomp.variant_name(code, out / "data") or "the USA dump",
                                                   got[:12]))
    if lines:
        expected.write_text("\n".join(lines) + "\n")
    print("game_build: %s, stamp %s, %d translation(s) recorded" % (out, stamp[:12], len(lines)))


# ---- a player's build ----

def find_cc(want):
    """(command as a list, "tcc" or "cc")"""
    tcc = BUNDLE / "tcc" / ("tcc.exe" if WINDOWS else "tcc")
    if want == "auto" and os.environ.get("RH_CC"):
        want = os.environ["RH_CC"]
    if want in ("auto", "tcc") and tcc.exists():
        return [str(tcc)], "tcc"
    if want == "tcc":
        found = shutil.which("tcc")
        if not found:
            fail("No TinyCC: this copy has none in game_build/tcc and there is none on the PATH.")
        return [found], "tcc"
    if want == "auto":
        want = ""
        for name in ("clang", "gcc", "cc", "tcc"):
            if shutil.which(name):
                want = name
                break
        if not want:
            fail("No C compiler found. Put TinyCC in game_build/tcc, or install clang or gcc, or set RH_CC.")
    cmd = shlex.split(want, posix=not WINDOWS)
    cmd = [c.strip('"') for c in cmd]
    return cmd, "tcc" if Path(cmd[0]).stem.lower() == "tcc" else "cc"


def run(cmd, log, cwd=None):
    p = subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
    log.write("$ %s\n%s\n" % (" ".join(cmd), p.stdout))
    log.flush()
    return p.returncode == 0, p.stdout


def compile_module(cc, kind, cdir, src, target, jobs, log, lo, hi):
    names = (cdir / "sources.txt").read_text().split()
    sources = [str(cdir / n) for n in names] + [str(src / "rt" / "rt_module.c")]
    common = ["-w", "-DNDEBUG", "-DRT_GAME_MODULE", "-I" + str(src / "rt"), "-I" + str(src / "hw"),
              "-I" + str(src / "include"), "-I" + str(cdir)]
    text = "Compiling the game's code"
    progress(lo, text)
    if kind == "tcc":
        # all in one command, which takes a second or two
        ok, outp = run(cc + ["-shared"] + common + ["-o", str(target)] + sources, log)
        if not ok:
            fail("The compiler stopped: %s" % (outp.strip().splitlines() or ["no message"])[-1])
        return
    flags = ["-O2"] + ([] if WINDOWS else ["-fPIC"]) + common
    objs = [str(cdir / (Path(s).stem + ".o")) for s in sources]
    done = [0]

    def one(i):
        ok, outp = run(cc + flags + ["-c", sources[i], "-o", objs[i]], log)
        done[0] += 1
        progress(lo + (hi - lo) * done[0] // (len(sources) + 1), "%s (%d of %d)" % (text, done[0], len(sources)))
        return ok, outp

    with ThreadPoolExecutor(max_workers=jobs) as ex:
        for ok, outp in ex.map(one, range(len(sources))):
            if not ok:
                fail("The compiler stopped: %s" % (outp.strip().splitlines() or ["no message"])[-1])
    ok, outp = run(cc + ["-O2", "-shared", "-o", str(target)] + objs, log)
    if not ok:
        fail("The linker stopped: %s" % (outp.strip().splitlines() or ["no message"])[-1])


def cmd_build(a):
    out = Path(a.out)
    bundle = Path(a.bundle)
    data, src = bundle / "data", bundle / "src"
    if not (data / "funcs9.txt").exists() or not (src / "rt" / "rt.h").exists():
        fail("%s is not a release's game_build folder (no data/funcs9.txt, src/rt/rt.h)" % bundle)
    out.mkdir(parents=True, exist_ok=True)
    t0 = time.time()
    progress(0, "Checking the ROM")
    try:
        sha = recomp.rom_code(a.rom)[3]
    except SystemExit as e:
        fail(str(e))
    except OSError as e:
        fail("The ROM cannot be read: %s" % e)
    variant = recomp.variant_name(sha, data)
    if sha != recomp.CODE_SHA1 and variant is None and not a.any_code:
        fail("This ROM's program code is not that of Radiant Historia (USA), nor of a translation "
             "of it that this version covers (code SHA-1 %s): it cannot be translated." % sha)
    global BUNDLE
    BUNDLE = bundle
    cc, kind = find_cc(a.cc)
    cdir = out / "c"
    shutil.rmtree(cdir, ignore_errors=True)
    target, tmp = out / MODULE_NAME, out / (MODULE_NAME + ".part")
    with open(out / "build.log", "w", encoding="utf-8") as log:
        log.write("rom code %s%s\ncompiler %s\n" % (sha, " " + variant if variant else "", " ".join(cc)))
        log.flush()
        # the translation takes nearly all of the time with TinyCC and half of it with an
        # optimising compiler
        split = 950 if kind == "tcc" else 450
        recomp.PROGRESS.base, recomp.PROGRESS.span = 0.01, split / 1000.0 - 0.01
        keep = sys.stdout
        try:
            sys.stdout = _Split(keep, log)  # recomp's own lines to the log, its @progress on
            recomp.translate(cdir, a.rom, data, progress=True)
        except SystemExit as e:
            sys.stdout = keep
            fail("The translation stopped: %s" % e)
        finally:
            sys.stdout = keep
        want = expected_c(data, sha)
        if want is not None:
            got = c_hash(cdir)
            log.write("translation %s\n" % got)
            if got != want and not a.any_code:
                fail("The translation of this ROM is not the one this version was made with "
                     "(%s): see %s" % (got[:12], out / "build.log"))
        if tmp.exists():
            tmp.unlink()
        compile_module(cc, kind, cdir, src, tmp, a.jobs or os.cpu_count() or 4, log, split, 990)
        if not tmp.exists():
            fail("The compiler made no module: see %s" % (out / "build.log"))
        os.replace(tmp, target)
        stamp = (bundle / "stamp.txt").read_text().strip() if (bundle / "stamp.txt").exists() else "-"
        (out / "manifest.txt").write_text(
            "code %s\nbundle %s\ncompiler %s\nkind %s\nseconds %.1f\n" % (sha, stamp, " ".join(cc), kind, time.time() - t0))
        log.write("done in %.1f s\n" % (time.time() - t0))
    if not a.keep_c:
        shutil.rmtree(cdir, ignore_errors=True)
    for pat in ("*.def", "*.lib", "*.pdb", "*.exp"):  # what a linker leaves beside the module
        for stray in out.glob(pat):
            stray.unlink()
    # modules made of this ROM by older releases (<code>-<release>) are no longer needed
    key = out.name.split("-")
    if len(key) == 2 and sha.startswith(key[0]):
        for old in out.parent.iterdir():
            if old != out and old.name.startswith(key[0] + "-") and (old / "manifest.txt").exists():
                shutil.rmtree(old, ignore_errors=True)
    progress(1000, "Done")
    say("done", str(target))


class _Split:
    """stdout while recomp runs: its "@" lines go on, the rest to the log."""

    def __init__(self, out, log):
        self.out, self.log, self.buf = out, log, ""

    def write(self, s):
        self.buf += s
        while "\n" in self.buf:
            line, self.buf = self.buf.split("\n", 1)
            if line.startswith("@"):
                self.out.write(line + "\n")
                self.out.flush()
            else:
                self.log.write(line + "\n")

    def flush(self):
        self.out.flush()


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    b = sub.add_parser("build", help="make the game module from a ROM")
    b.add_argument("--rom", required=True)
    b.add_argument("--out", required=True, help="the folder the module is left in")
    b.add_argument("--cc", default="auto")
    b.add_argument("--jobs", type=int, default=0)
    b.add_argument("--bundle", required=True, help="a release's game_build folder")
    b.add_argument("--keep-c", action="store_true", help="keep the translated C (out/c)")
    b.add_argument("--any-code", action="store_true",
                   help="build even if the ROM's code or its translation is not the expected one")
    b.set_defaults(fn=cmd_build)
    m = sub.add_parser("bundle", help="write a release's game_build folder from this checkout")
    m.add_argument("--out", required=True)
    m.add_argument("--tcc", help="a TinyCC to put in it (the folder holding tcc.exe)")
    m.add_argument("--rom", action="append",
                   help="record the translation's SHA-1 from this ROM; once per image a release covers")
    m.set_defaults(fn=cmd_bundle)
    a = ap.parse_args()
    a.fn(a)


if __name__ == "__main__":
    main()
