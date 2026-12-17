/* Memory maps of both CPUs: everything the inline fast paths in rt.h do not cover. */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <math.h>
#include "rt_internal.h"
#include "state.h"
#include "tv_port.h"

/* Aligned so that memory can be read a word at a time (RT_LD32, ld32 below). */
#ifdef __GNUC__
#define BUS_ALIGNED __attribute__((aligned(32)))
#else
#define BUS_ALIGNED
#endif
#ifdef RT_MMU
u8 *hw_main_ram; /* on a 1 MB boundary, mapped at its DS addresses (port/dc/dc_mmu.c) */
#else
BUS_ALIGNED u8 hw_main_ram[HW_MAIN_RAM_SIZE];
#endif
BUS_ALIGNED u8 hw_palette[0x800];
BUS_ALIGNED u8 hw_oam[0x800];
BUS_ALIGNED u8 rt_itcm[0x8000];
#ifdef RT_MMU
__attribute__((aligned(0x4000))) u8 rt_dtcm[0x4000]; /* mapped over main RAM in 4 KB pages */
#else
BUS_ALIGNED u8 rt_dtcm[0x4000];
#endif
BUS_ALIGNED u8 rt_arm7_wram[0x10000];
RT_HOTDATA u32 rt_dtcm_base = 0x027E0000;

void bus_reset(void)
{
    memset(hw_main_ram, 0, HW_MAIN_RAM_SIZE);
    memset(hw_palette, 0, sizeof hw_palette);
    memset(hw_oam, 0, sizeof hw_oam);
    memset(rt_itcm, 0, sizeof rt_itcm);
    memset(rt_dtcm, 0, sizeof rt_dtcm);
    memset(rt_arm7_wram, 0, sizeof rt_arm7_wram);
    rt_dtcm_base = 0x027E0000;
    RT_DTCM_MOVED();
    rt_tv_reset();
}

#ifdef RT_SITES
/* RT_SITES, for code translated with RECOMP_SITES=1 (armgen.py): collects the ARM9 instructions
 * that access anything but main RAM and the DTCM, and adds their addresses to the file RH_SITES
 * names at exit. tools/recomp/sites.py merges those into game_data/io_sites.txt. */
u32 rt_site9;
#define SITE_LO 0x01FF8000u
static u8 sSites[(0x02400000u - SITE_LO) / 2 / 8];
static void sites_write(void)
{
    FILE *f = fopen(getenv("RH_SITES"), "a");
    u32 i;
    if (!f) return;
    for (i = 0; i < sizeof sSites * 8; i++)
        if (sSites[i >> 3] >> (i & 7) & 1) fprintf(f, "%08X\n", (unsigned)(SITE_LO + i * 2));
    fclose(f);
}
static void site_note(u32 a)
{
    static int on = -1;
    u32 i = (rt_site9 - SITE_LO) / 2;
    if (!rt_site9 || a >> 24 == 2 || a - rt_dtcm_base < 0x4000u) return;
    if (on < 0) {
        on = getenv("RH_SITES") != NULL;
        if (on) atexit(sites_write);
    }
    if (on && i < sizeof sSites * 8) sSites[i >> 3] |= (u8)(1 << (i & 7));
}
#define SITE_NOTE(a) site_note(a)
#else
#define SITE_NOTE(a) ((void)0)
#endif

/* Pointer to the memory at a, or NULL for I/O and unmapped areas. w = write access, which marks
 * a page of video memory as changed. */
