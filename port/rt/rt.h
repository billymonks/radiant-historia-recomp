#ifndef PORT_RT_H
#define PORT_RT_H

/*
 * Runtime for translated ARM code (tools/recomp). See docs/pc_runtime.md.
 *
 * Every translated function is `u32 fn(Cpu *c)`. It returns the address it finally branched to.
 * Registers and flags are in Cpu, memory goes through m9_* / m7_*.
 */

#include <types.h>
#include <string.h>

/* A game module (rt_module.h) reaches the runtime through pointers. */
#ifdef RT_GAME_MODULE
#include "rt_imports.h"
#endif

#include "../hw/hw.h"

#ifdef _MSC_VER
#pragma warning(disable : 4101 4102 4189 4244 4146)
#define RT_INLINE static __forceinline
#define RT_NOINLINE __declspec(noinline)
#else
#define RT_INLINE static inline __attribute__((always_inline))
#define RT_NOINLINE __attribute__((noinline))
#endif

/* CPU modes */
#define MODE_USR 0x10
#define MODE_FIQ 0x11
#define MODE_IRQ 0x12
#define MODE_SVC 0x13
#define MODE_ABT 0x17
#define MODE_UND 0x1B
#define MODE_SYS 0x1F

struct RtFiber;

typedef struct Cpu {
    u32 r[16];
    u32 n, z, cf, v, q; /* the flags N, Z, C, V and Q, each 0 or 1 */
    s32 budget;         /* instructions left in this time slice */
    u32 cpsr;           /* mode, T, F, I (flag bits kept in n/z/cf/v/q) */
    u32 spsr;
    /* banked registers: index 0 usr/sys, 1 fiq, 2 irq, 3 svc, 4 abt, 5 und */
    u32 bank13[6], bank14[6], bankspsr[6];
    u32 fiq8[5], usr8[5];
    int id; /* HW_ARM9 or HW_ARM7 */
    /* scheduler state */
    BOOL halted;
    u32 userSpCapture; /* user SP before the last LDM ^ (thread switches) */
    BOOL userSpCaptured;
    struct RtFiber *cur;
    u64 instrs;
    u32 lastPc; /* last service point (debug) */
} Cpu;

typedef u32 (*RtFn)(Cpu *c);
typedef struct RtFunc {
    u32 addr;
    RtFn fn; /* NULL: not translated (recomp.py --only), so interpreted */
    const char *name;
    int thumb;
} RtFunc;

extern Cpu rt_cpu9, rt_cpu7;

/* ---- control flow ---- */
RT_IMP u32 rt_call(Cpu *c, u32 addr);
RT_IMP BOOL rt_is_entry(Cpu *c, u32 addr);
/* The cache of one call site (armgen.py call_sites): the last target it called, and its
 * function if rt_call would call that directly. */
typedef struct RtSite {
    u32 addr;
    RtFn fn;
} RtSite;
RT_IMP u32 rt_call_site(Cpu *c, u32 addr, RtSite *s);
/* rt_call if addr is the entry of a function (rt_is_entry), else returns 1. */
RT_IMP u32 rt_call_entry(Cpu *c, u32 addr);
RT_IMP u32 rt_service(Cpu *c, u32 pc);
RT_IMP u32 rt_check_irq(Cpu *c, u32 pc);
RT_IMP u32 rt_context_jump(Cpu *c, u32 np);
/* A translated function left for np, which is not in it, its caller's, nor a function's entry.
 * Returns np. */
RT_IMP u32 rt_unwind(Cpu *c, u32 np, u32 func);
/* Nonzero while the tv layout is on, where hooked functions run their tv versions (tv.c). */
RT_IMP int rt_tv_on;
extern int rt_tv_skip;
/* The tv layer (port/tv) is asked at the entry of a hooked function (rt_tv_hook) and at a
 * patched place inside a function (rt_tv_patch), as listed in game_data/hooks.txt. Returns 0 to
 * go on with the game's code, or the address to continue at. */
