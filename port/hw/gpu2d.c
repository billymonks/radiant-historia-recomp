/*
 * 2D engines A and B, display output, display capture and master brightness.
 *
 * gpu2d_render_line(y) draws line y of both engines. In the tv layout (hw.h) it also draws the rows
 * of the 320x240 picture that belong to that line. hw_tv_scale N repeats each 2D pixel N times.
 *
 * Line buffers are BGR555, bit 15 set for opaque pixels.
 *
 * With HW_GPU_EXTERNAL nothing is drawn here: the registers of each line are collected and handed
 * to the backend at V-blank.
 */

#include "hw.h"
#include "state.h"

#include <string.h>
#include <stdlib.h>

#define SCR_W 256
#define SCR_H 192
#define LINE_W (HW_TV_WMAX * HW_TV_MAX_SCALE) /* room for a scaled tv row */
#ifndef HW_GPU_EXTERNAL
#define FB_PIXELS (SCR_W * SCR_H)
#define TV_FB_PIXELS (HW_TV_WMAX * HW_TV_H * HW_TV_MAX_SCALE * HW_TV_MAX_SCALE)
#else
#define FB_PIXELS 1 /* nothing is drawn here */
#define TV_FB_PIXELS 1
#endif

/* Register offsets inside an engine block (0x04000000 / 0x04001000). */
#define R_DISPCNT 0x00
#define R_BGCNT(n) (0x08 + 2 * (n))
#define R_BGHOFS(n) (0x10 + 4 * (n))
#define R_BGVOFS(n) (0x12 + 4 * (n))
#define R_BGPA(i) (0x20 + 0x10 * (i)) /* i = 0 for BG2, 1 for BG3 */
#define R_BGPB(i) (0x22 + 0x10 * (i))
#define R_BGPC(i) (0x24 + 0x10 * (i))
#define R_BGPD(i) (0x26 + 0x10 * (i))
#define R_BGX(i) (0x28 + 0x10 * (i))
#define R_BGY(i) (0x2C + 0x10 * (i))
#define R_WIN0H 0x40
#define R_WIN0V 0x44
#define R_WININ 0x48
#define R_WINOUT 0x4A
#define R_MOSAIC 0x4C
#define R_BLDCNT 0x50
#define R_BLDALPHA 0x52
#define R_BLDY 0x54
#define R_DISPCAPCNT 0x64
#define R_MMEMFIFO 0x68
#define R_MASTERBRIGHT 0x6C
#define REG_WORDS (0x70 / 4)

#define POWCNT1_ADDR 0x04000304u

/* DISPCNT bits */
#define DC_BG0_3D 0x00000008u
#define DC_OBJ_1D 0x00000010u
#define DC_OBJ_BMP_256 0x00000020u
#define DC_OBJ_BMP_1D 0x00000040u
#define DC_FORCED_BLANK 0x00000080u
#define DC_OBJ_ON 0x00001000u
#define DC_WIN0 0x00002000u
#define DC_OBJWIN 0x00008000u
#define DC_BG_EXTPAL 0x40000000u
#define DC_OBJ_EXTPAL 0x80000000u

/* DISPCAPCNT bits */
#define CAP_SRC_A_3D 0x01000000u
#define CAP_SRC_B_FIFO 0x02000000u
#define CAP_ENABLE 0x80000000u

#define WHITE 0x7FFF
#define OPAQUE 0x8000

/* Layer ids for BLDCNT/window bits. */
#define LAYER_OBJ 4
#define LAYER_BD 5

enum { BGK_NONE, BGK_TEXT, BGK_AFFINE, BGK_EXT, BGK_LARGE, BGK_3D };
enum { AFF_TILE8, AFF_TILE16, AFF_BMP8, AFF_BMP16, AFF_LARGE };
enum { OBJK_NORMAL, OBJK_SEMI, OBJK_BITMAP };

typedef struct Engine {
    u32 reg[REG_WORDS];
    s32 refX[2], refY[2]; /* internal affine reference points of BG2/BG3 (20.8) */
    s32 mosX[2], mosY[2]; /* reference points at the start of the current mosaic row */
    u16 fb[FB_PIXELS];
} Engine;

static Engine s_eng[2];
#ifdef HW_GPU_EXTERNAL
static u32 s_regWrites[2]; /* register writes so far, per engine */
#endif
static u32 s_powcnt1;
/* POWCNT1's display swap (bit 15) as the last frame was drawn with, taken at the start of V-blank.
 * The game's V-blank handler may change it for the next frame before this one is read; it does so
 * every frame while it draws 3D on both screens. */
static u32 s_fbSwap;
static int s_capActive;

#define FIFO_SIZE 4096
static u16 s_fifo[FIFO_SIZE];
static u32 s_fifoRd, s_fifoWr;

/* Per-line scratch buffers. */
static u16 s_bg[4][LINE_W];
static u8 s_bg3dAlpha[LINE_W];
static u16 s_3dColor[LINE_W];
static u8 s_3dAlpha[LINE_W];
static u16 s_obj[LINE_W];
static u8 s_objPrio[LINE_W];
static u8 s_objKind[LINE_W];
static u8 s_objAlpha[LINE_W];
static u8 s_objWin[LINE_W];
static u8 s_win[LINE_W];
static u16 s_line[LINE_W];
static u8 s_lineBd[LINE_W]; /* the backdrop shows at this pixel */
static u16 s_fifoLine[SCR_W];
static u16 s_vramLine[SCR_W];

/* tv layout: the tv screen being drawn, its HW_TV_* bits (taken at line 0), and whether the last
 * frame was a complete tv screen */
static u16 s_tvFb[TV_FB_PIXELS];
static u32 s_tvBits;
static BOOL s_tvReady;

/* The tv screen's width, and the column of DS pixel 0 on it */
static int TvW(void) {
    return HW_TV_FRAME_W(s_tvBits);
}
static int TvOrgX(void) {
    return HW_TV_ORIGIN_X + HW_TV_SIDE(s_tvBits);
}

static const u8 kObjW[3][4] = { { 8, 16, 32, 64 }, { 16, 32, 32, 64 }, { 8, 8, 16, 32 } };
static const u8 kObjH[3][4] = { { 8, 16, 32, 64 }, { 8, 8, 16, 32 }, { 16, 32, 32, 64 } };

/* Writable bits per register word. Word 1 (DISPSTAT) and 0x60 (DISP3DCNT) belong elsewhere. */
static const u32 kWriteMask[REG_WORDS] = {
    0xFFFFFFFF, 0x00000000, 0xFFFFFFFF, 0xFFFFFFFF, /* DISPCNT, -, BG0/1CNT, BG2/3CNT */
    0x01FF01FF, 0x01FF01FF, 0x01FF01FF, 0x01FF01FF, /* BG0-3 HOFS/VOFS */
    0xFFFFFFFF, 0xFFFFFFFF, 0x0FFFFFFF, 0x0FFFFFFF, /* BG2 PA/PB, PC/PD, X, Y */
    0xFFFFFFFF, 0xFFFFFFFF, 0x0FFFFFFF, 0x0FFFFFFF, /* BG3 PA/PB, PC/PD, X, Y */
    0xFFFFFFFF, 0xFFFFFFFF, 0x3F3F3F3F, 0x0000FFFF, /* WIN0H/1H, WIN0V/1V, WININ/OUT, MOSAIC */
    0x1F1F3FFF, 0x0000001F, 0x00000000, 0x00000000, /* BLDCNT/BLDALPHA, BLDY */
    0x00000000, 0xEF3F1F1F, 0x00000000, 0x0000C01F, /* -, DISPCAPCNT, FIFO, MASTER_BRIGHT */
};
#define DISPCNT_B_MASK 0xC0B1FFF7u

/* ---- Small helpers ---- */

static u16 Rd16(const u8 *p) {
    return (u16)(p[0] | (p[1] << 8));
}

static u32 Reg32(const Engine *g, u32 ofs) {
    /* RH_FORCEBG=1 shows every BG and the OBJ layer whatever DISPCNT says (debug). */
    static int force = -1;
    if (force < 0) force = getenv("RH_FORCEBG") != NULL;
    if (ofs == 0 && force) return g->reg[0] | 0x1F00;
    return g->reg[ofs >> 2];
}

static u16 Reg16(const Engine *g, u32 ofs) {
    return (u16)(g->reg[ofs >> 2] >> ((ofs & 2) * 8));
}

static s32 Sext28(u32 v) {
    return (s32)(v << 4) >> 4;
}

static int Min16(int v) {
    return v > 16 ? 16 : v;
}

static u8 BgRead8(int e, u32 ofs) {
    const u8 *p = vram_bg_ptr(e, ofs);
    return p ? *p : 0;
}

static u16 BgRead16(int e, u32 ofs) {
    const u8 *p = vram_bg_ptr(e, ofs);
    return p ? Rd16(p) : 0;
}

static u8 ObjRead8(int e, u32 ofs) {
    const u8 *p = vram_obj_ptr(e, ofs);
    return p ? *p : 0;
}

static u16 ObjRead16(int e, u32 ofs) {
    const u8 *p = vram_obj_ptr(e, ofs);
    return p ? Rd16(p) : 0;
}

static u16 Pal16(const u8 *pal, u32 idx) {
    return Rd16(pal + idx * 2) & 0x7FFF;
}

/* Extended BG palette: slot 0-3, entry = palette * 256 + index. */
static u16 BgExtPal(int e, int slot, u32 entry) {
    const u8 *p = vram_bg_extpal_ptr(e, (u32)slot * 0x2000 + entry * 2);
    return p ? (u16)(Rd16(p) & 0x7FFF) : 0;
}

