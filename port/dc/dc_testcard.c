/*
 * PowerVR test card, to see what a console draws differently from Flycast. RH_TESTCARD=1 shows it,
 * START leaves it.
 *
 * Every cell should show a white border, a red triangle, and the checker through the other half.
 *
 * Columns:
 *   PT PAL8   punch-through, 8 bpp paletted, twiddled (text BGs, OBJs)
 *   PT 1555   punch-through, ARGB1555, not twiddled (3D textures, bitmap BGs)
 *   PT 15TW   punch-through, ARGB1555, twiddled (bitmap OBJs)
 *   TR PAL8   translucent, 8 bpp paletted (blended layers)
 *   TR 1555   translucent, ARGB1555
 *   TR 4444   translucent, ARGB4444; the lower triangle is half blue, with a clear square
 *   OP 1555   opaque, so the clear half is black. This is what a wrong cell looks like.
 * Rows:
 *   PLAIN     KallistiOS's default header
 *   OLD       punch-through with ONE/ZERO blending: black on a console, fine in Flycast
 *   GAME      the header pvr_gpu.c sends
 *   TINY Z    the same at the depths of the 2D layers behind the 3D (about 2e-9)
 *   OBJ GAP   two layers as close as neighbouring OBJs; the triangle must show green
 */
#include <kos.h>
#include <dc/pvr.h>
#include <dc/sq.h>
#include <stdio.h>
#include <string.h>

#include "dc_menu.h"

#include "pvr_gpu.h"
#include "dc_hud.h"
#include "dc_testcard.h"

enum { C_PT_PAL8, C_PT_1555, C_PT_15TW, C_TR_PAL8, C_TR_1555, C_TR_4444, C_OP_1555, COLS };
enum { R_PLAIN, R_OLD, R_GAME, R_TINYZ, R_OBJGAP, ROWS };
enum { F_PAL8, F_1555, F_15TW, F_4444, FORMATS };

#define CELL 64
#define X0 92.0f
#define Y0 52.0f
#define PITCH 76.0f
#define PAL_BANK 3
#define LABEL_W 512
#define LABEL_H 64

static const int kColList[COLS] = { PVR_LIST_PT_POLY, PVR_LIST_PT_POLY, PVR_LIST_PT_POLY, PVR_LIST_TR_POLY,
                                    PVR_LIST_TR_POLY, PVR_LIST_TR_POLY, PVR_LIST_OP_POLY };
static const int kColFormat[COLS] = { F_PAL8, F_1555, F_15TW, F_PAL8, F_1555, F_4444, F_1555 };
static const u32 kFormat[FORMATS] = {
    PVR_TXRFMT_PAL8BPP | PVR_TXRFMT_8BPP_PAL(PAL_BANK) | PVR_TXRFMT_TWIDDLED,
    PVR_TXRFMT_ARGB1555 | PVR_TXRFMT_NONTWIDDLED,
    PVR_TXRFMT_ARGB1555 | PVR_TXRFMT_TWIDDLED,
    PVR_TXRFMT_ARGB4444 | PVR_TXRFMT_NONTWIDDLED,
};

static pvr_ptr_t sTex[FORMATS][2]; /* [format][0 the cell, 1 plain green] */
static pvr_ptr_t sLabels;
static pvr_poly_hdr_t sHdr[COLS][3][2]; /* [column][0 plain, 1 the game's, 2 the old][texture] */
static pvr_poly_hdr_t sFlat, sLabelHdr;
static u8 sBuf[CELL * CELL * 2] __attribute__((aligned(32)));

/* 0 transparent, 1 border, 2 the red triangle, 3 the clear square of the ARGB4444 cell */
static int texel_kind(int x, int y) {
    if (x < 4 || y < 4 || x >= CELL - 4 || y >= CELL - 4) return 1;
    if (x + y < CELL) return 2;
    return (x >= 40 && x < 54 && y >= 40 && y < 54) ? 3 : 0;
}

static u32 twiddle(int x, int y) {
    u32 r = 0;
    int k;
    for (k = 0; k < 6; k++) r |= (u32)((y >> k) & 1) << (2 * k) | (u32)((x >> k) & 1) << (2 * k + 1);
    return r;
}

static void make_texture(int f, int green) {
    int x, y, bytes = f == F_PAL8 ? CELL * CELL : CELL * CELL * 2;
    u16 *w = (u16 *)sBuf;
    for (y = 0; y < CELL; y++) {
        for (x = 0; x < CELL; x++) {
            int k = green ? 4 : texel_kind(x, y);
            u32 at = (f == F_PAL8 || f == F_15TW) ? twiddle(x, y) : (u32)(y * CELL + x);
            if (f == F_PAL8) {
                sBuf[at] = (u8)(k == 3 ? 0 : k == 4 ? 3 : k);
            } else if (f == F_4444) {
                w[at] = k == 1 ? 0xFFFF : k == 2 ? 0xFF00 : k == 4 ? 0xF0F0 : k == 3 ? 0x0000 : 0x800F;
            } else {
                w[at] = k == 1 ? 0xFFFF : k == 2 ? 0xFC00 : k == 4 ? 0x83E0 : 0x0000;
            }
        }
    }
    sTex[f][green] = pvr_mem_malloc((size_t)bytes);
    sq_cpy(sTex[f][green], sBuf, (size_t)bytes);
}