RT_IMP u32 rt_tv_hook(Cpu *c, u32 addr);
RT_IMP u32 rt_tv_patch(Cpu *c, u32 addr);
extern int rt_tv_no_world;
RT_IMP int rt_trace_on; /* entries are reported to rt_trace (RH_TRACEFN, RH_COVERAGE) */
RT_IMP void rt_trace(Cpu *c, u32 func);
RT_IMP u32 rt_swi(Cpu *c, u32 n, u32 nextPc);
RT_IMP u32 rt_mcr(Cpu *c, int cp, int op1, int crn, int crm, int op2, u32 val, u32 nextPc);
RT_IMP u32 rt_mrc(Cpu *c, int cp, int op1, int crn, int crm, int op2);
RT_IMP void rt_undefined(Cpu *c, u32 pc);
RT_IMP void rt_missing_code(Cpu *c, u32 pc);
RT_IMP void rt_fatal(const char *fmt, ...);

/* ---- status registers ---- */
RT_IMP u32 rt_get_cpsr(Cpu *c);
RT_IMP void rt_set_cpsr(Cpu *c, u32 val, u32 mask);
RT_IMP u32 rt_get_spsr(Cpu *c);
RT_IMP void rt_set_spsr(Cpu *c, u32 val, u32 mask);
RT_IMP void rt_restore_cpsr(Cpu *c);
RT_IMP u32 rt_user_reg(Cpu *c, int n);
RT_IMP void rt_set_user_reg(Cpu *c, int n, u32 v);
RT_IMP void rt_user_bank_load_begin(Cpu *c);

/* ---- ALU helpers ---- */
RT_INLINE u32 rt_adds(Cpu *c, u32 a, u32 b)
{
    u32 r = a + b;
    c->cf = r < a;
    c->v = ((~(a ^ b) & (a ^ r)) >> 31);
    c->n = r >> 31;
    c->z = r == 0;
    return r;
}
RT_INLINE u32 rt_subs(Cpu *c, u32 a, u32 b)
{
    u32 r = a - b;
    c->cf = a >= b;
    c->v = (((a ^ b) & (a ^ r)) >> 31);
    c->n = r >> 31;
    c->z = r == 0;
    return r;
}
/* A compare whose flags are only tested by the instructions right after it (armgen.py
 * fuse_flags). Its operands are kept for those tests in the function's locals fa and fb. rt_subf
 * is for when nothing else reads the flags, which are then not computed. */
RT_INLINE u32 rt_subf(u32 a, u32 b, u32 *fa, u32 *fb)
{
    *fa = a;
    *fb = b;
    return a - b;
}
RT_INLINE u32 rt_subsf(Cpu *c, u32 a, u32 b, u32 *fa, u32 *fb)
{
    *fa = a;
    *fb = b;
    return rt_subs(c, a, b);
}
/* the V flag of a - b */
RT_INLINE u32 rt_subv(u32 a, u32 b) { return ((a ^ b) & (a ^ (a - b))) >> 31; }
/* A compare after which only V is read later. V is kept correct wherever one function hands over
 * to another (armgen.py F_KEPT). */
