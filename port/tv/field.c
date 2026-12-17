/*
 * The field (towns and dungeons) and its dialogue.
 *
 * The world is task list B and the 2D list C, under battle.c's cameras. This file moves the 2D to
 * the tv screen's edges, stretches letterbox bars, fades and full-screen pictures, and widens the
 * culling.
 *
 * The DS top screen is not shown. The nation and area name appear on a plate in the top left corner
 * when an area is entered.
 */
#include "tv_screens.h"

/* ---- the game's memory ---- */

#define FLD_SYS 0x021600ACu      /* -> the field screen */
#define FLD_MGR 0x02160204u      /* -> the field object manager */
#define FLD_FLAGS 0x02160200u    /* -> the game state: +0x34 the field's flags */
#define FLD_BATTLE_HUD 0x02160A74u
#define FLD_MSG 0x021600A0u      /* -> the message window's state; +4 -> the event work */
#define FLD_DUAL_3D 0x02162864u  /* the main loop: nonzero while both screens draw 3D on alternate frames */
#define FLD_LIST_C 0x021628A4u   /* the main loop: first task of list C */
#define FLD_TASK_NEXT 0x10
#define FLD_POWCNT1 0x04000304u
#define FLD_MASTER_BRIGHT 0x0400006Cu
#define FLD_MASTER_BRIGHT_SUB 0x0400106Cu
#define FLD_DISPCNT_SUB 0x04001000u
#define FLD_POLYGON_ATTR 0x040004A4u

/* The object manager. */
#define MGR_SKIP 0x121   /* bit 0: X >> shown */
#define MGR_MAP_ID 0x72
#define MGR_NESTED 0x12a /* bit 1: another screen runs over the field and the field's tasks return early */
/* The field screen. */
#define SCR_TASK40 0x40   /* its draw task; in list C while the field draws */
#define SCR_MSG_CANVAS 0x78
#define SCR_PLACE_NAMES 0xA8 /* the place names' message file */
#define SCR_LABELS 0xB4      /* six labels of 0x50 bytes, each starting with its canvas */
#define SCR_TITLE_CANVAS 0x2E4
#define SCR_MENU 0x3A8
#define SCR_ICONS 0x3B0      /* seven icons of 0xA4 bytes */
#define SCR_BARS_ON 0x334
#define SCR_BARS_HEIGHT 0x335
#define SCR_FADE_ALPHA 0x8B8
#define ICON_SIZE 0xA4
#define ICON_X 0x9C
#define MENU_ENABLED 3
#define MENU_X 8
#define CANVAS_Y 0x48
#define MSG_PARTS 0x34
#define MSG_LINES 0x3C

#define ICON_MAP_NAME 3
#define ICON_CAMP 5

/* Game functions and data. */
#define FN_MSG_FIND 0x020A95D0u     /* finds a message of a file by its id */
#define FN_TEXT_WIDTH 0x020A96F0u   /* a message's width in pixels */
#define FN_VRAM_TRANSFER 0x021254A8u /* NNS_GfdRegisterNewVramTransferTask */
#define FN_FILL_RECT 0x021099F8u    /* draws an untextured rectangle */
#define FLD_TEX_ALLOC 0x02156150u   /* -> the texture VRAM allocator */
#define FLD_PLTT_ALLOC 0x02156158u  /* -> the palette VRAM allocator */
#define FLD_BAR_RECT 0x0213F1A8u    /* the letterbox bars' rectangle */

/* Offsets to the tv places. With the expanded HUD (Tv_UiSide) CAMP is at the wide view's
 * left edge and the icons at its right. */
#define TV_CAMP_DY 16                  /* DS y 179 -> tv 219 */
#define TV_ICON_DX (24 + Tv_UiSide())  /* round Y icon: DS (220, 157) -> tv (276, 197) */
#define TV_ICON_DY 16
#define TV_SKIP_DX (24 + Tv_UiSide())  /* X >> (skip): DS (216, 4) -> tv (272, 8) */
#define TV_SKIP_DY (-20)
#define BALLOON_DY (-16)               /* 16 px up: the name plate ends up 8 px from the top */
#define BALLOON_TEXT_BELOW 0x40        /* dialogue text above DS y 64 belongs to the balloon */

static u32 fld_screen(void) { return GR32(FLD_SYS); }
static u32 fld_mgr(void) { return GR32(FLD_MGR); }

/* ---- which screen is up ---- */

BOOL TvField_On(void)
{
    u32 scr = fld_screen(), task;
    if (scr == 0 || GR32(FLD_BATTLE_HUD) != 0 || GR32(FLD_DUAL_3D) != 0 || (GR32(FLD_POWCNT1) & 0x8000) ||
        (GR8(fld_mgr() + MGR_NESTED) & 2))
        return FALSE;
    for (task = GR32(FLD_LIST_C); task != 0; task = GR32(task + FLD_TASK_NEXT))
        if (task == scr + SCR_TASK40) return TRUE;
    return FALSE;
}

BOOL TvField_Ui(void) { return TvField_On() || TvFieldDual_On(); }

/* ---- the area name ---- */