/* game: 0 KallistiOS's defaults, 1 the fields pvr_gpu.c's hdr_send sets, 2 the same with
 * ONE/ZERO punch-through blending. */
static void make_header(pvr_poly_hdr_t *h, int list, u32 format, pvr_ptr_t tex, int game) {
    pvr_poly_cxt_t cxt;
    pvr_poly_cxt_txr(&cxt, list, (int)format, CELL, CELL, tex, PVR_FILTER_NONE);
    cxt.gen.culling = PVR_CULLING_NONE;
    cxt.depth.comparison = PVR_DEPTHCMP_GEQUAL;
    if (game) {
        cxt.gen.specular = PVR_SPECULAR_ENABLE;
        cxt.gen.alpha = list == PVR_LIST_OP_POLY ? PVR_ALPHA_DISABLE : PVR_ALPHA_ENABLE;
        cxt.depth.write = PVR_DEPTHWRITE_ENABLE;
        cxt.txr.env = PVR_TXRENV_MODULATEALPHA;
        cxt.txr.alpha = list == PVR_LIST_OP_POLY ? PVR_TXRALPHA_DISABLE : PVR_TXRALPHA_ENABLE;
        if (list == PVR_LIST_TR_POLY || (list == PVR_LIST_PT_POLY && game == 1)) {
            cxt.blend.src = PVR_BLEND_SRCALPHA;
            cxt.blend.dst = PVR_BLEND_INVSRCALPHA;
        } else {
            cxt.blend.src = PVR_BLEND_ONE;
            cxt.blend.dst = PVR_BLEND_ZERO;
        }
    }
    pvr_poly_compile(h, &cxt);
}

static void quad(const pvr_poly_hdr_t *h, float x, float y, float w, float ht, float z, u32 argb, float u0,
                 float v0, float u1, float v1) {
    pvr_vertex_t v;
    pvr_prim((void *)h, sizeof *h);
    v.flags = PVR_CMD_VERTEX;
    v.z = z;
    v.argb = argb;
    v.oargb = 0;
    v.x = x; v.y = y + ht; v.u = u0; v.v = v1;
    pvr_prim(&v, sizeof v);
    v.x = x; v.y = y; v.u = u0; v.v = v0;
    pvr_prim(&v, sizeof v);
    v.x = x + w; v.y = y + ht; v.u = u1; v.v = v1;
    pvr_prim(&v, sizeof v);
    v.flags = PVR_CMD_VERTEX_EOL;
    v.x = x + w; v.y = y; v.u = u1; v.v = v0;
    pvr_prim(&v, sizeof v);
}

/* pvr_gpu.c's depths for a 2D layer of rank r, behind and in front of the 3D. */
static float z_behind(int r) { return (1.0f / 536870912.0f) * (1.0f + r / 16384.0f); }
static float z_front(int r) { return 0.5f * (1.0f + r / 16384.0f); }

/* A row's depths: the checker, the green layer (0 for none) and the cell. */
static void row_depths(int row, float *bg, float *back, float *front) {
    *bg = 0.25f;
    *back = 0.0f;
    *front = 0.5f;
    if (row == R_TINYZ) {
        *bg = z_behind(0);
        *front = z_behind(3 * 256);
    } else if (row == R_OBJGAP) {
        *back = z_front(5 * 256);
        *front = z_front(5 * 256 + 1);
    }
}

static void labels_build(void) {
    static const char *const kLines[4] = {
        "PT PAL8 PT 1555 PT 15TW TR PAL8 TR 1555 TR 4444 OP 1555",
        "PLAIN   OLD     GAME    TINY Z  OBJ GAP",
        "triangles must show the checker (OBJ GAP: green; OLD: any)",
        NULL,
    };
    static u16 line[LABEL_W * 16] __attribute__((aligned(32)));
    static char regs[65];
    pvr_poly_cxt_t cxt;
    int i;
    snprintf(regs, sizeof regs, "OP 1555: black by design.  pt ref %02lX  pal cfg %lX   START: back",
             (unsigned long)PVR_GET(0x011C), (unsigned long)PVR_GET(0x0108));
    sLabels = pvr_mem_malloc(LABEL_W * LABEL_H * 2);
    for (i = 0; i < 4; i++) {
        DcHud_Text(line, LABEL_W, kLines[i] ? kLines[i] : regs);
        sq_cpy((u8 *)sLabels + i * sizeof line, line, sizeof line);
    }
    pvr_poly_cxt_txr(&cxt, PVR_LIST_OP_POLY, PVR_TXRFMT_RGB565 | PVR_TXRFMT_NONTWIDDLED, LABEL_W, LABEL_H, sLabels,
                     PVR_FILTER_NONE);
    cxt.gen.culling = PVR_CULLING_NONE;
    cxt.depth.comparison = PVR_DEPTHCMP_GEQUAL;
    pvr_poly_compile(&sLabelHdr, &cxt);
}

