/* CPU runtime for translated code: status registers, call dispatch, interrupts, thread switches
 * (one host fiber per guest thread), BIOS calls and CP15. See docs/pc_runtime.md. */
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "rt.h"
#include "rt_internal.h"
#include "state.h"

RT_HOTDATA Cpu rt_cpu9, rt_cpu7;

#define BIOS_IRQ_RET 0xFFFFFF00u

/* ------------------------------------------------------------------ memory helpers */

u32 rt_rd32(Cpu *c, u32 a) { return c->id == HW_ARM9 ? m9_rd32(c, a) : m7_rd32(c, a); }
u32 rt_rd16(Cpu *c, u32 a) { return c->id == HW_ARM9 ? m9_rd16u(c, a) : m7_rd16u(c, a); }
u32 rt_rd8(Cpu *c, u32 a) { return c->id == HW_ARM9 ? m9_rd8(c, a) : m7_rd8(c, a); }
void rt_wr32(Cpu *c, u32 a, u32 v)
{
    if (c->id == HW_ARM9) m9_wr32(c, a, v); else m7_wr32(c, a, v);
}
void rt_wr16(Cpu *c, u32 a, u32 v)
{
    if (c->id == HW_ARM9) m9_wr16(c, a, v); else m7_wr16(c, a, v);
}
void rt_wr8(Cpu *c, u32 a, u32 v)
{
    if (c->id == HW_ARM9) m9_wr8(c, a, v); else m7_wr8(c, a, v);
}

/* ------------------------------------------------------------------ errors */

static void dump_cpu(FILE *f, Cpu *c)
{
    int i;
    fprintf(f, "%s cpsr=%08X budget=%d instrs=%llu\n", c->id == HW_ARM9 ? "ARM9" : "ARM7",
            rt_get_cpsr(c), c->budget, (unsigned long long)c->instrs);
    for (i = 0; i < 16; i++)
        fprintf(f, " r%-2d=%08X%s", i, c->r[i], (i % 4) == 3 ? "\n" : "");
}

void rt_fatal(const char *fmt, ...)
{
    va_list ap;
    FILE *f = fopen("rh_crash.txt", "w");
    va_start(ap, fmt);
    fprintf(stderr, "fatal: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    if (f) {
        va_start(ap, fmt);
        vfprintf(f, fmt, ap);
        fprintf(f, "\n");
        va_end(ap);
        dump_cpu(f, &rt_cpu9);
        dump_cpu(f, &rt_cpu7);
        fprintf(f, "time=%llu\n", (unsigned long long)hw_now());
        {
            extern u32 rt_interp_hist[64][2];
            extern int rt_interp_histPos;
            int k;
            for (k = 0; k < 64; k++) {
                int i = (rt_interp_histPos + k) & 63;
                if (rt_interp_hist[i][1]) fprintf(f, "interp jump %08X -> %08X\n", rt_interp_hist[i][0], rt_interp_hist[i][1]);
            }
        }
        fclose(f);
    }
    dump_cpu(stderr, &rt_cpu9);
    dump_cpu(stderr, &rt_cpu7);
    fflush(stderr);
    exit(1);
}

void rt_undefined(Cpu *c, u32 pc) { rt_fatal("%s: undefined instruction at %08X", c->id ? "ARM7" : "ARM9", pc); }
void rt_missing_code(Cpu *c, u32 pc) { rt_fatal("%s: reached untranslated code at %08X", c->id ? "ARM7" : "ARM9", pc); }

/* ------------------------------------------------------------------ status registers */

static int bank_of(u32 mode)
{
    switch (mode & 0x1F) {
    case MODE_FIQ: return 1;
    case MODE_IRQ: return 2;
    case MODE_SVC: return 3;
    case MODE_ABT: return 4;
    case MODE_UND: return 5;
    default: return 0;
    }
}

RT_HOTP static void switch_mode(Cpu *c, u32 nm)
{
    u32 om = c->cpsr & 0x1F;
    int ob, nb, i;
    nm &= 0x1F;
    if (om == nm) return;
    ob = bank_of(om);
    nb = bank_of(nm);
    if (ob != nb) {
        c->bank13[ob] = c->r[13];
        c->bank14[ob] = c->r[14];
        c->bankspsr[ob] = c->spsr;
        c->r[13] = c->bank13[nb];
        c->r[14] = c->bank14[nb];
        c->spsr = c->bankspsr[nb];
    }
    if ((om == MODE_FIQ) != (nm == MODE_FIQ)) {
        for (i = 0; i < 5; i++) {
            if (nm == MODE_FIQ) { c->usr8[i] = c->r[8 + i]; c->r[8 + i] = c->fiq8[i]; }
            else { c->fiq8[i] = c->r[8 + i]; c->r[8 + i] = c->usr8[i]; }
        }
    }
    c->cpsr = (c->cpsr & ~0x1Fu) | nm;
}

RT_HOTP u32 rt_get_cpsr(Cpu *c)
{
    return (c->n << 31) | (c->z << 30) | (c->cf << 29) | (c->v << 28) | (c->q << 27) | (c->cpsr & 0xFF);
}

RT_HOTP void rt_set_cpsr(Cpu *c, u32 val, u32 mask)
{
    if (mask & 0xFF000000u) {
        c->n = val >> 31;
        c->z = (val >> 30) & 1;
        c->cf = (val >> 29) & 1;
        c->v = (val >> 28) & 1;
        c->q = (val >> 27) & 1;
    }
    if ((mask & 0xFF) && (c->cpsr & 0x1F) != MODE_USR) {
        switch_mode(c, val & 0x1F);
        c->cpsr = (c->cpsr & 0x1F) | (val & 0xE0);
    }
}

u32 rt_get_spsr(Cpu *c) { return c->spsr; }

void rt_set_spsr(Cpu *c, u32 val, u32 mask)
{
    u32 m = c->cpsr & 0x1F;
    if (m == MODE_USR || m == MODE_SYS) return;
    c->spsr = (c->spsr & ~mask) | (val & mask);
}

void rt_restore_cpsr(Cpu *c)
{
    u32 m = c->cpsr & 0x1F;
    if (m == MODE_USR || m == MODE_SYS) return;
    rt_set_cpsr(c, c->spsr, 0xFFFFFFFFu);
}

u32 rt_user_reg(Cpu *c, int n)
{
    u32 m = c->cpsr & 0x1F;
    if (m == MODE_USR || m == MODE_SYS) return c->r[n];
    if (n >= 8 && n <= 12) return m == MODE_FIQ ? c->usr8[n - 8] : c->r[n];
    if (n == 13) return c->bank13[0];
    if (n == 14) return c->bank14[0];
    return c->r[n];
}

void rt_set_user_reg(Cpu *c, int n, u32 v)
{
    u32 m = c->cpsr & 0x1F;
    if (m == MODE_USR || m == MODE_SYS) { c->r[n] = v; return; }
    if (n >= 8 && n <= 12) {
        if (m == MODE_FIQ) c->usr8[n - 8] = v; else c->r[n] = v;
    } else if (n == 13) c->bank13[0] = v;
    else if (n == 14) c->bank14[0] = v;
    else c->r[n] = v;
}

void rt_user_bank_load_begin(Cpu *c)
{
    c->userSpCapture = rt_user_reg(c, 13);
    c->userSpCaptured = TRUE;
}

/* ------------------------------------------------------------------ call dispatch */

/* The last lookups, by address. The tables never change, so misses are kept too. Most
 * indirect calls go to a few targets, and the search takes a dozen steps. */
#define FUNC_CACHE 2048
#define FUNC_HASH(addr) ((((addr) >> 1) ^ ((addr) >> 12)) & (FUNC_CACHE - 1))
typedef struct {
    u32 key; /* address + 1, 0 = empty */
    const RtFunc *f;
    RtFn direct; /* f->fn when rt_call can call it as it is */
} FuncCacheEntry;
static FuncCacheEntry g_funcCache[2][FUNC_CACHE];