static u16 ObjExtPal(int e, u32 entry) {
    const u8 *p = vram_obj_extpal_ptr(e, entry * 2);
    return p ? (u16)(Rd16(p) & 0x7FFF) : 0;
}

static u16 Blend(u16 a, u16 b, int eva, int evb) {
    int r = ((a & 31) * eva + (b & 31) * evb) >> 4;
    int g = (((a >> 5) & 31) * eva + ((b >> 5) & 31) * evb) >> 4;
    int bl = (((a >> 10) & 31) * eva + ((b >> 10) & 31) * evb) >> 4;
    if (r > 31) r = 31;
    if (g > 31) g = 31;
    if (bl > 31) bl = 31;
    return (u16)(r | (g << 5) | (bl << 10));
}

/* 3D layer over a 2nd target: weights (alpha + 1) / 32 and (31 - alpha) / 32. */
static u16 Blend3d(u16 a, u16 b, int alpha) {
    int eva = alpha + 1, evb = 31 - alpha;
    int r = ((a & 31) * eva + (b & 31) * evb) >> 5;
    int g = (((a >> 5) & 31) * eva + ((b >> 5) & 31) * evb) >> 5;
    int bl = (((a >> 10) & 31) * eva + ((b >> 10) & 31) * evb) >> 5;
    return (u16)(r | (g << 5) | (bl << 10));
}

static u16 Brighten(u16 c, int evy) {
    int r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    r += ((31 - r) * evy) >> 4;
    g += ((31 - g) * evy) >> 4;
    b += ((31 - b) * evy) >> 4;
    return (u16)(r | (g << 5) | (b << 10));
}

static u16 Darken(u16 c, int evy) {
    int r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    r -= (r * evy) >> 4;
    g -= (g * evy) >> 4;
    b -= (b * evy) >> 4;
    return (u16)(r | (g << 5) | (b << 10));
}

static int Clamp(int v, int lo, int hi) {
    return v < lo ? lo : v > hi ? hi : v;
}

/* v mod m, never negative */
static int Mod(int v, int m) {
    v %= m;
    return v < 0 ? v + m : v;
}

/* Window range test; lo > hi wraps around. */
static int InRange(int v, int lo, int hi) {
    return lo <= hi ? (v >= lo && v < hi) : (v >= lo || v < hi);
}

/* ---- Main memory display FIFO ---- */

static void FifoPush(u16 v) {
    if (s_fifoWr - s_fifoRd < FIFO_SIZE) {
        s_fifo[s_fifoWr & (FIFO_SIZE - 1)] = v;
        s_fifoWr++;
    }
}

static void FifoPopLine(u16 *out) {
    int x;
    for (x = 0; x < SCR_W; x++) {
        if (s_fifoRd != s_fifoWr) {
            out[x] = s_fifo[s_fifoRd & (FIFO_SIZE - 1)];
            s_fifoRd++;
        } else {
            out[x] = 0;
        }
    }
}

/* ---- BG layers ---- */

static int BgKind(int e, u32 dispcnt, int bg) {
    int mode = (int)(dispcnt & 7);
    switch (bg) {
    case 0:
        return (e == 0 && (dispcnt & DC_BG0_3D)) ? BGK_3D : BGK_TEXT;
    case 1:
        return mode == 6 ? BGK_NONE : BGK_TEXT;
    case 2:
        switch (mode) {
        case 0: case 1: case 3: return BGK_TEXT;
        case 2: case 4: return BGK_AFFINE;
        case 5: return BGK_EXT;
        case 6: return e == 0 ? BGK_LARGE : BGK_NONE;
        default: return BGK_NONE;
        }
    default:
        switch (mode) {
        case 0: return BGK_TEXT;
        case 1: case 2: return BGK_AFFINE;
        case 3: case 4: case 5: return BGK_EXT;
        default: return BGK_NONE;
        }
    }
}

/* BG layers and OBJs draw w pixels of line y starting at DS column x0: 0 and 256 for the DS screen,
 * a negative x0 for a tv row. */
static void DrawTextBg(int e, const Engine *g, int bg, int y, int x0, int w, u16 *out) {
    u32 dispcnt = Reg32(g, R_DISPCNT);
    u16 cnt = Reg16(g, R_BGCNT(bg));
    int hofs = Reg16(g, R_BGHOFS(bg)) & 0x1FF;
    int vofs = Reg16(g, R_BGVOFS(bg)) & 0x1FF;
    int size = cnt >> 14;
    int wmask = (size & 1) ? 511 : 255;
    int hmask = (size & 2) ? 511 : 255;
    u32 charBase = ((cnt >> 2) & 0xFu) * 0x4000;
    u32 scrBase = ((cnt >> 8) & 0x1Fu) * 0x800;
    int is8 = (cnt & 0x80) != 0;
    int extpal = is8 && (dispcnt & DC_BG_EXTPAL);
    int slot = (bg < 2 && (cnt & 0x2000)) ? bg + 2 : bg;
    const u8 *pal = hw_palette + e * 0x400;
    u32 rowBase;
    int sy, ty, i, lastCol = -1;
    u16 entry = 0;

    if (e == 0) {
        charBase += ((dispcnt >> 24) & 7) * 0x10000;
        scrBase += ((dispcnt >> 27) & 7) * 0x10000;
    }
    if (cnt & 0x40) {
        int mosV = ((Reg16(g, R_MOSAIC) >> 4) & 0xF) + 1;
        y -= Mod(y, mosV);
    }
    sy = (y + vofs) & hmask;
    ty = sy & 7;
    rowBase = scrBase + (u32)((sy & 255) >> 3) * 64;
    if (sy & 256) {
        rowBase += size == 3 ? 0x1000 : 0x800;
    }

    for (i = 0; i < w; i++) {
        int sx = (x0 + i + hofs) & wmask;
        int col = sx >> 3;
        int px, py;
        u32 tile;
        if (col != lastCol) {
            u32 a = rowBase + (u32)(col & 31) * 2;
            if (sx & 256) {
                a += 0x800;
            }
            entry = BgRead16(e, a);
            lastCol = col;
        }
        px = (entry & 0x400) ? 7 - (sx & 7) : (sx & 7);
        py = (entry & 0x800) ? 7 - ty : ty;
        tile = entry & 0x3FFu;
        if (is8) {
            u8 idx = BgRead8(e, charBase + tile * 64 + (u32)(py * 8 + px));
            if (!idx) {
                out[i] = 0;
                continue;
            }
            out[i] = (u16)((extpal ? BgExtPal(e, slot, (u32)(entry >> 12) * 256 + idx) : Pal16(pal, idx)) | OPAQUE);
        } else {
            u8 b = BgRead8(e, charBase + tile * 32 + (u32)(py * 4 + (px >> 1)));
            int idx = (px & 1) ? (b >> 4) : (b & 0xF);
            if (!idx) {
                out[i] = 0;
                continue;
            }
            out[i] = (u16)(Pal16(pal, (u32)(entry >> 12) * 16 + (u32)idx) | OPAQUE);
        }
    }
}

/* (rx, ry) is the line's reference point (20.8) at DS column 0. */
static void DrawAffineBg(int e, const Engine *g, int bg, int kind, s32 rx, s32 ry, int x0, int w, u16 *out) {
    u32 dispcnt = Reg32(g, R_DISPCNT);
    u16 cnt = Reg16(g, R_BGCNT(bg));
    int i = bg - 2;
    s32 pa = (s16)Reg16(g, R_BGPA(i));
    s32 pc = (s16)Reg16(g, R_BGPC(i));
    int wrap = (cnt & 0x2000) != 0;
    int size = cnt >> 14;
    int extpal = (dispcnt & DC_BG_EXTPAL) != 0;
    u32 charBase = ((cnt >> 2) & 0xFu) * 0x4000;
    u32 scrBase = ((cnt >> 8) & 0x1Fu) * 0x800;
    u32 bmpBase = ((cnt >> 8) & 0x1Fu) * 0x4000;
    const u8 *pal = hw_palette + e * 0x400;
    int bw, h, x;

    if (e == 0) {
        charBase += ((dispcnt >> 24) & 7) * 0x10000;
        scrBase += ((dispcnt >> 27) & 7) * 0x10000;
    }
    switch (kind) {
    case AFF_BMP8:
    case AFF_BMP16:
        bw = size == 0 ? 128 : size == 1 ? 256 : 512;
        h = size == 0 ? 128 : size == 3 ? 512 : 256;
        break;
    case AFF_LARGE:
        bw = (size & 1) ? 1024 : 512;
        h = (size & 1) ? 512 : 1024;
        break;
    default:
        bw = h = 128 << size;
        break;
    }

    rx += pa * x0;
    ry += pc * x0;
    for (x = 0; x < w; x++, rx += pa, ry += pc) {
        s32 px = rx >> 8, py = ry >> 8;
        u16 c = 0;
        u8 idx;
        if (wrap) {
            px &= bw - 1;
            py &= h - 1;
        } else if (px < 0 || py < 0 || px >= bw || py >= h) {
            out[x] = 0;
            continue;
        }
        switch (kind) {
        case AFF_TILE8: {
            u8 tile = BgRead8(e, scrBase + (u32)((py >> 3) * (bw >> 3) + (px >> 3)));
            idx = BgRead8(e, charBase + (u32)tile * 64 + (u32)((py & 7) * 8 + (px & 7)));
            if (idx) {
                c = (u16)(Pal16(pal, idx) | OPAQUE);
            }
            break;
        }
        case AFF_TILE16: {
            u16 ent = BgRead16(e, scrBase + (u32)((py >> 3) * (bw >> 3) + (px >> 3)) * 2);
            int tx = (ent & 0x400) ? 7 - (px & 7) : (px & 7);
            int ty = (ent & 0x800) ? 7 - (py & 7) : (py & 7);
            idx = BgRead8(e, charBase + (ent & 0x3FFu) * 64 + (u32)(ty * 8 + tx));
            if (idx) {
                c = (u16)((extpal ? BgExtPal(e, bg, (u32)(ent >> 12) * 256 + idx) : Pal16(pal, idx)) | OPAQUE);
            }
            break;
        }
        case AFF_BMP8:
            idx = BgRead8(e, bmpBase + (u32)(py * bw + px));
            if (idx) {
                c = (u16)(Pal16(pal, idx) | OPAQUE);
            }
            break;
        case AFF_BMP16:
            c = BgRead16(e, bmpBase + (u32)(py * bw + px) * 2);
            if (!(c & OPAQUE)) {
                c = 0;
            }
            break;
        default: /* AFF_LARGE */
            idx = BgRead8(e, (u32)(py * bw + px));
            if (idx) {
                c = (u16)(Pal16(pal, idx) | OPAQUE);
            }
            break;
        }
        out[x] = c;
    }
}