RT_INLINE u32 rt_subvs(Cpu *c, u32 a, u32 b) { c->v = rt_subv(a, b); return a - b; }
RT_INLINE u32 rt_subvf(Cpu *c, u32 a, u32 b, u32 *fa, u32 *fb) { *fa = a; *fb = b; c->v = rt_subv(a, b); return a - b; }
RT_INLINE u32 rt_adcs(Cpu *c, u32 a, u32 b)
{
    u64 r64 = (u64)a + b + c->cf;
    u32 r = (u32)r64;
    c->cf = (u32)(r64 >> 32);
    c->v = ((~(a ^ b) & (a ^ r)) >> 31);
    c->n = r >> 31;
    c->z = r == 0;
    return r;
}
RT_INLINE u32 rt_sbcs(Cpu *c, u32 a, u32 b)
{
    u32 borrow = !c->cf;
    u32 r = a - b - borrow;
    c->cf = (u64)a >= (u64)b + borrow;
    c->v = (((a ^ b) & (a ^ r)) >> 31);
    c->n = r >> 31;
    c->z = r == 0;
    return r;
}
RT_INLINE u32 rt_rorv(u32 v, u32 n)
{
    n &= 31;
    return n ? (v >> n) | (v << (32 - n)) : v;
}
RT_INLINE u32 rt_lsl(u32 v, u32 s) { return s >= 32 ? 0 : v << s; }
RT_INLINE u32 rt_lsr(u32 v, u32 s) { return s >= 32 ? 0 : v >> s; }
RT_INLINE u32 rt_asr(u32 v, u32 s) { return s >= 32 ? (u32)((s32)v >> 31) : (u32)((s32)v >> s); }
RT_INLINE u32 rt_ror(u32 v, u32 s) { return rt_rorv(v, s); }
RT_INLINE u32 rt_lsl_c(Cpu *c, u32 v, u32 s, u32 *co)
{
    if (s == 0) { *co = c->cf; return v; }
    if (s < 32) { *co = (v >> (32 - s)) & 1; return v << s; }
    *co = s == 32 ? (v & 1) : 0;
    return 0;
}
RT_INLINE u32 rt_lsr_c(Cpu *c, u32 v, u32 s, u32 *co)
{
    if (s == 0) { *co = c->cf; return v; }
    if (s < 32) { *co = (v >> (s - 1)) & 1; return v >> s; }
    *co = s == 32 ? (v >> 31) : 0;
    return 0;
}
RT_INLINE u32 rt_asr_c(Cpu *c, u32 v, u32 s, u32 *co)
{
    if (s == 0) { *co = c->cf; return v; }
    if (s < 32) { *co = (v >> (s - 1)) & 1; return (u32)((s32)v >> s); }
    *co = v >> 31;
    return (u32)((s32)v >> 31);
}
RT_INLINE u32 rt_ror_c(Cpu *c, u32 v, u32 s, u32 *co)
{
    if (s == 0) { *co = c->cf; return v; }
    s &= 31;
    if (s == 0) { *co = v >> 31; return v; }
    *co = (v >> (s - 1)) & 1;
    return (v >> s) | (v << (32 - s));
}
RT_INLINE u32 rt_clz(u32 v)
{
    u32 n = 0;
    if (!v) return 32;
    while (!(v & 0x80000000u)) { v <<= 1; n++; }
    return n;
}
RT_INLINE u32 rt_sat(Cpu *c, s64 v)
{
    if (v > 0x7FFFFFFF) { c->q = 1; return 0x7FFFFFFF; }
    if (v < -0x7FFFFFFF - 1) { c->q = 1; return 0x80000000u; }
    return (u32)(s32)v;
}
RT_INLINE u32 rt_qadd(Cpu *c, u32 a, u32 b) { return rt_sat(c, (s64)(s32)a + (s32)b); }
RT_INLINE u32 rt_qsub(Cpu *c, u32 a, u32 b) { return rt_sat(c, (s64)(s32)a - (s32)b); }
RT_INLINE u32 rt_qdadd(Cpu *c, u32 a, u32 b) { return rt_sat(c, (s64)(s32)a + (s32)rt_sat(c, 2 * (s64)(s32)b)); }
RT_INLINE u32 rt_qdsub(Cpu *c, u32 a, u32 b) { return rt_sat(c, (s64)(s32)a - (s32)rt_sat(c, 2 * (s64)(s32)b)); }
RT_INLINE u32 rt_qacc(Cpu *c, u32 prod, u32 acc)
{
    u32 r = prod + acc;
    if ((~(prod ^ acc) & (prod ^ r)) >> 31) c->q = 1;
    return r;
}

/* ---- memory ---- */
RT_IMP u32 rt_dtcm_base; /* ARM9 DTCM base (16 KB) */
RT_IMP u8 rt_dtcm[0x4000];

u8 *bus_span(int cpu, u32 a, u32 len, BOOL w);
RT_IMP u32 bus9_rd32(u32 a);
RT_IMP u16 bus9_rd16(u32 a);
RT_IMP u8 bus9_rd8(u32 a);
RT_IMP void bus9_wr32(u32 a, u32 v);
RT_IMP void bus9_wr16(u32 a, u16 v);
RT_IMP void bus9_wr8(u32 a, u8 v);
RT_IMP u32 bus7_rd32(u32 a);
RT_IMP u16 bus7_rd16(u32 a);
RT_IMP u8 bus7_rd8(u32 a);
RT_IMP void bus7_wr32(u32 a, u32 v);
RT_IMP void bus7_wr16(u32 a, u16 v);
RT_IMP void bus7_wr8(u32 a, u8 v);

#ifdef RT_SITES
RT_IMP u32 rt_site9; /* address of the ARM9 instruction making the access (bus.c) */
#endif

#ifdef RT_MMU
/* The SH-4's MMU maps DS 0x02000000-0x02FFFFFF at the same addresses: main RAM, with the
 * ARM9's DTCM over it (port/dc/dc_mmu.c). RT_DTCM_MOVED updates the mapping. */