static BOOL force_interp(Cpu *c);

RT_NOINLINE static const RtFunc *find_func_slow(Cpu *c, u32 addr)
{
    int arm9 = c->id == HW_ARM9;
    const RtFunc *t = arm9 ? r9_funcs : r7_funcs, *found = NULL;
    int lo = 0, hi = (arm9 ? r9_func_count : r7_func_count) - 1;
    FuncCacheEntry *e = &g_funcCache[arm9][FUNC_HASH(addr)];
    while (lo <= hi) {
        int mid = (lo + hi) >> 1;
        if (t[mid].addr == addr) {
            found = &t[mid];
            break;
        }
        if (t[mid].addr < addr) lo = mid + 1; else hi = mid - 1;
    }
    e->key = addr + 1;
    e->f = found;
    e->direct = found && found->fn && !force_interp(c) ? found->fn : NULL;
    return found;
}

RT_HOT static inline const RtFunc *find_func(Cpu *c, u32 addr)
{
    const FuncCacheEntry *e = &g_funcCache[c->id == HW_ARM9][FUNC_HASH(addr)];
    if (e->key == addr + 1) return e->f;
    return find_func_slow(c, addr);
}

RT_HOT BOOL rt_is_entry(Cpu *c, u32 addr)
{
    addr &= ~1u;
    return find_func(c, addr) != NULL || rt_hle_find(c, addr) != NULL;
}

static BOOL rt_func_thumb(Cpu *c, u32 addr)
{
    const RtFunc *f = find_func(c, addr);
    return f && f->thumb;
}

static int g_forceInterp = -1; /* debug: RH_INTERP=7 or 9 runs that CPU through the interpreter */

static BOOL force_interp(Cpu *c)
{
    if (g_forceInterp < 0) g_forceInterp = getenv("RH_INTERP") ? atoi(getenv("RH_INTERP")) : 0;
    return g_forceInterp == (c->id ? 7 : 9);
}

RT_HOT u32 rt_call(Cpu *c, u32 addr)
{
    const RtFunc *f;
    RtFn h;
    const FuncCacheEntry *e;
    addr &= ~1u;
    e = &g_funcCache[c->id == HW_ARM9][FUNC_HASH(addr)];
    if (e->key == addr + 1 && e->direct) return e->direct(c) & ~1u;
    f = find_func(c, addr);
    if (f && (!f->fn || force_interp(c))) return rt_interpret_mode(c, addr, f->thumb ? 1 : 0);
    if (f) return f->fn(c) & ~1u;
    h = rt_hle_find(c, addr);
    if (h) return h(c) & ~1u;
    return rt_interpret(c, addr);
}

/* Not RT_HOT, because the hot section's layout (port/dc/Makefile) depends on the size of
 * cpu.o's part of it. These are placed beside the translated code that calls them. */
u32 rt_call_site(Cpu *c, u32 addr, RtSite *s)
{
    const FuncCacheEntry *e;
    if (s->addr == addr && s->fn) return s->fn(c) & ~1u;
    /* as rt_call, but a target that can be called directly is remembered for the next time */
    find_func(c, addr);
    e = &g_funcCache[c->id == HW_ARM9][FUNC_HASH(addr)];
    if (e->direct && e->key == addr + 1) {
        s->addr = addr;
        s->fn = e->direct;
        return e->direct(c) & ~1u;
    }
    return rt_call(c, addr);
}

u32 rt_call_entry(Cpu *c, u32 addr)
{
    const RtFunc *f;
    RtFn h;
    const FuncCacheEntry *e;
    addr &= ~1u;
    e = &g_funcCache[c->id == HW_ARM9][FUNC_HASH(addr)];
    if (e->key == addr + 1 && e->direct) return e->direct(c) & ~1u;
    f = find_func(c, addr);
    if (f && (!f->fn || force_interp(c))) return rt_interpret_mode(c, addr, f->thumb ? 1 : 0);
    if (f) return f->fn(c) & ~1u;
    h = rt_hle_find(c, addr);
    if (h) return h(c) & ~1u;
    return 1u;
}

u32 rt_call_any(Cpu *c, u32 addr)
{
    const RtFunc *f = find_func(c, addr & ~1u);
    RtFn h;
    if (f && (!f->fn || force_interp(c))) return rt_interpret_mode(c, addr & ~1u, f->thumb ? 1 : 0);
    if (f) return f->fn(c) & ~1u;
    h = rt_hle_find(c, addr & ~1u);
    if (h) return h(c) & ~1u;
    return rt_interpret(c, addr);
}

const char *rt_func_name(Cpu *c, u32 addr)
{
    const RtFunc *t = c->id == HW_ARM9 ? r9_funcs : r7_funcs;
    int lo = 0, hi = (c->id == HW_ARM9 ? r9_func_count : r7_func_count) - 1, best = -1;
    while (lo <= hi) {
        int mid = (lo + hi) >> 1;
        if (t[mid].addr <= addr) { best = mid; lo = mid + 1; } else hi = mid - 1;
    }
    return best >= 0 ? t[best].name : "?";
}

/* ------------------------------------------------------------------ fibers / threads */

/* Where a fiber's host stack waits (save states): the outermost runtime loop it is in. */
enum { WAIT_NONE, WAIT_SERVICE, WAIT_HALT, WAIT_INTR, WAIT_LOOP };
typedef struct RtWait {
    u32 kind;
    u32 pc;    /* where the guest code continues once the wait is over */
    u32 flags; /* WAIT_INTR: interrupt flags waited for */
} RtWait;

/* How a fiber begins: a new thread at its entry, or (rebuilt from a snapshot) by finishing
 * the wait it was saved in, or by resuming the way its interrupted context switch would. */
enum { START_FRESH, START_WAIT, START_PARKED };

typedef struct RtFiber {
    void *handle; /* NULL until first run (fibers rebuilt from a snapshot) */
    Cpu *cpu;
    u32 startPc;
    u32 startSp; /* the guest stack pointer its thread began with; 0: not known (a snapshot's) */
    BOOL parked, dead;
    u32 parkSp, parkPc;
    u32 resumeNp;
    RtWait wait;
    int depth; /* host frames holding guest state: IRQ handler, BIOS callback, interpreter */
    BOOL started;
    int start; /* START_* */
    struct RtFiber *next;
} RtFiber;

static RtFiber *g_fibers;

static RtWait wait_begin(Cpu *c, u32 kind, u32 pc, u32 flags)
{
    RtWait old = c->cur->wait;
    if (old.kind == WAIT_NONE) {
        c->cur->wait.kind = kind;
        c->cur->wait.pc = pc;
        c->cur->wait.flags = flags;
    }
    return old;
}

static void wait_end(Cpu *c, RtWait old) { c->cur->wait = old; }

void rt_host_frame(Cpu *c, int delta)
{
    if (c->cur) c->cur->depth += delta;
}

static u32 fiber_resume_start(RtFiber *f);
static u32 resume_at(Cpu *c, u32 np);

static void fiber_main(RtFiber *f)
{
    Cpu *c = f->cpu;
    u32 np = f->startPc;
    f->started = TRUE;
    if (f->start != START_FRESH) {
        /* rebuilt from a snapshot: there are no host frames below, so each return lands
         * here and continues inside the translated function that holds the return address */
        np = fiber_resume_start(f);
        for (;;) np = resume_at(c, np);
    }
    for (;;) {
        if (np == 0 || np == 0xFFFFFF00u)
            rt_fatal("%s: thread started at %08X returned to %08X", c->id ? "ARM7" : "ARM9", f->startPc, np);
        np = rt_call_any(c, np);
    }
}

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
static void *g_sched;
static VOID CALLBACK fiber_entry(LPVOID p) { fiber_main((RtFiber *)p); }
static void *fiber_new(RtFiber *f) { return CreateFiberEx(64 * 1024, 2 * 1024 * 1024, 0, fiber_entry, f); }
static void fiber_switch(void *h) { SwitchToFiber(h); }
static void fiber_init_sched(void) { g_sched = ConvertThreadToFiber(NULL); }
static void fiber_delete(void *h) { DeleteFiber(h); }
#elif defined(_arch_dreamcast)
/* SH-4 (KallistiOS has no ucontext). All fibers run on one KOS thread, each with its own stack.
 * dc_fiber_switch pushes the callee-saved registers of the m4-single ABI (r8-r14, pr, fpscr,
 * fr12-fr15), switches sp and pops the other fiber's. */
