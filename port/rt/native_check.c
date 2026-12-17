/*
 * The native check (docs/pc_runtime.md): tests that a native, the runtime's own version of a game
 * function (armgen.py NATIVE), gives the same results as the translated one. Build with
 * -DRH_NATIVE_CHECK=ON, enable with RH_NATIVE_CHECK=name[,name...] or "all".
 *
 * For each call (rt_nchk_site):
 *   1. Save the registers, main RAM, the DTCM and the geometry engine's state.
 *   2. Run the translated code and record its geometry commands (a tap in gx_exec, gpu3d.c).
 *   3. Keep the results and restore the state.
 *   4. Run the native and record its commands. Those that add vertices or swap buffers are not
 *      executed, so no polygon is made twice.
 *   5. Compare, and go on with the translated code's results.
 *
 * Compared:
 *   - the address returned to
 *   - r4 to r11, sp, and r0 if the function returns a value
 *   - main RAM and the DTCM, except RT_NCHK_STACK bytes below each mode's sp (dead stack)
 *   - the geometry commands in order, without NOPs
 * r1 to r3, r12, lr and the flags may differ; those count as "scratch", and as mismatches only with
 * RH_NATIVE_CHECK_STRICT=1.
 *
 * I/O registers, VRAM, OAM, palettes, WRAM, the ITCM and the polygon lists are not restored or
 * compared. So a DMA is started twice, and an interrupt the translated code acknowledged is gone
 * for the native.
 *
 * Both runs get a large budget (BIG) so they do not yield. If one does anyway, the call is skipped.
 * The timing differs from a run without the check.
 */
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef RT_NATIVE_CHECK

extern u32 rt_nchk_events; /* cpu.c: yields and thread switches */
extern int (*gpu3d_exec_tap)(u8 cmd, const u32 *p, int n); /* gpu3d.c gx_exec */
size_t gpu3d_check_size(void);                  /* gpu3d.c: size of the engine's state */
void gpu3d_check_state(void *buf, BOOL load);

#define BIG 0x20000000          /* budget given to each run */
#define RT_NCHK_STACK 0x2000u   /* bytes below sp that are not compared */
#define PAGE 4096u
#define NPAGE (HW_MAIN_RAM_SIZE / PAGE)
#define SHOW_RANGES 8

/* ---- the natives ---- */
#define RT_NCHK_RUN(fn, entry, kind, ret, pcoff) \
    static u32 run_##fn(Cpu *c) { return (u32)fn(c); }
RT_NCHK_LIST(RT_NCHK_RUN)
#undef RT_NCHK_RUN

typedef struct Native {
    const char *name;
    u32 entry;
    BOOL np;    /* returns the address to continue at, not a BOOL */
    BOOL ret;   /* the function returns a value in r0 */
    BOOL pcOff; /* declines in the normal PC build */
    u32 (*run)(Cpu *c);
    BOOL on;
    /* counts */
    u64 calls, checked, match, bad, skipped, declined, unchecked, scratch, retOdd;
    u64 badRet, badReg, badMem, badGx;
    u64 usedT, usedN, cmdsT, cmdsN;
    u32 shown;
} Native;

#define KIND_B FALSE
#define KIND_N TRUE
#define RT_NCHK_ROW(fn, entry, kind, ret, pcoff) {#fn, entry, KIND_##kind, ret, pcoff, run_##fn},
static Native sNat[RT_NCHK_COUNT] = {RT_NCHK_LIST(RT_NCHK_ROW)};
#undef RT_NCHK_ROW

static int sInit, sBusy, sDecline = -1, sStrict;
static u32 sEvery = 1, sShow = 3;

/* ---- the geometry commands, each recorded as [cmd | n << 8] and n parameters ---- */
typedef struct Rec {
    u32 *w;
    u32 n, cap, cmds;
} Rec;
static Rec sRecT, sRecN, *sRec;
static int sSuppress;

static void rec_put(Rec *r, u32 v)
{
    if (r->n == r->cap) {
        r->cap = r->cap ? r->cap * 2 : 4096;
        r->w = (u32 *)realloc(r->w, r->cap * sizeof(u32));
        if (!r->w) {
            fprintf(stderr, "native check: out of memory\n");
            exit(1);
        }
    }
    r->w[r->n++] = v;
}

static int gx_tap(u8 cmd, const u32 *p, int n)
{
    int i;
    if (cmd == 0x00) return 0; /* NOP, the padding of packed command words */
    if (n < 0) n = 0;
    rec_put(sRec, cmd | ((u32)n << 8));
    for (i = 0; i < n; i++) rec_put(sRec, p[i]);
    sRec->cmds++;
    /* in the native's run, vertices (0x23-0x28) and SWAP_BUFFERS (0x50) are not executed */
    return sSuppress && ((cmd >= 0x23 && cmd <= 0x28) || cmd == 0x50);
}

