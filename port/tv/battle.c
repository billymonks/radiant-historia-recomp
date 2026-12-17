/*
 * The tv screen's cameras, and which screen is up.
 *
 * All 2D in task list C uses one orthographic projection, set every frame by 0x02117994. Here it
 * covers x -32..288 and y -24..216 (more on a wide screen), so DS position (x, y) lands at tv (x +
 * 32, y + 24).
 *
 * The world's projection is 1.25 times wider and taller. The game's own copy is put back
 * afterwards, so positions it computes itself (tags, damage numbers) still line up.
 */
#include "tv_parts.h"
#include "tv_screens.h"

#define BTL_HUD 0x02160A74u   /* the battle's HUD, nonzero only in battle */
#define BTL_SYS 0x0216280Cu   /* the main loop's work area */
#define BTL_SYS_SWAPPED 0x54  /* u32: nonzero on frames that draw the bottom screen's 3D (dual 3D) */
#define BTL_GLB 0x021701FCu   /* NNS_G3dGlb: packed MTX_MODE, projection, camera and lights */
#define BTL_GLB_WORDS 0x3E
#define BTL_GLB_FLAGS 0xFC    /* its dirty flags */
#define BTL_GLB_PROJ (BTL_GLB + 8) /* the 4x4 projection, after MTX_MODE's parameter */

#define BTL_ORTHO_W 0x0200293Cu /* G3_OrthoW */

static BOOL battle_noWorld; /* what TV_PORT_NO_WORLD was last set to */

/* ---- which screen is up ---- */

BOOL TvBattle_On(void) { return GR32(BTL_HUD) != 0; }

/* Pixels added at each side on a wide screen. The battle, the world map and the field,
 * including events that use both DS screens, are drawn wide. The menus, the title and
 * Historia's chart stay 4:3. */
s32 Tv_Side(void)
{
    s32 side = (s32)(Tv_PortRead(TV_PORT_SIDE) & 0xFFFF);
    if (side == 0 || TvBattle_On() || TvWorld_On()) return side;
    if (TvMenu_On() || (!TvFieldDual_On() && !TvField_On()) || TvChron_CoversWorld()) return 0;
    return side;
}

s32 Tv_UiSide(void) { return (Tv_Options() & TV_OPTION_UI_WIDE) ? Tv_Side() : 0; }

/* Leaves engine B (the turn order) out of this frame, where it would cover an event's
 * balloon or choice menu. The screen setting is latched at the swap, so this write, made
 * after the 2D camera's, is the one that counts. */
void TvBattle_HideSub(void)
{
    if (TvBattle_On())
        Tv_SetScreen(TV_SCREEN_ON | TV_SCREEN_LAYERS_A(TV_LAYER_ALL) | TV_SCREEN_SIDE(Tv_Side()));
}

/* The menu screens draw the two DS screens' 3D on alternate frames. The tv frame shows the
 * latest of each, the top screen's first. */
BOOL TvMenu_On(void)
{
    return TvCamp_On() || TvChron_On() || TvSave_On() || TvShop_On() || TvResult_On() || TvLogo_On() ||
           TvTitle_On() || TvCard_On() || TvCheck_On();
}

u32 TvMenu_Screen(void)
{
    return TV_SCREEN_DUAL | (GR32(BTL_SYS + BTL_SYS_SWAPPED) ? TV_SCREEN_LAYER1 : 0) |
           TV_SCREEN_LAYERS_A(TV_LAYER_BG(0));
}

BOOL TvMenu_CanvasShift(u32 canvas, s32 *dx, s32 *dy)
{
    return TvCamp_On()   ? TvCamp_CanvasShift(canvas, dx, dy)
         : TvSave_On()   ? TvSave_CanvasShift(canvas, dx, dy)
         : TvShop_On()   ? TvShop_CanvasShift(canvas, dx, dy)
         : TvResult_On() ? TvResult_CanvasShift(canvas, dx, dy)
         : TvCard_On()   ? TvCard_CanvasShift(canvas, dx, dy)
                         : FALSE;
}

