/*
 * The battle's HUD, text and gauges.
 *
 * The HUD is 3D quads of list C. A patch before each draw call pushes a translation to the
 * element's tv place, and one after it pops it. Text follows its window.
 *
 * The turn order is engine B's sprites, see below.
 */
#include <string.h>
#include "tv_parts.h"
#include "tv_screens.h"

/* ---- the game's memory ---- */
#define BH_HUD 0x02160A74u       /* -> the battle HUD */
#define BH_TURN_UI 0x02160110u     /* -> the battle UI that owns the turn order */
#define BH_TALK_OWNER 0x02160260u
#define BH_OAM_TABLES 0x0216E274u /* the OAM managers' tables, 0x540 bytes each */

/* Offsets from the DS place to the tv place. With the expanded HUD the menu and the bottom
 * strip are at the wide view's left edge, the buttons at its right. */
#define MENU_DX (-32 - Tv_UiSide())
#define MENU_DY (-20)
#define BTN_ROOM (TV_SPANISH() && Tv_UiSide() == 0 ? 8 : 0) /* its command list is wider */
#define YBTN_DX (-62 + Tv_UiSide() + BTN_ROOM) /* Y AUTO BATTLE: DS (118, 4) -> tv (88, 8) */
#define XBTN_DX (-63 + Tv_UiSide() + BTN_ROOM) /* X HELP: DS (207, 4) -> tv (176, 8) */
#define SKIP_DX (-36 + Tv_UiSide())  /* SKIP: DS (216, 4) -> tv (212, 8) */
#define STRIP_DX (-33 - Tv_UiSide()) /* panel row and enemy strip: DS x 5 -> tv 4 */
#define ENEMY_DY 21                  /* enemy name and HP bar: DS y 170-188 -> tv 215-233 */
#define HELP_DY 22                   /* skill help box: DS y 151-189 -> tv 197-235 */
#define PROMPT_DX (-32 - Tv_UiSide()) /* tutorial page and question: DS + (0, 24) */
#define PROMPT_DY 0
#define YESNO_DX (32 + Tv_UiSide())  /* Yes/No: DS (137, 146) -> tv (201, 160) */
#define YESNO_DY (-10)
#define GAUGE_DX (28 + Tv_UiSide())  /* combo "Lv" and count: DS (195, 5) -> tv (255, 6) */
#define GAUGE_DY (-23)
#define LABEL_DX (-34 + Tv_UiSide()) /* combo grade: on the count's line, left of "Lv" */
#define LABEL_DY (-46)

/* A party panel's y offset. DS y 148 (raised), 158 (shown) and 193 (hidden) become tv 194,
 * 204 and 240. */
static s32 bh_panel_dy(s32 y)
{
    s32 ty = y <= 158 ? y + 46 : 204 + (y - 158) * 36 / 35;
    return ty - y - 24;
}

/* ==== the HUD's text windows ==== */

/* The 14 text windows at hud + 0x60, each {resource, canvas}: 0-5 command names, 6 enemy name, 7
 * chosen command, 8 skill help, 9 tutorial page, 10-11 Yes / No, 12 question, 13 the exchange's
 * "Change" / "Cancel" or a banner ("Run"). A banner (DS y 7) stays with its bars. */
#define WIN_CMD_LAST 5
#define WIN_ENEMY 6
#define WIN_CHOSEN 7
#define WIN_HELP 8
#define WIN_YES 10
#define WIN_NO 11
#define WIN_EXCHANGE 13
#define WIN_COUNT 14
#define BANNER_Y 7

BOOL TvBattle_CanvasShift(u32 canvas, s32 *dx, s32 *dy)
{
    u32 hud = GR32(BH_HUD);
    int i;
    if (hud == 0) return FALSE;
    for (i = 0; i < WIN_COUNT; i++) {
        u32 w = GR32(hud + 0x60 + 4 * (u32)i);
        if (w == 0 || GR32(w + 4) != canvas) continue;
        if (i == WIN_EXCHANGE && GR32(canvas + 0x48) == (u32)BANNER_Y << 12) {
            *dx = 0; /* a banner stays on its bars */
            *dy = 0;
        } else if (i <= WIN_CMD_LAST || i == WIN_CHOSEN || i == WIN_EXCHANGE) {
            *dx = MENU_DX;
            *dy = MENU_DY;
        } else if (i == WIN_ENEMY) {
            *dx = STRIP_DX;
            *dy = ENEMY_DY;
        } else if (i == WIN_HELP) {
            *dx = STRIP_DX;
            *dy = HELP_DY;
        } else if (i == WIN_YES || i == WIN_NO) {
            *dx = YESNO_DX;
            *dy = YESNO_DY;
        } else {
            *dx = PROMPT_DX;
            *dy = PROMPT_DY;
        }
        return TRUE;
    }
    return FALSE;
}

/* Hooked in the text canvas draw (0x020A9068) between its matrix push and the canvas's own
 * translation; r0 is the canvas. Adds the offset of the window, balloon, plate or row it
 * belongs to. */
static u32 bh_canvas_quad(Cpu *c)
{
    u32 canvas = c->r[0];
    s32 dx = 0, dy = 0;
    BOOL shift = TvChron_CanvasShift(canvas, &dx, &dy) ? TRUE
               : TvBattle_On() ? TvBattle_CanvasShift(canvas, &dx, &dy)
               : TvWorld_On()  ? TvWorld_CanvasShift(canvas, &dx, &dy)
               : TvMenu_On()   ? TvMenu_CanvasShift(canvas, &dx, &dy)
                               : TvField_CanvasShift(canvas, &dx, &dy);
    if (shift) {
        GW32(0x04000470u, (u32)(dx << 12));
        GW32(0x04000470u, (u32)(dy << 12));
        GW32(0x04000470u, 0);
    }
    return 0;
}

/* ==== moves around the game's draw calls ==== The push patch is at the call, the pop patch
 * at the instruction after it. That instruction can also be reached by a branch around the
 * call, so the pop checks that something was pushed. */

#define BH_AROUND(name, DX, DY) \
    static BOOL bh_on_##name; \
    static u32 bh_push_##name(Cpu *c) \
    { \
        (void)c; \
        Tv_Push((DX), (DY)); \
        bh_on_##name = TRUE; \
        return 0; \
    } \
    static u32 bh_pop_##name(Cpu *c) \
    { \
        (void)c; \
        if (bh_on_##name) { \
            bh_on_##name = FALSE; \
            Tv_Pop(); \
        } \
        return 0; \
    }

