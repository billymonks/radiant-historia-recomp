/* Tests for vram.c and gpu2d.c. The core functions are stubs here. */

#include "hw.h"

#include <stdio.h>
#include <string.h>

/* ---- Stubs for the core and the 3D engine ---- */

u8 hw_main_ram[HW_MAIN_RAM_SIZE];
u8 hw_palette[0x800];
u8 hw_oam[0x800];
HwInput hw_input;
int hw_tv_scale = 1;
int hw_interp_event;

void hw_irq_raise(int cpu, int bit) {
    (void)cpu;
    (void)bit;
}

u64 hw_now(void) {
    return 0;
}

u32 hw_read32(int cpu, u32 addr) {
    (void)cpu;
    (void)addr;
    return 0;
}

u16 hw_read16(int cpu, u32 addr) {
    (void)cpu;
    (void)addr;
    return 0;
}

void hw_write16(int cpu, u32 addr, u16 val) {
    (void)cpu;
    (void)addr;
    (void)val;
}

static u16 s_3dColor[256];
static u8 s_3dAlpha[256];

void gpu3d_get_line(int y, u16 *color, u8 *alpha) {
    (void)y;
    memcpy(color, s_3dColor, sizeof(s_3dColor));
    memcpy(alpha, s_3dAlpha, sizeof(s_3dAlpha));
}

/* tv layout: the frame's HW_TV_* bits, and a 3D tv line with a single red pixel at render x
 * = hw_tv_scale (the first of tv pixel 1's). */
static u32 s_tvShown;

u32 gpu3d_tv_shown(void) {
    return s_tvShown;
}

const HwAccel *hw_accel;
u32 gpu3d_serial(void) {
    return 0;
}

void gpu3d_get_tv_line(int y, u16 *color, u8 *alpha) {
    int w = HW_TV_W * hw_tv_scale;
    (void)y;
    memset(color, 0, (size_t)w * sizeof(u16));
    memset(alpha, 0, (size_t)w);
    if (s_tvShown) {
        color[hw_tv_scale] = 0x1F;
        alpha[hw_tv_scale] = 31;
    }
}

/* ---- Helpers ---- */

static int s_fail, s_checks;

#define CHECK(cond) Check((cond), #cond, __LINE__)
#define CHECK_PX(screen, x, y, want) CheckPx((screen), (x), (y), (want), __LINE__)

static void Check(int ok, const char *what, int line) {
    s_checks++;
    if (!ok) {
        s_fail++;
        printf("FAIL line %d: %s\n", line, what);
    }
}

static u16 Px(int screen, int x, int y) {
    return (u16)(gpu2d_framebuffer(screen)[y * 256 + x] & 0x7FFF);
}

static void CheckPx(int screen, int x, int y, u16 want, int line) {
    u16 got = Px(screen, x, y);
    s_checks++;
    if (got != want) {
        s_fail++;
        printf("FAIL line %d: screen %d pixel (%d,%d) = %04X, want %04X\n", line, screen, x, y, got, want);
    }
}

static u16 Rgb(int r, int g, int b) {
    return (u16)(r | (g << 5) | (b << 10));
}

static void Reset(void) {
    vram_reset();
    gpu2d_reset();
    memset(hw_palette, 0, sizeof(hw_palette));
    memset(hw_oam, 0, sizeof(hw_oam));
    memset(s_3dColor, 0, sizeof(s_3dColor));
    memset(s_3dAlpha, 0, sizeof(s_3dAlpha));
}

static void W16(u32 addr, u16 v) {
    u32 sh = (addr & 2) * 8;
    gpu2d_write32(addr & ~3u, (u32)v << sh, 0xFFFFu << sh);
}

static void W32(u32 addr, u32 v) {
    gpu2d_write32(addr, v, 0xFFFFFFFFu);
}

static void VramCnt(int bank, u8 v) {
    static const u32 kAddr[9] = { 0x240, 0x241, 0x242, 0x243, 0x244, 0x245, 0x246, 0x248, 0x249 };
    u32 a = 0x04000000u + kAddr[bank];
    u32 sh = (a & 3) * 8;
    vram_write32(a & ~3u, (u32)v << sh, 0xFFu << sh);
}

static void WramCnt(u8 v) {
    vram_write32(0x04000244, (u32)v << 24, 0xFF000000u);
}

static void V8(u32 addr, u8 v) {
    u8 *p = vram_cpu_ptr(HW_ARM9, addr);
    if (p) {
        *p = v;
    } else {
        printf("unmapped VRAM write %08X\n", (unsigned)addr);
        s_fail++;
    }
}

static void V16(u32 addr, u16 v) {
    V8(addr, (u8)v);
    V8(addr + 1, (u8)(v >> 8));
}

static void Raw16(u32 ofs, u16 v) {
    hw_vram[ofs] = (u8)v;
    hw_vram[ofs + 1] = (u8)(v >> 8);
}

/* index: 0x000 A BG, 0x100 A OBJ, 0x200 B BG, 0x300 B OBJ (in colors). */
static void Pal(u32 index, u16 c) {
    hw_palette[index * 2] = (u8)c;
    hw_palette[index * 2 + 1] = (u8)(c >> 8);
}

static void Obj(int e, int i, u16 a0, u16 a1, u16 a2) {
    u8 *o = hw_oam + e * 0x400 + i * 8;
    o[0] = (u8)a0;
    o[1] = (u8)(a0 >> 8);
    o[2] = (u8)a1;
    o[3] = (u8)(a1 >> 8);
    o[4] = (u8)a2;
    o[5] = (u8)(a2 >> 8);
}

static void RenderFrame(void) {
    int y;
    gpu2d_frame_start();
    for (y = 0; y < 192; y++) {
        gpu2d_render_line(y);
    }
    gpu2d_vblank();
}

/* Fills a 4bpp tile with one color index. */
static void Tile4(u32 addr, int idx) {
    int i;
    for (i = 0; i < 32; i++) {
        V8(addr + (u32)i, (u8)(idx | (idx << 4)));
    }
}

/* ---- Tests ---- */

