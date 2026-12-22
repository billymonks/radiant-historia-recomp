/*
 * The world map, the logos, the intro and title, the chapter cards, the backup check and the event
 * skip's loading screen.
 *
 * The world map is 3D quads under list C's 2D camera, so the tv screen just shows more of it. This
 * file widens its culling, moves the HUD to the edges, adds an R MAP button, and shows the DS top
 * screen (the overview) while R is held.
 *
 * The others are dual 3D: list C's frame first, list C-alt's over it.
 */
#include "tv_parts.h"
#include "tv_screens.h"

/* ---- the game's memory ---- */

#define SYS_WORK 0x0216280Cu                 /* the main loop's work area */
#define SYS_SWAPPED (SYS_WORK + 0x54)        /* nonzero on list C-alt's frames */
#define SYS_DUAL_3D (SYS_WORK + 0x58)        /* nonzero while both screens draw 3D */
#define SYS_LIST_C_HEAD (SYS_WORK + 0x98)    /* task list C's first task */
#define TASK_NEXT 0x10
#define PAD_HELD 0x021626B0u                 /* buttons held */
#define PAD_R 0x100
#define REG_POWCNT1 0x04000304u

#define WORLD_WORK 0x021600E4u /* the world map's work */
#define WORLD_TASK_C 0x1C      /* its draw task in list C */
#define WORLD_SCALE 0x6C
#define WORLD_NAME_OBJ 0x18C   /* the place name; +4 its text canvas */
#define WORLD_CELLS 0x1B4      /* the clouds' cells, 12 x 11, 0x20 bytes each */
#define BATTLE_HUD 0x02160A74u
#define TEX_SETS 0x0216012Cu   /* the sets in use; +0: the current set, entries at its +0x30 */

#define LOGO_WORK 0x02160140u  /* +0x3C: its models */
#define TITLE_WORK 0x0216013Cu /* +0x8C: its models, +0x90: its text layer */
#define CARD_WORK 0x021601F4u  /* +0x3C: the sheets' gauge, +0x40: the brackets */
#define CHECK_WORK 0x021769FCu
#define SCENE_MODELS 0x02160AF0u /* the scene's models: two lists at +0x64 and +0x70 */

/* Game functions. */
#define FN_TEX_BIND 0x020A3BBCu     /* binds a texture of the current set */
#define FN_TEX_BIND_SUB 0x020A3C54u /* binds a texture of the sub set */
#define FN_SPRITE 0x021098ACu       /* draws a textured quad (a sprite, below) */
#define FN_TEX_LOAD 0x0203BE60u     /* loads a texture set entry from files */
#define FN_CELL_POS 0x020BE30Cu     /* a cloud cell's position on the map */
#define FN_MAP_POS 0x020A9E38u      /* map position to screen position */

/* The game's sprite, 0x14 bytes: texel x, y, w, h, screen x, y, z, drawn w, h. */
#define SP_TX 0x02
#define SP_TY 0x04
#define SP_TW 0x06
#define SP_TH 0x08
#define SP_X 0x0A
#define SP_Y 0x0C
#define SP_Z 0x0E
#define SP_W 0x10
#define SP_H 0x12

/* A world map piece, 0x3C bytes. */
#define OBJ_X 0x00
#define OBJ_Y 0x04
#define OBJ_Z 0x08
#define OBJ_OFF_X 0x0C
#define OBJ_OFF_Y 0x10
#define OBJ_OFF_Z 0x14
#define OBJ_TEX 0x20
#define OBJ_COL 0x24
#define OBJ_ROW 0x26
#define OBJ_FLAGS 0x30

/* Geometry engine ports. */
#define REG_COLOR 0x04000480u
#define REG_VTX_10 0x04000490u
#define REG_POLYGON_ATTR 0x040004A4u
#define REG_TEXIMAGE_PARAM 0x040004A8u
#define REG_BEGIN_VTXS 0x04000500u
#define REG_END_VTXS 0x04000504u
#define REG_MTX_PUSH 0x04000444u
#define REG_MTX_POP 0x04000448u
#define REG_MTX_SCALE 0x0400046Cu
#define REG_MTX_TRANS 0x04000470u

/* Reserves room on the game's stack for arguments passed to game functions by pointer. */
static u32 places_stack(Cpu *c, u32 size)
{
    c->r[13] -= (size + 7) & ~7u;
    return c->r[13];
}

static void places_sprite(Cpu *c, u32 sp, s32 tx, s32 ty, s32 tw, s32 th, s32 x, s32 y, s32 w, s32 h)
{
    GW16(sp + SP_TX, tx);
    GW16(sp + SP_TY, ty);
    GW16(sp + SP_TW, tw);
    GW16(sp + SP_TH, th);
    GW16(sp + SP_X, x);
    GW16(sp + SP_Y, y);
    GW16(sp + SP_W, w);
    GW16(sp + SP_H, h);
    tv_call(c, FN_SPRITE, sp);
}