/* s_3dColor holds the 3D line: w pixels, the DS line or a tv row at `scale`. */
static void Draw3dBg(const Engine *g, int w, int scale, u16 *out) {
    int hofs = (Reg16(g, R_BGHOFS(0)) & 0x1FF) * scale, wrap = (w > 0x200 * scale ? 0x400 : 0x200) * scale;
    int x;
    for (x = 0; x < w; x++) {
        int sx = x + hofs; /* at most one wrap: w and hofs are each at most wrap */
        if (sx >= wrap) sx -= wrap;
        if (sx < w && s_3dAlpha[sx]) {
            out[x] = (u16)((s_3dColor[sx] & 0x7FFF) | OPAQUE);
            s_bg3dAlpha[x] = (u8)(s_3dAlpha[sx] > 31 ? 31 : s_3dAlpha[sx]);
        } else {
            out[x] = 0;
            s_bg3dAlpha[x] = 0;
        }
    }
}

static void MosaicH(u16 *line, int size, int w) {
    int x;
    if (size <= 1) {
        return;
    }
    for (x = 0; x < w; x++) {
        line[x] = line[x - x % size];
    }
}

/* ---- OBJ layer ---- */

/* Fetches texel (tx, ty) of an OBJ. Returns 0 for a transparent texel. */
static int ObjTexel(int e, u32 dispcnt, const u8 *pal, u16 a0, u16 a2, int mode, int w, int tx, int ty, u16 *out) {
    u32 tile = a2 & 0x3FFu;
    u32 addr;
    if (mode == 3) {
        u16 c;
        if (dispcnt & DC_OBJ_BMP_1D) {
            addr = tile * (128u << ((dispcnt >> 22) & 1)) + (u32)(ty * w + tx) * 2;
        } else if (dispcnt & DC_OBJ_BMP_256) {
            addr = (tile & 0x1F) * 0x10 + (tile & 0x3E0) * 0x80 + (u32)(ty * 512 + tx * 2);
        } else {
            addr = (tile & 0x0F) * 0x10 + (tile & 0x3F0) * 0x80 + (u32)(ty * 256 + tx * 2);
        }
        c = ObjRead16(e, addr);
        if (!(c & 0x8000)) {
            return 0;
        }
        *out = c & 0x7FFF;
        return 1;
    }
    if (a0 & 0x2000) {
        u8 idx;
        if (dispcnt & DC_OBJ_1D) {
            addr = (tile << (5 + ((dispcnt >> 20) & 3))) + (u32)((ty >> 3) * (w >> 3) + (tx >> 3)) * 64;
        } else {
            addr = tile * 32 + (u32)(ty >> 3) * 1024 + (u32)(tx >> 3) * 64;
        }
        idx = ObjRead8(e, addr + (u32)((ty & 7) * 8 + (tx & 7)));
        if (!idx) {
            return 0;
        }
        *out = (dispcnt & DC_OBJ_EXTPAL) ? ObjExtPal(e, (u32)(a2 >> 12) * 256 + idx) : Pal16(pal, idx);
        return 1;
    } else {
        u8 b;
        int idx;
        if (dispcnt & DC_OBJ_1D) {
            addr = (tile << (5 + ((dispcnt >> 20) & 3))) + (u32)((ty >> 3) * (w >> 3) + (tx >> 3)) * 32;
        } else {
            addr = tile * 32 + (u32)(ty >> 3) * 1024 + (u32)(tx >> 3) * 32;
        }
        b = ObjRead8(e, addr + (u32)((ty & 7) * 4 + ((tx & 7) >> 1)));
        idx = (tx & 1) ? (b >> 4) : (b & 0xF);
        if (!idx) {
            return 0;
        }
        *out = Pal16(pal, (u32)(a2 >> 12) * 16 + (u32)idx);
        return 1;
    }
}

int hw_tv_sub_dx; /* hw.h */

/* Engine B's part of a tv row is drawn hw_tv_sub_dx pixels to the right (TV_PORT_SUB_DX). */
static int SubDx(int e, int w) {
    return e == 1 && w > SCR_W ? hw_tv_sub_dx : 0;
}

static void DrawObjs(int e, const Engine *g, int y, int x0, int w, BOOL on) {
    const int objDx = SubDx(e, w);
    const int objWrap = 512 + (x0 - objDx > -128 ? x0 - objDx : -128);
    u32 dispcnt = Reg32(g, R_DISPCNT);
    const u8 *oam = hw_oam + e * 0x400;
    const u8 *pal = hw_palette + 0x200 + e * 0x400;
    u16 mosaic = Reg16(g, R_MOSAIC);
    int mosH = ((mosaic >> 8) & 0xF) + 1;
    int mosV = ((mosaic >> 12) & 0xF) + 1;
    int i;

    memset(s_obj, 0, sizeof(s_obj));
    memset(s_objPrio, 4, sizeof(s_objPrio));
    memset(s_objKind, 0, sizeof(s_objKind));
    memset(s_objWin, 0, sizeof(s_objWin));
    if (!(dispcnt & DC_OBJ_ON) || !on) {
        return;
    }

    for (i = 0; i < 128; i++) {
        const u8 *o = oam + i * 8;
        u16 a0 = Rd16(o), a1 = Rd16(o + 2), a2 = Rd16(o + 4);
        int affine = (a0 & 0x100) != 0;
        int mosaicOn = (a0 & 0x1000) != 0;
        int mode, shape, ow, h, bw, bh, row, sx, prio, kind, alpha = 0, bx;
        s32 pa = 0x100, pb = 0, pc = 0, pd = 0x100;

        if (!affine && (a0 & 0x200)) {
            continue; /* disabled */
        }
        mode = (a0 >> 10) & 3;
        shape = a0 >> 14;
        if (shape == 3) {
            continue;
        }
        ow = kObjW[shape][a1 >> 14];
        h = kObjH[shape][a1 >> 14];
        bw = ow;
        bh = h;
        if (affine && (a0 & 0x200)) {
            bw <<= 1;
            bh <<= 1;
        }
        row = (y - (a0 & 0xFF)) & 0xFF;
        if (row >= bh) {
            continue;
        }
        if (mosaicOn && mosV > 1) {
            row -= Mod(y, mosV);
            if (row < 0) {
                row = 0;
            }
        }
        sx = a1 & 0x1FF;
        prio = (a2 >> 10) & 3;
        if (mode == 3) {
            alpha = a2 >> 12;
            if (!alpha) {
                continue;
            }
            kind = alpha < 15 ? OBJK_BITMAP : OBJK_NORMAL;
        } else {
            kind = mode == 1 ? OBJK_SEMI : OBJK_NORMAL;
        }
        if (affine) {
            const u8 *m = oam + ((a1 >> 9) & 0x1F) * 0x20;
            pa = (s16)Rd16(m + 0x06);
            pb = (s16)Rd16(m + 0x0E);
            pc = (s16)Rd16(m + 0x16);
            pd = (s16)Rd16(m + 0x1E);
        }

        for (bx = 0; bx < bw; bx++) {
            /* x wraps at 512, and the DS screen shows 0-255. In a tv row the 512 positions start at
             * the row's left end, but not below -128. The margins of a wider row therefore only
             * show engine B's sprites, moved there by objDx. */
            int x = (sx + bx) & 0x1FF, lx, tx, ty, j;
            u16 c;
            if (x >= objWrap) {
                x -= 512;
            }
            j = x - x0 + objDx;
            if (j < 0 || j >= w) {
                continue;
            }
            if (mode != 2 && (s_obj[j] & OPAQUE) && s_objPrio[j] <= prio) {
                continue; /* an earlier OBJ with the same or higher priority owns this pixel */
            }
            lx = bx;
            if (mosaicOn && mosH > 1) {
                lx = bx - Mod(x, mosH);
                if (lx < 0) {
                    lx = 0;
                }
            }
            if (affine) {
                int dx = lx - (bw >> 1), dy = row - (bh >> 1);
                tx = ((pa * dx + pb * dy) >> 8) + (ow >> 1);
                ty = ((pc * dx + pd * dy) >> 8) + (h >> 1);
                if (tx < 0 || ty < 0 || tx >= ow || ty >= h) {
                    continue;
                }
            } else {
                tx = (a1 & 0x1000) ? ow - 1 - lx : lx;
                ty = (a1 & 0x2000) ? h - 1 - row : row;
            }
            if (!ObjTexel(e, dispcnt, pal, a0, a2, mode, ow, tx, ty, &c)) {
                continue;
            }
            if (mode == 2) {
                s_objWin[j] = 1;
                continue;
            }
            s_obj[j] = (u16)(c | OPAQUE);
            s_objPrio[j] = (u8)prio;
            s_objKind[j] = (u8)kind;
            s_objAlpha[j] = (u8)alpha;
        }
    }
}