void rt_mmu_init(void);
void rt_mmu_map(void);
#define RT_DTCM_MOVED() rt_mmu_map()
#define RT_WIN9(a) (((a) >> 24) == 2)
#define RT_WIN9_PTR(a) ((u8 *)(size_t)(a))
#elif defined(RT_SMALL)
void rt_dtcm_check(void);
#define RT_DTCM_MOVED() rt_dtcm_check()
#else
#define RT_DTCM_MOVED() ((void)0)
#endif

#define RT_MAIN9(a) (((a) >> 24) == 2 && ((a) - rt_dtcm_base) >= 0x4000u)
#define RT_MAIN7(a) (((a) >> 24) == 2)
#define RT_RAM(a) (hw_main_ram + ((a) & 0x3FFFFF))

/* Aligned main RAM words. On the SH-4, which faults on unaligned loads, GCC cannot see that the
 * address is aligned and would turn memcpy into a byte copy. hw_main_ram is 32-byte aligned and
 * callers mask the address. */
#ifdef __GNUC__
typedef u32 __attribute__((may_alias, aligned(4))) rt_u32a;
typedef u16 __attribute__((may_alias, aligned(2))) rt_u16a;
#define RT_LD32(p) (*(const rt_u32a *)(const void *)(p))
#define RT_LD16(p) (*(const rt_u16a *)(const void *)(p))
#define RT_ST32(p, v) (*(rt_u32a *)(void *)(p) = (v))
#define RT_ST16(p, v) (*(rt_u16a *)(void *)(p) = (v))
typedef rt_u32a rt_w32;
#else
typedef u32 rt_w32;
RT_INLINE u32 RT_LD32(const u8 *p) { u32 v; memcpy(&v, p, 4); return v; }
RT_INLINE u16 RT_LD16(const u8 *p) { u16 v; memcpy(&v, p, 2); return v; }
#define RT_ST32(p, v) do { u32 rt_v_ = (v); memcpy((p), &rt_v_, 4); } while (0)
#define RT_ST16(p, v) do { u16 rt_v_ = (v); memcpy((p), &rt_v_, 2); } while (0)
#endif

/* Main RAM fast paths, which translated code reaches through m9_* and m7_*. They are inline on
 * the PC. With RT_SMALL there is one out-of-line copy of each (bus.c), because the inlined code
 * would not fit in the Dreamcast's 16 MB. */
