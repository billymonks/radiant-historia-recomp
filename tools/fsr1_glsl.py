#!/usr/bin/env python3
"""Writes AMD's FSR 1 headers (port/third_party/fsr1) as C arrays to port/sdl2/fsr1_glsl.h. Run it
again if the headers change.

    python tools/fsr1_glsl.py

Arrays of numbers, because ffx_a.h is too long for a string literal.
"""
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "port/third_party/fsr1"
OUT = ROOT / "port/sdl2/fsr1_glsl.h"


def array(name, path):
    data = path.read_bytes().replace(b"\r\n", b"\n")
    if any(b > 126 for b in data):
        raise SystemExit("%s: not ASCII" % path)
    lines = []
    for i in range(0, len(data), 24):
        lines.append("    " + ",".join(str(b) for b in data[i:i + 24]) + ",")
    return "static const char %s[] = {\n%s\n    0\n};\n" % (name, "\n".join(lines))


def main():
    text = ("/* Made by tools/fsr1_glsl.py from port/third_party/fsr1 (AMD FidelityFX Super Resolution 1,\n"
            " * MIT: license.txt there): the two headers' text, for the FSR shaders of gl_gpu.c. */\n"
            + array("kFsr1A", SRC / "ffx_a.h") + array("kFsr1", SRC / "ffx_fsr1.h"))
    OUT.write_text(text, newline="\n")
    print("wrote %s (%d bytes)" % (OUT, len(text)))


if __name__ == "__main__":
    main()