#ifndef RT_DC_FIBER_STACK_KB
#define RT_DC_FIBER_STACK_KB 64
#endif
#define DC_FIBER_STACK (RT_DC_FIBER_STACK_KB * 1024)
#define DC_CACHE_WAY 0x4000u /* the SH-4's operand cache */
typedef struct { u32 sp; u8 *stack; RtFiber *start; } DcFiber; /* start: not run yet */
static DcFiber g_sched_ctx;
static DcFiber *g_cur_ctx = &g_sched_ctx;
static void *g_sched = &g_sched_ctx;
static RtFiber *g_dcStarting;
void dc_fiber_switch(u32 *saveSp, u32 newSp);
__asm__(
    "    .text\n"
    "    .align 2\n"
    "    .global _dc_fiber_switch\n"
    "_dc_fiber_switch:\n"
    "    sts.l   pr, @-r15\n"
    "    mov.l   r14, @-r15\n"
    "    mov.l   r13, @-r15\n"
    "    mov.l   r12, @-r15\n"
    "    mov.l   r11, @-r15\n"
    "    mov.l   r10, @-r15\n"
    "    mov.l   r9, @-r15\n"
    "    mov.l   r8, @-r15\n"
    "    sts.l   fpscr, @-r15\n"
    "    fmov.s  fr15, @-r15\n"
    "    fmov.s  fr14, @-r15\n"
    "    fmov.s  fr13, @-r15\n"
    "    fmov.s  fr12, @-r15\n"
    "    mov.l   r15, @r4\n"
    "    mov     r5, r15\n"
    "    fmov.s  @r15+, fr12\n"
    "    fmov.s  @r15+, fr13\n"
    "    fmov.s  @r15+, fr14\n"
    "    fmov.s  @r15+, fr15\n"
    "    lds.l   @r15+, fpscr\n"
    "    mov.l   @r15+, r8\n"
    "    mov.l   @r15+, r9\n"
    "    mov.l   @r15+, r10\n"
    "    mov.l   @r15+, r11\n"
    "    mov.l   @r15+, r12\n"
    "    mov.l   @r15+, r13\n"
    "    mov.l   @r15+, r14\n"
    "    lds.l   @r15+, pr\n"
    "    rts\n"
    "    nop\n");
/* A new fiber's first switch "returns" here, on its own stack. */
static void dc_fiber_entry(void)
{
    RtFiber *f = g_dcStarting;
    g_dcStarting = NULL;
    fiber_main(f);
    rt_fatal("fiber returned");
}
static void *fiber_new(RtFiber *f)
{
    DcFiber *u = (DcFiber *)calloc(1, sizeof(DcFiber));
    u32 *frame, fpscr;
    if (!u) return NULL;
    uintptr_t top;
    /* Place the stack's top half a data cache (16 KB, direct mapped) away from the CPUs'
     * registers, or the two can keep evicting each other. Takes up to 16 KB more per stack. */
    u->stack = (u8 *)malloc(DC_FIBER_STACK + DC_CACHE_WAY);
    if (!u->stack) { free(u); return NULL; }
    __asm__ volatile("sts fpscr, %0" : "=r"(fpscr));
    top = ((uintptr_t)u->stack + DC_FIBER_STACK + DC_CACHE_WAY) & ~(uintptr_t)7;
    top -= (top - ((uintptr_t)&rt_cpu7 + DC_CACHE_WAY / 2)) & (DC_CACHE_WAY - 1);
    /* the image dc_fiber_switch pops: fr12-fr15, fpscr, r8-r14, pr */
    frame = (u32 *)top - 13;
    memset(frame, 0, 13 * 4);
    frame[4] = fpscr;
    frame[12] = (u32)(uintptr_t)dc_fiber_entry;
    u->start = f;
    u->sp = (u32)(uintptr_t)frame;
    return u;
}
static void fiber_switch(void *h)
{
    DcFiber *from = g_cur_ctx, *to = (DcFiber *)h;
    if (from == to) return;
    g_cur_ctx = to;
    if (to->start) {
        g_dcStarting = to->start;
        to->start = NULL;
    }
    dc_fiber_switch(&from->sp, to->sp);
}
static void fiber_init_sched(void) {}
static void fiber_delete(void *h)
{
    DcFiber *u = (DcFiber *)h;
    if (!u || u == &g_sched_ctx) return;
    free(u->stack);
    free(u);
}
#else
#include <ucontext.h>
typedef struct { ucontext_t ctx; } UFiber;
static UFiber g_sched_ctx;
static UFiber *g_cur_ctx = &g_sched_ctx;
static void *g_sched = &g_sched_ctx;
static void fiber_entry_u(unsigned hi, unsigned lo)
{
    uintptr_t p = ((uintptr_t)hi << 32) | lo;
    fiber_main((RtFiber *)p);
}
static void *fiber_new(RtFiber *f)
{
    UFiber *u = (UFiber *)calloc(1, sizeof(UFiber));
    size_t sz = 2 * 1024 * 1024;
    uintptr_t p = (uintptr_t)f;
    getcontext(&u->ctx);
    u->ctx.uc_stack.ss_sp = malloc(sz);
    u->ctx.uc_stack.ss_size = sz;
    u->ctx.uc_link = NULL;
    makecontext(&u->ctx, (void (*)(void))fiber_entry_u, 2, (unsigned)(p >> 32), (unsigned)p);
    return u;
}
static void fiber_switch(void *h)
{
    UFiber *from = g_cur_ctx;
    g_cur_ctx = (UFiber *)h;
    swapcontext(&from->ctx, &((UFiber *)h)->ctx);
}
static void fiber_init_sched(void) {}
static void fiber_delete(void *h)
{
    UFiber *u = (UFiber *)h;
    if (!u || u == &g_sched_ctx) return;
    free(u->ctx.uc_stack.ss_sp);
    free(u);
}
#endif

static RtFiber *fiber_create(Cpu *c, u32 pc)
{
    RtFiber *f = (RtFiber *)calloc(1, sizeof(RtFiber));
    if (!f) rt_fatal("out of memory");
    f->cpu = c;
    f->startPc = pc;
    f->handle = fiber_new(f);
    if (!f->handle) rt_fatal("cannot create fiber");
    f->next = g_fibers;
    g_fibers = f;
    return f;
}

RT_HOTP static void *fiber_handle(RtFiber *f)
{
    if (!f->handle) {
        f->handle = fiber_new(f);
        if (!f->handle) rt_fatal("cannot create fiber");
    }
    return f->handle;
}

void rt_init_cpu_fibers(void)
{
    fiber_init_sched();
    rt_cpu9.cur = fiber_create(&rt_cpu9, rt_cpu9.r[15]);
    rt_cpu7.cur = fiber_create(&rt_cpu7, rt_cpu7.r[15]);
}

#ifdef RT_NATIVE_CHECK
u32 rt_nchk_events; /* native_check.c: yields and thread switches, which a checked call must not meet */
#endif

/* Called from a CPU fiber: give control back to the scheduler. */
void rt_yield(Cpu *c)
{
    (void)c;
#ifdef RT_NATIVE_CHECK
    rt_nchk_events++;
#endif
    fiber_switch(g_sched);
}