/* ---- Windows ---- */

/* Pixels off the DS screen (tv rows) take the window of the nearest DS pixel. */
static void BuildWindow(const Engine *g, int y, int x0, int lw, int dx) {
    u32 dispcnt = Reg32(g, R_DISPCNT);
    u16 winin, winout;
    u8 outside, objwin;
    int x, w;

    if (!(dispcnt & 0xE000)) {
        memset(s_win, 0x3F, sizeof(s_win));
        return;
    }
    y = Clamp(y, 0, SCR_H - 1);
    winin = Reg16(g, R_WININ);
    winout = Reg16(g, R_WINOUT);
    outside = winout & 0x3F;
    objwin = (winout >> 8) & 0x3F;
    for (x = 0; x < lw; x++) {
        s_win[x] = ((dispcnt & DC_OBJWIN) && s_objWin[x]) ? objwin : outside;
    }
    /* Window 1 first, so that window 0 takes precedence. */
    for (w = 1; w >= 0; w--) {
        u16 hr, vr;
        u8 m;
        int x1, x2;
        if (!(dispcnt & (DC_WIN0 << w))) {
            continue;
        }
        hr = Reg16(g, R_WIN0H + 2 * w);
        vr = Reg16(g, R_WIN0V + 2 * w);
        if (!InRange(y, vr >> 8, vr & 0xFF)) {
            continue;
        }
        m = (winin >> (8 * w)) & 0x3F;
        x1 = hr >> 8;
        x2 = hr & 0xFF;
        for (x = 0; x < lw; x++) {
            if (InRange(Clamp(x0 + x - dx, 0, SCR_W - 1), x1, x2)) {
                s_win[x] = m;
            }
        }
    }
}

/* ---- Compositing ---- */

/* One line's layers, from ComposeLayers to ComposeMix */
typedef struct LineLayers {
    BOOL blank; /* forced blank */
    BOOL is3d;  /* BG0 is the 3D layer, which ComposeMix draws */
    int n, prio[4], order[4];
} LineLayers;

/* Draws the BGs except the 3D one, the OBJs and the window of line y: w pixels from x0. layers has
 * a bit for each of BG0-3 and OBJ. rx and ry are the affine reference points of BG2 and BG3, or
 * NULL for the DS line's own. */
static void ComposeLayers(int e, const Engine *g, int y, int x0, int w, int layers, const s32 *rx, const s32 *ry,
                          LineLayers *L) {
    u32 dispcnt = Reg32(g, R_DISPCNT);
    u16 mosaic = Reg16(g, R_MOSAIC);
    int mosH = (mosaic & 0xF) + 1;
    int kinds[4], *prio = L->prio;
    int bg, p;

    L->n = 0;
    L->blank = (dispcnt & DC_FORCED_BLANK) != 0;
    if (L->blank) {
        return;
    }

    for (bg = 0; bg < 4; bg++) {
        u16 cnt = Reg16(g, R_BGCNT(bg));
        int k = ((dispcnt & (0x100u << bg)) && (layers & (1 << bg))) ? BgKind(e, dispcnt, bg) : BGK_NONE;
        int a = bg - 2, mos = (cnt & 0x40) != 0;
        s32 ax = 0, ay = 0;
        if (a >= 0) {
            ax = rx ? rx[a] : mos ? g->mosX[a] : g->refX[a];
            ay = ry ? ry[a] : mos ? g->mosY[a] : g->refY[a];
        }
        kinds[bg] = k;
        prio[bg] = cnt & 3;
        switch (k) {
        case BGK_TEXT:
            DrawTextBg(e, g, bg, y, x0, w, s_bg[bg]);
            break;
        case BGK_AFFINE:
            DrawAffineBg(e, g, bg, AFF_TILE8, ax, ay, x0, w, s_bg[bg]);
            break;
        case BGK_EXT:
            DrawAffineBg(e, g, bg, !(cnt & 0x80) ? AFF_TILE16 : (cnt & 4) ? AFF_BMP16 : AFF_BMP8, ax, ay, x0, w,
                         s_bg[bg]);
            break;
        case BGK_LARGE:
            DrawAffineBg(e, g, bg, AFF_LARGE, ax, ay, x0, w, s_bg[bg]);
            break;
        default:
            break; /* BGK_3D: ComposeMix */
        }
        if (k != BGK_NONE && k != BGK_3D && (cnt & 0x40)) {
            MosaicH(s_bg[bg], mosH, w);
        }
    }
    L->is3d = kinds[0] == BGK_3D;
    for (p = 0; p < 4; p++) {
        for (bg = 0; bg < 4; bg++) {
            if (kinds[bg] != BGK_NONE && prio[bg] == p) {
                L->order[L->n++] = bg;
            }
        }
    }

    DrawObjs(e, g, y, x0, w, (layers & 0x10) != 0);
    BuildWindow(g, y, x0, w, SubDx(e, w));
}

/* Draws the 3D layer from s_3dColor and blends the line's layers. Writes w * scale pixels to
 * out. `under`: for a tv row over the other engine, that engine's pixels, used as the backdrop.
 * s_lineBd marks where the backdrop shows. */
static void ComposeMix(int e, const Engine *g, const LineLayers *L, int w, int scale, const u16 *under, u16 *out) {
    const u8 *pal = hw_palette + e * 0x400;
    u16 backdrop = Pal16(pal, 0);
    u16 bldcnt = Reg16(g, R_BLDCNT);
    u16 bldalpha = Reg16(g, R_BLDALPHA);
    int effect = (bldcnt >> 6) & 3;
    int eva = Min16(bldalpha & 0x1F);
    int evb = Min16((bldalpha >> 8) & 0x1F);
    int evy = Min16(Reg16(g, R_BLDY) & 0x1F);
    const int *prio = L->prio, *order = L->order;
    int n = L->n, is3d = L->is3d;
    int x, p = 0, sub = 0; /* the 2D pixel of x, and which of its `scale` copies x is */

    w *= scale;
    if (L->blank) {
        for (x = 0; x < w; x++) {
            out[x] = WHITE;
            s_lineBd[x] = 0;
        }
        return;
    }
    if (is3d) {
        Draw3dBg(g, w, scale, s_bg[0]);
    }

    for (x = 0; x < w; x++) {
        u8 wm = s_win[p];
        int l1 = LAYER_BD, l2 = LAYER_BD, got = 0, k;
        u16 bd = under ? under[x] : backdrop;
        u16 c1 = bd, c2 = bd, res;
        int objOk = (s_obj[p] & OPAQUE) && (wm & 0x10);
        int t2;

#define PUSH_LAYER(id, col) \
    do { \
        if (got == 0) { \
            l1 = (id); \
            c1 = (u16)((col) & 0x7FFF); \
        } else { \
            l2 = (id); \
            c2 = (u16)((col) & 0x7FFF); \
        } \
        got++; \
    } while (0)

        for (k = 0; k < n && got < 2; k++) {
            int b = order[k];
            int bx = b == 0 && is3d ? x : p;
            if (objOk && s_objPrio[p] <= prio[b]) {
                PUSH_LAYER(LAYER_OBJ, s_obj[p]);
                objOk = 0;
                if (got == 2) {
                    break;
                }
            }
            if ((s_bg[b][bx] & OPAQUE) && (wm & (1 << b))) {
                PUSH_LAYER(b, s_bg[b][bx]);
            }
        }
        if (got < 2 && objOk) {
            PUSH_LAYER(LAYER_OBJ, s_obj[p]);
        }
#undef PUSH_LAYER

        res = c1;
        t2 = (bldcnt >> 8) & (1 << l2);
        if (l1 == LAYER_OBJ && s_objKind[p] != OBJK_NORMAL && t2) {
            /* Semi-transparent and bitmap OBJs blend with a 2nd target regardless of BLDCNT mode. */
            if (s_objKind[p] == OBJK_SEMI) {
                res = Blend(c1, c2, eva, evb);
            } else {
                res = Blend(c1, c2, s_objAlpha[p] + 1, 15 - s_objAlpha[p]);
            }
        } else if (l1 == 0 && is3d && t2) {
            /* 3D pixels blend with a 2nd target using their own alpha. */
            res = Blend3d(c1, c2, s_bg3dAlpha[x]);
        } else if ((wm & 0x20) && (bldcnt & (1 << l1))) {
            switch (effect) {
            case 1:
                if (t2) {
                    res = Blend(c1, c2, eva, evb);
                }
                break;
            case 2:
                res = Brighten(c1, evy);
                break;
            case 3:
                res = Darken(c1, evy);
                break;
            default:
                break;
            }
        }
        out[x] = res;
        s_lineBd[x] = (u8)(l1 == LAYER_BD);
        if (++sub == scale) {
            sub = 0;
            p++;
        }
    }
}

/* Composites line y at scale 1: ComposeLayers, then ComposeMix. */
static void Compose(int e, const Engine *g, int y, int x0, int w, int layers, const s32 *rx, const s32 *ry,
                    const u16 *under, u16 *out) {
    LineLayers L;
    ComposeLayers(e, g, y, x0, w, layers, rx, ry, &L);
    ComposeMix(e, g, &L, w, 1, under, out);
}

