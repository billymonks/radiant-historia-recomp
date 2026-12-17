/*
 * RT_MMU: maps the DS's main RAM at its own addresses, so ARM9 code can use plain loads and stores
 * (rt.h, m9_*).
 *
 * 0x02000000-0x02FFFFFF maps to hw_main_ram in 1 MB pages, with smaller ones around the DTCM, which
 * lies over it. That takes about 46 of the 64 UTLB entries, all fixed. rt_dtcm is 16 KB aligned so
 * both of its addresses use the same cache lines.
 *
 * RT_DIRECT9: accesses have no range test (rt.h, g9_*). One that hits a register, video memory, the
 * ITCM or a misaligned address faults, and the handler here finishes it. That is slow, so known
 * ones are listed in game_data/io_sites.txt and use the accessors. RH_MMULOG=1 prints any others.
 */
#include <kos.h>
#include <arch/mmu.h>
#include <malloc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "rt.h"

#ifdef RT_MMU

#define WIN_BASE 0x02000000u
#define WIN_SIZE 0x01000000u

static int sEntries;

static u32 phys_of(const void *p) {
    return (u32)(uintptr_t)p & 0x1FFFFFFFu;
}

static void map_page(u32 virt, u32 phys, page_size_t size) {
    if (mmu_page_map_static(virt, phys, size, MMU_KERNEL_RDWR, true) != 0) {
        printf("[rhdc] mmu: cannot map %08lx\n", (unsigned long)virt);
        abort();
    }
    sEntries++;
}

/* TRUE if [a, a + n) overlaps the DTCM at d. */
static int over_dtcm(u32 a, u32 n, u32 d) {
    return a < d + 0x4000u && d < a + n;
}

void rt_mmu_map(void) {
    u32 ram = phys_of(hw_main_ram), dtcm = phys_of(rt_dtcm), d = rt_dtcm_base;
    int inWin = d >= WIN_BASE && d + 0x4000u <= WIN_BASE + WIN_SIZE;
    u32 m, k, j;
    int old = irq_disable();

    /* drop all entries, then make the store queue ones and ours again */
    mmu_shutdown_basic();
    mmu_init_basic();
    sEntries = 0;
    for (m = 0; m < WIN_SIZE >> 20; m++) {
        u32 v = WIN_BASE + (m << 20), p = ram + ((m & 3) << 20);
        if (!inWin || !over_dtcm(v, 1u << 20, d)) {
            map_page(v, p, PAGE_SIZE_1M);
            continue;
        }
        for (k = 0; k < 16; k++) {
            u32 v2 = v + (k << 16), p2 = p + (k << 16);
            if (!over_dtcm(v2, 1u << 16, d)) {
                map_page(v2, p2, PAGE_SIZE_64K);
                continue;
            }
            for (j = 0; j < 16; j++) {
                u32 v3 = v2 + (j << 12);
                map_page(v3, v3 - d < 0x4000u ? dtcm + (v3 - d) : p2 + (j << 12), PAGE_SIZE_4K);
            }
        }
    }
    irq_restore(old);
    if (inWin && (d & 0x3FFF))
        printf("[rhdc] mmu: DTCM at %08lx is not 16 KB aligned: its cache lines differ\n", (unsigned long)d);
}

#ifdef RT_DIRECT9
/* The access that mmu_fault decoded for mmu_access. */
static struct {
    u32 addr, resume, sr, pc;
    s16 size; /* 1, 2, 4 */
    s16 reg; /* register loaded or stored */
    u32 value;
    BOOL write;
} sFault;
u32 rt_mmu_faults; /* since the start */
static BOOL sTested; /* the two test accesses below are done */
void mmu_thunk(void);

/* Saves what a call may change, calls mmu_access(registers) and continues after the instruction
 * with an RTE, which needs no register for the return address. SPC and SSR are set with
 * exceptions blocked (SR.BL). The resume address and status are in the two words below the saved
 * registers. */