static void TestVramMapping(void) {
    Reset();
    VramCnt(0, 0x80); /* A: LCDC */
    CHECK(vram_cpu_ptr(HW_ARM9, 0x06800000) == hw_vram + VRAM_A_OFS);
    CHECK(vram_cpu_ptr(HW_ARM9, 0x06810004) == hw_vram + VRAM_A_OFS + 0x10004);
    CHECK(vram_lcdc_ptr(0x1FFFE) == hw_vram + 0x1FFFE);
    CHECK(vram_cpu_ptr(HW_ARM9, 0x06820000) == NULL);
    CHECK(vram_bg_ptr(0, 0) == NULL);

    VramCnt(0, 0x81 | (1 << 3)); /* A: engine A BG at 0x06020000 */
    CHECK(vram_cpu_ptr(HW_ARM9, 0x06800000) == NULL);
    CHECK(vram_cpu_ptr(HW_ARM9, 0x06000000) == NULL);
    CHECK(vram_cpu_ptr(HW_ARM9, 0x06020000) == hw_vram + VRAM_A_OFS);
    CHECK(vram_cpu_ptr(HW_ARM9, 0x060A0010) == hw_vram + VRAM_A_OFS + 0x10); /* 512 KB mirror */
    CHECK(vram_bg_ptr(0, 0x20010) == hw_vram + VRAM_A_OFS + 0x10);

    VramCnt(1, 0x82); /* B: engine A OBJ */
    CHECK(vram_obj_ptr(0, 0x100) == hw_vram + VRAM_B_OFS + 0x100);
    CHECK(vram_cpu_ptr(HW_ARM9, 0x06400100) == hw_vram + VRAM_B_OFS + 0x100);

    VramCnt(2, 0x84); /* C: engine B BG */
    CHECK(vram_bg_ptr(1, 0x1FFFE) == hw_vram + VRAM_C_OFS + 0x1FFFE);
    CHECK(vram_cpu_ptr(HW_ARM9, 0x06200002) == hw_vram + VRAM_C_OFS + 2);

    VramCnt(3, 0x82 | (1 << 3)); /* D: ARM7 slot 1 */
    CHECK(vram_cpu_ptr(HW_ARM7, 0x06020000) == hw_vram + VRAM_D_OFS);
    CHECK(vram_cpu_ptr(HW_ARM7, 0x06000000) == NULL);

    VramCnt(4, 0x84); /* E: engine A BG ext palette */
    CHECK(vram_bg_extpal_ptr(0, 0x6000) == hw_vram + VRAM_E_OFS + 0x6000);

    VramCnt(5, 0x85); /* F: engine A OBJ ext palette */
    CHECK(vram_obj_extpal_ptr(0, 0x10) == hw_vram + VRAM_F_OFS + 0x10);

    VramCnt(6, 0x83 | (1 << 3)); /* G: texture palette slot 1 */
    CHECK(vram_texpal_ptr(0x4000) == hw_vram + VRAM_G_OFS);
    CHECK(vram_texpal_ptr(0x0000) == NULL);

    VramCnt(7, 0x82); /* H: engine B BG ext palette */
    CHECK(vram_bg_extpal_ptr(1, 0x4000) == hw_vram + VRAM_H_OFS + 0x4000);

    VramCnt(8, 0x82); /* I: engine B OBJ, mirrored through the 128 KB region */
    CHECK(vram_obj_ptr(1, 0) == hw_vram + VRAM_I_OFS);
    CHECK(vram_obj_ptr(1, 0x4002) == hw_vram + VRAM_I_OFS + 2);

    CHECK(vram_read32(0x04000240) == (0x89u | (0x82u << 8) | (0x84u << 16) | (0x8Au << 24)));
    CHECK((vram_read32(0x04000248) & 0xFFFF) == (0x82u | (0x82u << 8)));

    VramCnt(0, 0x83 | (2 << 3)); /* A: texture slot 2 */
    CHECK(vram_tex_ptr(0x40000) == hw_vram + VRAM_A_OFS);
    CHECK(vram_bg_ptr(0, 0x20000) == NULL);

    /* Overlap: first bank wins. */
    VramCnt(0, 0x81);
    VramCnt(2, 0x81);
    CHECK(vram_bg_ptr(0, 0) == hw_vram + VRAM_A_OFS);

    /* F at engine A BG slot OFS=1 (0x06004000) with a mirror at +0x8000. */
    VramCnt(0, 0);
    VramCnt(2, 0);
    VramCnt(5, 0x81 | (1 << 3));
    CHECK(vram_bg_ptr(0, 0x4000) == hw_vram + VRAM_F_OFS);
    CHECK(vram_bg_ptr(0, 0xC000) == hw_vram + VRAM_F_OFS);

    /* Shared WRAM split. */
    WramCnt(1);
    CHECK(vram_shared_wram_ptr(HW_ARM9, 0x03000010) == hw_shared_wram + 0x4010);
    CHECK(vram_shared_wram_ptr(HW_ARM7, 0x03000010) == hw_shared_wram + 0x0010);
    WramCnt(0);
    CHECK(vram_shared_wram_ptr(HW_ARM9, 0x03004010) == hw_shared_wram + 0x4010);
    CHECK(vram_shared_wram_ptr(HW_ARM7, 0x03000010) == NULL);
    WramCnt(3);
    CHECK(vram_shared_wram_ptr(HW_ARM9, 0x03000010) == NULL);
    CHECK(vram_shared_wram_ptr(HW_ARM7, 0x03007FF0) == hw_shared_wram + 0x7FF0);
    CHECK(vram_shared_wram_ptr(HW_ARM7, 0x03800000) == NULL);
    CHECK((vram_read32(0x04000244) >> 24) == 3);
}