/* ---- the 2D camera (0x02117994) ---- Hooked at its call of G3_OrthoW: r0-r3 are top,
 * bottom, left and right. */

static u32 battle_camera(Cpu *c)
{
    /* decided before the per-frame calls below, which can change the answers */
    BOOL battle = TvBattle_On();
    BOOL world = !battle && TvWorld_On();
    BOOL menu = !battle && !world && TvMenu_On();
    BOOL dual = !battle && !world && !menu && TvFieldDual_On();
    BOOL tv = battle || world || menu || dual || TvField_On();
    u32 screen;
    s32 side;

    TvFieldDual_EndWorld();
    TvField_Tick();
    if (!tv) return 0;
    /* Engine B holds the battle's turn order, and the overview on the world map while R is
     * held. In the field its area name is drawn in list C instead. */
    screen = battle ? TV_SCREEN_LAYERS_A(TV_LAYER_ALL) | TV_SCREEN_LAYERS_B(TV_LAYER_OBJ)
           : world  ? TV_SCREEN_LAYERS_A(TV_LAYER_ALL) | TvWorld_Screen()
           : menu || dual ? TvMenu_Screen() /* both screens' 3D; engine B is off */
                          : TV_SCREEN_LAYERS_A(TV_LAYER_ALL);
    side = Tv_Side();
    Tv_SetScreen(TV_SCREEN_ON | screen | TV_SCREEN_SIDE(side));
    Tv_SetViewport(0, 0, Tv_Width() + 2 * side - 1, Tv_Height() - 1);
    c->r[0] = (u32)(-TV_MARGIN_Y << 12);
    c->r[1] = (u32)((192 + TV_MARGIN_Y) << 12);
    c->r[2] = (u32)(-(TV_MARGIN_X + side) << 12);
    c->r[3] = (u32)((256 + TV_MARGIN_X + side) << 12);
    return 0;
}

/* ---- the world's projection (0x0211D7A4, NNS_G3dGlbFlushP) ---- */

static s32 four_fifths(s32 v) { return (s32)(((s64)v * 0x33333333) >> 30); }

static u32 battle_projection(Cpu *c)
{
    s32 dual = TvFieldDual_World();
    s32 side = Tv_Side();
    u32 keep[16];
    s32 m[16];
    s32 dy;
    int i;

    if ((dual == TV_DUAL_WORLD_HIDDEN) != battle_noWorld) {
        battle_noWorld = !battle_noWorld;
        Tv_Port(TV_PORT_NO_WORLD, (u32)battle_noWorld);
    }
    if (!TvBattle_On() && !TvField_On() && !TvWorld_On() && !TvTitle_On() && dual == TV_DUAL_WORLD_NONE)
        return 0;

    for (i = 0; i < 16; i++) m[i] = (s32)(keep[i] = GR32(BTL_GLB_PROJ + 4 * (u32)i));
    /* Scaling clip x and y by 4/5 makes the view 1.25 times wider and taller. dy moves the
     * intro's 3D down by tv pixels: clip y -= w * pixels / 120. */
    dy = TvTitle_ProjectionDy() * ((2 << 16) / 240);
    if (dual != TV_DUAL_WORLD_CLOSE && !TvTitle_DsView()) {
        for (i = 0; i < 4; i++) {
            s32 *r = &m[i * 4];
            r[0] = four_fifths(r[0]);
            r[1] = four_fifths(r[1]);
            r[1] -= (s32)(((s64)r[3] * dy) >> 16);
            if (dual == TV_DUAL_WORLD_WIDE) {
                /* a scale of 64/125 in all, moved 26 tv pixels down, so that the people on
                 * the top screen clear the balloon and those on the bottom screen clear the
                 * bottom edge */
                r[0] = four_fifths(four_fifths(r[0]));
                r[1] = four_fifths(four_fifths(r[1]));
                r[1] -= (s32)(((s64)r[3] * (26 * ((2 << 16) / 240))) >> 16);
            } else if (dual == TV_DUAL_WORLD_HIDDEN) {
                r[0] = r[3] * 2; /* clip x = 2w, outside the view */
            }
        }
    }
    /* On a wide screen x is also scaled by 320 / width: a unit covers as many pixels as at
     * 320 and the view is wider by the extra width. */
    if (side > 0) {
        u32 wide = (320u << 22) / (u32)(Tv_Width() + 2 * side);
        for (i = 0; i < 4; i++) m[i * 4] = (s32)(((s64)m[i * 4] * wide) >> 22);
    }
    for (i = 0; i < 16; i++) GW32(BTL_GLB_PROJ + 4 * (u32)i, (u32)m[i]);
    tv_call_orig0(c, 0x0211D7A4u);
    for (i = 0; i < 16; i++) GW32(BTL_GLB_PROJ + 4 * (u32)i, keep[i]);
    return tv_return(c, c->r[0]);
}