/* Called by the scheduler: run the CPU until its budget is used up or it halts. */
RT_HOT void rt_run(Cpu *c)
{
    fiber_switch(fiber_handle(c->cur));
}

static u32 adjust_target(Cpu *c, u32 x)
{
    /* A context saved by OS_SaveContext resumes at its final `bx lr`. */
    if (c->id == HW_ARM9 || (x & 3) == 0) {
        if (rt_rd32(c, x) == 0xE12FFF1Eu) return c->r[14] & ~1u;
    }
    if (rt_rd16(c, x) == 0x4770) return c->r[14] & ~1u;
    return x;
}

static int ctxlog_on(void)
{
    static int v = -1;
    if (v < 0) v = getenv("RH_CTXLOG") != NULL;
    return v;
}

static int irqlog_on(void)
{
    static int v = -1;
    if (v < 0) v = getenv("RH_IRQLOG") != NULL;
    return v;
}

static u32 context_switch(Cpu *c, u32 target, u32 parkSp, u32 parkPc)
{
    RtFiber *cur = c->cur, *f, *best = NULL;
    u32 sp = c->r[13], x;
    BOOL entry = rt_is_entry(c, target);
#ifdef RT_NATIVE_CHECK
    rt_nchk_events++;
#endif
    for (f = g_fibers; f; f = f->next)
        if (f->cpu == c && f != cur && f->parked && !f->dead && f->parkSp == sp) { best = f; break; }
    if (!best && !entry) {
        u32 bestd = 0x81;
        for (f = g_fibers; f; f = f->next) {
            u32 d;
            if (f->cpu != c || f == cur || !f->parked || f->dead) continue;
            d = f->parkSp > sp ? f->parkSp - sp : sp - f->parkSp;
            if (d < bestd) { bestd = d; best = f; }
        }
    }
    if (!best) {
        if (!entry) {
            if (parkSp == sp) return target; /* same thread: plain jump */
            rt_fatal("%s: context switch to %08X (sp %08X) matches no thread", c->id ? "ARM7" : "ARM9", target, sp);
        }
        /* A thread that began on this stack is gone: the game ended it, or has reset. Free its
         * fiber, or the Dreamcast runs out of memory after one reset. */
        {
            RtFiber **pf = &g_fibers;
            while ((f = *pf) != NULL) {
                if (f->cpu == c && f != cur && f->parked && f->startSp == sp) {
                    *pf = f->next;
                    if (f->handle) fiber_delete(f->handle);
                    free(f);
                } else {
                    pf = &f->next;
                }
            }
        }
        best = fiber_create(c, target);
        best->startSp = sp;
        if (ctxlog_on()) {
            int n = 0;
            for (f = g_fibers; f; f = f->next) n++;
            fprintf(stderr, "ctx %s new thread at %08X sp=%08X: %d fibers\n", c->id ? "arm7" : "arm9", target, sp, n);
        }
    }
    if (ctxlog_on())
        fprintf(stderr, "ctx %s t=%llu -> %08X sp=%08X (%s) park sp=%08X pc=%08X fiber %p -> %p\n",
                c->id ? "arm7" : "arm9", (unsigned long long)hw_now(), target, sp,
                rt_func_name(c, target), parkSp, parkPc, (void *)cur, (void *)best);
    cur->parked = TRUE;
    cur->parkSp = parkSp;
    cur->parkPc = parkPc;
    best->parked = FALSE;
    best->resumeNp = target;
    c->cur = best;
    fiber_switch(fiber_handle(best));
    /* resumed */
    x = cur->resumeNp;
    if (ctxlog_on())
        fprintf(stderr, "  resumed fiber %p with %08X (park pc %08X) -> %08X\n", (void *)cur, x, parkPc,
                (parkPc && x == parkPc) ? 0 : adjust_target(c, x));
    if (parkPc && x == parkPc) return 0;
    return adjust_target(c, x);
}

u32 rt_context_jump(Cpu *c, u32 np)
{
    u32 parkSp = c->userSpCaptured ? c->userSpCapture : c->r[13];
    c->userSpCaptured = FALSE;
    return context_switch(c, np, parkSp, 0);
}

/* ------------------------------------------------------------------ interrupts */

u32 rt_irq(Cpu *c, u32 resumePc)
{
    u32 old = rt_get_cpsr(c), intSp = c->r[13], sp, handler, np, target;
    sound_run(); /* the mixer may be some lines behind (sched.c); it must not run past an interrupt handler */
    switch_mode(c, MODE_IRQ);
    c->spsr = old;
    c->cpsr = (c->cpsr & ~0x20u) | 0x80; /* ARM state, IRQs off */
    c->r[14] = resumePc + 4;
    sp = c->r[13] - 24;
    rt_wr32(c, sp + 0, c->r[0]);
    rt_wr32(c, sp + 4, c->r[1]);
    rt_wr32(c, sp + 8, c->r[2]);
    rt_wr32(c, sp + 12, c->r[3]);
    rt_wr32(c, sp + 16, c->r[12]);
    rt_wr32(c, sp + 20, c->r[14]);
    c->r[13] = sp;
    handler = c->id == HW_ARM9 ? rt_rd32(c, rt_dtcm_base + 0x3FFC) : rt_rd32(c, 0x0380FFFC);
    c->r[0] = 0x04000000;
    c->r[14] = BIOS_IRQ_RET;
    if (irqlog_on())
        fprintf(stderr, "irq %s enter resume %08X sp_irq %08X int_sp %08X\n", c->id ? "arm7" : "arm9", resumePc, sp, intSp);
    {
        RtWait w = c->cur->wait;
        c->cur->wait.kind = WAIT_NONE; /* waits inside the handler are its own */
        c->cur->depth++;
        np = rt_call(c, handler);
        c->cur->depth--;
        c->cur->wait = w;
    }
    if (irqlog_on()) fprintf(stderr, "irq %s handler returned %08X sp %08X\n", c->id ? "arm7" : "arm9", np, c->r[13]);
    if (np != BIOS_IRQ_RET)
        rt_fatal("%s: IRQ handler returned to %08X", c->id ? "ARM7" : "ARM9", np);
    sp = c->r[13];
    c->r[0] = rt_rd32(c, sp + 0);
    c->r[1] = rt_rd32(c, sp + 4);
    c->r[2] = rt_rd32(c, sp + 8);
    c->r[3] = rt_rd32(c, sp + 12);
    c->r[12] = rt_rd32(c, sp + 16);
    c->r[14] = rt_rd32(c, sp + 20);
    c->r[13] = sp + 24;
    target = (c->r[14] - 4) & ~1u;
    rt_restore_cpsr(c);
    c->userSpCaptured = FALSE;
    if (target == resumePc && c->r[13] == intSp) return 0;
    return context_switch(c, target, intSp, resumePc);
}

RT_HOT u32 rt_check_irq(Cpu *c, u32 pc)
{
    if (!(c->cpsr & 0x80) && io_irq_pending(c->id)) return rt_irq(c, pc);
    return 0;
}

/* Resuming a translated function at an address inside it (save states): resume_at() calls it
 * with this budget, so its entry check calls rt_service(), which restores the real budget and lr
 * and returns the address to jump to. RESUME_RET is the lr it sees, which no real return address
 * equals. */
#define RESUME_RET 0xFFFFFF20u
#define RESUME_BUDGET (-0x40000000)
typedef struct ResumeState {
    BOOL armed, miss;
    u32 target, func, lr;
    s32 budget;
} ResumeState;
static ResumeState g_resume[2];