/* ---- Display capture ---- */

static void Capture(int y, u32 dispcnt, u32 cnt, const u16 *srcA) {
    static const int kCapH[4] = { 128, 64, 128, 192 };
    int size = (cnt >> 20) & 3;
    int w = size == 0 ? 128 : 256;
    int h = kCapH[size];
    int sel = (cnt >> 29) & 3;
    int eva = Min16((int)(cnt & 0x1F));
    int evb = Min16((int)((cnt >> 8) & 0x1F));
    u32 wbank = (cnt >> 16) & 3, wofs = ((cnt >> 18) & 3) * 0x8000;
    u32 rbank = (dispcnt >> 18) & 3, rofs = ((cnt >> 26) & 3) * 0x8000;
    u16 b[SCR_W];
    u8 *dst;
    int x;

    if (y >= h) {
        return;
    }
    if (sel != 0) {
        if (cnt & CAP_SRC_B_FIFO) {
            memcpy(b, s_fifoLine, sizeof(b));
        } else {
            const u8 *src = vram_lcdc_ptr(rbank * 0x20000 + ((rofs + (u32)y * 512) & 0x1FFFF));
            for (x = 0; x < SCR_W; x++) {
                b[x] = src ? Rd16(src + x * 2) : 0;
            }
        }
    }
    dst = vram_lcdc_ptr(wbank * 0x20000 + ((wofs + (u32)(y * w * 2)) & 0x1FFFF));
    if (dst) {
        for (x = 0; x < w; x++) {
            u16 a, r;
            int aa;
            if (cnt & CAP_SRC_A_3D) {
                a = s_3dColor[x] & 0x7FFF;
                aa = s_3dAlpha[x] != 0;
            } else {
                a = srcA[x] & 0x7FFF;
                aa = 1;
            }
            if (sel == 0) {
                r = (u16)(a | (aa ? 0x8000 : 0));
            } else if (sel == 1) {
                r = b[x];
            } else {
                int ba = (b[x] >> 15) & 1;
                u16 ca = aa ? a : 0;
                u16 cb = ba ? (u16)(b[x] & 0x7FFF) : 0;
                r = Blend(ca, cb, eva, evb);
                if ((aa && eva) || (ba && evb)) {
                    r |= 0x8000;
                }
            }
            dst[x * 2] = (u8)r;
            dst[x * 2 + 1] = (u8)(r >> 8);
        }
        if ((u32)(dst - hw_vram) < VRAM_TOTAL) {
            hw_vram_dirty[(u32)(dst - hw_vram) >> HW_VRAM_PAGE_SHIFT] = 1;
            hw_vram_dirty[((u32)(dst - hw_vram) + (u32)w * 2 - 1) >> HW_VRAM_PAGE_SHIFT] = 1;
        }
    }
    if (y == h - 1) {
        s_eng[0].reg[R_DISPCAPCNT >> 2] &= ~CAP_ENABLE;
        s_capActive = 0;
    }
}

/* ---- Per-engine line output ---- */

#ifndef HW_GPU_EXTERNAL
static void RenderEngineRec(int e, int y, int dmode, const u16 *src, int powered);
#endif

static void RenderEngine(int e, int y) {
    Engine *g = &s_eng[e];
    u32 dispcnt = Reg32(g, R_DISPCNT);
    int dmode = (int)((dispcnt >> 16) & 3);
    u16 *dst = g->fb + y * SCR_W;
    u16 mosaic = Reg16(g, R_MOSAIC);
    int mosV = ((mosaic >> 4) & 0xF) + 1;
    u32 capcnt = 0;
    int cap = 0, capSel = 0, needCompose, need3d, needFifo, i, x;
#ifndef HW_GPU_EXTERNAL
    int accel;
#endif
    const u16 *src;
    u16 mb;
    int bmode, bfac, powered;

    if (e == 1) {
        dmode &= 1;
    }
    if (y % mosV == 0) {
        for (i = 0; i < 2; i++) {
            g->mosX[i] = g->refX[i];
            g->mosY[i] = g->refY[i];
        }
    }
    if (e == 0 && s_capActive) {
        capcnt = Reg32(g, R_DISPCAPCNT);
        if (capcnt & CAP_ENABLE) {
            cap = 1;
            capSel = (capcnt >> 29) & 3;
#ifndef HW_GPU_EXTERNAL
            /* While an event's dual 3D is on the tv screen (hw_interp_event), its capture for the
             * other DS screen is not visible. Skip it: reading the picture back from a hardware
             * renderer would wait for the GPU. */
            if (hw_accel != NULL && hw_interp_event && (s_tvBits & HW_TV_DUAL)) {
                cap = 0;
                if (y == SCR_H - 1) {
                    g->reg[R_DISPCAPCNT >> 2] &= ~CAP_ENABLE;
                    s_capActive = 0;
                }
            }
#endif
        } else {
            s_capActive = 0;
        }
    }

    needCompose = dmode == 1 || (cap && capSel != 1 && !(capcnt & CAP_SRC_A_3D));
#ifndef HW_GPU_EXTERNAL
    /* With a hardware renderer the line is composited as records (RenderEngineRec). It is
     * composited here only for a capture, with the 3D line read back. */
    accel = hw_accel != NULL;
    if (accel && !cap) needCompose = 0;
#endif
    need3d = e == 0 && ((needCompose && (dispcnt & (DC_BG0_3D | 0x100)) == (DC_BG0_3D | 0x100)) ||
                        (cap && capSel != 1 && (capcnt & CAP_SRC_A_3D)));
    needFifo = e == 0 && (dmode == 3 || (cap && capSel != 0 && (capcnt & CAP_SRC_B_FIFO)));

    if (need3d) {
        gpu3d_get_line(y, s_3dColor, s_3dAlpha);
    }
    if (needCompose) {
        Compose(e, g, y, 0, SCR_W, 0x1F, NULL, NULL, NULL, s_line);
    }
    if (needFifo) {
        FifoPopLine(s_fifoLine);
    }

    switch (dmode) {
    case 1:
        src = s_line;
        break;
    case 2: {
        const u8 *p = vram_lcdc_ptr(((dispcnt >> 18) & 3) * 0x20000 + (u32)y * 512);
        for (x = 0; x < SCR_W; x++) {
            s_vramLine[x] = p ? (u16)(Rd16(p + x * 2) & 0x7FFF) : 0;
        }
        src = s_vramLine;
        break;
    }
    case 3:
        src = s_fifoLine;
        break;
    default:
        src = NULL;
        break;
    }

    if (cap) {
        Capture(y, dispcnt, capcnt, s_line);
    }

    powered = (s_powcnt1 & 1) && (s_powcnt1 & (e == 0 ? 0x0002u : 0x0200u));
#ifndef HW_GPU_EXTERNAL
    if (accel) {
        RenderEngineRec(e, y, dmode, src, powered);
        if (dmode == 1 && !cap) return; /* the tv rows read fb only in display modes 2 and 3 */
    }
#endif
    if (!powered) {
        memset(dst, 0, SCR_W * sizeof(u16));
        return;
    }
    if (!src) {
        for (x = 0; x < SCR_W; x++) {
            dst[x] = WHITE;
        }
        return;
    }

    mb = Reg16(g, R_MASTERBRIGHT);
    bmode = (mb >> 14) & 3;
    bfac = Min16(mb & 0x1F);
    if (bfac == 0 || bmode == 0 || bmode == 3) {
        for (x = 0; x < SCR_W; x++) {
            dst[x] = src[x] & 0x7FFF;
        }
    } else if (bmode == 1) {
        for (x = 0; x < SCR_W; x++) {
            dst[x] = Brighten((u16)(src[x] & 0x7FFF), bfac);
        }
    } else {
        for (x = 0; x < SCR_W; x++) {
            dst[x] = Darken((u16)(src[x] & 0x7FFF), bfac);
        }
    }
}

/* ---- tv screen ---- */

/* Applies engine g's master brightness to one color. */
static u16 MasterBright(const Engine *g, u16 c) {
    u16 mb = Reg16(g, R_MASTERBRIGHT);
    int bmode = (mb >> 14) & 3, bfac = Min16(mb & 0x1F);
    if (bfac && bmode == 1) c = Brighten(c, bfac);
    else if (bfac && bmode == 2) c = Darken(c, bfac);
    return c;
}

/* Engine e's part of tv row ty (DS line dsy), with the registers of DS line `line`. Goes to
 * `out` by itself if `under` is NULL, else over `under`. Both hold s = hw_tv_scale rows of TvW()
 * * s pixels. The 2D layers are drawn once, the 3D layer for every output row. */
