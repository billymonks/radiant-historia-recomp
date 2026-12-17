/* Tests for gpu3d.c: sends commands, renders at V-blank and checks pixels from gpu3d_get_line().
 * VRAM and the core functions are stubs here. */

#include "hw.h"

#include <stdio.h>
#include <string.h>

/* ---- Stubs ---- */

static u8 s_texMem[512 * 1024];
static u8 s_palMem[96 * 1024];
static int s_irqCount;

u8 *vram_tex_ptr(u32 offset) {
    return offset < sizeof(s_texMem) ? &s_texMem[offset] : NULL;
}

u8 *vram_texpal_ptr(u32 offset) {
    return offset < sizeof(s_palMem) ? &s_palMem[offset] : NULL;
}

void hw_irq_raise(int cpu, int bit) {
    if (cpu == HW_ARM9 && bit == IRQ_GXFIFO) {
        s_irqCount++;
    }
}

/* POWCNT1, which frame interpolation reads (hw_interp, off here) */
u32 gpu2d_read32(u32 addr) {
    (void)addr;
    return 0;
}

/* ---- Helpers ---- */

static int s_fail, s_checks;

#define CHECK(cond) Check((cond), #cond, __LINE__)
#define CHECK_PX(x, y, color, alpha) CheckPx((x), (y), (color), (alpha), __LINE__)

static void Check(int ok, const char *what, int line) {
    s_checks++;
    if (!ok) {
        s_fail++;
        printf("FAIL line %d: %s\n", line, what);
    }
}

static void GetPx(int x, int y, u16 *color, u8 *alpha) {
    u16 c[256];
    u8 a[256];
    gpu3d_get_line(y, c, a);
    *color = c[x];
    *alpha = a[x];
}

/* alpha 0 = expect nothing drawn (color not compared) */
static void CheckPx(int x, int y, u16 want, int wantAlpha, int line) {
    u16 c;
    u8 a;
    GetPx(x, y, &c, &a);
    s_checks++;
    if (a != wantAlpha || (wantAlpha != 0 && (c & 0x7FFF) != want)) {
        s_fail++;
        printf("FAIL line %d: pixel (%d,%d) = %04X a%d, want %04X a%d\n", line, x, y, c, a, want, wantAlpha);
    }
}

static void W32(u32 addr, u32 val) {
    gpu3d_write32(addr, val, 0xFFFFFFFFu);
}

static u32 R32(u32 addr) {
    return gpu3d_read32(addr);
}

#define PORT(cmd) (0x04000400u + (u32)(cmd)*4u)

static void Cmd0(u8 cmd) {
    W32(PORT(cmd), 0);
}

static void Cmd1(u8 cmd, u32 p) {
    W32(PORT(cmd), p);
}

static u32 Fx16(double v) {
    return (u32)(u16)(s16)(v * 4096.0);
}

static void Vtx(double x, double y, double z) {
    W32(PORT(0x23), Fx16(x) | (Fx16(y) << 16));
    W32(PORT(0x23), Fx16(z));
}

static void TexCoord(int s, int t) {
    Cmd1(0x22, (u32)(u16)(s16)(s * 16) | ((u32)(u16)(s16)(t * 16) << 16));
}

#define RGB15(r, g, b) ((u16)((r) | ((g) << 5) | ((b) << 10)))
#define ATTR(alpha, id) (((u32)(alpha) << 16) | ((u32)(id) << 24) | 0xC0u) /* front + back */

/* Identity projection/position, full viewport, clear to transparent black at the far plane. */
static void BeginScene(u32 disp3dcnt) {
    W32(0x04000060, disp3dcnt);
    W32(0x04000350, 0);      /* clear color: black, alpha 0, poly ID 0 */
    W32(0x04000354, 0x7FFF); /* clear depth */
    Cmd1(0x10, 0);           /* MTX_MODE projection */
    Cmd0(0x15);              /* IDENTITY */
    Cmd1(0x10, 2);           /* MTX_MODE position & vector */
    Cmd0(0x15);
    Cmd1(0x60, 0u | (0u << 8) | (255u << 16) | (191u << 24));
    Cmd1(0x2A, 0); /* no texture */
}

/* One display frame: the list is latched at V-blank and rendered at line 214, as sched.c does. */
static void Frame(void) {
    gpu3d_vblank();
    gpu3d_render();
}

static void EndScene(u32 swapParam) {
    Cmd1(0x50, swapParam);
    Frame();
}

/* Axis-aligned quad in clip space (x0,y0)-(x1,y1), counter-clockwise, texcoords in texels. */
static void Quad(double x0, double y0, double x1, double y1, double z, int s0, int t0, int s1, int t1) {
    Cmd1(0x40, 1);
    TexCoord(s0, t1);
    Vtx(x0, y0, z);
    TexCoord(s1, t1);
    Vtx(x1, y0, z);
    TexCoord(s1, t0);
    Vtx(x1, y1, z);
    TexCoord(s0, t0);
    Vtx(x0, y1, z);
    Cmd0(0x41);
}

/* ---- Tests ---- */

/* Screen mapping with the identity matrices: x = (cx + 1) * 128, y = (1 - cy) * 96. */