static void TestTextBg4(void) {
    u16 red = Rgb(31, 0, 0), green = Rgb(0, 31, 0), blue = Rgb(0, 0, 31);
    Reset();
    VramCnt(0, 0x81);
    W32(0x04000000, 0x00010100); /* display on, mode 0, BG0 */
    W16(0x04000008, 1 << 2);     /* BG0: char base 0x4000, screen base 0 */
    V16(0x06000000, 0x2001);     /* tile 1, palette 2 */
    V16(0x06000002, 0x2401);     /* tile 1, palette 2, H flip */
    V8(0x06004000 + 32, 0x21);   /* tile 1 row 0: px0 = 1, px1 = 2 */
    Pal(2 * 16 + 1, red);
    Pal(2 * 16 + 2, green);
    Pal(0, blue);
    RenderFrame();
    CHECK_PX(0, 0, 0, red);
    CHECK_PX(0, 1, 0, green);
    CHECK_PX(0, 2, 0, blue);
    CHECK_PX(0, 15, 0, red);
    CHECK_PX(0, 14, 0, green);
    CHECK_PX(0, 0, 1, blue);

    W16(0x04000010, 1); /* BG0HOFS = 1 */
    RenderFrame();
    CHECK_PX(0, 0, 0, green);

    /* 512x512 map: the tile at map (32, 32) comes from the fourth screen block. */
    W16(0x04000010, 256);
    W16(0x04000012, 256);
    W16(0x04000008, (1 << 2) | (3 << 14) | (4 << 8)); /* screen base 0x2000 */
    V16(0x06002000 + 0x1800, 0x2001);
    RenderFrame();
    CHECK_PX(0, 0, 0, red);
    CHECK_PX(0, 8, 0, blue);
}

static void TestExtPaletteBg(void) {
    u16 c1 = Rgb(3, 7, 11), c2 = Rgb(20, 1, 2), cstd = Rgb(9, 9, 9);
    Reset();
    VramCnt(0, 0x81);
    VramCnt(4, 0x84); /* E: BG ext palettes */
    W32(0x04000000, 0x40010200); /* ext palettes, BG1 */
    W16(0x0400000A, 0x80 | (1 << 2)); /* BG1: 8bpp, char 0x4000, screen 0 */
    V16(0x06000000, 0x3001);           /* tile 1, palette 3 */
    V8(0x06004000 + 64, 5);            /* tile 1 pixel 0 = index 5 */
    Raw16(VRAM_E_OFS + 1 * 0x2000 + (3 * 256 + 5) * 2, c1);
    Raw16(VRAM_E_OFS + 2 * 0x2000 + (3 * 256 + 5) * 2, c2);
    Pal(5, cstd);
    RenderFrame();
    CHECK_PX(0, 0, 0, c1);

    /* BG0 with BG0CNT bit 13 uses slot 2. */
    W32(0x04000000, 0x40010100);
    W16(0x04000008, 0x2000 | 0x80 | (1 << 2));
    RenderFrame();
    CHECK_PX(0, 0, 0, c2);

    /* Without ext palettes the standard palette is used. */
    W32(0x04000000, 0x00010100);
    RenderFrame();
    CHECK_PX(0, 0, 0, cstd);
}

static void TestBitmapBg(void) {
    u16 d = 0x1234, p7 = Rgb(1, 2, 3), bd = Rgb(0, 0, 8);
    Reset();
    VramCnt(0, 0x81);
    W32(0x04000000, 0x00010C05);                     /* mode 5, BG2 + BG3 */
    W16(0x0400000E, (1 << 14) | (2 << 8) | 0x84);    /* BG3: direct color 256x256 at 0x8000, prio 0 */
    W16(0x0400000C, (1 << 14) | (6 << 8) | 0x80 | 1); /* BG2: 256-color 256x256 at 0x18000, prio 1 */
    W16(0x04000030, 0x100);
    W16(0x04000036, 0x100);
    W16(0x04000020, 0x100);
    W16(0x04000026, 0x100);
    V16(0x06008000 + (1 * 256 + 3) * 2, d | 0x8000);
    V16(0x06008000 + (1 * 256 + 4) * 2, 0x7FFF); /* alpha bit clear: transparent */
    V8(0x06018000 + 1 * 256 + 4, 7);
    Pal(7, p7);
    Pal(0, bd);
    RenderFrame();
    CHECK_PX(0, 3, 1, d);
    CHECK_PX(0, 4, 1, p7);
    CHECK_PX(0, 5, 1, bd);

    /* 2x horizontal zoom on BG3. */
    W16(0x04000030, 0x80);
    RenderFrame();
    CHECK_PX(0, 6, 1, d);
    CHECK_PX(0, 7, 1, d);
    CHECK_PX(0, 5, 1, bd);

    /* Reference point: shift BG3 right by 10 pixels. */
    W16(0x04000030, 0x100);
    W32(0x04000038, (u32)(-10 * 256) & 0x0FFFFFFF);
    RenderFrame();
    CHECK_PX(0, 13, 1, d);
}

static void TestAffineBg(void) {
    u16 c = Rgb(4, 8, 12), bd = Rgb(1, 1, 1);
    Reset();
    VramCnt(0, 0x81);
    W32(0x04000000, 0x00010402);   /* mode 2, BG2 */
    W16(0x0400000C, (1 << 2));     /* 128x128, char 0x4000, screen 0, no wrap */
    W16(0x04000020, 0x100);
    W16(0x04000026, 0x100);
    W32(0x04000028, (u32)(-8 * 256) & 0x0FFFFFFF);
    V8(0x06000001, 1);             /* map (1,0) = tile 1 */
    V8(0x06004000 + 64, 4);        /* tile 1 pixel 0 */
    Pal(4, c);
    Pal(0, bd);
    RenderFrame();
    CHECK_PX(0, 16, 0, c);
    CHECK_PX(0, 0, 0, bd);   /* outside the BG */
    CHECK_PX(0, 150, 0, bd);

    W16(0x0400000C, (1 << 2) | 0x2000); /* wraparound */
    RenderFrame();
    CHECK_PX(0, 16 + 128, 0, c);
}