/* The plate is shown for a few seconds on a new map, not when coming back from the menu or a
 * battle. It leaves at once if a balloon opens, and waits while only one screen is faded or the
 * letterbox is up. Its timer is not saved, so loading a state shows it again. */
#define PLATE_IN 12
#define PLATE_HOLD 150
#define PLATE_OUT 12
#define PLATE_END (PLATE_IN + PLATE_HOLD + PLATE_OUT)

/* The area name goes from DS (84, 31) on the top screen to tv (27, 26), the nation from
 * (11, 4) to (19, 8). */
#define PLATE_X 9  /* tv x of the plate's left end, 18 px before the name as on the DS */
#define PLATE_Y 23 /* tv y of its top row */
#define PLATE_H 17
#define PLATE_PAD 10 /* plate to the right of the name */
#define NAME_X (27 - PLATE_X) /* from the plate's corner, as the three below */
#define NAME_Y (26 - PLATE_Y)
#define NATION_X (19 - PLATE_X)
#define NATION_Y (8 - PLATE_Y)

static u16 fld_plateMap;
static s32 fld_plateFrame;
static BOOL fld_plateShown;
static s32 fld_plateSlide; /* how far the plate is moved left, in tv pixels */
static s32 fld_nameWidth;

/* The area name's width in pixels. The name is the place names' message with the map's id. */
static s32 fld_name_width(u32 scr, u16 map)
{
    u32 file = GR32(scr + SCR_PLACE_NAMES), text;
    if (file == 0) return 0;
    text = tv_call(&rt_cpu9, FN_MSG_FIND, file, map);
    return text != 0 ? (s32)tv_call(&rt_cpu9, FN_TEXT_WIDTH, text) : 0;
}

static BOOL fld_balloon_up(void)
{
    u32 st = GR32(FLD_MSG);
    return st != 0 && GR16(st + MSG_PARTS) != 0;
}

static BOOL fld_plate_can_show(u32 scr)
{
    return GR32(scr + SCR_TITLE_CANVAS) != 0 && GR16(FLD_MASTER_BRIGHT) == GR16(FLD_MASTER_BRIGHT_SUB) &&
           GR8(scr + SCR_BARS_ON) == 0 && GR8(scr + SCR_BARS_HEIGHT) == 0 &&
           !(GR32(FLD_DISPCNT_SUB) & 0x10); /* 2D OBJ mapping, which the field's top screen uses */
}

/*
 * The nation and name as one texture. On the top screen they are sprites: the nation three 32x16
 * cells from tile 384 (palette 2), the name five 32x16 and one 8x16 from tile 448 (palette 3).
 * Tiles 384-511 are one 256x32 picture, copied into a 16-color texture with both palettes after it.
 * The memory is the field's and goes away with it, so the texture is made again after any screen
 * over the field.
 *
 * The area's tiles arrive at a V-blank, so copy on the second frame and show the plate on the
 * third.
 */
#define ART_TILE 384
#define ART_W 256
#define ART_H 32
#define ART_BYTES (ART_W * ART_H / 2)
#define ART_COLORS_BYTES 64
#define NATION_W 96 /* texels (0, 0) to (96, 16) */
#define NAME_W 168  /* texels (0, 16) to (168, 32) */
#define NATION_PAL 2
#define NAME_PAL 3
#define SUB_OBJ_CHAR 0x06600000u
#define SUB_OBJ_PLTT 0x05000600u
#define XFER_TEX 0  /* NNS_GFD_DST_3D_TEX_VRAM */
#define XFER_PLTT 1 /* NNS_GFD_DST_3D_TEX_PLTT */
/* TEXIMAGE_PARAM: 256 x 32, 16 colours, colour 0 transparent */
#define ART_PARAM(addr) ((addr) >> 3 | 5u << 20 | 2u << 23 | 3u << 26 | 1u << 29)
#define VRAM_KEY_ADDR(key) (((key) & 0xFFFF) << 3)
/* The transfers run at a VBlank, so the texture and palettes wait in game memory, at the
 * end of the module window, which the game never uses. */
#define ART_BUF_SIZE (ART_BYTES + ART_COLORS_BYTES)
static u32 fld_art_buf(void) { return TV_MODULE_BASE + rt_tv_mem_size - 0x1100u; }

enum { ART_NONE, ART_WAIT, ART_SENT, ART_READY };
static u8 fld_art;
static u32 fld_artTex, fld_artPltt; /* VRAM addresses, 0 if not allocated */
static u32 fld_artCanvas;           /* the canvas of the name it was made from */

static void fld_forget_art(void)
{
    fld_art = ART_NONE;
    fld_artTex = fld_artPltt = 0;
}

/* Makes the texture and its palettes and queues them for transfer. Returns FALSE if VRAM or
 * the transfer queue is full, and is then tried again on the next frame. */
