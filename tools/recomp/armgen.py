"""Translates ARM (ARMv5TE, ARMv4T) and Thumb machine code to C. See docs/pc_runtime.md.

Each function becomes `u32 F(Cpu *c)`, which returns the address the code finally branched to,
with bit 0 cleared. If that is not the return address the caller expected, its `dyn` block jumps
to a local label, makes a tail call, or passes the address up to its own caller. This covers
returns, tail calls, computed jumps and thread switches.
"""
from __future__ import annotations

import os
import re
import struct
import sys
import zlib

# RH_RECOMP_TRACE=1 adds a call hook to every function (see RH_TRACEFN). It roughly doubles ARM9
# time.
TRACE = bool(os.environ.get("RH_RECOMP_TRACE"))

COND = ["c->z", "!c->z", "c->cf", "!c->cf", "c->n", "!c->n", "c->v", "!c->v",
        "(c->cf && !c->z)", "(!c->cf || c->z)", "(c->n == c->v)", "(c->n != c->v)",
        "(!c->z && c->n == c->v)", "(c->z || c->n != c->v)", None, None]


# The runtime's own versions of game functions ("natives"), by entry address: the C function, its
# kind, the end address of the game's code and the CRC-32 of that code. The translated function
# calls its native first and runs its own code if the native declines. "bool" natives return nonzero
# when they did the call, "np" ones the address to go on at, or 0.
NATIVE = {
    0x02001720: ("rt_native_lookat", "bool", 0x02001834, 0x29A4B39F),  # MTX_LookAt (PC only)
    0x02001FB0: ("rt_fx_div", "bool", 0x02001FC0, 0xCD3115CB),  # FX_Div
    0x02002404: ("rt_fx_atan2_idx", "bool", 0x02002594, 0xAC4BF1AC),  # FX_Atan2Idx
    0x020055B0: ("rt_gx_send_mtx43", "bool", 0x020055D4, 0x5D65F243),  # 4x3 matrix to GXFIFO
    0x02008DF0: ("rt_mem_fill16", "np", 0x02008E08, 0xBDE7BF63),  # MI_CpuFill16
    0x02008E08: ("rt_mem_copy16", "np", 0x02008E24, 0x6CFB6B6E),  # MI_CpuCopy16
    0x02008E24: ("rt_mem_fill32", "np", 0x02008E38, 0x95F68B9B),  # MI_CpuFill32
    0x02008E38: ("rt_mem_copy32", "np", 0x02008E50, 0x6911CE2B),  # MI_CpuCopy32
    0x02008E50: ("rt_gx_send32", "bool", 0x02008E68, 0xAAE34C25),  # MI_CpuSend32 to GXFIFO
    0x020A37F0: ("rt_mem_copy8", "np", 0x020A3814, 0x1432B8C2),  # byte copy
    0x020A3BBC: ("rt_tex_bind", "bool", 0x020A3C54, 0xA0707BEB),  # binds a quad's texture
    0x020A8BA4: ("rt_glyph_draw", "bool", 0x020A8D4C, 0x6F6C0696),  # draws a character of text
    0x020A9E38: ("rt_map_to_screen", "bool", 0x020A9EBC, 0xF3CD9141),  # world map: a place's pixel
    0x020A9EBC: ("rt_map_scale", "bool", 0x020A9F08, 0x327A27CB),  # world map: a size in pixels
    0x021098AC: ("rt_quad_draw", "bool", 0x021099F8, 0x173B43DE),  # textured 2D quad
    0x0210C28C: ("rt_vec_dist_xy", "bool", 0x0210C2F4, 0x6A483159),  # distance in x and y
    0x0210C2F4: ("rt_vec_dist_xz", "bool", 0x0210C35C, 0x2A5711DA),  # distance in x and z
    0x0210FDC4: ("rt_mem_copy8", "np", 0x0210FDE8, 0x1432B8C2),  # byte copy
    0x02118234: ("rt_oam_send", "bool", 0x02118430, 0x7A035FEA),  # NNS G2D: sprites to OAM
    0x0211DE34: ("rt_native_g3d_sbc", "bool", 0x0211DE4C, 0xFB6CE05E),  # NNS G3D drawing loop (Dreamcast only)
    0x021205EC: ("rt_native_g3d_geop", "bool", 0x02120604, 0xBB8171AB),  # NNS_G3dGeBufferOP_N (Dreamcast only)
}


def native_for(img, at):
    """The NATIVE entry for the function at `at`, or None if its code is not what the entry expects."""
    fn = NATIVE.get(at)
    if fn is None:
        return None
    ws = [img.u32(x) for x in range(at, fn[2], 4)]
    if None in ws or zlib.crc32(b"".join(struct.pack("<I", w) for w in ws)) != fn[3]:
        sys.stderr.write("armgen: %s not used, the code at %08X is not the code it was written for\n" % (fn[0], at))
        return None
    return fn


# ---- The budget in a local (budget_local) ----
# RECOMP_BUDLOCAL=1 keeps c->budget in a local, bud, written back before returns and before anything
# that uses the CPU's budget, and read again after. BUDGET_FREE matches the calls that leave the
# budget alone. Off by default because it makes the Dreamcast build slower.
BUDGET_FREE = re.compile(r"^(m[79]_\w+|rt[79]_(ld|st)_\w+|rt_(subvf|subs|subsf|adds|adcs|sbcs|subvs|lsl_c|lsr_c|asr_c|qacc|"
                         r"get_cpsr|get_spsr|user_reg|is_entry)|RT_GX_PORT|RT_GX_FIFO)$")
_B_CALL = r"(\w+\(c(?:[^()]|\([^()]*\))*\))"
_B_FLUSH = "c->budget = bud;"
_B_LOAD = "bud = c->budget;"
_B_RULES = [
    (re.compile(r"if \(bud <= 0 && \(np = (rt_service\(c, \w+\))\) != 0\) goto dyn;"),
     r"if (bud <= 0) { %s np = \1; %s if (np != 0) goto dyn; }" % (_B_FLUSH, _B_LOAD)),
    (re.compile(r"if \(\(np = %s\) != 0\) goto dyn;" % _B_CALL),
     r"{ %s np = \1; %s if (np != 0) goto dyn; }" % (_B_FLUSH, _B_LOAD)),
    (re.compile(r"(?<!\()\bnp = %s;" % _B_CALL), r"{ %s np = \1; %s }" % (_B_FLUSH, _B_LOAD)),
    (re.compile(r"^(\s*)switch \(%s\) \{" % _B_CALL), r"\1%s t0 = \2; %s switch (t0) {" % (_B_FLUSH, _B_LOAD)),
    (re.compile(r"^(\s*)if \(%s\) return ret;(.*)$" % _B_CALL), r"\1%s if (\2) return ret; %s\3" % (_B_FLUSH, _B_LOAD)),
    (re.compile(r"if \(\(t0 = (rt_call_entry\(c, np\))\) != 1u\)"),
     r"%s t0 = \1; %s if (t0 != 1u)" % (_B_FLUSH, _B_LOAD)),
    (re.compile(r"if \(np == ret\) return np;"), r"if (np == ret) { %s return np; }" % _B_FLUSH),
    (re.compile(r"return rt_unwind\("), r"%s return rt_unwind(" % _B_FLUSH),
]
_B_ANY_CALL = re.compile(r"\b(\w+)\(c[,)]")
_B_DECL = "    u32 t0, t1, t2, t3, sc, np; u64 t64; rt_w32 *mp;"


def call_sites(lines, name):
    """Gives each call through a pointer (BLX reg, MOV lr / BX) its own slot, by way of
    rt_call_site. The slot caches the last target and its function. Most such sites call only one
    or two functions, so this usually replaces rt_call's hash lookup with a compare. The slots
    are a static array in front of the function."""
    out, n = [], 0
    for ln in lines:
        if "rt_call(c, t0 & ~1u)" in ln:
            ln = ln.replace("rt_call(c, t0 & ~1u)", "rt_call_site(c, t0 & ~1u, &S_%s[%d])" % (name, n))
            n += 1
        out.append(ln)
    if n:
        out.insert(0, "static RtSite S_%s[%d];" % (name, n))
    return out


def budget_local(lines, name):
    out = []
    decl = 0
    for ln in lines:
        if ln.startswith("u32 %s(" % name):
            out.append(ln)
            continue
        ln = ln.replace("c->budget", "bud")
        if ln == _B_DECL:
            ln += " s32 bud = c->budget;"
            decl += 1
        for rx, rep in _B_RULES:  # the first that matches
            ln, k = rx.subn(rep, ln)
            if k:
                break
        calls = [m.group(1) for m in _B_ANY_CALL.finditer(ln) if not BUDGET_FREE.match(m.group(1))]
        if calls and _B_FLUSH not in ln:
            s = ln.strip()
            if not s.endswith(";") or re.match(r"(case |switch|return|goto|L_)", s) or "goto" in s:
                raise ValueError("%s: a call the budget is not written back for: %s" % (name, s))
            ln = "%s{ %s %s %s }" % (ln[:len(ln) - len(ln.lstrip())], _B_FLUSH, s, _B_LOAD)
        out.append(ln)
    if decl != 1:
        raise ValueError("%s: no declarations line for the budget's local" % name)
    return out


# ---- Flags (FuncGen.fuse_flags) ----
F_N, F_Z, F_C, F_V = 1, 2, 4, 8
F_ALL = 15
# the flags each condition reads
COND_READS = [F_Z, F_Z, F_C, F_C, F_N, F_N, F_V, F_V, F_C | F_Z, F_C | F_Z, F_N | F_V, F_N | F_V,
              F_N | F_Z | F_V, F_N | F_Z | F_V]
# The conditions after a compare of fa with fb, written in terms of the operands.
COND_SUB = ["fa == fb", "fa != fb", "fa >= fb", "fa < fb", "(s32)(fa - fb) < 0", "(s32)(fa - fb) >= 0",
            "rt_subv(fa, fb)", "!rt_subv(fa, fb)", "fa > fb", "fa <= fb",
            "(s32)fa >= (s32)fb", "(s32)fa < (s32)fb", "(s32)fa > (s32)fb", "(s32)fa <= (s32)fb"]