static void places_bind(Cpu *c, u32 flags, u32 tex)
{
    tv_call(c, (flags & 1) ? FN_TEX_BIND_SUB : FN_TEX_BIND, tex);
}

/* =============================== the world map =============================== */

#define OCEAN_COLS 8
#define OCEAN_ROWS 7

/* HUD textures of the world map's set. */
#define TEX_CAMP 12 /* and 13, pressed */
#define TEX_SAVE 18 /* and 19 */
#define TEX_HISTORIA 20
#define TEX_BOOK 21
#define TEX_PLATE 22 /* the place-name plate */
#define TEX_LOGO 23

/* Offsets of the HUD parts: tv position = DS position + (32, 24) + offset. With the
 * expanded HUD (Tv_UiSide) the buttons and the plate sit at the wide view's left edge and
 * Historia's parts at its right edge. */
#define WORLD_BTN_DX (-25 - Tv_UiSide()) /* X CAMP: DS (1, 176) to tv (8, 219); START SAVE beside it */
#define WORLD_BTN_DY 19
#define WORLD_PLATE_DX (-32 - Tv_UiSide()) /* DS (0, 3) to tv (0, 8) */
#define WORLD_PLATE_DY (-19)
#define WORLD_CORNER_DX (24 + Tv_UiSide()) /* bottom right, where the field has its Y icon */
#define WORLD_CORNER_DY 16
#define BTN_EDGE 8 /* CAMP's tv x at rest */

/* The quad that darkens the map behind the overview. Its depth is above the map, its
 * markers and the player, and below the HUD (220) and the place name (700). */
#define DIM_ALPHA 19
#define DIM_Z 210
#define DIM_POLY_ID 63

static u32 places_world(void) { return GR32(WORLD_WORK); }

BOOL TvWorld_On(void)
{
    u32 w = places_world(), task;
    if (w == 0 || GR32(BATTLE_HUD) != 0 || GR32(SYS_DUAL_3D) || (GR32(REG_POWCNT1) & 0x8000)) return FALSE;
    for (task = GR32(SYS_LIST_C_HEAD); task != 0; task = GR32(task + TASK_NEXT))
        if (task == w + WORLD_TASK_C) return TRUE;
    return FALSE;
}

BOOL TvWorld_Overview(void) { return TvWorld_On() && (GR16(PAD_HELD) & PAD_R); }

u32 TvWorld_Screen(void)
{
    if (TvWorld_Overview()) return TV_SCREEN_OVER_DS | TV_SCREEN_LAYERS_B(TV_LAYER_BG(0) | TV_LAYER_OBJ);
    return TV_SCREEN_LAYERS_B(0);
}

/* The place name's text moves with its plate. */
BOOL TvWorld_CanvasShift(u32 canvas, s32 *dx, s32 *dy)
{
    u32 w = places_world(), name;
    if (w == 0) return FALSE;
    name = GR32(w + WORLD_NAME_OBJ);
    if (name == 0 || canvas != GR32(name + 4) || !TvWorld_On()) return FALSE;
    *dx = WORLD_PLATE_DX;
    *dy = WORLD_PLATE_DY;
    return TRUE;
}

/*
 * Draws one ocean tile in place of the game's code from 0x020A7194. r4 is the tile, r1 its size, r7
 * the prepared sprite.
 *
 * The 8x7 tiles cover map x -68..615 and y -56..541, but the tv's view reaches x -96 and y -76. So
 * the tiles at the edges are drawn once more, one step outside. The game's culling bounds (x >
 * -100, x + size < 356, y > -100, y + size < 292) are widened by the margins.
 */
static u32 places_ocean(Cpu *c)
{
    u32 obj = c->r[4], sp = c->r[7];
    s32 size = (s32)c->r[1], mx = TV_VIEW_MARGIN_X, my = TV_MARGIN_Y;
    s32 col = GRS16(obj + OBJ_COL), row = GRS16(obj + OBJ_ROW);
    s32 step = (s32)GR32(places_world() + WORLD_SCALE) * 0x555 >> 16; /* the grid's step: 32 * scale / 1536 */
    s32 i, j;
    for (i = col == 0 ? -1 : 0; i <= (col == OCEAN_COLS - 1 ? 1 : 0); i++)
        for (j = row == 0 ? -1 : 0; j <= (row == OCEAN_ROWS - 1 ? 1 : 0); j++) {
            s32 x = (s32)GR32(obj + OBJ_X) + i * step, y = (s32)GR32(obj + OBJ_Y) + j * step;
            if (x > -100 - mx && x + size < 0x164 + mx && y > -100 - my && y + size < 0x124 + my) {
                GW16(sp + SP_X, x);
                GW16(sp + SP_Y, y);
                tv_call(c, FN_SPRITE, sp);
            }
        }
    return 0x020A7294;
}