static BOOL fld_send_art(void)
{
    Cpu *c = &rt_cpu9;
    u32 buf = fld_art_buf(), key;
    int r, t;
    if (fld_artTex == 0) {
        key = tv_call(c, GR32(FLD_TEX_ALLOC), ART_BYTES, 0, 0);
        if (key == 0) return FALSE;
        fld_artTex = VRAM_KEY_ADDR(key);
    }
    if (fld_artPltt == 0) {
        key = tv_call(c, GR32(FLD_PLTT_ALLOC), ART_COLORS_BYTES, 0, 0);
        if (key == 0) return FALSE;
        fld_artPltt = VRAM_KEY_ADDR(key);
    }
    /* An 8x8 tile is 8 rows of 4 bytes. A texture row takes one such row from each of 32
     * tiles. */
    for (r = 0; r < ART_H; r++)
        for (t = 0; t < ART_W / 8; t++)
            GW32(buf + 4u * (u32)(r * (ART_W / 8) + t),
                 GR32(SUB_OBJ_CHAR + ART_TILE * 32 + 4u * (u32)(((r >> 3) * 32 + t) * 8 + (r & 7))));
    for (t = 0; t < 16; t++) {
        GW16(buf + ART_BYTES + 2u * (u32)t, GR16(SUB_OBJ_PLTT + 2u * (u32)(NATION_PAL * 16 + t)));
        GW16(buf + ART_BYTES + 2u * (u32)(16 + t), GR16(SUB_OBJ_PLTT + 2u * (u32)(NAME_PAL * 16 + t)));
    }
    return tv_call(c, FN_VRAM_TRANSFER, XFER_TEX, fld_artTex, buf, ART_BYTES) &&
           tv_call(c, FN_VRAM_TRANSFER, XFER_PLTT, fld_artPltt, buf + ART_BYTES, ART_COLORS_BYTES);
}

void TvField_Tick(void)
{
    u32 scr = fld_screen();
    u16 map;
    s32 f, w;

    fld_plateShown = FALSE;
    if (scr == 0 || !TvField_On()) {
        fld_forget_art(); /* the field's VRAM was released */
        return;
    }
    map = (u16)GR16(fld_mgr() + MGR_MAP_ID);
    if (map != fld_plateMap) {
        fld_plateMap = map;
        fld_plateFrame = 0;
        fld_nameWidth = 0;
        fld_forget_art();
    }
    if (GR32(scr + SCR_TITLE_CANVAS) != fld_artCanvas) {
        fld_artCanvas = GR32(scr + SCR_TITLE_CANVAS);
        fld_forget_art();
    }
    if (fld_plateFrame >= PLATE_END || !fld_plate_can_show(scr)) return;
    if (fld_nameWidth == 0) {
        fld_nameWidth = fld_name_width(scr, map);
        if (fld_nameWidth == 0) return;
    }
    if (fld_art != ART_READY) {
        if (fld_art == ART_NONE) fld_art = ART_WAIT;
        else if (fld_art == ART_WAIT) {
            if (fld_send_art()) fld_art = ART_SENT;
        } else fld_art = ART_READY;
        if (fld_art != ART_READY) return;
    }
    if (fld_balloon_up() && fld_plateFrame < PLATE_IN + PLATE_HOLD) {
        /* a balloon is up: slide the plate out */
        fld_plateFrame = fld_plateFrame < PLATE_IN ? PLATE_END - fld_plateFrame : PLATE_IN + PLATE_HOLD;
    }
    f = fld_plateFrame++;
    w = PLATE_X + 18 + fld_nameWidth + PLATE_PAD + 8;
    if (f < PLATE_IN) fld_plateSlide = w * (PLATE_IN - f) / PLATE_IN;
    else if (f < PLATE_IN + PLATE_HOLD) fld_plateSlide = 0;
    else fld_plateSlide = w * (f - PLATE_IN - PLATE_HOLD + 1) / PLATE_OUT;
    fld_plateShown = TRUE;
}

/* The top screen's plate is cream with a darker edge and rounded ends. For each of its 17
 * rows: the inset of its ends, and whether the end pixels have the edge colour. */
static const u8 fld_plateInset[PLATE_H] = {5, 3, 2, 1, 1, 0, 0, 0, 0, 0, 0, 0, 1, 1, 2, 3, 5};
static const u8 fld_plateEdge[PLATE_H] = {1, 1, 1, 1, 0, 1, 1, 0, 0, 0, 0, 1, 0, 1, 1, 1, 1};
#define PLATE_FILL 0x435d /* RGB555 (29, 26, 16) */
#define PLATE_EDGE 0x3efa /* (26, 23, 15) */
#define PLATE_Z 0x2bc

#define G3_MTX_PUSH 0x04000444u
#define G3_MTX_POP 0x04000448u
#define G3_MTX_SCALE 0x0400046Cu
#define G3_MTX_TRANS 0x04000470u
#define G3_COLOR 0x04000480u
#define G3_TEXCOORD 0x04000488u
#define G3_VTX_16 0x0400048Cu
#define G3_VTX_XY 0x04000494u
#define G3_TEXIMAGE_PARAM 0x040004A8u
#define G3_TEXPLTT_BASE 0x040004ACu
#define G3_BEGIN_VTXS 0x04000500u
#define G3_END_VTXS 0x04000504u

/* The plate is drawn at a scale of 32 pixels a unit, so a 4.12 coordinate is the pixel offset
 * times 128. Rows with the same inset and edge are merged into one rectangle. */