/* ---- memory ---- */
static u8 *sSnap, *sRamT; /* main RAM before the call, and the pages the translated code changed */
static u8 sDirtyT[NPAGE], sDirtyN[NPAGE];
static u8 sDtcm0[0x4000], sDtcmT[0x4000];
static void *sGx0, *sGxT; /* the geometry engine before the call and after the translated code */

static void dirty_pages(const u8 *now, const u8 *was, u8 *dirty)
{
    u32 i;
    for (i = 0; i < NPAGE; i++) dirty[i] = memcmp(now + i * PAGE, was + i * PAGE, PAGE) != 0;
}

/* Whether a is in dead stack: within RT_NCHK_STACK bytes below the sp of any mode. The other
 * modes matter because of interrupt handlers. */
static u32 sSps[7], sNSps;
static void sps_set(const Cpu *c)
{
    int i;
    sNSps = 0;
    sSps[sNSps++] = c->r[13];
    for (i = 0; i < 6; i++) sSps[sNSps++] = c->bank13[i];
}
static BOOL below_sp(u32 a)
{
    u32 i;
    for (i = 0; i < sNSps; i++)
        if (sSps[i] - a - 1u < RT_NCHK_STACK) return TRUE;
    return FALSE;
}

typedef struct Ranges {
    u32 n, bytes;
    u32 lo[SHOW_RANGES], hi[SHOW_RANGES];
} Ranges;

static void range_add(Ranges *r, u32 a)
{
    r->bytes++;
    if (r->n && r->hi[r->n - 1] + 16 >= a) { /* joined if the gap is under 16 bytes */
        r->hi[r->n - 1] = a + 1;
        return;
    }
    if (r->n < SHOW_RANGES) {
        r->lo[r->n] = a;
        r->hi[r->n] = a + 1;
    }
    r->n++;
}

static void cmp_bytes(Ranges *r, const u8 *a, const u8 *b, u32 len, u32 base)
{
    u32 i;
    for (i = 0; i < len; i++)
        if (a[i] != b[i] && !below_sp(base + i)) range_add(r, base + i);
}

/* ---- set up and summary ---- */
static void summary(void)
{
    int i;
    BOOL any = FALSE;
    for (i = 0; i < RT_NCHK_COUNT; i++) any |= sNat[i].on;
    if (!any) return;
    fprintf(stderr, "native check: summary (every %u%s)\n", sEvery, sStrict ? ", strict" : "");
    fprintf(stderr, "  %-18s %9s %8s %8s %8s %7s %8s %8s  %s\n", "native", "calls", "checked", "match", "mismatch",
            "skipped", "declined", "scratch", "mismatches by kind; budget used, translated/native; commands");
    for (i = 0; i < RT_NCHK_COUNT; i++) {
        Native *e = &sNat[i];
        if (!e->on) continue;
        fprintf(stderr, "  %-18s %9llu %8llu %8llu %8llu %7llu %8llu %8llu  ret %llu reg %llu mem %llu gx %llu; %llu/%llu; %llu/%llu\n",
                e->name, (unsigned long long)e->calls, (unsigned long long)e->checked, (unsigned long long)e->match,
                (unsigned long long)e->bad, (unsigned long long)e->skipped, (unsigned long long)e->declined,
                (unsigned long long)e->scratch, (unsigned long long)e->badRet, (unsigned long long)e->badReg,
                (unsigned long long)e->badMem, (unsigned long long)e->badGx, (unsigned long long)e->usedT,
                (unsigned long long)e->usedN, (unsigned long long)e->cmdsT, (unsigned long long)e->cmdsN);
        if (e->retOdd) fprintf(stderr, "    %llu calls whose translated code left by another address than lr\n", (unsigned long long)e->retOdd);
    }
}