static void TestFlatTriangle(void) {
    BeginScene(0);
    Cmd1(0x29, ATTR(31, 1));
    Cmd1(0x40, 0);
    Cmd1(0x20, RGB15(31, 0, 0));
    Vtx(-0.5, -0.5, 0);
    Vtx(0.5, -0.5, 0);
    Vtx(0.0, 0.5, 0);
    Cmd0(0x41);
    EndScene(0);
    /* vertices on screen: (64,144) (192,144) (128,48) */
    CHECK_PX(128, 100, RGB15(31, 0, 0), 31);
    CHECK_PX(65, 143, RGB15(31, 0, 0), 31);
    CHECK_PX(191, 143, RGB15(31, 0, 0), 31);
    CHECK_PX(128, 48, RGB15(31, 0, 0), 31);
    CHECK_PX(10, 10, 0, 0);
    CHECK_PX(70, 60, 0, 0);  /* left of the left edge */
    CHECK_PX(128, 144, 0, 0); /* bottom edge is exclusive */
    CHECK_PX(128, 47, 0, 0);
}

static void TestCulling(void) {
    /* front only, clockwise vertices: culled */
    BeginScene(0);
    Cmd1(0x29, (31u << 16) | 0x80u);
    Cmd1(0x40, 0);
    Cmd1(0x20, RGB15(0, 31, 0));
    Vtx(-0.5, -0.5, 0);
    Vtx(0.0, 0.5, 0);
    Vtx(0.5, -0.5, 0);
    EndScene(0);
    CHECK_PX(128, 100, 0, 0);

    /* back only, same vertices: drawn */
    BeginScene(0);
    Cmd1(0x29, (31u << 16) | 0x40u);
    Cmd1(0x40, 0);
    Cmd1(0x20, RGB15(0, 31, 0));
    Vtx(-0.5, -0.5, 0);
    Vtx(0.0, 0.5, 0);
    Vtx(0.5, -0.5, 0);
    EndScene(0);
    CHECK_PX(128, 100, RGB15(0, 31, 0), 31);
}

static void TestDirectTexture(void) {
    int i, j;
    /* 8x8 direct-color texture at VRAM offset 0 */
    for (j = 0; j < 8; j++) {
        for (i = 0; i < 8; i++) {
            u16 c = (u16)(RGB15(i * 4 + 1, j * 4 + 1, 7) | 0x8000);
            if (i == 7 && j == 7) c = 0; /* transparent texel */
            s_texMem[(j * 8 + i) * 2] = (u8)c;
            s_texMem[(j * 8 + i) * 2 + 1] = (u8)(c >> 8);
        }
    }
    BeginScene(1);
    Cmd1(0x29, ATTR(31, 1));
    Cmd1(0x2A, (7u << 26)); /* direct color, 8x8, offset 0 */
    Cmd1(0x20, RGB15(31, 31, 31));
    /* screen (64,48)-(192,144): 16x12 pixels per texel */
    Quad(-0.5, -0.5, 0.5, 0.5, 0, 0, 0, 8, 8);
    EndScene(0);
    for (j = 0; j < 8; j++) {
        for (i = 0; i < 8; i++) {
            int x = 64 + i * 16, y = 48 + j * 12;
            if (i == 7 && j == 7) {
                CHECK_PX(x + 8, y + 6, 0, 0);
                continue;
            }
            CHECK_PX(x, y, RGB15(i * 4 + 1, j * 4 + 1, 7), 31);
            CHECK_PX(x + 15, y + 11, RGB15(i * 4 + 1, j * 4 + 1, 7), 31);
        }
    }
    CHECK_PX(63, 100, 0, 0);
    CHECK_PX(192, 100, 0, 0);

    /* modulate with a vertex color halves the texture */
    BeginScene(1);
    Cmd1(0x29, ATTR(31, 1));
    Cmd1(0x2A, (7u << 26));
    Cmd1(0x20, RGB15(15, 15, 15));
    Quad(-0.5, -0.5, 0.5, 0.5, 0, 0, 0, 8, 8);
    EndScene(0);
    /* texel (2,3) = (9,13,7) -> 6 bit (19,27,15) * (31+1)/64 */
    CHECK_PX(64 + 2 * 16 + 4, 48 + 3 * 12 + 4, RGB15(4, 6, 3), 31);
}

static void TestPaletteTexture(void) {
    int i, j;
    u32 texOfs = 0x1000, palOfs = 0x100;
    /* 8x8, 16 colors: texel index = (i + j) & 15 */
    for (j = 0; j < 8; j++) {
        for (i = 0; i < 8; i += 2) {
            int a = (i + j) & 15, b = (i + 1 + j) & 15;
            s_texMem[texOfs + (j * 8 + i) / 2] = (u8)(a | (b << 4));
        }
    }
    for (i = 0; i < 16; i++) {
        u16 c = RGB15(i * 2, 31 - i * 2, i);
        s_palMem[palOfs + i * 2] = (u8)c;
        s_palMem[palOfs + i * 2 + 1] = (u8)(c >> 8);
    }
    BeginScene(1);
    Cmd1(0x29, ATTR(31, 2));
    /* 16 colors, color 0 transparent, offset 0x1000 */
    Cmd1(0x2A, (texOfs >> 3) | (3u << 26) | (1u << 29));
    Cmd1(0x2B, palOfs >> 4);
    Cmd1(0x20, RGB15(31, 31, 31));
    Quad(-0.5, -0.5, 0.5, 0.5, 0, 0, 0, 8, 8);
    EndScene(0);
    for (j = 0; j < 8; j++) {
        for (i = 0; i < 8; i++) {
            int idx = (i + j) & 15;
            int x = 64 + i * 16 + 8, y = 48 + j * 12 + 6;
            if (idx == 0) CHECK_PX(x, y, 0, 0);
            else CHECK_PX(x, y, RGB15(idx * 2, 31 - idx * 2, idx), 31);
        }
    }

    /* repeat + flip in S: texcoords 0..16 across the quad mirror the second half */
    BeginScene(1);
    Cmd1(0x29, ATTR(31, 2));
    Cmd1(0x2A, (texOfs >> 3) | (3u << 26) | (1u << 16) | (1u << 18));
    Cmd1(0x2B, palOfs >> 4);
    Cmd1(0x20, RGB15(31, 31, 31));
    Quad(-0.5, -0.5, 0.5, 0.5, 0, 0, 0, 16, 8);
    EndScene(0);
    /* 8 pixels per texel in S; texel 8 mirrors to 7, texel 15 to 0 */
    CHECK_PX(64 + 7 * 8 + 4, 48 + 1 * 12 + 6, RGB15(16, 15, 8), 31); /* (7+1)&15 = 8 */
    CHECK_PX(64 + 8 * 8 + 4, 48 + 1 * 12 + 6, RGB15(16, 15, 8), 31);
    CHECK_PX(64 + 15 * 8 + 4, 48 + 1 * 12 + 6, RGB15(2, 29, 1), 31); /* texel 0 row 1 = 1 */
}