#define PLATE_UNIT 32
#define PLATE_V(x, y) ((u32)(u16)((x) * (0x1000 / PLATE_UNIT)) | (u32)(u16)((y) * (0x1000 / PLATE_UNIT)) << 16)

/* An untextured rectangle at (x, y) from the plate's corner. */
static void fld_quad(s32 x, s32 y, s32 w, s32 h, u16 color)
{
    if (w <= 0) return;
    GW32(G3_COLOR, color);
    GW32(G3_VTX_16, PLATE_V(x, y));
    GW32(G3_VTX_16, 0); /* z comes from the matrix */
    GW32(G3_VTX_XY, PLATE_V(x, y + h));
    GW32(G3_VTX_XY, PLATE_V(x + w, y + h));
    GW32(G3_VTX_XY, PLATE_V(x + w, y));
}

/* Texel (u, v) in TEXCOORD's units of 1/16. */
#define TEXEL(u, v) ((u32)(u16)((u) << 4) | (u32)(u16)((v) << 4) << 16)
#define ART_Z 0x800 /* half a pixel nearer than the plate */

/* A w x h piece of the art texture from texel (u, v), at (x, y) from the plate's corner. */
static void fld_art_quad(s32 x, s32 y, s32 u, s32 v, s32 w, s32 h)
{
    GW32(G3_TEXCOORD, TEXEL(u, v));
    GW32(G3_VTX_16, PLATE_V(x, y));
    GW32(G3_VTX_16, ART_Z);
    GW32(G3_TEXCOORD, TEXEL(u, v + h));
    GW32(G3_VTX_XY, PLATE_V(x, y + h));
    GW32(G3_TEXCOORD, TEXEL(u + w, v + h));
    GW32(G3_VTX_XY, PLATE_V(x + w, y + h));
    GW32(G3_TEXCOORD, TEXEL(u + w, v));
    GW32(G3_VTX_XY, PLATE_V(x + w, y));
}

void TvField_DrawPlate(void)
{
    s32 x0, w, r, n, a, b;
    if (!fld_plateShown) return;
    x0 = PLATE_X - Tv_UiSide() - fld_plateSlide; /* with the expanded HUD, from the wide view's edge */
    w = 18 + fld_nameWidth + PLATE_PAD;         /* right end from x0, exclusive */
    GW32(G3_TEXIMAGE_PARAM, 0);
    GW32(FLD_POLYGON_ATTR, 0x1f00c0);
    GW32(G3_MTX_PUSH, 0);
    GW32(G3_MTX_TRANS, (u32)((x0 - TV_MARGIN_X) << 12));
    GW32(G3_MTX_TRANS, (u32)((PLATE_Y - TV_MARGIN_Y) << 12));
    GW32(G3_MTX_TRANS, (u32)(PLATE_Z << 12));
    GW32(G3_MTX_SCALE, PLATE_UNIT << 12);
    GW32(G3_MTX_SCALE, PLATE_UNIT << 12);
    GW32(G3_MTX_SCALE, 0x1000);
    GW32(G3_BEGIN_VTXS, 1);
    for (r = 0; r < PLATE_H; r += n) {
        for (n = 1; r + n < PLATE_H && fld_plateInset[r + n] == fld_plateInset[r] &&
                    fld_plateEdge[r + n] == fld_plateEdge[r];
             n++) {
        }
        a = fld_plateInset[r];
        b = w - fld_plateInset[r];
        if (fld_plateEdge[r]) {
            fld_quad(a, r, 1, n, PLATE_EDGE);
            fld_quad(b - 1, r, 1, n, PLATE_EDGE);
            a++;
            b--;
        }
        fld_quad(a, r, b - a, n, PLATE_FILL);
    }
    GW32(G3_END_VTXS, 0);
    /* the nation and the name on top, from the texture made in TvField_Tick */
    GW32(G3_TEXIMAGE_PARAM, ART_PARAM(fld_artTex));
    GW32(G3_COLOR, 0x7fff);
    GW32(G3_BEGIN_VTXS, 1);
    GW32(G3_TEXPLTT_BASE, fld_artPltt >> 4);
    fld_art_quad(NATION_X, NATION_Y, 0, 0, NATION_W, 16);
    GW32(G3_TEXPLTT_BASE, (fld_artPltt + 32) >> 4);
    fld_art_quad(NAME_X, NAME_Y, 0, 16, NAME_W, 16);
    GW32(G3_END_VTXS, 0);
    GW32(G3_TEXIMAGE_PARAM, 0);
    GW32(G3_MTX_POP, 1);
}

/* ---- CAMP and the script plates (0x02056AC0) ---- */

#define CAMP_W 46
#define CAMP_TV_X 8 /* tv x of CAMP at rest */

/* The x offset of an icon w wide at DS x. CAMP rests at x 0 and hides at -46; on the tv it
 * rests 8 px from the edge and hides just past it. Plates that slide in from the left
 * (hidden at -w) come from the tv screen's edge. */