RT_HOT u32 rt_service(Cpu *c, u32 pc)
{
    static int logn = -1;
    if (g_resume[c->id].armed) {
        ResumeState *rs = &g_resume[c->id];
        rs->armed = FALSE;
        c->budget = rs->budget;
        c->r[14] = rs->lr;
        return rs->target;
    }
    if (logn < 0) logn = getenv("RH_SVCLOG") ? atoi(getenv("RH_SVCLOG")) : 0;
    if (logn > 0 && pc != c->lastPc) {
        logn--;
        fprintf(stderr, "svc %s %08X %s r0=%08X r1=%08X sp=%08X lr=%08X\n", c->id ? "arm7" : "arm9", pc,
                rt_func_name(c, pc), c->r[0], c->r[1], c->r[13], c->r[14]);
    }
    c->lastPc = pc;
    if (c->budget <= 0) {
        RtWait old = wait_begin(c, WAIT_SERVICE, pc, 0);
        while (c->budget <= 0) rt_yield(c);
        wait_end(c, old);
    }
    return rt_check_irq(c, pc);
}

static u32 rt_halt(Cpu *c, u32 nextPc)
{
    RtWait old = wait_begin(c, WAIT_HALT, nextPc, 0);
    c->lastPc = nextPc | 0x80000000u;
    c->halted = TRUE;
    while (!io_irq_wake(c->id)) {
        c->budget = 0;
        rt_yield(c);
    }
    c->halted = FALSE;
    wait_end(c, old);
    return rt_check_irq(c, nextPc);
}

/* ------------------------------------------------------------------ CP15 */

static u32 g_cp15_control = 0x00052078, g_dtcm_reg = 0x027E000A, g_itcm_reg = 0x00000020;

u32 rt_mcr(Cpu *c, int cp, int op1, int crn, int crm, int op2, u32 val, u32 nextPc)
{
    (void)op1;
    if (cp != 15 || c->id != HW_ARM9) return 0;
    if (crn == 7 && ((crm == 0 && op2 == 4) || (crm == 8 && op2 == 2))) return rt_halt(c, nextPc);
    if (crn == 1 && crm == 0) g_cp15_control = val;
    if (crn == 9 && crm == 1 && op2 == 0) {
        g_dtcm_reg = val;
        rt_dtcm_base = val & 0xFFFFF000u;
        RT_DTCM_MOVED();
    }
    if (crn == 9 && crm == 1 && op2 == 1) g_itcm_reg = val;
    return 0;
}

u32 rt_mrc(Cpu *c, int cp, int op1, int crn, int crm, int op2)
{
    (void)c; (void)op1;
    if (cp != 15) return 0;
    if (crn == 0) return op2 == 1 ? 0x0F0D2112 : 0x41059461;
    if (crn == 1) return g_cp15_control;
    if (crn == 9 && crm == 1) return op2 ? g_itcm_reg : g_dtcm_reg;
    return 0;
}

/* ------------------------------------------------------------------ BIOS */

static u16 crc16(u16 crc, Cpu *c, u32 p, u32 len)
{
    static const u16 tab[] = {0xC0C1, 0xC181, 0xC301, 0xC601, 0xCC01, 0xD801, 0xF001, 0xA001};
    u32 i;
    int b;
    for (i = 0; i < len; i++) {
        crc ^= (u16)rt_rd8(c, p + i);
        for (b = 0; b < 8; b++) {
            BOOL carry = crc & 1;
            crc >>= 1;
            if (carry) crc ^= (u16)(tab[b] << (7 - b));
        }
    }
    return crc;
}

/* Standard CRC-16 (poly 0xA001) as the BIOS computes it. */
static u16 bios_crc16(Cpu *c, u16 crc, u32 p, u32 len)
{
    u32 i;
    int b;
    (void)crc16;
    for (i = 0; i < len; i++) {
        crc ^= (u16)rt_rd8(c, p + i);
        for (b = 0; b < 8; b++) crc = (crc & 1) ? (crc >> 1) ^ 0xA001 : crc >> 1;
    }
    return crc;
}

/* Calls a guest function with up to three arguments; returns r0. */
static u32 guest_call(Cpu *c, u32 fn, u32 a0, u32 a1, u32 a2)
{
    u32 saved[16], np;
    memcpy(saved, c->r, sizeof saved);
    c->r[0] = a0;
    c->r[1] = a1;
    c->r[2] = a2;
    c->r[14] = BIOS_IRQ_RET;
    c->cur->depth++;
    np = rt_call(c, fn);
    c->cur->depth--;
    if (np != BIOS_IRQ_RET) rt_fatal("BIOS callback %08X returned to %08X", fn, np);
    a0 = c->r[0];
    saved[0] = c->r[0];
    memcpy(c->r + 4, saved + 4, sizeof(u32) * 11); /* keep r4-r14 */
    return a0;
}

typedef struct Src {
    Cpu *c;
    u32 p;
    u32 cb; /* 0 = direct memory */
} Src;

static u32 src_u8(Src *s)
{
    u32 v = s->cb ? guest_call(s->c, rt_rd32(s->c, s->cb + 8), s->p, 0, 0) & 0xFF : rt_rd8(s->c, s->p);
    s->p++;
    return v;
}

static u32 src_u32(Src *s)
{
    u32 v;
    if (s->cb) {
        v = guest_call(s->c, rt_rd32(s->c, s->cb + 16), s->p, 0, 0);
        s->p += 4;
        return v;
    }
    v = rt_rd8(s->c, s->p) | (rt_rd8(s->c, s->p + 1) << 8) | (rt_rd8(s->c, s->p + 2) << 16) | (rt_rd8(s->c, s->p + 3) << 24);
    s->p += 4;
    return v;
}

static u32 src_open(Src *s, u32 dst, u32 param)
{
    if (s->cb) {
        u32 open = rt_rd32(s->c, s->cb + 0);
        u32 hdr = guest_call(s->c, open, s->p, dst, param);
        s->p += 4;
        return hdr;
    }
    return src_u32(s);
}

static void src_close(Src *s)
{
    if (s->cb) {
        u32 close = rt_rd32(s->c, s->cb + 4);
        if (close) guest_call(s->c, close, s->p, 0, 0);
    }
}

/* Destination writer: 8-bit or 16-bit (VRAM-safe) units. */
typedef struct Dst {
    Cpu *c;
    u32 p;
    BOOL w16;
    u32 pend;
    int have;
} Dst;

static void dst_put(Dst *d, u32 b)
{
    if (!d->w16) { rt_wr8(d->c, d->p++, b); return; }
    if (!d->have) { d->pend = b; d->have = 1; return; }
    rt_wr16(d->c, d->p, d->pend | (b << 8));
    d->p += 2;
    d->have = 0;
}

static u32 dst_get(Dst *d, u32 back)
{
    u32 a = d->p + (d->have ? 1 : 0) - back;
    if (d->w16 && d->have && back == 1) return d->pend;
    return rt_rd8(d->c, a);
}

static void bios_lz77(Cpu *c, u32 src, u32 dst, u32 param, u32 cb, BOOL w16)
{
    Src s = {c, src, cb};
    Dst d = {c, dst, w16, 0, 0};
    u32 hdr = src_open(&s, dst, param), size = hdr >> 8, done = 0;
    while (done < size) {
        u32 flags = src_u8(&s);
        int i;
        for (i = 0; i < 8 && done < size; i++, flags <<= 1) {
            if (flags & 0x80) {
                u32 b1 = src_u8(&s), b2 = src_u8(&s);
                u32 len = (b1 >> 4) + 3, disp = (((b1 & 0xF) << 8) | b2) + 1;
                while (len-- && done < size) {
                    dst_put(&d, dst_get(&d, disp));
                    done++;
                }
            } else {
                dst_put(&d, src_u8(&s));
                done++;
            }
        }
    }
    src_close(&s);
}

static void bios_rl(Cpu *c, u32 src, u32 dst, u32 param, u32 cb, BOOL w16)
{
    Src s = {c, src, cb};
    Dst d = {c, dst, w16, 0, 0};
    u32 hdr = src_open(&s, dst, param), size = hdr >> 8, done = 0;
    while (done < size) {
        u32 f = src_u8(&s), n;
        if (f & 0x80) {
            u32 b = src_u8(&s);
            n = (f & 0x7F) + 3;
            while (n-- && done < size) { dst_put(&d, b); done++; }
        } else {
            n = (f & 0x7F) + 1;
            while (n-- && done < size) { dst_put(&d, src_u8(&s)); done++; }
        }
    }
    src_close(&s);
}