static void TestDepth(void) {
    int order, wbuf;
    for (order = 0; order < 4; order++) {
        wbuf = order >> 1;
        BeginScene(0);
        if (wbuf) {
            /* w = 1 + z/2, so the nearer quad has the smaller w */
            static const u32 m[16] = {0x1000, 0, 0, 0, 0, 0x1000, 0, 0, 0, 0, 0x1000, 0x800, 0, 0, 0, 0x1000};
            int i;
            Cmd1(0x10, 0);
            for (i = 0; i < 16; i++) W32(PORT(0x16), m[i]);
            Cmd1(0x10, 2);
        }
        Cmd1(0x29, ATTR(31, 1));
        if ((order & 1) == 0) {
            Cmd1(0x20, RGB15(0, 0, 31));
            Quad(-0.25, -0.25, 0.75, 0.75, -0.25, 0, 0, 0, 0); /* near, blue */
            Cmd1(0x20, RGB15(31, 0, 0));
            Quad(-0.75, -0.75, 0.25, 0.25, 0.25, 0, 0, 0, 0); /* far, red */
        } else {
            Cmd1(0x20, RGB15(31, 0, 0));
            Quad(-0.75, -0.75, 0.25, 0.25, 0.25, 0, 0, 0, 0);
            Cmd1(0x20, RGB15(0, 0, 31));
            Quad(-0.25, -0.25, 0.75, 0.75, -0.25, 0, 0, 0, 0);
        }
        EndScene(wbuf ? 2u : 0u);
        CHECK_PX(128, 96, RGB15(0, 0, 31), 31);  /* overlap: near wins */
        CHECK_PX(48, 150, RGB15(31, 0, 0), 31);  /* only far */
        CHECK_PX(200, 40, RGB15(0, 0, 31), 31);  /* only near */
        CHECK_PX(250, 190, 0, 0);
    }

    /* depth test "equal" draws only on matching depth */
    BeginScene(0);
    Cmd1(0x29, ATTR(31, 1));
    Cmd1(0x20, RGB15(31, 0, 0));
    Quad(-0.5, -0.5, 0.5, 0.5, 0.0, 0, 0, 0, 0);
    Cmd1(0x29, ATTR(31, 2) | (1u << 14));
    Cmd1(0x20, RGB15(0, 31, 0));
    Quad(-0.5, -0.5, 0.0, 0.0, 0.0, 0, 0, 0, 0);  /* same depth: drawn */
    Quad(0.0, 0.0, 0.5, 0.5, -0.5, 0, 0, 0, 0);   /* nearer: rejected */
    EndScene(0);
    CHECK_PX(80, 130, RGB15(0, 31, 0), 31);
    CHECK_PX(170, 60, RGB15(31, 0, 0), 31);
}

static void TestTranslucent(void) {
    BeginScene(1u << 3); /* alpha blending on */
    Cmd1(0x29, ATTR(31, 1));
    Cmd1(0x20, RGB15(31, 0, 0));
    Quad(-0.5, -0.5, 0.5, 0.5, 0.5, 0, 0, 0, 0);
    Cmd1(0x29, ATTR(15, 2));
    Cmd1(0x20, RGB15(0, 0, 31));
    Quad(0.0, -0.75, 0.75, 0.75, 0.0, 0, 0, 0, 0);
    Quad(0.0, -0.75, 0.75, 0.75, 0.0, 0, 0, 0, 0); /* same ID again: not blended twice */
    EndScene(0);
    /* 6-bit: (63*16 + 0*16) / 32 = 31 -> 15 in 5 bits */
    CHECK_PX(150, 96, RGB15(15, 0, 15), 31);
    CHECK_PX(100, 96, RGB15(31, 0, 0), 31);
    CHECK_PX(220, 96, RGB15(0, 0, 31), 15); /* over the clear color: alpha stays 15 */

    /* a different ID blends again */
    BeginScene(1u << 3);
    Cmd1(0x29, ATTR(31, 1));
    Cmd1(0x20, RGB15(31, 0, 0));
    Quad(-0.5, -0.5, 0.5, 0.5, 0.5, 0, 0, 0, 0);
    Cmd1(0x29, ATTR(15, 2));
    Cmd1(0x20, RGB15(0, 0, 31));
    Quad(0.0, -0.75, 0.75, 0.75, 0.0, 0, 0, 0, 0);
    Cmd1(0x29, ATTR(15, 3));
    Quad(0.0, -0.75, 0.75, 0.75, 0.0, 0, 0, 0, 0);
    EndScene(0);
    /* second blend: r = (0*16 + 31*16)/32 = 15, b = (63*16 + 31*16)/32 = 47 */
    CHECK_PX(150, 96, RGB15(7, 0, 23), 31);
}