static void TestObjects(void) {
    u16 bgc = Rgb(10, 10, 10), s0 = Rgb(31, 0, 0), s1 = Rgb(0, 31, 0), ext = Rgb(5, 25, 15);
    Reset();
    VramCnt(0, 0x81);
    VramCnt(1, 0x82);
    VramCnt(5, 0x85); /* F: OBJ ext palette */
    W32(0x04000000, 0x00011110); /* BG0, OBJ, 1D tiles boundary 32 */
    W16(0x04000008, (1 << 2) | 1); /* BG0 prio 1, char 0x4000 */
    Tile4(0x06004000, 1);
    Pal(1, bgc);
    Tile4(0x06400000 + 1 * 32, 2);
    Tile4(0x06400000 + 2 * 32, 3);
    Pal(0x100 + 16 + 2, s0);
    Pal(0x100 + 16 + 3, s1);
    Obj(0, 0, 10, 20, 0x1000 | 1); /* 8x8 at (20,10), tile 1, palette 1, prio 0 */
    Obj(0, 1, 10, 24, 0x1000 | 2); /* 8x8 at (24,10), tile 2, palette 1, prio 0 */
    for (int i = 2; i < 128; i++) {
        Obj(0, i, 0x200, 0, 0); /* hidden */
    }
    RenderFrame();
    CHECK_PX(0, 19, 10, bgc);
    CHECK_PX(0, 20, 10, s0);
    CHECK_PX(0, 24, 10, s0); /* lower OAM index wins */
    CHECK_PX(0, 30, 10, s1);
    CHECK_PX(0, 32, 10, bgc);
    CHECK_PX(0, 20, 18, bgc);

    /* OBJ 0 behind BG0 (prio 2 > 1); OBJ 1 has better priority in the overlap. */
    Obj(0, 0, 10, 20, 0x1000 | (2 << 10) | 1);
    RenderFrame();
    CHECK_PX(0, 20, 10, bgc);
    CHECK_PX(0, 24, 10, s1);

    /* 1D boundary 64: tile 1 starts at byte 64 (tile 2's data). */
    Obj(0, 0, 10, 20, 0x1000 | 1);
    W32(0x04000000, 0x00111110);
    RenderFrame();
    CHECK_PX(0, 20, 10, s1);

    /* 8bpp OBJ with ext palette 2. */
    W32(0x04000000, 0x80011110);
    for (int i = 0; i < 64; i++) {
        V8(0x06400000 + 4 * 32 + (u32)i, 9);
    }
    Raw16(VRAM_F_OFS + (2 * 256 + 9) * 2, ext);
    Obj(0, 2, 40 | 0x2000, 0, 0x2000 | 4); /* 8bpp at (0,40), tile 4, palette 2 */
    RenderFrame();
    CHECK_PX(0, 0, 40, ext);
    CHECK_PX(0, 7, 47, ext);
    CHECK_PX(0, 8, 40, bgc);

    /* Horizontal flip and a 16x16 sprite: right half comes from the second tile in 1D. */
    W32(0x04000000, 0x00011110);
    Obj(0, 2, 60 | (0 << 14), 100 | (1 << 14) | 0x1000, 0x1000 | 1); /* 16x16, H flip, tiles 1-4 */
    RenderFrame();
    CHECK_PX(0, 100, 60, s1); /* flipped: left edge shows tile 2 */
    CHECK_PX(0, 108, 60, s0);

    /* Affine identity, double size: 8x8 sprite centered in a 16x16 box. */
    Obj(0, 2, 80 | 0x100 | 0x200, 50, 0x1000 | 1);
    {
        u8 *m = hw_oam;
        m[0x06] = 0x00; m[0x07] = 0x01; /* PA */
        m[0x0E] = 0; m[0x0F] = 0;
        m[0x16] = 0; m[0x17] = 0;
        m[0x1E] = 0x00; m[0x1F] = 0x01; /* PD */
    }
    RenderFrame();
    CHECK_PX(0, 53, 83, bgc);
    CHECK_PX(0, 54, 84, s0);
    CHECK_PX(0, 61, 91, s0);
    CHECK_PX(0, 62, 92, bgc);
}

static void TestBitmapObj(void) {
    u16 c = Rgb(7, 14, 21), bg = Rgb(0, 0, 31);
    Reset();
    VramCnt(1, 0x82);
    W32(0x04000000, 0x00011040); /* OBJ on, bitmap OBJ 1D (128-byte units) */
    V16(0x06400000 + 2 * 128, c | 0x8000);
    Obj(0, 0, 5 | (3 << 10), 5, (15 << 12) | 2); /* bitmap OBJ, alpha 15, tile 2 */
    for (int i = 1; i < 128; i++) {
        Obj(0, i, 0x200, 0, 0);
    }
    Pal(0, bg);
    RenderFrame();
    CHECK_PX(0, 5, 5, c);
    CHECK_PX(0, 6, 5, bg);

    /* 2D bitmap, 128 wide: tile 0x11 = x 8, y 8. */
    W32(0x04000000, 0x00011000);
    V16(0x06400000 + (8 * 128 + 8) * 2, c | 0x8000);
    Obj(0, 0, 5 | (3 << 10), 5, (15 << 12) | 0x11);
    RenderFrame();
    CHECK_PX(0, 5, 5, c);
}

static void TestBlending(void) {
    u16 red = Rgb(31, 0, 0), blue = Rgb(0, 0, 31);
    Reset();
    VramCnt(0, 0x81);
    VramCnt(1, 0x82);
    W32(0x04000000, 0x00010300); /* BG0 + BG1 */
    W16(0x04000008, (1 << 2) | 0);           /* BG0 prio 0, char 0x4000, screen 0 */
    W16(0x0400000A, (2 << 2) | (1 << 8) | 1); /* BG1 prio 1, char 0x8000, screen 0x800 */
    Tile4(0x06004000, 1);
    Tile4(0x06008000, 2);
    Pal(1, red);
    Pal(2, blue);
    W16(0x04000050, 0x0001 | (1 << 6) | (0x02 << 8)); /* BG0 1st, alpha, BG1 2nd */
    W16(0x04000052, 8 | (8 << 8));
    RenderFrame();
    CHECK_PX(0, 0, 0, Rgb(15, 0, 15));

    W16(0x04000050, 0x0001 | (2 << 6)); /* brighten BG0 */
    W16(0x04000054, 16);
    RenderFrame();
    CHECK_PX(0, 0, 0, Rgb(31, 31, 31));

    W16(0x04000050, 0x0001 | (3 << 6)); /* darken BG0 */
    W16(0x04000054, 8);
    RenderFrame();
    CHECK_PX(0, 0, 0, Rgb(16, 0, 0));

    /* Semi-transparent OBJ over BG0 (2nd target) blends even with effect mode 0. */
    W32(0x04000000, 0x00011310);
    Tile4(0x06400000 + 32, 3);
    Pal(0x100 + 3, Rgb(0, 31, 0));
    Obj(0, 0, 0 | (1 << 10), 0, 1);
    for (int i = 1; i < 128; i++) {
        Obj(0, i, 0x200, 0, 0);
    }
    W16(0x04000050, 0x0001 << 8);
    W16(0x04000052, 8 | (8 << 8));
    RenderFrame();
    CHECK_PX(0, 0, 0, Rgb(15, 15, 0));
    CHECK_PX(0, 8, 0, red);

    /* Window 0 (x 10-19) shows BG1 only; outside shows BG0 only, no effects. */
    W32(0x04000000, 0x00012300);
    W16(0x04000050, 0);
    W16(0x04000040, (10 << 8) | 20);
    W16(0x04000044, (0 << 8) | 192);
    W16(0x04000048, 0x02);
    W16(0x0400004A, 0x01);
    RenderFrame();
    CHECK_PX(0, 15, 50, blue);
    CHECK_PX(0, 5, 50, red);
    CHECK_PX(0, 20, 50, red);

    /* Wrapping window: X1 > X2 covers x >= 250 and x < 4. */
    W16(0x04000040, (250 << 8) | 4);
    RenderFrame();
    CHECK_PX(0, 252, 50, blue);
    CHECK_PX(0, 2, 50, blue);
    CHECK_PX(0, 4, 50, red);
}