static void init(void)
{
    const char *v = getenv("RH_NATIVE_CHECK"), *s;
    int i, n = 0;
    sInit = 1;
    if (!v || !*v) return;
    for (i = 0; i < RT_NCHK_COUNT; i++) {
        size_t l = strlen(sNat[i].name);
        if (!strcmp(v, "all")) sNat[i].on = TRUE;
        for (s = v; (s = strstr(s, sNat[i].name)) != NULL; s += l)
            if ((s == v || s[-1] == ',') && (s[l] == ',' || s[l] == 0)) sNat[i].on = TRUE;
        n += sNat[i].on;
    }
    if (!n) {
        fprintf(stderr, "native check: no native named in RH_NATIVE_CHECK=%s; the natives:", v);
        for (i = 0; i < RT_NCHK_COUNT; i++) fprintf(stderr, " %s", sNat[i].name);
        fprintf(stderr, "\n");
        return;
    }
    if ((s = getenv("RH_NATIVE_CHECK_EVERY")) != NULL && atoi(s) > 0) sEvery = (u32)atoi(s);
    if ((s = getenv("RH_NATIVE_CHECK_SHOW")) != NULL) sShow = (u32)atoi(s);
    sStrict = (s = getenv("RH_NATIVE_CHECK_STRICT")) != NULL && atoi(s) != 0;
    sSnap = (u8 *)malloc(HW_MAIN_RAM_SIZE);
    sRamT = (u8 *)malloc(HW_MAIN_RAM_SIZE);
    sGx0 = malloc(gpu3d_check_size());
    sGxT = malloc(gpu3d_check_size());
    if (!sSnap || !sRamT || !sGx0 || !sGxT) {
        fprintf(stderr, "native check: out of memory\n");
        exit(1);
    }
    fprintf(stderr, "native check:");
    for (i = 0; i < RT_NCHK_COUNT; i++)
        if (sNat[i].on) fprintf(stderr, " %s", sNat[i].name);
    fprintf(stderr, " (every %u call%s)\n", sEvery, sEvery == 1 ? "" : "s");
    atexit(summary);
}

/* What the native does without the check. */
static u32 plain(Cpu *c, const Native *e) { return e->pcOff ? 0 : e->run(c); }

/* Sets the budget to what it was before, less what the run used. The lower limit is for a run
 * that yielded. */
static void budget_back(Cpu *c, s32 before)
{
    s64 b = (s64)c->budget - BIG + before;
    c->budget = b < -0x100000 ? 0 : (s32)b;
}

/* ---- reporting a mismatch ---- */
/* Word index of command k, or r->n. */
static u32 cmd_at(const Rec *r, u32 k)
{
    u32 i = 0;
    while (k-- && i < r->n) i += (r->w[i] >> 8) + 1;
    return i < r->n ? i : r->n;
}

/* RH_NATIVE_CHECK_DUMP=PREFIX writes the commands of a native's first mismatch, one a line, to
 * PREFIX_name_translated.txt and PREFIX_name_native.txt. */
static void dump_gx(const char *name)
{
    const char *pre = getenv("RH_NATIVE_CHECK_DUMP");
    int side;
    if (!pre || !*pre) return;
    for (side = 0; side < 2; side++) {
        const Rec *r = side ? &sRecN : &sRecT;
        char path[512];
        FILE *f;
        u32 at = 0, q, np;
        snprintf(path, sizeof path, "%s_%s_%s.txt", pre, name, side ? "native" : "translated");
        if (!(f = fopen(path, "w"))) continue;
        while (at < r->n) {
            np = r->w[at] >> 8;
            fprintf(f, "%02X", r->w[at] & 0xFF);
            for (q = 0; q < np; q++) fprintf(f, " %08X", r->w[at + 1 + q]);
            fprintf(f, "\n");
            at += np + 1;
        }
        fclose(f);
    }
}

/* Prints the first command that differs, marked with *, the two before it and a few after. */
static void show_gx(void)
{
    u32 i = 0, j = 0, k = 0, n, m, side;
    while (i < sRecT.n && j < sRecN.n) {
        n = (sRecT.w[i] >> 8) + 1;
        m = (sRecN.w[j] >> 8) + 1;
        if (n != m || memcmp(sRecT.w + i, sRecN.w + j, n * 4)) break;
        i += n;
        j += m;
        k++;
    }
    fprintf(stderr, "    gx: %u and %u commands, the first to differ #%u\n", sRecT.cmds, sRecN.cmds, k);
    for (side = 0; side < 2; side++) {
        const Rec *r = side ? &sRecN : &sRecT;
        u32 from = k >= 2 ? k - 2 : 0, x, at = cmd_at(r, from), q, np;
        fprintf(stderr, "      %-10s from #%u:", side ? "native" : "translated", from);
        for (x = 0; x < 8 && at < r->n; x++) {
            np = r->w[at] >> 8;
            fprintf(stderr, " %s%02X", x == k - from ? "*" : "", r->w[at] & 0xFF);
            for (q = 0; q < np && q < 3; q++) fprintf(stderr, ",%X", r->w[at + 1 + q]);
            if (np > 3) fprintf(stderr, ",..");
            at += np + 1;
        }
        fprintf(stderr, "\n");
    }
}