BH_AROUND(menu, MENU_DX, MENU_DY)
BH_AROUND(ybtn, YBTN_DX, MENU_DY)
BH_AROUND(xbtn, XBTN_DX, MENU_DY)
BH_AROUND(helpbox, STRIP_DX, HELP_DY)
BH_AROUND(enemy, STRIP_DX, ENEMY_DY)
BH_AROUND(prompt, PROMPT_DX, PROMPT_DY)
BH_AROUND(yesno, YESNO_DX, YESNO_DY)

/* A party panel: r9 is the panel, its y at +0x0C. */
static BOOL bh_on_panel;
static u32 bh_push_panel(Cpu *c)
{
    Tv_Push(STRIP_DX, bh_panel_dy(GRS16(c->r[9] + 0x0C)));
    bh_on_panel = TRUE;
    return 0;
}
static u32 bh_pop_panel(Cpu *c)
{
    (void)c;
    if (bh_on_panel) {
        bh_on_panel = FALSE;
        Tv_Pop();
    }
    return 0;
}

/* ---- dimmers: stretched over the tv screen, with the turn order darkened to match ---- */
#define DIM_ALPHA 0x14     /* polygon alpha of the dimmer at 0x020E1BC4 */
#define DIM_ALPHA_ALT 0x18 /* alpha of its second kind */

static BOOL bh_on_dim;
static s32 bh_dim_alpha; /* 0: leave the turn order as it is */

static u32 bh_push_dim(s32 alpha)
{
    Tv_PushFullScreen();
    bh_on_dim = TRUE;
    bh_dim_alpha = alpha;
    return 0;
}

static u32 bh_pop_dim(Cpu *c)
{
    (void)c;
    if (bh_on_dim) {
        bh_on_dim = FALSE;
        Tv_Pop();
        if (bh_dim_alpha) TvBattle_DimSub(bh_dim_alpha);
    }
    return 0;
}

/* The HUD's first dimmer. During the exchange (hud + 0x58 & 0x80000) both dimmers are up
 * and neither darkens the turn order, whose slots are what the player is choosing from. */
static u32 bh_push_dim_hud(Cpu *c)
{
    (void)c;
    return bh_push_dim(GR32(GR32(BH_HUD) + 0x58) & 0x80000 ? 0 : DIM_ALPHA);
}
static u32 bh_push_dim_hud2(Cpu *c)
{
    (void)c;
    return bh_push_dim(0);
}
/* The dimmer of the tutorial page and the question. */
static u32 bh_push_dim_prompt(Cpu *c)
{
    (void)c;
    return bh_push_dim(DIM_ALPHA);
}

/* ---- the Yes/No buttons: their rectangles are cut out of the turn order ---- */
static BOOL bh_on_button;
static u32 bh_button_drawn(Cpu *c)
{
    (void)c;
    bh_on_button = TRUE;
    return 0;
}
/* After a button's draw: its sprite is at sp, with x, y at +0x0A, +0x0C and the size at
 * +0x10, +0x12. */
static u32 bh_button_cut(Cpu *c)
{
    u32 sp = c->r[13];
    if (bh_on_button) {
        bh_on_button = FALSE;
        TvBattle_CutSub(GRS16(sp + 0x0A) + TV_MARGIN_X + YESNO_DX, GRS16(sp + 0x0C) + TV_MARGIN_Y + YESNO_DY,
                        GRS16(sp + 0x10), GRS16(sp + 0x12));
    }
    return 0;
}

/* ---- the battle's draw task at 0x020D28E4 ---- */

/* The cover that the battle fades in from, stretched over the tv screen. */
static BOOL bh_on_cover;
static u32 bh_push_cover(Cpu *c)
{
    (void)c;
    Tv_PushFullScreen();
    bh_on_cover = TRUE;
    return 0;
}

/* The turn order is hidden during the battle's own speech, and until the player has a command to
 * choose (hud + 0x58 & 0x1000), or it would show up for a moment before a fade. Reset when the
 * HUD changes. */
static BOOL bh_talked;
static u32 bh_talk_hud;

static u32 bh_pop_cover(Cpu *c)
{
    u32 hud = GR32(BH_HUD), talk;
    (void)c;
    if (bh_on_cover) {
        bh_on_cover = FALSE;
        Tv_Pop();
    }
    talk = GR32(GR32(BH_TALK_OWNER) + 0x4C);
    if (bh_talk_hud != hud || (hud != 0 && (GR32(hud + 0x58) & 0x1000))) {
        bh_talked = FALSE;
        bh_talk_hud = hud;
    }
    if (talk != 0 && (GR32(talk + 0x108) & 1) && GR16(talk + 0x10C) != 0) bh_talked = TRUE;
    if (bh_talked) TvBattle_HideSub();
    return 0;
}

/* The SKIP button goes beside the tabs, and the runtime is told it is up for its
 * fast-forward. */
static BOOL bh_on_skip;
static u32 bh_push_skip(Cpu *c)
{
    (void)c;
    Tv_Push(SKIP_DX, MENU_DY);
    bh_on_skip = TRUE;
    return 0;
}
static u32 bh_pop_skip(Cpu *c)
{
    (void)c;
    if (bh_on_skip) {
        bh_on_skip = FALSE;
        Tv_Pop();
        Tv_Port(TV_PORT_SKIP, 1);
    }
    return 0;
}

/* ---- the combo gauge (0x020C0660) ---- By type: 0-2 "Lv", 3-5 the count, 6-7 the grade, 8
 * the banner across the screen, which is not moved. */
static u32 bh_gauge(Cpu *c)
{
    u32 type = c->r[0];
    if (type > 7 || !TvBattle_On()) return 0;
    if (type <= 5) Tv_Push(GAUGE_DX, GAUGE_DY);
    else Tv_Push(LABEL_DX, LABEL_DY);
    tv_call_orig(c, 0x020C0660u, c->r[0], c->r[1], c->r[2], c->r[3], tv_arg(c, 4), tv_arg(c, 5));
    Tv_Pop();
    return tv_return(c, 0);
}