static void TestA3I5(void) {
    int i;
    u32 texOfs = 0x2000, palOfs = 0x200;
    /* 8x8 A3I5: all texels index 1, alpha 3 (-> 5 bit 13) */
    for (i = 0; i < 64; i++) s_texMem[texOfs + i] = (u8)(1 | (3 << 5));
    s_palMem[palOfs + 2] = (u8)RGB15(0, 31, 0);
    s_palMem[palOfs + 3] = (u8)(RGB15(0, 31, 0) >> 8);
    BeginScene(1 | (1u << 3));
    Cmd1(0x29, ATTR(31, 1));
    Cmd1(0x2A, (texOfs >> 3) | (1u << 26));
    Cmd1(0x2B, palOfs >> 4);
    Cmd1(0x20, RGB15(31, 31, 31));
    Quad(-0.5, -0.5, 0.5, 0.5, 0, 0, 0, 8, 8);
    EndScene(0);
    CHECK_PX(128, 96, RGB15(0, 31, 0), 13);
}

static void Write16(u8 *mem, u32 ofs, u16 v) {
    mem[ofs] = (u8)v;
    mem[ofs + 1] = (u8)(v >> 8);
}

static void Test4x4(void) {
    /* 8x8 texture = 2x2 blocks at slot 0 offset 0x3000; index data at 0x20000 + 0x1800 */
    u32 texOfs = 0x3000, palOfs = 0x400;
    int b;
    for (b = 0; b < 4; b++) {
        /* every texel uses code b */
        u8 row = (u8)(b | (b << 2) | (b << 4) | (b << 6));
        int r;
        for (r = 0; r < 4; r++) s_texMem[texOfs + b * 4 + r] = row;
    }
    /* block 0: mode 2 code 0; block 1: mode 2 code 1; block 2: mode 1 code 2 (average);
     * block 3: mode 0 code 3 (transparent) */
    Write16(s_texMem, 0x20000 + texOfs / 2 + 0, (u16)(0 | (2u << 14)));
    Write16(s_texMem, 0x20000 + texOfs / 2 + 2, (u16)(0 | (2u << 14)));
    Write16(s_texMem, 0x20000 + texOfs / 2 + 4, (u16)(0 | (1u << 14)));
    Write16(s_texMem, 0x20000 + texOfs / 2 + 6, (u16)(0 | (0u << 14)));
    Write16(s_palMem, palOfs + 0, RGB15(30, 0, 0));
    Write16(s_palMem, palOfs + 2, RGB15(0, 30, 0));
    BeginScene(1);
    Cmd1(0x29, ATTR(31, 1));
    Cmd1(0x2A, (texOfs >> 3) | (5u << 26));
    Cmd1(0x2B, palOfs >> 4);
    Cmd1(0x20, RGB15(31, 31, 31));
    Quad(-0.5, -0.5, 0.5, 0.5, 0, 0, 0, 8, 8);
    EndScene(0);
    CHECK_PX(64 + 16, 48 + 12, RGB15(30, 0, 0), 31);       /* block 0 */
    CHECK_PX(64 + 80, 48 + 12, RGB15(0, 30, 0), 31);       /* block 1 */
    CHECK_PX(64 + 16, 48 + 60, RGB15(15, 15, 0), 31);      /* block 2 */
    CHECK_PX(64 + 80, 48 + 60, 0, 0);                      /* block 3 */
}

static void TestPackedFifo(void) {
    u16 c1[256], c2[256];
    u8 a1[256], a2[256];
    int y, same = 1;

    TestFlatTriangle();
    gpu3d_get_line(100, c1, a1);

    BeginScene(0);
    /* POLYGON_ATTR, BEGIN_VTXS, COLOR, VTX_16 */
    W32(0x04000400, 0x29u | (0x40u << 8) | (0x20u << 16) | (0x23u << 24));
    W32(0x04000400, ATTR(31, 1));
    W32(0x04000400, 0);
    W32(0x04000404, RGB15(31, 0, 0)); /* any address in the FIFO range */
    W32(0x04000400, Fx16(-0.5) | (Fx16(-0.5) << 16));
    W32(0x04000400, 0);
    /* VTX_16, VTX_XY (z kept), END_VTXS, NOP */
    W32(0x04000400, 0x23u | (0x25u << 8) | (0x41u << 16));
    W32(0x04000400, Fx16(0.5) | (Fx16(-0.5) << 16));
    W32(0x04000400, 0);
    W32(0x04000400, Fx16(0.0) | (Fx16(0.5) << 16));
    /* SWAP_BUFFERS */
    W32(0x04000400, 0x50u);
    W32(0x04000400, 0);
    Frame();
    gpu3d_get_line(100, c2, a2);
    for (y = 0; y < 256; y++) {
        if (a1[y] != a2[y] || (a1[y] && c1[y] != c2[y])) same = 0;
    }
    CHECK(same);
    CHECK_PX(128, 100, RGB15(31, 0, 0), 31);
}