/* The clouds (0x020BE0EC). The game's scan (0x020BE1B0) lists at most 100 cells on the DS
 * screen, too few for the tv. It still runs, but the drawing loop gets this list instead. Same
 * bounds plus the margins, same order. */
#define CLOUD_COLS 12
#define CLOUD_ROWS 11
static u32 g_places_clouds, g_places_cloudCount;

static u32 places_clouds(Cpu *c)
{
    u32 sp = c->r[13], list, pos, w = places_world(), r;
    s32 mx = TV_VIEW_MARGIN_X, my = TV_MARGIN_Y, i, j, n = 0;
    list = places_stack(c, 4 * CLOUD_COLS * CLOUD_ROWS + 8);
    pos = list + 4 * CLOUD_COLS * CLOUD_ROWS;
    for (i = 0; i < CLOUD_COLS; i++)
        for (j = 0; j < CLOUD_ROWS; j++) {
            s32 px, py;
            GW16(pos, i);
            GW16(pos + 2, j);
            tv_call(c, FN_CELL_POS, pos, pos + 2);
            tv_call(c, FN_MAP_POS, pos, pos + 2);
            px = GRS16(pos);
            py = GRS16(pos + 2);
            if (px < -50 - mx || px > 306 + mx || py > 192 + my || py < -64 - my) continue;
            GW32(list + 4 * (u32)n++, w + WORLD_CELLS + (u32)(i * CLOUD_ROWS + j) * 0x20);
        }
    g_places_clouds = list;
    g_places_cloudCount = (u32)n;
    r = tv_call_orig0(c, 0x020BE0EC);
    g_places_clouds = 0;
    c->r[13] = sp;
    return tv_return(c, r);
}

/* Hooked after the scan, with the cell count in r0. */
static u32 places_clouds_count(Cpu *c)
{
    if (g_places_clouds) c->r[0] = g_places_cloudCount;
    return 0;
}

/* Hooked where the drawing loop takes its list, in r7. */
static u32 places_clouds_list(Cpu *c)
{
    if (g_places_clouds) c->r[7] = g_places_clouds;
    return 0;
}

/*
 * The R MAP button, beside START SAVE. The game has none, so it is put together from its own art: X
 * CAMP's key and plate (texture 12), the letters M, A and P from CAMP, and the field's R badge.
 * While R is held it uses the pressed palettes and sits 1 px lower, like CAMP.
 *
 * It is added to the map's 26 textures as 26 and 27, in a hook on the set's loader (0x020A3730). In
 * a save state made without them R MAP is missing until the map is entered again.
 */
#define TEX_SET_MAP 0x021430E0u /* the world map's table */
#define TEX_SET_MAP_COUNT 26
#define TEX_R_BADGE 26 /* and 27, pressed */
#define TEX_ENTRY 0x1C
#define STR_R_BADGE 0x0214A534u /* file name of the R badge's texture, from the field's set */
#define STR_R_BADGE_PRESSED 0x0214A624u /* the name that gives its pressed palette */

static u32 g_places_mapEntries; /* entries of the world map's set if it was loaded with the R badge, else 0 */
static int g_places_mapLoad;

static u32 places_texset(Cpu *c)
{
    u32 desc = c->r[0], count = c->r[1], e, i;
    if (count != TEX_SET_MAP_COUNT || GR32(desc) != GR32(TEX_SET_MAP)) return 0;
    g_places_mapLoad = 1;
    e = tv_call_orig(c, 0x020A3730, desc, count);
    g_places_mapLoad = 0;
    /* size and format: 64x64, 16 colours */
    tv_call(c, FN_TEX_LOAD, e + TEX_R_BADGE * TEX_ENTRY, STR_R_BADGE, STR_R_BADGE);
    tv_call(c, FN_TEX_LOAD, e + (TEX_R_BADGE + 1) * TEX_ENTRY, STR_R_BADGE, STR_R_BADGE_PRESSED);
    for (i = 0; i < 2; i++) {
        u32 x = e + (TEX_R_BADGE + i) * TEX_ENTRY;
        GW32(x + 0x10, 3);
        GW32(x + 0x14, 3);
        GW32(x + 0x18, 3);
    }
    g_places_mapEntries = e;
    return tv_return(c, e);
}

/* Makes the set's allocation two entries larger. */
static u32 places_texset_alloc(Cpu *c)
{
    if (g_places_mapLoad) c->r[0] += 2;
    return 0;
}