static void TvEngineRow(int e, int ty, int dsy, int line, const u16 *under, u16 *out) {
    const Engine *g = &s_eng[e];
    u32 dispcnt = Reg32(g, R_DISPCNT);
    int dmode = (int)((dispcnt >> 16) & 3);
    int layers = HW_TV_LAYERS(s_tvBits, e);
    int powered = (s_powcnt1 & 1) && (s_powcnt1 & (e == 0 ? 0x0002u : 0x0200u));
    int s = hw_tv_scale, tw = TvW(), w = tw * s;
    int dsL = TvOrgX() * s, dsR = (TvOrgX() + SCR_W) * s; /* the DS screen's columns */
    LineLayers L;
    s32 rx[2], ry[2];
    int i, x, sy;

    if (e == 1) {
        dmode &= 1;
    }
    if (under) {
        if (!powered || dmode != 1 || !layers) {
            return;
        }
        if ((s_tvBits & HW_TV_OVER_DS) && (dsy < 0 || dsy >= SCR_H)) {
            return;
        }
    } else if (!powered) {
        memset(out, 0, (size_t)(w * s) * sizeof(u16));
        return;
    } else if (dmode == 0) {
        for (x = 0; x < w * s; x++) {
            out[x] = WHITE;
        }
        return;
    } else if (dmode != 1) {
        /* VRAM or FIFO display: the DS line, in the middle */
        memset(out, 0, (size_t)(w * s) * sizeof(u16));
        if (dsy == line) {
            for (sy = 0; sy < s; sy++) {
                for (x = 0; x < dsR - dsL; x++) {
                    out[sy * w + dsL + x] = g->fb[line * SCR_W + x / s];
                }
            }
        }
        return;
    }
    for (i = 0; i < 2; i++) {
        rx[i] = g->refX[i] + (s16)Reg16(g, R_BGPB(i)) * (dsy - line);
        ry[i] = g->refY[i] + (s16)Reg16(g, R_BGPD(i)) * (dsy - line);
    }
    ComposeLayers(e, g, dsy, -TvOrgX(), tw, layers, rx, ry, &L);
    for (sy = 0; sy < s; sy++) {
        const u16 *u = under ? under + sy * w : NULL;
        u16 *o = out + sy * w;
        if (e == 0 && (dispcnt & DC_BG0_3D)) {
            gpu3d_get_tv_line(ty * s + sy, s_3dColor, s_3dAlpha);
        }
        ComposeMix(e, g, &L, tw, s, u, s_line);
        for (x = 0; x < w; x++) {
            if (u && (s_lineBd[x] || ((s_tvBits & HW_TV_OVER_DS) && (x < dsL || x >= dsR)))) {
                o[x] = u[x];
            } else {
                o[x] = MasterBright(g, (u16)(s_line[x] & 0x7FFF));
            }
        }
    }
}

/* Draws the tv rows that belong to DS line `line`: the line itself, and for lines 0 and 191 also
 * the extra rows above and below, with the same registers. */
static void RenderTvRows(int line) {
    int lower = (s_tvBits & HW_TV_B_UNDER) ? 1 : 0;
    int first = line == 0 ? 0 : line + HW_TV_ORIGIN_Y;
    int last = line == SCR_H - 1 ? HW_TV_H - 1 : line + HW_TV_ORIGIN_Y;
    int ty;
    for (ty = first; ty <= last; ty++) {
        u16 *row = s_tvFb + ty * TvW() * hw_tv_scale * hw_tv_scale;
        TvEngineRow(lower, ty, ty - HW_TV_ORIGIN_Y, line, NULL, row);
        TvEngineRow(lower ^ 1, ty, ty - HW_TV_ORIGIN_Y, line, row, row);
    }
}

/*
 * ---- Hardware renderer: compositing records (hw.h, HwAccel) ----
 *
 * The GPU draws the 3D at its own resolution, so it cannot be blended here. Each 2D pixel becomes a
 * record (HW_REC_*) instead: the final color where the 3D is transparent, and how to blend the 3D
 * pixel where it is not. The backend does the blending.
 */
#ifndef HW_GPU_EXTERNAL
static u16 s_rec[2][SCR_W * SCR_H * HW_REC_WORDS]; /* engine A, B (as fb) */
static u16 s_tvRec[HW_TV_WMAX * HW_TV_H * HW_REC_WORDS];
static u16 s_lineRec[LINE_W * HW_REC_WORDS];
static u32 s_rec3d; /* the 3D frame the records show: gpu3d_serial() at line 0 */

static u16 MbApply(int bmode, int bfac, u16 c) {
    if (bfac && bmode == 1) return Brighten(c, bfac);
    if (bfac && bmode == 2) return Darken(c, bfac);
    return c;
}

static void RecConst(u16 *r, u16 c) {
    r[0] = (u16)(c & 0x7FFF);
    r[1] = 0;
    r[2] = 0;
    r[3] = 0;
}

/* Picks the two topmost layers of pixel p as ComposeMix does, with the 3D layer opaque there
 * (use3d) or transparent. */
static void RecPick(const LineLayers *L, int p, int use3d, u16 bd, int *pl1, u16 *pc1, int *pl2, u16 *pc2) {
    u8 wm = s_win[p];
    int l1 = LAYER_BD, l2 = LAYER_BD, got = 0, k;
    u16 c1 = bd, c2 = bd;
    int objOk = (s_obj[p] & OPAQUE) && (wm & 0x10);
#define PUSH_LAYER(id, col) \
    do { \
        if (got == 0) { \
            l1 = (id); \
            c1 = (u16)((col) & 0x7FFF); \
        } else { \
            l2 = (id); \
            c2 = (u16)((col) & 0x7FFF); \
        } \
        got++; \
    } while (0)
    for (k = 0; k < L->n && got < 2; k++) {
        int b = L->order[k];
        BOOL opaque;
        u16 col;
        if (objOk && s_objPrio[p] <= L->prio[b]) {
            PUSH_LAYER(LAYER_OBJ, s_obj[p]);
            objOk = 0;
            if (got == 2) break;
        }
        if (b == 0 && L->is3d) {
            opaque = use3d != 0;
            col = 0;
        } else {
            opaque = (s_bg[b][p] & OPAQUE) != 0;
            col = s_bg[b][p];
        }
        if (opaque && (wm & (1 << b))) PUSH_LAYER(b, col);
    }
    if (got < 2 && objOk) PUSH_LAYER(LAYER_OBJ, s_obj[p]);
#undef PUSH_LAYER
    *pl1 = l1;
    *pc1 = c1;
    *pl2 = l2;
    *pc2 = c2;
}

/* ComposeMix for a hardware renderer: writes w records to out, at scale 1. `under`: on a tv row,
 * the records of the engine drawn first, used as the backdrop. If one depends on the 3D, its
 * color for a transparent 3D pixel is used. bmode, bfac: the engine's master brightness. */
static void ComposeMixRec(int e, const Engine *g, const LineLayers *L, int w, const u16 *under, u16 *out, int bmode,
                          int bfac) {
    const u8 *pal = hw_palette + e * 0x400;
    u16 backdrop = Pal16(pal, 0);
    u16 bldcnt = Reg16(g, R_BLDCNT);
    u16 bldalpha = Reg16(g, R_BLDALPHA);
    int effect = (bldcnt >> 6) & 3;
    int eva = Min16(bldalpha & 0x1F);
    int evb = Min16((bldalpha >> 8) & 0x1F);
    int evy = Min16(Reg16(g, R_BLDY) & 0x1F);
    int hofs = Reg16(g, R_BGHOFS(0)) & 0x1FF;
    int x;
    /* The previous pixel's inputs and the kind of its record: REC_CONST a plain colour, REC_UNDER a
     * copy of the lower engine's record, REC_3D a formula. last0 to last3 are its words, without
     * the 3D layer's x. */
    enum { REC_NONE, REC_CONST, REC_UNDER, REC_3D } last = REC_NONE;
    u64 lastBg = 0, lastRest = 0;
    int last3d = 0;
    u16 last0 = 0, last1 = 0, last2 = 0, last3 = 0;

    if (L->blank) {
        for (x = 0; x < w; x++) {
            RecConst(out + x * HW_REC_WORDS, MbApply(bmode, bfac, WHITE));
            s_lineBd[x] = 0;
        }
        return;
    }
    for (x = 0; x < w; x++) {
        u8 wm = s_win[x];
        const u16 *u = under ? under + x * HW_REC_WORDS : NULL;
        u16 *o = out + x * HW_REC_WORDS;
        u16 bd = u ? (u16)(u[0] & 0x7FFF) : backdrop;
        int sx = (x + hofs) & (w > 0x200 ? 0x3FF : 0x1FF); /* 10 bits for a tv row wider than 512 */
        int has3d = L->is3d && (wm & 1) && sx < w;
        int l1, l2, t2, kind, ka = 0, kb = 0;
        u16 c1, c2, ra, cb;
        /* Most pixels have the same inputs as the one before, and then the same record. */
        u64 bg = (u64)s_bg[0][x] | (u64)s_bg[1][x] << 16 | (u64)s_bg[2][x] << 32 | (u64)s_bg[3][x] << 48;
        u64 rest = (u64)wm | (u64)(u8)s_objPrio[x] << 8 | (u64)(u8)s_objKind[x] << 16 | (u64)(u8)s_objAlpha[x] << 24 |
                   (u64)s_obj[x] << 32 | (u64)bd << 48;
        if (last != REC_NONE && bg == lastBg && rest == lastRest && has3d == last3d) {
            s_lineBd[x] = s_lineBd[x - 1];
            if (last == REC_UNDER) {
                memcpy(o, u, HW_REC_WORDS * sizeof(u16));
            } else {
                o[0] = last0;
                o[1] = last1;
                o[2] = last == REC_3D ? (u16)(last2 | ((sx >> 9) << 13)) : 0;
                o[3] = last == REC_3D ? (u16)(last3 | ((sx & 0x1FF) << 7)) : 0;
            }
            continue;
        }
        lastBg = bg;
        lastRest = rest;
        last3d = has3d;

        /* with the 3D layer transparent here */
        RecPick(L, x, 0, bd, &l1, &c1, &l2, &c2);
        s_lineBd[x] = (u8)(l1 == LAYER_BD);
        {
            u16 res = c1;
            t2 = (bldcnt >> 8) & (1 << l2);
            if (l1 == LAYER_OBJ && s_objKind[x] != OBJK_NORMAL && t2) {
                if (s_objKind[x] == OBJK_SEMI) res = Blend(c1, c2, eva, evb);
                else res = Blend(c1, c2, s_objAlpha[x] + 1, 15 - s_objAlpha[x]);
            } else if ((wm & 0x20) && (bldcnt & (1 << l1))) {
                switch (effect) {
                case 1:
                    if (t2) res = Blend(c1, c2, eva, evb);
                    break;
                case 2: res = Brighten(c1, evy); break;
                case 3: res = Darken(c1, evy); break;
                default: break;
                }
            }
            ra = res;
        }
        if (u && l1 == LAYER_BD) {
            if (!has3d) {
                /* the lower engine shows: copy its record */
                memmove(o, u, HW_REC_WORDS * sizeof(u16));
                last = REC_UNDER;
                continue;
            }
            ra = bd;
        } else {
            ra = MbApply(bmode, bfac, ra);
        }
        if (!has3d) {
            RecConst(o, ra);
            last = REC_CONST;
            last0 = o[0];
            last1 = 0;
            continue;
        }

        /* with the 3D layer opaque here */
        RecPick(L, x, 1, bd, &l1, &c1, &l2, &c2);
        t2 = (bldcnt >> 8) & (1 << l2);
        if (l1 == 0) {
            cb = c2;
            if (t2) {
                kind = HW_REC_BLEND3D;
            } else if ((wm & 0x20) && (bldcnt & 1) && (effect == 2 || effect == 3)) {
                kind = effect == 2 ? HW_REC_BRIGHTEN : HW_REC_DARKEN;
                ka = evy;
            } else {
                kind = HW_REC_3D;
            }
        } else if (l2 == 0) {
            cb = c1;
            if (l1 == LAYER_OBJ && s_objKind[x] != OBJK_NORMAL && t2) {
                kind = HW_REC_UNDER;
                if (s_objKind[x] == OBJK_SEMI) {
                    ka = eva;
                    kb = evb;
                } else {
                    ka = s_objAlpha[x] + 1;
                    kb = 15 - s_objAlpha[x];
                }
            } else if ((wm & 0x20) && (bldcnt & (1 << l1)) && effect == 1 && t2) {
                kind = HW_REC_UNDER;
                ka = eva;
                kb = evb;
            } else {
                /* the layer over the 3D does not blend with it */
                kind = HW_REC_CONST;
                cb = c1;
                if ((wm & 0x20) && (bldcnt & (1 << l1))) {
                    if (effect == 2) cb = Brighten(c1, evy);
                    else if (effect == 3) cb = Darken(c1, evy);
                }
            }
        } else {
            /* the 3D layer is below the two topmost layers, so it does not matter */
            RecConst(o, ra);
            last = REC_CONST;
            last0 = o[0];
            last1 = 0;
            continue;
        }
        last = REC_3D;
        last0 = (u16)(ra | HW_REC_HAS3D);
        last1 = cb;
        last2 = (u16)(kind | (ka << 3) | (kb << 8));
        last3 = (u16)(bmode | (bfac << 2));
        o[0] = last0;
        o[1] = last1;
        o[2] = (u16)(last2 | ((sx >> 9) << 13));
        o[3] = (u16)(last3 | ((sx & 0x1FF) << 7));
    }
}