static void TestKeepFrame(void) {
    TestFlatTriangle();
    Frame(); /* no SWAP_BUFFERS: previous frame stays */
    CHECK_PX(128, 100, RGB15(31, 0, 0), 31);
    /* geometry without a swap is not shown */
    Cmd1(0x40, 0);
    Cmd1(0x20, RGB15(0, 31, 0));
    Vtx(-1, -1, 0);
    Vtx(1, -1, 0);
    Vtx(1, 1, 0);
    Frame();
    CHECK_PX(128, 100, RGB15(31, 0, 0), 31);
    CHECK((R32(0x04000604) & 0xFFF) == 1); /* polygon count of the list being built */
    EndScene(0);
    CHECK_PX(250, 100, RGB15(0, 31, 0), 31);
}

static void TestMatrices(void) {
    u32 gxstat;
    BeginScene(0);
    /* projection = scale 2 (4x4 load), position = translate (1, 2, 3) */
    Cmd1(0x10, 0);
    {
        static const u32 m[16] = {0x2000, 0, 0, 0, 0, 0x2000, 0, 0, 0, 0, 0x2000, 0, 0, 0, 0, 0x1000};
        int i;
        for (i = 0; i < 16; i++) W32(PORT(0x16), m[i]);
    }
    Cmd1(0x10, 2);
    W32(PORT(0x1C), 0x1000);
    W32(PORT(0x1C), 0x2000);
    W32(PORT(0x1C), 0x3000);
    CHECK(R32(0x04000670) == 0x2000);
    CHECK(R32(0x04000674) == 0x4000);
    CHECK(R32(0x04000678) == 0x6000);
    CHECK(R32(0x0400067C) == 0x1000);
    CHECK(R32(0x04000640) == 0x2000);

    /* stack: push twice, level 2, pop 2 restores */
    Cmd0(0x11);
    W32(PORT(0x1B), 0x3000); /* scale x3 */
    W32(PORT(0x1B), 0x1000);
    W32(PORT(0x1B), 0x1000);
    Cmd0(0x11);
    gxstat = R32(0x04000600);
    CHECK(((gxstat >> 8) & 31) == 2);
    CHECK((gxstat & (1u << 26)) && (gxstat & (1u << 25))); /* FIFO empty, less than half */
    CHECK(R32(0x04000640) == 0x6000);
    Cmd1(0x12, 2);
    CHECK(((R32(0x04000600) >> 8) & 31) == 0);
    CHECK(R32(0x04000640) == 0x2000);
    /* vector matrix not scaled in mode 2 */
    CHECK(R32(0x04000680) == 0x1000);

    /* store / restore */
    Cmd1(0x13, 5);
    Cmd0(0x15);
    CHECK(R32(0x04000670) == 0);
    Cmd1(0x14, 5);
    CHECK(R32(0x04000670) == 0x2000);

    /* pop below 0 sets the error flag; writing bit 15 clears it */
    Cmd1(0x12, 1);
    CHECK(R32(0x04000600) & 0x8000);
    gpu3d_write32(0x04000600, 0x8000, 0xFFFF);
    CHECK(!(R32(0x04000600) & 0x8000));

    /* POS_TEST with identity position, projection scale 2 */
    Cmd1(0x10, 2);
    Cmd0(0x15);
    W32(PORT(0x71), Fx16(0.25) | (Fx16(0.5) << 16));
    W32(PORT(0x71), Fx16(-0.125));
    CHECK(R32(0x04000620) == 0x800);
    CHECK(R32(0x04000624) == 0x1000);
    CHECK(R32(0x04000628) == (u32)-0x400);
    CHECK(R32(0x0400062C) == 0x1000);

    /* BOX_TEST */
    Cmd1(0x10, 0);
    Cmd0(0x15);
    Cmd1(0x10, 2);
    W32(PORT(0x70), Fx16(-0.25) | (Fx16(-0.25) << 16));
    W32(PORT(0x70), Fx16(0) | (Fx16(0.5) << 16));
    W32(PORT(0x70), Fx16(0.5) | (Fx16(0.5) << 16));
    CHECK(R32(0x04000600) & 2);
    W32(PORT(0x70), Fx16(2.0) | (Fx16(-0.25) << 16));
    W32(PORT(0x70), Fx16(0) | (Fx16(0.5) << 16));
    W32(PORT(0x70), Fx16(0.5) | (Fx16(0.5) << 16));
    CHECK(!(R32(0x04000600) & 2));

    /* VEC_TEST: 90 degree rotation about Z in the vector matrix */
    {
        static const u32 rot[9] = {0, 0x1000, 0, (u32)-0x1000, 0, 0, 0, 0, 0x1000};
        int i;
        for (i = 0; i < 9; i++) W32(PORT(0x1A), rot[i]);
    }
    Cmd1(0x72, 0x100); /* x = 0.5 (1.0.9) */
    CHECK(R32(0x04000630) == (0x800u << 16));
    CHECK(R32(0x04000634) == 0);
    EndScene(0);
}