__asm__(
    "    .text\n"
    "    .align 2\n"
    "    .global _mmu_thunk\n"
    "_mmu_thunk:\n"
    "    sts.l   pr, @-r15\n"
    "    sts.l   mach, @-r15\n"
    "    sts.l   macl, @-r15\n"
    "    sts.l   fpul, @-r15\n"
    "    mov.l   r14, @-r15\n"
    "    mov.l   r13, @-r15\n"
    "    mov.l   r12, @-r15\n"
    "    mov.l   r11, @-r15\n"
    "    mov.l   r10, @-r15\n"
    "    mov.l   r9, @-r15\n"
    "    mov.l   r8, @-r15\n"
    "    mov.l   r7, @-r15\n"
    "    mov.l   r6, @-r15\n"
    "    mov.l   r5, @-r15\n"
    "    mov.l   r4, @-r15\n"
    "    mov.l   r3, @-r15\n"
    "    mov.l   r2, @-r15\n"
    "    mov.l   r1, @-r15\n"
    "    mov.l   r0, @-r15\n"
    "    add     #-8, r15\n"
    "    mov.l   1f, r0\n"
    "    jsr     @r0\n"
    "    mov     r15, r4\n"
    "    mov.l   2f, r1\n"
    "    stc     sr, r0\n"
    "    or      r1, r0\n"
    "    ldc     r0, sr\n"
    "    nop\n"
    "    ldc.l   @r15+, spc\n"
    "    ldc.l   @r15+, ssr\n"
    "    mov.l   @r15+, r0\n"
    "    mov.l   @r15+, r1\n"
    "    mov.l   @r15+, r2\n"
    "    mov.l   @r15+, r3\n"
    "    mov.l   @r15+, r4\n"
    "    mov.l   @r15+, r5\n"
    "    mov.l   @r15+, r6\n"
    "    mov.l   @r15+, r7\n"
    "    mov.l   @r15+, r8\n"
    "    mov.l   @r15+, r9\n"
    "    mov.l   @r15+, r10\n"
    "    mov.l   @r15+, r11\n"
    "    mov.l   @r15+, r12\n"
    "    mov.l   @r15+, r13\n"
    "    mov.l   @r15+, r14\n"
    "    lds.l   @r15+, fpul\n"
    "    lds.l   @r15+, macl\n"
    "    lds.l   @r15+, mach\n"
    "    lds.l   @r15+, pr\n"
    "    rte\n"
    "    nop\n"
    "    .align 2\n"
    "1:  .long   _mmu_access\n"
    "2:  .long   0x10000000\n");

__attribute__((used)) void mmu_access(u32 *w) {
    u32 a = sFault.addr, v;
    s16 reg = sFault.reg, size = sFault.size;
    u32 *r = w + 2;
    w[0] = sFault.resume;
    w[1] = sFault.sr;
    rt_mmu_faults++;
    {
        static int log = -1;
        static u32 seen[64], n;
        if (log < 0 && sTested) log = getenv("RH_MMULOG") != NULL;
        if (log > 0 && n < 64) {
            u32 i;
            for (i = 0; i < n && seen[i] != sFault.pc; i++) {}
            if (i == n) {
                seen[n++] = sFault.pc;
                printf("[rhdc] mmu: %s of %d at %08lx by %08lx (lr %08lx)\n", sFault.write ? "store" : "load", size,
                       (unsigned long)a, (unsigned long)sFault.pc, (unsigned long)rt_cpu9.r[14]);
            }
        }
    }
    if (sFault.write) {
        v = sFault.value;
        if (size == 4) rt_x9_wr32(a, v);
        else if (size == 2) rt_x9_wr16(a, v);
        else rt_x9_wr8(a, v);
        return;
    }
    /* sign-extended, as the SH-4 loads */
    if (size == 4) v = rt_x9_rd32r(a);
    else if (size == 2) v = (u32)(s32)(s16)rt_x9_rd16u(a);
    else v = (u32)(s32)(s8)rt_x9_rd8(a);
    if (reg < 15) r[reg] = v;
}

/* Decodes the load or store `op` into address, size and register, and applies its change to
 * the address register. Returns FALSE if it is neither. */
static BOOL fault_decode(u32 op, irq_context_t *x) {
    u32 n = (op >> 8) & 15, m = (op >> 4) & 15, d = op & 15;
    uint32_t *r = x->r;
    sFault.write = FALSE;
    switch (op >> 12) {
    case 0x0: /* @(R0,Rn) */
        if (d >= 4 && d <= 6) { sFault.write = TRUE; sFault.size = 1 << (d - 4); sFault.addr = r[0] + r[n]; sFault.reg = m; }
        else if (d >= 12 && d <= 14) { sFault.size = 1 << (d - 12); sFault.addr = r[0] + r[m]; sFault.reg = n; }
        else return FALSE;
        break;
    case 0x1: sFault.write = TRUE; sFault.size = 4; sFault.addr = r[n] + d * 4; sFault.reg = m; break;
    case 0x2:
        sFault.write = TRUE;
        sFault.reg = m;
        sFault.value = r[m]; /* read before a pre-decrement changes the same register */
        if (d <= 2) { sFault.size = 1 << d; sFault.addr = r[n]; }
        else if (d >= 4 && d <= 6) { sFault.size = 1 << (d - 4); r[n] -= (u32)sFault.size; sFault.addr = r[n]; }
        else return FALSE;
        return TRUE;
    case 0x5: sFault.size = 4; sFault.addr = r[m] + d * 4; sFault.reg = n; break;
    case 0x6:
        sFault.reg = n;
        if (d <= 2) { sFault.size = 1 << d; sFault.addr = r[m]; }
        else if (d >= 4 && d <= 6) { sFault.size = 1 << (d - 4); sFault.addr = r[m]; r[m] += (u32)sFault.size; }
        else return FALSE;
        break;
    case 0x8: /* @(disp,Rm) with R0 */
        if (n > 1 && n != 4 && n != 5) return FALSE;
        sFault.write = n <= 1;
        sFault.size = (n & 1) ? 2 : 1;
        sFault.addr = r[m] + d * (u32)sFault.size;
        sFault.reg = 0;
        break;
    default: return FALSE;
    }
    sFault.value = r[sFault.reg];
    return TRUE;
}