static void draw_list(int list) {
    int row, col, i;
    for (row = 0; row < ROWS; row++) {
        float bg, back, front, y = Y0 + row * PITCH;
        int game = row == R_PLAIN ? 0 : row == R_OLD ? 2 : 1;
        row_depths(row, &bg, &back, &front);
        for (col = 0; col < COLS; col++) {
            float x = X0 + col * PITCH;
            if (list == PVR_LIST_OP_POLY)
                for (i = 0; i < 4; i++)
                    quad(&sFlat, x + (i & 1) * 32, y + (i >> 1) * 32, 32, 32, bg,
                         ((i & 1) ^ (i >> 1)) ? 0xFF2040C0u : 0xFFE0C020u, 0, 0, 0, 0);
            if (kColList[col] != list) continue;
            if (back > 0.0f) quad(&sHdr[col][game][1], x, y, CELL, CELL, back, 0xFFFFFFFFu, 0, 0, 1, 1);
            quad(&sHdr[col][game][0], x, y, CELL, CELL, front, 0xFFFFFFFFu, 0, 0, 1, 1);
        }
    }
    if (list != PVR_LIST_OP_POLY) return;
    for (col = 0; col < COLS; col++)
        quad(&sLabelHdr, X0 + col * PITCH, Y0 - 22, 64, 16, 0.9f, 0xFFFFFFFFu, col * 64 / (float)LABEL_W, 0.0f,
             (col + 1) * 64 / (float)LABEL_W, 16.0f / LABEL_H);
    for (row = 0; row < ROWS; row++)
        quad(&sLabelHdr, 24, Y0 + row * PITCH + 24, 64, 16, 0.9f, 0xFFFFFFFFu, row * 64 / (float)LABEL_W,
             16.0f / LABEL_H, (row + 1) * 64 / (float)LABEL_W, 32.0f / LABEL_H);
    for (i = 0; i < 2; i++)
        quad(&sLabelHdr, 64, 436 + i * 18, LABEL_W, 16, 0.9f, 0xFFFFFFFFu, 0.0f, (32.0f + i * 16) / LABEL_H, 1.0f,
             (48.0f + i * 16) / LABEL_H);
}

void DcTestCard_Run(void) {
    static const int kLists[3] = { PVR_LIST_OP_POLY, PVR_LIST_PT_POLY, PVR_LIST_TR_POLY };
    static BOOL built;
    pvr_poly_cxt_t cxt;
    int f, col, game, i;

    if (!DcVideo_Init()) return;
    PvrGpu_Init(); /* sets the game's palette format, punch-through reference and z clip */
    pvr_set_bg_color(0.25f, 0.25f, 0.25f);
    pvr_set_pal_entry(PAL_BANK * 256 + 0, 0x0000);
    pvr_set_pal_entry(PAL_BANK * 256 + 1, 0xFFFF);
    pvr_set_pal_entry(PAL_BANK * 256 + 2, 0xFC00);
    pvr_set_pal_entry(PAL_BANK * 256 + 3, 0x83E0);
    if (!built) {
        for (f = 0; f < FORMATS; f++) {
            make_texture(f, 0);
            make_texture(f, 1);
        }
        for (col = 0; col < COLS; col++)
            for (game = 0; game < 3; game++)
                for (i = 0; i < 2; i++)
                    make_header(&sHdr[col][game][i], kColList[col], kFormat[kColFormat[col]],
                                sTex[kColFormat[col]][i], game);
        pvr_poly_cxt_col(&cxt, PVR_LIST_OP_POLY);
        cxt.gen.culling = PVR_CULLING_NONE;
        cxt.depth.comparison = PVR_DEPTHCMP_GEQUAL;
        pvr_poly_compile(&sFlat, &cxt);
        labels_build();
        built = TRUE;
    }
    printf("[rhdc] PowerVR test card\n");

    for (;;) {
        if (DcMenu_Pad() & CONT_START) break;
        pvr_wait_ready();
        pvr_scene_begin();
        for (i = 0; i < 3; i++) {
            pvr_list_begin(kLists[i]);
            draw_list(kLists[i]);
            pvr_list_finish();
        }
        pvr_scene_finish();
    }
}