static void TestPerspective(void) {
    /* A floor quad seen in perspective: checks w-divide, near clipping and texturing. */
    static const u32 persp[16] = {
        0x1000, 0, 0, 0,
        0, 0x1555, 0, 0,
        0, 0, (u32)-0x1042, (u32)-0x1000,
        0, 0, (u32)-0x20A, 0,
    };
    int i, j, drawn = 0;
    for (j = 0; j < 8; j++) {
        for (i = 0; i < 8; i++) {
            u16 c = (u16)(((i + j) & 1) ? 0xFFFF : 0x801F);
            Write16(s_texMem, (u32)(j * 8 + i) * 2, c);
        }
    }
    BeginScene(1);
    Cmd1(0x10, 0);
    for (i = 0; i < 16; i++) W32(PORT(0x16), persp[i]);
    Cmd1(0x10, 2);
    Cmd0(0x15);
    Cmd1(0x29, ATTR(31, 1));
    Cmd1(0x2A, (7u << 26) | (1u << 16) | (1u << 17));
    Cmd1(0x20, RGB15(31, 31, 31));
    /* floor at y = -1 from z = +1 (behind the camera) to z = -6 */
    Cmd1(0x40, 1);
    TexCoord(0, 64);
    Vtx(-2, -1, 1);
    TexCoord(16, 64);
    Vtx(2, -1, 1);
    TexCoord(16, 0);
    Vtx(2, -1, -6);
    TexCoord(0, 0);
    Vtx(-2, -1, -6);
    EndScene(2);
    for (j = 96; j < 192; j++) {
        u16 c[256];
        u8 a[256];
        gpu3d_get_line(j, c, a);
        for (i = 0; i < 256; i++) drawn += a[i] != 0;
    }
    CHECK(drawn > 10000);
    CHECK_PX(128, 20, 0, 0); /* above the horizon */
    CHECK((R32(0x04000604) & 0xFFF) == 0);
}

static void TestFogAndEdge(void) {
    /* Edge marking: outline where the polygon meets the clear plane (different ID). */
    BeginScene(1u << 5);
    W32(0x04000330, RGB15(0, 31, 31)); /* edge color for IDs 0-7 */
    Cmd1(0x29, ATTR(31, 1));
    Cmd1(0x20, RGB15(31, 0, 0));
    Quad(-0.5, -0.5, 0.5, 0.5, 0, 0, 0, 0, 0);
    EndScene(0);
    CHECK_PX(64, 96, RGB15(0, 31, 31), 31);
    CHECK_PX(191, 96, RGB15(0, 31, 31), 31);
    CHECK_PX(128, 48, RGB15(0, 31, 31), 31);
    CHECK_PX(128, 96, RGB15(31, 0, 0), 31);

    /* Fog: full density everywhere (table all 127) */
    {
        int i;
        BeginScene(1u << 7);
        W32(0x04000358, RGB15(0, 0, 31) | (31u << 16));
        W32(0x0400035C, 0);
        for (i = 0; i < 8; i++) W32(0x04000360 + (u32)i * 4, 0x7F7F7F7F);
        Cmd1(0x29, ATTR(31, 1) | (1u << 15));
        Cmd1(0x20, RGB15(31, 0, 0));
        Quad(-0.5, -0.5, 0.0, 0.5, 0, 0, 0, 0, 0);
        Cmd1(0x29, ATTR(31, 2));
        Quad(0.0, -0.5, 0.5, 0.5, 0, 0, 0, 0, 0);
        EndScene(0);
        CHECK_PX(100, 96, RGB15(0, 0, 31), 31); /* fogged */
        CHECK_PX(150, 96, RGB15(31, 0, 0), 31); /* fog disabled for this polygon */
    }
}

static void TestShadow(void) {
    /* receiver (ID 1), mask volume back face (ID 0), shadow front face (ID 2) */
    BeginScene(1u << 3);
    Cmd1(0x29, ATTR(31, 1));
    Cmd1(0x20, RGB15(31, 31, 31));
    Quad(-1, -1, 1, 1, 0.0, 0, 0, 0, 0);
    Cmd1(0x29, (3u << 4) | ATTR(15, 0));
    Cmd1(0x20, RGB15(0, 0, 0));
    Quad(-0.5, -0.5, 0.5, 0.5, 0.5, 0, 0, 0, 0); /* behind the receiver: stencil set */
    Cmd1(0x29, (3u << 4) | ATTR(15, 2));
    Quad(-1, -1, 1, 1, -0.5, 0, 0, 0, 0); /* in front: draws only where stencil is set */
    EndScene(1);
    CHECK_PX(128, 96, RGB15(15, 15, 15), 31);
    CHECK_PX(20, 96, RGB15(31, 31, 31), 31);
}

static void TestFifoIrq(void) {
    s_irqCount = 0;
    gpu3d_write32(0x04000600, 2u << 30, 0xC0000000u);
    CHECK(s_irqCount > 0);
    CHECK((R32(0x04000600) >> 30) == 2);
    gpu3d_write32(0x04000600, 0, 0xC0000000u);
    s_irqCount = 0;
    Cmd0(0x15);
    CHECK(s_irqCount == 0);
}