RT_INLINE u32 rt_in9_rd32(u32 a)
{
    if (RT_MAIN9(a)) return RT_LD32(RT_RAM(a & ~3u));
    return bus9_rd32(a & ~3u);
}
RT_INLINE u32 rt_in9_rd16u(u32 a)
{
    if (RT_MAIN9(a)) return RT_LD16(RT_RAM(a & ~1u));
    return bus9_rd16(a & ~1u);
}
RT_INLINE u32 rt_in9_rd8(u32 a)
{
    if (RT_MAIN9(a)) return *RT_RAM(a);
    return bus9_rd8(a);
}
RT_INLINE void rt_in9_wr32(u32 a, u32 v)
{
    if (RT_MAIN9(a)) { RT_ST32(RT_RAM(a & ~3u), v); return; }
    bus9_wr32(a & ~3u, v);
}
RT_INLINE void rt_in9_wr16(u32 a, u32 v)
{
    u16 h = (u16)v;
    if (RT_MAIN9(a)) { RT_ST16(RT_RAM(a & ~1u), h); return; }
    bus9_wr16(a & ~1u, h);
}
RT_INLINE void rt_in9_wr8(u32 a, u32 v)
{
    if (RT_MAIN9(a)) { *RT_RAM(a) = (u8)v; return; }
    bus9_wr8(a, (u8)v);
}
RT_INLINE u32 rt_in7_rd32(u32 a)
{
    if (RT_MAIN7(a)) return RT_LD32(RT_RAM(a & ~3u));
    return bus7_rd32(a & ~3u);
}
RT_INLINE u32 rt_in7_rd16u(u32 a)
{
    u32 v;
    if (RT_MAIN7(a)) v = RT_LD16(RT_RAM(a & ~1u));
    else v = bus7_rd16(a & ~1u);
    return (a & 1) ? rt_rorv(v, 8) : v; /* ARM7: misaligned LDRH rotates */
}
RT_INLINE u32 rt_in7_rd8(u32 a)
{
    if (RT_MAIN7(a)) return *RT_RAM(a);
    return bus7_rd8(a);
}
RT_INLINE void rt_in7_wr32(u32 a, u32 v)
{
    if (RT_MAIN7(a)) { RT_ST32(RT_RAM(a & ~3u), v); return; }
    bus7_wr32(a & ~3u, v);
}
RT_INLINE void rt_in7_wr16(u32 a, u32 v)
{
    u16 h = (u16)v;
    if (RT_MAIN7(a)) { RT_ST16(RT_RAM(a & ~1u), h); return; }
    bus7_wr16(a & ~1u, h);
}
RT_INLINE void rt_in7_wr8(u32 a, u32 v)
{
    if (RT_MAIN7(a)) { *RT_RAM(a) = (u8)v; return; }
    bus7_wr8(a, (u8)v);
}
#ifdef RT_SMALL
u32 rt_x9_rd32(u32 a);
u32 rt_x9_rd32r(u32 a); /* LDR: with the rotation of a misaligned address */
u32 rt_x7_rd32r(u32 a);
u32 rt_x9_rd16u(u32 a);
u32 rt_x9_rd8(u32 a);
void rt_x9_wr32(u32 a, u32 v);
void rt_x9_wr16(u32 a, u32 v);
void rt_x9_wr8(u32 a, u32 v);
u32 rt_x7_rd32(u32 a);
u32 rt_x7_rd16u(u32 a);
u32 rt_x7_rd8(u32 a);
void rt_x7_wr32(u32 a, u32 v);
void rt_x7_wr16(u32 a, u32 v);
void rt_x7_wr8(u32 a, u32 v);
#define RT_MEM(cpu, op) rt_x##cpu##_##op
#else
#define RT_MEM(cpu, op) rt_in##cpu##_##op
#endif
RT_INLINE u32 m9_rd32(Cpu *c, u32 a) { return RT_MEM(9, rd32)(a); }
RT_INLINE u32 m9_rd16u(Cpu *c, u32 a) { return RT_MEM(9, rd16u)(a); }
RT_INLINE u32 m9_rd8(Cpu *c, u32 a) { return RT_MEM(9, rd8)(a); }
RT_INLINE void m9_wr32(Cpu *c, u32 a, u32 v) { RT_MEM(9, wr32)(a, v); }
RT_INLINE void m9_wr16(Cpu *c, u32 a, u32 v) { RT_MEM(9, wr16)(a, v); }
RT_INLINE void m9_wr8(Cpu *c, u32 a, u32 v) { RT_MEM(9, wr8)(a, v); }

/* Block transfers (LDM, STM, PUSH, POP of two or more words). m9_span gives a pointer to the n
 * bytes at a if they are all in the DTCM or main RAM. If NULL, go word by word through rt_ldm9
 * and rt_stm9 (registers as a mask). rt_ldm9 returns the word for r15, rt_stm9 stores pc for it. */
#ifdef RT_MMU
RT_INLINE rt_w32 *m9_span(Cpu *c, u32 a, u32 n)
{
    return a - 0x02000000u <= 0x01000000u - n ? (rt_w32 *)RT_WIN9_PTR(a & ~3u) : (rt_w32 *)0;
}
#else
/* Only the stack (the DTCM) is checked inline; bus.c has main RAM. */
RT_IMP rt_w32 *rt_span9(u32 a, u32 n);
RT_INLINE rt_w32 *m9_span(Cpu *c, u32 a, u32 n)
{
    u32 o = (a & ~3u) - rt_dtcm_base;
    if (o <= 0x4000u - n) return (rt_w32 *)(void *)(rt_dtcm + o);
    return rt_span9(a, n);
}
#endif
/* The same for the ARM7: its own WRAM, where the stack is, inline, and the shared WRAM and main
 * RAM in bus.c. */