/* R MAP's quads from left to right: {texel x, width} in CAMP's texture. */
static const u8 g_places_mapQuads[][2] = {
    {0, 15},  /* X's key and the plate's start */
    {27, 6},  /* M */
    {21, 6},  /* A */
    {33, 7},  /* P */
    {40, 5},  /* the plate's end and shadow */
};
#define MAP_BTN_H 15
#define MAP_BTN_GAP 68 /* from SAVE's DS x: SAVE's 64 texels, its shadow, and the gap between CAMP and SAVE */
/* The middle of the R badge, texels x 24..31, goes over the X at 3..10 x 2..11 of the key. The R
 * is a row shorter and sits lower, so it is drawn in three strips {texel y, height, key y} that
 * start a row higher and repeat the last row of its legs. */
#define R_TEX_X 24
#define R_W 8
#define R_X 3
static const u8 g_places_rRows[][3] = {
    {23, 7, 2},  /* the top shading and the R down to its legs */
    {29, 1, 9},  /* the legs' last row, repeated */
    {30, 2, 10}, /* the bottom outline and the gold under it */
};

#ifdef RT_ROM_PATCHED
/* R MAPA, for the Spanish art, from pieces of MENU, outlines included. {texel x, y, w, h, button x, y} */
#define TEX_SET_MAP_SAVE_W (TEX_SET_MAP + TEX_SAVE * 0x18 + 8) /* 8 << this is SAVE's width */
#define MAPA_GAP 18 /* GUARDAR is this much wider than SAVE */
static const u8 g_places_mapaQuads[][6] = {
    {0, 0, 22, 14, 0, 0}, {19, 0, 16, 4, 22, 0}, {16, 3, 1, 5, 22, 4}, {23, 6, 3, 5, 23, 4}, {16, 9, 4, 5, 22, 9},
    {16, 3, 1, 5, 26, 4}, {21, 6, 5, 3, 27, 4}, {20, 3, 3, 3, 32, 4}, {21, 6, 8, 2, 27, 7}, {23, 6, 3, 5, 35, 4},
    {26, 9, 4, 5, 26, 9}, {12, 9, 8, 5, 30, 9}, {17, 0, 2, 5, 38, 0}, {20, 5, 2, 9, 38, 5}, {40, 0, 5, 14, 40, 0},
};

#endif
/* Draws R MAP after START SAVE (obj), with SAVE's offset (dx, dy) and the HUD's sprite at
 * sp. SAVE slides out by twice its width. That would leave R MAP on the tv screen, so it
 * slides a quarter further. */
static void places_map_button(Cpu *c, u32 obj, u32 sp, s32 dx, s32 dy)
{
    u32 sets = GR32(TEX_SETS), i;
    s32 pressed, u0, u, v0, z, ox = (s32)GR32(obj + OBJ_X);
#ifdef RT_ROM_PATCHED
    BOOL mapa = GR32(TEX_SET_MAP_SAVE_W) == 4;
#endif
    if (g_places_mapEntries == 0 || sets == 0 || GR32(GR32(sets) + 0x30) != g_places_mapEntries) return;
    pressed = TvWorld_Overview() ? 1 : 0;
    u0 = ox + (s32)GR32(obj + OBJ_OFF_X) + MAP_BTN_GAP;
    v0 = pressed + (s32)GR32(obj + OBJ_Y) + (s32)GR32(obj + OBJ_OFF_Y);
    z = (s32)GR32(obj + OBJ_Z) + (s32)GR32(obj + OBJ_OFF_Z);
    GW16(sp + SP_Z, z);
#ifdef RT_ROM_PATCHED
    if (mapa) {
        u0 += MAPA_GAP;
        dx += ox >> 2; /* it starts further right, so it slides further */
    }
#endif
    Tv_Push(dx + (ox >> 2), dy);
    places_bind(c, GR16(obj + OBJ_FLAGS), TEX_CAMP + (u32)pressed);
#ifdef RT_ROM_PATCHED
    for (i = 0; mapa && i < sizeof g_places_mapaQuads / sizeof g_places_mapaQuads[0]; i++) {
        const u8 *q = g_places_mapaQuads[i];
        places_sprite(c, sp, q[0], q[1], q[2], q[3], u0 + q[4], v0 + q[5], q[2], q[3]);
    }
    if (!mapa) {
#endif
    u = u0;
    for (i = 0; i < sizeof g_places_mapQuads / sizeof g_places_mapQuads[0]; i++) {
        s32 w = g_places_mapQuads[i][1];
        places_sprite(c, sp, g_places_mapQuads[i][0], 0, w, MAP_BTN_H, u, v0, w, MAP_BTN_H);
        u += w;
    }
#ifdef RT_ROM_PATCHED
    }
#endif
    tv_call(c, FN_TEX_BIND, TEX_R_BADGE + (u32)pressed);
    GW16(sp + SP_Z, z + 1);
    for (i = 0; i < sizeof g_places_rRows / sizeof g_places_rRows[0]; i++) {
        s32 h = g_places_rRows[i][1];
        places_sprite(c, sp, R_TEX_X, g_places_rRows[i][0], R_W, h, u0 + R_X, v0 + g_places_rRows[i][2], R_W, h);
    }
    Tv_Pop();
}