RT_HOT static u8 *map9(u32 a, BOOL w, int size)
{
    (void)size;
#ifdef RT_COUNTERS
    {
        /* RH_FNPROF: writes to video memory by function, recorded per 2 MB of VRAM (each
         * engine's BG and OBJ areas) or per 512 bytes of palettes and OAM */
        extern int rt_fnprof_on;
        void rt_fnprof_io(int cpu, u32 addr, int write);
        u32 r = a >> 24;
        if (RT_UNLIKELY(rt_fnprof_on) && w && r - 5 < 3)
            rt_fnprof_io(HW_ARM9, r == 6 ? a & 0xFFE00000u : a & 0xFFFFFE00u, 1);
    }
#endif
    if (a - rt_dtcm_base < 0x4000u) return rt_dtcm + (a - rt_dtcm_base);
    switch (a >> 24) {
    case 0x00: case 0x01: return rt_itcm + (a & 0x7FFF);
    case 0x02: return hw_main_ram + (a & 0x3FFFFF);
    case 0x03: return vram_shared_wram_ptr(HW_ARM9, a);
    case 0x05: return hw_palette + (a & 0x7FF);
    case 0x06:
        if (w) {
            u8 *p = vram_cpu_ptr(HW_ARM9, a);
            if (p && (u32)(p - hw_vram) < VRAM_TOTAL) hw_vram_dirty[(p - hw_vram) >> HW_VRAM_PAGE_SHIFT] = 1;
            return p;
        }
        return vram_cpu_ptr(HW_ARM9, a);
    case 0x07: return hw_oam + (a & 0x7FF);
    case TV_MODULE_BASE >> 24:
        return a - TV_MODULE_BASE <= rt_tv_mem_size - (u32)size ? rt_tv_mem + (a - TV_MODULE_BASE) : NULL;
    case TV_PORT_BASE >> 24: /* writes go to rt_tv_port_write */
        return !w && a - TV_PORT_BASE <= TV_PORT_SIZE - (u32)size ? rt_tv_port + (a - TV_PORT_BASE) : NULL;
    default: return NULL;
    }
}

static u8 *map7(u32 a, BOOL w, int size)
{
    (void)w; (void)size;
    switch (a >> 24) {
    case 0x02: return hw_main_ram + (a & 0x3FFFFF);
    case 0x03:
        if (a < 0x03800000) {
            u8 *p = vram_shared_wram_ptr(HW_ARM7, a);
            return p ? p : rt_arm7_wram + (a & 0xFFFF);
        }
        return rt_arm7_wram + (a & 0xFFFF);
    case 0x06:
        if (w) {
            u8 *p = vram_cpu_ptr(HW_ARM7, a);
            if (p && (u32)(p - hw_vram) < VRAM_TOTAL) hw_vram_dirty[(p - hw_vram) >> HW_VRAM_PAGE_SHIFT] = 1;
            return p;
        }
        return vram_cpu_ptr(HW_ARM7, a);
    default: return NULL;
    }
}

/* Words and halfwords of host memory. Where the compiler cannot see the alignment, memcpy
 * becomes a call on the SH-4, which faults on unaligned loads, so the alignment is checked
 * here. */
RT_INLINE u32 ld32(const u8 *p)
{
    u32 v;
#ifdef __GNUC__
    if (!((uintptr_t)p & 3)) return RT_LD32(p);
#endif
    memcpy(&v, p, 4);
    return v;
}
RT_INLINE u16 ld16(const u8 *p)
{
    u16 v;
#ifdef __GNUC__
    if (!((uintptr_t)p & 1)) return RT_LD16(p);
#endif
    memcpy(&v, p, 2);
    return v;
}
static void st32(u8 *p, u32 v)
{
#ifdef __GNUC__
    if (!((uintptr_t)p & 3)) { RT_ST32(p, v); return; }
#endif
    memcpy(p, &v, 4);
}
static void st16(u8 *p, u16 v)
{
#ifdef __GNUC__
    if (!((uintptr_t)p & 1)) { RT_ST16(p, v); return; }
#endif
    memcpy(p, &v, 2);
}

static BOOL is_io(u32 a) { return (a >> 24) == 0x04; }
static BOOL is_math(u32 a) { return a - 0x04000280u < 0x40u; } /* divider and square root */
static BOOL is_tv_port(u32 a) { return a - TV_PORT_BASE < TV_PORT_SIZE; }

static u32 gba_open_bus(u32 a) { (void)a; return 0xFFFFFFFFu; }

/* ---- ARM9 ---- */

RT_HOT u32 bus9_rd32(u32 a)
{
    u8 *p;
    SITE_NOTE(a);
    if (is_io(a)) { /* first, since most calls are for registers */
        if (is_math(a)) return io9_math_read32(a);
        return io_read32(HW_ARM9, a);
    }
    p = map9(a, FALSE, 4);
    if (p) return ld32(p);
    if (a >= 0x08000000 && a < 0x0B000000) return gba_open_bus(a);
    return 0;
}

