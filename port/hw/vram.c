/*
 * VRAM banks: VRAMCNT_A-I (0x04000240-0x04000249) and WRAMCNT (0x04000247).
 *
 * Each view of VRAM is a table of 16 KB pages, rebuilt when a control register changes. Where banks
 * overlap, the first in A-I order wins. F, G, H and I also have mirrors, which only fill pages
 * nothing else maps.
 */

#include "hw.h"
#include "state.h"

#include <string.h>

#ifdef __GNUC__
#define VRAM_ALIGNED __attribute__((aligned(32))) /* read a word at a time (bus.c) */
#else
#define VRAM_ALIGNED
#endif
VRAM_ALIGNED u8 hw_vram[VRAM_TOTAL];
VRAM_ALIGNED u8 hw_shared_wram[0x8000];
u8 hw_vram_dirty[HW_VRAM_PAGES]; /* for the Dreamcast backend and the PC hardware renderer */
u32 hw_vram_map_gen;

#define PG_SHIFT 14
#define PG_SIZE (1u << PG_SHIFT)
#define PG_MASK (PG_SIZE - 1)

enum { BANK_A, BANK_B, BANK_C, BANK_D, BANK_E, BANK_F, BANK_G, BANK_H, BANK_I, NUM_BANKS };

static const u32 kBankOfs[NUM_BANKS] = {
    VRAM_A_OFS, VRAM_B_OFS, VRAM_C_OFS, VRAM_D_OFS, VRAM_E_OFS,
    VRAM_F_OFS, VRAM_G_OFS, VRAM_H_OFS, VRAM_I_OFS,
};
/* Bank size in 16 KB pages. */
static const int kBankPages[NUM_BANKS] = { 8, 8, 8, 8, 4, 1, 1, 2, 1 };
/* Implemented bits of each VRAMCNT register. */
static const u8 kCntMask[NUM_BANKS] = { 0x9B, 0x9B, 0x9F, 0x9F, 0x87, 0x9F, 0x9F, 0x83, 0x83 };

#define LCDC_PAGES (VRAM_TOTAL >> PG_SHIFT) /* 41 */

static u8 s_vramcnt[NUM_BANKS];
u8 hw_wramcnt; /* WRAMCNT */

static u8 *s_abg[32];     /* engine A BG, 512 KB */
static u8 *s_bbg[8];      /* engine B BG, 128 KB */
static u8 *s_aobj[16];    /* engine A OBJ, 256 KB */
static u8 *s_bobj[8];     /* engine B OBJ, 128 KB */
static u8 *s_lcdc[LCDC_PAGES];
static u8 *s_arm7[16];    /* ARM7 0x06000000, 256 KB */
static u8 *s_tex[32];     /* texture slots 0-3 */
static u8 *s_texpal[8];   /* texture palette slots 0-5 (16 KB each) */
static u8 *s_bgext[2][2]; /* BG ext palette slots 0-3 (two per page) */
static u8 *s_objext[2][1]; /* OBJ ext palette (8 KB) per engine */

/* Maps `count` pages of `bank` into table[first...]; pages beyond the bank size mirror it.
 * A page that is already mapped keeps its first owner. */
static void MapPages(u8 **table, int tablePages, int first, int bank, int count) {
    int k;
    for (k = 0; k < count; k++) {
        int p = first + k;
        if (p < 0 || p >= tablePages) {
            continue;
        }
        if (table[p] == NULL) {
            table[p] = hw_vram + kBankOfs[bank] + ((u32)(k % kBankPages[bank]) << PG_SHIFT);
        }
    }
}

#define MAP(table, first, bank, count) MapPages(table, (int)(sizeof(table) / sizeof(table[0])), first, bank, count)