/* The offset of a HUD part, by its texture. The game slides CAMP out by its width of 46 and
 * SAVE by twice its width of 64. The slide is stretched in proportion so that CAMP ends
 * past the tv screen's edge. */
#define CAMP_W 46
static void places_part_move(u32 obj, s32 *dx, s32 *dy)
{
    *dx = 0;
    *dy = 0;
    switch (GR16(obj + OBJ_TEX)) {
    case TEX_CAMP:
    case TEX_CAMP + 1:
    case TEX_SAVE:
    case TEX_SAVE + 1:
        *dx = WORLD_BTN_DX + ((s32)GR32(obj + OBJ_X) * (((BTN_EDGE + Tv_UiSide()) << 12) / CAMP_W) >> 12);
        *dy = WORLD_BTN_DY;
        break;
    case TEX_HISTORIA:
    case TEX_BOOK:
    case TEX_LOGO:
        *dx = WORLD_CORNER_DX;
        *dy = WORLD_CORNER_DY;
        break;
    case TEX_PLATE:
        *dx = WORLD_PLATE_DX;
        *dy = WORLD_PLATE_DY;
        break;
    }
}

/* The HUD (0x020A72B8). Each part (r6) is drawn with its offset, and R MAP is drawn after
 * START SAVE. */
static s32 g_places_hudDx, g_places_hudDy;
static int g_places_hudPushed;

static u32 places_hud_draw(Cpu *c)
{
    places_part_move(c->r[6], &g_places_hudDx, &g_places_hudDy);
    Tv_Push(g_places_hudDx, g_places_hudDy);
    g_places_hudPushed = 1;
    return 0;
}

static u32 places_hud_drawn(Cpu *c)
{
    if (!g_places_hudPushed) return 0;
    g_places_hudPushed = 0;
    Tv_Pop();
    if (GR16(c->r[6] + OBJ_TEX) == TEX_SAVE) places_map_button(c, c->r[6], c->r[13], g_places_hudDx, g_places_hudDy);
    return 0;
}

/* A black quad over the whole tv screen with alpha DIM_ALPHA at depth DIM_Z. The game uses
 * manual translucency sorting, so it also darkens the clouds drawn before it. */
static void places_dimmer(void)
{
    GW32(REG_POLYGON_ATTR, (u32)DIM_POLY_ID << 24 | (u32)DIM_ALPHA << 16 | 0xC0);
    GW32(REG_COLOR, 0);
    GW32(REG_TEXIMAGE_PARAM, 0);
    GW32(REG_MTX_PUSH, 0);
    GW32(REG_MTX_TRANS, (u32)(-TV_VIEW_MARGIN_X << 12));
    GW32(REG_MTX_TRANS, (u32)(-TV_MARGIN_Y << 12));
    GW32(REG_MTX_TRANS, (u32)(DIM_Z << 12));
    GW32(REG_MTX_SCALE, (u32)(TV_VIEW_WIDTH << 12));
    GW32(REG_MTX_SCALE, (u32)(Tv_Height() << 12));
    GW32(REG_MTX_SCALE, 0x1000);
    GW32(REG_BEGIN_VTXS, 1); /* quads */
    GW32(REG_VTX_10, 0);
    GW32(REG_VTX_10, 0x10000); /* (0, 1) */
    GW32(REG_VTX_10, 0x10040); /* (1, 1) */
    GW32(REG_VTX_10, 0x40);    /* (1, 0) */
    GW32(REG_END_VTXS, 0);
    GW32(REG_MTX_POP, 1);
}

/* The point markers (0x020A6020) are the last thing the map's draw task draws, so the
 * dimmer goes after them while the overview is shown. */
static u32 places_markers(Cpu *c)
{
    u32 r = tv_call_orig0(c, 0x020A6020);
    if (TvWorld_Overview()) places_dimmer();
    return tv_return(c, r);
}

/* ============================ logos, intro, title ============================ */

/* In the intro the text lines are moved down and the book up. */
#define INTRO_TEXT_DY 34
#define INTRO_BOOK_DY (-50)

BOOL TvLogo_On(void) { return GR32(LOGO_WORK) != 0 && GR32(SYS_DUAL_3D); }
BOOL TvTitle_On(void) { return GR32(TITLE_WORK) != 0 && GR32(SYS_DUAL_3D); }

/* The backup check between the logos and the intro draws nothing unless the save chip
 * fails. Then it shows a notice, which stays in the middle. */
BOOL TvCheck_On(void) { return GR32(CHECK_WORK) != 0 && GR32(SYS_DUAL_3D); }

/* The mode of the title's text layer: 0 in the intro, 1 on the title, 2 and up once the
 * title's cameras are set. */
static u32 places_title_state(void) { return GR32(GR32(GR32(TITLE_WORK) + 0x90) + 4); }
static BOOL places_intro(void) { return places_title_state() == 0; }