/* ==== the turn order: engine B's sprites, placed as their OAM entries are made ====
 *
 * On the DS it fills the top screen: slots (number and portrait, x 20-76, 19 px apart) with
 * plates to their right. On the tv screen:
 * - the slots are at the right edge, x 256-312 from y 28. The Active row's slot reaches x 232.
 * - the plates are not shown
 * - TARGET tags are left of their slot and mirrored, so they point at it
 * - so is the exchange pointer
 *
 * Sprites the game parks off the DS screen stay hidden, and so do those far above it, whose
 * 8-bit y would wrap around. */

/* A sprite of the object manager: oam +0x00, x +0x08, y +0x0C, width +0x14, height +0x18,
 * visible +0x20. Battle UI cells also have an id +0x48 and the group's next cell +0x50. A group:
 * id +0x00 (u16), x +0x0C, y +0x0E (s16), next +0x1C, cells +0x20. */
#define SPR_OAM(o) GR32((o) + 0x00)
#define SPR_X(o) ((s32)GR32((o) + 0x08))
#define SPR_Y(o) ((s32)GR32((o) + 0x0C))
#define SPR_W(o) ((s32)GR32((o) + 0x14))
#define SPR_H(o) ((s32)GR32((o) + 0x18))
#define SPR_VISIBLE(o) GR32((o) + 0x20)
#define CELL_ID(o) GR32((o) + 0x48)
#define CELL_NEXT(o) GR32((o) + 0x50)
#define GRP_ID(g) GR16((g) + 0x00)
#define GRP_X(g) GRS16((g) + 0x0C)
#define GRP_Y(g) GRS16((g) + 0x0E)
#define GRP_NEXT(g) GR32((g) + 0x1C)
#define GRP_CELLS(g) GR32((g) + 0x20)
#define OAM_ATTR01(a) GR32((a) + 0)
#define OAM_ATTR2(a) GR16((a) + 4)

/* The first group of the battle UI's list. */
static u32 bh_groups(void)
{
    u32 ui = GR32(BH_TURN_UI);
    return ui ? GR32(ui + 0x90) : 0;
}

/* Engine B draws DS pixel (0, 0) at tv (32, 24). */
#define OBJ_TV_X 32
#define OBJ_TV_Y 24
/* OAM y is 8 bits and the tv screen shows OAM y -24..215. A sprite above OAM y -40 would
 * also appear at the bottom, so those are hidden. */
#define OBJ_WRAP 40

#define ROW_DY 25        /* DS row y 3 -> tv y 28, below the combo gauge */
#define SLOT_DX 236      /* row slot cells: DS x 20-76 -> tv 256-312 */
#define OTHER_DX 26      /* other sprites right of the slots */
#define ACTIVE_DX 216    /* Active slot: DS x 16-96 -> tv 232-312 */
#define SLOT_LEFT 256    /* tv x of the column's left edge */
#define ACTIVE_LEFT 232
#define TAG_GAP 2        /* gap between a TARGET tag and its slot */
#define TAG_OVER_X 258   /* the game's own tag, as a fallback: over the portrait */
#define ROW_SLOT_END 0x3A /* row cells at or past this x offset are plates */

#define GROUP_ACTIVE 0x1E
#define GROUP_EXCHANGE 0x24
#define GROUP_ROW_FIRST 500
#define CELL_TAG 0x7E
/* The Active group's slot cells: frame, body and portrait. Its other cells are its plate. */
#define CELL_ACTIVE_FRAME 0x60
#define CELL_ACTIVE_FRAME2 0x61
#define CELL_ACTIVE_BODY 0x62
#define CELL_ACTIVE_BODY2 0x66
#define CELL_ACTIVE_FACE 0x7B

#define OAM_HFLIP 0x10000000u /* attr1 bit 12, in the combined attr0/attr1 word */

typedef struct BhObjPos {
    BOOL shown;
    s32 x, y;
    BOOL flip;
    BOOL tag; /* drawn with the mirrored TARGET tag's tiles */
    s32 tile; /* tiles to draw instead of its own (the exchange pointer), or -1 */
} BhObjPos;

/* ---- the mirrored TARGET tag ---- The game's tag (cell 0x7E) is 32x16 at 4 bpp: the arrow in
 * columns 0-4, a border in column 5, "TARGET" in columns 6-30. The mirrored one goes into tiles
 * 0x1C-0x1F / 0x3C-0x3F of engine B's OBJ sheet, which the battle does not use. Only written if
 * those tiles are empty, already hold it, or no battle UI cell uses them. */
#define OBJ_VRAM_SUB 0x06600000u
#define REG_DISPCNT_SUB 0x04001000u
#define SHEET_W 32 /* tiles per row of the 2D OBJ sheet */
#define TAG_W 32
#define TAG_H 16
#define TAG_TILE 0x1C
#define TAG_ARROW 5
#define TAG_WORDS (TAG_W / 8 * TAG_H / 8 * 8)

static u32 bh_tag_last[TAG_WORDS]; /* what was last written, valid if bh_tag_written */
static BOOL bh_tag_written;
/* The game's tiles that the tag was last built from (bh_tag_src_tile, -1 for none), and
 * this frame's result for a tile, since every row can ask for the tag. */
static u32 bh_tag_src[TAG_WORDS];
static s32 bh_tag_src_tile = -1;
static s32 bh_tag_memo_tile = -1;
static BOOL bh_tag_memo_ok;

static u32 bh_sheet_word(int tile, int tx, int ty, int w)
{
    return GR32(OBJ_VRAM_SUB + 4u * (u32)((tile + ty * SHEET_W + tx) * 8 + w));
}

static void bh_sheet_put(int tile, int tx, int ty, int w, u32 v)
{
    GW32(OBJ_VRAM_SUB + 4u * (u32)((tile + ty * SHEET_W + tx) * 8 + w), v);
}

static int bh_sheet_pixel(int tile, int x, int y)
{
    return (int)(bh_sheet_word(tile, x >> 3, y >> 3, y & 7) >> ((x & 7) * 4)) & 0xF;
}

/* TRUE if a cell of the battle UI uses any of the w by h tiles at `tile`. Nonempty tiles
 * that no cell uses are left over from another screen and can be overwritten. */