/* ---- culls to the tv screen ---- */

/* 0x020F37D0, the battle's sprite actors: r0 is the screen x, r6 the y. The game's bounds are x
 * -32..288 and y -16..208. Here the tv screen's, plus 48 at the sides, 24 above and 40 below. */
static u32 battle_actor_cull(Cpu *c)
{
    s32 side = Tv_Side();
    s32 sx = (s32)c->r[0], sy = (s32)c->r[6];
    BOOL out = sx < -TV_MARGIN_X - 0x30 - side || sx > 0x100 + TV_MARGIN_X + 0x30 + side ||
               sy < -TV_MARGIN_Y - 0x18 || sy > 0xC0 + TV_MARGIN_Y + 0x28;
    return out ? 0x020F3A0Cu : 0x020F3A1Cu;
}

/* 0x020F0FD0, the effect models of battle and field scenes: r5 is the screen x, r3 the y.
 * The game's bounds are -48..304 for both. Here x has a margin of 48 around the tv screen. */
static u32 battle_model_cull(Cpu *c)
{
    s32 side = Tv_Side();
    s32 sx = (s32)c->r[5], sy = (s32)c->r[3];
    c->r[0] = (u32)-0x30; /* the code skipped here sets this */
    if (sx < -0x50 - side || sx > 0x150 + side || sy < -0x30 || sy > 0x108) return 0x020F18B4u;
    return 0x020F11BCu;
}

/* 0x02107860, the sprite renderer's test of a cell against its surface's view. It is used
 * for the battle's party and enemies and for the field's sprite nodes. The view is widened
 * to the tv screen for the call. */
static u32 battle_cell_cull(Cpu *c)
{
    u32 view = c->r[2], keep[4], r;
    s32 mx = (TV_MARGIN_X + Tv_Side()) << 12, my = TV_MARGIN_Y << 12;
    int i;
    for (i = 0; i < 4; i++) keep[i] = GR32(view + 4 * (u32)i);
    GW32(view + 0, keep[0] - (u32)mx);
    GW32(view + 4, keep[1] - (u32)my);
    GW32(view + 8, keep[2] + 2 * (u32)mx);
    GW32(view + 12, keep[3] + 2 * (u32)my);
    r = tv_call_orig(c, 0x02107860u, c->r[0], c->r[1], view);
    for (i = 0; i < 4; i++) GW32(view + 4 * (u32)i, keep[i]);
    return tv_return(c, r);
}

const TvHook tv_hooks_battle[] = {
    {0x02107860, battle_cell_cull, 0},
    {0x0211D7A4, battle_projection, 0},
    TV_HOOKS_END,
};
const TvHook tv_patches_battle[] = {
    {0x020F1198, battle_model_cull, 0},
    {0x020F39F0, battle_actor_cull, 0},
    {0x021179DC, battle_camera, 0},
    TV_HOOKS_END,
};

void tv_reset_battle(void) { battle_noWorld = FALSE; }