static void Test3dLayer(void) {
    u16 red = Rgb(31, 0, 0), blue = Rgb(0, 0, 31);
    Reset();
    VramCnt(0, 0x81);
    W32(0x04000000, 0x0001030B); /* 3D on BG0, BG0 + BG1, mode 3 */
    W16(0x04000008, 0);
    W16(0x0400000A, (2 << 2) | (1 << 8) | 1);
    Tile4(0x06008000, 2);
    Pal(2, blue);
    s_3dColor[0] = red;
    s_3dAlpha[0] = 31;
    s_3dColor[1] = red;
    s_3dAlpha[1] = 15;
    s_3dColor[2] = red;
    s_3dAlpha[2] = 0;
    W16(0x04000050, 0x02 << 8); /* only BG1 as 2nd target */
    RenderFrame();
    CHECK_PX(0, 0, 0, red);
    CHECK_PX(0, 1, 0, Rgb(15, 0, 15));
    CHECK_PX(0, 2, 0, blue);

    /* No 2nd target: translucent 3D is drawn as is. */
    W16(0x04000050, 0);
    RenderFrame();
    CHECK_PX(0, 1, 0, red);

    /* BG0HOFS scrolls the 3D layer. */
    W16(0x04000010, 1);
    RenderFrame();
    CHECK_PX(0, 0, 0, red);
    CHECK_PX(0, 1, 0, blue);
    W16(0x04000010, 0x1FF); /* -1 */
    RenderFrame();
    CHECK_PX(0, 0, 0, blue);
    CHECK_PX(0, 1, 0, red);
}

/* tv layout at each hw_tv_scale: engine A's 2D pixels are repeated scale x scale, the 3D
 * layer comes in at its own pixels. BG1 has a blue pixel at the top left of each 8x8 cell
 * (DS (0, 0) is tv (32, 24), so tv (0, 0), (8, 0)... too), the backdrop is green. */
static void TestTvScales(void) {
    u16 red = Rgb(31, 0, 0), blue = Rgb(0, 0, 31), green = Rgb(0, 31, 0);
    int s;
    Reset();
    VramCnt(0, 0x81);
    W32(0x04000000, 0x0001030B); /* 3D on BG0, BG0 + BG1, mode 3 */
    W16(0x04000008, 0);
    W16(0x0400000A, (2 << 2) | (1 << 8) | 1);
    V8(0x06008000, 2); /* tile 0, pixel (0, 0) */
    Pal(0, green);
    Pal(2, blue);
    s_tvShown = HW_TV_ON | (0x1F << 8); /* engine A's layers, engine B's none */
    for (s = 1; s <= HW_TV_MAX_SCALE; s++) {
        const u16 *tv;
        int w = HW_TV_W * s;
        hw_tv_scale = s;
        RenderFrame();
        tv = gpu2d_tv_frame();
        CHECK(tv != NULL);
        if (!tv) continue;
        CHECK((tv[0] & 0x7FFF) == blue && (tv[(s - 1) * w + s - 1] & 0x7FFF) == blue);
        CHECK((tv[s * w] & 0x7FFF) == green);
        CHECK((tv[s] & 0x7FFF) == red && (tv[(s - 1) * w + s] & 0x7FFF) == red);
        if (s > 1) CHECK((tv[s + 1] & 0x7FFF) == green);
        CHECK((tv[8 * s] & 0x7FFF) == blue && (tv[9 * s - 1] & 0x7FFF) == blue && (tv[9 * s] & 0x7FFF) == green);
        /* DS (0, 0) at tv (32, 24), its last render pixel */
        CHECK((tv[(24 * s + s - 1) * w + 32 * s + s - 1] & 0x7FFF) == blue);
        CHECK((tv[(24 * s + s) * w + 32 * s] & 0x7FFF) == green);
        /* the bottom right render pixel is drawn (the frame is w x h at this scale) */
        CHECK((tv[(HW_TV_H * s - 1) * w + w - 1] & 0x7FFF) == green);
    }
    s_tvShown = 0;
    hw_tv_scale = 1;
}