RT_HOT u16 bus9_rd16(u32 a)
{
    u8 *p;
    SITE_NOTE(a);
    if (is_io(a)) return (u16)((is_math(a) ? io9_math_read32(a & ~3u) : io_read32(HW_ARM9, a & ~3u)) >> ((a & 2) * 8));
    p = map9(a, FALSE, 2);
    if (p) return ld16(p);
    if (a >= 0x08000000 && a < 0x0B000000) return 0xFFFF;
    return 0;
}

u8 bus9_rd8(u32 a)
{
    u8 *p;
    SITE_NOTE(a);
    if (is_io(a)) return (u8)(io_read32(HW_ARM9, a & ~3u) >> ((a & 3) * 8));
    p = map9(a, FALSE, 1);
    if (p) return *p;
    if (a >= 0x08000000 && a < 0x0B000000) return 0xFF;
    return 0;
}

RT_HOT void bus9_wr32(u32 a, u32 v)
{
    u8 *p;
    SITE_NOTE(a);
    if (is_io(a)) {
        if (is_math(a)) io9_math_write32(a, v, 0xFFFFFFFFu);
        else io_write32(HW_ARM9, a, v, 0xFFFFFFFFu);
        return;
    }
    p = map9(a, TRUE, 4);
    {
        static long watch = -1;
        if (watch < 0) watch = getenv("RH_WATCH9") ? strtol(getenv("RH_WATCH9"), NULL, 16) : 0;
        if (watch && (u32)watch == a)
        {
            extern u32 rt_interp_hist[64][2];
            extern int rt_interp_histPos;
            int k;
            fprintf(stderr, "watch9 %08X <- %08X (arm9 lr %08X sp %08X cpsr %08X)\n", a, v, rt_cpu9.r[14],
                    rt_cpu9.r[13], rt_get_cpsr(&rt_cpu9));
            for (k = 48; k < 64; k++) {
                int i = (rt_interp_histPos + k) & 63;
                fprintf(stderr, "   jump %08X -> %08X\n", rt_interp_hist[i][0], rt_interp_hist[i][1]);
            }
        }
    }
    if (p) { st32(p, v); return; }
    if (is_tv_port(a)) rt_tv_port_write(a - TV_PORT_BASE, v, 0xFFFFFFFFu);
}

RT_HOT void bus9_wr16(u32 a, u16 v)
{
    u8 *p;
    SITE_NOTE(a);
    if (is_io(a)) {
        if (is_math(a)) io9_math_write32(a & ~3u, (u32)v << ((a & 2) * 8), 0xFFFFu << ((a & 2) * 8));
        else io_write32(HW_ARM9, a & ~3u, (u32)v << ((a & 2) * 8), 0xFFFFu << ((a & 2) * 8));
        return;
    }
    p = map9(a, TRUE, 2);
    if (p) { st16(p, v); return; }
    if (is_tv_port(a)) rt_tv_port_write((a - TV_PORT_BASE) & ~3u, (u32)v << ((a & 2) * 8), 0xFFFFu << ((a & 2) * 8));
}

void bus9_wr8(u32 a, u8 v)
{
    u8 *p;
    u32 r = a >> 24;
    SITE_NOTE(a);
    if (r == 0x04) {
        io_write32(HW_ARM9, a & ~3u, (u32)v << ((a & 3) * 8), 0xFFu << ((a & 3) * 8));
        return;
    }
    if (r == 0x05 || r == 0x06 || r == 0x07) return; /* 8-bit writes to video memory are ignored */
    p = map9(a, TRUE, 1);
    if (p) { *p = v; return; }
}

/* ---- ARM7 ---- */

RT_HOTP u32 bus7_rd32(u32 a)
{
    u8 *p;
    if (is_io(a)) return io_read32(HW_ARM7, a); /* first, as in bus9_rd32 */
    p = map7(a, FALSE, 4);
    if (p) return ld32(p);
    if (a >= 0x08000000 && a < 0x0B000000) return gba_open_bus(a);
    return 0;
}

RT_HOTP u16 bus7_rd16(u32 a)
{
    u8 *p;
    if (is_io(a)) return (u16)(io_read32(HW_ARM7, a & ~3u) >> ((a & 2) * 8));
    p = map7(a, FALSE, 2);
    if (p) return ld16(p);
    if (a >= 0x08000000 && a < 0x0B000000) return 0xFFFF;
    return 0;
}