static s32 fld_icon_dx(int i, s32 x, s32 w)
{
    s32 ui = Tv_UiSide();
    if (i == ICON_CAMP) return CAMP_TV_X - ui + x * (CAMP_W + CAMP_TV_X + ui) / CAMP_W - (x + TV_MARGIN_X);
    if (x < 0 && w > 0) return x * TV_MARGIN_X / w;
    return 0;
}

static int fld_iconPushed;

/* Hooked at an icon's draw: r4 is its index, its quad is on the stack (x at +0xA, w at
 * +0x10). */
static u32 fld_icon_draw(Cpu *c)
{
    u32 sp = c->r[13];
    int i = (int)c->r[4];
    if (!TvField_On()) return 0;
    Tv_Push(fld_icon_dx(i, GRS16(sp + 0xA), GRS16(sp + 0x10)), i == ICON_CAMP ? TV_CAMP_DY : 0);
    fld_iconPushed = 1;
    return 0;
}

static u32 fld_icon_done(Cpu *c)
{
    (void)c;
    if (fld_iconPushed) Tv_Pop();
    fld_iconPushed = 0;
    return 0;
}

/* ---- choice menu rows (0x02056460) ---- */

/* On the DS, rows of 140x22 slide in from x 256 to 120 at y 94-191, their art running 4 px
 * past the right edge. On the tv they slide in from the right edge to x 184 at y 135-232,
 * running past it by the same amount. With the expanded HUD the edge is the wide view's. */
#define MENU_REST 120
#define MENU_TV_REST (Tv_Width() - 136)
#define MENU_DY 17

static s32 fld_menu_dx(s32 x)
{
    s32 ui = Tv_UiSide();
    s32 tx;
    if (x >= MENU_REST)
        tx = MENU_TV_REST + ui + (x - MENU_REST) * (Tv_Width() - MENU_TV_REST + ui) / (256 - MENU_REST);
    else
        tx = x + MENU_TV_REST + ui - MENU_REST;
    return tx - (x + TV_MARGIN_X);
}

static int fld_menuPushed;

/* Hooked at a row's draw: its quad is on the stack (x at +0xA). */
static u32 fld_menu_draw(Cpu *c)
{
    TvBattle_HideSub(); /* event choices during a battle replace the turn order */
    if (!TvField_On()) return 0;
    Tv_Push(fld_menu_dx(GRS16(c->r[13] + 0xA)), MENU_DY);
    fld_menuPushed = 1;
    return 0;
}

static u32 fld_menu_done(Cpu *c)
{
    (void)c;
    if (fld_menuPushed) Tv_Pop();
    fld_menuPushed = 0;
    return 0;
}

/* ---- text windows ---- */

BOOL TvField_CanvasShift(u32 canvas, s32 *dx, s32 *dy)
{
    u32 scr = fld_screen(), menu, st;
    int i;
    if (scr == 0 || !TvField_Ui()) return FALSE;
    if (canvas == GR32(scr + SCR_MSG_CANVAS)) {
        if ((s32)GR32(canvas + CANVAS_Y) >= BALLOON_TEXT_BELOW << 12) {
            /* a system message stays in the middle, or above the description over
             * Historia's chart */
            st = GR32(FLD_MSG);
            *dx = 0;
            *dy = st != 0 ? TvChron_MsgDy(GR8(st + MSG_LINES)) : 0;
            return *dy != 0;
        }
        *dx = 0;
        *dy = BALLOON_DY;
        return TRUE;
    }
    menu = GR32(scr + SCR_MENU);
    for (i = 0; i < 4; i++) {
        if (canvas != GR32(scr + SCR_LABELS + 0x50u * (u32)i)) continue;
        if (menu != 0 && GR8(menu + MENU_ENABLED + (u32)i)) {
            *dx = fld_menu_dx((s32)GR32(menu + MENU_X + 4u * (u32)i) >> 12);
            *dy = MENU_DY;
            return TRUE;
        }
        if (i == 0) {
            u32 icon = scr + SCR_ICONS + ICON_SIZE * ICON_MAP_NAME;
            if (GR8(icon)) {
                *dx = fld_icon_dx(ICON_MAP_NAME, (s32)GR32(icon + ICON_X) >> 12, 0x8c);
                *dy = 0;
            } else {
                *dx = 0; /* the speaker's name moves with the balloon */
                *dy = BALLOON_DY;
            }
            return TRUE;
        }
        return FALSE;
    }
    return FALSE;
}

/* ---- the field draw task (0x02042634) ---- */

static int fld_drawTv;   /* this draw is for the tv screen */
static int fld_drawPush; /* a matrix was pushed for the draw in progress */

static u32 fld_draw_entry(Cpu *c)
{
    (void)c;
    fld_drawTv = TvField_On();
    fld_drawPush = 0;
    return 0;
}

/* Fades and pictures as large as the DS screen are stretched over the tv screen. */
static u32 fld_draw_full(Cpu *c)
{
    (void)c;
    if (fld_drawTv) Tv_PushFullScreen();
    return 0;
}

static u32 fld_draw_full_done(Cpu *c)
{
    (void)c;
    if (fld_drawTv) Tv_Pop();
    return 0;
}

/* The letterbox bars span the tv screen, from its top and bottom edges. r0 is their shared
 * rectangle: x at +2, y at +4, w at +8. */
