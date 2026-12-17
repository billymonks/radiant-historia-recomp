/* Interpreter for code the translator did not find, such as a function only reached through a
 * pointer. Runs from `entry` until the code returns, and calls translated functions where there
 * are any. Every address it is used for is logged to rh_untranslated.txt. */
#include <stdio.h>
#include <stdlib.h>

#include "rt_internal.h"
#include "port/platform.h"

static u32 rd32(Cpu *c, u32 a) { return c->id ? m7_rd32(c, a) : m9_rd32(c, a); }
static u32 rd32r(Cpu *c, u32 a) { return c->id ? m7_rd32r(c, a) : m9_rd32r(c, a); }
static u32 rd16(Cpu *c, u32 a) { return c->id ? m7_rd16u(c, a) : m9_rd16u(c, a); }
static u32 rd16s(Cpu *c, u32 a) { return c->id ? m7_rd16s(c, a) : m9_rd16s(c, a); }
static u32 rd8(Cpu *c, u32 a) { return c->id ? m7_rd8(c, a) : m9_rd8(c, a); }
static u32 rd8s(Cpu *c, u32 a) { return c->id ? m7_rd8s(c, a) : m9_rd8s(c, a); }
static void wr32(Cpu *c, u32 a, u32 v) { if (c->id) m7_wr32(c, a, v); else m9_wr32(c, a, v); }
static void wr16(Cpu *c, u32 a, u32 v) { if (c->id) m7_wr16(c, a, v); else m9_wr16(c, a, v); }
static void wr8(Cpu *c, u32 a, u32 v) { if (c->id) m7_wr8(c, a, v); else m9_wr8(c, a, v); }

static BOOL cond_ok(Cpu *c, u32 cond)
{
    switch (cond) {
    case 0: return c->z;
    case 1: return !c->z;
    case 2: return c->cf;
    case 3: return !c->cf;
    case 4: return c->n;
    case 5: return !c->n;
    case 6: return c->v;
    case 7: return !c->v;
    case 8: return c->cf && !c->z;
    case 9: return !c->cf || c->z;
    case 10: return c->n == c->v;
    case 11: return c->n != c->v;
    case 12: return !c->z && c->n == c->v;
    case 13: return c->z || c->n != c->v;
    default: return TRUE;
    }
}

/* Barrel shifter for data-processing operand 2. */
static u32 shifter(Cpu *c, u32 w, u32 pc, u32 *carry)
{
    u32 rm, typ, amt, v;
    *carry = c->cf;
    if (w & (1u << 25)) {
        u32 rot = ((w >> 8) & 15) * 2;
        v = rt_rorv(w & 0xFF, rot);
        if (rot) *carry = v >> 31;
        return v;
    }
    rm = w & 15;
    typ = (w >> 5) & 3;
    if (w & 0x10) {
        u32 s = c->r[(w >> 8) & 15] & 0xFF;
        v = rm == 15 ? pc + 12 : c->r[rm];
        switch (typ) {
        case 0: return rt_lsl_c(c, v, s, carry);
        case 1: return rt_lsr_c(c, v, s, carry);
        case 2: return rt_asr_c(c, v, s, carry);
        default: return rt_ror_c(c, v, s, carry);
        }
    }
    amt = (w >> 7) & 31;
    v = rm == 15 ? pc + 8 : c->r[rm];
    switch (typ) {
    case 0:
        if (!amt) return v;
        *carry = (v >> (32 - amt)) & 1;
        return v << amt;
    case 1:
        if (!amt) { *carry = v >> 31; return 0; }
        *carry = (v >> (amt - 1)) & 1;
        return v >> amt;
    case 2:
        if (!amt) { *carry = v >> 31; return (u32)((s32)v >> 31); }
        *carry = (v >> (amt - 1)) & 1;
        return (u32)((s32)v >> amt);
    default:
        if (!amt) { *carry = v & 1; return (c->cf << 31) | (v >> 1); }
        *carry = (v >> (amt - 1)) & 1;
        return rt_rorv(v, amt);
    }
}

/* Each function interpreted so far, once; bit 31 marks the ARM7's. The Dreamcast readout
 * shows them. */
u32 rt_interp_seen[256];
int rt_interp_nseen;
#define seen rt_interp_seen
#define nseen rt_interp_nseen

static void log_entry(Cpu *c, u32 entry, BOOL thumb)
{
    int i;
    FILE *f;
    for (i = 0; i < nseen; i++)
        if (seen[i] == (entry | (u32)c->id << 31)) return;
    if (nseen < 256) seen[nseen++] = entry | (u32)c->id << 31;
    fprintf(stderr, "note: interpreting untranslated %s code at %08X (%s), lr %08X\n", c->id ? "ARM7" : "ARM9",
            entry, thumb ? "thumb" : "arm", c->r[14]);
    f = fopen("rh_untranslated.txt", "a");
    if (f) {
        fprintf(f, "%s 0x%08x %s\n", c->id ? "arm7" : "arm9", entry, thumb ? "thumb" : "arm");
        fclose(f);
    }
}