u8 bus7_rd8(u32 a)
{
    u8 *p;
    if (is_io(a)) return (u8)(io_read32(HW_ARM7, a & ~3u) >> ((a & 3) * 8));
    p = map7(a, FALSE, 1);
    if (p) return *p;
    if (a >= 0x08000000 && a < 0x0B000000) return 0xFF;
    return 0;
}

void bus7_wr32(u32 a, u32 v)
{
    u8 *p;
    if (is_io(a)) { io_write32(HW_ARM7, a, v, 0xFFFFFFFFu); return; }
    p = map7(a, TRUE, 4);
    {
        static long watch = -1;
        if (watch < 0) watch = getenv("RH_WATCH7") ? strtol(getenv("RH_WATCH7"), NULL, 16) : 0;
        if (watch && (u32)watch == a)
            fprintf(stderr, "watch7 %08X <- %08X (arm7 last pc %08X lr %08X cpsr %08X)\n", a, v, rt_cpu7.lastPc,
                    rt_cpu7.r[14], rt_get_cpsr(&rt_cpu7));
    }
    if (p) { st32(p, v); return; }
}

void bus7_wr16(u32 a, u16 v)
{
    u8 *p;
    if (is_io(a)) {
        io_write32(HW_ARM7, a & ~3u, (u32)v << ((a & 2) * 8), 0xFFFFu << ((a & 2) * 8));
        return;
    }
    p = map7(a, TRUE, 2);
    if (p) { st16(p, v); return; }
}

void bus7_wr8(u32 a, u8 v)
{
    u8 *p = map7(a, TRUE, 1);
    if (p) { *p = v; return; }
    if (is_io(a)) io_write32(HW_ARM7, a & ~3u, (u32)v << ((a & 3) * 8), 0xFFu << ((a & 3) * 8));
}

/* The len bytes at a as one run of plain memory, for DMA. NULL if any of it is a register,
 * unmapped or not contiguous in host memory (the end of a mirror, the DTCM over main RAM, split
 * video memory banks). len is not 0. w: it will be written, so mark its video memory pages as
 * changed. */
u8 *bus_span(int cpu, u32 a, u32 len, BOOL w)
{
    u8 *p0, *p;
    u32 off;
    if (len > 0x00400000u || a + len < a || ((a ^ (a + len - 1)) >> 24)) return NULL;
    if (cpu == HW_ARM9 && a < rt_dtcm_base + 0x4000u && rt_dtcm_base < a + len &&
        !(a >= rt_dtcm_base && a + len <= rt_dtcm_base + 0x4000u))
        return NULL;
    p0 = cpu == HW_ARM9 ? map9(a, FALSE, 1) : map7(a, FALSE, 1);
    if (!p0) return NULL;
    /* Mappings come in pieces of at least 16 KB, so one address in each is checked. */
    for (off = 0x4000u - (a & 0x3FFFu); ; off += 0x4000u) {
        if (off > len - 1) off = len - 1;
        p = cpu == HW_ARM9 ? map9(a + off, FALSE, 1) : map7(a + off, FALSE, 1);
        if (p != p0 + off) return NULL;
        if (off == len - 1) break;
    }
    if (w && (a >> 24) == 0x06 && (u32)(p0 - hw_vram) < VRAM_TOTAL) {
        u32 pg = (u32)(p0 - hw_vram) >> HW_VRAM_PAGE_SHIFT, last = (u32)(p0 + len - 1 - hw_vram) >> HW_VRAM_PAGE_SHIFT;
        for (; pg <= last && pg < HW_VRAM_PAGES; pg++) hw_vram_dirty[pg] = 1;
    }
    return p0;
}

/* ---- device-facing accessors (hw.h) ---- */

u32 hw_read32(int cpu, u32 addr) { return cpu == HW_ARM9 ? bus9_rd32(addr) : bus7_rd32(addr); }
u16 hw_read16(int cpu, u32 addr) { return cpu == HW_ARM9 ? bus9_rd16(addr) : bus7_rd16(addr); }
void hw_write16(int cpu, u32 addr, u16 val)
{
    if (cpu == HW_ARM9) bus9_wr16(addr, val); else bus7_wr16(addr, val);
}