static BOOL bh_tiles_shown(int tile, int w, int h)
{
    u32 group, cell;
    int x0 = tile % SHEET_W, y0 = tile / SHEET_W;
    for (group = bh_groups(); group != 0; group = GRP_NEXT(group)) {
        for (cell = GRP_CELLS(group); cell != 0; cell = CELL_NEXT(cell)) {
            int t, cx, cy;
            if (SPR_OAM(cell) == 0) continue;
            t = OAM_ATTR2(SPR_OAM(cell)) & 0x3FF;
            cx = t % SHEET_W;
            cy = t / SHEET_W;
            if (cx < x0 + w && cx + (SPR_W(cell) + 7) / 8 > x0 && cy < y0 + h && cy + (SPR_H(cell) + 7) / 8 > y0)
                return TRUE;
        }
    }
    return FALSE;
}

/* Whether the text's first column has a letter's pixel at row y or next to it. Only there does the
 * outline go around it on the left. */
static BOOL bh_tag_edge(int tile, int y)
{
    int border = bh_sheet_pixel(tile, TAG_ARROW, y), i;
    for (i = y - 1; i <= y + 1; i++) {
        int p = i < 0 || i >= TAG_H ? 0 : bh_sheet_pixel(tile, TAG_ARROW + 1, i);
        if (p != 0 && p != border) return TRUE;
    }
    return FALSE;
}

/* Builds the mirrored tag from the game's tag at `tile`. Returns FALSE if there is no room
 * for it. */
static BOOL bh_build_tag_now(int tile)
{
    u32 buf[TAG_WORDS];
    u32 srcw[TAG_WORDS]; /* the game's tag, in buf's order */
    int x, y, i, src;
    BOOL empty = TRUE, same, last = bh_tag_written;

    if (GR32(REG_DISPCNT_SUB) & 0x10) return FALSE; /* 1D OBJ mapping: not the battle's sheet */
    same = bh_tag_src_tile == tile;
    for (i = 0; i < TAG_WORDS; i++) {
        srcw[i] = bh_sheet_word(tile, (i >> 3) % (TAG_W / 8), (i >> 3) / (TAG_W / 8), i & 7);
        same &= srcw[i] == bh_tag_src[i];
    }
    if (same) {
        /* the source is unchanged: check that the result is still in VRAM */
        for (i = 0; i < TAG_WORDS && same; i++)
            same = bh_sheet_word(TAG_TILE, (i >> 3) % (TAG_W / 8), (i >> 3) / (TAG_W / 8), i & 7) == bh_tag_last[i];
        if (same) return TRUE;
    }
    same = TRUE;
    for (i = 0; i < TAG_WORDS; i++) buf[i] = 0;
    for (y = 0; y < TAG_H; y++) {
        for (x = bh_tag_edge(tile, y) ? 0 : 1; x < TAG_W; x++) {
            if (x == 0 || x == TAG_W - TAG_ARROW - 1) src = TAG_ARROW; /* border */
            else if (x < TAG_W - TAG_ARROW - 1) src = x + TAG_ARROW;  /* text */
            else src = TAG_W - 1 - x;                                  /* arrow, reversed */
            buf[((y >> 3) * (TAG_W / 8) + (x >> 3)) * 8 + (y & 7)] |=
                ((srcw[((y >> 3) * (TAG_W / 8) + (src >> 3)) * 8 + (y & 7)] >> ((src & 7) * 4)) & 0xF) << ((x & 7) * 4);
        }
    }
    bh_tag_src_tile = -1;
    for (i = 0; i < TAG_WORDS; i++) {
        u32 have = bh_sheet_word(TAG_TILE, (i >> 3) % (TAG_W / 8), (i >> 3) / (TAG_W / 8), i & 7);
        empty &= have == 0;
        same &= have == buf[i];
        last &= have == bh_tag_last[i];
    }
    if (!same) {
        if (!empty && !last && bh_tiles_shown(TAG_TILE, TAG_W / 8, TAG_H / 8)) return FALSE; /* the game's */
        for (i = 0; i < TAG_WORDS; i++)
            bh_sheet_put(TAG_TILE, (i >> 3) % (TAG_W / 8), (i >> 3) / (TAG_W / 8), i & 7, buf[i]);
    }
    for (i = 0; i < TAG_WORDS; i++) {
        bh_tag_last[i] = buf[i];
        bh_tag_src[i] = srcw[i];
    }
    bh_tag_written = TRUE;
    bh_tag_src_tile = tile;
    return TRUE;
}

static BOOL bh_build_tag(int tile)
{
    if (bh_tag_memo_tile != tile) {
        bh_tag_memo_ok = bh_build_tag_now(tile);
        bh_tag_memo_tile = tile;
    }
    return bh_tag_memo_ok;
}

/* ---- the exchange pointer, reversed ---- The game's pointer (group 0x24) is 64x16: the arrow
 * in columns 0-16, "CHANGE" in columns 19-63. The reversed one has the text first. It goes into
 * tiles 0x14-0x1B / 0x34-0x3B under the same rule. */
#define PTR_W 64
#define PTR_H 16
#define PTR_TILE 0x14
#define PTR_ARROW 17
#define PTR_TEXT 19
#define PTR_WORDS (PTR_W / 8 * PTR_H / 8 * 8)

static u32 bh_ptr_last[PTR_WORDS];
static BOOL bh_ptr_written;
static u32 bh_ptr_src[PTR_WORDS];
static BOOL bh_ptr_src_ok;
static BOOL bh_ptr_memo, bh_ptr_memo_ok;
static s32 bh_ptr_memo_left;

/* The pointer's left edge on the DS screen. Returns FALSE if its cells are not the 64x16
 * above. */
static BOOL bh_pointer_left(u32 group, s32 *left)
{
    u32 cell;
    s32 lo = 0x7FFF, hi = -0x7FFF;
    for (cell = GRP_CELLS(group); cell != 0; cell = CELL_NEXT(cell)) {
        if (SPR_OAM(cell) == 0 || SPR_H(cell) != PTR_H || (SPR_W(cell) & 7) != 0 ||
            (OAM_ATTR01(SPR_OAM(cell)) & 0x30002300u) != 0)
            return FALSE; /* another size, flipped, affine or 8 bits per pixel */
        if (SPR_X(cell) < lo) lo = SPR_X(cell);
        if (SPR_X(cell) + SPR_W(cell) > hi) hi = SPR_X(cell) + SPR_W(cell);
    }
    *left = lo;
    return hi - lo == PTR_W;
}

static int bh_pointer_pixel(u32 group, s32 left, int x, int y)
{
    u32 cell;
    for (cell = GRP_CELLS(group); cell != 0; cell = CELL_NEXT(cell)) {
        s32 rel = SPR_X(cell) - left;
        if (x >= rel && x < rel + SPR_W(cell)) return bh_sheet_pixel(OAM_ATTR2(SPR_OAM(cell)) & 0x3FF, x - rel, y);
    }
    return 0;
}