static u32 fld_bar_top(Cpu *c)
{
    u32 r = c->r[0];
    if (!fld_drawTv) return 0;
    GW16(r + 2, (u32)-TV_VIEW_MARGIN_X);
    GW16(r + 8, (u32)TV_VIEW_WIDTH);
    GW16(r + 4, (u32)(GRS16(r + 4) - TV_MARGIN_Y));
    return 0;
}

static u32 fld_bar_bottom(Cpu *c)
{
    u32 r = c->r[0];
    if (!fld_drawTv) return 0;
    GW16(r + 2, (u32)-TV_VIEW_MARGIN_X);
    GW16(r + 4, (u32)(GRS16(r + 4) + TV_MARGIN_Y));
    return 0;
}

/* X >> goes to the top right corner. */
static u32 fld_draw_skip(Cpu *c)
{
    (void)c;
    if (!fld_drawTv) return 0;
    Tv_Push(TV_SKIP_DX, TV_SKIP_DY);
    fld_drawPush = 1;
    return 0;
}

/* The round Y and R icons go to the bottom right corner. */
static u32 fld_draw_icon(Cpu *c)
{
    (void)c;
    if (!fld_drawTv) return 0;
    Tv_Push(TV_ICON_DX, TV_ICON_DY);
    fld_drawPush = 1;
    return 0;
}

static u32 fld_draw_pop(Cpu *c)
{
    (void)c;
    if (fld_drawPush) Tv_Pop();
    fld_drawPush = 0;
    return 0;
}

/* A 256x192 event picture stays in the middle with black around it, out to a wide screen's
 * edges. */
static u32 fld_draw_picture(Cpu *c)
{
    u32 sp = c->r[13], r;
    if (!fld_drawTv) return 0;
    /* the rectangle goes below sp, which is lowered so the calls leave it alone */
    c->r[13] = sp - 0x20;
    r = c->r[13];
    GW16(r + 0, GR16(FLD_BAR_RECT + 0));
    GW16(r + 2, GR16(FLD_BAR_RECT + 2));
    GW16(r + 4, GR16(FLD_BAR_RECT + 4));
    GW16(r + 6, GR16(FLD_BAR_RECT + 6));
    GW16(r + 8, GR16(FLD_BAR_RECT + 8));
    GW16(r + 10, GR16(FLD_BAR_RECT + 10));
    GW16(r + 12, 0);
    GW32(FLD_POLYGON_ATTR, 0x1f0080);
    GW16(r + 2, (u32)-TV_VIEW_MARGIN_X);
    GW16(r + 4, (u32)-TV_MARGIN_Y);
    GW16(r + 8, (u32)TV_VIEW_WIDTH);
    GW16(r + 10, (u32)TV_MARGIN_Y);
    tv_call(c, FN_FILL_RECT, r);
    GW16(r + 4, 192);
    tv_call(c, FN_FILL_RECT, r);
    GW16(r + 4, 0);
    GW16(r + 8, (u32)TV_VIEW_MARGIN_X);
    GW16(r + 10, 192);
    tv_call(c, FN_FILL_RECT, r);
    GW16(r + 2, 256);
    tv_call(c, FN_FILL_RECT, r);
    c->r[13] = sp;
    GW32(FLD_POLYGON_ATTR, 0x1f0080);
    return 0;
}

/* The end of the draw task without a fade (r0: the fade's alpha, 0). The area name's plate
 * is drawn last. */
static u32 fld_draw_end_nofade(Cpu *c)
{
    if (fld_drawTv && c->r[0] == 0) TvField_DrawPlate();
    return 0;
}

static u32 fld_draw_end(Cpu *c)
{
    (void)c;
    if (fld_drawTv) {
        Tv_Pop(); /* the fade's */
        TvField_DrawPlate();
    }
    return 0;
}

/* ---- an event on both DS screens: bars, fade and X >> (0x02046238, 0x02046370) ---- */

static u32 fld_dual_bar_top(Cpu *c)
{
    u32 r = c->r[0];
    if (!TvFieldDual_On()) return 0;
    GW16(r + 2, (u32)-TV_VIEW_MARGIN_X);
    GW16(r + 8, (u32)TV_VIEW_WIDTH);
    GW16(r + 4, (u32)(GRS16(r + 4) - TV_MARGIN_Y));
    return 0;
}

static u32 fld_dual_bar_bottom(Cpu *c)
{
    u32 r = c->r[0];
    if (!TvFieldDual_On()) return 0;
    GW16(r + 2, (u32)-TV_VIEW_MARGIN_X);
    GW16(r + 4, (u32)(GRS16(r + 4) + TV_MARGIN_Y));
    return 0;
}

static int fld_dualPushed;

static u32 fld_dual_fade(Cpu *c)
{
    (void)c;
    fld_dualPushed = TvFieldDual_On();
    if (fld_dualPushed) Tv_PushFullScreen();
    return 0;
}

/* After the fade, the White Chronicle's description (dual.c) replaces the DS's. */
static u32 fld_dual_top(Cpu *c)
{
    (void)c;
    if (!fld_dualPushed) return 0;
    fld_dualPushed = 0;
    Tv_Pop();
    TvChron_HistTop();
    return 0x02046354u;
}