void bus_state(HwState *s)
{
    hw_state_section(s, "memory");
    hw_state_bytes(s, hw_main_ram, HW_MAIN_RAM_SIZE);
    hw_state_bytes(s, hw_palette, sizeof hw_palette);
    hw_state_bytes(s, hw_oam, sizeof hw_oam);
    hw_state_bytes(s, rt_itcm, sizeof rt_itcm);
    hw_state_bytes(s, rt_dtcm, sizeof rt_dtcm);
    hw_state_bytes(s, rt_arm7_wram, sizeof rt_arm7_wram);
    HW_STATE_VAL(s, rt_dtcm_base);
    if (s->loading) RT_DTCM_MOVED();
    if (s->loading) rt_tv_reset(); /* not saved: the tv layer keeps no game state */
}

/* Host memory for the n bytes at a if all of them are in the DTCM or in main RAM, else NULL.
 * Unlike m9_span, it takes any size and alignment. */
RT_SPRITE u8 *rt_plain9(Cpu *c, u32 a, u32 n)
{
    const u32 off = a & 3;
    rt_w32 *p;
    if (n > 0x00400000u - 4) return NULL;
#ifdef RT_MMU
    p = m9_span(c, a, n + off);
#else
    p = n <= 0x4000u - 4 ? m9_span(c, a, n + off) : rt_span9(a, n + off);
#endif
    return p ? (u8 *)(void *)p + off : NULL;
}

/* The parts of m9_span and m7_span (rt.h) that are not inline. */
RT_HOT rt_w32 *rt_span9(u32 a, u32 n)
{
    u32 o;
    a &= ~3u;
    o = a - rt_dtcm_base;
    /* main RAM without its mirrors, if none of the run is in the DTCM */
    if (a - 0x02000000u <= 0x00400000u - n && o + (n - 1) >= 0x3FFFu + n)
        return (rt_w32 *)(void *)(hw_main_ram + (a - 0x02000000u));
    return (rt_w32 *)0;
}
RT_HOT rt_w32 *rt_span7(u32 a, u32 n)
{
    u8 *p;
    a &= ~3u;
    if ((a >> 24) == 3) {
        if ((a & 0x3FFF) > 0x4000u - n) return (rt_w32 *)0; /* must stay within a 16 KB block */
        if (a & 0x00800000u) p = rt_arm7_wram + (a & 0xFFFF);
        else if (!(p = vram_shared_wram_ptr(HW_ARM7, a))) p = rt_arm7_wram + (a & 0xFFFF);
        return (rt_w32 *)(void *)p;
    }
    if ((a >> 24) == 2 && (a & 0x3FFFFF) <= 0x400000u - n)
        return (rt_w32 *)(void *)(hw_main_ram + (a & 0x3FFFFF));
    return (rt_w32 *)0;
}

u32 rt_ldm7(Cpu *c, u32 a, u32 mask)
{
    u32 pc = 0, v;
    int i;
    for (i = 0; i < 16; i++) {
        if (!(mask >> i & 1)) continue;
        v = m7_rd32(c, a);
        if (i == 15) pc = v;
        else c->r[i] = v;
        a += 4;
    }
    return pc;
}
void rt_stm7(Cpu *c, u32 a, u32 mask, u32 pc)
{
    int i;
    for (i = 0; i < 16; i++) {
        if (!(mask >> i & 1)) continue;
        m7_wr32(c, a, i == 15 ? pc : c->r[i]);
        a += 4;
    }
}

/* For a block transfer outside the stack and main RAM, such as copies to video memory. If the
 * first and last words are in the same run of host memory, the rest is too. Returns that run, or
 * NULL if the transfer has to go word by word. */
RT_LATE static u8 *block9(u32 a, u32 mask, BOOL w, u32 *words)
{
    u32 n = 0, m;
    u8 *p0, *p1;
    for (m = mask; m; m &= m - 1) n++;
    *words = n;
    a &= ~3u;
    if (!n || (a >> 24) == 4 || ((a + 4 * (n - 1)) >> 24) == 4) return NULL;
    p0 = map9(a, w, 4);
    if (!p0) return NULL;
    p1 = map9(a + 4 * (n - 1), w, 4);
    return p1 == p0 + 4 * (n - 1) ? p0 : NULL;
}