/* Reads the game's pointer into srcw as 64x16 in buf's word order. Returns FALSE if a cell
 * does not start on a tile boundary; bh_pointer_pixel is used then. */
static BOOL bh_pointer_words(u32 group, s32 left, u32 *srcw)
{
    u32 cell;
    int i, tx, ty, r;
    for (i = 0; i < PTR_WORDS; i++) srcw[i] = 0;
    for (cell = GRP_CELLS(group); cell != 0; cell = CELL_NEXT(cell)) {
        s32 rel = SPR_X(cell) - left;
        int tile = OAM_ATTR2(SPR_OAM(cell)) & 0x3FF;
        if (rel & 7) return FALSE;
        for (ty = 0; ty < PTR_H / 8; ty++)
            for (tx = 0; tx < SPR_W(cell) / 8; tx++)
                for (r = 0; r < 8; r++) srcw[(ty * (PTR_W / 8) + rel / 8 + tx) * 8 + r] = bh_sheet_word(tile, tx, ty, r);
    }
    return TRUE;
}

static BOOL bh_build_pointer_now(u32 group, s32 *left)
{
    u32 buf[PTR_WORDS];
    u32 srcw[PTR_WORDS];
    int x, y, i;
    BOOL empty = TRUE, same = TRUE, last = bh_ptr_written, words;

    if ((GR32(REG_DISPCNT_SUB) & 0x10) || !bh_pointer_left(group, left)) return FALSE;
    words = bh_pointer_words(group, *left, srcw);
    if (words && bh_ptr_src_ok) {
        for (i = 0; i < PTR_WORDS && same; i++)
            same = srcw[i] == bh_ptr_src[i] &&
                   bh_sheet_word(PTR_TILE, (i >> 3) % (PTR_W / 8), (i >> 3) / (PTR_W / 8), i & 7) == bh_ptr_last[i];
        if (same) return TRUE; /* source unchanged and the result still in VRAM */
        same = TRUE;
    }
    bh_ptr_src_ok = FALSE;
    for (i = 0; i < PTR_WORDS; i++) buf[i] = 0;
    for (y = 0; y < PTR_H; y++) {
        for (x = 0; x < PTR_W; x++) {
            int src;
            if (x < PTR_W - PTR_TEXT) src = x + PTR_TEXT; /* text */
            else if (x < PTR_W - PTR_ARROW) continue;      /* the gap */
            else src = PTR_W - 1 - x;                      /* arrow, reversed */
            buf[((y >> 3) * (PTR_W / 8) + (x >> 3)) * 8 + (y & 7)] |=
                (words ? (srcw[((y >> 3) * (PTR_W / 8) + (src >> 3)) * 8 + (y & 7)] >> ((src & 7) * 4)) & 0xF
                       : (u32)bh_pointer_pixel(group, *left, src, y))
                << ((x & 7) * 4);
        }
    }
    for (i = 0; i < PTR_WORDS; i++) {
        u32 have = bh_sheet_word(PTR_TILE, (i >> 3) % (PTR_W / 8), (i >> 3) / (PTR_W / 8), i & 7);
        empty &= have == 0;
        same &= have == buf[i];
        last &= have == bh_ptr_last[i];
    }
    if (!same) {
        if (!empty && !last && bh_tiles_shown(PTR_TILE, PTR_W / 8, PTR_H / 8)) return FALSE; /* the game's */
        for (i = 0; i < PTR_WORDS; i++)
            bh_sheet_put(PTR_TILE, (i >> 3) % (PTR_W / 8), (i >> 3) / (PTR_W / 8), i & 7, buf[i]);
    }
    for (i = 0; i < PTR_WORDS; i++) {
        bh_ptr_last[i] = buf[i];
        bh_ptr_src[i] = srcw[i];
    }
    bh_ptr_written = TRUE;
    bh_ptr_src_ok = words;
    return TRUE;
}

static BOOL bh_build_pointer(u32 group, s32 *left)
{
    if (!bh_ptr_memo) {
        bh_ptr_memo_ok = bh_build_pointer_now(group, &bh_ptr_memo_left);
        bh_ptr_memo = TRUE;
    }
    *left = bh_ptr_memo_left;
    return bh_ptr_memo_ok;
}

/* ---- where a cell goes ---- */

static BOOL bh_on_ds_screen(u32 obj)
{
    return SPR_X(obj) + SPR_W(obj) > 0 && SPR_X(obj) < 256 && SPR_Y(obj) + SPR_H(obj) > 0 && SPR_Y(obj) < 192;
}

static u32 bh_group_of(u32 find)
{
    u32 group, cell;
    for (group = bh_groups(); group != 0; group = GRP_NEXT(group))
        for (cell = GRP_CELLS(group); cell != 0; cell = CELL_NEXT(cell))
            if (cell == find) return group;
    return 0;
}

static BOOL bh_is_active_slot(u32 cell)
{
    u32 id = CELL_ID(cell);
    return id == CELL_ACTIVE_FRAME || id == CELL_ACTIVE_FRAME2 || id == CELL_ACTIVE_BODY || id == CELL_ACTIVE_BODY2 ||
           id == CELL_ACTIVE_FACE;
}

/* TRUE while the Active slot is shown, that is while a unit chooses its command. The row
 * beside it has its number inside the slot and moves with it. */
static BOOL bh_active_slot_shown(u32 active)
{
    u32 cell;
    if (active == 0) return FALSE;
    for (cell = GRP_CELLS(active); cell != 0; cell = CELL_NEXT(cell))
        if ((CELL_ID(cell) == CELL_ACTIVE_FRAME || CELL_ID(cell) == CELL_ACTIVE_FRAME2) && SPR_VISIBLE(cell)) return TRUE;
    return FALSE;
}

static BOOL bh_beside_active(u32 group, u32 active)
{
    s32 dy = GRP_Y(group) - GRP_Y(active);
    return dy > -8 && dy < 8;
}

