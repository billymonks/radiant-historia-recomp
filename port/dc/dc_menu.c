/* The boot menu: hold both triggers while the console starts. B switches between 640x480 and
 * 240p, A or START starts the game, which also starts by itself after a few seconds. Discs with
 * rhdc_args.txt skip it unless RH_MENU_KEYS is set. */
#include <kos.h>
#include <dc/pvr.h>
#include <dc/sq.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dc_hud.h"
#include "dc_testcard.h" /* DcVideo_Init */
#include "dc_menu.h"

#define TEX_W 512
#define TEX_H 256
#define LINE_H 16
#define LINES 8
#define SECONDS 10
#define POS_X 64.0f
#define POS_Y 140.0f

enum { L_TITLE, L_MODE = 2, L_SWITCH = 4, L_PLAY, L_TIME = 7 };

static pvr_ptr_t sTex;
static pvr_poly_hdr_t sHdr;
static u16 sLine[TEX_W * LINE_H] __attribute__((aligned(32)));

static void line(int i, const char *text) {
    DcHud_Text(sLine, TEX_W, text);
    sq_cpy((u8 *)sTex + i * sizeof sLine, sLine, sizeof sLine);
}

/* RH_MENU_KEYS replaces the pad with scripted presses, one letter a second, each held for
 * half of it: A, B, S (Start), X, Y, and U R D L for the d-pad. Any other character is a
 * pause. */
static uint32_t script_pad(const char *keys) {
    static int frame;
    int i = frame / 60, down = frame % 60 < 30;
    frame++;
    if (i >= (int)strlen(keys) || !down) return 0;
    switch (keys[i]) {
    case 'A': return CONT_A;
    case 'B': return CONT_B;
    case 'S': return CONT_START;
    case 'X': return CONT_X;
    case 'Y': return CONT_Y;
    case 'U': return CONT_DPAD_UP;
    case 'R': return CONT_DPAD_RIGHT;
    case 'D': return CONT_DPAD_DOWN;
    case 'L': return CONT_DPAD_LEFT;
    }
    return 0;
}

uint32_t DcMenu_Pad(void) {
    const char *keys = getenv("RH_MENU_KEYS");
    maple_device_t *dev;
    cont_state_t *st;
    if (keys) return script_pad(keys);
    dev = maple_enum_type(0, MAPLE_FUNC_CONTROLLER);
    st = dev ? (cont_state_t *)maple_dev_status(dev) : NULL;
    return st ? st->buttons : 0;
}

static void draw(void) {
    pvr_vertex_t v;
    float x1 = POS_X + TEX_W, y1 = POS_Y + LINES * LINE_H, v1 = (float)(LINES * LINE_H) / TEX_H;
    pvr_wait_ready();
    pvr_scene_begin();
    pvr_list_begin(PVR_LIST_OP_POLY);
    pvr_prim(&sHdr, sizeof sHdr);
    v.flags = PVR_CMD_VERTEX;
    v.z = 0.5f;
    v.argb = 0xFFFFFFFFu;
    v.oargb = 0;
    v.x = POS_X; v.y = y1; v.u = 0.0f; v.v = v1;
    pvr_prim(&v, sizeof v);
    v.x = POS_X; v.y = POS_Y; v.u = 0.0f; v.v = 0.0f;
    pvr_prim(&v, sizeof v);
    v.x = x1; v.y = y1; v.u = 1.0f; v.v = v1;
    pvr_prim(&v, sizeof v);
    v.flags = PVR_CMD_VERTEX_EOL;
    v.x = x1; v.y = POS_Y; v.u = 1.0f; v.v = 0.0f;
    pvr_prim(&v, sizeof v);
    pvr_list_finish();
    pvr_scene_finish();
}

static void show_mode(BOOL lowres) {
    line(L_MODE, lowres ? "Video mode:  240p (320x240)" : "Video mode:  480p (640x480)");
}

BOOL DcMenu_Run(BOOL *lowres) {
    pvr_poly_cxt_t cxt;
    uint32_t prev;
    int frames = 0, left = -1, i;
    BOOL done = FALSE;
    char text[TEX_W / 8 + 1];

    if (!DcVideo_Init()) return FALSE;
    sTex = pvr_mem_malloc(TEX_W * TEX_H * 2);
    if (!sTex) return FALSE;
    pvr_poly_cxt_txr(&cxt, PVR_LIST_OP_POLY, PVR_TXRFMT_RGB565 | PVR_TXRFMT_NONTWIDDLED, TEX_W, TEX_H, sTex,
                     PVR_FILTER_NONE);
    cxt.gen.culling = PVR_CULLING_NONE;
    pvr_poly_compile(&sHdr, &cxt);
    for (i = 0; i < TEX_H / LINE_H; i++) line(i, "");
    line(L_TITLE, "RADIANT HISTORIA");
    line(L_SWITCH, "Press B to change the video mode.");
    line(L_PLAY, "Press A or START to play.");
    show_mode(*lowres);

    prev = DcMenu_Pad(); /* a button held through the boot is not a press */
    while (!done) {
        uint32_t now = DcMenu_Pad(), pressed = now & ~prev;
        int sec;
        prev = now;
        if (pressed & (CONT_A | CONT_START)) done = TRUE;
        if (pressed & CONT_B) {
            *lowres = !*lowres;
            show_mode(*lowres);
            frames = 0;
        }
        if (frames >= SECONDS * 60) done = TRUE;
        if (done) break;
        sec = SECONDS - frames / 60;
        if (sec != left) {
            left = sec;
            snprintf(text, sizeof text, "Starting in %d second%s...", sec, sec == 1 ? "" : "s");
            line(L_TIME, text);
        }
        draw();
        frames++;
    }
    pvr_wait_ready(); /* the last scene still uses the texture */
    pvr_mem_free(sTex);
    sTex = NULL;
    return TRUE;
}