RT_LATE u32 rt_ldm9(Cpu *c, u32 a, u32 mask)
{
    u32 pc = 0, v, n;
    int i;
    u8 *p = block9(a, mask, FALSE, &n);
    if (p) {
        for (i = 0; i < 16; i++) {
            if (!(mask >> i & 1)) continue;
            memcpy(&v, p, 4); /* not ld32, whose inlining in the hot readers depends on its uses */
            if (i == 15) pc = v;
            else c->r[i] = v;
            p += 4;
        }
        return pc;
    }
    for (i = 0; i < 16; i++) {
        if (!(mask >> i & 1)) continue;
        v = m9_rd32(c, a);
        if (i == 15) pc = v;
        else c->r[i] = v;
        a += 4;
    }
    return pc;
}

RT_LATE void rt_stm9(Cpu *c, u32 a, u32 mask, u32 pc)
{
    int i;
    u32 n;
    u8 *p = block9(a, mask, TRUE, &n);
    if (p) {
        for (i = 0; i < 16; i++) {
            if (!(mask >> i & 1)) continue;
            n = i == 15 ? pc : c->r[i];
            memcpy(p, &n, 4);
            p += 4;
        }
        return;
    }
    for (i = 0; i < 16; i++) {
        if (!(mask >> i & 1)) continue;
        m9_wr32(c, a, i == 15 ? pc : c->r[i]);
        a += 4;
    }
}

#ifdef RT_SMALL
/* The single copy of each memory access that translated code calls (rt.h). */
#ifdef RT_MMU
/* Main RAM, with the DTCM over it, is mapped at its DS addresses (port/dc/dc_mmu.c). */
#define X9_WIN(a, ld) if (RT_WIN9(a)) return ld
#define X9_WIN_ST(a, st) if (RT_WIN9(a)) { st; return; }
#else
/* The first 4 MB of main RAM (not its mirrors) are tested first, with one compare. The DTCM is
 * never there (rt_dtcm_check). Then come the DTCM, which holds the ARM9's stack, and the rest. */
#define X9_WIN(a, ld) if ((a) - 0x02000000u < 0x00400000u) return ld
#define X9_WIN_ST(a, st) if ((a) - 0x02000000u < 0x00400000u) { st; return; }
#undef RT_WIN9_PTR
#define RT_WIN9_PTR(a) (hw_main_ram + ((a) - 0x02000000u))
void rt_dtcm_check(void)
{
    if (rt_dtcm_base < 0x02400000u && rt_dtcm_base + 0x4000u > 0x02000000u)
        rt_fatal("DTCM at %08X, over main RAM's first 4 MB (bus.c X9_WIN)", rt_dtcm_base);
}
#endif
RT_HOT u32 rt_x9_rd32(u32 a)
{
    X9_WIN(a, RT_LD32(RT_WIN9_PTR(a & ~3u)));
    if (a - rt_dtcm_base < 0x4000u) return RT_LD32(rt_dtcm + ((a - rt_dtcm_base) & ~3u));
    return rt_in9_rd32(a);
}
/* LDR. The unaligned case and the slow path are tail calls, so the aligned load, the most
 * frequent call of the translated code, does not have to save any register. */