/* Branch to `t`. Returns to the caller if it is this call's return address, or one of the
 * runtime's return markers (0xFFFFxxxx, back to the interrupt dispatcher or a BIOS
 * callback) that an outer frame waits for. Otherwise interpretation goes on there. */
u32 rt_interp_hist[64][2];
int rt_interp_histPos;
#define JUMP(t) do { rt_interp_hist[rt_interp_histPos & 63][0] = pc; rt_interp_hist[rt_interp_histPos++ & 63][1] = (t); pc = (t) & ~1u; thumb = ((t) & 1) != 0; if (pc == ret || pc >= 0xFFFF0000u) return pc; goto next; } while (0)

static int g_depth;
static u32 g_entryStack[1600];

/* RH_FNPROF=FILE, with RH_INTERP=7 or 9 to run that CPU here, writes a function profile at exit:
 * instructions alone (self) and with callees (incl), entries, callers and I/O registers used.
 * RH_FNPROF_FROM=FRAME starts at that frame. RH_FNPROF_PARITY=0|1 counts only even or odd
 * frames. */
#ifdef RT_COUNTERS
#define PF_FN 4096
#define PF_EDGE 16384
#define PF_IO 8192
#else /* never counts, so the tables are kept minimal */
#define PF_FN 1
#define PF_EDGE 1
#define PF_IO 1
#endif
static struct { u32 addr, calls; u64 self, incl; } g_pfFn[PF_FN];
static struct { u32 a, b, n; } g_pfEdge[PF_EDGE];
static struct { u32 fn, addr, r, w; } g_pfIo[PF_IO];
static const char *g_pfPath;
static int g_pfInit, g_pfCur, g_pfCpu, g_pfParity = -1;
static long g_pfFrom, g_pfFrames;
static u64 g_pfTotal;
extern long g_gpu3dVblanks;
int rt_fnprof_on; /* counting now */

static void pf_write(void)
{
    FILE *f = fopen(g_pfPath, "w");
    int i;
    if (!f) return;
    fprintf(f, "cpu %d frames %ld total %llu\n", g_pfCpu, g_pfFrames, (unsigned long long)g_pfTotal);
    for (i = 0; i < PF_FN; i++)
        if (g_pfFn[i].addr)
            fprintf(f, "fn %08X %llu %llu %u\n", g_pfFn[i].addr & ~1u, (unsigned long long)g_pfFn[i].self,
                    (unsigned long long)g_pfFn[i].incl, g_pfFn[i].calls);
    for (i = 0; i < PF_EDGE; i++)
        if (g_pfEdge[i].n) fprintf(f, "edge %08X %08X %u\n", g_pfEdge[i].a, g_pfEdge[i].b, g_pfEdge[i].n);
    for (i = 0; i < PF_IO; i++)
        if (g_pfIo[i].addr) fprintf(f, "io %08X %08X %u %u\n", g_pfIo[i].fn, g_pfIo[i].addr, g_pfIo[i].r, g_pfIo[i].w);
    fclose(f);
}

static int pf_fn(u32 addr)
{
    u32 h = (addr * 2654435761u) >> 20, key = addr | 1u;
    while (g_pfFn[h].addr && g_pfFn[h].addr != key) h = (h + 1) & (PF_FN - 1);
    g_pfFn[h].addr = key;
    return (int)h;
}

/* Called at every interpreted call, but only does its work once a frame. */
static void pf_gate(void)
{
    static long last = -1;
#ifndef RT_COUNTERS
    g_pfInit = 1;
#endif
    if (!g_pfInit) {
        const char *e;
        g_pfInit = 1;
        g_pfPath = getenv("RH_FNPROF");
        if (!g_pfPath) return;
        g_pfCpu = getenv("RH_INTERP") ? atoi(getenv("RH_INTERP")) : 0;
        if ((e = getenv("RH_FNPROF_FROM")) != NULL) g_pfFrom = atol(e);
        if ((e = getenv("RH_FNPROF_PARITY")) != NULL) g_pfParity = atoi(e) & 1;
        atexit(pf_write);
    }
    if (!g_pfPath) return;
    if (g_gpu3dVblanks != last) {
        last = g_gpu3dVblanks;
        rt_fnprof_on = last >= g_pfFrom && (g_pfParity < 0 || (last & 1) == g_pfParity);
        if (rt_fnprof_on) g_pfFrames++;
    }
}