static void show_ranges(const char *what, const Ranges *r, const u8 *(*tr)(u32), const u8 *(*nr)(u32))
{
    u32 i;
    if (!r->n) return;
    fprintf(stderr, "    %s: %u bytes in %u ranges:", what, r->bytes, r->n);
    for (i = 0; i < r->n && i < SHOW_RANGES; i++) {
        fprintf(stderr, " %08X-%08X", r->lo[i], r->hi[i] - 1);
        if (i == 0 && r->hi[i] - r->lo[i] >= 1) {
            const u8 *a = tr(r->lo[i]), *b = nr(r->lo[i]);
            u32 q, len = r->hi[i] - r->lo[i] < 8 ? r->hi[i] - r->lo[i] : 8;
            fprintf(stderr, " (translated");
            for (q = 0; q < len; q++) fprintf(stderr, " %02X", a[q]);
            fprintf(stderr, ", native");
            for (q = 0; q < len; q++) fprintf(stderr, " %02X", b[q]);
            fprintf(stderr, ")");
        }
    }
    fprintf(stderr, r->n > SHOW_RANGES ? " ...\n" : "\n");
}
static const u8 *ram_t(u32 a)
{
    u32 o = a - 0x02000000u;
    return (sDirtyT[o / PAGE] ? sRamT : sSnap) + o;
}
static const u8 *ram_n(u32 a) { return hw_main_ram + (a - 0x02000000u); }
static const u8 *dtcm_t(u32 a) { return sDtcmT + (a - rt_dtcm_base); }
static const u8 *dtcm_n(u32 a) { return rt_dtcm + (a - rt_dtcm_base); }