/* tv layout: a list asked for as a tv screen renders at 320x240 with the tv viewport */
static void TestTvScreen(void) {
    u16 c[HW_TV_W];
    u8 a[HW_TV_W];
    BeginScene(0);
    gpu3d_tv_set_viewport(0, 0, HW_TV_W - 1, HW_TV_H - 1);
    gpu3d_tv_set_screen(HW_TV_ON | (0x1F << 8));
    Cmd1(0x29, ATTR(31, 1));
    Cmd1(0x20, RGB15(0, 0, 31));
    Quad(-1.0, 0.0, 0.0, 1.0, 0, 0, 0, 0, 0); /* top left quarter: x 0-159, y 0-119 */
    EndScene(0);
    CHECK(gpu3d_tv_shown() == (HW_TV_ON | (0x1F << 8)));
    gpu3d_get_tv_line(0, c, a);
    CHECK(a[0] == 31 && (c[0] & 0x7FFF) == RGB15(0, 0, 31) && a[159] == 31 && a[160] == 0);
    gpu3d_get_tv_line(119, c, a);
    CHECK(a[0] == 31);
    gpu3d_get_tv_line(120, c, a);
    CHECK(a[0] == 0);
    /* the DS line shows the middle 256x192: tv (32, 24) is DS (0, 0) */
    CHECK_PX(0, 0, RGB15(0, 0, 31), 31);
    CHECK_PX(127, 95, RGB15(0, 0, 31), 31);
    CHECK_PX(128, 95, 0, 0);
    CHECK_PX(127, 96, 0, 0);

    /* the tv viewport carries over to the next tv frame, and VIEWPORT commands (BeginScene
     * sends one) don't change it */
    BeginScene(0);
    gpu3d_tv_set_screen(HW_TV_ON);
    Cmd1(0x29, ATTR(31, 1));
    Cmd1(0x20, RGB15(0, 31, 0));
    Quad(0.0, -1.0, 1.0, 0.0, 0, 0, 0, 0, 0); /* bottom right quarter: x 160-319, y 120-239 */
    EndScene(0);
    gpu3d_get_tv_line(239, c, a);
    CHECK(a[159] == 0 && a[160] == 31 && (c[319] & 0x7FFF) == RGB15(0, 31, 0));

    /* the next list does not ask, and drew something: it stays on the tv screen (a scene's
     * first frame can come before its tasks ask, cmd_swap) */
    BeginScene(0);
    Cmd1(0x29, ATTR(31, 1));
    Cmd1(0x20, RGB15(31, 0, 0));
    Quad(-1.0, 0.0, 0.0, 1.0, 0, 0, 0, 0, 0);
    EndScene(0);
    CHECK(gpu3d_tv_shown() == HW_TV_ON);
    /* the one after it does not ask either: a DS frame again, and the tv viewport is gone.
     * Its polygons were projected with the tv viewport, and are scaled to the DS screen. */
    BeginScene(0);
    Cmd1(0x29, ATTR(31, 1));
    Cmd1(0x20, RGB15(31, 0, 0));
    Quad(-1.0, 0.0, 0.0, 1.0, 0, 0, 0, 0, 0);
    EndScene(0);
    CHECK(gpu3d_tv_shown() == 0);
    CHECK_PX(127, 95, RGB15(31, 0, 0), 31);
    CHECK_PX(128, 95, 0, 0);
    CHECK_PX(127, 96, 0, 0);
    /* and the frame after it projects with the DS viewport */
    BeginScene(0);
    Cmd1(0x29, ATTR(31, 1));
    Cmd1(0x20, RGB15(31, 0, 0));
    Quad(-1.0, 0.0, 0.0, 1.0, 0, 0, 0, 0, 0);
    EndScene(0);
    CHECK_PX(127, 95, RGB15(31, 0, 0), 31);
    CHECK_PX(128, 95, 0, 0);
    /* a DS frame on the tv screen sits at (32, 24) */
    gpu3d_get_tv_line(24, c, a);
    CHECK(a[31] == 0 && a[32] == 31 && a[159] == 31 && a[160] == 0);
    gpu3d_get_tv_line(23, c, a);
    CHECK(a[32] == 0);
}

/* tv layout at each hw_tv_scale: the quarter quad covers a quarter of the scaled picture, the
 * DS line still shows the middle 256x192, and a frame of one scale is read at another */
static void TestTvScales(void) {
    static u16 c[HW_TV_W * HW_TV_MAX_SCALE];
    static u8 a[HW_TV_W * HW_TV_MAX_SCALE];
    int s;
    for (s = 1; s <= HW_TV_MAX_SCALE; s++) {
        hw_tv_scale = s;
        BeginScene(0);
        gpu3d_tv_set_viewport(0, 0, HW_TV_W - 1, HW_TV_H - 1);
        gpu3d_tv_set_screen(HW_TV_ON | (0x1F << 8));
        Cmd1(0x29, ATTR(31, 1));
        Cmd1(0x20, RGB15(0, 0, 31));
        Quad(-1.0, 0.0, 0.0, 1.0, 0, 0, 0, 0, 0); /* top left quarter */
        EndScene(0);
        gpu3d_get_tv_line(0, c, a);
        CHECK(a[0] == 31 && (c[0] & 0x7FFF) == RGB15(0, 0, 31) && a[160 * s - 1] == 31 && a[160 * s] == 0);
        gpu3d_get_tv_line(120 * s - 1, c, a);
        CHECK(a[0] == 31);
        gpu3d_get_tv_line(120 * s, c, a);
        CHECK(a[0] == 0);
        CHECK_PX(127, 95, RGB15(0, 0, 31), 31);
        CHECK_PX(128, 95, 0, 0);
        CHECK_PX(127, 96, 0, 0);
    }
    /* the frame rendered at the largest scale, read at 1 and 3 */
    hw_tv_scale = 1;
    gpu3d_get_tv_line(119, c, a);
    CHECK(a[159] == 31 && a[160] == 0);
    if (HW_TV_MAX_SCALE >= 3) {
        hw_tv_scale = 3;
        gpu3d_get_tv_line(359, c, a);
        CHECK(a[479] == 31 && a[480] == 0);
        gpu3d_get_tv_line(360, c, a);
        CHECK(a[0] == 0);
    }
    /* a list built at one scale and shown at another is refitted (cmd_swap) */
    hw_tv_scale = 2;
    BeginScene(0);
    gpu3d_tv_set_screen(HW_TV_ON);
    Cmd1(0x29, ATTR(31, 1));
    Cmd1(0x20, RGB15(0, 31, 0));
    Quad(0.0, -1.0, 1.0, 0.0, 0, 0, 0, 0, 0); /* bottom right quarter */
    hw_tv_scale = HW_TV_MAX_SCALE;
    EndScene(0);
    gpu3d_get_tv_line(HW_TV_H * HW_TV_MAX_SCALE - 1, c, a);
    CHECK(a[160 * HW_TV_MAX_SCALE - 1] == 0 && a[160 * HW_TV_MAX_SCALE] == 31 &&
          (c[HW_TV_W * HW_TV_MAX_SCALE - 1] & 0x7FFF) == RGB15(0, 31, 0));
    /* back to the DS screen at scale 1 for the tests after (two lists that draw and don't ask) */
    hw_tv_scale = 1;
    for (s = 0; s < 2; s++) {
        BeginScene(0);
        Cmd1(0x29, ATTR(31, 1));
        Quad(-0.1, -0.1, 0.1, 0.1, 0, 0, 0, 0, 0);
        EndScene(0);
    }
    CHECK(gpu3d_tv_shown() == 0);
}