static void TestMasterBrightAndScreens(void) {
    u16 c = Rgb(20, 10, 4), cb = Rgb(2, 4, 6);
    Reset();
    W32(0x04000000, 0x00010000);
    W32(0x04001000, 0x00010000);
    Pal(0, c);
    Pal(0x200, cb);
    RenderFrame();
    CHECK_PX(0, 0, 0, c);
    CHECK_PX(1, 0, 0, cb);

    W16(0x0400006C, 0x4000 | 16);
    RenderFrame();
    CHECK_PX(0, 0, 0, Rgb(31, 31, 31));
    W16(0x0400006C, 0x8000 | 8);
    RenderFrame();
    CHECK_PX(0, 0, 0, Rgb(10, 5, 2));
    W16(0x0400006C, 0);
    W16(0x0400106C, 0x8000 | 16);
    RenderFrame();
    CHECK_PX(1, 0, 0, 0);

    /* POWCNT1 bit 15 clear: engine B on top. Engine B off: black. */
    W16(0x0400106C, 0);
    gpu2d_write32(0x04000304, 0x020F, 0xFFFF);
    RenderFrame();
    CHECK_PX(0, 0, 0, cb);
    CHECK_PX(1, 0, 0, c);
    gpu2d_write32(0x04000304, 0x000F, 0xFFFF);
    RenderFrame();
    CHECK_PX(0, 0, 0, 0);
    CHECK(gpu2d_read32(0x04000304) == 0x000F);

    /* Display mode 0: white. */
    gpu2d_write32(0x04000304, 0x820F, 0xFFFF);
    W32(0x04000000, 0);
    RenderFrame();
    CHECK_PX(0, 0, 0, 0x7FFF);

    /* Engine B text BG from bank C. */
    VramCnt(2, 0x84);
    W32(0x04001000, 0x00010100);
    W16(0x04001008, 1 << 2);
    Tile4(0x06204000, 3);
    Pal(0x200 + 3, Rgb(1, 30, 1));
    RenderFrame();
    CHECK_PX(1, 9, 9, Rgb(1, 30, 1));
}

/* 50/50 blend used by the capture check. */
static u16 Blend16(u16 a, u16 b) {
    int r = ((a & 31) * 8 + (b & 31) * 8) >> 4;
    int g = (((a >> 5) & 31) * 8 + ((b >> 5) & 31) * 8) >> 4;
    int bl = (((a >> 10) & 31) * 8 + ((b >> 10) & 31) * 8) >> 4;
    return (u16)(r | (g << 5) | (bl << 10));
}

static void TestDisplayModeAndCapture(void) {
    u16 c = Rgb(30, 2, 2), v = Rgb(2, 2, 30);
    u8 *b;
    int y;
    Reset();
    VramCnt(0, 0x80); /* A: LCDC */
    VramCnt(1, 0x80); /* B: LCDC */
    for (y = 0; y < 192; y++) {
        V16(0x06800000 + (u32)(y * 256 + 3) * 2, v | 0x8000);
    }
    /* Display mode 2 shows bank A. */
    W32(0x04000000, 0x00020000);
    RenderFrame();
    CHECK_PX(0, 3, 100, v);
    CHECK_PX(0, 4, 100, 0);

    /* Capture engine A output (backdrop) into bank B, 256x192, while displaying bank A. */
    Pal(0, c);
    W32(0x04000064, 0x80000000u | (3u << 20) | (1u << 16));
    RenderFrame();
    b = hw_vram + VRAM_B_OFS;
    CHECK((b[(100 * 256 + 5) * 2] | (b[(100 * 256 + 5) * 2 + 1] << 8)) == (c | 0x8000));
    CHECK((b[(191 * 256 + 255) * 2] | (b[(191 * 256 + 255) * 2 + 1] << 8)) == (c | 0x8000));
    CHECK((gpu2d_read32(0x04000064) & 0x80000000u) == 0);
    CHECK_PX(0, 3, 100, v);

    /* Blend A (backdrop) with B (VRAM bank A, read offset 0) at 8/8 into bank B offset 0x8000. */
    memset(hw_vram + VRAM_B_OFS, 0, 0x20000);
    W32(0x04000064, 0x80000000u | (2u << 29) | (2u << 20) | (1u << 18) | (1u << 16) | (8u << 8) | 8u);
    RenderFrame();
    b = hw_vram + VRAM_B_OFS + 0x8000;
    CHECK((b[(10 * 256 + 3) * 2] | (b[(10 * 256 + 3) * 2 + 1] << 8)) == (Blend16(c, v) | 0x8000));
    CHECK((b[(10 * 256 + 4) * 2] | (b[(10 * 256 + 4) * 2 + 1] << 8)) == (Rgb(15, 1, 1) | 0x8000));
    CHECK((b[(128 * 256 + 3) * 2] | (b[(128 * 256 + 3) * 2 + 1] << 8)) == 0); /* 256x128 only */

    /* A capture enabled mid-frame waits for line 0. */
    memset(hw_vram + VRAM_B_OFS, 0, 0x20000);
    gpu2d_frame_start();
    for (y = 0; y < 192; y++) {
        if (y == 50) {
            W32(0x04000064, 0x80000000u | (3u << 20) | (1u << 16));
        }
        gpu2d_render_line(y);
    }
    gpu2d_vblank();
    b = hw_vram + VRAM_B_OFS;
    CHECK(b[(60 * 256) * 2 + 1] == 0);
    CHECK((gpu2d_read32(0x04000064) & 0x80000000u) != 0);
    RenderFrame();
    CHECK((b[(60 * 256) * 2] | (b[(60 * 256) * 2 + 1] << 8)) == (c | 0x8000));
}

static void TestMosaic(void) {
    u16 c = Rgb(31, 31, 0), bd = Rgb(0, 0, 0);
    Reset();
    VramCnt(0, 0x81);
    W32(0x04000000, 0x00010100);
    W16(0x04000008, (1 << 2) | 0x40);
    V16(0x06000000, 0x0001);
    V8(0x06004000 + 32, 0x01); /* only pixel 0 of row 0 */
    Pal(1, c);
    Pal(0, bd);
    W16(0x0400004C, 0x33); /* 4x4 BG mosaic */
    RenderFrame();
    CHECK_PX(0, 0, 0, c);
    CHECK_PX(0, 3, 0, c);
    CHECK_PX(0, 4, 0, bd);
    CHECK_PX(0, 2, 3, c);
    CHECK_PX(0, 2, 4, bd);
}