static void bios_huff(Cpu *c, u32 src, u32 dst, u32 param, u32 cb)
{
    Src s = {c, src, cb};
    u32 hdr = src_open(&s, dst, param), size = hdr >> 8, bits = hdr & 0xF, out = 0, outBits = 0, done = 0;
    u32 treeSize = (src_u8(&s) + 1) * 2, treeStart = s.p - 1, i;
    u8 tree[512];
    for (i = 1; i < treeSize && i < 512; i++) tree[i] = (u8)src_u8(&s);
    tree[0] = (u8)rt_rd8(c, treeStart);
    if (cb) tree[0] = (u8)((treeSize / 2) - 1);
    while (done < size) {
        u32 word = src_u32(&s);
        int b;
        u32 node = 0; /* offset of current node in tree[] relative to root at index 1 */
        u32 pos = 1;
        (void)node;
        for (b = 31; b >= 0 && done < size; b--) {
            u32 nodeVal = tree[pos];
            u32 bit = (word >> b) & 1;
            u32 next = (pos & ~1u) + ((nodeVal & 0x3F) + 1) * 2 + bit;
            BOOL leaf = bit ? (nodeVal & 0x40) : (nodeVal & 0x80);
            if (leaf) {
                out |= (u32)tree[next] << outBits;
                outBits += bits;
                pos = 1;
                if (outBits == 32) {
                    rt_wr32(c, dst, out);
                    dst += 4;
                    done += 4;
                    out = 0;
                    outBits = 0;
                }
            } else {
                pos = next;
            }
        }
    }
    src_close(&s);
}

static void bios_bitunpack(Cpu *c, u32 src, u32 dst, u32 info)
{
    u32 len = rt_rd16(c, info), sw = rt_rd8(c, info + 2), dw = rt_rd8(c, info + 3), ofs = rt_rd32(c, info + 4);
    u32 add0 = ofs >> 31, base = ofs & 0x7FFFFFFF, out = 0, outBits = 0, i;
    for (i = 0; i < len; i++) {
        u32 b = rt_rd8(c, src + i), k;
        for (k = 0; k < 8; k += sw) {
            u32 v = (b >> k) & ((1u << sw) - 1);
            if (v || add0) v += base;
            out |= v << outBits;
            outBits += dw;
            if (outBits >= 32) {
                rt_wr32(c, dst, out);
                dst += 4;
                out = 0;
                outBits = 0;
            }
        }
    }
}

static u16 pitch_table(u32 i) { return (u16)floor(65536.0 * (pow(2.0, (i % 768) / 768.0) - 1.0) + 0.5); }

static u8 volume_table(u32 i)
{
    int db = (int)i - 723;
    double lin = pow(10.0, db / 200.0), v;
    if (db >= -60) v = 127.0 * lin;
    else if (db >= -120) v = 127.0 * lin * 2.0;
    else if (db >= -240) v = 127.0 * lin * 4.0;
    else v = 127.0 * lin * 16.0;
    if (v > 127) v = 127;
    return (u8)floor(v + 0.5);
}

/* The wait loop of IntrWait; `halted`: start inside the halt (a fiber rebuilt from a snapshot). */
static u32 intr_wait_loop(Cpu *c, u32 flags, u32 nextPc, BOOL halted)
{
    RtWait old = wait_begin(c, WAIT_INTR, nextPc, flags);
    u32 np = halted ? rt_halt(c, nextPc) : 0;
    while (!np) {
        u32 fa = c->id == HW_ARM9 ? rt_dtcm_base + 0x3FF8 : 0x0380FFF8;
        u32 f = rt_rd32(c, fa);
        if (f & flags) {
            rt_wr32(c, fa, f & ~flags);
            break;
        }
        np = rt_halt(c, nextPc);
    }
    wait_end(c, old);
    return np;
}

static u32 intr_wait(Cpu *c, BOOL discard, u32 flags, u32 nextPc)
{
    u32 fa = c->id == HW_ARM9 ? rt_dtcm_base + 0x3FF8 : 0x0380FFF8;
    io_set_ime(c->id, 1);
    if (discard) rt_wr32(c, fa, rt_rd32(c, fa) & ~flags);
    return intr_wait_loop(c, flags, nextPc, FALSE);
}

static void wait_by_loop(Cpu *c, u32 nextPc)
{
    RtWait old = wait_begin(c, WAIT_LOOP, nextPc, 0);
    while (c->budget <= 0) rt_yield(c);
    wait_end(c, old);
}

u32 rt_swi(Cpu *c, u32 n, u32 nextPc)
{
    u32 *r = c->r;
    switch (n) {
    case 0x03: /* WaitByLoop: 4 cycles per iteration; let the time pass for the other CPU */
        c->budget -= (s32)(r[0] * 4);
        wait_by_loop(c, nextPc);
        return 0;
    case 0x04: return intr_wait(c, r[0] != 0, r[1], nextPc);
    case 0x05: return intr_wait(c, TRUE, 1, nextPc);
    case 0x06: return rt_halt(c, nextPc);
    case 0x07: return rt_halt(c, nextPc);
    case 0x08: io_write16(c->id, 0x04000504, r[0] ? 0x200 : 0); return 0;
    case 0x09: {
        s32 num = (s32)r[0], den = (s32)r[1];
        if (den == 0) { r[0] = num < 0 ? (u32)-1 : 1; r[1] = (u32)num; r[3] = 1; return 0; }
        if (num == (s32)0x80000000 && den == -1) { r[0] = 0x80000000u; r[1] = 0; r[3] = 0x80000000u; return 0; }
        r[0] = (u32)(num / den);
        r[1] = (u32)(num % den);
        r[3] = (u32)abs(num / den);
        return 0;
    }
    case 0x0B: { /* CpuSet */
        u32 src = r[0], dst = r[1], cnt = r[2] & 0x1FFFFF, i;
        BOOL fill = (r[2] >> 24) & 1, w32 = (r[2] >> 26) & 1;
        if (w32) {
            u32 v = rt_rd32(c, src);
            for (i = 0; i < cnt; i++) rt_wr32(c, dst + i * 4, fill ? v : rt_rd32(c, src + i * 4));
        } else {
            u32 v = rt_rd16(c, src);
            for (i = 0; i < cnt; i++) rt_wr16(c, dst + i * 2, fill ? v : rt_rd16(c, src + i * 2));
        }
        return 0;
    }
    case 0x0C: { /* CpuFastSet */
        u32 src = r[0], dst = r[1], cnt = (r[2] & 0x1FFFFF), i;
        BOOL fill = (r[2] >> 24) & 1;
        u32 v = rt_rd32(c, src);
        cnt = (cnt + 7) & ~7u;
        for (i = 0; i < cnt; i++) rt_wr32(c, dst + i * 4, fill ? v : rt_rd32(c, src + i * 4));
        return 0;
    }
    case 0x0D: r[0] = (u32)sqrt((double)r[0]); return 0;
    case 0x0E: r[0] = bios_crc16(c, (u16)r[0], r[1], r[2]); return 0;
    case 0x0F: r[0] = 0; return 0;
    case 0x10: bios_bitunpack(c, r[0], r[1], r[2]); return 0;
    case 0x11: bios_lz77(c, r[0], r[1], 0, 0, FALSE); return 0;
    case 0x12: bios_lz77(c, r[0], r[1], r[2], r[3], TRUE); return 0;
    case 0x13: bios_huff(c, r[0], r[1], r[2], r[3]); return 0;
    case 0x14: bios_rl(c, r[0], r[1], 0, 0, FALSE); return 0;
    case 0x15: bios_rl(c, r[0], r[1], r[2], r[3], TRUE); return 0;
    case 0x16: case 0x17: case 0x18: { /* Diff8bitUnFilterWrite8bit / 16bit, Diff16bitUnFilter */
        u32 src = r[0], dst = r[1], hdr = rt_rd32(c, src), size = hdr >> 8, i;
        if (n == 0x18) {
            u32 acc = 0;
            for (i = 0; i < size; i += 2) { acc = (acc + rt_rd16(c, src + 4 + i)) & 0xFFFF; rt_wr16(c, dst + i, acc); }
        } else {
            u32 acc = 0;
            for (i = 0; i < size; i++) {
                acc = (acc + rt_rd8(c, src + 4 + i)) & 0xFF;
                if (n == 0x16) rt_wr8(c, dst + i, acc);
                else if (i & 1) rt_wr16(c, dst + i - 1, (rt_rd8(c, dst + i - 1)) | (acc << 8));
                else rt_wr8(c, dst + i, acc);
            }
        }
        return 0;
    }
    case 0x1A:
        if (c->id == HW_ARM7) { r[0] = (u32)(s32)(s16)floor(sin((r[0] & 0x3F) * 3.14159265358979 / 128.0) * 32768.0 + 0.5); return 0; }
        return 0;
    case 0x1B:
        if (c->id == HW_ARM7) { r[0] = pitch_table(r[0]); return 0; }
        return 0;
    case 0x1C:
        if (c->id == HW_ARM7) { r[0] = volume_table(r[0] > 723 ? 723 : r[0]); return 0; }
        return 0;
    case 0x1F:
        if (c->id == HW_ARM7 && (r[2] & 0xC0) == 0x80) return rt_halt(c, nextPc);
        return 0;
    default:
        rt_fatal("%s: unsupported BIOS call %02X at %08X", c->id ? "ARM7" : "ARM9", n, nextPc);
        return 0;
    }
}