# The flags a condition reads only when Z is clear. With Z set, HI and GT are false and LS and LE
# are true whatever the other flags are. Compiled code relies on this in "tst a, b / cmpne c, #0 /
# bgt": when the cmp is skipped, V is stale but Z is set.
COND_GUARD = {8: F_C, 9: F_C, 12: F_N | F_V, 13: F_N | F_V}
COND_LINE = dict(("if (%s) {" % s, i) for i, s in enumerate(COND) if s)
FLAG_BIT = {"n": F_N, "z": F_Z, "cf": F_C, "v": F_V}
RE_FLAG = re.compile(r"c->(n|z|cf|v)\b( = (?!=))?")  # group 2: the flag is assigned
RE_SUBS = re.compile(r"\brt_subs\(c, ([^,()]+), ([^,()]+)\)")
# N and Z set from a result (MOVS, ANDS, TST, ...). EQ, NE, MI and PL can test the result against 0.
RE_NZ = re.compile(r"c->n = (\w+) >> 31; c->z = \1 == 0;")
NZ_CONDS = (0, 1, 4, 5)
FLAG_SETTERS = ("rt_subs(", "rt_adds(", "rt_adcs(", "rt_sbcs(")
# Statements that may pass the flags in the register file to code this analysis does not see.
FLAG_UNKNOWN = ("rt_undefined(", "rt_missing_code(", "outside known code", "rt_context_jump(")
RE_CALLEE = re.compile(r"\bR[79]_([0-9A-F]{8})\(c\)|\brt_call\(c, 0x([0-9A-F]{8})u\)")
# The flags that must be right wherever one function hands over to another. V is one because the
# game's compiler tests signs with "movs r4, r0 / cmpne r1, r0 / popge": when the cmp is skipped, GE
# reads the V of an earlier compare, possibly in a caller.
F_KEPT = F_V
# Exceptions fuse_flags found to "flags are dead at calls, returns and entries": ("entry", cpu,
# function, flags) and ("ret", cpu, callee or None, return point, flags). recomp.py moves them into
# the two tables below and analyses again until none is left.
FLAG_VIOLATIONS = []
# FLAG_RET: (cpu, entry) of functions whose callers read the flags they return, such as the
# compiler's floating point compares (bl _fcmp / bhi).
# FLAG_ENTRY: (cpu, entry) -> flags, for functions that read the flags they are entered with. These
# are tails of other functions.
FLAG_RET = set()
FLAG_ENTRY = {}
# Counts from fuse_flags: compares, compares without a full flag update, conditions tested from
# operands, compares that still set V, N/Z results, N/Z results whose flags are not stored.
FLAG_STATS = [0, 0, 0, 0, 0, 0]
# Where V is read across a call or return, worked out over the whole program (recomp.py, flag_sets):
#   V_IN: (cpu, entry) of functions that may read the V they are entered with
#   V_RET: (cpu, entry) of functions after whose return a caller may read V
#   V_TAIL: (cpu, from, to) for a jump to another function's entry; `to` inherits V_RET
#   V_TAKEN: (cpu, entry) of functions whose address is a word in the image, so a pointer may reach
#            them
#   V_IND_IN: whether a function in V_TAKEN reads V on entry
#   V_ALL: why every function in V_TAKEN is in V_RET, or False
# A call passes V through if the callee may leave it alone (V_THRU); a call through a pointer always
# may. The sets start empty and grow until nothing changes. RECOMP_VKEPT=1 turns this off and treats
# V as always live.
V_IN = set()
V_RET = set()
V_TAIL = set()
V_TAKEN = set()
V_THRU = set()  # (cpu, entry) of the functions with a path from entry to return that leaves V alone
# Hooks of the tv layer (port/tv, game_data/hooks.txt). HOST_HOOKS: (cpu, entry) of the functions
# that call rt_tv_hook first. PATCHES: (cpu, address) -> exits, for places inside functions that
# call rt_tv_patch, with the addresses its answer may continue at.
HOST_HOOKS = set()
PATCHES = {}
# Code that belongs to a function but lies outside it (recomp.py, game_data/variants.txt):
# (cpu, entry) -> [(at, size)]. Empty for the USA dump.
EXTRA_CODE = {}
V_ALL = [False]
V_IND_IN = [False]  # some function in V_TAKEN reads V on entry
V_OFF = bool(os.environ.get("RECOMP_VKEPT"))


def fuse_wanted(cpu, start):
    """Whether fuse_flags rewrites this function. For bisecting a fault: RECOMP_NOFUSE=1 rewrites
    none, RECOMP_FUSE_RANGE=9:02000000-02080000 only those of one CPU that start in the range."""
    if os.environ.get("RECOMP_NOFUSE"):
        return False
    rng = os.environ.get("RECOMP_FUSE_RANGE")
    if rng:
        which, _, span = rng.partition(":")
        lo, _, hi = span.partition("-")
        return cpu == int(which) and int(lo, 16) <= start < int(hi, 16)
    return True


def flag_info(lines):
    """What an instruction's statements do with the flags, as (cond, reads, kills, writes, soft,
    ikills).

    cond: the instruction's condition or None. Its flags are not in reads.
    kills: flags always written. ikills: written whenever the condition holds.
    writes: flags that may be written.
    soft: flags copied by an MRS. A compare before it must store them, but they do not count as a
    read of the function's entry flags.

    A shift by a register or by zero may pass on the old carry (sc = c->cf ... c->cf = sc). That
    is neither a read nor a certain write of C."""
    cond = COND_LINE.get(lines[0]) if lines else None
    inner = lines
    if cond is not None:
        k = lines.index("}")
        inner = lines[1:k] + lines[k + 1:]
    reads = kills = writes = soft = 0
    carried = False
    # An exception return: the flags come from the SPSR before the jump.
    restores = any("rt_restore_cpsr(" in ln for ln in inner)
    for ln in inner:
        w = 0
        if "sc = c->cf;" in ln or "_c(c, " in ln:
            carried = True
            ln = ln.replace("sc = c->cf;", "")
        for m in RE_FLAG.finditer(ln):
            if m.group(2):
                w |= FLAG_BIT[m.group(1)]
            else:
                reads |= FLAG_BIT[m.group(1)]
        if any(s in ln for s in FLAG_SETTERS):
            w |= F_ALL
        if "rt_adcs(" in ln or "rt_sbcs(" in ln:
            reads |= F_C
        if any(s in ln for s in FLAG_UNKNOWN) and not (restores and "rt_context_jump(" in ln):
            reads |= F_ALL
        if "rt_get_cpsr(" in ln:
            soft |= F_ALL
        if "rt_set_cpsr(" in ln:
            writes |= F_ALL
        if "rt_restore_cpsr(" in ln:
            w |= F_ALL
        writes |= w
        if "if (" not in ln:
            kills |= w
    if carried:
        kills &= ~F_C
    return cond, reads, 0 if cond is not None else kills, writes, soft, kills


# The block transfers the translated code uses: (CPU digit, "ld" or "st", register mask).
BLOCK_SHAPES = set()

# With recomp.py --direct the ARM9's memory accesses become plain loads and stores, for the
# Dreamcast's MMU (port/dc/dc_mmu.c). DIRECT_KEEP has the addresses of the instructions that still
# call the accessors, because they reach registers or video memory. None: all do.
DIRECT_KEEP = None
# RECOMP_SITES=1: each access records the address of its instruction, for a build that produces the
# --direct list (bus.c, RT_SITES).
SITE_MARKS = bool(os.environ.get("RECOMP_SITES"))
RE_ACCESS9 = re.compile(r"\b(?:m9_(?=rd|wr)|rt9_(?=ld_|st_))")


def direct_lines(a, body):
    """The lines of the instruction at a, with its accesses made direct (g9_*, gt9_*) or marked."""
    if not (SITE_MARKS or DIRECT_KEEP is not None) or not any(RE_ACCESS9.search(x) for x in body):
        return body
    if SITE_MARKS:
        return ["rt_site9 = 0x%08Xu;" % a] + body + ["rt_site9 = 0;"]
    if a in DIRECT_KEEP:
        return body
    return [RE_ACCESS9.sub(lambda m: "g9_" if m.group(0) == "m9_" else "gt9_", x) for x in body]


def block_helpers(cpu):
    """The contents of rN_blk.h: one inline function for each register list, called by the code that
    span_load and span_store emit. With RT_BLK_SHARED they are ordinary functions instead,
    defined in rN_blk.c, which defines RT_BLK_DEFINE. That makes the program smaller but slower."""
    protos, defs, direct = [], [], []
    for _, kind, mask in sorted(s for s in BLOCK_SHAPES if s[0] == cpu):
        regs = [r for r in range(16) if mask >> r & 1]
        n = len(regs)
        name = "rt%s_%s_%04X" % (cpu, kind, mask)
        if kind == "ld":
            sig = "%s %s(Cpu *c, u32 a)" % ("u32" if mask >> 15 else "void", name)
            fast = " ".join(("pc = mp[%d];" % k) if r == 15 else ("c->r[%d] = mp[%d];" % (r, k))
                            for k, r in enumerate(regs))
            slow = "rt_ldm%s(c, a, 0x%Xu);" % (cpu, mask)
            if mask >> 15:
                body = ("rt_w32 *mp; u32 pc; if ((mp = m%s_span(c, a, %d)) != 0) { %s } else pc = %s return pc;"
                        % (cpu, 4 * n, fast, slow))
            else:
                body = "rt_w32 *mp; if ((mp = m%s_span(c, a, %d)) != 0) { %s } else %s" % (cpu, 4 * n, fast, slow)
        else:
            sig = "void %s(Cpu *c, u32 a%s)" % (name, ", u32 pc" if mask >> 15 else "")
            fast = " ".join("mp[%d] = %s;" % (k, "pc" if r == 15 else "c->r[%d]" % r) for k, r in enumerate(regs))
            body = ("rt_w32 *mp; if ((mp = m%s_span(c, a, %d)) != 0) { %s } else rt_stm%s(c, a, 0x%Xu, %s);"
                    % (cpu, 4 * n, fast, cpu, mask, "pc" if mask >> 15 else "0"))
        protos.append(sig + ";")
        defs.append("RT_BLK %s { %s }" % (sig, body))
        if cpu == "9" and DIRECT_KEEP is not None:
            direct.append("RT_INLINE %s { g9_w32 *mp = G9_PTR(a); %s%s%s }" % (
                sig.replace("rt9_", "gt9_"), "u32 pc; " if kind == "ld" and mask >> 15 else "", fast,
                " return pc;" if kind == "ld" and mask >> 15 else ""))
    guard = "R%s_BLK_H" % cpu
    return (["#ifndef " + guard, "#define " + guard,
             "/* Block transfers (LDM, STM, PUSH, POP), a function a register list: armgen.py */",
             "#if defined(RT_BLK_SHARED) && !defined(RT_BLK_DEFINE)"] + protos +
            ["#else", "#ifdef RT_BLK_SHARED", "#define RT_BLK", "#else", "#define RT_BLK RT_INLINE", "#endif"] + defs +
            ["#undef RT_BLK", "#endif"] + direct + ["#endif"])


class Image:
    """Read-only view of a CPU's code images, given as (base, bytes) pairs."""

    def __init__(self, parts):
        self.parts = sorted(parts)

    def find(self, addr, size):
        for base, data in self.parts:
            if base <= addr and addr + size <= base + len(data):
                return base, data
        return None

    def u32(self, addr):
        p = self.find(addr, 4)
        return struct.unpack_from("<I", p[1], addr - p[0])[0] if p else None

    def u16(self, addr):
        p = self.find(addr, 2)
        return struct.unpack_from("<H", p[1], addr - p[0])[0] if p else None


def ror32(v, n):
    n &= 31
    return ((v >> n) | (v << (32 - n))) & 0xFFFFFFFF if n else v


def hx(v):
    return "0x%08Xu" % (v & 0xFFFFFFFF)


class Flow:
    """Control-flow summary of one instruction for the recursive descent."""
    __slots__ = ("fall", "targets", "call", "lrtargets")

    def __init__(self, fall=True, targets=(), call=None, lrtargets=()):
        self.fall = fall              # may continue to the next instruction
        self.targets = list(targets)  # local branch targets
        self.call = call              # direct call target (function entry) or None
        self.lrtargets = list(lrtargets)  # other labels, such as return addresses