static void TestMisc(void) {
    u16 red = Rgb(31, 0, 0), blue = Rgb(0, 0, 31), c = Rgb(3, 6, 9);
    int i;

    /* OBJ window: inside shows BG1, outside BG0. */
    Reset();
    VramCnt(0, 0x81);
    VramCnt(1, 0x82);
    W32(0x04000000, 0x00019310); /* OBJ window, OBJ, BG0, BG1, 1D */
    W16(0x04000008, (1 << 2));
    W16(0x0400000A, (2 << 2) | (1 << 8) | 1);
    Tile4(0x06004000, 1);
    Tile4(0x06008000, 2);
    Pal(1, red);
    Pal(2, blue);
    Tile4(0x06400000 + 32, 5);
    Obj(0, 0, 0 | (2 << 10), 0, 1);
    for (i = 1; i < 128; i++) {
        Obj(0, i, 0x200, 0, 0);
    }
    W16(0x0400004A, 0x01 | (0x02 << 8));
    RenderFrame();
    CHECK_PX(0, 3, 3, blue);
    CHECK_PX(0, 8, 3, red);

    /* Bitmap OBJ alpha 7 blends 8/8 with a 2nd target. */
    W32(0x04000000, 0x00011340);
    W16(0x04000050, 0x0001 << 8);
    V16(0x06400000, Rgb(0, 31, 0) | 0x8000);
    Obj(0, 0, 0 | (3 << 10), 0, (7 << 12) | 0);
    RenderFrame();
    CHECK_PX(0, 0, 0, Rgb(15, 15, 0));
    CHECK_PX(0, 1, 0, red);

    /* Large 256-color bitmap (mode 6), 512x1024. */
    Reset();
    VramCnt(0, 0x81);
    W32(0x04000000, 0x00010406);
    W16(0x0400000C, 0);
    W16(0x04000020, 0x100);
    W16(0x04000026, 0x100);
    V8(0x06000000 + 2 * 512 + 3, 9);
    Pal(9, c);
    RenderFrame();
    CHECK_PX(0, 3, 2, c);
    CHECK_PX(0, 4, 2, 0);

    /* Main memory display FIFO (display mode 3). */
    Reset();
    W32(0x04000000, 0x00030000);
    gpu2d_frame_start();
    for (i = 0; i < 128; i++) {
        gpu2d_write32(0x04000068, (u32)i | ((u32)(i + 0x100) << 16), 0xFFFFFFFFu);
    }
    gpu2d_render_line(0);
    CHECK_PX(0, 0, 0, 0);
    CHECK_PX(0, 1, 0, 0x100);
    CHECK_PX(0, 254, 0, 127);

    /* Engine B 8bpp BG with ext palette in bank H, OBJ ext palette in bank I. */
    Reset();
    VramCnt(2, 0x84);
    VramCnt(3, 0x84); /* D: engine B OBJ */
    VramCnt(7, 0x82);
    VramCnt(8, 0x83);
    W32(0x04001000, 0xC0011110);
    W16(0x04001008, 0x80 | (1 << 2) | 1);
    V16(0x06200000, 0x1001);
    V8(0x06204000 + 64, 7);
    Raw16(VRAM_H_OFS + (1 * 256 + 7) * 2, c);
    for (i = 0; i < 64; i++) {
        V8(0x06600000 + 32 + (u32)i, 4);
    }
    Raw16(VRAM_I_OFS + (3 * 256 + 4) * 2, blue);
    Obj(1, 0, 20 | 0x2000, 20, (3 << 12) | 1);
    for (i = 1; i < 128; i++) {
        Obj(1, i, 0x200, 0, 0);
    }
    RenderFrame();
    CHECK_PX(1, 0, 0, c);
    CHECK_PX(1, 20, 20, blue);
}


/* ---- Hardware renderer records (hw.h, HW_REC_*) ----
 * Random frames drawn by the software renderer, and from the records the way gl_gpu.c's compose
 * shader does it. Both must give the same picture. */

static u32 s_rng = 12345;
static u32 Rnd(void) {
    s_rng ^= s_rng << 13;
    s_rng ^= s_rng >> 17;
    s_rng ^= s_rng << 5;
    return s_rng;
}

static u16 RBright(u16 c, int evy) {
    int r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    r += ((31 - r) * evy) >> 4;
    g += ((31 - g) * evy) >> 4;
    b += ((31 - b) * evy) >> 4;
    return (u16)(r | (g << 5) | (b << 10));
}
static u16 RDark(u16 c, int evy) {
    int r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    r -= (r * evy) >> 4;
    g -= (g * evy) >> 4;
    b -= (b * evy) >> 4;
    return (u16)(r | (g << 5) | (b << 10));
}
static u16 RBlend(u16 a, u16 b, int ea, int eb) {
    int k, out = 0;
    for (k = 0; k < 15; k += 5) {
        int v = (((a >> k) & 31) * ea + ((b >> k) & 31) * eb) >> 4;
        out |= (v > 31 ? 31 : v) << k;
    }
    return (u16)out;
}
static u16 RBlend3d(u16 a, u16 b, int al) {
    int k, out = 0;
    for (k = 0; k < 15; k += 5) out |= ((((a >> k) & 31) * (al + 1) + ((b >> k) & 31) * (31 - al)) >> 5) << k;
    return (u16)out;
}

static u16 EvalRec(const u16 *r) {
    int x3d, a;
    u16 c3, res, cb;
    int kind, ka, kb, bm, bf;
    if (!(r[0] & HW_REC_HAS3D)) return (u16)(r[0] & 0x7FFF);
    x3d = r[3] >> 7;
    if (x3d >= 256) return (u16)(r[0] & 0x7FFF);
    a = s_3dAlpha[x3d] > 31 ? 31 : s_3dAlpha[x3d];
    if (!a) return (u16)(r[0] & 0x7FFF);
    c3 = (u16)(s_3dColor[x3d] & 0x7FFF);
    kind = r[2] & 7;
    ka = (r[2] >> 3) & 31;
    kb = (r[2] >> 8) & 31;
    cb = (u16)(r[1] & 0x7FFF);
    res = c3;
    if (kind == HW_REC_BLEND3D) res = RBlend3d(c3, cb, a);
    else if (kind == HW_REC_BRIGHTEN) res = RBright(c3, ka);
    else if (kind == HW_REC_DARKEN) res = RDark(c3, ka);
    else if (kind == HW_REC_UNDER) res = RBlend(cb, c3, ka, kb);
    else if (kind == HW_REC_CONST) res = cb;
    bm = r[3] & 3;
    bf = (r[3] >> 2) & 31;
    if (bf && bm == 1) res = RBright(res, bf);
    else if (bf && bm == 2) res = RDark(res, bf);
    return res;
}