static u32 fld_dual_skip(Cpu *c)
{
    (void)c;
    fld_dualPushed = TvFieldDual_On();
    if (fld_dualPushed) Tv_Push(TV_SKIP_DX, TV_SKIP_DY);
    return 0;
}

static u32 fld_dual_skip_done(Cpu *c)
{
    (void)c;
    if (fld_dualPushed) Tv_Pop();
    fld_dualPushed = 0;
    return 0;
}

/* The White Chronicle's chart replaces the DS's. */
static u32 fld_dual_bottom(Cpu *c)
{
    (void)c;
    if (!TvFieldDual_On()) return 0;
    TvChron_HistBottom();
    return 0x02046434u;
}

/* ---- the message window (0x0203F038) ---- */

/* The balloon with its tail, the speaker's name plate, the "next" arrow and the page
 * counter move up together. The frame of a list stays in the middle, or above the White
 * Chronicle's chart when that is up. */
static int fld_msgTv, fld_msgPushed;
static s32 fld_msgUp;

static u32 fld_msg_begin(Cpu *c)
{
    (void)c;
    fld_msgTv = TvField_Ui();
    fld_msgPushed = 0;
    if (fld_msgTv) {
        Tv_Push(0, BALLOON_DY);
        fld_msgPushed = 1;
    }
    return 0;
}

static u32 fld_msg_hide_sub(Cpu *c)
{
    (void)c;
    if (GR16(GR32(FLD_MSG) + MSG_PARTS) != 0) TvBattle_HideSub(); /* hides the turn order */
    return 0;
}

static u32 fld_msg_pop(Cpu *c)
{
    (void)c;
    if (fld_msgPushed) Tv_Pop();
    fld_msgPushed = 0;
    return 0;
}

static u32 fld_msg_list(Cpu *c)
{
    (void)c;
    fld_msgUp = fld_msgTv ? TvChron_MsgDy(GR8(GR32(FLD_MSG) + MSG_LINES)) : 0;
    return 0;
}

/* One piece of the list's frame: its quad is on the stack, with y at +0x138. */
static u32 fld_msg_list_piece(Cpu *c)
{
    u32 v = c->r[13] + 0x138;
    if (fld_msgUp) GW16(v, (u32)(GRS16(v) + fld_msgUp));
    return 0;
}

static u32 fld_msg_rest(Cpu *c)
{
    (void)c;
    if (fld_msgTv) {
        Tv_Push(0, BALLOON_DY);
        fld_msgPushed = 1;
    }
    return 0;
}

/* The return taken without a page counter (r0: the counter, 0). */
static u32 fld_msg_end_early(Cpu *c)
{
    if (c->r[0] == 0) fld_msg_pop(c);
    return 0;
}

/* ---- portraits (0x020EC6F8) ---- */

/* An event portrait is a model node in the list at +0x28 (node +0, id +6, next +0x24). Id 1 is
 * the left one, mirrored, id 2 the right one. Both are anchored at DS (128, 64). On the tv they
 * move to their side's edge and to the bottom. */
static BOOL fld_face_shift(u32 node, s32 *dx, s32 *dy)
{
    u32 work = GR32(FLD_MSG + 4), f;
    u32 id;
    if (work == 0) return FALSE;
    for (f = GR32(work + 0x28); f != 0; f = GR32(f + 0x24)) {
        if (GR32(f) == node) {
            id = GR16(f + 6);
            *dx = id == 1 ? -TV_MARGIN_X : id == 2 ? TV_MARGIN_X : 0;
            *dy = TV_MARGIN_Y;
            return TRUE;
        }
    }
    return FALSE;
}

/* Hooked at a model's translation: r0, r1 are x, y and r4 is the node. */
static u32 fld_model_place(Cpu *c)
{
    s32 dx = 0, dy = 0;
    BOOL camp = TvCamp_On();
    if (TvField_Ui()) fld_face_shift(c->r[4], &dx, &dy);
    else if (camp) TvCamp_FaceShift(&dx, &dy); /* the camp menu's portrait */
    else TvCard_PictureShift(&dx, &dy);         /* the chapter card's picture */
    c->r[0] += (u32)(dx << 12);
    c->r[1] += (u32)(dy << 12);
    return 0;
}

/* ---- characters (0x020ED4C4) and event sprites (0x020EA64C) culled to the tv screen ---- */

/* TRUE if (x, y) is on the tv screen (x -32..288 plus a wide screen's sides, y -24..216) or
 * within the margin the game leaves around the DS screen: 48 at the sides, more below for a
 * sprite that stands there. */
static BOOL fld_on_tv(s32 x, s32 y, s32 top, s32 bottom)
{
    s32 side = Tv_Side();
    return !(x < -80 - side || x > 336 + side || y < top || y > bottom);
}

/* r1, r4: the object's screen x and y. */
static u32 fld_object_cull(Cpu *c)
{
    return fld_on_tv((s32)c->r[1], (s32)c->r[4], -40, 264) ? 0x020ED7B4u : 0x020ED798u;
}