static u32 __attribute__((noinline)) rd32r9_unaligned(u32 a) { return rt_rorv(rt_x9_rd32(a), (a & 3) * 8); }
static u32 __attribute__((noinline)) rd32r7_unaligned(u32 a) { return rt_rorv(rt_x7_rd32(a), (a & 3) * 8); }
RT_HOT u32 rt_x9_rd32r(u32 a)
{
    if (RT_UNLIKELY(a & 3)) return rd32r9_unaligned(a);
    X9_WIN(a, RT_LD32(RT_WIN9_PTR(a)));
    if (a - rt_dtcm_base < 0x4000u) return RT_LD32(rt_dtcm + (a - rt_dtcm_base));
    return rt_in9_rd32(a);
}
RT_HOT u32 rt_x9_rd16u(u32 a)
{
    X9_WIN(a, RT_LD16(RT_WIN9_PTR(a & ~1u)));
    if (a - rt_dtcm_base < 0x4000u) return RT_LD16(rt_dtcm + ((a - rt_dtcm_base) & ~1u));
    return rt_in9_rd16u(a);
}
RT_HOT u32 rt_x9_rd8(u32 a)
{
    X9_WIN(a, *RT_WIN9_PTR(a));
    if (a - rt_dtcm_base < 0x4000u) return rt_dtcm[a - rt_dtcm_base];
    return rt_in9_rd8(a);
}
RT_HOT void rt_x9_wr32(u32 a, u32 v)
{
    X9_WIN_ST(a, RT_ST32(RT_WIN9_PTR(a & ~3u), v));
    if (a - rt_dtcm_base < 0x4000u) { RT_ST32(rt_dtcm + ((a - rt_dtcm_base) & ~3u), v); return; }
    /* GXFIFO, which MI_CpuSend32 writes display lists to, and the geometry command ports after
     * it go straight to the geometry engine, as io_write32 would send them. */
    if (a - 0x04000400u < 0x200u) { gpu3d_write32(a, v, 0xFFFFFFFFu); return; }
    rt_in9_wr32(a, v);
}
RT_HOT void rt_x9_wr16(u32 a, u32 v)
{
    X9_WIN_ST(a, RT_ST16(RT_WIN9_PTR(a & ~1u), (u16)v));
    if (a - rt_dtcm_base < 0x4000u) { RT_ST16(rt_dtcm + ((a - rt_dtcm_base) & ~1u), (u16)v); return; }
    rt_in9_wr16(a, v);
}
RT_HOT void rt_x9_wr8(u32 a, u32 v)
{
    X9_WIN_ST(a, *RT_WIN9_PTR(a) = (u8)v);
    if (a - rt_dtcm_base < 0x4000u) { rt_dtcm[a - rt_dtcm_base] = (u8)v; return; }
    rt_in9_wr8(a, v);
}
/* The ARM7's code, data and stack are in WRAM: its own 64 KB, mirrored from 0x03800000, and
 * below that the shared WRAM as WRAMCNT maps it. The same mapping as map7, without the calls. */
static inline u8 *wram7(u32 a)
{
    if (a & 0x00800000u) return rt_arm7_wram + (a & 0xFFFF);
    switch (hw_wramcnt & 3) {
    case 0: return rt_arm7_wram + (a & 0xFFFF);
    case 1: return hw_shared_wram + (a & 0x3FFF);
    case 2: return hw_shared_wram + 0x4000 + (a & 0x3FFF);
    default: return hw_shared_wram + (a & 0x7FFF);
    }
}
RT_HOT u32 rt_x7_rd32(u32 a)
{
    if ((a >> 24) == 3) return RT_LD32(wram7(a & ~3u));
    return rt_in7_rd32(a);
}
RT_HOT u32 rt_x7_rd32r(u32 a)
{
    if (RT_UNLIKELY(a & 3)) return rd32r7_unaligned(a);
    if ((a >> 24) == 3) return RT_LD32(wram7(a));
    return rt_in7_rd32(a);
}
RT_HOT u32 rt_x7_rd16u(u32 a)
{
    if ((a >> 24) == 3) {
        u32 v = RT_LD16(wram7(a & ~1u));
        return (a & 1) ? rt_rorv(v, 8) : v; /* ARM7: misaligned LDRH rotates */
    }
    return rt_in7_rd16u(a);
}
RT_HOT u32 rt_x7_rd8(u32 a)
{
    if ((a >> 24) == 3) return *wram7(a);
    return rt_in7_rd8(a);
}
RT_HOT void rt_x7_wr32(u32 a, u32 v)
{
    if ((a >> 24) == 3) { RT_ST32(wram7(a & ~3u), v); return; }
    rt_in7_wr32(a, v);
}
RT_HOT void rt_x7_wr16(u32 a, u32 v)
{
    if ((a >> 24) == 3) { RT_ST16(wram7(a & ~1u), (u16)v); return; }
    rt_in7_wr16(a, v);
}
RT_HOT void rt_x7_wr8(u32 a, u32 v)
{
    if ((a >> 24) == 3) { *wram7(a) = (u8)v; return; }
    rt_in7_wr8(a, v);
}
#endif