/* Vertical move of the projection in tv pixels, down positive. It raises the intro's book. */
s32 TvTitle_ProjectionDy(void)
{
    if (!TvTitle_On()) return 0;
    return places_intro() ? INTRO_BOOK_DY : 0;
}

/* The title shows the DS view stretched over the tv screen, not a wider one: its clouds are
 * sheets exactly as wide as the DS view, and their edges would show in the margins. */
BOOL TvTitle_DsView(void) { return TvTitle_On() && !places_intro(); }

/* 0x020C3DF4 draws a list of models on one screen, as sprites or as solid quads. The solid
 * quads are the backgrounds and fade covers, all 256x192, and are stretched over the tv
 * screen; sprites keep their DS places. Of the logos only list C's screen is drawn. */
static BOOL places_models_tv(void) { return TvLogo_On() || TvTitle_On(); }

static u32 places_models(Cpu *c)
{
    u32 logo = GR32(LOGO_WORK);
    if (places_models_tv() && logo != 0 && c->r[0] == GR32(logo + 0x3C) && c->r[1] == 0) return tv_return(c, 0);
    return 0;
}

static int g_places_quadPushed;

static u32 places_models_quad(Cpu *c)
{
    (void)c;
    if (places_models_tv()) {
        Tv_PushFullScreen();
        g_places_quadPushed = 1;
    }
    return 0;
}

static u32 places_models_next(Cpu *c)
{
    (void)c;
    if (g_places_quadPushed) {
        g_places_quadPushed = 0;
        Tv_Pop();
    }
    return 0;
}

/* On the title, list C-alt covers the whole screen, so list C's models need not be drawn. The
 * flags NOGECMD, SKIP_SBC_DRAW and SKIP_SBC_MTXCALC make NNS_G3dDraw skip them. Models being
 * recorded or with flags of their own are left alone. */
#define G3D_FLAG_SKIP 0x0Eu
#define G3D_FLAG_TV 0x80000000u /* set by the tv layer, not an NNS flag */

static void places_scene_skip(BOOL skip)
{
    u32 mgr = GR32(SCENE_MODELS), i;
    if (mgr == 0) return;
    for (i = 0; i < 2; i++) {
        u32 list = mgr + 0x64 + i * 0xC; /* head, tail, count, link offset */
        u32 ofs = GR16(list + 0xA), e;
        for (e = GR32(list); e != 0; e = GR32(e + ofs + 4)) {
            u32 flag = GR32(e), f;
            if (flag == 0) continue;
            f = GR32(flag);
            if (skip) {
                if (!(f & 0x1F)) GW32(flag, f | G3D_FLAG_SKIP | G3D_FLAG_TV);
            } else if (f & G3D_FLAG_TV) {
                GW32(flag, f & ~(G3D_FLAG_SKIP | G3D_FLAG_TV));
            }
        }
    }
}

/* Consecutive list C-alt frames of the title, counted up to 2. On the first one list C's
 * frame still shows the intro's book, so its models are skipped only after two. */
static int g_places_titleAltFrames;

/* The intro and title's empty list A task (0x020A80D4) runs before list B draws the scene.
 * List C (0x020A8064) clears the flags again in the same frame. */
static u32 places_title_list_a(Cpu *c)
{
    (void)c;
    if (!TvTitle_On() || places_intro()) g_places_titleAltFrames = 0;
    else if (!GR32(SYS_SWAPPED) && g_places_titleAltFrames >= 2) places_scene_skip(TRUE);
    return 0;
}

/* The title's pan. On the DS the two screens are one tall view of the tower, with the top
 * screen's look-at point at work + 0x94 and the bottom's at + 0x160. The tv screen starts with
 * the bottom view, holds it during the fade in, then eases up to the top one. */
#define TITLE_PAN_HOLD 32     /* list C-alt frames (30 a second) before the pan */
#define TITLE_PAN_FRAMES 1280 /* how many of them the pan takes */
#define TITLE_CAM_TOP 0x94
#define TITLE_CAM_BOTTOM 0x160
#define TITLE_CAM_AT 0x20

static s32 g_places_titlePan; /* list C-alt frames since the title's cameras were set */

BOOL TvTitle_LookAt(s32 *at)
{
    u32 top, bottom;
    s32 n, t;
    int i;
    if (!TvTitle_On() || places_intro() || places_title_state() < 2) return FALSE;
    top = GR32(TITLE_WORK) + TITLE_CAM_TOP + TITLE_CAM_AT;
    bottom = GR32(TITLE_WORK) + TITLE_CAM_BOTTOM + TITLE_CAM_AT;
    n = g_places_titlePan - TITLE_PAN_HOLD;
    n = n < 0 ? 0 : n > TITLE_PAN_FRAMES ? TITLE_PAN_FRAMES : n;
    /* 20 fraction bits: with 12 the rounded steps are visibly uneven at this speed */
    t = (n << 20) / TITLE_PAN_FRAMES;
    t = (s32)(((((s64)t * t) >> 20) * ((3 << 20) - 2 * (s64)t)) >> 20); /* smoothstep */
    for (i = 0; i < 3; i++) {
        s32 b = (s32)GR32(bottom + 4 * (u32)i), d = (s32)GR32(top + 4 * (u32)i) - b;
        at[i] = b + (s32)(((s64)d * t) >> 20);
    }
    return TRUE;
}