RT_IMP u8 rt_arm7_wram[0x10000];
RT_IMP rt_w32 *rt_span7(u32 a, u32 n);
RT_INLINE rt_w32 *m7_span(Cpu *c, u32 a, u32 n)
{
    a &= ~3u;
    if ((a >> 23) == 7 && (a & 0xFFFF) <= 0x10000u - n) return (rt_w32 *)(void *)(rt_arm7_wram + (a & 0xFFFF));
    return rt_span7(a, n);
}
RT_IMP u32 rt_ldm9(Cpu *c, u32 a, u32 mask);
RT_IMP void rt_stm9(Cpu *c, u32 a, u32 mask, u32 pc);
RT_IMP u32 rt_ldm7(Cpu *c, u32 a, u32 mask);
RT_IMP void rt_stm7(Cpu *c, u32 a, u32 mask, u32 pc);
/* A word stored to a geometry port (cmd: (address - 0x04000400) / 4) or to GXFIFO, where the
 * translator knew the address (armgen.py gx_ports). On the Dreamcast it goes straight to the
 * geometry engine. The translator assumes calls preserve r4 to r11, so the address is checked
 * here. On the PC it is a normal store, and the checks are only counted (main.c). */
#if defined(_arch_dreamcast) && !defined(RT_NO_GX_PORTS)
void gpu3d_port(u32 a, u32 cmd, u32 v); /* gpu3d.c */
void gpu3d_fifo(u32 a, u32 v);
#define RT_GX_PORT(c, a, cmd, v) gpu3d_port(a, cmd, v)
#define RT_GX_FIFO(c, a, v) gpu3d_fifo(a, v)
#else
RT_IMP u32 rt_gx_port_hit, rt_gx_port_miss;
#define RT_GX_PORT(c, a, cmd, v) \
    do { if ((a) != 0x04000400u + 4u * (cmd)) rt_gx_port_miss++; else rt_gx_port_hit++; m9_wr32(c, a, v); } while (0)
#define RT_GX_FIFO(c, a, v) \
    do { if (((a) & ~0x3Cu) != 0x04000400u) rt_gx_port_miss++; else rt_gx_port_hit++; m9_wr32(c, a, v); } while (0)
#endif

/* The runtime's own versions of game functions (armgen.py NATIVE; natives_lib.c, natives_game.c,
 * g3d_interp.c). The BOOL ones return FALSE, with nothing done, if the game's code has to run
 * instead. The u32 ones return the address to continue at, or 0 for the same. */
RT_IMP BOOL rt_fx_div(Cpu *c);
RT_IMP BOOL rt_fx_atan2_idx(Cpu *c);
RT_IMP BOOL rt_gx_send_mtx43(Cpu *c);
RT_IMP u32 rt_mem_fill16(Cpu *c);
RT_IMP u32 rt_mem_copy16(Cpu *c);
RT_IMP u32 rt_mem_fill32(Cpu *c);
RT_IMP u32 rt_mem_copy32(Cpu *c);
RT_IMP BOOL rt_gx_send32(Cpu *c);
RT_IMP u32 rt_mem_copy8(Cpu *c);
RT_IMP BOOL rt_tex_bind(Cpu *c);
RT_IMP BOOL rt_glyph_draw(Cpu *c);
RT_IMP BOOL rt_map_to_screen(Cpu *c);
RT_IMP BOOL rt_map_scale(Cpu *c);
RT_IMP BOOL rt_quad_draw(Cpu *c);
RT_IMP BOOL rt_vec_dist_xy(Cpu *c);
RT_IMP BOOL rt_vec_dist_xz(Cpu *c);
RT_IMP BOOL rt_oam_send(Cpu *c);
RT_IMP BOOL rt_native_g3d_sbc(Cpu *c);
RT_IMP BOOL rt_native_g3d_geop(Cpu *c);
#ifdef HW_GPU_EXTERNAL
#define rt_native_lookat(c) 0 /* only for hw_precise_geom (hw.h) */
#else
RT_IMP BOOL rt_native_lookat(Cpu *c);
#endif
u8 *rt_plain9(Cpu *c, u32 a, u32 n); /* bus.c */
s64 io_divide64(s64 num, s32 den);   /* io.c: the DS's divider and square root units */
u32 io_sqrt64(u64 v);
RT_INLINE u32 m7_rd32(Cpu *c, u32 a) { return RT_MEM(7, rd32)(a); }
RT_INLINE u32 m7_rd16u(Cpu *c, u32 a) { return RT_MEM(7, rd16u)(a); }
RT_INLINE u32 m7_rd8(Cpu *c, u32 a) { return RT_MEM(7, rd8)(a); }
RT_INLINE void m7_wr32(Cpu *c, u32 a, u32 v) { RT_MEM(7, wr32)(a, v); }
RT_INLINE void m7_wr16(Cpu *c, u32 a, u32 v) { RT_MEM(7, wr16)(a, v); }
RT_INLINE void m7_wr8(Cpu *c, u32 a, u32 v) { RT_MEM(7, wr8)(a, v); }
/* LDR rotates the word at a misaligned address. With RT_SMALL the test for it is in the
 * out-of-line copy too, which keeps it out of every call site. */