u32 rt_unwind(Cpu *c, u32 np, u32 func)
{
    static int log = -1;
    ResumeState *rs = &g_resume[c->id];
    if (rs->func == func && rs->target == np && func) {
        /* the function resume_at() entered has no label at that address */
        rs->miss = TRUE;
        rs->func = 0;
    }
    if (log < 0) log = getenv("RH_UNWINDLOG") != NULL;
    if (log)
        fprintf(stderr, "unwind %s from %08X (%s) to %08X lr=%08X sp=%08X\n", c->id ? "arm7" : "arm9", func,
                rt_func_name(c, func), np, c->r[14], c->r[13]);
    return np;
}

/* RH_COVERAGE=FILE (trace builds): every translated function entered, both CPUs, written
 * as "9 ADDR" / "7 ADDR" lines at exit. tools/recomp/recomp.py --only FILE reads it back. */
#ifndef RT_SMALL
#define COVER_SLOTS (1 << 14)
#else
#define COVER_SLOTS 1 /* Dreamcast: RAM; RH_COVERAGE is ignored */
#endif
static u32 g_cover[2][COVER_SLOTS]; /* open addressing; address | 1 marks a used slot */
static const char *g_coverPath;

static void cover_write(void)
{
    FILE *f = fopen(g_coverPath, "w");
    int cpu, i;
    if (!f) return;
    for (cpu = 0; cpu < 2; cpu++)
        for (i = 0; i < COVER_SLOTS; i++)
            if (g_cover[cpu][i]) fprintf(f, "%d %08X\n", cpu ? 7 : 9, g_cover[cpu][i] & ~1u);
    fclose(f);
}

static void cover_add(int cpu, u32 func)
{
    u32 h = (func * 2654435761u) >> 18, key = func | 1u;
    while (g_cover[cpu][h] && g_cover[cpu][h] != key) h = (h + 1) & (COVER_SLOTS - 1);
    g_cover[cpu][h] = key;
}

/* Debug: RH_TRACEFN=lo-hi[@frame] logs entries to ARM9 functions in [lo, hi) from that
 * frame on, with how many times each was called. */
int rt_trace_on;
static u32 g_traceLo, g_traceHi;
static long g_traceFrom;

void rt_trace_init(void)
{
    const char *e = getenv("RH_TRACEFN");
    const char *at;
#ifndef RT_SMALL
    g_coverPath = getenv("RH_COVERAGE");
#endif
    if (g_coverPath) {
        atexit(cover_write);
        rt_trace_on = 1;
        g_traceLo = g_traceHi = 0;
        g_traceFrom = 0x7FFFFFFF; /* coverage alone logs nothing */
    }
    if (!e) return;
    g_traceLo = (u32)strtoul(e, NULL, 16);
    at = strchr(e, '-');
    g_traceHi = at ? (u32)strtoul(at + 1, NULL, 16) : g_traceLo + 1;
    at = strchr(e, '@');
    g_traceFrom = at ? atol(at + 1) : 0;
    rt_trace_on = 1;
}

void rt_trace(Cpu *c, u32 func)
{
    extern long g_gpu3dVblanks;
    if (g_coverPath) cover_add(c->id == HW_ARM9 ? 0 : 1, func);
    if (c->id != HW_ARM9 || g_gpu3dVblanks < g_traceFrom) return;
    {
        /* Debug: RH_RAMWATCH=lo-hi reports the function entered right after main RAM in
         * that range changed. */
        static int init;
        static u32 lo, hi, sum, prevFunc;
        if (!init) {
            const char *e = getenv("RH_RAMWATCH");
            init = 1;
            if (e && strchr(e, '-')) {
                lo = (u32)strtoul(e, NULL, 16) & 0x3FFFFF;
                hi = (u32)strtoul(strchr(e, '-') + 1, NULL, 16) & 0x3FFFFF;
            }
        }
        if (hi > lo) {
            u32 s = 0, nz = 0, i;
            for (i = lo; i < hi; i += 4) {
                u32 w;
                memcpy(&w, hw_main_ram + i, 4);
                s = s * 31u + w;
                nz += w != 0;
            }
            if (s != sum) {
                fprintf(stderr, "ramwatch %ld changed before %08X %s (prev %08X %s) lr=%08X nonzero=%u\n",
                        g_gpu3dVblanks, func, rt_func_name(c, func), prevFunc, rt_func_name(c, prevFunc),
                        c->r[14], nz);
                sum = s;
            }
            prevFunc = func;
        }
    }
    if (func == 0x0210A080) { /* the game's path hash, called for every file it opens: show the path */
        char path[128];
        int i;
        for (i = 0; i < 127; i++) {
            path[i] = (char)rt_rd8(c, c->r[0] + (u32)i);
            if (!path[i]) break;
        }
        path[127] = 0;
        fprintf(stderr, "path %ld %s (lr %08X)\n", g_gpu3dVblanks, path, c->r[14]);
    }
    if (func < g_traceLo || func >= g_traceHi) return;
    fprintf(stderr, "call %ld %08X %s lr=%08X r0=%08X r1=%08X\n", g_gpu3dVblanks, func, rt_func_name(c, func), c->r[14],
            c->r[0], c->r[1]);
}

/* ------------------------------------------------------------------ save states */

/* The translated function whose code holds `addr`: the last entry at or below it. */
static const RtFunc *func_containing(Cpu *c, u32 addr)
{
    const RtFunc *t = c->id == HW_ARM9 ? r9_funcs : r7_funcs;
    int lo = 0, hi = (c->id == HW_ARM9 ? r9_func_count : r7_func_count) - 1, best = -1;
    while (lo <= hi) {
        int mid = (lo + hi) >> 1;
        if (t[mid].addr <= addr) { best = mid; lo = mid + 1; } else hi = mid - 1;
    }
    return best >= 0 ? &t[best] : NULL;
}

/* Continues guest code at `np` on a fiber with no host frames below. Function entries are
 * called, other addresses entered at their label (return addresses and service points all have
 * one). Without a label the interpreter runs it until it returns. Returns where it went next. */