/* The empty list A task of list C-alt's frames (0x020A80D8) counts the frames for both. */
static u32 places_title_list_a_alt(Cpu *c)
{
    if (!TvTitle_On() || places_intro()) g_places_titleAltFrames = 0;
    else if (GR32(SYS_SWAPPED) && g_places_titleAltFrames < 2) g_places_titleAltFrames++;
    if (!TvTitle_On() || places_intro() || places_title_state() < 2) g_places_titlePan = 0;
    else if (GR32(SYS_SWAPPED) && g_places_titlePan < TITLE_PAN_HOLD + TITLE_PAN_FRAMES) g_places_titlePan++;
    return 0;
}

/* List C of the intro and title (0x020A8064): clears the skip flags and moves the intro's
 * text lines down. */
static u32 places_title_list_c(Cpu *c)
{
    u32 r;
    places_scene_skip(FALSE);
    if (!TvTitle_On() || !places_intro()) return 0;
    Tv_Push(0, INTRO_TEXT_DY);
    r = tv_call_orig0(c, 0x020A8064);
    Tv_Pop();
    return tv_return(c, r);
}

/* ================================ chapter cards ================================ */

/* The chapter (DS y 46) goes to the top, the picture to the middle, and the name with its
 * brackets (DS y 70-134) to the bottom, above the page's burnt edge. */
#define CARD_CHAPTER_DY (-62) /* ink tv y 8-19 */
#define CARD_PICTURE_DY (-51) /* art tv y 31-126 */
#define CARD_NAME_DY 40       /* brackets tv y 134-198, the name 154-164 */
#define CARD_NAME_Y 70        /* DS y from which a text row belongs to the name */

BOOL TvCard_On(void) { return GR32(CARD_WORK) != 0 && GR32(SYS_DUAL_3D); }

BOOL TvCard_CanvasShift(u32 canvas, s32 *dx, s32 *dy)
{
    if (!TvCard_On()) return FALSE;
    *dx = 0;
    *dy = (s32)GR32(canvas + 0x48) < (CARD_NAME_Y << 12) ? CARD_CHAPTER_DY : CARD_NAME_DY; /* its y */
    return TRUE;
}

BOOL TvCard_PictureShift(s32 *dx, s32 *dy)
{
    if (!TvCard_On()) return FALSE;
    *dx = 0;
    *dy = CARD_PICTURE_DY;
    return TRUE;
}

/* The page that covers the tv screen, at the texture's own size of 128x192. The columns
 * follow the way the game widens a sheet, the whole texture and then its right half again,
 * out to 320. The rows are the texture with its top 48 rows mirrored above it, 240 in all. */
#define CARD_SPRITE 0x0214452Cu /* the sheet's sprite (texture 0) */
static const s16 g_places_cardCols[4][3] = {
    /* u, w, tv x */
    {0, 128, 0}, {64, 64, 128}, {64, 64, 192}, {64, 64, 256},
};
static const s16 g_places_cardRows[2][3] = {
    /* v, h (negative: rows v to v + |h|, flipped), tv y */
    {0, -48, 0}, {0, 192, 48},
};

/* The chapter card's sheet (0x020BAFE8, list C). One page over the whole tv screen replaces
 * the two sheets. It slides in and opens by the sheets' gauge: percent at +0, scroll at +2,
 * grey at +6, x at +0xC. */
static u32 places_card_sheet(Cpu *c)
{
    u32 g, sp, sp0 = c->r[13], k;
    s32 percent, scroll, gray, gx;
    int i, j;
    if (!TvCard_On()) return 0;
    g = GR32(GR32(CARD_WORK) + 0x3C);
    percent = GRS16(g);
    scroll = GRS16(g + 2);
    gray = GRS16(g + 6);
    gx = GRS16(g + 0xC);
    sp = places_stack(c, 0x14);
    for (k = 0; k < 0x14; k += 2) GW16(sp + k, GR16(CARD_SPRITE + k));
    GW32(REG_POLYGON_ATTR, 0x1F00C0);
    tv_call(c, FN_TEX_BIND, 0);
    GW32(REG_COLOR, (u16)(gray | gray << 5 | gray << 10));
    Tv_Push(-TV_MARGIN_X, -TV_MARGIN_Y); /* from here in tv pixels */
    for (j = 0; j < 2; j++) {
        /* the slide in from the right, scaled from 256 to 320 */
        s32 x = gx + (((0x100 - scroll) * 5) >> 2);
        s32 h = g_places_cardRows[j][1];
        for (i = 0; i < 4; i++) {
            s32 w = (percent * g_places_cardCols[i][1] * 1311) >> 17; /* 1311 / 2^17 is 1 / 100 */
            places_sprite(c, sp, g_places_cardCols[i][0], g_places_cardRows[j][0], g_places_cardCols[i][1], h,
                          (s16)x, g_places_cardRows[j][2], (s16)w, h < 0 ? -h : h);
            x += w;
        }
    }
    Tv_Pop();
    c->r[13] = sp0;
    return tv_return(c, 0);
}