static s32 fld_spriteDy;   /* fx32, down with the tv camera */
static BOOL fld_spriteClose;

static u32 fld_sprites_entry(Cpu *c)
{
    (void)c;
    fld_spriteDy = TvFieldDual_ScreenDy() << 12;
    fld_spriteClose = TvFieldDual_Close();
    return 0;
}

/* r2, r3: the sprite's screen x and y. */
static u32 fld_sprite_cull(Cpu *c)
{
    return fld_on_tv((s32)c->r[2], (s32)c->r[3], -48, 240) ? 0x020EA724u : 0x020EA720u;
}

/* The stair out of Historia is shown 5/4 larger, scaled about the DS screen's middle. */
static s32 fld_close(s32 v, s32 mid) { return (mid << 12) + (v - (mid << 12)) * 5 / 4; }

/* r0, r1: the sprite's position. */
static u32 fld_sprite_place(Cpu *c)
{
    s32 x = (s32)c->r[0], y = (s32)c->r[1] + fld_spriteDy;
    if (fld_spriteClose) {
        x = fld_close(x, 128);
        y = fld_close(y, 96);
    }
    c->r[0] = (u32)x;
    c->r[1] = (u32)y;
    return 0;
}

/* r0, r1: its scale. */
static u32 fld_sprite_scale(Cpu *c)
{
    if (fld_spriteClose) {
        c->r[0] = (u32)((s32)c->r[0] * 5 / 4);
        c->r[1] = (u32)((s32)c->r[1] * 5 / 4);
    }
    return 0;
}

/* ---- the tables ---- */

const TvHook tv_hooks_field[] = {
    {0x02042634, fld_draw_entry, 0},
    {0x020EA64C, fld_sprites_entry, 0},
    TV_HOOKS_END,
};

const TvHook tv_patches_field[] = {
    /* the field draw task */
    {0x0204266C, fld_draw_full, 0},
    {0x02042670, fld_draw_full_done, 0},
    {0x02042880, fld_bar_top, 0},
    {0x020428A0, fld_bar_bottom, 0},
    {0x02042940, fld_draw_skip, 0},
    {0x02042944, fld_draw_pop, 0},
    {0x02042964, fld_draw_full, 0},
    {0x02042968, fld_draw_full_done, 0},
    {0x020429BC, fld_draw_picture, 0},
    {0x02042AC4, fld_draw_icon, 0},
    {0x02042AC8, fld_draw_pop, 0},
    {0x02042B38, fld_draw_icon, 0},
    {0x02042B3C, fld_draw_pop, 0},
    {0x02042C08, fld_draw_icon, 0},
    {0x02042C0C, fld_draw_pop, 0},
    {0x02042C80, fld_draw_icon, 0},
    {0x02042C84, fld_draw_pop, 0},
    {0x0204375C, fld_draw_end_nofade, 0},
    {0x020437DC, fld_draw_full, 0},
    {0x020437E0, fld_draw_end, 0},
    /* an event on both screens */
    {0x02046314, fld_dual_bar_top, 0},
    {0x02046334, fld_dual_bar_bottom, 0},
    {0x0204634C, fld_dual_fade, 0},
    {0x02046350, fld_dual_top, 0},
    {0x02046420, fld_dual_skip, 0},
    {0x02046424, fld_dual_skip_done, 0},
    {0x02046430, fld_dual_bottom, 0},
    /* CAMP and the plates, the choice menu */
    {0x02056B88, fld_icon_draw, 0},
    {0x02056B8C, fld_icon_done, 0},
    {0x02056520, fld_menu_draw, 0},
    {0x02056524, fld_menu_done, 0},
    /* the message window */
    {0x0203F088, fld_msg_begin, 0},
    {0x0203F08C, fld_msg_hide_sub, 0},
    {0x0203F85C, fld_msg_pop, 0},
    {0x0203F890, fld_msg_list, 0},
    {0x0203F940, fld_msg_list_piece, 0},
    {0x0203F958, fld_msg_rest, 0},
    {0x0203F9CC, fld_msg_end_early, 0},
    {0x0203FAAC, fld_msg_pop, 0},
    /* portraits, characters, event sprites */
    {0x020EC844, fld_model_place, 0},
    {0x020ED780, fld_object_cull, 0},
    {0x020EA704, fld_sprite_cull, 0},
    {0x020EA78C, fld_sprite_place, 0},
    {0x020EA7CC, fld_sprite_scale, 0},
    TV_HOOKS_END,
};

void tv_reset_field(void)
{
    fld_plateMap = 0;
    fld_plateFrame = PLATE_END;
    fld_plateShown = FALSE;
    fld_plateSlide = 0;
    fld_nameWidth = 0;
    fld_art = ART_NONE;
    fld_artTex = fld_artPltt = 0;
    fld_artCanvas = 0;
    fld_iconPushed = fld_menuPushed = 0;
    fld_drawTv = fld_drawPush = 0;
    fld_dualPushed = 0;
    fld_msgTv = fld_msgPushed = 0;
    fld_msgUp = 0;
    fld_spriteDy = 0;
    fld_spriteClose = FALSE;
}