void rt_fnprof_io(int cpu, u32 addr, int write)
{
    u32 fn, h;
    if (!rt_fnprof_on || (cpu ? 7 : 9) != g_pfCpu) return;
    fn = g_pfFn[g_pfCur].addr & ~1u;
    addr &= ~3u;
    h = ((fn ^ (addr * 40503u)) * 2654435761u) >> 19;
    while (g_pfIo[h].addr && (g_pfIo[h].fn != fn || g_pfIo[h].addr != addr)) h = (h + 1) & (PF_IO - 1);
    g_pfIo[h].fn = fn;
    g_pfIo[h].addr = addr;
    if (write) g_pfIo[h].w++;
    else g_pfIo[h].r++;
}

static u32 interpret_body(Cpu *c, u32 entry, int mode);

u32 rt_interp_calls; /* outermost interpreted calls so far */
#ifndef _arch_dreamcast
u32 rt_gx_port_hit, rt_gx_port_miss; /* rt.h RT_GX_PORT */
#endif

u32 rt_interpret_mode(Cpu *c, u32 entry, int mode)
{
    u32 r;
    int pfSlot = -1, pfSave = 0;
    u64 pfT0 = 0;
    pf_gate();
    if (g_pfPath && (c->id ? 7 : 9) == g_pfCpu) {
        u32 parent = g_depth ? g_entryStack[g_depth] & ~1u : 0, child = entry & ~1u, h;
        pfSlot = pf_fn(child);
        pfSave = g_pfCur;
        g_pfCur = pfSlot;
        pfT0 = g_pfTotal;
        if (rt_fnprof_on) {
            g_pfFn[pfSlot].calls++;
            h = ((parent ^ (child * 40503u)) * 2654435761u) >> 18;
            while (g_pfEdge[h].n && (g_pfEdge[h].a != parent || g_pfEdge[h].b != child)) h = (h + 1) & (PF_EDGE - 1);
            g_pfEdge[h].a = parent;
            g_pfEdge[h].b = child;
            g_pfEdge[h].n++;
        }
    }
    if (g_depth == 0) rt_interp_calls++;
    if (++g_depth > 1500) {
        int k;
        for (k = g_depth - 40; k < g_depth - 1; k++) fprintf(stderr, "  nest %d: %08X\n", k, g_entryStack[k]);
        rt_fatal("interpreter: nesting too deep at entry %08X (lr %08X sp %08X)", entry, c->r[14], c->r[13]);
    }
    g_entryStack[g_depth] = entry;
    rt_host_frame(c, 1);
    {
        /* RH_INTERPLOG: log every outermost interpreted call with its arguments and result */
        static int log = -1;
        u32 lr = c->r[14], a0 = c->r[0], a1 = c->r[1], a2 = c->r[2], a3 = c->r[3];
        if (log < 0) log = getenv("RH_INTERPLOG") != NULL;
        r = interpret_body(c, entry, mode);
        if (log && g_depth == 1) {
            extern long g_gpu3dVblanks;
            fprintf(stderr, "interp %ld cpu%d %08X(%08X, %08X, %08X, %08X) lr %08X -> r0 %08X, next %08X\n",
                    g_gpu3dVblanks, c->id ? 7 : 9, entry, a0, a1, a2, a3, lr, c->r[0], r);
        }
    }
    rt_host_frame(c, -1);
    g_depth--;
    if (pfSlot >= 0) {
        g_pfFn[pfSlot].incl += g_pfTotal - pfT0;
        g_pfCur = pfSave;
    }
    return r;
}