/* Applies one bank's mapping. Pass 0 = direct mappings, pass 1 = mirrors. */
static void MapBank(int bank, int pass) {
    u8 cnt = s_vramcnt[bank];
    int ofs = (cnt >> 3) & 3;
    int mst;
    int fgPage;

    if (!(cnt & 0x80)) {
        return;
    }
    switch (bank) {
    case BANK_A:
    case BANK_B:
        if (pass) {
            return;
        }
        mst = cnt & 3;
        switch (mst) {
        case 0: MAP(s_lcdc, (int)(kBankOfs[bank] >> PG_SHIFT), bank, 8); break;
        case 1: MAP(s_abg, ofs * 8, bank, 8); break;
        case 2: MAP(s_aobj, (ofs & 1) * 8, bank, 8); break;
        case 3: MAP(s_tex, ofs * 8, bank, 8); break;
        }
        break;
    case BANK_C:
    case BANK_D:
        if (pass) {
            return;
        }
        mst = cnt & 7;
        switch (mst) {
        case 0: MAP(s_lcdc, (int)(kBankOfs[bank] >> PG_SHIFT), bank, 8); break;
        case 1: MAP(s_abg, ofs * 8, bank, 8); break;
        case 2: MAP(s_arm7, (ofs & 1) * 8, bank, 8); break;
        case 3: MAP(s_tex, ofs * 8, bank, 8); break;
        case 4:
            if (bank == BANK_C) {
                MAP(s_bbg, 0, bank, 8);
            } else {
                MAP(s_bobj, 0, bank, 8);
            }
            break;
        }
        break;
    case BANK_E:
        if (pass) {
            return;
        }
        mst = cnt & 7;
        switch (mst) {
        case 0: MAP(s_lcdc, (int)(kBankOfs[bank] >> PG_SHIFT), bank, 4); break;
        case 1: MAP(s_abg, 0, bank, 4); break;
        case 2: MAP(s_aobj, 0, bank, 4); break;
        case 3: MAP(s_texpal, 0, bank, 4); break;
        case 4: MAP(s_bgext[0], 0, bank, 2); break; /* first 32 KB */
        }
        break;
    case BANK_F:
    case BANK_G:
        mst = cnt & 7;
        fgPage = (ofs & 1) + (ofs >> 1) * 4; /* 0x4000 * OFS.0 + 0x10000 * OFS.1 */
        switch (mst) {
        case 0:
            if (!pass) MAP(s_lcdc, (int)(kBankOfs[bank] >> PG_SHIFT), bank, 1);
            break;
        case 1:
            MAP(s_abg, fgPage + (pass ? 2 : 0), bank, 1);
            break;
        case 2:
            MAP(s_aobj, fgPage + (pass ? 2 : 0), bank, 1);
            break;
        case 3:
            if (!pass) MAP(s_texpal, fgPage, bank, 1);
            break;
        case 4:
            if (!pass) MAP(s_bgext[0], ofs & 1, bank, 1);
            break;
        case 5:
            if (!pass) MAP(s_objext[0], 0, bank, 1);
            break;
        }
        break;
    case BANK_H:
        mst = cnt & 3;
        switch (mst) {
        case 0:
            if (!pass) MAP(s_lcdc, (int)(kBankOfs[bank] >> PG_SHIFT), bank, 2);
            break;
        case 1:
            MAP(s_bbg, pass ? 4 : 0, bank, 2);
            break;
        case 2:
            if (!pass) MAP(s_bgext[1], 0, bank, 2);
            break;
        }
        break;
    case BANK_I:
        mst = cnt & 3;
        switch (mst) {
        case 0:
            if (!pass) MAP(s_lcdc, (int)(kBankOfs[bank] >> PG_SHIFT), bank, 1);
            break;
        case 1:
            if (!pass) {
                MAP(s_bbg, 2, bank, 1);
            } else {
                MAP(s_bbg, 3, bank, 1);
                MAP(s_bbg, 6, bank, 2);
            }
            break;
        case 2:
            if (!pass) {
                MAP(s_bobj, 0, bank, 1);
            } else {
                MAP(s_bobj, 1, bank, 7);
            }
            break;
        case 3:
            if (!pass) MAP(s_objext[1], 0, bank, 1);
            break;
        }
        break;
    }
}

static void Remap(void) {
    int pass, b;
    memset(s_abg, 0, sizeof(s_abg));
    memset(s_bbg, 0, sizeof(s_bbg));
    memset(s_aobj, 0, sizeof(s_aobj));
    memset(s_bobj, 0, sizeof(s_bobj));
    memset(s_lcdc, 0, sizeof(s_lcdc));
    memset(s_arm7, 0, sizeof(s_arm7));
    memset(s_tex, 0, sizeof(s_tex));
    memset(s_texpal, 0, sizeof(s_texpal));
    memset(s_bgext, 0, sizeof(s_bgext));
    memset(s_objext, 0, sizeof(s_objext));
    for (pass = 0; pass < 2; pass++) {
        for (b = 0; b < NUM_BANKS; b++) {
            MapBank(b, pass);
        }
    }
}

void vram_reset(void) {
    memset(hw_vram, 0, sizeof(hw_vram));
    memset(hw_shared_wram, 0, sizeof(hw_shared_wram));
    memset(s_vramcnt, 0, sizeof(s_vramcnt));
    /* The boot firmware leaves all shared WRAM on the ARM7. */
    hw_wramcnt = 3;
    Remap();
    hw_vram_map_gen++;
}

/* Register byte at 0x04000240 + i, i = 0..11. */
static u8 RegByte(int i) {
    if (i < 7) {
        return s_vramcnt[i];
    }
    switch (i) {
    case 7: return hw_wramcnt;
    case 8: return s_vramcnt[BANK_H];
    case 9: return s_vramcnt[BANK_I];
    default: return 0;
    }
}

u32 vram_read32(u32 addr) {
    u32 base = (addr & ~3u) - 0x04000240u;
    u32 v = 0;
    int i;
    if (base > 8) {
        return 0;
    }
    for (i = 0; i < 4; i++) {
        v |= (u32)RegByte((int)base + i) << (i * 8);
    }
    return v;
}