/* The chapter card's list C-alt (0x020BB008). Its sheet is skipped, since list C's page
 * covers the screen, and the brackets move down with the name. */
static int g_places_cardPushed;

static u32 places_card_alt_sheet(Cpu *c)
{
    (void)c;
    return TvCard_On() ? 0x020BB020 : 0;
}

static u32 places_card_brackets(Cpu *c)
{
    (void)c;
    if (TvCard_On()) {
        Tv_Push(0, CARD_NAME_DY);
        g_places_cardPushed = 1;
    }
    return 0;
}

static u32 places_card_brackets_drawn(Cpu *c)
{
    (void)c;
    if (g_places_cardPushed) {
        g_places_cardPushed = 0;
        Tv_Pop();
    }
    return 0;
}

/* ====================== the event skip's loading screen ====================== */

/* The loading screen (0x020A5368). Its black cover is only as large as the DS screen, so it
 * is stretched over the tv screen to hide the field. */
static int g_places_skipPushed;

static u32 places_skip_cover(Cpu *c)
{
    (void)c;
    if (TvField_On()) {
        Tv_PushFullScreen();
        g_places_skipPushed = 1;
    }
    return 0;
}

static u32 places_skip_drawn(Cpu *c)
{
    (void)c;
    if (g_places_skipPushed) {
        g_places_skipPushed = 0;
        Tv_Pop();
    }
    return 0;
}

/* The Skip label (0x020A56CC) goes to the bottom right corner, from DS (180, 164) to tv
 * (256, 215). */
#define SKIP_DX 44
#define SKIP_DY 27

static u32 places_skip_label(Cpu *c)
{
    (void)c;
    if (TvField_On()) {
        Tv_Push(SKIP_DX, SKIP_DY);
        g_places_skipPushed = 1;
    }
    return 0;
}

/* ================================== tables ================================== */

const TvHook tv_hooks_places[] = {
    {0x020A3730, places_texset, 0},
    {0x020A6020, places_markers, 0},
    {0x020A8064, places_title_list_c, 0},
    {0x020A80D4, places_title_list_a, 0},
    {0x020A80D8, places_title_list_a_alt, 0},
    {0x020BAFE8, places_card_sheet, 0},
    {0x020BE0EC, places_clouds, 0},
    {0x020C3DF4, places_models, 0},
    TV_HOOKS_END,
};

const TvHook tv_patches_places[] = {
    {0x020A3740, places_texset_alloc, 0},
    {0x020A547C, places_skip_cover, 0},
    {0x020A5480, places_skip_drawn, 0},
    {0x020A5518, places_skip_cover, 0},
    {0x020A551C, places_skip_drawn, 0},
    {0x020A5534, places_skip_cover, 0},
    {0x020A5538, places_skip_drawn, 0},
    {0x020A554C, places_skip_cover, 0},
    {0x020A5550, places_skip_drawn, 0},
    {0x020A5828, places_skip_label, 0},
    {0x020A582C, places_skip_drawn, 0},
    {0x020A7270, places_ocean, 0},
    {0x020A73C0, places_hud_draw, 0},
    {0x020A73C4, places_hud_drawn, 0},
    {0x020BB01C, places_card_alt_sheet, 0},
    {0x020BB028, places_card_brackets, 0},
    {0x020BB02C, places_card_brackets_drawn, 0},
    {0x020BE0FC, places_clouds_count, 0},
    {0x020BE114, places_clouds_list, 0},
    {0x020C3F78, places_models_quad, 0},
    {0x020C3F7C, places_models_next, 0},
    TV_HOOKS_END,
};

void tv_reset_places(void)
{
    g_places_clouds = 0;
    g_places_cloudCount = 0;
    g_places_mapEntries = 0;
    g_places_mapLoad = 0;
    g_places_hudDx = g_places_hudDy = 0;
    g_places_hudPushed = 0;
    g_places_quadPushed = 0;
    g_places_titleAltFrames = 0;
    g_places_titlePan = 0;
    g_places_cardPushed = 0;
    g_places_skipPushed = 0;
}