#ifdef RT_SMALL
RT_INLINE u32 m9_rd32r(Cpu *c, u32 a) { return rt_x9_rd32r(a); }
#else
RT_INLINE u32 m9_rd32r(Cpu *c, u32 a)
{
    u32 v = m9_rd32(c, a);
    return (a & 3) ? rt_rorv(v, (a & 3) * 8) : v;
}
#endif
#ifdef RT_DIRECT9
/* With RT_MMU, ARM9 code uses DS addresses directly. Instructions not listed in
 * game_data/io_sites.txt (recomp.py --direct) are a single load or store. One that reaches a
 * register, video memory or a misaligned address faults, and port/dc/dc_mmu.c finishes it.
 *
 * The types differ from those in Cpu, and the translated code is compiled with strict aliasing
 * (port/dc/Makefile), so the compiler can keep ARM registers in host registers across stores.
 * Byte accesses may alias anything. */
typedef unsigned long g9_w32;
typedef unsigned short g9_w16;
#define G9_PTR(a) ((g9_w32 *)(size_t)(a))
#define G9(T, a) (*(volatile T *)(size_t)(a))
RT_INLINE u32 g9_rd32(Cpu *c, u32 a) { return G9(g9_w32, a); }
RT_INLINE u32 g9_rd32r(Cpu *c, u32 a) { return G9(g9_w32, a); }
RT_INLINE u32 g9_rd16u(Cpu *c, u32 a) { return G9(g9_w16, a); }
RT_INLINE u32 g9_rd16s(Cpu *c, u32 a) { return (u32)(s32)(s16)G9(g9_w16, a); }
RT_INLINE u32 g9_rd8(Cpu *c, u32 a) { return G9(u8, a); }
RT_INLINE u32 g9_rd8s(Cpu *c, u32 a) { return (u32)(s32)(s8)G9(u8, a); }
RT_INLINE void g9_wr32(Cpu *c, u32 a, u32 v) { G9(g9_w32, a) = v; }
RT_INLINE void g9_wr16(Cpu *c, u32 a, u32 v) { G9(g9_w16, a) = (u16)v; }
RT_INLINE void g9_wr8(Cpu *c, u32 a, u32 v) { G9(u8, a) = (u8)v; }
#endif
RT_INLINE u32 m9_rd16s(Cpu *c, u32 a) { return (u32)(s32)(s16)m9_rd16u(c, a); }
RT_INLINE u32 m9_rd8s(Cpu *c, u32 a) { return (u32)(s32)(s8)m9_rd8(c, a); }

#ifdef RT_SMALL
RT_INLINE u32 m7_rd32r(Cpu *c, u32 a) { return rt_x7_rd32r(a); }
#else
RT_INLINE u32 m7_rd32r(Cpu *c, u32 a)
{
    u32 v = m7_rd32(c, a);
    return (a & 3) ? rt_rorv(v, (a & 3) * 8) : v;
}
#endif
RT_INLINE u32 m7_rd8s(Cpu *c, u32 a) { return (u32)(s32)(s8)m7_rd8(c, a); }
RT_INLINE u32 m7_rd16s(Cpu *c, u32 a)
{
    if (a & 1) return (u32)(s32)(s8)m7_rd8(c, a); /* ARMv4: misaligned LDRSH = LDRSB */
    return (u32)(s32)(s16)m7_rd16u(c, a);
}

/* ---- function tables (generated) ---- */
#ifdef RT_MODULE_HOST
/* The program has no translated code; these are the tables of the loaded game module
 * (module.c). */
extern const RtFunc *r9_funcs, *r7_funcs;
extern int r9_func_count, r7_func_count;
#else
extern const RtFunc r9_funcs[];
extern const int r9_func_count;
extern const RtFunc r7_funcs[];
extern const int r7_func_count;
#endif

/*
 * The native check (port/rt/native_check.c). For each native: its function, the game function's
 * address, B if it returns a BOOL or N for the address to go on at, whether the game function
 * returns a value in r0, and whether the native only runs under the check on the PC (g3d_interp.c).
 * With RT_NCHK_SITES a call to a native goes to rt_nchk_site.
 */