static void bh_place_cell(u32 obj, u32 active, BhObjPos *pos)
{
    u32 group = bh_group_of(obj);
    s32 x = SPR_X(obj), y = SPR_Y(obj), rel;

    pos->y = y + ROW_DY;
    pos->flip = FALSE;
    pos->tag = FALSE;
    pos->tile = -1;
    pos->shown = bh_on_ds_screen(obj) && y + ROW_DY - OBJ_TV_Y >= -OBJ_WRAP;
    if (group == 0) {
        /* not a turn order cell: placed by its DS position */
        pos->x = x < 77 ? x + SLOT_DX : x + OTHER_DX;
        return;
    }
    rel = x - GRP_X(group);
    if (GRP_ID(group) == GROUP_ACTIVE) {
        if (bh_is_active_slot(obj)) pos->x = x + ACTIVE_DX;
        else pos->shown = FALSE; /* the Active label */
    } else if (GRP_ID(group) == GROUP_EXCHANGE) {
        /* It points left at the slot's right end (DS x 76). Placed mirrored, left of the
         * column, with the rebuilt art, or flipped as a whole if that can't be built. */
        s32 left;
        pos->x = 256 - (x - 76) - SPR_W(obj);
        if (bh_build_pointer(group, &left)) pos->tile = PTR_TILE + (PTR_W - (x - left) - SPR_W(obj)) / 8;
        else pos->flip = TRUE;
    } else if (GRP_ID(group) >= GROUP_ROW_FIRST && CELL_ID(obj) == CELL_TAG) {
        pos->tag = bh_build_tag(OAM_ATTR2(SPR_OAM(obj)) & 0x3FF);
        if (pos->tag)
            pos->x = (active != 0 && bh_beside_active(group, active) ? ACTIVE_LEFT : SLOT_LEFT) - TAG_W - TAG_GAP;
        else pos->x = GRP_X(group) + TAG_OVER_X;
    } else if (rel < ROW_SLOT_END) {
        pos->x = x + (active != 0 && bh_beside_active(group, active) ? ACTIVE_DX : SLOT_DX);
    } else {
        pos->shown = FALSE; /* a plate: the command the unit will use */
    }
}

/* ---- the object manager's task (0x020F5150) ---- In battle each sprite's OAM entry is
 * made with its tv place. In the field none is made: the sprites are the top screen's
 * status, which the tv screen does not show. Elsewhere they keep their DS places. */
static BOOL bh_obj_battle, bh_obj_field;
static u32 bh_obj_active;
static BOOL bh_obj_swapped;
static u32 bh_obj_saved01;
static u32 bh_obj_saved2;

/* The task's entry: looks up this frame's state once. */
static u32 bh_obj_task(Cpu *c)
{
    bh_obj_battle = TvBattle_On() && GR32(BH_TURN_UI) != 0;
    bh_obj_field = !TvBattle_On() && TvField_On();
    bh_obj_active = bh_obj_battle ? tv_call(c, 0x02093658u, GROUP_ACTIVE) : 0; /* finds a group by id */
    if (!bh_active_slot_shown(bh_obj_active)) bh_obj_active = 0;
    bh_tag_memo_tile = -1; /* the tag and the pointer are checked once a frame */
    bh_ptr_memo = FALSE;
    return 0;
}

/* At the call that makes an entry (0x0211809C): r1 is the sprite's attributes, r7 the
 * sprite. The attributes are changed for the call and restored after it. */
static u32 bh_obj_entry(Cpu *c)
{
    u32 obj = c->r[7], oam = c->r[1], a01;
    u16 a2;
    BhObjPos pos;
    if (bh_obj_field) return 0x020F5260u; /* no entry */
    if (!bh_obj_battle) return 0;
    bh_place_cell(obj, bh_obj_active, &pos);
    if (!pos.shown) return 0x020F5260u;
    a01 = GR32(oam);
    a2 = (u16)GR16(oam + 4);
    bh_obj_saved01 = a01;
    bh_obj_saved2 = a2;
    bh_obj_swapped = TRUE;
    /* With the expanded HUD, TV_PORT_SUB_DX moves all of engine B to the wide view's right
     * edge, so the positions here do not depend on it. */
    a01 = (a01 & ~(0x000000FFu | 0x01FF0000u)) | ((u32)(pos.y - OBJ_TV_Y) & 0xFF) |
          (((u32)(pos.x - OBJ_TV_X) & 0x1FF) << 16);
    if (pos.flip && !(a01 & 0x100)) a01 ^= OAM_HFLIP;
    if (pos.tag) a2 = (u16)((a2 & ~0x3FF) | TAG_TILE);
    if (pos.tile >= 0) a2 = (u16)((a2 & ~0x3FF) | (u32)pos.tile);
    GW32(oam, a01);
    GW16(oam + 4, a2);
    return 0;
}

static u32 bh_obj_entry_done(Cpu *c)
{
    if (bh_obj_swapped) {
        bh_obj_swapped = FALSE;
        GW32(c->r[9], bh_obj_saved01);
        GW16(c->r[9] + 4, bh_obj_saved2);
    }
    return 0;
}

/* ==== the turn order under the battle's dimmers and Yes/No buttons ==== */

#define REG_WIN0H_SUB 0x04001040u
#define REG_WIN1H_SUB 0x04001042u
#define REG_WIN0V_SUB 0x04001044u
#define REG_WIN1V_SUB 0x04001046u
#define REG_WININOUT_SUB 0x04001048u
#define REG_BLDCNT_SUB 0x04001050u
#define REG_BLDY_SUB 0x04001054u
#define DISPCNT_WINDOWS 0xE000u /* WIN0, WIN1, OBJ window */
#define BLD_DARKEN_OBJ 0x00D0   /* brightness decrease, OBJ as the first target */
#define DIM_ONE 0x1000

typedef struct BhCut {
    s16 x, y, w, h;
} BhCut;

static s32 bh_keep = DIM_ONE; /* the part of a color this frame's dimmers keep, DIM_ONE for all of it */
static BhCut bh_cut[2];       /* this frame's rectangles to cut out of the column */
static int bh_cuts;
static BOOL bh_sub_fx; /* engine B's windows and blending are currently overridden */
static u32 bh_saved_dispcnt, bh_saved_win;
static u16 bh_saved_bld;

/* A dimmer of alpha a keeps (31 - a) / 31 of a color, and stacked dimmers multiply. */
void TvBattle_DimSub(s32 alpha) { bh_keep = bh_keep * (31 - alpha) / 31; }