/* hw_tex_filter: a texture repeated in S or T (a world texture) is sampled bilinearly; one
 * clamped in both stays nearest. 8x8 direct color, columns 0-3 black (column 3 transparent in
 * the second texture), 4-7 white; 16 pixels a texel from x 64. */
static void TestBilinear(void) {
    u32 ofs = 0x4000;
    int pass, i, j;
    u16 c;
    u8 a;
    for (pass = 0; pass < 2; pass++) {
        for (j = 0; j < 8; j++) {
            for (i = 0; i < 8; i++) {
                u16 v = i >= 4 ? 0xFFFF : (pass && i == 3) ? RGB15(31, 0, 0) : 0x8000;
                s_texMem[ofs + (j * 8 + i) * 2] = (u8)v;
                s_texMem[ofs + (j * 8 + i) * 2 + 1] = (u8)(v >> 8);
            }
        }
        /* repeat S: filtered */
        hw_tex_filter = 1;
        BeginScene(1);
        Cmd1(0x29, ATTR(31, 1));
        Cmd1(0x2A, (ofs >> 3) | (7u << 26) | (1u << 16));
        Cmd1(0x20, RGB15(31, 31, 31));
        Quad(-0.5, -0.5, 0.5, 0.5, 0, 0, 0, 8, 8);
        EndScene(0);
        if (!pass) {
            /* x 128: 3.53 texels after the half texel, about half of each */
            GetPx(128, 100, &c, &a);
            CHECK(a == 31 && (c & 31) >= 13 && (c & 31) <= 19 && ((c >> 10) & 31) == (c & 31));
            CHECK_PX(64 + 2 * 16 + 8, 100, RGB15(0, 0, 0), 31); /* a texel's centre: its own color */
            CHECK_PX(64 + 5 * 16 + 8, 100, RGB15(31, 31, 31), 31);
        } else {
            /* the transparent texel's red stays out; opaque where half the weight or more is */
            CHECK_PX(128, 100, RGB15(31, 31, 31), 31);
            CHECK_PX(130, 100, RGB15(31, 31, 31), 31);
            CHECK_PX(124, 100, 0, 0);
        }
        /* clamped in both: nearest, as with the filter off */
        BeginScene(1);
        Cmd1(0x29, ATTR(31, 1));
        Cmd1(0x2A, (ofs >> 3) | (7u << 26));
        Cmd1(0x20, RGB15(31, 31, 31));
        Quad(-0.5, -0.5, 0.5, 0.5, 0, 0, 0, 8, 8);
        EndScene(0);
        CHECK_PX(128, 100, RGB15(31, 31, 31), 31);
        CHECK_PX(127, 100, 0, pass ? 0 : 31);
        /* filter off: the repeated texture is nearest */
        hw_tex_filter = 0;
        BeginScene(1);
        Cmd1(0x29, ATTR(31, 1));
        Cmd1(0x2A, (ofs >> 3) | (7u << 26) | (1u << 16));
        Cmd1(0x20, RGB15(31, 31, 31));
        Quad(-0.5, -0.5, 0.5, 0.5, 0, 0, 0, 8, 8);
        EndScene(0);
        CHECK_PX(128, 100, RGB15(31, 31, 31), 31);
        CHECK_PX(127, 100, 0, pass ? 0 : 31);
    }
}

int main(void) {
    gpu3d_reset();
    TestFlatTriangle();
    TestCulling();
    TestDirectTexture();
    TestPaletteTexture();
    TestDepth();
    TestTranslucent();
    TestA3I5();
    Test4x4();
    TestPackedFifo();
    TestKeepFrame();
    TestMatrices();
    TestPerspective();
    TestFogAndEdge();
    TestShadow();
    TestFifoIrq();
    TestTvScreen();
    TestTvScales();
    TestBilinear();
    printf("%d/%d checks passed\n", s_checks - s_fail, s_checks);
    return s_fail ? 1 : 0;
}