#ifdef RT_NATIVE_CHECK
#define RT_NCHK_LIST(X) \
    X(rt_native_lookat, 0x02001720u, B, 0, 0) \
    X(rt_fx_div, 0x02001FB0u, B, 1, 0) \
    X(rt_fx_atan2_idx, 0x02002404u, B, 1, 0) \
    X(rt_gx_send_mtx43, 0x020055B0u, B, 0, 0) \
    X(rt_mem_fill16, 0x02008DF0u, N, 0, 0) \
    X(rt_mem_copy16, 0x02008E08u, N, 0, 0) \
    X(rt_mem_fill32, 0x02008E24u, N, 0, 0) \
    X(rt_mem_copy32, 0x02008E38u, N, 0, 0) \
    X(rt_gx_send32, 0x02008E50u, B, 0, 0) \
    X(rt_mem_copy8, 0x020A37F0u, N, 1, 0) \
    X(rt_tex_bind, 0x020A3BBCu, B, 0, 0) \
    X(rt_glyph_draw, 0x020A8BA4u, B, 0, 0) \
    X(rt_map_to_screen, 0x020A9E38u, B, 0, 0) \
    X(rt_map_scale, 0x020A9EBCu, B, 0, 0) \
    X(rt_quad_draw, 0x021098ACu, B, 0, 0) \
    X(rt_vec_dist_xy, 0x0210C28Cu, B, 1, 0) \
    X(rt_vec_dist_xz, 0x0210C2F4u, B, 1, 0) \
    X(rt_oam_send, 0x02118234u, B, 0, 0) \
    X(rt_native_g3d_sbc, 0x0211DE34u, B, 0, 1) \
    X(rt_native_g3d_geop, 0x021205ECu, B, 0, 1)
#define RT_NCHK_ENUM(fn, entry, kind, ret, pcoff) NCHK_##fn,
enum { RT_NCHK_LIST(RT_NCHK_ENUM) RT_NCHK_COUNT };
#undef RT_NCHK_ENUM
u32 rt_nchk_site(Cpu *c, int id);
#ifdef RT_NCHK_SITES
#define rt_native_lookat(c) rt_nchk_site(c, NCHK_rt_native_lookat)
#define rt_fx_div(c) rt_nchk_site(c, NCHK_rt_fx_div)
#define rt_fx_atan2_idx(c) rt_nchk_site(c, NCHK_rt_fx_atan2_idx)
#define rt_gx_send_mtx43(c) rt_nchk_site(c, NCHK_rt_gx_send_mtx43)
#define rt_mem_fill16(c) rt_nchk_site(c, NCHK_rt_mem_fill16)
#define rt_mem_copy16(c) rt_nchk_site(c, NCHK_rt_mem_copy16)
#define rt_mem_fill32(c) rt_nchk_site(c, NCHK_rt_mem_fill32)
#define rt_mem_copy32(c) rt_nchk_site(c, NCHK_rt_mem_copy32)
#define rt_gx_send32(c) rt_nchk_site(c, NCHK_rt_gx_send32)
#define rt_mem_copy8(c) rt_nchk_site(c, NCHK_rt_mem_copy8)
#define rt_tex_bind(c) rt_nchk_site(c, NCHK_rt_tex_bind)
#define rt_glyph_draw(c) rt_nchk_site(c, NCHK_rt_glyph_draw)
#define rt_map_to_screen(c) rt_nchk_site(c, NCHK_rt_map_to_screen)
#define rt_map_scale(c) rt_nchk_site(c, NCHK_rt_map_scale)
#define rt_quad_draw(c) rt_nchk_site(c, NCHK_rt_quad_draw)
#define rt_vec_dist_xy(c) rt_nchk_site(c, NCHK_rt_vec_dist_xy)
#define rt_vec_dist_xz(c) rt_nchk_site(c, NCHK_rt_vec_dist_xz)
#define rt_oam_send(c) rt_nchk_site(c, NCHK_rt_oam_send)
#define rt_native_g3d_sbc(c) rt_nchk_site(c, NCHK_rt_native_g3d_sbc)
#define rt_native_g3d_geop(c) rt_nchk_site(c, NCHK_rt_native_g3d_geop)
#endif
#endif

#endif /* PORT_RT_H */