/* ---- the check ---- */
static u32 check(Cpu *c, Native *e)
{
    Cpu s0, t;
    s32 b0 = c->budget;
    u32 ev, dtcmBase = rt_dtcm_base, npT, rN, lr, i;
    s32 usedT, usedN;
    BOOL okRet, okReg = TRUE, okMem, okGx, scratch = FALSE;
    Ranges rr, rd;
    static const int kept[] = {4, 5, 6, 7, 8, 9, 10, 11, 13};
    static const int free_[] = {1, 2, 3, 12, 14};

    s0 = *c;
    lr = s0.r[14] & ~1u;
    memcpy(sSnap, hw_main_ram, HW_MAIN_RAM_SIZE);
    memcpy(sDtcm0, rt_dtcm, sizeof sDtcm0);
    gpu3d_check_state(sGx0, FALSE);
    sBusy = 1;

    /* the translated code, with the native declining */
    ev = rt_nchk_events;
    sRecT.n = sRecT.cmds = 0;
    sRec = &sRecT;
    sSuppress = 0;
    gpu3d_exec_tap = gx_tap;
    c->budget = BIG;
    sDecline = (int)(e - sNat);
    npT = rt_call(c, e->entry);
    sDecline = -1;
    gpu3d_exec_tap = NULL;
    usedT = BIG - c->budget;
    e->usedT += (u64)usedT;
    budget_back(c, b0);
    if (rt_nchk_events != ev || rt_dtcm_base != dtcmBase) {
        sBusy = 0;
        e->skipped++;
        return e->np ? npT : 1;
    }
    t = *c;
    if (!e->np && npT != lr) e->retOdd++;

    /* save the result and restore the memory */
    dirty_pages(hw_main_ram, sSnap, sDirtyT);
    for (i = 0; i < NPAGE; i++)
        if (sDirtyT[i]) {
            memcpy(sRamT + i * PAGE, hw_main_ram + i * PAGE, PAGE);
            memcpy(hw_main_ram + i * PAGE, sSnap + i * PAGE, PAGE);
        }
    memcpy(sDtcmT, rt_dtcm, sizeof sDtcmT);
    memcpy(rt_dtcm, sDtcm0, sizeof sDtcm0);
    gpu3d_check_state(sGxT, FALSE);
    gpu3d_check_state(sGx0, TRUE);

    /* the native */
    *c = s0;
    c->budget = BIG;
    ev = rt_nchk_events;
    sRecN.n = sRecN.cmds = 0;
    sRec = &sRecN;
    sSuppress = 1;
    gpu3d_exec_tap = gx_tap;
    rN = e->run(c);
    gpu3d_exec_tap = NULL;
    sSuppress = 0;
    usedN = BIG - c->budget;
    e->usedN += (u64)usedN;
    if (rt_nchk_events != ev)
        fprintf(stderr, "native check: %s at %08X (lr %08X) met a yield or a thread switch in the native's run: "
                "the game's state after it may be wrong\n", e->name, e->entry, lr);

    if (!rN) {
        e->declined++;
    } else {
        e->checked++;
        e->cmdsT += sRecT.cmds;
        e->cmdsN += sRecN.cmds;
        okRet = e->np ? rN == npT : npT == lr;
        for (i = 0; i < sizeof kept / sizeof kept[0]; i++) okReg &= c->r[kept[i]] == t.r[kept[i]];
        if (e->ret) okReg &= c->r[0] == t.r[0];
        else scratch |= c->r[0] != t.r[0];
        for (i = 0; i < sizeof free_ / sizeof free_[0]; i++) scratch |= c->r[free_[i]] != t.r[free_[i]];
        scratch |= c->n != t.n || c->z != t.z || c->cf != t.cf || c->v != t.v || c->q != t.q;
        if (scratch) e->scratch++;
        if (sStrict) okReg &= !scratch;

        sps_set(&t);
        memset(&rr, 0, sizeof rr);
        memset(&rd, 0, sizeof rd);
        dirty_pages(hw_main_ram, sSnap, sDirtyN);
        for (i = 0; i < NPAGE; i++)
            if (sDirtyT[i] || sDirtyN[i])
                cmp_bytes(&rr, sDirtyT[i] ? sRamT + i * PAGE : sSnap + i * PAGE, hw_main_ram + i * PAGE, PAGE,
                          0x02000000u + i * PAGE);
        cmp_bytes(&rd, sDtcmT, rt_dtcm, sizeof sDtcmT, rt_dtcm_base);
        okMem = rr.n == 0 && rd.n == 0;
        okGx = sRecT.n == sRecN.n && !memcmp(sRecT.w, sRecN.w, sRecT.n * sizeof(u32));

        if (okRet && okReg && okMem && okGx) {
            e->match++;
        } else {
            e->bad++;
            e->badRet += !okRet;
            e->badReg += !okReg;
            e->badMem += !okMem;
            e->badGx += !okGx;
            if (e->shown < sShow) {
                e->shown++;
                fprintf(stderr, "native check: %s mismatch, call %llu (r0 %08X r1 %08X r2 %08X r3 %08X sp %08X lr %08X); budget used %d/%d\n",
                        e->name, (unsigned long long)e->calls, s0.r[0], s0.r[1], s0.r[2], s0.r[3], s0.r[13], lr,
                        (int)usedT, (int)usedN);
                if (!okRet) fprintf(stderr, "    left by: translated %08X, native %08X%s\n", npT, rN, e->np ? "" : " (nonzero: by lr)");
                for (i = 0; i < 16; i++)
                    if (c->r[i] != t.r[i] && i != 15)
                        fprintf(stderr, "    r%u: translated %08X, native %08X%s\n", i, t.r[i], c->r[i],
                                (i == 0 && !e->ret) || i == 1 || i == 2 || i == 3 || i == 12 || i == 14 ? " (scratch)" : "");
                if (!okGx) {
                    show_gx();
                    if (e->shown == 1) dump_gx(e->name);
                }
                show_ranges("main RAM", &rr, ram_t, ram_n);
                show_ranges("DTCM", &rd, dtcm_t, dtcm_n);
            }
        }
    }

    /* restore the translated code's result */
    dirty_pages(hw_main_ram, sSnap, sDirtyN);
    for (i = 0; i < NPAGE; i++) {
        if (sDirtyT[i]) memcpy(hw_main_ram + i * PAGE, sRamT + i * PAGE, PAGE);
        else if (sDirtyN[i]) memcpy(hw_main_ram + i * PAGE, sSnap + i * PAGE, PAGE);
    }
    memcpy(rt_dtcm, sDtcmT, sizeof sDtcmT);
    gpu3d_check_state(sGxT, TRUE);
    *c = t;
    sBusy = 0;
    return e->np ? npT : 1;
}

/* A call to a native at the entry of a translated function (rt.h, RT_NCHK_SITES). */
u32 rt_nchk_site(Cpu *c, int id)
{
    Native *e = &sNat[id];
    if (sDecline == id) { /* step 2 of a checked call */
        sDecline = -1;
        return 0;
    }
    if (!sInit) init();
    if (!e->on || sBusy || c->id != HW_ARM9) return plain(c, e);
    e->calls++;
    if ((e->calls - 1) % sEvery) {
        e->unchecked++;
        return plain(c, e);
    }
    return check(c, e);
}

#endif /* RT_NATIVE_CHECK */