/* Finds where a branch with a delay slot goes, and sets PR if it is a call. Returns FALSE
 * if `op` is not one. */
static BOOL fault_branch(u32 op, u32 pc, irq_context_t *x, u32 *to) {
    u32 n = (op >> 8) & 15;
    s32 d8 = (s32)(s8)op * 2, d12 = ((s32)(op << 20) >> 20) * 2;
    if ((op & 0xFF00) == 0x8D00) *to = (x->sr & 1) ? pc + 4 + (u32)d8 : pc + 4; /* bt/s */
    else if ((op & 0xFF00) == 0x8F00) *to = (x->sr & 1) ? pc + 4 : pc + 4 + (u32)d8; /* bf/s */
    else if ((op & 0xF000) == 0xA000) *to = pc + 4 + (u32)d12; /* bra */
    else if ((op & 0xF000) == 0xB000) { *to = pc + 4 + (u32)d12; x->pr = pc + 4; } /* bsr */
    else if ((op & 0xF0FF) == 0x0023) *to = pc + 4 + x->r[n]; /* braf */
    else if ((op & 0xF0FF) == 0x0003) { *to = pc + 4 + x->r[n]; x->pr = pc + 4; } /* bsrf */
    else if ((op & 0xF0FF) == 0x402B) *to = x->r[n]; /* jmp */
    else if ((op & 0xF0FF) == 0x400B) { *to = x->r[n]; x->pr = pc + 4; } /* jsr */
    else if (op == 0x000B) *to = x->pr; /* rts */
    else return FALSE;
    return TRUE;
}

static void mmu_fault(irq_t code, irq_context_t *x, void *data) {
    u32 pc = x->pc, at = pc, to = pc + 2;
    (void)data;
    if (fault_branch(*(const u16 *)pc, pc, x, &to)) at = pc + 2;
    if (!fault_decode(*(const u16 *)at, x) || sFault.addr >= 0x80000000u) {
        printf("[rhdc] mmu: exception %03x at %08lx (%04x), address %08lx\n", (unsigned)code, (unsigned long)at,
               *(const u16 *)at, (unsigned long)*(volatile u32 *)0xFF00000C);
        abort();
    }
    sFault.pc = at;
    sFault.resume = to;
    sFault.sr = x->sr;
    x->pc = (u32)(uintptr_t)mmu_thunk;
}
#endif /* RT_DIRECT9 */

void rt_mmu_init(void) {
    hw_main_ram = (u8 *)memalign(1u << 20, HW_MAIN_RAM_SIZE);
    if (!hw_main_ram) {
        printf("[rhdc] mmu: no room for main RAM\n");
        abort();
    }
    memset(hw_main_ram, 0, HW_MAIN_RAM_SIZE);
    rt_mmu_map();
#ifdef RT_DIRECT9
    irq_set_handler(EXC_DTLB_MISS_READ, mmu_fault, NULL);
    irq_set_handler(EXC_DTLB_MISS_WRITE, mmu_fault, NULL);
    irq_set_handler(EXC_DATA_ADDRESS_READ, mmu_fault, NULL);
    irq_set_handler(EXC_DATA_ADDRESS_WRITE, mmu_fault, NULL);
#endif
    printf("[rhdc] mmu: main RAM at %08lx, mapped at its DS addresses (%d TLB entries)\n",
           (unsigned long)phys_of(hw_main_ram), sEntries);
#ifdef RT_DIRECT9
    /* Test accesses that must fault: a load in a delay slot, one outside, and a misaligned
     * one. A machine whose MMU does not raise the exceptions is detected here and not in
     * the middle of the game. */
    {
        u32 v, w;
        RT_ST32(hw_main_ram + 0x100, 0x11223344u);
        __asm__ volatile("mov.l @%1, %0" : "=r"(v) : "r"(0x02000101u) : "memory");
        __asm__ volatile("mov #0, %0\n\tbra 1f\n\tmov.l @%1, %0\n\tmov #1, %0\n1:" : "=&r"(w) : "r"(0x0A000100u) : "memory");
        printf("[rhdc] mmu: %lu faults of 2, misaligned %08lx, unmapped %08lx\n", (unsigned long)rt_mmu_faults,
               (unsigned long)v, (unsigned long)w);
        RT_ST32(hw_main_ram + 0x100, 0);
        sTested = TRUE;
        rt_mmu_faults = 0;
    }
#endif
}

#endif /* RT_MMU */
