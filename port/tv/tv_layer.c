/* The tv layer's tables of hooks and patches, calls into the game's code, and the port block.
 * See tv_layer.h. */
#include <stdio.h>
#include <stdlib.h>
#include "tv_layer.h"
#include "tv_parts.h"

/* ---- the tables ---- */

typedef struct TvEntry {
    u32 addr;
    TvFn fn;
    int always;
    u32 calls; /* counted for RH_TVLOG */
} TvEntry;

static TvEntry *g_hooks, *g_patches;
static int g_hookCount, g_patchCount;
static u32 g_bypass; /* set by tv_call_orig: the hook at this address lets the next call through */
static int g_log = -1;

static int entry_cmp(const void *a, const void *b)
{
    u32 x = ((const TvEntry *)a)->addr, y = ((const TvEntry *)b)->addr;
    return x < y ? -1 : x > y;
}

static void add_table(TvEntry **dst, int *count, const TvHook *t)
{
    for (; t->fn; t++) {
        *dst = (TvEntry *)realloc(*dst, sizeof(TvEntry) * (size_t)(*count + 1));
        (*dst)[*count].addr = t->addr;
        (*dst)[*count].fn = t->fn;
        (*dst)[*count].always = t->always;
        (*dst)[*count].calls = 0;
        (*count)++;
    }
}

static void tv_log_exit(void)
{
    int i;
    for (i = 0; i < g_hookCount; i++) fprintf(stderr, "tvlog: hook %08X %u\n", g_hooks[i].addr, g_hooks[i].calls);
    for (i = 0; i < g_patchCount; i++) fprintf(stderr, "tvlog: patch %08X %u\n", g_patches[i].addr, g_patches[i].calls);
}

static void tables_init(void)
{
    const TvHook *const *t;
    int i;
    if (g_log >= 0) return;
    for (t = tv_hook_tables; *t; t++) add_table(&g_hooks, &g_hookCount, *t);
    for (t = tv_patch_tables; *t; t++) add_table(&g_patches, &g_patchCount, *t);
    qsort(g_hooks, (size_t)g_hookCount, sizeof(TvEntry), entry_cmp);
    qsort(g_patches, (size_t)g_patchCount, sizeof(TvEntry), entry_cmp);
    for (i = 1; i < g_hookCount; i++)
        if (g_hooks[i].addr == g_hooks[i - 1].addr) rt_fatal("tv layer: two hooks at %08X", g_hooks[i].addr);
    for (i = 1; i < g_patchCount; i++)
        if (g_patches[i].addr == g_patches[i - 1].addr) rt_fatal("tv layer: two patches at %08X", g_patches[i].addr);
    g_log = getenv("RH_TVLOG") != NULL;
    if (g_log) atexit(tv_log_exit);
}

static TvEntry *find(TvEntry *t, int n, u32 addr)
{
    int lo = 0, hi = n - 1;
    while (lo <= hi) {
        int mid = (lo + hi) >> 1;
        if (t[mid].addr == addr) return &t[mid];
        if (t[mid].addr < addr) lo = mid + 1;
        else hi = mid - 1;
    }
    return NULL;
}

u32 rt_tv_hook(Cpu *c, u32 addr)
{
    TvEntry *e;
    if (g_bypass == addr) {
        g_bypass = 0;
        return 0;
    }
    if (g_log < 0) tables_init();
    e = find(g_hooks, g_hookCount, addr);
    if (!e) rt_fatal("tv layer: no hook for %08X (game_data/hooks.txt and port/tv do not agree)", addr);
    if (!rt_tv_on && !e->always) return 0;
    e->calls++;
    return e->fn(c);
}

u32 rt_tv_patch(Cpu *c, u32 addr)
{
    TvEntry *e;
    if (g_log < 0) tables_init();
    e = find(g_patches, g_patchCount, addr);
    if (!e) rt_fatal("tv layer: no patch for %08X (game_data/hooks.txt and port/tv do not agree)", addr);
    if (!rt_tv_on && !e->always) return 0;
    e->calls++;
    return e->fn(c);
}

void tv_layer_reset(void)
{
    const TvResetFn *r;
    g_bypass = 0;
    for (r = tv_resets; *r; r++) (*r)();
}