static u32 resume_at(Cpu *c, u32 np)
{
    ResumeState *rs = &g_resume[c->id];
    const RtFunc *f;
    u32 r;
    if (np == 0 || np >= 0xFFFF0000u)
        rt_fatal("%s: a thread rebuilt from a save state returned to %08X", c->id ? "ARM7" : "ARM9", np);
    if (rt_is_entry(c, np) || force_interp(c)) return rt_call_any(c, np);
    f = func_containing(c, np);
    if (!f) return rt_interpret(c, np);
    if (!f->fn) return rt_interpret_mode(c, np, f->thumb); /* left out of a partial translation */
    rs->armed = TRUE;
    rs->miss = FALSE;
    rs->target = np;
    rs->func = f->addr;
    rs->lr = c->r[14];
    rs->budget = c->budget;
    c->r[14] = RESUME_RET;
    c->budget = RESUME_BUDGET;
    r = f->fn(c) & ~1u;
    if (rs->miss) {
        rs->miss = FALSE;
        return rt_interpret_mode(c, np, f->thumb);
    }
    return r;
}

/* First guest address of a fiber rebuilt from a snapshot. It first runs the runtime loop it
 * was saved in (a wait), as if it had never stopped. */
static u32 fiber_resume_start(RtFiber *f)
{
    Cpu *c = f->cpu;
    RtWait w = f->wait;
    u32 np = 0;
    f->wait.kind = WAIT_NONE;
    if (f->start == START_PARKED) {
        /* as context_switch() returns to its caller when the fiber is switched back to */
        u32 x = f->resumeNp;
        if (!(f->parkPc && x == f->parkPc)) return adjust_target(c, x);
        if (w.kind == WAIT_INTR) np = intr_wait_loop(c, w.flags, w.pc, FALSE);
        return np ? np : f->parkPc;
    }
    switch (w.kind) {
    case WAIT_SERVICE: np = rt_service(c, w.pc); break;
    case WAIT_HALT: np = rt_halt(c, w.pc); break;
    case WAIT_INTR: np = intr_wait_loop(c, w.flags, w.pc, TRUE); break;
    case WAIT_LOOP: wait_by_loop(c, w.pc); break;
    default: rt_fatal("%s: snapshot fiber has no wait", c->id ? "ARM7" : "ARM9");
    }
    return np ? np : w.pc;
}

/* A snapshot can be taken between frames when every fiber's host stack holds nothing but
 * the guest state: each fiber is parked in a context switch or waiting in one of the
 * runtime's loops, with no interrupt handler, BIOS callback or interpreted code in progress. */
BOOL rt_state_ready(const char **why)
{
    RtFiber *f;
    int k;
    for (k = 0; k < 2; k++) {
        Cpu *c = k ? &rt_cpu7 : &rt_cpu9;
        if (!c->cur) { *why = "CPU has no thread"; return FALSE; }
        if (g_resume[k].armed) { *why = "a resume is in progress"; return FALSE; }
    }
    for (f = g_fibers; f; f = f->next) {
        if (!f->handle || !f->started || f->dead) continue;
        if (f->depth) {
            *why = "a thread is inside an interrupt handler, BIOS callback or interpreted code";
            return FALSE;
        }
        if (!f->parked && f->wait.kind == WAIT_NONE) {
            *why = "a running thread is not at a wait";
            return FALSE;
        }
    }
    return TRUE;
}

static void cpu_regs_state(HwState *s, Cpu *c)
{
    HW_STATE_VAL(s, c->r);
    HW_STATE_VAL(s, c->n);
    HW_STATE_VAL(s, c->z);
    HW_STATE_VAL(s, c->cf);
    HW_STATE_VAL(s, c->v);
    HW_STATE_VAL(s, c->q);
    HW_STATE_VAL(s, c->budget);
    HW_STATE_VAL(s, c->cpsr);
    HW_STATE_VAL(s, c->spsr);
    HW_STATE_VAL(s, c->bank13);
    HW_STATE_VAL(s, c->bank14);
    HW_STATE_VAL(s, c->bankspsr);
    HW_STATE_VAL(s, c->fiq8);
    HW_STATE_VAL(s, c->usr8);
    HW_STATE_VAL(s, c->halted);
    HW_STATE_VAL(s, c->userSpCapture);
    HW_STATE_VAL(s, c->userSpCaptured);
    HW_STATE_VAL(s, c->instrs);
    HW_STATE_VAL(s, c->lastPc);
}

/* One fiber as stored: fixed-width fields only. */
typedef struct FiberRec {
    u32 cpu, cur, parked, dead, start;
    u32 startPc, parkSp, parkPc;
    RtWait wait;
} FiberRec;

/* CPU registers, CP15, and every guest thread's fiber as the place its guest code continues.
 * Host stacks are never saved: they hold host return addresses and pointers. A fiber is
 * rebuilt empty and starts by finishing the wait it was saved in (docs/pc_runtime.md). */
void cpu_state(HwState *s)
{
    RtFiber *f, **tail;
    u32 n = 0, i;
    FiberRec *recs;
    hw_state_section(s, "cpu");
    cpu_regs_state(s, &rt_cpu9);
    cpu_regs_state(s, &rt_cpu7);
    HW_STATE_VAL(s, g_cp15_control);
    HW_STATE_VAL(s, g_dtcm_reg);
    HW_STATE_VAL(s, g_itcm_reg);

    hw_state_section(s, "fibers");
    for (f = g_fibers; f; f = f->next) n++;
    HW_STATE_VAL(s, n);
    if (s->error) return;
    if (n > 100000) { hw_state_fail(s, "bad thread count in snapshot"); return; }
    recs = (FiberRec *)calloc(n ? n : 1, sizeof(FiberRec));
    if (!recs) { hw_state_fail(s, "out of memory"); return; }
    if (!s->loading) {
        for (f = g_fibers, i = 0; f; f = f->next, i++) {
            FiberRec *r = &recs[i];
            r->cpu = (u32)f->cpu->id;
            r->cur = f->cpu->cur == f;
            r->parked = f->parked;
            r->dead = f->dead;
            r->startPc = f->startPc;
            r->parkSp = f->parkSp;
            r->parkPc = f->parkPc;
            r->wait = f->wait;
            if (!f->handle) r->start = (u32)f->start; /* rebuilt, not run yet: as it was */
            else if (!f->started) r->start = START_FRESH;
            else r->start = f->parked ? START_PARKED : START_WAIT;
        }
    }
    hw_state_bytes(s, recs, sizeof(FiberRec) * n);
    if (s->loading && !s->error) {
        RtFiber *old = g_fibers;
        rt_cpu9.cur = rt_cpu7.cur = NULL;
        while (old) { /* called on the scheduler's own fiber, so none of these is running */
            RtFiber *next = old->next;
            if (old->handle) fiber_delete(old->handle);
            free(old);
            old = next;
        }
        g_fibers = NULL;
        tail = &g_fibers;
        for (i = 0; i < n; i++) {
            FiberRec *r = &recs[i];
            Cpu *c = r->cpu ? &rt_cpu7 : &rt_cpu9;
            f = (RtFiber *)calloc(1, sizeof(RtFiber));
            if (!f) rt_fatal("out of memory");
            f->cpu = c;
            f->startPc = r->startPc;
            f->parked = r->parked != 0;
            f->dead = r->dead != 0;
            f->parkSp = r->parkSp;
            f->parkPc = r->parkPc;
            f->wait = r->wait;
            f->start = (int)r->start;
            *tail = f;
            tail = &f->next;
            if (r->cur) c->cur = f;
        }
        memset(g_resume, 0, sizeof g_resume);
        if (!rt_cpu9.cur || !rt_cpu7.cur) rt_fatal("snapshot has no running thread for a CPU");
    }
    free(recs);
}