void TvBattle_CutSub(s32 x, s32 y, s32 w, s32 h)
{
    if (bh_cuts < 2) {
        bh_cut[bh_cuts].x = (s16)x;
        bh_cut[bh_cuts].y = (s16)y;
        bh_cut[bh_cuts].w = (s16)w;
        bh_cut[bh_cuts].h = (s16)h;
        bh_cuts++;
    }
}

static s32 bh_clamp(s32 v, s32 lo, s32 hi) { return v < lo ? lo : v > hi ? hi : v; }

/* Sets engine B's window n to the tv rectangle r. Pixels right of the DS screen use the window
 * state of x 255, so a rectangle that reaches the right edge ends at x2 = 0, which means
 * x1..255. FALSE if nothing of it is left. */
static BOOL bh_set_cut_window(int n, const BhCut *r)
{
    s32 x1 = bh_clamp(r->x - Tv_UiSide() - TV_MARGIN_X, 1, 256);
    s32 x2 = r->x - Tv_UiSide() + r->w - TV_MARGIN_X;
    s32 y1 = bh_clamp(r->y - TV_MARGIN_Y, 0, 192);
    s32 y2 = bh_clamp(r->y + r->h - TV_MARGIN_Y, 0, 192);
    u16 h, v;
    if (x1 >= 256 || y1 >= y2 || r->x + r->w <= r->x) return FALSE;
    x2 = x2 >= 256 ? 0 : bh_clamp(x2, x1, 255);
    h = (u16)(x1 << 8 | x2);
    v = (u16)(y1 << 8 | y2);
    GW16(n == 0 ? REG_WIN0H_SUB : REG_WIN1H_SUB, h);
    GW16(n == 0 ? REG_WIN0V_SUB : REG_WIN1V_SUB, v);
    return TRUE;
}

/* The 3D dimmers only darken engine A, so engine B's sprites get the same brightness decrease
 * (EVY y keeps (16 - y) / 16). A window hides the sprites under a Yes/No button. The register
 * values are restored when neither is needed. */
static void bh_apply_sub_fx(void)
{
    BOOL want = TvBattle_On() && (bh_keep < DIM_ONE || bh_cuts > 0);
    u32 windows = 0;
    int i;
    if (want) {
        if (!bh_sub_fx) {
            bh_saved_dispcnt = GR32(REG_DISPCNT_SUB) & DISPCNT_WINDOWS;
            bh_saved_win = GR32(REG_WININOUT_SUB);
            bh_saved_bld = (u16)GR16(REG_BLDCNT_SUB);
            bh_sub_fx = TRUE;
        }
        GW16(REG_BLDCNT_SUB, bh_keep < DIM_ONE ? BLD_DARKEN_OBJ : 0);
        GW16(REG_BLDY_SUB, (u16)((16 * (DIM_ONE - bh_keep) + DIM_ONE / 2) / DIM_ONE));
        for (i = 0; i < bh_cuts; i++)
            if (bh_set_cut_window(i, &bh_cut[i])) windows |= 0x2000u << i;
        GW32(REG_WININOUT_SUB, 0x003F0000u); /* inside: nothing; outside: everything, effects too */
        GW32(REG_DISPCNT_SUB, (GR32(REG_DISPCNT_SUB) & ~DISPCNT_WINDOWS) | windows);
    } else if (bh_sub_fx) {
        GW16(REG_BLDCNT_SUB, bh_saved_bld);
        GW16(REG_BLDY_SUB, 0);
        GW32(REG_WININOUT_SUB, bh_saved_win);
        GW32(REG_DISPCNT_SUB, (GR32(REG_DISPCNT_SUB) & ~DISPCNT_WINDOWS) | bh_saved_dispcnt);
        bh_sub_fx = FALSE;
    }
    bh_keep = DIM_ONE;
    bh_cuts = 0;
}

/* ==== the sub screen's OAM transfer (0x02107840, r4 = its OAM manager) ==== In battle, entries
 * at y 192-215 are turned off: they are off the DS screen but not off the tv. The function
 * applies the entries twice, so the first is skipped. In the field engine B shows nothing, so
 * the OAM is cleared once and left alone. */
#define OAM_SUB 0x07000400u

static BOOL bh_field_off; /* the OAM already holds the field's entries, all off */
static BOOL bh_flush_kept;

/* Turns off every entry of the manager's table in main RAM (attributes at +0x100). */
static void bh_oam_table_off(u32 mgr)
{
    u32 type = GR32(mgr);
    int i = (int)GR16(mgr + 4), end = (int)GR16(mgr + 6);
    u32 attr = BH_OAM_TABLES + type * 0x540 + 0x100;
    for (; i <= end; i++) {
        u32 a = attr + 8u * (u32)i;
        GW32(a, (GR32(a) & ~0x300u) | 0x200);
    }
}

/* Replaces the first apply. */
static u32 bh_flush(Cpu *c)
{
    u32 mgr = c->r[4];
    bh_flush_kept = FALSE;
    if (!TvBattle_On() && TvField_On()) {
        if (bh_field_off) {
            tv_call(c, 0x02118430u, mgr); /* resets the manager's buffer without writing the OAM */
            bh_flush_kept = TRUE;
            return 0x02107858u;
        }
        bh_field_off = TRUE;
        bh_oam_table_off(mgr);
    } else {
        bh_field_off = FALSE;
    }
    return 0x02107850u;
}

/* At the function's return. */
static u32 bh_flush_done(Cpu *c)
{
    int i;
    (void)c;
    bh_apply_sub_fx();
    if (bh_flush_kept) return 0;
    Tv_Port(TV_PORT_SUB_DX, TvBattle_On() ? (u32)Tv_UiSide() : 0);
    if (!TvBattle_On()) return 0;
    {
        /* When engine A fades to black or flashes white further than engine B does, the
         * turn order follows it. Master brightness was written just before this, and the
         * game writes both registers every frame. */
        u16 ma = (u16)GR16(0x0400006Cu), mb = (u16)GR16(0x0400106Cu);
        if ((ma & 0xC000) != 0 && ((mb & 0xC000) != (ma & 0xC000) || (mb & 0x1F) < (ma & 0x1F)))
            GW16(0x0400106Cu, ma);
    }
    for (i = 0; i < 128; i++) {
        u32 a = OAM_SUB + 8u * (u32)i;
        u16 a0 = (u16)GR16(a);
        if ((a0 & 0x300) != 0x200 && (a0 & 0xFF) >= 192 && (a0 & 0xFF) < 192 + OBJ_TV_Y)
            GW16(a, (u16)((a0 & ~0x300) | 0x200));
    }
    return 0;
}