/* ---- calls into the game's code ---- */

#define TV_RET_MAGIC 0xFFFFFF20u

static u64 call(Cpu *c, u32 fn, int n, const u32 *args)
{
    u32 save[16], n_ = c->n, z = c->z, cf = c->cf, v = c->v, q = c->q;
    u32 got, sp;
    int i, extra = n > 4 ? n - 4 : 0;
    u64 result;
    memcpy(save, c->r, sizeof save);
    for (i = 0; i < n && i < 4; i++) c->r[i] = args[i];
    sp = c->r[13];
    if (extra) {
        sp -= 4 * (u32)((extra + 1) & ~1); /* 8-byte aligned */
        for (i = 0; i < extra; i++) GW32(sp + 4 * (u32)i, args[4 + i]);
        c->r[13] = sp;
    }
    c->r[14] = TV_RET_MAGIC;
    rt_host_frame(c, 1);
    got = rt_call(c, fn);
    rt_host_frame(c, -1);
    if (got != TV_RET_MAGIC) rt_fatal("tv layer: the call to %08X returned to %08X", fn, got);
    result = (u64)c->r[0] | (u64)c->r[1] << 32;
    memcpy(c->r, save, sizeof save);
    c->n = n_, c->z = z, c->cf = cf, c->v = v, c->q = q;
    return result;
}

u32 tv_callv(Cpu *c, u32 fn, int n, const u32 *args) { return (u32)call(c, fn, n, args); }
u64 tv_callv64(Cpu *c, u32 fn, int n, const u32 *args) { return call(c, fn, n, args); }

u32 tv_call_origv(Cpu *c, u32 fn, int n, const u32 *args)
{
    g_bypass = fn;
    return (u32)call(c, fn, n, args);
}

/* ---- the port block (tv_port.h, kept by port/rt/tv.c) ---- */

static u32 port16(u32 off) { return (u32)rt_tv_port[off] | (u32)rt_tv_port[off + 1] << 8; }

u32 Tv_PortRead(u32 off) { return port16(off) | port16(off + 2) << 16; }
s32 Tv_Width(void) { return (s32)port16(TV_PORT_WIDTH); }
s32 Tv_Height(void) { return (s32)port16(TV_PORT_HEIGHT); }
u32 Tv_Options(void) { return port16(TV_PORT_OPTIONS); }
void Tv_Port(u32 off, u32 val) { rt_tv_port_write(off, val, 0xFFFFFFFFu); }
void Tv_SetScreen(u32 screen) { Tv_Port(TV_PORT_SCREEN, screen); }

void Tv_SetViewport(s32 x1, s32 y1, s32 x2, s32 y2)
{
    Tv_Port(TV_PORT_VIEWPORT_X, (u32)(x1 & 0xFFFF) | (u32)x2 << 16);
    Tv_Port(TV_PORT_VIEWPORT_Y, (u32)(y1 & 0xFFFF) | (u32)y2 << 16);
}

/* ---- moving the 2D with the geometry engine's matrix ---- */

#define REG_MTX_PUSH 0x04000444u
#define REG_MTX_POP 0x04000448u
#define REG_MTX_SCALE 0x0400046Cu
#define REG_MTX_TRANS 0x04000470u

void Tv_Push(s32 dx, s32 dy)
{
    GW32(REG_MTX_PUSH, 0);
    GW32(REG_MTX_TRANS, (u32)(dx << 12));
    GW32(REG_MTX_TRANS, (u32)(dy << 12));
    GW32(REG_MTX_TRANS, 0);
}

void Tv_Pop(void) { GW32(REG_MTX_POP, 1); }

void Tv_PushFullScreen(void)
{
    GW32(REG_MTX_PUSH, 0);
    GW32(REG_MTX_TRANS, (u32)(-TV_VIEW_MARGIN_X << 12));
    GW32(REG_MTX_TRANS, (u32)(-TV_MARGIN_Y << 12));
    GW32(REG_MTX_TRANS, 0);
    GW32(REG_MTX_SCALE, (u32)((TV_VIEW_WIDTH << 12) / 256));
    GW32(REG_MTX_SCALE, (u32)((Tv_Height() << 12) / 192));
    GW32(REG_MTX_SCALE, 0x1000);
}