static u32 interpret_body(Cpu *c, u32 entry, int mode)
{
    u32 ret = c->r[14] & ~1u, pc = entry & ~1u, np;
    BOOL thumb = (entry & 1) != 0;
    int guard = 0;
    /* mode: 0 = ARM, 1 = Thumb, -1 = unknown (translated callers drop the Thumb bit):
     * guess from alignment and the first word */
    if (mode >= 0) thumb = mode;
    else if (!thumb && ((pc & 2) || (rd32(c, pc) >> 28) != 0xE)) thumb = TRUE;
    log_entry(c, pc, thumb);
    {
        static int ilog = -1;
        if (ilog < 0) ilog = getenv("RH_INTERPLOG") ? atoi(getenv("RH_INTERPLOG")) : 0;
        if (ilog > 0 && (pc < 0x01000000 || entry == 0)) {
            ilog--;
            fprintf(stderr, "interp entry %08X (raw %08X) ret %08X sp %08X cpsr %08X\n", pc, entry, ret, c->r[13],
                    rt_get_cpsr(c));
        }
    }
    for (;;) {
        u32 w, cond;
    next:
        {
            static u32 tick;
            extern u64 g_frameStartNs;
            if ((++tick & 0xFFFFF) == 0 && Platform_TicksNs() - g_frameStartNs > 10000000000ull)
                rt_fatal("interpreter: no frame finished for 10 s; at %08X (%s), entry %08X ret %08X",
                         pc, thumb ? "thumb" : "arm", entry, ret);
        }
        if (pc != (entry & ~1u) && rt_is_entry(c, pc)) {
            /* reached translated code: run it natively from here */
            np = rt_call(c, pc);
            if (np == ret) return np;
            JUMP(np);
        }
        c->budget--;
        if (rt_fnprof_on && (c->id ? 7 : 9) == g_pfCpu) {
            g_pfTotal++;
            g_pfFn[g_pfCur].self++;
        }
        if (c->budget <= 0 && ++guard >= 0) {
            np = rt_service(c, pc);
            if (np) JUMP(np);
        }
        if (thumb) {
            u32 h = rd16(c, pc), top = h >> 11;
            u32 a = pc;
            pc += 2;
            if (top <= 2) {
                u32 off = (h >> 6) & 31, rs = c->r[(h >> 3) & 7], r;
                if (top == 0) { if (off) { c->cf = (rs >> (32 - off)) & 1; r = rs << off; } else r = rs; }
                else if (top == 1) { if (!off) off = 32; c->cf = (rs >> (off - 1)) & 1; r = off == 32 ? 0 : rs >> off; }
                else { if (!off) off = 32; c->cf = (rs >> (off - 1)) & 1; r = off == 32 ? (u32)((s32)rs >> 31) : (u32)((s32)rs >> off); }
                c->r[h & 7] = r; c->n = r >> 31; c->z = r == 0;
            } else if (top == 3) {
                u32 rs = c->r[(h >> 3) & 7], v = (h & 0x400) ? (h >> 6) & 7 : c->r[(h >> 6) & 7];
                c->r[h & 7] = (h & 0x200) ? rt_subs(c, rs, v) : rt_adds(c, rs, v);
            } else if (top <= 7) {
                u32 rd = (h >> 8) & 7, imm = h & 0xFF;
                switch (top - 4) {
                case 0: c->r[rd] = imm; c->n = 0; c->z = imm == 0; break;
                case 1: rt_subs(c, c->r[rd], imm); break;
                case 2: c->r[rd] = rt_adds(c, c->r[rd], imm); break;
                default: c->r[rd] = rt_subs(c, c->r[rd], imm); break;
                }
            } else if (top == 8 && !(h & 0x400)) {
                u32 op = (h >> 6) & 15, *d = &c->r[h & 7], s = c->r[(h >> 3) & 7], r = 0, sc;
                BOOL setnz = TRUE, store = TRUE;
                switch (op) {
                case 0: r = *d & s; break;
                case 1: r = *d ^ s; break;
                case 2: r = rt_lsl_c(c, *d, s & 0xFF, &sc); if (s & 0xFF) c->cf = sc; break;
                case 3: r = rt_lsr_c(c, *d, s & 0xFF, &sc); if (s & 0xFF) c->cf = sc; break;
                case 4: r = rt_asr_c(c, *d, s & 0xFF, &sc); if (s & 0xFF) c->cf = sc; break;
                case 5: r = rt_adcs(c, *d, s); setnz = FALSE; break;
                case 6: r = rt_sbcs(c, *d, s); setnz = FALSE; break;
                case 7: r = rt_ror_c(c, *d, s & 0xFF, &sc); if (s & 0xFF) c->cf = sc; break;
                case 8: r = *d & s; store = FALSE; break;
                case 9: r = rt_subs(c, 0, s); setnz = FALSE; break;
                case 10: rt_subs(c, *d, s); setnz = FALSE; store = FALSE; break;
                case 11: rt_adds(c, *d, s); setnz = FALSE; store = FALSE; break;
                case 12: r = *d | s; break;
                case 13: r = *d * s; break;
                case 14: r = *d & ~s; break;
                default: r = ~s; break;
                }
                if (setnz) { c->n = r >> 31; c->z = r == 0; }
                if (store) *d = r;
            } else if (top == 8) {
                u32 op = (h >> 8) & 3, rs = ((h >> 3) & 7) | ((h >> 3) & 8), rd = (h & 7) | ((h >> 4) & 8);
                u32 sv = rs == 15 ? a + 4 : c->r[rs], dv = rd == 15 ? a + 4 : c->r[rd];
                if (op == 0) { if (rd == 15) JUMP((dv + sv) | 1); c->r[rd] = dv + sv; }
                else if (op == 1) rt_subs(c, dv, sv);
                else if (op == 2) { if (rd == 15) JUMP(sv | 1); c->r[rd] = sv; }
                else if (h & 0x80) { c->r[14] = (a + 2) | 1; np = rt_call_any(c, sv); if (np != a + 2) JUMP(np); }
                else JUMP(sv);
            } else if (top == 9) {
                c->r[(h >> 8) & 7] = rd32(c, ((a + 4) & ~3u) + (h & 0xFF) * 4);
            } else if (top == 10 || top == 11) {
                u32 ea = c->r[(h >> 3) & 7] + c->r[(h >> 6) & 7], rd = h & 7;
                switch ((h >> 9) & 7) {
                case 0: wr32(c, ea, c->r[rd]); break;
                case 1: wr16(c, ea, c->r[rd]); break;
                case 2: wr8(c, ea, c->r[rd]); break;
                case 3: c->r[rd] = rd8s(c, ea); break;
                case 4: c->r[rd] = rd32r(c, ea); break;
                case 5: c->r[rd] = rd16(c, ea); break;
                case 6: c->r[rd] = rd8(c, ea); break;
                default: c->r[rd] = rd16s(c, ea); break;
                }
            } else if (top >= 12 && top <= 15) {
                BOOL b = (h >> 12) & 1, l = (h >> 11) & 1;
                u32 off = (h >> 6) & 31, ea = c->r[(h >> 3) & 7] + (b ? off : off * 4), rd = h & 7;
                if (l) c->r[rd] = b ? rd8(c, ea) : rd32r(c, ea);
                else if (b) wr8(c, ea, c->r[rd]); else wr32(c, ea, c->r[rd]);
            } else if (top == 16 || top == 17) {
                u32 ea = c->r[(h >> 3) & 7] + ((h >> 6) & 31) * 2, rd = h & 7;
                if (h & 0x800) c->r[rd] = rd16(c, ea); else wr16(c, ea, c->r[rd]);
            } else if (top == 18 || top == 19) {
                u32 ea = c->r[13] + (h & 0xFF) * 4, rd = (h >> 8) & 7;
                if (h & 0x800) c->r[rd] = rd32r(c, ea); else wr32(c, ea, c->r[rd]);
            } else if (top == 20 || top == 21) {
                u32 rd = (h >> 8) & 7, imm = (h & 0xFF) * 4;
                c->r[rd] = (h & 0x800) ? c->r[13] + imm : ((a + 4) & ~3u) + imm;
            } else if ((h & 0xFF00) == 0xB000) {
                u32 imm = (h & 0x7F) * 4;
                if (h & 0x80) c->r[13] -= imm; else c->r[13] += imm;
            } else if ((h & 0xF600) == 0xB400) {
                u32 rl = h & 0xFF, sp = c->r[13], i;
                BOOL r = (h >> 8) & 1;
                if (h & 0x800) {
                    for (i = 0; i < 8; i++) if (rl >> i & 1) { c->r[i] = rd32(c, sp); sp += 4; }
                    if (r) { u32 t = rd32(c, sp); sp += 4; c->r[13] = sp; JUMP(t | (c->id ? 1 : t & 1)); }
                    c->r[13] = sp;
                } else {
                    u32 n = r;
                    for (i = 0; i < 8; i++) n += rl >> i & 1;
                    sp -= n * 4;
                    c->r[13] = sp;
                    for (i = 0; i < 8; i++) if (rl >> i & 1) { wr32(c, sp, c->r[i]); sp += 4; }
                    if (r) wr32(c, sp, c->r[14]);
                }
            } else if (top == 24 || top == 25) {
                u32 rb = (h >> 8) & 7, base = c->r[rb], i, n = 0;
                for (i = 0; i < 8; i++) n += (h >> i) & 1;
                if (h & 0x800) {
                    c->r[rb] = base + n * 4;
                    for (i = 0; i < 8; i++) if (h >> i & 1) { c->r[i] = rd32(c, base); base += 4; }
                } else {
                    for (i = 0; i < 8; i++) if (h >> i & 1) { wr32(c, base, c->r[i]); base += 4; }
                    c->r[rb] = base;
                }
            } else if (top == 26 || top == 27) {
                u32 cnd = (h >> 8) & 15;
                if (cnd == 15) { np = rt_swi(c, h & 0xFF, pc); if (np) JUMP(np); }
                else if (cond_ok(c, cnd)) JUMP((a + 4 + (u32)((s32)(s8)(h & 0xFF) * 2)) | 1);
            } else if (top == 28) {
                JUMP((a + 4 + (u32)(((s32)(h & 0x7FF) << 21) >> 20)) | 1);
            } else if (top == 30) {
                u32 h2 = rd16(c, pc);
                s32 off = ((s32)(((h & 0x7FF) << 11) | (h2 & 0x7FF)) << 10) >> 9;
                u32 t = a + 4 + (u32)off;
                pc += 2;
                c->r[14] = (a + 4) | 1;
                if ((h2 >> 11) == 29) t &= ~3u; else t |= 1;
                np = rt_call_any(c, t);
                if (np != a + 4) JUMP(np);
            } else {
                rt_fatal("interpreter: unsupported Thumb %04X at %08X", h, a);
            }
            continue;
        }

        /* ARM */
        w = rd32(c, pc);
        {
            static long tlo = -1, thi, tn;
            if (tlo < 0) {
                const char *e = getenv("RH_ITRACE");
                tlo = e ? strtol(e, NULL, 16) : 0;
                thi = tlo + 0x200;
                tn = 400;
            }
            if (tlo && pc >= (u32)tlo && pc < (u32)thi && tn > 0) {
                tn--;
                fprintf(stderr, "it %08X %08X sp=%08X r0=%08X r1=%08X lr=%08X nzcv=%u%u%u%u\n", pc, w, c->r[13],
                        c->r[0], c->r[1], c->r[14], c->n, c->z, c->cf, c->v);
            }
        }
        cond = w >> 28;
        {
            u32 a = pc;
            pc += 4;
            if (cond == 15) {
                if ((w & 0x0E000000) == 0x0A000000) {
                    u32 t = a + 8 + (u32)(((s32)(w << 8)) >> 6) + ((w >> 23) & 2);
                    c->r[14] = a + 4;
                    np = rt_call_any(c, t | 1);
                    if (np != a + 4) JUMP(np);
                }
                continue;
            }
            if (!cond_ok(c, cond)) continue;
            switch ((w >> 25) & 7) {
            case 5: {
                u32 t = a + 8 + (u32)(((s32)(w << 8)) >> 6);
                if (w & (1u << 24)) {
                    c->r[14] = a + 4;
                    np = rt_call_any(c, t);
                    if (np != a + 4) JUMP(np);
                } else {
                    JUMP(t);
                }
                continue;
            }
            case 0: case 1: {
                u32 op, rn, rd, s, a0, b, r = 0, sc;
                if ((w & 0x0FFFFFD0) == 0x012FFF10) { /* BX / BLX reg */
                    u32 t = c->r[w & 15];
                    if (w & 0x20) { c->r[14] = a + 4; np = rt_call_any(c, t); if (np != a + 4) JUMP(np); continue; }
                    JUMP(t);
                }
                if ((w & 0x0FFF0FF0) == 0x016F0F10) { c->r[(w >> 12) & 15] = rt_clz(c->r[w & 15]); continue; }
                if ((w & 0x0FBF0FFF) == 0x010F0000) { c->r[(w >> 12) & 15] = (w & (1u << 22)) ? rt_get_spsr(c) : rt_get_cpsr(c); continue; }
                if ((w & 0x0FB0FFF0) == 0x0120F000 || (w & 0x0FB0F000) == 0x0320F000) {
                    u32 v = (w & (1u << 25)) ? rt_rorv(w & 0xFF, ((w >> 8) & 15) * 2) : c->r[w & 15], m = 0, i;
                    for (i = 0; i < 4; i++) if (w >> (16 + i) & 1) m |= 0xFFu << (8 * i);
                    if (w & (1u << 22)) rt_set_spsr(c, v, m); else rt_set_cpsr(c, v, m);
                    continue;
                }
                if ((w & 0x0FC000F0) == 0x00000090) {
                    u32 res = c->r[w & 15] * c->r[(w >> 8) & 15] + ((w & (1u << 21)) ? c->r[(w >> 12) & 15] : 0);
                    c->r[(w >> 16) & 15] = res;
                    if (w & (1u << 20)) { c->n = res >> 31; c->z = res == 0; }
                    continue;
                }
                if ((w & 0x0F8000F0) == 0x00800090) {
                    u64 res = (w & (1u << 22)) ? (u64)((s64)(s32)c->r[w & 15] * (s64)(s32)c->r[(w >> 8) & 15])
                                               : (u64)c->r[w & 15] * c->r[(w >> 8) & 15];
                    u32 hi = (w >> 16) & 15, lo = (w >> 12) & 15;
                    if (w & (1u << 21)) res += ((u64)c->r[hi] << 32) | c->r[lo];
                    c->r[lo] = (u32)res;
                    c->r[hi] = (u32)(res >> 32);
                    if (w & (1u << 20)) { c->n = (u32)(res >> 63); c->z = res == 0; }
                    continue;
                }
                if ((w & 0x0FB00FF0) == 0x01000090) {
                    u32 addr = c->r[(w >> 16) & 15], old;
                    if (w & (1u << 22)) { old = rd8(c, addr); wr8(c, addr, c->r[w & 15]); }
                    else { old = rd32r(c, addr); wr32(c, addr, c->r[w & 15]); }
                    c->r[(w >> 12) & 15] = old;
                    continue;
                }
                if ((w & 0x0F900FF0) == 0x01000050) { /* QADD / QSUB / QDADD / QDSUB */
                    u32 x = c->r[w & 15], y = c->r[(w >> 16) & 15], r;
                    switch ((w >> 21) & 3) {
                    case 0: r = rt_qadd(c, x, y); break;
                    case 1: r = rt_qsub(c, x, y); break;
                    case 2: r = rt_qdadd(c, x, y); break;
                    default: r = rt_qdsub(c, x, y); break;
                    }
                    c->r[(w >> 12) & 15] = r;
                    continue;
                }
                if ((w & 0x0F900090) == 0x01000080) { /* signed halfword multiplies (ARMv5E) */
                    u32 rdI = (w >> 16) & 15, rnI = (w >> 12) & 15, rsI = (w >> 8) & 15, rmI = w & 15;
                    s32 hm = (s16)(c->r[rmI] >> ((w & 0x20) ? 16 : 0));
                    s32 hs = (s16)(c->r[rsI] >> ((w & 0x40) ? 16 : 0));
                    switch ((w >> 21) & 3) {
                    case 0: c->r[rdI] = rt_qacc(c, (u32)(hm * hs), c->r[rnI]); break;
                    case 1: {
                        u32 prod = (u32)(((s64)(s32)c->r[rmI] * hs) >> 16);
                        if (w & 0x20) c->r[rdI] = prod;                       /* SMULWy */
                        else c->r[rdI] = rt_qacc(c, prod, c->r[rnI]);         /* SMLAWy */
                        break;
                    }
                    case 2: {
                        u64 acc = (((u64)c->r[rdI] << 32) | c->r[rnI]) + (u64)(s64)(hm * hs);
                        c->r[rnI] = (u32)acc;
                        c->r[rdI] = (u32)(acc >> 32);
                        break;
                    }
                    default: c->r[rdI] = (u32)(hm * hs); break;
                    }
                    continue;
                }
                if ((w & 0x0E000090) == 0x00000090 && (w & 0x60)) { /* halfword / signed / doubleword */
                    u32 p = (w >> 24) & 1, u = (w >> 23) & 1, wb = (w >> 21) & 1, l = (w >> 20) & 1;
                    u32 rnI = (w >> 16) & 15, rdI = (w >> 12) & 15, sh = (w >> 5) & 3;
                    u32 off = (w & (1u << 22)) ? (((w >> 4) & 0xF0) | (w & 15)) : c->r[w & 15];
                    u32 base = rnI == 15 ? a + 8 : c->r[rnI], ea = p ? (u ? base + off : base - off) : base;
                    u32 v = 0, v2 = 0;
                    if (l) v = sh == 1 ? rd16(c, ea) : sh == 2 ? rd8s(c, ea) : rd16s(c, ea);
                    else if (sh == 1) wr16(c, ea, c->r[rdI]);
                    else if (sh == 2) { v = rd32(c, ea); v2 = rd32(c, ea + 4); }
                    else { wr32(c, ea, c->r[rdI]); wr32(c, ea + 4, c->r[rdI + 1]); }
                    if (!p) c->r[rnI] = u ? base + off : base - off;
                    else if (wb) c->r[rnI] = ea;
                    if (l) c->r[rdI] = v;
                    else if (sh == 2) { c->r[rdI] = v; c->r[rdI + 1] = v2; }
                    continue;
                }
                op = (w >> 21) & 15;
                s = (w >> 20) & 1;
                rn = (w >> 16) & 15;
                rd = (w >> 12) & 15;
                a0 = rn == 15 ? a + ((!(w & (1u << 25)) && (w & 0x10)) ? 12 : 8) : c->r[rn];
                b = shifter(c, w, a, &sc);
                switch (op) {
                case 0: case 8: r = a0 & b; break;
                case 1: case 9: r = a0 ^ b; break;
                case 2: r = s && rd != 15 ? rt_subs(c, a0, b) : a0 - b; break;
                case 3: r = s && rd != 15 ? rt_subs(c, b, a0) : b - a0; break;
                case 4: r = s && rd != 15 ? rt_adds(c, a0, b) : a0 + b; break;
                case 5: r = s && rd != 15 ? rt_adcs(c, a0, b) : a0 + b + c->cf; break;
                case 6: r = s && rd != 15 ? rt_sbcs(c, a0, b) : a0 - b - !c->cf; break;
                case 7: r = s && rd != 15 ? rt_sbcs(c, b, a0) : b - a0 - !c->cf; break;
                case 10: rt_subs(c, a0, b); break;
                case 11: rt_adds(c, a0, b); break;
                case 12: r = a0 | b; break;
                case 13: r = b; break;
                case 14: r = a0 & ~b; break;
                default: r = ~b; break;
                }
                if (s && (op <= 1 || op == 8 || op == 9 || op >= 12) && rd != 15) {
                    c->n = r >> 31;
                    c->z = r == 0;
                    c->cf = sc;
                }
                if (op >= 8 && op <= 11) continue;
                if (rd == 15) {
                    if (s) { rt_restore_cpsr(c); np = rt_context_jump(c, r & ~1u); if (np) return np; continue; }
                    JUMP(r);
                }
                c->r[rd] = r;
                continue;
            }
            case 2: case 3: {
                u32 p = (w >> 24) & 1, u = (w >> 23) & 1, bb = (w >> 22) & 1, wb = (w >> 21) & 1, l = (w >> 20) & 1;
                u32 rnI = (w >> 16) & 15, rdI = (w >> 12) & 15, off, base, ea, v = 0, dummy;
                if (w & (1u << 25)) off = shifter(c, w & ~((1u << 25) | 0x10u), a, &dummy);
                else off = w & 0xFFF;
                base = rnI == 15 ? a + 8 : c->r[rnI];
                ea = p ? (u ? base + off : base - off) : base;
                if (l) v = bb ? rd8(c, ea) : rd32r(c, ea);
                else if (bb) wr8(c, ea, rdI == 15 ? a + 12 : c->r[rdI]);
                else wr32(c, ea, rdI == 15 ? a + 12 : c->r[rdI]);
                if (!p) c->r[rnI] = u ? base + off : base - off;
                else if (wb) c->r[rnI] = ea;
                if (l) {
                    if (rdI == 15) JUMP(v);
                    c->r[rdI] = v;
                }
                continue;
            }
            case 4: {
                u32 p = (w >> 24) & 1, u = (w >> 23) & 1, s = (w >> 22) & 1, wb = (w >> 21) & 1, l = (w >> 20) & 1;
                u32 rnI = (w >> 16) & 15, rl = w & 0xFFFF, n = 0, i, base = c->r[rnI], addr, t = 0;
                BOOL user = s && !(l && (rl & 0x8000));
                for (i = 0; i < 16; i++) n += (rl >> i) & 1;
                addr = u ? (p ? base + 4 : base) : (p ? base - n * 4 : base - n * 4 + 4);
                if (!l) {
                    for (i = 0; i < 16; i++) {
                        if (!(rl >> i & 1)) continue;
                        wr32(c, addr, i == 15 ? a + 12 : (user && i >= 8) ? rt_user_reg(c, (int)i) : c->r[i]);
                        addr += 4;
                    }
                    if (wb) c->r[rnI] = u ? base + n * 4 : base - n * 4;
                    continue;
                }
                if (wb) c->r[rnI] = u ? base + n * 4 : base - n * 4;
                if (user) rt_user_bank_load_begin(c);
                for (i = 0; i < 16; i++) {
                    u32 v;
                    if (!(rl >> i & 1)) continue;
                    v = rd32(c, addr);
                    addr += 4;
                    if (i == 15) t = v;
                    else if (user && i >= 8) rt_set_user_reg(c, (int)i, v);
                    else c->r[i] = v;
                }
                if (rl & 0x8000) {
                    if (s) { rt_restore_cpsr(c); np = rt_context_jump(c, t & ~1u); if (np) return np; continue; }
                    JUMP(t);
                }
                continue;
            }
            case 7:
                if (w & (1u << 24)) {
                    np = rt_swi(c, (w >> 16) & 0xFF, pc);
                    if (np) JUMP(np);
                } else if ((w & 0x0F000010) == 0x0E000010) {
                    u32 rdI = (w >> 12) & 15;
                    if (w & (1u << 20)) {
                        u32 v = rt_mrc(c, (w >> 8) & 15, (w >> 21) & 7, (w >> 16) & 15, w & 15, (w >> 5) & 7);
                        if (rdI != 15) c->r[rdI] = v;
                    } else {
                        np = rt_mcr(c, (w >> 8) & 15, (w >> 21) & 7, (w >> 16) & 15, w & 15, (w >> 5) & 7, c->r[rdI], pc);
                        if (np) JUMP(np);
                    }
                }
                continue;
            default:
                continue; /* coprocessor transfers are ignored, as in translated code */
            }
        }
    }
}

u32 rt_interpret(Cpu *c, u32 entry) { return rt_interpret_mode(c, entry, (entry & 1) ? 1 : -1); }