/* Engine e's line y as records: RenderEngine for a hardware renderer. */
static void RenderEngineRec(int e, int y, int dmode, const u16 *src, int powered) {
    Engine *g = &s_eng[e];
    u16 *out = s_rec[e] + y * SCR_W * HW_REC_WORDS;
    u16 mb = Reg16(g, R_MASTERBRIGHT);
    int bmode = (mb >> 14) & 3, bfac = Min16(mb & 0x1F), x;
    if (bmode == 3) bmode = 0;
    if (!powered) {
        for (x = 0; x < SCR_W; x++) RecConst(out + x * HW_REC_WORDS, 0);
        return;
    }
    if (dmode == 0) {
        for (x = 0; x < SCR_W; x++) RecConst(out + x * HW_REC_WORDS, WHITE);
        return;
    }
    if (dmode == 1) {
        LineLayers L;
        ComposeLayers(e, g, y, 0, SCR_W, 0x1F, NULL, NULL, &L);
        ComposeMixRec(e, g, &L, SCR_W, NULL, out, bmode, bfac);
        return;
    }
    for (x = 0; x < SCR_W; x++) RecConst(out + x * HW_REC_WORDS, MbApply(bmode, bfac, (u16)(src[x] & 0x7FFF)));
}

/* TvEngineRow for a hardware renderer: records, at scale 1. */
static void TvEngineRowRec(int e, int ty, int dsy, int line, u16 *out, BOOL over) {
    const Engine *g = &s_eng[e];
    u32 dispcnt = Reg32(g, R_DISPCNT);
    int dmode = (int)((dispcnt >> 16) & 3);
    int layers = HW_TV_LAYERS(s_tvBits, e);
    int powered = (s_powcnt1 & 1) && (s_powcnt1 & (e == 0 ? 0x0002u : 0x0200u));
    int w = TvW(), dsL = TvOrgX(), dsR = TvOrgX() + SCR_W;
    u16 mb = Reg16(g, R_MASTERBRIGHT);
    int bmode = (mb >> 14) & 3, bfac = Min16(mb & 0x1F);
    LineLayers L;
    s32 rx[2], ry[2];
    int i, x;

    if (bmode == 3) bmode = 0;
    if (e == 1) dmode &= 1;
    if (over) {
        if (!powered || dmode != 1 || !layers) return;
        if ((s_tvBits & HW_TV_OVER_DS) && (dsy < 0 || dsy >= SCR_H)) return;
    } else if (!powered) {
        for (x = 0; x < w; x++) RecConst(out + x * HW_REC_WORDS, 0);
        return;
    } else if (dmode == 0) {
        for (x = 0; x < w; x++) RecConst(out + x * HW_REC_WORDS, MbApply(bmode, bfac, WHITE));
        return;
    } else if (dmode != 1) {
        /* VRAM or FIFO display: the DS line (with its brightness applied), in the middle */
        for (x = 0; x < w; x++) {
            u16 c = (dsy == line && x >= dsL && x < dsR) ? g->fb[line * SCR_W + x - dsL] : 0;
            RecConst(out + x * HW_REC_WORDS, c);
        }
        return;
    }
    for (i = 0; i < 2; i++) {
        rx[i] = g->refX[i] + (s16)Reg16(g, R_BGPB(i)) * (dsy - line);
        ry[i] = g->refY[i] + (s16)Reg16(g, R_BGPD(i)) * (dsy - line);
    }
    ComposeLayers(e, g, dsy, -dsL, w, layers, rx, ry, &L);
    if (!over) {
        ComposeMixRec(e, g, &L, w, NULL, out, bmode, bfac);
        return;
    }
    ComposeMixRec(e, g, &L, w, out, s_lineRec, bmode, bfac);
    for (x = 0; x < w; x++) {
        if ((s_tvBits & HW_TV_OVER_DS) && (x < dsL || x >= dsR)) continue;
        memcpy(out + x * HW_REC_WORDS, s_lineRec + x * HW_REC_WORDS, HW_REC_WORDS * sizeof(u16));
    }
}

static void RenderTvRowsRec(int line) {
    int lower = (s_tvBits & HW_TV_B_UNDER) ? 1 : 0;
    int first = line == 0 ? 0 : line + HW_TV_ORIGIN_Y;
    int last = line == SCR_H - 1 ? HW_TV_H - 1 : line + HW_TV_ORIGIN_Y;
    int ty;
    for (ty = first; ty <= last; ty++) {
        u16 *row = s_tvRec + ty * TvW() * HW_REC_WORDS;
        TvEngineRowRec(lower, ty, ty - HW_TV_ORIGIN_Y, line, row, FALSE);
        TvEngineRowRec(lower ^ 1, ty, ty - HW_TV_ORIGIN_Y, line, row, TRUE);
    }
}

const u16 *gpu2d_records(int screen) {
    int top = s_fbSwap ? 0 : 1;
    return s_rec[screen == 0 ? top : top ^ 1];
}

const u16 *gpu2d_tv_records(void) {
    return s_tvReady ? s_tvRec : NULL;
}

u32 gpu2d_records_3d(void) {
    return s_rec3d;
}
#endif

/* ---- Public interface ---- */

void gpu2d_reset(void) {
    memset(s_eng, 0, sizeof(s_eng));
#ifdef HW_GPU_EXTERNAL
    s_regWrites[0]++;
    s_regWrites[1]++;
#endif
    /* LCDs, both engines and 3D on, engine A on the top screen (state after boot). */
    s_powcnt1 = 0x820F;
    s_fbSwap = s_powcnt1 & 0x8000;
    s_capActive = 0;
    s_fifoRd = s_fifoWr = 0;
    memset(s_fifo, 0, sizeof(s_fifo));
}

u32 gpu2d_read32(u32 addr) {
    const Engine *g;
    u32 ofs;
    int e;

    addr &= ~3u;
    if (addr == POWCNT1_ADDR) {
        return s_powcnt1;
    }
    if ((addr & ~0x1FFFu) != 0x04000000u) {
        return 0;
    }
    ofs = addr & 0xFFF;
    if (ofs >= 0x70) {
        return 0;
    }
    e = (addr >> 12) & 1;
    g = &s_eng[e];
    switch (ofs) {
    case R_DISPCNT:
    case R_BGCNT(0):
    case R_BGCNT(2):
        return Reg32(g, ofs);
    case R_WININ:
        return Reg32(g, ofs) & 0x3F3F3F3F;
    case R_BLDCNT:
        return Reg32(g, ofs) & 0x1F1F3FFF;
    case R_DISPCAPCNT:
        return e == 0 ? Reg32(g, ofs) : 0;
    case R_MASTERBRIGHT:
        return Reg32(g, ofs) & 0xC01F;
    default:
        return 0; /* write-only or unused */
    }
}