/* With a hardware renderer an event's dual 3D on the tv screen is not captured, and the enable
 * bit still clears; without the event's flag it is. */
static void TestEventCapture(void) {
    static const HwAccel dummy;
    int event;
    for (event = 0; event < 2; event++) {
        Reset();
        VramCnt(1, 0x80);
        hw_vram[VRAM_B_OFS] = hw_vram[VRAM_B_OFS + 1] = 0x55;
        W16(0x05000000, 0x1234);
        W32(0x04000000, 0x00010000);
        W32(0x04000064, 0x80000000u | (3u << 20) | (1u << 16));
        hw_accel = &dummy;
        hw_interp_event = event;
        s_tvShown = HW_TV_DUAL;
        RenderFrame();
        hw_accel = NULL;
        hw_interp_event = 0;
        s_tvShown = 0;
        CHECK((hw_vram[VRAM_B_OFS] == 0x55 && hw_vram[VRAM_B_OFS + 1] == 0x55) == event);
        CHECK((gpu2d_read32(0x04000064) & 0x80000000u) == 0);
    }
}

static void TestRecords(void) {
    static u16 soft[2][256 * 192];
    static const HwAccel dummy;
    int round, i, screen, bad = 0;
    for (round = 0; round < 300; round++) {
        Reset();
        VramCnt(0, 0x81);
        VramCnt(1, 0x82);
        VramCnt(2, 0x84); /* C: engine B BG */
        for (i = 0; i < 0x20000; i++) hw_vram[VRAM_A_OFS + i] = (u8)(Rnd() & (Rnd() & 1 ? 0xFF : 0x11));
        for (i = 0; i < 0x20000; i++) hw_vram[VRAM_B_OFS + i] = (u8)(Rnd() & 0x33);
        for (i = 0; i < 0x20000; i++) hw_vram[VRAM_C_OFS + i] = (u8)Rnd();
        for (i = 0; i < 0x800; i++) hw_palette[i] = (u8)Rnd();
        for (i = 0; i < 128; i++) {
            u16 a0 = (u16)((Rnd() & 0xFF) | ((Rnd() % 3) << 10)); /* y, mode normal/semi/window */
            if (Rnd() % 5 == 0) a0 |= 0x0800; /* bitmap */
            if (Rnd() % 3 == 0) a0 = 0x200; /* hidden */
            Obj(0, i, a0, (u16)((Rnd() & 0x1FF) | ((Rnd() & 3) << 14)), (u16)((Rnd() & 0x3FF) | ((Rnd() & 0xF) << 10)));
            Obj(1, i, (u16)(Rnd() & 0x2FF), (u16)(Rnd() & 0x1FF), (u16)(Rnd() & 0xFFFF));
        }
        for (i = 0; i < 256; i++) {
            u32 k = Rnd() % 4;
            s_3dColor[i] = (u16)(Rnd() & 0x7FFF);
            s_3dAlpha[i] = (u8)(k == 0 ? 0 : k == 1 ? 31 : Rnd() % 32);
        }
        /* engine A: mode 0, BG0 3D, random layers, windows and effects */
        W32(0x04000000, 0x00010008 | 0x10 | ((Rnd() & 0x1F) << 8) | ((Rnd() & 7) << 13));
        for (i = 0; i < 4; i++) {
            W16(0x04000008 + 2 * (u32)i, (u16)((Rnd() & 3) | ((Rnd() & 3) << 2) | ((Rnd() & 1) << 7) | ((Rnd() & 7) << 8)));
            W16(0x04000010 + 4 * (u32)i, (u16)(Rnd() & 0x1FF));
            W16(0x04000012 + 4 * (u32)i, (u16)(Rnd() & 0x1FF));
        }
        W32(0x04000040, Rnd());
        W32(0x04000044, Rnd());
        W32(0x04000048, Rnd() & 0x3F3F3F3F);
        W32(0x04000050, Rnd() & 0x1F1F3FFF);
        W32(0x04000054, Rnd() & 0x1F);
        W32(0x0400006C, (Rnd() & 0xC01F));
        /* engine B: text BGs, OBJs */
        W32(0x04001000, 0x00010010 | ((Rnd() & 0x1F) << 8));
        W32(0x04001050, Rnd() & 0x1F1F3FFF);
        W32(0x0400106C, (Rnd() & 0xC01F));
        if (Rnd() & 1) gpu2d_write32(0x04000304, 0x8000, 0x8000);

        hw_accel = NULL;
        RenderFrame();
        for (screen = 0; screen < 2; screen++) memcpy(soft[screen], gpu2d_framebuffer(screen), sizeof soft[screen]);
        hw_accel = &dummy;
        RenderFrame();
        hw_accel = NULL;
        for (screen = 0; screen < 2; screen++) {
            const u16 *rec = gpu2d_records(screen);
            int x, y;
            for (y = 0; y < 192; y++) {
                for (x = 0; x < 256; x++) {
                    u16 want = (u16)(soft[screen][y * 256 + x] & 0x7FFF);
                    u16 got = EvalRec(rec + (y * 256 + x) * HW_REC_WORDS);
                    s_checks++;
                    if (got != want) {
                        s_fail++;
                        if (bad++ < 10) {
                            const u16 *r = rec + (y * 256 + x) * HW_REC_WORDS;
                            printf("FAIL records round %d screen %d (%d,%d): %04X, software %04X (rec %04X %04X %04X %04X)\n",
                                   round, screen, x, y, got, want, r[0], r[1], r[2], r[3]);
                        }
                    }
                }
            }
        }
    }
}

int main(void) {
    TestVramMapping();
    TestMisc();
    TestTextBg4();
    TestExtPaletteBg();
    TestBitmapBg();
    TestAffineBg();
    TestObjects();
    TestBitmapObj();
    TestBlending();
    Test3dLayer();
    TestTvScales();
    TestMasterBrightAndScreens();
    TestDisplayModeAndCapture();
    TestEventCapture();
    TestMosaic();
    TestRecords();
    printf("%d checks, %d failed\n", s_checks, s_fail);
    return s_fail ? 1 : 0;
}