void vram_write32(u32 addr, u32 val, u32 mask) {
    u32 base = (addr & ~3u) - 0x04000240u;
    int i, changed = 0;
    if (base > 8) {
        return;
    }
    for (i = 0; i < 4; i++) {
        int r = (int)base + i;
        u8 b;
        if (!((mask >> (i * 8)) & 0xFF)) {
            continue;
        }
        b = (u8)(val >> (i * 8));
        if (r < 7) {
            b &= kCntMask[r];
            if (s_vramcnt[r] != b) {
                s_vramcnt[r] = b;
                changed = 1;
            }
        } else if (r == 7) {
            hw_wramcnt = b & 3;
        } else if (r == 8 || r == 9) {
            int bank = r == 8 ? BANK_H : BANK_I;
            b &= kCntMask[bank];
            if (s_vramcnt[bank] != b) {
                s_vramcnt[bank] = b;
                changed = 1;
            }
        }
    }
    if (changed) {
        Remap();
    }
}

static u8 *Lookup(u8 *const *table, int tablePages, u32 offset) {
    u32 p = offset >> PG_SHIFT;
    u8 *base;
    if (p >= (u32)tablePages) {
        return NULL;
    }
    base = table[p];
    return base ? base + (offset & PG_MASK) : NULL;
}

#define LOOKUP(table, offset) Lookup(table, (int)(sizeof(table) / sizeof(table[0])), offset)

u8 *vram_cpu_ptr(int cpu, u32 addr) {
    u32 a = addr & 0x00FFFFFF;
    if (cpu == HW_ARM7) {
        return LOOKUP(s_arm7, a & 0x3FFFF);
    }
    switch (a >> 21) {
    case 0: return LOOKUP(s_abg, a & 0x7FFFF);
    case 1: return LOOKUP(s_bbg, a & 0x1FFFF);
    case 2: return LOOKUP(s_aobj, a & 0x3FFFF);
    case 3: return LOOKUP(s_bobj, a & 0x1FFFF);
    default: return LOOKUP(s_lcdc, (a - 0x800000) & 0xFFFFF);
    }
}

u8 *vram_bg_ptr(int engine, u32 offset) {
    return engine == 0 ? LOOKUP(s_abg, offset & 0x7FFFF) : LOOKUP(s_bbg, offset & 0x1FFFF);
}

u8 *vram_obj_ptr(int engine, u32 offset) {
    return engine == 0 ? LOOKUP(s_aobj, offset & 0x3FFFF) : LOOKUP(s_bobj, offset & 0x1FFFF);
}

u8 *vram_bg_extpal_ptr(int engine, u32 offset) {
    return LOOKUP(s_bgext[engine & 1], offset & 0x7FFF);
}

u8 *vram_obj_extpal_ptr(int engine, u32 offset) {
    u8 *base = s_objext[engine & 1][0];
    return base ? base + (offset & 0x1FFF) : NULL;
}

u8 *vram_tex_ptr(u32 offset) {
    return LOOKUP(s_tex, offset & 0x7FFFF);
}

u8 *vram_texpal_ptr(u32 offset) {
    offset &= 0x1FFFF;
    if (offset >= 6 * PG_SIZE) {
        return NULL;
    }
    return LOOKUP(s_texpal, offset);
}

u8 *vram_lcdc_ptr(u32 offset) {
    return LOOKUP(s_lcdc, offset);
}

u8 *vram_shared_wram_ptr(int cpu, u32 addr) {
    u32 o;
    if (cpu == HW_ARM7) {
        if (addr & 0x00800000) {
            return NULL; /* 0x03800000+: ARM7's own WRAM */
        }
        switch (hw_wramcnt & 3) {
        case 0: return NULL;
        case 1: o = addr & 0x3FFF; break;
        case 2: o = 0x4000 | (addr & 0x3FFF); break;
        default: o = addr & 0x7FFF; break;
        }
    } else {
        switch (hw_wramcnt & 3) {
        case 0: o = addr & 0x7FFF; break;
        case 1: o = 0x4000 | (addr & 0x3FFF); break;
        case 2: o = addr & 0x3FFF; break;
        default: return NULL;
        }
    }
    return hw_shared_wram + o;
}

void vram_state(HwState *s) {
    hw_state_section(s, "vram");
    hw_state_bytes(s, hw_vram, sizeof(hw_vram));
    hw_state_bytes(s, hw_shared_wram, sizeof(hw_shared_wram));
    hw_state_bytes(s, s_vramcnt, sizeof(s_vramcnt));
    HW_STATE_VAL(s, hw_wramcnt);
    if (s->loading) Remap(); /* the page tables are host pointers: rebuilt, never stored */
    if (s->loading) {
        memset(hw_vram_dirty, 1, sizeof hw_vram_dirty);
        hw_vram_map_gen++;
    }
}