void gpu2d_write32(u32 addr, u32 val, u32 mask) {
    Engine *g;
    u32 ofs, idx, wm;
    int e;

    addr &= ~3u;
    if (addr == POWCNT1_ADDR) {
        s_powcnt1 = (s_powcnt1 & ~mask) | (val & mask & 0x820F);
        return;
    }
    if ((addr & ~0x1FFFu) != 0x04000000u) {
        return;
    }
    ofs = addr & 0xFFF;
    if (ofs >= 0x70) {
        return;
    }
    e = (addr >> 12) & 1;
    g = &s_eng[e];
    idx = ofs >> 2;

    if (ofs == R_MMEMFIFO) {
        if (e == 0) {
            if (mask & 0x0000FFFF) {
                FifoPush((u16)val);
            }
            if (mask & 0xFFFF0000) {
                FifoPush((u16)(val >> 16));
            }
        }
        return;
    }

    wm = kWriteMask[idx];
    if (e == 1) {
        if (ofs == R_DISPCNT) {
            wm = DISPCNT_B_MASK;
        } else if (ofs == R_DISPCAPCNT) {
            wm = 0;
        }
    }
    wm &= mask;
    if (!wm) {
        return;
    }
    g->reg[idx] = (g->reg[idx] & ~wm) | (val & wm);
#ifdef HW_GPU_EXTERNAL
    s_regWrites[e]++;
#endif

    /* Writing a reference point reloads the internal register. */
    switch (ofs) {
    case R_BGX(0): g->refX[0] = Sext28(g->reg[idx]); break;
    case R_BGY(0): g->refY[0] = Sext28(g->reg[idx]); break;
    case R_BGX(1): g->refX[1] = Sext28(g->reg[idx]); break;
    case R_BGY(1): g->refY[1] = Sext28(g->reg[idx]); break;
    default: break;
    }
}

#ifdef HW_GPU_EXTERNAL
/* The frame being built and the last one handed over, which the backend reads until the next
 * (hw.h). The two alternate. */
static Hw2dFrame s_extBuf[2];
static int s_extAt;
#define s_ext (s_extBuf[s_extAt])
static u32 s_extWrites[2]; /* s_regWrites when the registers were last compared */

/* Records line y's registers. They are compared only after register writes, and a new band starts
 * if they changed. */
static void ExtLine(int y) {
    int e;
    for (e = 0; e < 2; e++) {
        const Engine *g = &s_eng[e];
        int n = s_ext.nband[e];
        HwBand *b = n ? &s_ext.band[e][n - 1] : NULL;
        if (b && s_extWrites[e] == s_regWrites[e]) {
            b->y1 = y + 1;
            continue;
        }
        s_extWrites[e] = s_regWrites[e];
        if (!b || (n < HW_2D_BANDS && memcmp(b->reg, g->reg, sizeof b->reg) != 0)) {
            b = &s_ext.band[e][n];
            s_ext.nband[e] = n + 1;
            b->y0 = y;
            memcpy(b->reg, g->reg, sizeof b->reg);
            memcpy(b->refX, g->refX, sizeof b->refX);
            memcpy(b->refY, g->refY, sizeof b->refY);
        }
        b->y1 = y + 1;
    }
}
#endif

void gpu2d_render_line(int y) {
    int e, i;
    if (y < 0 || y >= SCR_H) {
        return;
    }
    /* A capture enabled before line 0 runs this frame. */
    if (y == 0) {
        s_capActive = (Reg32(&s_eng[0], R_DISPCAPCNT) & CAP_ENABLE) != 0;
        s_tvBits = gpu3d_tv_shown();
        s_tvReady = FALSE;
#ifndef HW_GPU_EXTERNAL
        s_rec3d = gpu3d_serial();
#endif
#ifdef HW_GPU_EXTERNAL
        s_capActive = 0;
        s_extAt ^= 1;
        s_ext.nband[0] = s_ext.nband[1] = 0;
#endif
    }
#ifdef HW_GPU_EXTERNAL
    ExtLine(y);
    if (y == SCR_H - 1) {
        s_tvReady = s_tvBits != 0;
    }
#else
    for (e = 0; e < 2; e++) {
        RenderEngine(e, y);
    }
    if (s_tvBits) {
        if (hw_accel) RenderTvRowsRec(y);
        else RenderTvRows(y);
        if (y == SCR_H - 1) {
            s_tvReady = TRUE;
        }
    }
#endif
    for (e = 0; e < 2; e++) {
        Engine *g = &s_eng[e];
        for (i = 0; i < 2; i++) {
            g->refX[i] += (s16)Reg16(g, R_BGPB(i));
            g->refY[i] += (s16)Reg16(g, R_BGPD(i));
        }
    }
}

/* Renders lines y0 to y1 - 1, between which no register is written (the scheduler's idle lines). */
void gpu2d_render_lines(int y0, int y1) {
#ifdef HW_GPU_EXTERNAL
    int e, i, n = y1 - y0;
    if (y0 >= 0 && y1 <= SCR_H && n > 1) {
        gpu2d_render_line(y0);
        for (e = 0; e < 2; e++) {
            Engine *g = &s_eng[e];
            if (s_ext.nband[e]) s_ext.band[e][s_ext.nband[e] - 1].y1 = y1;
            for (i = 0; i < 2; i++) {
                g->refX[i] = (s32)((u32)g->refX[i] + (u32)((n - 1) * (s16)Reg16(g, R_BGPB(i))));
                g->refY[i] = (s32)((u32)g->refY[i] + (u32)((n - 1) * (s16)Reg16(g, R_BGPD(i))));
            }
        }
        if (y1 == SCR_H) s_tvReady = s_tvBits != 0;
        return;
    }
#endif
    for (; y0 < y1; y0++) gpu2d_render_line(y0);
}

void gpu2d_vblank(void) {
    /* A capture never outlasts the visible lines. */
    if (s_capActive) {
        s_eng[0].reg[R_DISPCAPCNT >> 2] &= ~CAP_ENABLE;
        s_capActive = 0;
    }
    s_fbSwap = s_powcnt1 & 0x8000;
#ifdef HW_GPU_EXTERNAL
    if (s_ext.nband[0]) {
        s_ext.powcnt1 = s_powcnt1;
        s_ext.tv = s_tvBits;
        memcpy(s_ext.palette, hw_palette, sizeof s_ext.palette);
        memcpy(s_ext.oam, hw_oam, sizeof s_ext.oam);
        hw_ext_frame2d(&s_ext);
    }
#endif
}

void gpu2d_frame_start(void) {
    int e, i;
#ifndef HW_GPU_EXTERNAL
    {
        /* hw_tv_scale is limited to what the buffers hold (hw.h). RH_TV_SCALE=N overrides it. */
        static int env = -1;
        if (env < 0) {
            const char *v = getenv("RH_TV_SCALE");
            env = v && *v ? atoi(v) : 0;
        }
        if (env > 0) hw_tv_scale = env;
        if (hw_tv_scale < 1) hw_tv_scale = 1;
        if (hw_tv_scale > HW_TV_MAX_SCALE) hw_tv_scale = HW_TV_MAX_SCALE;
    }
#endif
    for (e = 0; e < 2; e++) {
        Engine *g = &s_eng[e];
        for (i = 0; i < 2; i++) {
            g->refX[i] = Sext28(Reg32(g, R_BGX(i)));
            g->refY[i] = Sext28(Reg32(g, R_BGY(i)));
            g->mosX[i] = g->refX[i];
            g->mosY[i] = g->refY[i];
        }
    }
}

const u16 *gpu2d_framebuffer(int screen) {
#ifdef HW_GPU_EXTERNAL
    (void)screen;
    return NULL;
#else
    int top = s_fbSwap ? 0 : 1;
    return s_eng[screen == 0 ? top : top ^ 1].fb;
#endif
}

const u16 *gpu2d_tv_frame(void) {
    return s_tvReady ? s_tvFb : NULL;
}

int gpu2d_tv_width(void) {
    return TvW();
}

/* Saves or loads registers, affine reference points, the display FIFO and the last frame of both
 * engines. The per-line buffers and the tv screen are redrawn every frame. */
void gpu2d_state(HwState *s) {
    hw_state_section(s, "gpu2d");
#ifdef HW_GPU_EXTERNAL
    {
        /* the same format as a build that draws, with padding for the frame */
        int e;
        s_regWrites[0]++;
        s_regWrites[1]++;
        for (e = 0; e < 2; e++) {
            HW_STATE_VAL(s, s_eng[e].reg);
            HW_STATE_VAL(s, s_eng[e].refX);
            HW_STATE_VAL(s, s_eng[e].refY);
            HW_STATE_VAL(s, s_eng[e].mosX);
            HW_STATE_VAL(s, s_eng[e].mosY);
            hw_state_pad(s, SCR_W * SCR_H * sizeof(u16));
        }
    }
#else
    HW_STATE_VAL(s, s_eng);
#endif
    HW_STATE_VAL(s, s_powcnt1);
    HW_STATE_VAL(s, s_capActive);
    HW_STATE_VAL(s, s_fifo);
    HW_STATE_VAL(s, s_fifoRd);
    HW_STATE_VAL(s, s_fifoWr);
}