/* ==== tables ==== */

const TvHook tv_hooks_battle_hud[] = {
    {0x020C0660, bh_gauge, 0},
    {0x020F5150, bh_obj_task, 0},
    TV_HOOKS_END,
};

const TvHook tv_patches_battle_hud[] = {
    /* the tutorial page and the Yes/No question (0x02097FB4) */
    {0x02098028, bh_push_dim_prompt, 0},
    {0x0209802C, bh_pop_dim, 0},
    {0x02098040, bh_push_yesno, 0},
    {0x020980C4, bh_button_drawn, 0},
    {0x020980C8, bh_button_cut, 0},
    {0x020980DC, bh_pop_yesno, 0},
    {0x020980F0, bh_push_prompt, 0},
    {0x0209818C, bh_pop_prompt, 0},
    {0x020981A8, bh_push_dim_prompt, 0},
    {0x020981AC, bh_pop_dim, 0},
    {0x020981D4, bh_push_prompt, 0},
    {0x020981D8, bh_pop_prompt, 0},
    /* text canvases (0x020A9068) */
    {0x020A90C8, bh_canvas_quad, 0},
    /* the battle's draw task (0x020D28E4) */
    {0x020D28F4, bh_push_cover, 0},
    {0x020D28F8, bh_pop_cover, 0},
    {0x020D2978, bh_push_enemy, 0},
    {0x020D297C, bh_pop_enemy, 0},
    {0x020D2A18, bh_push_skip, 0},
    {0x020D2A1C, bh_pop_skip, 0},
    /* the HUD (0x020DFA0C) */
    {0x020DFA80, bh_push_panel, 0},
    {0x020DFA84, bh_pop_panel, 0},
    {0x020DFA9C, bh_push_menu, 0},
    {0x020DFAA0, bh_pop_menu, 0},
    {0x020DFAEC, bh_push_ybtn, 0},
    {0x020DFAF0, bh_pop_ybtn, 0},
    {0x020DFB48, bh_push_menu, 0},
    {0x020DFB4C, bh_pop_menu, 0},
    {0x020DFB64, bh_push_xbtn, 0},
    {0x020DFB68, bh_pop_xbtn, 0},
    {0x020DFB74, bh_push_menu, 0},
    {0x020DFB78, bh_pop_menu, 0},
    {0x020DFBB4, bh_push_menu, 0},
    {0x020DFBB8, bh_pop_menu, 0},
    {0x020DFBD0, bh_push_xbtn, 0},
    {0x020DFBD4, bh_pop_xbtn, 0},
    {0x020DFC1C, bh_push_menu, 0},
    {0x020DFC20, bh_pop_menu, 0},
    {0x020DFC38, bh_push_xbtn, 0},
    {0x020DFC3C, bh_pop_xbtn, 0},
    {0x020DFC40, bh_push_menu, 0},
    {0x020DFC44, bh_pop_menu, 0},
    {0x020DFCF8, bh_push_dim_hud, 0},
    {0x020DFCFC, bh_pop_dim, 0},
    {0x020DFD10, bh_push_dim_hud2, 0},
    {0x020DFD14, bh_pop_dim, 0},
    {0x020DFD58, bh_push_helpbox, 0},
    {0x020DFD5C, bh_pop_helpbox, 0},
    {0x020DFDDC, bh_push_menu, 0},
    {0x020DFDE0, bh_pop_menu, 0},
    {0x020DFDEC, bh_push_menu, 0},
    {0x020DFDF0, bh_pop_menu, 0},
    {0x020DFE2C, bh_push_menu, 0},
    {0x020DFE30, bh_pop_menu, 0},
    {0x020DFE48, bh_push_xbtn, 0},
    {0x020DFE4C, bh_pop_xbtn, 0},
    {0x020DFE5C, bh_push_menu, 0},
    {0x020DFE64, bh_pop_menu, 0},
    {0x020DFE90, bh_push_menu, 0},
    {0x020DFE94, bh_pop_menu, 0},
    {0x020DFEAC, bh_push_xbtn, 0},
    {0x020DFEB0, bh_pop_xbtn, 0},
    {0x020DFEEC, bh_push_prompt, 0},
    {0x020DFEF0, bh_pop_prompt, 0},
    {0x020DFF34, bh_push_menu, 0},
    {0x020DFF38, bh_pop_menu, 0},
    {0x020DFF48, bh_push_menu, 0},
    {0x020DFF4C, bh_pop_menu, 0},
    /* the object manager's task (0x020F5150) */
    {0x020F525C, bh_obj_entry, 0},
    {0x020F5260, bh_obj_entry_done, 0},
    /* the sub screen's OAM sent (0x02107840) */
    {0x0210784C, bh_flush, 0},
    {0x02107858, bh_flush_done, 0},
    TV_HOOKS_END,
};

void tv_reset_battle_hud(void)
{
    bh_on_menu = bh_on_ybtn = bh_on_xbtn = bh_on_helpbox = bh_on_enemy = bh_on_prompt = bh_on_yesno = FALSE;
    bh_on_panel = bh_on_dim = bh_on_button = bh_on_cover = bh_on_skip = FALSE;
    bh_dim_alpha = 0;
    bh_talked = FALSE;
    bh_talk_hud = 0;
    memset(bh_tag_last, 0, sizeof bh_tag_last);
    memset(bh_tag_src, 0, sizeof bh_tag_src);
    bh_tag_written = FALSE;
    bh_tag_src_tile = -1;
    bh_tag_memo_tile = -1;
    bh_tag_memo_ok = FALSE;
    memset(bh_ptr_last, 0, sizeof bh_ptr_last);
    memset(bh_ptr_src, 0, sizeof bh_ptr_src);
    bh_ptr_written = bh_ptr_src_ok = bh_ptr_memo = bh_ptr_memo_ok = FALSE;
    bh_ptr_memo_left = 0;
    bh_obj_battle = bh_obj_field = bh_obj_swapped = FALSE;
    bh_obj_active = 0;
    bh_keep = DIM_ONE;
    bh_cuts = 0;
    bh_sub_fx = FALSE;
    bh_saved_dispcnt = bh_saved_win = 0;
    bh_saved_bld = 0;
    bh_field_off = bh_flush_kept = FALSE;
}