class FuncGen:
    def __init__(self, cpu, img, entries, name_of, start, thumb, end=None):
        self.cpu = cpu  # 9 or 7
        self.m = "m%d" % cpu
        self.img = img
        self.entries = entries  # set of function entry addresses (bit 0 clear)
        self.name_of = name_of
        self.start = start
        self.thumb = thumb
        self.end = end  # exclusive bound from the symbol table, or None
        self.extra = tuple(EXTRA_CODE.get((cpu, start), ()))  # code of this function outside [start, end)
        self.insns = {}  # addr -> (size, lines, flow)
        self.labels = set([start])
        self.problems = []
        self.unknown_calls = []

    # ------------------------------------------------------------------ helpers
    def invoke(self, t):
        """C expression that calls the function at entry t. name_of returns None for a function left
        out of a partial translation (recomp.py --only), which the runtime interprets."""
        name = self.name_of(t)
        return "%s(c)" % name if name else "rt_call(c, %s)" % hx(t)

    def in_extra(self, t):
        return any(at <= t < at + size for at, size in self.extra)

    def local(self, t):
        if t == self.start:
            return True
        if t in self.entries:
            return False
        if self.end is not None:
            return self.start <= t < self.end or self.in_extra(t)
        return True

    def reg(self, n, pc):
        return hx(pc) if n == 15 else "c->r[%d]" % n

    def branch(self, a, t, out, flow):
        """Unconditional transfer to static address t."""
        t &= ~1
        if self.local(t):
            if t <= a:
                out.append("if (c->budget <= 0 && (np = rt_service(c, %s)) != 0) goto dyn;" % hx(t))
            out.append("goto L_%08X;" % t)
            flow.targets.append(t)
        elif t in self.entries:
            out.append("np = %s; goto dyn;" % self.invoke(t))
        else:
            out.append("np = %s; goto dyn; /* jump outside known code */" % hx(t))
            self.problems.append("%08X: branch to unknown %08X" % (a, t))

    def call(self, a, t, ret, out, flow, thumb_target=None):
        if thumb_target is None:
            thumb_target = self.thumb
        t &= ~1
        out.append("c->r[14] = %s;" % hx(ret))
        if t in self.entries:
            out.append("np = %s; if (np != %s) goto dyn;" % (self.invoke(t), hx(ret & ~1)))
            flow.call = t
        else:
            out.append("np = rt_call(c, %s); if (np != %s) goto dyn;" % (hx(t), hx(ret & ~1)))
            self.problems.append("%08X: call to unknown %08X" % (a, t))
            self.unknown_calls.append((t, thumb_target))
        flow.lrtargets.append(ret & ~1)

    def pc_write(self, val, out, xret=False):
        """Computed write to PC (value expression)."""
        if xret:
            out.append("np = rt_context_jump(c, (%s) & ~1u); goto dyn;" % val)
        else:
            out.append("np = (%s) & ~1u; goto dyn;" % val)

    # ------------------------------------------------------------------ ARM
    def shifter(self, a, w, need_carry, out):
        """Operand 2 of a data-processing instruction. Returns (expr, carry_expr)."""
        if w & (1 << 25):
            imm = w & 0xFF
            rot = ((w >> 8) & 0xF) * 2
            v = ror32(imm, rot)
            return hx(v), (str(v >> 31) if rot else None)
        rm = w & 0xF
        typ = (w >> 5) & 3
        if w & 0x10:  # shift by register
            rs = (w >> 8) & 0xF
            rmv = hx(a + 12) if rm == 15 else "c->r[%d]" % rm
            amt = "(c->r[%d] & 0xFF)" % rs
            fn = ["rt_lsl", "rt_lsr", "rt_asr", "rt_ror"][typ]
            if need_carry:
                out.append("t1 = %s_c(c, %s, %s, &sc);" % (fn, rmv, amt))
                return "t1", "sc"
            out.append("t1 = %s(%s, %s);" % (fn, rmv, amt))
            return "t1", None
        amt = (w >> 7) & 0x1F
        rmv = self.reg(rm, a + 8)
        if typ == 0:
            if amt == 0:
                return rmv, None
            return "(%s << %d)" % (rmv, amt), "((%s >> %d) & 1)" % (rmv, 32 - amt)
        if typ == 1:
            if amt == 0:
                return "0u", "(%s >> 31)" % rmv
            return "(%s >> %d)" % (rmv, amt), "((%s >> %d) & 1)" % (rmv, amt - 1)
        if typ == 2:
            if amt == 0:
                return "(u32)((s32)%s >> 31)" % rmv, "(%s >> 31)" % rmv
            return "(u32)((s32)%s >> %d)" % (rmv, amt), "((%s >> %d) & 1)" % (rmv, amt - 1)
        if amt == 0:  # RRX
            return "((c->cf << 31) | (%s >> 1))" % rmv, "(%s & 1)" % rmv
        return "rt_rorv(%s, %d)" % (rmv, amt), "((%s >> %d) & 1)" % (rmv, amt - 1)

    def arm_dp(self, a, w, out, flow):
        op = (w >> 21) & 0xF
        s = (w >> 20) & 1
        rn = (w >> 16) & 0xF
        rd = (w >> 12) & 0xF
        logical = op in (0, 1, 8, 9, 12, 13, 14, 15)
        need_carry = bool(s and logical and rd != 15)
        regshift = not (w & (1 << 25)) and (w & 0x10)
        out.append("t0 = %s;" % ("0" if op in (13, 15) else
                                (hx(a + (12 if regshift else 8)) if rn == 15 else "c->r[%d]" % rn)))
        op2, carry = self.shifter(a, w, need_carry, out)
        out.append("t2 = %s;" % op2)
        if need_carry and carry is not None:
            out.append("sc = %s;" % carry if carry != "sc" else "")
        fs = s and rd != 15
        res = None
        if op == 0: res = "t0 & t2"
        elif op == 1: res = "t0 ^ t2"
        elif op == 2: res = "rt_subs(c, t0, t2)" if fs else "t0 - t2"
        elif op == 3: res = "rt_subs(c, t2, t0)" if fs else "t2 - t0"
        elif op == 4: res = "rt_adds(c, t0, t2)" if fs else "t0 + t2"
        elif op == 5: res = "rt_adcs(c, t0, t2)" if fs else "t0 + t2 + c->cf"
        elif op == 6: res = "rt_sbcs(c, t0, t2)" if fs else "t0 - t2 - !c->cf"
        elif op == 7: res = "rt_sbcs(c, t2, t0)" if fs else "t2 - t0 - !c->cf"
        elif op == 8: res = "t0 & t2"
        elif op == 9: res = "t0 ^ t2"
        elif op == 10: res = "rt_subs(c, t0, t2)"
        elif op == 11: res = "rt_adds(c, t0, t2)"
        elif op == 12: res = "t0 | t2"
        elif op == 13: res = "t2"
        elif op == 14: res = "t0 & ~t2"
        elif op == 15: res = "~t2"
        out.append("t3 = %s;" % res)
        if s and logical:
            out.append("c->n = t3 >> 31; c->z = t3 == 0;")
            if need_carry and carry is not None:
                out.append("c->cf = sc;")
        if 8 <= op <= 11:
            if not s:  # MRS/MSR etc. are decoded before reaching here
                self.problems.append("%08X: test op without S" % a)
            return
        if rd == 15:
            if s:
                out.append("rt_restore_cpsr(c);")
                self.pc_write("t3", out, xret=True)
            else:
                self.pc_write("t3", out)
            flow.fall = False
            if op == 4 and rn == 15:
                self.jump_table(a, w, flow)
            elif not s:
                self.problems.append("%08X: computed jump (data-processing)" % a)
        else:
            out.append("c->r[%d] = t3;" % rd)
            if rd == 14 and op == 13 and (w & (1 << 25)) == 0 and (w & 0xF) == 15 and (w & 0xFF0) == 0:
                flow.lrtargets.append(a + 8)  # mov lr, pc
            if rd == 14 and op in (2, 4) and rn == 15 and (w & (1 << 25)):
                v = ror32(w & 0xFF, ((w >> 8) & 0xF) * 2)
                flow.lrtargets.append((a + 8 + (v if op == 4 else -v)) & 0xFFFFFFFF)

    def find_cmp(self, a, reg, back=8):
        """The N of a `cmp reg, #N` in the few instructions before a, or None."""
        for k in range(1, back + 1):
            p = self.img.u32(a - 4 * k)
            if p is None:
                return None
            if (p & 0x0FF0F000) == 0x03500000 and ((p >> 16) & 0xF) == reg:
                return ror32(p & 0xFF, ((p >> 8) & 0xF) * 2)
        return None

    def subs_bound(self, a, reg, back=8):
        """The bound M - K of reg after `cmp rY, #M; bgt ...; subs reg, rY, #K`, or None."""
        for k in range(1, back + 1):
            p = self.img.u32(a - 4 * k)
            if p is None:
                return None
            if (p & 0x0FF0F000) == 0x02500000 | (reg << 12) and (p & 0x0FF00000) == 0x02500000:
                src = (p >> 16) & 0xF
                kk = ror32(p & 0xFF, ((p >> 8) & 0xF) * 2)
                m = self.find_cmp(a - 4 * k, src)
                return None if m is None else m - kk
        return None

    def jump_table(self, a, w, flow):
        """Finds the targets of a computed jump through `add pc, pc, ...`:
        - branch tables: `addls pc, pc, rX, lsl #2` followed by B instructions
        - halfword tables: `add rT, pc, rI, lsl #1; ldrh rT, [rT, #4]; add pc, pc, rT`
        - unrolled loops entered part-way: `add rX, rX, rX, lsl #1; add pc, pc, rX, lsl #2`"""
        rm = w & 0xF
        shift = (w >> 7) & 0x1F
        typ = (w >> 5) & 3
        if (w & (1 << 25)) or (w & 0x10) or typ != 0:
            self.problems.append("%08X: unrecognised computed jump" % a)
            return
        if shift == 2:
            prev = self.img.u32(a - 4)
            if prev is not None and (prev & 0x0FE00FF0) == 0x00800080 and (prev & 0xF) == rm \
                    and ((prev >> 16) & 0xF) == rm and ((prev >> 12) & 0xF) == rm:
                k = 0
                while k <= 32 and (self.end is None or a + 8 + 12 * k < self.end):
                    flow.targets.append(a + 8 + 12 * k)
                    k += 1
                flow.fall = False
                return
            nc = self.find_cmp(a, rm)
            n = 0
            while True:
                t = self.img.u32(a + 8 + 4 * n)
                if t is None or (t & 0xFF000000) != 0xEA000000:
                    break
                if self.end is not None and a + 8 + 4 * n >= self.end:
                    break
                n += 1
            if nc is not None and nc + 1 > n:
                n = nc + 1
            if n:
                for i in range(n):
                    flow.targets.append(a + 8 + 4 * i)
                flow.targets.append(a + 4)
                flow.fall = True
                return
        if shift == 0:
            p1 = self.img.u32(a - 4)
            p2 = self.img.u32(a - 8)
            if (p1 is not None and p2 is not None and (p1 & 0x0FF00FFF) == 0x01D000B4
                    and (p2 & 0x0FFF0FF0) == 0x008F0080):
                n = self.find_cmp(a - 8, p2 & 0xF)
                if n is None:
                    n = self.subs_bound(a - 8, p2 & 0xF)
                if n is not None:
                    for i in range(n + 1):
                        hw = self.img.u16(a + 4 + 2 * i)
                        flow.targets.append(a + 8 + hw)
                    flow.fall = False
                    return
        self.problems.append("%08X: unrecognised computed jump" % a)

    def arm_ldst(self, a, w, out, flow):
        i = (w >> 25) & 1
        p = (w >> 24) & 1
        u = (w >> 23) & 1
        b = (w >> 22) & 1
        wb = (w >> 21) & 1
        l = (w >> 20) & 1
        rn = (w >> 16) & 0xF
        rd = (w >> 12) & 0xF
        if not i:
            off = w & 0xFFF
            offe = hx(off)
        else:
            rm = w & 0xF
            typ = (w >> 5) & 3
            amt = (w >> 7) & 0x1F
            rmv = "c->r[%d]" % rm
            if typ == 0:
                offe = "(%s << %d)" % (rmv, amt) if amt else rmv
            elif typ == 1:
                offe = "(%s >> %d)" % (rmv, amt) if amt else "0u"
            elif typ == 2:
                offe = "(u32)((s32)%s >> %d)" % (rmv, amt if amt else 31)
            else:
                offe = "rt_rorv(%s, %d)" % (rmv, amt) if amt else "((c->cf << 31) | (%s >> 1))" % rmv
        sign = "+" if u else "-"
        if rn == 15 and not i and l and not (wb or not p):
            addr = (a + 8 + (off if u else -off)) & 0xFFFFFFFF
            v = self.img.u32(addr) if not b else None
            if v is not None and rd != 15:
                out.append("c->r[%d] = %s; /* =%08X */" % (rd, hx(v), addr))
                if rd == 14:
                    flow.lrtargets.append(v & ~1)
                return
            out.append("t0 = %s;" % hx(addr))
        else:
            base = hx(a + 8) if rn == 15 else "c->r[%d]" % rn
            out.append("t0 = %s;" % base)
        if p:
            out.append("t0 = t0 %s %s;" % (sign, offe))
        if l:
            # The stack pointer is always word aligned, so a load at a multiple of 4 from it needs
            # none of the rotation of an unaligned LDR.
            aligned = rn == 13 and (not p or (not i and off % 4 == 0))
            out.append("t3 = %s_rd%s(c, t0);" % (self.m, "8" if b else ("32" if aligned else "32r")))
        else:
            v = hx(a + 12) if rd == 15 else "c->r[%d]" % rd
            out.append("%s_wr%s(c, t0, %s);" % (self.m, "8" if b else "32", v))
        if not p:
            out.append("c->r[%d] = t0 %s %s;" % (rn, sign, offe))
        elif wb:
            out.append("c->r[%d] = t0;" % rn)
        if l:
            if rd == 15:
                self.pc_write("t3", out)
                flow.fall = False
            else:
                out.append("c->r[%d] = t3;" % rd)

    def arm_ldst_h(self, a, w, out, flow):
        p = (w >> 24) & 1
        u = (w >> 23) & 1
        imm = (w >> 22) & 1
        wb = (w >> 21) & 1
        l = (w >> 20) & 1
        rn = (w >> 16) & 0xF
        rd = (w >> 12) & 0xF
        sh = (w >> 5) & 3
        if imm:
            offe = hx(((w >> 4) & 0xF0) | (w & 0xF))
        else:
            offe = "c->r[%d]" % (w & 0xF)
        sign = "+" if u else "-"
        base = hx(a + 8) if rn == 15 else "c->r[%d]" % rn
        if rn == 15 and imm and l and p and not wb and sh in (1, 2, 3):
            off = ((w >> 4) & 0xF0) | (w & 0xF)
            addr = (a + 8 + (off if u else -off)) & 0xFFFFFFFF
            out.append("t0 = %s;" % hx(addr))
        else:
            out.append("t0 = %s;" % base)
            if p:
                out.append("t0 = t0 %s %s;" % (sign, offe))
        if l:
            fn = {1: "rd16u", 2: "rd8s", 3: "rd16s"}[sh]
            out.append("t3 = %s_%s(c, t0);" % (self.m, fn))
        elif sh == 1:
            out.append("%s_wr16(c, t0, (u16)c->r[%d]);" % (self.m, rd))
        elif sh == 2:  # LDRD
            out.append("t3 = %s_rd32(c, t0); t2 = %s_rd32(c, t0 + 4);" % (self.m, self.m))
        else:  # STRD
            out.append("%s_wr32(c, t0, c->r[%d]); %s_wr32(c, t0 + 4, c->r[%d]);" % (self.m, rd, self.m, rd + 1))
        if not p:
            out.append("c->r[%d] = t0 %s %s;" % (rn, sign, offe))
        elif wb:
            out.append("c->r[%d] = t0;" % rn)
        if l:
            out.append("c->r[%d] = t3;" % rd)
        elif sh == 2:
            out.append("c->r[%d] = t3; c->r[%d] = t2;" % (rd, rd + 1))

    def span_store(self, out, base, vals):
        """Block store of vals at ascending addresses from base, as a call to the function for the
        register list (block_helpers). That function stores directly if the whole block is in
        plainly mapped memory (m9_span and m7_span in rt.h), otherwise through rt_stm9 or
        rt_stm7. vals are (register, expression) pairs. Register 15 is the stored PC."""
        mask = sum(1 << r for r, _ in vals)
        assert all(v == "c->r[%d]" % r for r, v in vals if r != 15)
        BLOCK_SHAPES.add((self.m[1], "st", mask))
        pcv = next((", " + v for r, v in vals if r == 15), "")
        out.append("rt%s_st_%04X(c, %s%s);" % (self.m[1], mask, base, pcv))

    def span_load(self, out, base, regs, pcvar="t3"):
        """Block load into regs at ascending addresses from base, like span_store. Register 15 is
        loaded into pcvar."""
        mask = sum(1 << r for r in regs)
        BLOCK_SHAPES.add((self.m[1], "ld", mask))
        out.append("%srt%s_ld_%04X(c, %s);" % ((pcvar + " = ") if 15 in regs else "", self.m[1], mask, base))

    def arm_ldm(self, a, w, out, flow):
        p = (w >> 24) & 1
        u = (w >> 23) & 1
        s = (w >> 22) & 1
        wb = (w >> 21) & 1
        l = (w >> 20) & 1
        rn = (w >> 16) & 0xF
        rl = w & 0xFFFF
        regs = [i for i in range(16) if rl >> i & 1]
        n = len(regs)
        if n == 0:
            self.problems.append("%08X: empty register list" % a)
            return
        out.append("t0 = c->r[%d];" % rn)
        if u:
            start = "t0 + 4" if p else "t0"
            final = "t0 + %d" % (4 * n)
        else:
            start = "t0 - %d" % (4 * n) if p else "t0 - %d" % (4 * n - 4)
            final = "t0 - %d" % (4 * n)
        out.append("t1 = %s;" % start)
        user = s and not (l and 15 in regs)
        span = self.m in ("m9", "m7") and not user and n >= 2
        if not l and span:
            self.span_store(out, "t1", [(r, hx(a + 12) if r == 15 else "c->r[%d]" % r) for r in regs])
            if wb:
                out.append("c->r[%d] = %s;" % (rn, final))
            return
        if not l:
            for k, r in enumerate(regs):
                if r == 15:
                    v = hx(a + 12)
                elif user and r >= 8:
                    v = "rt_user_reg(c, %d)" % r
                else:
                    v = "c->r[%d]" % r
                out.append("%s_wr32(c, t1 + %d, %s);" % (self.m, 4 * k, v))
            if wb:
                out.append("c->r[%d] = %s;" % (rn, final))
            return
        if wb:
            out.append("c->r[%d] = %s;" % (rn, final))
        if user:
            out.append("rt_user_bank_load_begin(c);")
        if span:
            self.span_load(out, "t1", regs)
        for k, r in enumerate(regs if not span else []):
            if r == 15:
                out.append("t3 = %s_rd32(c, t1 + %d);" % (self.m, 4 * k))
            elif user and r >= 8:
                out.append("rt_set_user_reg(c, %d, %s_rd32(c, t1 + %d));" % (r, self.m, 4 * k))
            else:
                out.append("c->r[%d] = %s_rd32(c, t1 + %d);" % (r, self.m, 4 * k))
        if 15 in regs:
            if s:
                out.append("rt_restore_cpsr(c);")
                self.pc_write("t3", out, xret=True)
            else:
                self.pc_write("t3", out)
            flow.fall = False

    def arm_misc(self, a, w, out, flow):
        """Multiplies, swaps, MRS/MSR, BX, CLZ and the DSP instructions. Returns True if w is one of
        them."""
        # BX / BLX register
        if (w & 0x0FFFFFF0) == 0x012FFF10:
            rm = w & 0xF
            self.pc_write("c->r[%d]" % rm, out)
            flow.fall = False
            return True
        if (w & 0x0FFFFFF0) == 0x012FFF30:
            rm = w & 0xF
            out.append("t0 = c->r[%d]; c->r[14] = %s;" % (rm, hx(a + 4)))
            out.append("np = rt_call(c, t0 & ~1u); if (np != %s) goto dyn;" % hx(a + 4))
            flow.lrtargets.append(a + 4)
            return True
        # CLZ
        if (w & 0x0FFF0FF0) == 0x016F0F10:
            out.append("c->r[%d] = rt_clz(c->r[%d]);" % ((w >> 12) & 0xF, w & 0xF))
            return True
        # MRS
        if (w & 0x0FBF0FFF) == 0x010F0000:
            rd = (w >> 12) & 0xF
            out.append("c->r[%d] = %s;" % (rd, "rt_get_spsr(c)" if w & (1 << 22) else "rt_get_cpsr(c)"))
            return True
        # MSR reg / imm
        if (w & 0x0FB0FFF0) == 0x0120F000 or (w & 0x0FB0F000) == 0x0320F000:
            if w & (1 << 25):
                v = hx(ror32(w & 0xFF, ((w >> 8) & 0xF) * 2))
            else:
                v = "c->r[%d]" % (w & 0xF)
            fm = (w >> 16) & 0xF
            mask = 0
            for i in range(4):
                if fm >> i & 1:
                    mask |= 0xFF << (8 * i)
            if w & (1 << 22):
                out.append("rt_set_spsr(c, %s, %s);" % (v, hx(mask)))
            else:
                out.append("rt_set_cpsr(c, %s, %s);" % (v, hx(mask)))
                if fm & 1:
                    out.append("if ((np = rt_check_irq(c, %s)) != 0) goto dyn;" % hx(a + 4))
                    # A thread switched out by that interrupt resumes here (save states).
                    flow.lrtargets.append(a + 4)
            return True
        # Multiplies
        if (w & 0x0FC000F0) == 0x00000090:
            acc = (w >> 21) & 1
            s = (w >> 20) & 1
            rd = (w >> 16) & 0xF
            rn = (w >> 12) & 0xF
            rs = (w >> 8) & 0xF
            rm = w & 0xF
            e = "c->r[%d] * c->r[%d]" % (rm, rs) + (" + c->r[%d]" % rn if acc else "")
            out.append("t3 = %s; c->r[%d] = t3;" % (e, rd))
            if s:
                out.append("c->n = t3 >> 31; c->z = t3 == 0;")
            return True
        if (w & 0x0F8000F0) == 0x00800090:
            sgn = (w >> 22) & 1
            acc = (w >> 21) & 1
            s = (w >> 20) & 1
            hi = (w >> 16) & 0xF
            lo = (w >> 12) & 0xF
            rs = (w >> 8) & 0xF
            rm = w & 0xF
            if sgn:
                out.append("t64 = (u64)((s64)(s32)c->r[%d] * (s64)(s32)c->r[%d]);" % (rm, rs))
            else:
                out.append("t64 = (u64)c->r[%d] * (u64)c->r[%d];" % (rm, rs))
            if acc:
                out.append("t64 += ((u64)c->r[%d] << 32) | c->r[%d];" % (hi, lo))
            out.append("c->r[%d] = (u32)t64; c->r[%d] = (u32)(t64 >> 32);" % (lo, hi))
            if s:
                out.append("c->n = (u32)(t64 >> 63); c->z = t64 == 0;")
            return True
        # SWP / SWPB
        if (w & 0x0FB00FF0) == 0x01000090:
            b = (w >> 22) & 1
            rn = (w >> 16) & 0xF
            rd = (w >> 12) & 0xF
            rm = w & 0xF
            if b:
                out.append("t0 = c->r[%d]; t3 = %s_rd8(c, t0); %s_wr8(c, t0, c->r[%d]); c->r[%d] = t3;"
                           % (rn, self.m, self.m, rm, rd))
            else:
                out.append("t0 = c->r[%d]; t3 = %s_rd32r(c, t0); %s_wr32(c, t0, c->r[%d]); c->r[%d] = t3;"
                           % (rn, self.m, self.m, rm, rd))
            return True
        # QADD/QSUB/QDADD/QDSUB
        if (w & 0x0F900FF0) == 0x01000050:
            op = (w >> 21) & 3
            rn = (w >> 16) & 0xF
            rd = (w >> 12) & 0xF
            rm = w & 0xF
            fn = ["rt_qadd", "rt_qsub", "rt_qdadd", "rt_qdsub"][op]
            out.append("c->r[%d] = %s(c, c->r[%d], c->r[%d]);" % (rd, fn, rm, rn))
            return True
        # Signed halfword multiplies (ARMv5E)
        if (w & 0x0F900090) == 0x01000080:
            op = (w >> 21) & 3
            rd = (w >> 16) & 0xF
            rn = (w >> 12) & 0xF
            rs = (w >> 8) & 0xF
            rm = w & 0xF
            x = (w >> 5) & 1
            y = (w >> 6) & 1
            hm = "(s32)(s16)(c->r[%d] >> %d)" % (rm, 16 if x else 0)
            hs = "(s32)(s16)(c->r[%d] >> %d)" % (rs, 16 if y else 0)
            if op == 0:  # SMLAxy
                out.append("c->r[%d] = rt_qacc(c, (u32)(%s * %s), c->r[%d]);" % (rd, hm, hs, rn))
            elif op == 1:
                hs1 = "(s64)(s16)(c->r[%d] >> %d)" % (rs, 16 if y else 0)
                prod = "(u32)(((s64)(s32)c->r[%d] * %s) >> 16)" % (rm, hs1)
                if x:  # SMULWy
                    out.append("c->r[%d] = %s;" % (rd, prod))
                else:  # SMLAWy
                    out.append("c->r[%d] = rt_qacc(c, %s, c->r[%d]);" % (rd, prod, rn))
            elif op == 2:  # SMLALxy
                out.append("t64 = (((u64)c->r[%d] << 32) | c->r[%d]) + (u64)(s64)(%s * %s);"
                           % (rd, rn, hm, hs))
                out.append("c->r[%d] = (u32)t64; c->r[%d] = (u32)(t64 >> 32);" % (rn, rd))
            else:  # SMULxy
                out.append("c->r[%d] = (u32)(%s * %s);" % (rd, hm, hs))
            return True
        return False

    def arm(self, a, w):
        out = []
        flow = Flow()
        cond = w >> 28
        if cond == 0xF:
            if (w & 0x0E000000) == 0x0A000000:  # BLX imm
                off = ((w & 0xFFFFFF) ^ 0x800000) - 0x800000
                t = a + 8 + off * 4 + ((w >> 24) & 1) * 2
                self.call(a, t, a + 4, out, flow, thumb_target=True)
                return 4, out, flow
            if (w & 0x0D70F000) == 0x0550F000:  # PLD
                return 4, ["/* pld */"], flow
            out.append("rt_undefined(c, %s);" % hx(a))
            self.problems.append("%08X: undefined %08X" % (a, w))
            return 4, out, flow
        body = []
        t = (w >> 25) & 7
        if t == 5:  # B / BL
            off = ((w & 0xFFFFFF) ^ 0x800000) - 0x800000
            tgt = (a + 8 + off * 4) & 0xFFFFFFFF
            if w & (1 << 24):
                self.call(a, tgt, a + 4, body, flow)
            else:
                self.branch(a, tgt, body, flow)
                flow.fall = False
        elif t in (0, 1) and self.arm_misc(a, w, body, flow):
            pass
        elif t == 0 and (w & 0x90) == 0x90 and (w & 0x60):
            self.arm_ldst_h(a, w, body, flow)
        elif t in (0, 1):
            self.arm_dp(a, w, body, flow)
        elif t in (2, 3):
            if t == 3 and (w & 0x10):
                body.append("rt_undefined(c, %s);" % hx(a))
                self.problems.append("%08X: undefined media op %08X" % (a, w))
            else:
                self.arm_ldst(a, w, body, flow)
        elif t == 4:
            self.arm_ldm(a, w, body, flow)
        elif t == 7:
            if w & (1 << 24):  # SWI
                body.append("if ((np = rt_swi(c, %s, %s)) != 0) goto dyn;" % (hx((w >> 16) & 0xFF), hx(a + 4)))
                flow.lrtargets.append(a + 4)
            elif (w & 0x0F000010) == 0x0E000010:  # MCR/MRC
                cp = (w >> 8) & 0xF
                op1 = (w >> 21) & 7
                crn = (w >> 16) & 0xF
                rd = (w >> 12) & 0xF
                op2 = (w >> 5) & 7
                crm = w & 0xF
                if w & (1 << 20):
                    body.append("t3 = rt_mrc(c, %d, %d, %d, %d, %d);" % (cp, op1, crn, crm, op2))
                    if rd != 15:
                        body.append("c->r[%d] = t3;" % rd)
                    else:
                        body.append("c->n = t3 >> 31; c->z = (t3 >> 30) & 1; c->cf = (t3 >> 29) & 1; c->v = (t3 >> 28) & 1;")
                else:
                    body.append("if ((np = rt_mcr(c, %d, %d, %d, %d, %d, c->r[%d], %s)) != 0) goto dyn;"
                                % (cp, op1, crn, crm, op2, rd, hx(a + 4)))
                    flow.lrtargets.append(a + 4)
            else:
                body.append("/* coprocessor op %08X ignored */" % w)
        else:  # t == 6: coprocessor load/store
            body.append("/* coprocessor transfer %08X ignored */" % w)
        if cond != 0xE:
            out.append("if (%s) {" % COND[cond])
            out += ["    " + x for x in body]
            out.append("}")
            flow.fall = True
        else:
            out += body
        return 4, out, flow

    # ------------------------------------------------------------------ Thumb
    def thumb_insn(self, a, h):
        out = []
        flow = Flow()
        m = self.m
        top = h >> 11
        if top <= 2:  # shift by immediate
            op = top
            off = (h >> 6) & 0x1F
            rs = (h >> 3) & 7
            rd = h & 7
            if op == 0:
                if off == 0:
                    out.append("t3 = c->r[%d];" % rs)
                else:
                    out.append("c->cf = (c->r[%d] >> %d) & 1; t3 = c->r[%d] << %d;" % (rs, 32 - off, rs, off))
            elif op == 1:
                if off == 0:
                    out.append("c->cf = c->r[%d] >> 31; t3 = 0;" % rs)
                else:
                    out.append("c->cf = (c->r[%d] >> %d) & 1; t3 = c->r[%d] >> %d;" % (rs, off - 1, rs, off))
            else:
                if off == 0:
                    out.append("c->cf = c->r[%d] >> 31; t3 = (u32)((s32)c->r[%d] >> 31);" % (rs, rs))
                else:
                    out.append("c->cf = (c->r[%d] >> %d) & 1; t3 = (u32)((s32)c->r[%d] >> %d);" % (rs, off - 1, rs, off))
            out.append("c->r[%d] = t3; c->n = t3 >> 31; c->z = t3 == 0;" % rd)
        elif top == 3:  # add/sub
            i = (h >> 10) & 1
            sub = (h >> 9) & 1
            rn = (h >> 6) & 7
            rs = (h >> 3) & 7
            rd = h & 7
            v = str(rn) + "u" if i else "c->r[%d]" % rn
            out.append("c->r[%d] = rt_%s(c, c->r[%d], %s);" % (rd, "subs" if sub else "adds", rs, v))
        elif top <= 7:  # mov/cmp/add/sub imm8
            op = top - 4
            rd = (h >> 8) & 7
            imm = h & 0xFF
            if op == 0:
                out.append("c->r[%d] = %du; c->n = 0; c->z = %d;" % (rd, imm, int(imm == 0)))
            elif op == 1:
                out.append("rt_subs(c, c->r[%d], %du);" % (rd, imm))
            elif op == 2:
                out.append("c->r[%d] = rt_adds(c, c->r[%d], %du);" % (rd, rd, imm))
            else:
                out.append("c->r[%d] = rt_subs(c, c->r[%d], %du);" % (rd, rd, imm))
        elif top == 8:
            if (h >> 10) & 1 == 0:  # ALU ops
                op = (h >> 6) & 0xF
                rs = (h >> 3) & 7
                rd = h & 7
                d = "c->r[%d]" % rd
                s_ = "c->r[%d]" % rs
                nz = "c->n = t3 >> 31; c->z = t3 == 0;"
                if op == 0: out.append("t3 = %s & %s; %s = t3; %s" % (d, s_, d, nz))
                elif op == 1: out.append("t3 = %s ^ %s; %s = t3; %s" % (d, s_, d, nz))
                elif op == 2: out.append("t3 = rt_lsl_c(c, %s, %s & 0xFF, &sc); if (%s & 0xFF) c->cf = sc; %s = t3; %s" % (d, s_, s_, d, nz))
                elif op == 3: out.append("t3 = rt_lsr_c(c, %s, %s & 0xFF, &sc); if (%s & 0xFF) c->cf = sc; %s = t3; %s" % (d, s_, s_, d, nz))
                elif op == 4: out.append("t3 = rt_asr_c(c, %s, %s & 0xFF, &sc); if (%s & 0xFF) c->cf = sc; %s = t3; %s" % (d, s_, s_, d, nz))
                elif op == 5: out.append("%s = rt_adcs(c, %s, %s);" % (d, d, s_))
                elif op == 6: out.append("%s = rt_sbcs(c, %s, %s);" % (d, d, s_))
                elif op == 7: out.append("t3 = rt_ror_c(c, %s, %s & 0xFF, &sc); if (%s & 0xFF) c->cf = sc; %s = t3; %s" % (d, s_, s_, d, nz))
                elif op == 8: out.append("t3 = %s & %s; %s" % (d, s_, nz))
                elif op == 9: out.append("%s = rt_subs(c, 0, %s);" % (d, s_))
                elif op == 10: out.append("rt_subs(c, %s, %s);" % (d, s_))
                elif op == 11: out.append("rt_adds(c, %s, %s);" % (d, s_))
                elif op == 12: out.append("t3 = %s | %s; %s = t3; %s" % (d, s_, d, nz))
                elif op == 13: out.append("t3 = %s * %s; %s = t3; %s" % (d, s_, d, nz))
                elif op == 14: out.append("t3 = %s & ~%s; %s = t3; %s" % (d, s_, d, nz))
                else: out.append("t3 = ~%s; %s = t3; %s" % (s_, d, nz))
            else:  # hi register ops / BX
                op = (h >> 8) & 3
                h1 = (h >> 7) & 1
                h2 = (h >> 6) & 1
                rs = ((h >> 3) & 7) | (h2 << 3)
                rd = (h & 7) | (h1 << 3)
                sv = hx(a + 4) if rs == 15 else "c->r[%d]" % rs
                dv = hx(a + 4) if rd == 15 else "c->r[%d]" % rd
                if op == 0:
                    if rd == 15:
                        self.pc_write("%s + %s" % (dv, sv), out)
                        flow.fall = False
                    else:
                        out.append("c->r[%d] = %s + %s;" % (rd, dv, sv))
                elif op == 1:
                    out.append("rt_subs(c, %s, %s);" % (dv, sv))
                elif op == 2:
                    if rd == 15:
                        self.pc_write(sv, out)
                        flow.fall = False
                    else:
                        out.append("c->r[%d] = %s;" % (rd, sv))
                        if rd == 14 and rs == 15:
                            flow.lrtargets.append(a + 4)
                else:
                    if h1:  # BLX reg
                        out.append("t0 = %s; c->r[14] = %s;" % (sv, hx(a + 3)))
                        out.append("np = rt_call(c, t0 & ~1u); if (np != %s) goto dyn;" % hx(a + 2))
                        flow.lrtargets.append(a + 2)
                    else:
                        self.pc_write(sv, out)
                        flow.fall = False
        elif top == 9:  # PC-relative load
            rd = (h >> 8) & 7
            addr = ((a + 4) & ~3) + (h & 0xFF) * 4
            v = self.img.u32(addr)
            if v is not None:
                out.append("c->r[%d] = %s; /* =%08X */" % (rd, hx(v), addr))
            else:
                out.append("c->r[%d] = %s_rd32(c, %s);" % (rd, m, hx(addr)))
        elif top in (10, 11):  # load/store with register offset
            op = (h >> 9) & 7
            ro = (h >> 6) & 7
            rb = (h >> 3) & 7
            rd = h & 7
            ea = "c->r[%d] + c->r[%d]" % (rb, ro)
            if op == 0: out.append("%s_wr32(c, %s, c->r[%d]);" % (m, ea, rd))
            elif op == 1: out.append("%s_wr16(c, %s, (u16)c->r[%d]);" % (m, ea, rd))
            elif op == 2: out.append("%s_wr8(c, %s, (u8)c->r[%d]);" % (m, ea, rd))
            elif op == 3: out.append("c->r[%d] = %s_rd8s(c, %s);" % (rd, m, ea))
            elif op == 4: out.append("c->r[%d] = %s_rd32r(c, %s);" % (rd, m, ea))
            elif op == 5: out.append("c->r[%d] = %s_rd16u(c, %s);" % (rd, m, ea))
            elif op == 6: out.append("c->r[%d] = %s_rd8(c, %s);" % (rd, m, ea))
            else: out.append("c->r[%d] = %s_rd16s(c, %s);" % (rd, m, ea))
        elif top in (12, 13, 14, 15):  # load/store imm offset
            b = (h >> 12) & 1
            l = (h >> 11) & 1
            off = (h >> 6) & 0x1F
            rb = (h >> 3) & 7
            rd = h & 7
            off = off if b else off * 4
            ea = "c->r[%d] + %du" % (rb, off)
            if l:
                out.append("c->r[%d] = %s_rd%s(c, %s);" % (rd, m, "8" if b else "32r", ea))
            else:
                out.append("%s_wr%s(c, %s, c->r[%d]);" % (m, "8" if b else "32", ea, rd))
        elif top in (16, 17):  # halfword imm
            l = (h >> 11) & 1
            off = ((h >> 6) & 0x1F) * 2
            rb = (h >> 3) & 7
            rd = h & 7
            ea = "c->r[%d] + %du" % (rb, off)
            if l:
                out.append("c->r[%d] = %s_rd16u(c, %s);" % (rd, m, ea))
            else:
                out.append("%s_wr16(c, %s, (u16)c->r[%d]);" % (m, ea, rd))
        elif top in (18, 19):  # SP-relative
            l = (h >> 11) & 1
            rd = (h >> 8) & 7
            ea = "c->r[13] + %du" % ((h & 0xFF) * 4)
            if l:  # the stack pointer is word aligned: no rotation
                out.append("c->r[%d] = %s_rd32(c, %s);" % (rd, m, ea))
            else:
                out.append("%s_wr32(c, %s, c->r[%d]);" % (m, ea, rd))
        elif top in (20, 21):  # load address
            sp = (h >> 11) & 1
            rd = (h >> 8) & 7
            imm = (h & 0xFF) * 4
            if sp:
                out.append("c->r[%d] = c->r[13] + %du;" % (rd, imm))
            else:
                v = ((a + 4) & ~3) + imm
                out.append("c->r[%d] = %s;" % (rd, hx(v)))
                if rd == 14:
                    flow.lrtargets.append(v)
        elif top in (22, 23):
            if (h & 0xFF00) == 0xB000:  # add sp, #imm
                imm = (h & 0x7F) * 4
                out.append("c->r[13] %s= %du;" % ("-" if h & 0x80 else "+", imm))
            elif (h & 0xF600) == 0xB400:  # push/pop
                l = (h >> 11) & 1
                r = (h >> 8) & 1
                rl = h & 0xFF
                regs = [i for i in range(8) if rl >> i & 1]
                if l and m in ("m9", "m7") and len(regs) + r >= 2:
                    out.append("t1 = c->r[13];")
                    self.span_load(out, "t1", regs + ([15] if r else []))
                    out.append("c->r[13] = t1 + %d;" % (4 * (len(regs) + r)))
                    if r:
                        self.pc_write("t3", out)
                        flow.fall = False
                elif l:
                    out.append("t1 = c->r[13];")
                    k = 0
                    for rr in regs:
                        out.append("c->r[%d] = %s_rd32(c, t1 + %d);" % (rr, m, 4 * k))
                        k += 1
                    if r:
                        out.append("t3 = %s_rd32(c, t1 + %d);" % (m, 4 * k))
                        k += 1
                    out.append("c->r[13] = t1 + %d;" % (4 * k))
                    if r:
                        self.pc_write("t3", out)
                        flow.fall = False
                elif m in ("m9", "m7") and len(regs) + r >= 2:
                    n = len(regs) + r
                    out.append("t1 = c->r[13] - %d;" % (4 * n))
                    self.span_store(out, "t1", [(rr, "c->r[%d]" % rr) for rr in regs] +
                                    ([(14, "c->r[14]")] if r else []))
                    out.append("c->r[13] = t1;")
                else:
                    n = len(regs) + r
                    out.append("t1 = c->r[13] - %d;" % (4 * n))
                    k = 0
                    for rr in regs:
                        out.append("%s_wr32(c, t1 + %d, c->r[%d]);" % (m, 4 * k, rr))
                        k += 1
                    if r:
                        out.append("%s_wr32(c, t1 + %d, c->r[14]);" % (m, 4 * k))
                    out.append("c->r[13] = t1;")
            elif (h & 0xFF00) == 0xBE00:
                out.append("/* bkpt */")
            else:
                out.append("rt_undefined(c, %s);" % hx(a))
                self.problems.append("%08X: undefined thumb %04X" % (a, h))
        elif top in (24, 25):  # ldmia/stmia
            l = (h >> 11) & 1
            rb = (h >> 8) & 7
            rl = h & 0xFF
            regs = [i for i in range(8) if rl >> i & 1]
            out.append("t1 = c->r[%d];" % rb)
            if m in ("m9", "m7") and len(regs) >= 2:
                if l:
                    out.append("c->r[%d] = t1 + %d;" % (rb, 4 * len(regs)))
                    self.span_load(out, "t1", regs)
                else:
                    self.span_store(out, "t1", [(rr, "c->r[%d]" % rr) for rr in regs])
                    out.append("c->r[%d] = t1 + %d;" % (rb, 4 * len(regs)))
            elif l:
                out.append("c->r[%d] = t1 + %d;" % (rb, 4 * len(regs)))
                for k, rr in enumerate(regs):
                    out.append("c->r[%d] = %s_rd32(c, t1 + %d);" % (rr, m, 4 * k))
            else:
                for k, rr in enumerate(regs):
                    out.append("%s_wr32(c, t1 + %d, c->r[%d]);" % (m, 4 * k, rr))
                out.append("c->r[%d] = t1 + %d;" % (rb, 4 * len(regs)))
        elif top in (26, 27):  # conditional branch / SWI
            cond = (h >> 8) & 0xF
            if cond == 0xF:
                out.append("if ((np = rt_swi(c, %du, %s)) != 0) goto dyn;" % (h & 0xFF, hx(a + 2)))
                flow.lrtargets.append(a + 2)
            elif cond == 0xE:
                out.append("rt_undefined(c, %s);" % hx(a))
            else:
                off = ((h & 0xFF) ^ 0x80) - 0x80
                t = a + 4 + off * 2
                body = []
                self.branch(a, t, body, flow)
                out.append("if (%s) {" % COND[cond])
                out += ["    " + x for x in body]
                out.append("}")
        elif top == 28:  # B
            off = ((h & 0x7FF) ^ 0x400) - 0x400
            self.branch(a, a + 4 + off * 2, out, flow)
            flow.fall = False
        elif top == 30:  # BL/BLX prefix
            h2 = self.img.u16(a + 2)
            if h2 is None or (h2 >> 11) not in (29, 31):
                # a lone prefix only sets lr
                off = ((h & 0x7FF) ^ 0x400) - 0x400
                out.append("c->r[14] = %s;" % hx(a + 4 + (off << 12)))
                return 2, out, flow
            off = ((((h & 0x7FF) << 11) | (h2 & 0x7FF)) ^ 0x200000) - 0x200000
            t = a + 4 + off * 2
            if (h2 >> 11) == 29:
                t &= ~3
            self.call(a, t, a + 5, out, flow, thumb_target=(h2 >> 11) == 31)
            flow.lrtargets = [a + 4]
            return 4, out, flow
        else:  # 29 / 31 without prefix
            out.append("rt_undefined(c, %s);" % hx(a))
            self.problems.append("%08X: lone BL suffix" % a)
        return 2, out, flow

    # ------------------------------------------------------------------ driver
    def v_return(self, a):
        """Whether the instruction at a is a return: bx lr, mov pc, lr, or pc loaded from the stack
        (pop, ldr pc, [sp], #4)."""
        if self.thumb:
            h = self.img.u16(a)
            return h is not None and (h == 0x4770 or (h & 0xFF00) == 0xBD00)
        w = self.img.u32(a)
        if w is None:
            return False
        w &= 0x0FFFFFFF
        return (w == 0x012FFF1E or w == 0x01A0F00E or w == 0x049DF004 or
                ((w & 0x0E100000) == 0x08100000 and (w >> 16) & 15 == 13 and w & 0x8000))

    def v_leave(self, a, text, call, flow):
        """F_V if V may be read where the function hands over at a, else 0."""
        me = (self.cpu, self.start)
        if V_OFF:
            return F_V
        if any(s in text for s in FLAG_UNKNOWN):
            if "outside known code" in text and me in V_RET and not V_ALL[0]:
                V_ALL[0] = "jump outside known code at %08X" % a
            return F_V
        if any(s in text for s in ("rt_check_irq(", "rt_mcr(", "rt_swi(")):
            # The thread resumes here. An interrupt saves the flags in the SPSR and restores them on
            # return. A system call or a wait for an interrupt leaves V alone. So V is carried, not
            # read.
            return 0
        if call:
            g = flow.call
            if "rt_call(c, t" in text:
                return F_V if V_IND_IN[0] else 0  # through a pointer
            if g is None or "rt_call(" in text:
                return F_V  # to an address with no function
            return F_V if (self.cpu, g) in V_IN else 0
        m = RE_CALLEE.search(text)
        if m and m.group(1) and "rt_call(" not in text:
            h = int(m.group(1), 16)  # a jump to another function's entry
            V_TAIL.add((self.cpu, self.start, h))
            return F_V if (self.cpu, h) in V_IN or me in V_RET or V_ALL[0] else 0
        if self.v_return(a):
            return F_V if me in V_RET else 0
        size = self.insns[a][0]
        prev = self.insns.get(a - size)
        if prev is not None and a + size in prev[2].lrtargets:
            return F_V if V_IND_IN[0] else 0  # "mov lr, pc / bx rN": a call through a pointer
        if me in V_RET and not V_ALL[0]:
            V_ALL[0] = "jump through a register at %08X" % a
        return F_V if V_IND_IN[0] or me in V_RET else 0

    def v_thru(self, calls):
        """Whether V may reach the caller unwritten: whether some path from the entry to a return,
        or to a jump out to code that may leave V alone, has no instruction that always writes V."""
        seen = set()
        work = [self.start]
        while work:
            a = work.pop()
            if a in seen or a not in self.insns:
                continue
            seen.add(a)
            size, lines, flow = self.insns[a]
            text = " ".join(lines)
            cond, reads, kills = flag_info(lines)[:3]
            if a in calls and "if (np != " in text:
                g = flow.call
                if g is None or "rt_call(" in text or (self.cpu, g) in V_THRU:
                    work += flow.lrtargets
                continue
            if "goto dyn" in text and "rt_service(" not in text and \
                    not any(x in text for x in ("rt_check_irq(", "rt_mcr(", "rt_swi(")):
                m = RE_CALLEE.search(text)
                if not (m and m.group(1)) or (self.cpu, int(m.group(1), 16)) in V_THRU or self.v_return(a):
                    return True  # back to the caller, or out to code that may leave V alone
            if kills & F_V:
                continue
            work += flow.targets
            work += flow.lrtargets
            if flow.fall:
                work.append(a + size)
        return False

    def v_facts(self, calls, live_in):
        """Adds what this function shows about V to V_IN, V_RET, V_THRU and V_ALL. live_in includes
        the flags read into a copy of the status register."""
        me = (self.cpu, self.start)
        if live_in.get(self.start, 0) & F_V:
            V_IN.add(me)
        if me not in V_THRU and self.v_thru(calls):
            V_THRU.add(me)
        for a in calls:
            flow = self.insns[a][2]
            if any(live_in.get(t, 0) & F_V for t in flow.lrtargets):
                text = " ".join(self.insns[a][1])
                if flow.call is not None and "rt_call(" not in text:
                    V_RET.add((self.cpu, flow.call))
                elif not V_ALL[0]:
                    V_ALL[0] = "V read after a call through a pointer at %08X" % a

    def fuse_flags(self, rewrite=True):
        """Removes unneeded flag updates. Returns True if the function needs fa and fb.

        Conditional instructions after a compare, with no label between, test its operands (kept
        in fa and fb) instead of the flags. The compare then stores only the flags something
        still reads.

        Flags are taken to be dead at calls, at returns and at entry, as in compiled code.
        Functions that break this are added to FLAG_VIOLATIONS. At labels, where a thread may
        resume, the flags that are read are always in the register file."""
        addrs = sorted(self.insns)
        info = {}
        calls = set()
        returns = (self.cpu, self.start) in FLAG_RET
        for a in addrs:
            size, lines, flow = self.insns[a]
            cond, reads, kills, writes, soft, ikills = flag_info(lines)
            text = " ".join(lines)
            # A call leaves a return address. Interrupt checks and system calls also have one, where
            # the thread resumes, but leave the flags alone.
            call = bool(flow.lrtargets) and not any(s in text for s in ("rt_check_irq(", "rt_mcr(", "rt_swi("))
            if "goto dyn" in text:
                # the flags that the function called or jumped to reads on entry
                for m in RE_CALLEE.finditer(text):
                    reads |= FLAG_ENTRY.get((self.cpu, int(m.group(1) or m.group(2), 16)), 0)
                if call or "rt_service(" not in text:
                    reads |= self.v_leave(a, text, call, flow)  # into another function, or back
                if returns and not call:
                    # This function's callers read the flags it leaves with. If it jumps to another
                    # function's entry, that function returns them.
                    reads |= F_ALL
                    if not flow.targets:
                        for m in RE_CALLEE.finditer(text):
                            t = int(m.group(1) or m.group(2), 16)
                            if (self.cpu, t) not in FLAG_RET:
                                FLAG_VIOLATIONS.append(("ret", self.cpu, t, a, F_ALL))
            if call:
                calls.add(a)
            if call and "if (np != " in text:
                # The call itself, not a "mov lr, pc" before a jump. After it the flags are the
                # callee's, except that V may be the caller's if the callee does not write it.
                writes = F_ALL
                ikills = F_ALL if V_OFF or (flow.call is not None and "rt_call(" not in text and
                                            (self.cpu, flow.call) not in V_THRU) else F_ALL & ~F_V
                if cond is None:
                    kills = ikills
            info[a] = (cond, reads, kills, writes, soft, ikills)
        fused = {}    # a conditional instruction -> the compare whose operands it tests
        setters = {}  # a compare followed by such instructions -> (line, match)
        nzset = {}    # an instruction that sets N and Z from its result -> (line, match)
        for a in addrs:
            cond, reads, kills, writes, soft, ikills = info[a]
            size, lines, flow = self.insns[a]
            if cond is not None or a in calls:
                continue
            wl = [i for i, ln in enumerate(lines)
                  if any(s in ln for s in FLAG_SETTERS) or any(m.group(2) for m in RE_FLAG.finditer(ln))]
            conds = None
            if kills == F_ALL:
                if len(wl) != 1 or len(RE_SUBS.findall(lines[wl[0]])) != 1 or \
                        sum(lines[wl[0]].count(s) for s in FLAG_SETTERS) != 1:
                    continue
                setters[a] = (wl[0], RE_SUBS.search(lines[wl[0]]))
            else:
                # N and Z must be set in one statement and by nothing else in the instruction.
                nl = [i for i in wl if RE_NZ.search(lines[i])]
                nz = [i for i in wl if any(s in lines[i] for s in FLAG_SETTERS) or
                      any(m.group(2) and m.group(1) in "nz" for m in RE_FLAG.finditer(lines[i]))]
                if len(nl) != 1 or nz != nl or "if (" in lines[nl[0]] or len(RE_NZ.findall(lines[nl[0]])) != 1:
                    continue
                nzset[a] = (nl[0], RE_NZ.search(lines[nl[0]]))
                conds = NZ_CONDS
            if not flow.fall or flow.targets or flow.call is not None or flow.lrtargets:
                continue
            x = a + size
            while x in self.insns and x not in self.labels:
                c2, r2, k2, w2 = info[x][:4]
                if c2 is not None and (conds is None or c2 in conds):
                    fused[x] = a
                if w2 or not self.insns[x][2].fall:
                    break
                x += self.insns[x][0]
        def liveness(with_soft):
            """The flags that are read later, before (live_in) and after (live_out) each
            instruction. In the analysis, bits 0-3 are flags read in any case and bits 4-7 the
            same flags read only if Z is clear at that point (COND_GUARD)."""
            live_in = dict((a, 0) for a in addrs)
            live_out = dict((a, 0) for a in addrs)
            changed = True
            while changed:
                changed = False
                for a in reversed(addrs):
                    size, lines, flow = self.insns[a]
                    cond, reads, kills, writes, soft, ikills = info[a]
                    out = live_in.get(a + size, 0) if flow.fall else 0
                    for t in flow.targets:
                        out |= live_in.get(t, 0)
                    p, g = out & F_ALL, out >> 4
                    if cond == 1:
                        # Under NE. If it runs, it sets the flags those reads want. If not, Z is set
                        # and stays set.
                        g &= ~ikills
                    else:
                        p &= ~kills
                        g &= ~kills
                        if writes & F_Z:
                            p, g = p | g, 0  # the guarded reads depend on this Z
                    li = reads | (soft if with_soft else 0) | p | g << 4
                    if cond is not None and a not in fused:
                        gd = COND_GUARD.get(cond, 0)
                        li |= (COND_READS[cond] & ~gd) | gd << 4
                    live_out[a] = out
                    if li != live_in[a]:
                        live_in[a] = li
                        changed = True
            for d in (live_in, live_out):
                for a in d:
                    d[a] = (d[a] | d[a] >> 4) & F_ALL
            return live_in, live_out

        live_in, live_out = liveness(False)
        if live_in.get(self.start, 0) & ~FLAG_ENTRY.get((self.cpu, self.start), 0) & ~F_KEPT:
            FLAG_VIOLATIONS.append(("entry", self.cpu, self.start, live_in[self.start] & ~F_KEPT))
        for a in calls:
            size, lines, flow = self.insns[a]
            if flow.call is not None and (self.cpu, flow.call) in FLAG_RET:
                continue
            for t in flow.lrtargets:
                if live_in.get(t, 0) & ~F_KEPT:
                    FLAG_VIOLATIONS.append(("ret", self.cpu, flow.call, t, live_in[t] & ~F_KEPT))
        if not rewrite:
            if not V_OFF:
                self.v_facts(calls, liveness(True)[0])
            return False
        live_in, live_out = liveness(True)
        users = set(fused.values())
        for a, (i, m) in setters.items():
            size, lines, flow = self.insns[a]
            lines = list(lines)
            FLAG_STATS[0] += 1
            lo = live_out[a]
            if a in users:
                new = ("rt_subsf(c, %s, %s, &fa, &fb)" if lo & ~F_V else
                       "rt_subvf(c, %s, %s, &fa, &fb)" if lo else "rt_subf(%s, %s, &fa, &fb)") % m.groups()
            elif not lo & ~F_V:
                new = ("rt_subvs(c, %s, %s)" if lo else "(%s - %s)") % m.groups()
            else:
                continue
            FLAG_STATS[1] += 0 if lo & ~F_V else 1
            FLAG_STATS[3] += 1 if lo == F_V else 0
            lines[i] = lines[i][:m.start()] + new + lines[i][m.end():]
            self.insns[a] = (size, lines, flow)
        for a, (i, m) in nzset.items():
            size, lines, flow = self.insns[a]
            lines = list(lines)
            FLAG_STATS[4] += 1
            keep = live_out[a] & (F_N | F_Z)
            if a not in users and keep:
                continue
            new = (m.group(0) + " " if keep else "") + ("fa = %s; fb = 0;" % m.group(1) if a in users else "")
            FLAG_STATS[5] += 0 if keep else 1
            lines[i] = lines[i][:m.start()] + new + lines[i][m.end():]
            self.insns[a] = (size, lines, flow)
        for x in fused:
            size, lines, flow = self.insns[x]
            lines = list(lines)
            lines[0] = "if (%s) {" % COND_SUB[info[x][0]]
            self.insns[x] = (size, lines, flow)
            FLAG_STATS[2] += 1
        return bool(fused)

    def decode(self, a):
        if self.thumb:
            h = self.img.u16(a)
            if h is None:
                return None
            return self.thumb_insn(a, h)
        w = self.img.u32(a)
        if w is None:
            return None
        return self.arm(a, w)

    def run(self):
        work = [self.start] + [at for at, _ in self.extra]
        while work:
            a = work.pop()
            if a in self.insns:
                continue
            if self.end is not None and not (self.start <= a < self.end) and not self.in_extra(a):
                self.problems.append("%08X: flow leaves function" % a)
                continue
            r = self.decode(a)
            if r is None:
                self.problems.append("%08X: outside image" % a)
                continue
            size, lines, flow = r
            self.insns[a] = (size, lines, flow)
            for t in flow.targets:
                self.labels.add(t)
                work.append(t)
            for t in flow.lrtargets:
                if self.local(t) and self.img.u32(t & ~3) is not None and (
                        self.end is None or self.start <= t < self.end or self.in_extra(t)):
                    self.labels.add(t)
                    work.append(t)
            if flow.fall:
                nxt = a + size
                if nxt != self.start and nxt in self.entries and self.thumb is not None:
                    # Falls into the next function: a tail call.
                    self.insns[a] = (size, lines + ["np = %s; goto dyn; /* falls through */" % self.invoke(nxt)],
                                     flow)
                    flow.fall = False
                else:
                    work.append(nxt)

    def gx_ports(self):
        """Replaces word stores to known geometry engine addresses with RT_GX_PORT and RT_GX_FIFO
        (rt.h), which skip the memory accessor.

        A register's value is known where every path leaves the same constant in it. Calls are
        assumed to preserve r4 to r11. Nothing enforces that, so the emitted store checks the
        address at run time."""
        if self.cpu != 9 or self.thumb is not False:
            return 0
        insns = self.insns

        def step(a, st):
            w = self.img.u32(a)
            st = dict(st)
            always = (w >> 28) == 14
            rn, rd = (w >> 16) & 15, (w >> 12) & 15

            def kill(*rs):
                for r in rs:
                    st.pop(r, None)
                    if r == 13:  # the stack moved, so the frame slots are no longer valid
                        for k in [k for k in st if k >= 16]:
                            del st[k]

            def call():
                kill(0, 1, 2, 3, 12, 14)

            # A conditional return (addeq sp, sp, #n / popeq {..., pc}): if it is skipped, nothing
            # changed.
            if not always and (w >> 28) != 15:
                if (w & 0x0E108000) == 0x08108000:
                    return st
                nw = self.img.u32(a + 4)
                if (w & 0x0FEFF000) == 0x028DD000 and nw is not None and (nw >> 28) == (w >> 28) and \
                        (nw & 0x0E108000) == 0x08108000:
                    return st
            if (w >> 28) == 15:
                call()  # blx to an address
            elif (w & 0x0C000000) == 0x04000000 and not ((w >> 25 & 1) and (w >> 4 & 1)):
                load, pre, wb, imm = w >> 20 & 1, w >> 24 & 1, w >> 21 & 1, not (w >> 25 & 1)
                # A constant kept in the function's frame: key 16 + offset from sp.
                slot = 16 + (w & 0xFFC) if imm and rn == 13 and pre and not wb and (w >> 23 & 1) else None
                if load:
                    if rd == 15:
                        return {}
                    kill(rd)
                    if imm and rn == 15 and pre and not wb and always and not (w >> 22 & 1):
                        v = self.img.u32(a + 8 + (w & 0xFFF if w >> 23 & 1 else -(w & 0xFFF)))
                        if v is not None:
                            st[rd] = v
                    elif slot in st and always and not (w >> 22 & 1) and not (w & 3):
                        st[rd] = st[slot]
                elif slot is not None:
                    st.pop(slot, None)
                    if rd in st and always and not (w >> 22 & 1) and not (w & 3):
                        st[slot] = st[rd]
                elif rn == 13:
                    kill(13)
                if not pre or wb:
                    kill(rn)
            elif (w & 0x0E000000) == 0x02000000 and (w & 0x0FB00000) != 0x03200000:  # data processing, immediate
                op = w >> 21 & 15
                imm = ror32(w & 0xFF, ((w >> 8) & 0xF) * 2)
                if 8 <= op <= 11:
                    pass  # a compare writes no register
                elif rd == 15:
                    return {}
                elif always and op == 13:
                    st[rd] = imm
                elif always and op in (2, 4) and rn in st:
                    st[rd] = (st[rn] + (imm if op == 4 else -imm)) & 0xFFFFFFFF
                else:
                    kill(rd)
            elif (w & 0x0E000000) == 0x02000000:
                pass  # msr with a constant
            elif (w & 0x0E000090) == 0x00000090:
                if (w & 0x60) == 0:  # multiplies, swp
                    kill(rn, rd)
                elif w >> 20 & 1 or (w & 0x60) != 0x20:  # halfword and signed loads, ldrd, strd
                    if rd == 15:
                        return {}
                    if w >> 20 & 1:
                        kill(rd)
                    elif (w & 0x60) == 0x40:
                        kill(rd, rd + 1)  # ldrd
                    if not (w >> 24 & 1) or (w >> 21 & 1) or (rn == 13 and not (w >> 20 & 1)):
                        kill(rn)
                # a halfword store that moves its base or goes into the frame
                elif not (w >> 24 & 1) or (w >> 21 & 1) or rn == 13:
                    kill(rn)
            elif (w & 0x0E000000) == 0x00000000:
                op = w >> 21 & 15
                if (w >> 23 & 3) == 2 and not (w >> 20 & 1):  # bx, blx, clz, mrs, msr, saturating adds
                    if (w & 0x0FFFFFF0) == 0x012FFF30:
                        call()
                    elif (w & 0x0FFFFFF0) != 0x012FFF10 and (w & 0x0FB0FFF0) != 0x0120F000:
                        if rd == 15:
                            return {}
                        kill(rd)
                elif 8 <= op <= 11:
                    pass
                elif rd == 15:
                    return {}
                elif always and op == 13 and not (w & 0xFF0) and (w & 15) in st:
                    v = st[w & 15]  # a move from a register
                    kill(rd)
                    st[rd] = v
                else:
                    kill(rd)
            elif (w & 0x0E000000) == 0x08000000:  # block transfers
                if w >> 20 & 1:
                    if w & 0x8000:
                        return {}
                    kill(*[r for r in range(15) if w >> r & 1])
                if (w >> 21 & 1) or rn == 13:
                    kill(rn)
            elif (w & 0x0F000000) == 0x0A000000:
                pass  # a branch
            elif (w & 0x0F000000) == 0x0B000000:
                call()
            else:
                return {}
            return st

        state = {self.start: {}}
        work = [self.start]
        while work:
            a = work.pop()
            if a not in insns:
                continue
            size, lines, flow = insns[a]
            out = step(a, state[a])
            nxt = list(flow.targets) + list(flow.lrtargets)
            if flow.fall:
                nxt.append(a + size)
            for t in nxt:
                if t not in insns:
                    continue
                if t not in state:
                    state[t] = out
                    work.append(t)
                else:
                    m = {r: v for r, v in state[t].items() if out.get(r) == v}
                    if m != state[t]:
                        state[t] = m
                        work.append(t)
        n = 0
        for a in sorted(insns):
            size, lines, flow = insns[a]
            w = self.img.u32(a)
            rn, rd = (w >> 16) & 15, (w >> 12) & 15
            st = state.get(a)
            # Word stores with an immediate offset and no writeback.
            if st is None or (w & 0x0F700000) != 0x05000000 or rn not in st or rd == 15:
                continue
            addr = (st[rn] + (w & 0xFFF if w >> 23 & 1 else -(w & 0xFFF))) & 0xFFFFFFFF
            old = "m9_wr32(c, t0, c->r[%d]);" % rd
            if 0x04000400 <= addr < 0x04000600 and not addr & 3 and sum(old in l for l in lines) == 1:
                if addr < 0x04000440:
                    new = "RT_GX_FIFO(c, t0, c->r[%d]);" % rd
                else:
                    new = "RT_GX_PORT(c, t0, 0x%02X, c->r[%d]);" % ((addr - 0x04000400) >> 2, rd)
                insns[a] = (size, [l.replace(old, new) for l in lines], flow)
                n += 1
        return n

    def emit(self, name):
        self.run()
        self.gx_ports()
        lines = ["u32 %s(Cpu *c)" % name, "{",
                 "    const u32 ret = c->r[14] & ~1u;",
                 "    u32 t0, t1, t2, t3, sc, np; u64 t64; rt_w32 *mp;",
                 "    (void)t0; (void)t1; (void)t2; (void)t3; (void)sc; (void)t64;",
                 ("    if (rt_trace_on) rt_trace(c, %s);" % hx(self.start)) if TRACE else
                 "    rt_site9 = 0;" if SITE_MARKS and self.cpu == 9 else "",
                 "    if (c->budget <= 0 && (np = rt_service(c, %s)) != 0) goto dyn;" % hx(self.start)]
        native = native_for(self.img, self.start) if self.cpu == 9 and self.thumb is False else None
        if native:
            lines.append(("    if ((np = %s(c)) != 0) goto dyn; /* armgen.py NATIVE */" if native[1] == "np" else
                          "    if (%s(c)) return ret; /* armgen.py NATIVE */") % native[0])
        h_entry = (self.cpu, self.start) in HOST_HOOKS
        if h_entry:
            # This comes after the budget check, so that a thread resumed inside the function (save
            # states) continues where it was. A thread resumed at the entry comes back here.
            lines += ["H_ENTRY:",
                      "    if ((np = rt_tv_hook(c, %s)) != 0) goto dyn; /* game_data/hooks.txt */" % hx(self.start)]
        patches = set()
        for (cpu, site), exits in PATCHES.items():
            if cpu == self.cpu and site != self.start and site in self.insns:
                patches.add(site)
                self.labels.add(site)
                self.labels.update(x for x in exits if x in self.insns)
        if fuse_wanted(self.cpu, self.start) and self.fuse_flags():
            lines.insert(4, "    u32 fa = 0, fb = 0; /* the last compare's operands (fuse_flags) */")
        addrs = sorted(self.insns)
        if addrs and addrs[0] != self.start:
            lines.append("    goto L_%08X;" % self.start)
        block_starts = set(self.labels)
        for a in addrs:
            size, _, flow = self.insns[a]
            if not flow.fall or flow.targets or flow.call or flow.lrtargets:
                block_starts.add(a + size)
        prev_end = None
        for idx, a in enumerate(addrs):
            size, body, flow = self.insns[a]
            if prev_end is not None and prev_end != a:
                lines.append("    goto L_%08X;" % prev_end)
                self.labels.add(prev_end)
            if a in self.labels:
                lines.append("L_%08X:" % a)
            if a in patches:
                lines.append("    if ((np = rt_tv_patch(c, %s)) != 0) goto dyn; /* game_data/hooks.txt */" % hx(a))
            if a in block_starts or idx == 0:
                n = 0
                k = idx
                while k < len(addrs):
                    n += 1
                    sz, _, fl = self.insns[addrs[k]]
                    k += 1
                    if k < len(addrs) and (addrs[k] in block_starts or addrs[k] != addrs[k - 1] + sz):
                        break
                lines.append("    c->budget -= %d;" % n)
            lines.append("    /* %08X */" % a)
            if self.cpu == 9:
                body = direct_lines(a, body)
            lines += ["    " + x for x in body if x]
            prev_end = a + size if flow.fall else None
        if prev_end is not None:
            lines.append("    goto L_%08X;" % prev_end)
            if prev_end not in self.insns:
                self.problems.append("%08X: falls off decoded code" % prev_end)
        for x in sorted(self.labels):
            if x not in self.insns:
                lines.append("L_%08X:" % x)
                lines.append("    rt_missing_code(c, %s); np = %s; goto dyn;" % (hx(x), hx(x)))
        lines.append("dyn:")
        lines.append("    if (np == ret) return np;")
        labels = sorted(x for x in self.labels if x in self.insns)
        if labels:
            lines.append("    switch (np) {")
            for x in labels:
                lines.append("    case %s: goto %s;" % (hx(x), "H_ENTRY" if h_entry and x == self.start
                                                       else "L_%08X" % x))
            lines.append("    }")
        lines.append("    if ((t0 = rt_call_entry(c, np)) != 1u) { np = t0; goto dyn; }")
        lines.append("    return rt_unwind(c, np, %s);" % hx(self.start))
        lines.append("}")
        if os.environ.get("RECOMP_BUDLOCAL"):
            lines = budget_local(lines, name)
        lines = call_sites(lines, name)
        missing = [x for x in self.labels if x not in self.insns]
        for x in missing:
            self.problems.append("%08X: label without code" % x)
        return lines
