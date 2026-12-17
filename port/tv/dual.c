/*
 * Events on both DS screens (Historia), and the White Chronicle's chart.
 *
 * Such an event draws its world twice, on alternate frames (dual 3D), with two cameras at the same
 * eye: the top screen's (0x0216242C; lists A, B, C, while the main loop's `swapped` is clear) and
 * the bottom screen's (0x02162360; lists A-alt, B-alt, C-alt). The balloon, portraits and X >> are
 * in list C-alt.
 *
 * On the tv screen:
 * - Both frames use one camera, so positions the game computes itself match.
 * - The world is drawn in list B's frame (layer 0). List B-alt's frame only has the 2D over it
 *   (layer 1, TV_SCREEN_DUAL).
 * - TV_OPTION_DUAL_WIDE picks the view:
 *     follow: the bottom screen's while the player speaks or acts, the top screen's while somebody
 *             without a body on the map speaks (`talk,-1`), unless a character stands by the
 *             player. During an emote, the screen of whoever has it. dual_stair_shot has the stair
 *             out of Historia.
 *     wide:   halfway between the two and zoomed out, so both screens' people are visible.
 *
 * The event's cameras move in coarse steps, so the eye is computed again from the camera's angles
 * or the path's time (dual_smooth_eye).
 *
 * The White Chronicle is in the game twice, with the same state (pointer at 0x021600B0) and layout:
 * in the camp menu (draw tasks 0x0208B110 top, 0x0208B144 bottom) and in Historia (0x020A2534 in
 * list C, 0x020A2574 in list C-alt). On the tv screen:
 * - The chart fills the screen at the game's own coordinates, with 32 more pixels on each side.
 * - The node's description is a panel at the bottom, as tall as its text. Nodes that would reach
 *   into it are not drawn.
 * - The chart moves up as needed to keep the pointer above the panel.
 * - The counter is top left, the back button top right, the scroll arrows at the left and right
 *   edges.
 */
#include <math.h>
#include <stdlib.h>
#include "tv_parts.h"
#include "tv_screens.h"

/* ---- the game's memory ---- */

#define SYS 0x0216280Cu /* the main loop's state */
#define SYS_SWAPPED() (GR32(SYS + 0x54) != 0)
#define SYS_DUAL_3D() (GR32(SYS + 0x58) != 0)
#define SYS_LIST_A_ALT_HEAD() GR32(SYS + 0x80 + 3 * 0xC)
#define TASK_FUNC(t) GR32(t)
#define TASK_NEXT(t) GR32((t) + 0x10)
#define TASK_CAMERA_BOTTOM 0x020BE704u /* the bottom screen's camera task, in list A-alt */

#define FIELD_CAMERA() GR32(0x0216020Cu) /* the field camera's state */
#define BATTLE_HUD() GR32(0x02160A74u)
#define CAM_TOP 0x0216242Cu
#define CAM_BOTTOM 0x02162360u
#define CAM_EYE(c) ((c) + 0x14)
#define CAM_TARGET(c) ((c) + 0x20)
#define CAM_PITCH(c) GR32((c) + 0x90) /* the angles of the eye's orbit: 0x10000 a turn */
#define CAM_YAW(c) GR32((c) + 0x94)
/* moves of the eye by the event, in the field camera's state */
#define MOVE_FLAGS(f) GR16((f) + 0x1B4) /* 0 or bit 0 set: no move, the eye is on its orbit */
#define MOVE_SHAKE 2
#define MOVE_PATH_T(f) ((f) + 0xFC)  /* Bezier curve: its time, a float from 0 to 1 */
#define MOVE_PATH_P(f) ((f) + 0x100) /* and its four points, x y z in whole units */
#define MOVE_LINE_T(f) ((f) + 0x160) /* straight move: its time */
#define MOVE_LINE_P(f) ((f) + 0x164) /* and its two end points */

/* the 2D sprites over the field */
#define SPRITES() GR32(0x02160A80u)
#define SPRITES_HEAD(sys) GR32((sys) + 0x3C)
#define SPRITES_SCREEN(sys) GR32((sys) + 0x54) /* the screen they are drawn on, 0 = top */
#define SPRITE_ID(s) GR32((s) + 0x08)
#define SPRITE_FLAGS(s) GR32((s) + 0x18) /* bit 0 playing, bit 3 hidden */
#define SPRITE_X(s) ((s32)GR32((s) + 0x1C))
#define SPRITE_Y(s) ((s32)GR32((s) + 0x20))
#define SPRITE_NEXT(s) GR32((s) + 0x38)
#define TALK_WHO() ((s32)GR32(0x02160C7Cu)) /* last `talk` command's speaker, -1 = not on the map */
/* the field's objects */
#define OBJS() GR32(0x02160204u)
#define OBJS_HEAD(m) GR32((m) + 0xE8)
#define OBJ_ID(o) GR16((o) + 0x90) /* 0 = the player, 1 to 999 = a character */
#define OBJ_FLAGS(o) GR32((o) + 0x80) /* bit 1: shown */
#define OBJ_SCREEN_X(o) ((s32)GR32((o) + 0xFC))
#define OBJ_SCREEN_Y(o) ((s32)GR32((o) + 0x100))
#define OBJ_NEXT(o) GR32((o) + 0x134)
#define FIELD_SCREEN() GR32(0x021600ACu) /* 0 on the stair out of Historia */

/* the White Chronicle's state */
#define TM() GR32(0x021600B0u)
#define TM_MODE(tm) GR16((tm) + 0xDE)
#define TM_FLAGS(tm) GR16((tm) + 0xE0)
#define TM_OBJ(tm, i) GR32((tm) + 0xE4 + 4 * (i))
#define TM_INFOLIST(tm) GR32((tm) + 0x1C0)
#define TM_TOUCH_Y(tm) GRS16((tm) + 0x1CE)
#define TM_SCROLL(tm) GRS16((tm) + 0x1E0)
#define TM_CHART_Y(tm) GRS16((tm) + 0x1E2)
#define TM_TITLE_PAGE(tm) GRS8((tm) + 0x1E6)
#define TM_CUR_NODE(tm) GRS16((tm) + 0x1E8)
#define TM_LAST_COL(tm) GRS16((tm) + 0x1F8)
#define NODE(tm, i) ((tm) + (u32)(i) * 0x28)
#define NODE_FLAGS(n) GRS16((n) + 0x24E)
#define NODE_MSG(n, i) GRS16((n) + 0x250 + 2 * (i)) /* two message ids per text page */
#define INFO_ROW(l, i) GR32((l) + 0x04 + 4 * (i))
#define INFO_MODE(l) GR8((l) + 0x20) /* 0: the list is not up */
/* the camp */
#define CAMP() GR32(0x0216010Cu)
#define CAMP_PAGE(w) GR8((w) + 0x3F)
#define CAMP_CANVAS(w, i) GR32((w) + 0x70 + (i) * 0x50)
/* a text canvas */
#define CANVAS_BUF(c) GR32((c) + 0x10)
#define CANVAS_SIZE(c) GR32((c) + 0x14)
#define CANVAS_WIDTH(c) ((s32)GR32((c) + 0x18))
#define CANVAS_TRANS_Y(c) ((s32)GR32((c) + 0x48))
/* a 2D quad's fields (0x14 bytes) */
#define Q_X 0x02
#define Q_Y 0x04
#define Q_W 0x06
#define Q_H 0x08
#define Q_U 0x0A
#define Q_V 0x0C
#define Q_Z 0x0E
#define Q_SUB_W 0x10
#define Q_SUB_H 0x12

#define REG_G3_COLOR 0x04000480u
#define REG_G3_POLYGON_ATTR 0x040004A4u
#define FN_TEXTURE 0x020A3BBCu /* selects a texture of the set */
#define FN_QUAD 0x021098ACu    /* draws a 2D quad */

/* ==== an event on both screens: the camera ==== */

#define BLEND_STEPS 64 /* range of dual_blend, from one view to the other */
#define BLEND_TALK 4   /* steps per list B frame between speakers: 16 frames */
#define BLEND_EMOTE 8  /* the same towards an emote: 8 frames */
#define EMOTE_KEEP 15  /* list B frames for which the view stays after an emote */
#define EMOTE_FIRST 3001 /* an emote's sprite id is 3001 + the object's id */
#define EMOTE_LAST 4000
#define OPEN_REST_Y 137 /* the player's line in the bottom screen once an event is open */
#define OPEN_WAIT 300  /* list B frames the cameras have to start coming down to him */
#define OPEN_STALL 8   /* list B frames without coming nearer after which they have stopped */
#define OPEN_MAX 192   /* the view opens on him only if he is at most this many lines below that */
#define OPEN_MIN (192 - OPEN_REST_Y) /* and at least this many: below the DS screen's edge */
#define OPEN_BACK 6    /* lines per list B frame the view returns by if it opens elsewhere */
#define PAN_HOLD 240   /* event opening on the top view: list B frames on the player first (8 s) */
#define PAN_FRAMES 90  /* and list B frames of the move up to it (3 s) */
#define STAIR_HOLD 2   /* on the stair: list B frames before a shot's view moves */
#define STAIR_PAN 14   /* and those the move takes; a shot is lit for 17 in all */

typedef struct DualVec {
    s32 x, y, z;
} DualVec;

static DualVec dual_top, dual_bottom; /* the game's look-at points, each read in its own frame */
static BOOL dual_haveTop, dual_haveBottom;
static s32 dual_blend; /* 0 = the bottom screen's view, BLEND_STEPS = the top screen's */
static s32 dual_panning;   /* nonzero while the view moves, and for one list B frame after */
static s32 dual_emote, dual_emoteKeep; /* the last emote's view, and how long it is kept */
static BOOL dual_stair;     /* on the stair */
static u32 dual_shot;       /* identifies the shot (dual_stair_shot) */
static s32 dual_shotFrames; /* list B frames since it started */
static BOOL dual_shotPan;   /* its view moves from the bottom screen's to the top screen's */
static s32 dual_world;      /* TV_DUAL_WORLD_*, set between list B's camera task and list C */
static BOOL dual_close;     /* this frame's world is TV_DUAL_WORLD_CLOSE */
static s32 dual_screenDy;   /* vertical offset this frame for sprites placed on a screen */
static u32 dual_gameCam;    /* the camera whose look-at point is replaced until list C, or 0 */
static BOOL dual_wasOn;     /* the event was on in the frame before */
static BOOL dual_opening;   /* the event is opening, and the player has not reached his line */
static s32 dual_openDy;     /* lines the view is below the bottom screen's during the opening */
static s32 dual_openWait;   /* list B frames left for the cameras to start coming down */
static s32 dual_openLast;   /* how far below his line he was in the frame before */
static BOOL dual_openMoved; /* the cameras have started to come down */
static s32 dual_openStall;  /* list B frames since they last came nearer */
static BOOL dual_openView;  /* the event has not had a list B frame yet */
static s32 dual_pan;        /* list B frames since the opening's pan started (dual_pan_t), or -1 */
static DualVec dual_game;   /* the game's own look-at point, restored at list C */
static DualVec dual_gameEye; /* the game's own eye for dual_eyeCam */
static u32 dual_eyeCam;     /* the camera whose eye is replaced until list C, or 0 */

static DualVec dual_vec_read(u32 a)
{
    DualVec v;
    v.x = (s32)GR32(a);
    v.y = (s32)GR32(a + 4);
    v.z = (s32)GR32(a + 8);
    return v;
}

static void dual_vec_write(u32 a, DualVec v)
{
    GW32(a, (u32)v.x);
    GW32(a + 4, (u32)v.y);
    GW32(a + 8, (u32)v.z);
}

BOOL TvFieldDual_On(void)
{
    u32 task;
    if (!SYS_DUAL_3D() || FIELD_CAMERA() == 0 || BATTLE_HUD() != 0) return FALSE;
    for (task = SYS_LIST_A_ALT_HEAD(); task != 0; task = TASK_NEXT(task))
        if (TASK_FUNC(task) == TASK_CAMERA_BOTTOM) return TRUE;
    return FALSE;
}

static BOOL dual_wide(void) { return (Tv_Options() & TV_OPTION_DUAL_WIDE) != 0; }

s32 TvFieldDual_ScreenDy(void) { return dual_screenDy; }
BOOL TvFieldDual_Close(void) { return dual_close; }
s32 TvFieldDual_World(void) { return dual_world; }

/* Called when list C starts, after the world and people are drawn. Puts the game's look-at point
 * and eye back. Its pans continue from the stored value, so leaving ours there would lengthen
 * the event. */
void TvFieldDual_EndWorld(void)
{
    dual_world = TV_DUAL_WORLD_NONE;
    if (dual_gameCam != 0) {
        dual_vec_write(CAM_TARGET(dual_gameCam), dual_game);
        dual_gameCam = 0;
    }
    if (dual_eyeCam != 0) {
        dual_vec_write(CAM_EYE(dual_eyeCam), dual_gameEye);
        dual_eyeCam = 0;
    }
}

/* ---- the eye between the game's steps ---- */

/* RH_EVENTCAM=0 keeps the game's own steps. */
static BOOL dual_smooth(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RH_EVENTCAM");
        on = e == NULL || atoi(e) != 0;
    }
    return on;
}

static float dual_float(u32 a)
{
    union {
        u32 u;
        float f;
    } v;
    v.u = GR32(a);
    return v.f;
}

/* Replaces the eye by the point at time t on the curve with n points at p: 2 for a line, 4 for a
 * cubic Bezier. FALSE, with the eye unchanged, unless the game's eye is that point in whole
 * units. The game drops the fraction in each of its n - 1 rounds. */
static BOOL dual_on_curve(DualVec *eye, u32 p, int n, float t)
{
    float w[4], v[3];
    s32 game[3];
    int i, k;
    if (!(t > 0.0f && t <= 1.0f)) return FALSE;
    if (n == 2) {
        w[0] = 1.0f - t;
        w[1] = t;
    } else {
        float s = 1.0f - t;
        w[0] = s * s * s;
        w[1] = 3.0f * s * s * t;
        w[2] = 3.0f * s * t * t;
        w[3] = t * t * t;
    }
    game[0] = eye->x;
    game[1] = eye->y;
    game[2] = eye->z;
    for (i = 0; i < 3; i++) {
        v[i] = 0.0f;
        for (k = 0; k < n; k++) v[i] += w[k] * (float)(s32)GR32(p + 12 * (u32)k + 4 * (u32)i);
        v[i] *= 4096.0f;
        if ((game[i] & 0xFFF) != 0 || fabsf(v[i] - (float)game[i]) >= (float)(n - 1) * 4096.0f) return FALSE;
    }
    eye->x = (s32)v[0];
    eye->y = (s32)v[1];
    eye->z = (s32)v[2];
    return TRUE;
}

/* The game places an orbit's eye with its sine table, which ignores the low 4 bits of the angles.
 * This moves the eye to the exact angles, at the same distance from the look-at point. FALSE if
 * the eye is not on its orbit because an event placed it. */
static BOOL dual_on_orbit(DualVec *eye, DualVec at, u32 cam)
{
    const float unit = 6.2831853f / 65536.0f;
    u32 pitch = CAM_PITCH(cam), yaw = CAM_YAW(cam);
    float p0 = (float)(pitch & 0xFFF0) * unit, p1 = (float)(pitch & 0xFFFF) * unit;
    float y0 = (float)(yaw & 0xFFF0) * unit, y1 = (float)(yaw & 0xFFFF) * unit;
    float x = (float)(at.x - eye->x), z = (float)(eye->z - at.z); /* flat * sin, flat * cos */
    float s = sinf(y0), c = cosf(y0), flat = x * s + z * c, off = x * c - z * s, dist;
    if (flat <= 0.0f || fabsf(off) > flat * (1.0f / 2048.0f) || cosf(p0) < 0.01f) return FALSE;
    dist = flat / cosf(p0);
    flat = dist * cosf(p1);
    eye->y += (s32)(dist * (sinf(p1) - sinf(p0)));
    eye->x = at.x - (s32)(flat * sinf(y1));
    eye->z = at.z + (s32)(flat * cosf(y1));
    return TRUE;
}

/* Replaces the camera's eye, until list C, by the exact position for its angles or path. It stays
 * the game's if it is on neither, as in the stair's shots and during a shake. */
static void dual_smooth_eye(u32 cam, DualVec at)
{
    u32 f = FIELD_CAMERA(), flags = MOVE_FLAGS(f);
    DualVec eye = dual_vec_read(CAM_EYE(cam)), game = eye;
    BOOL ok;
    if (!dual_smooth() || dual_stair) return;
    if (flags == 0 || (flags & 1))
        ok = dual_on_orbit(&eye, at, cam);
    else
        ok = !(flags & MOVE_SHAKE) && (dual_on_curve(&eye, MOVE_PATH_P(f), 4, dual_float(MOVE_PATH_T(f))) ||
                                       dual_on_curve(&eye, MOVE_LINE_P(f), 2, dual_float(MOVE_LINE_T(f))));
    if (!ok) return;
    dual_gameEye = game;
    dual_eyeCam = cam;
    dual_vec_write(CAM_EYE(cam), eye);
}

static s32 dual_mix(s32 a, s32 b, s32 t) /* t: 0..0x1000 */
{
    return a + (s32)(((s64)(b - a) * t) >> 12);
}

/*
 * The stair out of Historia is a run of short shots, each about 17 frames. The player is a sprite
 * that stays on one screen while the stair moves under him. A shot is recognized by that sprite
 * (id, place, screen) and the camera's eye.
 *
 * The view stays on the player's screen for the whole shot. The last shot has no sprite. There the
 * view goes from the bottom screen's to the top screen's, up the steps to the door.
 */
static u32 dual_stair_shot(BOOL *top, BOOL *have)
{
    u32 sys = SPRITES(), spr;
    *top = FALSE;
    *have = FALSE;
    if (sys == 0) return 0;
    for (spr = SPRITES_HEAD(sys); spr != 0; spr = SPRITE_NEXT(spr)) {
        if ((SPRITE_FLAGS(spr) & 1) && SPRITE_ID(spr) < EMOTE_FIRST) {
            *top = SPRITES_SCREEN(sys) == 0;
            *have = TRUE;
            return 1 + SPRITE_ID(spr) + ((u32)(SPRITE_X(spr) >> 12) << 8) + ((u32)(SPRITE_Y(spr) >> 12) << 18) +
                   ((u32)*top << 28);
        }
    }
    return 0;
}

static void dual_stair_step(u32 cam)
{
    BOOL top, have;
    DualVec eye = dual_vec_read(CAM_EYE(cam));
    s32 dx = eye.x - (s32)GR32(CAM_TARGET(cam));
    u32 shot = dual_stair_shot(&top, &have);
    /* part of the id; it is set a few frames after the sprite, while the screen is dark */
    shot += (u32)eye.x * 3 + (u32)eye.y * 5 + (u32)eye.z * 7;
    if (!dual_stair || shot != dual_shot) {
        dual_shot = shot;
        dual_shotFrames = 0;
        dual_shotPan = !have && dx > -0x1000 && dx < 0x1000;
        dual_blend = top ? BLEND_STEPS : 0;
    }
    dual_shotFrames++;
    if (dual_shotPan) {
        s32 n = dual_shotFrames - STAIR_HOLD;
        n = n < 0 ? 0 : n > STAIR_PAN ? STAIR_PAN : n;
        dual_blend = BLEND_STEPS * n / STAIR_PAN;
    }
}

/* The opening's pan as 0..0x1000: PAN_HOLD frames on the player, then PAN_FRAMES up to the top
 * screen's view. dual_blend's steps of 3 lines would be visible in a pan this slow. */
static s32 dual_pan_t(void)
{
    s32 n = dual_pan - PAN_HOLD;
    return n <= 0 ? 0 : n >= PAN_FRAMES ? 0x1000 : (n << 12) / PAN_FRAMES;
}

static s32 dual_eased(void) /* dual_blend or the opening's pan, smoothed, as 0..0x1000 */
{
    s32 t = dual_pan >= 0 ? dual_pan_t() : (dual_blend << 12) / BLEND_STEPS;
    return (s32)(((s64)t * t * (0x3000 - 2 * t)) >> 24);
}

/* The view for an emote that is playing and shown: BLEND_STEPS (the top screen's) or 0, or -1 if
 * there is none. The sprite is 48 lines above its object's place on the screen. That place is
 * from the view of the frame before, which is 192 * t lines lower than in the bottom screen's. */
static s32 dual_emote_view(void)
{
    u32 sys = SPRITES(), spr;
    if (sys == 0) return -1;
    for (spr = SPRITES_HEAD(sys); spr != 0; spr = SPRITE_NEXT(spr)) {
        u32 id = SPRITE_ID(spr);
        if (id >= EMOTE_FIRST && id <= EMOTE_LAST && (SPRITE_FLAGS(spr) & 9) == 1) {
            s32 y = (SPRITE_Y(spr) >> 12) + 48 - ((192 * dual_eased()) >> 12);
            return y < 0 ? BLEND_STEPS : 0;
        }
    }
    return -1;
}

/* Whether a character other than the player is shown in the bottom screen, going by the last
 * frame's view. At Historia's gate the children stand by the player on the bottom screen, with
 * only the door above. */
static BOOL dual_somebody_below(void)
{
    u32 mgr = OBJS(), obj;
    if (mgr == 0) return FALSE;
    for (obj = OBJS_HEAD(mgr); obj != 0; obj = OBJ_NEXT(obj)) {
        u32 id = OBJ_ID(obj);
        if (id != 0 && id < 1000 && (OBJ_FLAGS(obj) & 2)) {
            s32 x = OBJ_SCREEN_X(obj), y = OBJ_SCREEN_Y(obj) - ((192 * dual_eased()) >> 12);
            if (x >= 0 && x < 256 && y >= 0 && y < 192 + 48) return TRUE;
        }
    }
    return FALSE;
}

/* How many lines the player is below his line in the bottom screen's own view, or 0 if he is on
 * it or above. His place on the screen is from the view of the frame before, which was `was`
 * lines below the bottom screen's. */
static s32 dual_player_under(s32 was)
{
    u32 mgr = OBJS(), obj;
    if (mgr == 0) return 0;
    for (obj = OBJS_HEAD(mgr); obj != 0; obj = OBJ_NEXT(obj)) {
        if (OBJ_ID(obj) == 0) {
            s32 dy = OBJ_SCREEN_Y(obj) - ((192 * dual_eased()) >> 12) + was - OPEN_REST_Y;
            return !(OBJ_FLAGS(obj) & 2) || dy < 0 ? 0 : dy;
        }
    }
    return 0;
}

/* Updates the view, once for each list B frame (the top screen's). */
static void dual_step_view(u32 cam, DualVec at)
{
    /* The stair the player leaves by. The field screen is gone and the cameras stand still. */
    BOOL stair = FIELD_SCREEN() == 0;
    s32 was = dual_eased();
    s32 want = TALK_WHO() == -1 && !dual_somebody_below() ? BLEND_STEPS : 0;
    s32 step = BLEND_TALK;
    if (stair) {
        dual_stair_step(cam);
        want = dual_blend;
    } else {
        s32 emote = dual_emote_view();
        if (emote >= 0) {
            dual_emote = emote;
            dual_emoteKeep = EMOTE_KEEP;
        } else if (dual_emoteKeep > 0) {
            dual_emoteKeep--;
        }
        if (dual_emoteKeep > 0) {
            want = dual_emote;
            step = BLEND_EMOTE;
        }
    }
    if (dual_opening && !stair) {
        /* Hold the view on the player while the game's cameras come down to him, and for up to
         * OPEN_WAIT frames before, because the event starts in the dark with him not placed yet.
         * It ends when he is on his line, or when the cameras have stopped. */
        s32 dy = dual_player_under(dual_openDy);
        if (want != 0) {
            /* The top screen's view is wanted, as in the first visit when nobody speaks, so the
             * player is not what it shows. */
            dual_opening = FALSE;
            dy = 0;
        } else if (dual_openLast == 0 && dy <= OPEN_MIN) {
            /* Not held yet, and the player is on the screen: the game's view is used from the
             * first frame. */
            dy = 0;
        }
        if (dy > OPEN_MAX) {
            /* Far away, so this is a shot of something else that comes down to him, such as the
             * gate from the sky. The game's view is used. */
            dual_opening = FALSE;
            dy = 0;
        } else if (dy > 0 && dy < dual_openLast) {
            dual_openMoved = TRUE;
            dual_openStall = 0;
        } else if (dual_openMoved) {
            if (dy == 0 || ++dual_openStall > OPEN_STALL) dual_opening = FALSE;
        } else if (--dual_openWait <= 0) {
            dual_opening = FALSE;
        }
        dual_openLast = dy;
        dual_openDy = dy;
    } else {
        dual_opening = FALSE;
        dual_openDy = dual_openDy > OPEN_BACK ? dual_openDy - OPEN_BACK : 0;
    }
    dual_stair = stair;
    dual_top = at;
    dual_haveTop = TRUE;
    if (dual_openView) {
        /* The event opens on the bottom screen's view, the player's, without moving there from the
         * last event's view. If the top screen's is wanted, as in the first visit, the view stays
         * on the player for PAN_HOLD frames and then goes up (dual_pan_t). */
        dual_openView = FALSE;
        dual_blend = 0;
        dual_pan = want == BLEND_STEPS && !stair ? 0 : -1;
    } else if (dual_pan >= 0) {
        if (want != BLEND_STEPS) {
            /* somebody speaks or acts first: go on from where the pan is */
            dual_blend = (dual_pan_t() * BLEND_STEPS) >> 12;
            dual_pan = -1;
        } else if (++dual_pan >= PAN_HOLD + PAN_FRAMES) {
            dual_blend = BLEND_STEPS;
            dual_pan = -1;
        }
    } else if (dual_blend < want) {
        dual_blend = dual_blend + step > want ? want : dual_blend + step;
    } else if (dual_blend > want) {
        dual_blend = dual_blend - step < want ? want : dual_blend - step;
    }
    /* the stair's shots change the view at once, which is not a pan */
    if (dual_eased() != was && !stair) dual_panning = 2;
    else if (dual_panning > 0) dual_panning--;
}

/* 0x02108214, the first task of lists B and B-alt, which loads the frame's camera. Sets the
 * look-at point and the eye, and the game's function then loads them. */
static u32 dual_apply_active(Cpu *c)
{
    u32 cam = SYS_SWAPPED() ? CAM_BOTTOM : CAM_TOP;
    u32 atAddr = CAM_TARGET(cam);
    s32 look[3];
    (void)c;
    TvFieldDual_EndWorld(); /* in case the last frame had no list C */
    dual_game = dual_vec_read(atAddr);
    dual_screenDy = 0;
    dual_close = FALSE;
    dual_world = TV_DUAL_WORLD_NONE;
    look[0] = dual_game.x;
    look[1] = dual_game.y;
    look[2] = dual_game.z;
    if (TvTitle_LookAt(look)) {
        DualVec v;
        v.x = look[0];
        v.y = look[1];
        v.z = look[2];
        dual_vec_write(atAddr, v);
        dual_gameCam = cam; /* restored at list C */
        dual_haveTop = dual_haveBottom = FALSE;
        dual_wasOn = FALSE;
        dual_pan = -1;
    } else if (!TvFieldDual_On()) {
        dual_haveTop = dual_haveBottom = FALSE;
        dual_wasOn = FALSE;
        dual_pan = -1;
    } else {
        DualVec at = dual_game;
        s32 t;
        /* An event opens on the player: the view is as far below the bottom screen's as he is
         * below the line he will stand on, until he is on it. The first visit's cameras start a
         * screen and a half above him and come down during the fade in. */
        if (!dual_wasOn) {
            dual_wasOn = TRUE;
            dual_opening = TRUE;
            dual_openDy = 0;
            dual_openWait = OPEN_WAIT;
            dual_openLast = 0;
            dual_openMoved = FALSE;
            dual_openStall = 0;
            dual_openView = TRUE;
        }
        if (SYS_SWAPPED()) {
            dual_bottom = at;
            dual_haveBottom = TRUE;
        } else {
            dual_step_view(cam, at);
        }
        if (dual_haveTop && dual_haveBottom) {
            t = dual_wide() ? 0x800 : dual_eased();
            /* On the stair the player is a sprite placed on a screen, not by the camera. Line y
             * of the bottom screen is 192 * t lower in this view, and the top screen's frame
             * would draw him 192 lines higher than the bottom screen's does. */
            if (!dual_wide() && FIELD_SCREEN() == 0) {
                dual_screenDy = ((192 * t) >> 12) - (SYS_SWAPPED() ? 0 : 192);
                /* The stair's models end at the edges of the DS screens, so the tv screen shows
                 * only what a DS screen does, 5/4 larger. */
                dual_close = TRUE;
            }
            if (!dual_wide()) t -= (dual_openDy << 12) / 192; /* below the bottom screen's view */
            at.x = dual_mix(dual_bottom.x, dual_top.x, t);
            at.y = dual_mix(dual_bottom.y, dual_top.y, t);
            at.z = dual_mix(dual_bottom.z, dual_top.z, t);
            dual_smooth_eye(cam, dual_game);
            dual_vec_write(atAddr, at);
            dual_world = SYS_SWAPPED() || TvChron_CoversWorld() ? TV_DUAL_WORLD_HIDDEN
                         : dual_wide()                         ? TV_DUAL_WORLD_WIDE
                         : dual_close                          ? TV_DUAL_WORLD_CLOSE
                                                               : TV_DUAL_WORLD_ON;
            dual_gameCam = cam;
        }
    }
    return 0;
}

/* ==== the White Chronicle ==== */

/* The layout in the game's coordinates, in which the tv screen is (-32, -24) to (288, 216). */
#define LEFT (-TV_MARGIN_X)
#define RIGHT (256 + TV_MARGIN_X)
#define TOP (-TV_MARGIN_Y)
#define BOTTOM (192 + TV_MARGIN_Y)

#define LINE 14        /* the text's line pitch */
#define PANEL_EDGE 10  /* the panel's torn edge above the header row */
#define PANEL_HEAD 22  /* the header row: the plate and the title bar, 18 high, and a gap of 4 */
#define PANEL_FOOT 6
#define PANEL_MIN_LINES 2
#define ROW_CLEAR 30   /* room for the node's row and the pointer below the pointer's y */
#define OVERLAP 4      /* how far a node may reach into the panel's torn edge */

#define PLATE_X (LEFT + 2)    /* the chapter plate, 128 wide, at (64, 8) on the DS */
#define TITLE_X (RIGHT - 188) /* the title bar, 188 wide, at (35, 30) on the DS */
#define TEXT_X (LEFT + 10)    /* the text (DS x 23), about 190 wide, left of Historia's rows */

/* The rows of Historia's list slide in from the DS screen's right edge and stand against it. On
 * the tv screen they use the tv's right edge, which on a wide screen is the wide view's. */
#define INFO_DX TV_VIEW_MARGIN_X
#define INFO_DY (TV_MARGIN_Y - 8)

/* What the game's code is drawing for this file. The patches below do nothing otherwise. */
#define DRAW_NONE 0
#define DRAW_HIST_TOP 1
#define DRAW_HIST_CHART 2
#define DRAW_CAMP_TOP 3
#define DRAW_CAMP_CHART 4

static s32 dual_panel; /* the panel's current height, which moves towards dual_panel_want */
static s32 dual_shift; /* how far up the chart is drawn */
static s32 dual_limit; /* chart quads that end below this line are not drawn */
static int dual_draw;

static s32 dual_toward(s32 v, s32 want)
{
    s32 d = want - v;
    if (d > 0) return v + ((d + 2) >> 2 > 0 ? (d + 2) >> 2 : 1);
    if (d < 0) return v - ((2 - d) >> 2 > 0 ? (2 - d) >> 2 : 1);
    return v;
}

/* ---- which one is shown ---- */

static BOOL dual_camp_page(void)
{
    u32 camp = CAMP();
    return camp != 0 && SYS_DUAL_3D() && CAMP_PAGE(camp) == 6 && TM() != 0;
}

static BOOL dual_camp_up(void)
{
    return dual_camp_page() && (TM_MODE(TM()) == 5 || TM_MODE(TM()) == 6);
}

BOOL TvFieldDual_Shown(void)
{
    u32 tm = TM();
    if (!dual_haveTop || !dual_haveBottom || !TvFieldDual_On() || TvChron_CoversWorld()) return FALSE;
    return tm == 0 || TM_INFOLIST(tm) == 0 || INFO_MODE(TM_INFOLIST(tm)) == 0;
}
BOOL TvFieldDual_Panning(void) { return dual_panning > 0; }

/* Historia's chart is shown, over the event's world. */
static BOOL dual_hist_up(void)
{
    return !dual_camp_page() && TM() != 0 && TvFieldDual_On() && (TM_FLAGS(TM()) & 2);
}

BOOL TvChron_On(void) { return dual_camp_page(); }
BOOL TvChron_CoversWorld(void) { return dual_hist_up(); }

/* ---- Historia's list (White Chronicle, Return) ---- */

static BOOL dual_info_list_on(void)
{
    return TM() != 0 && !dual_camp_page() && TM_INFOLIST(TM()) != 0 && TvFieldDual_On();
}

/* 0x0209E688: draws the frames of the rows */
static u32 dual_info_rows(Cpu *c)
{
    if (!dual_info_list_on()) return 0;
    Tv_Push(INFO_DX, INFO_DY);
    tv_call_orig0(c, 0x0209E688u);
    Tv_Pop();
    return tv_return(c, c->r[0]);
}

/* Vertical move of a question's window ("Proceed to this node?", a list frame of `lines` lines
 * from DS y 80) and its text: above the panel while the chart is shown. */
s32 TvChron_MsgDy(s32 lines)
{
    s32 dy;
    if (!dual_hist_up()) return 0;
    dy = BOTTOM - dual_panel - 2 - (0x50 + lines * 15 + 10);
    return dy < 0 ? dy : 0;
}

/* ---- the panel ---- */

/* Number of text lines in a canvas 256 pixels wide (2 bits a pixel). */
static s32 dual_canvas_lines(u32 cv)
{
    u32 buf;
    s32 n, row, lines;
    if (cv == 0 || CANVAS_BUF(cv) == 0 || CANVAS_WIDTH(cv) != 256) return 0;
    buf = CANVAS_BUF(cv);
    n = (s32)(CANVAS_SIZE(cv) >> 2);
    while (n > 0 && GR32(buf + 4 * (u32)(n - 1)) == 0) n--;
    if (n == 0) return 0;
    row = (((n - 1) * 4) >> 6) - 8; /* glyphs end between a line's row 9 and the next one's row 7 */
    for (lines = 1; row >= LINE; row -= LINE) lines++;
    return lines;
}

/* Number of empty lines at the top of a canvas. The text's second part starts with one. */
static s32 dual_canvas_lead(u32 cv)
{
    u32 buf;
    s32 n, i, row, lines;
    if (cv == 0 || CANVAS_BUF(cv) == 0 || CANVAS_WIDTH(cv) != 256) return 0;
    buf = CANVAS_BUF(cv);
    n = (s32)(CANVAS_SIZE(cv) >> 2);
    for (i = 0; i < n && GR32(buf + 4 * (u32)i) == 0; i++) {
    }
    if (i == n) return 0;
    row = (i * 4) >> 6;
    for (lines = 0; row >= LINE; row -= LINE) lines++;
    return lines;
}

static u32 dual_canvas(BOOL hist, s32 which) /* 0 chapter, 1 title, 2 and 3 the two text parts */
{
    static const u8 campSlot[4] = {9, 11, 8, 10};
    static const u8 histObj[4] = {0, 2, 1, 3};
    u32 obj;
    if (!hist) return CAMP_CANVAS(CAMP(), campSlot[which]);
    obj = TM_OBJ(TM(), histObj[which]);
    return obj == 0 ? 0 : GR32(obj + 4);
}

/* The text line at which the second part's canvas starts, so that one empty line separates the
 * parts, or -1 if there is no second part. The game has a fixed line for each node. */
static s32 dual_second_part(BOOL hist)
{
    u32 tm = TM();
    u32 node = NODE(tm, TM_CUR_NODE(tm));
    s32 page = TM_TITLE_PAGE(tm);
    if (page < 0 || page > 2 || NODE_MSG(node, page * 2 + 1) == 0) return -1;
    page = dual_canvas_lines(dual_canvas(hist, 2)) + 1 - dual_canvas_lead(dual_canvas(hist, 3));
    return page < 0 ? 0 : page;
}

static s32 dual_panel_want(BOOL hist)
{
    s32 second = dual_second_part(hist);
    s32 lines = second >= 0 ? second + dual_canvas_lines(dual_canvas(hist, 3)) : dual_canvas_lines(dual_canvas(hist, 2));
    if (lines < PANEL_MIN_LINES) lines = PANEL_MIN_LINES;
    if (lines > 8) lines = 8;
    return PANEL_EDGE + PANEL_HEAD + lines * LINE + PANEL_FOOT;
}

static s32 dual_panel_top(void) { return BOTTOM - dual_panel; }

BOOL TvChron_CanvasShift(u32 canvas, s32 *dx, s32 *dy)
{
    BOOL hist = dual_hist_up();
    s32 head, i;
    if (dual_info_list_on()) {
        u32 list = TM_INFOLIST(TM());
        for (i = 0; i < 7; i++) {
            u32 row = INFO_ROW(list, i);
            if (row != 0 && canvas == GR32(row)) {
                *dx = INFO_DX;
                *dy = INFO_DY;
                return TRUE;
            }
        }
    }
    if (!hist && !dual_camp_up()) return FALSE;
    for (i = 0; i < 4; i++)
        if (canvas == dual_canvas(hist, i)) break;
    if (i == 4) return FALSE;
    head = dual_panel_top() + PANEL_EDGE;
    if (i == 0) { /* at (64, 11) on the DS, in the plate at (64, 8) */
        *dx = PLATE_X - 64;
        *dy = head - 8;
    } else if (i == 1) { /* at (64, 33) on the DS, in the bar at (35, 30) */
        *dx = TITLE_X - 35;
        *dy = head - 30;
    } else if (i == 2) { /* at (23, 60) on the DS */
        *dx = TEXT_X - 23;
        *dy = head + PANEL_HEAD - 60;
    } else { /* below the first part */
        s32 second = dual_second_part(hist);
        *dx = TEXT_X - 23;
        *dy = head + PANEL_HEAD + (second > 0 ? second : 0) * LINE - (CANVAS_TRANS_Y(canvas) >> 12);
    }
    return TRUE;
}

/* ---- drawing ---- */

/* Draws a quad of this file with the game's quad function. The data goes on the game's stack. */
static void dual_quad(Cpu *c, const s16 *q)
{
    u32 sp = c->r[13], at = (sp - 0x20) & ~7u;
    int i;
    for (i = 0; i < 10; i++) GW16(at + 2 * (u32)i, (u16)q[i]);
    c->r[13] = at;
    tv_call(c, FN_QUAD, at);
    c->r[13] = sp;
}

/* Draws parchment across the tv screen from y, with texture rows v0 to v0 + rows, or with
 * `turned` the last row first. The texture is 128 x 192, with the torn left edge in its first
 * 64 columns. */
static void dual_parchment(Cpu *c, BOOL hist, s32 y, s32 v0, s32 rows, BOOL turned)
{
    u32 tmpl = hist ? 0x02142BF0u : 0x02140D4Cu;
    s16 d[10];
    s32 x;
    int i;
    if (rows <= 0) return;
    for (i = 0; i < 10; i++) d[i] = (s16)GR16(tmpl + 2 * (u32)i);
    GW32(REG_G3_POLYGON_ATTR, 0x1F00C0);
    tv_call(c, FN_TEXTURE, hist ? 4 : 0x1E);
    if (hist) GW32(REG_G3_COLOR, 0x7FFF);
    d[Q_Y / 2] = (s16)v0;
    d[Q_H / 2] = (s16)(turned ? -rows : rows);
    d[Q_W / 2] = 64;
    d[Q_V / 2] = (s16)y;
    d[Q_SUB_W / 2] = 64;
    d[Q_SUB_H / 2] = (s16)rows;
    for (x = LEFT; x < RIGHT; x += 64) {
        d[Q_X / 2] = (s16)(x == LEFT ? 0 : 64);
        d[Q_U / 2] = (s16)x;
        dual_quad(c, d);
    }
}

static void dual_set_uv(u32 q, s32 u, s32 v)
{
    GW16(q + Q_U, (u32)u);
    GW16(q + Q_V, (u32)v);
}

/* Whether a quad is off the tv screen or reaches into the panel. */
static BOOL dual_off(u32 q)
{
    s32 u = GRS16(q + Q_U), v = GRS16(q + Q_V);
    return u + GRS16(q + Q_SUB_W) <= LEFT || u >= RIGHT || v + GRS16(q + Q_SUB_H) > dual_limit;
}

static BOOL dual_top_on(void) { return dual_draw == DRAW_HIST_TOP || dual_draw == DRAW_CAMP_TOP; }
static BOOL dual_chart_on(void) { return dual_draw == DRAW_HIST_CHART || dual_draw == DRAW_CAMP_CHART; }

/* ---- the top screen's part, the panel ---- */

/* The panel's parchment, in place of the DS frame, with its torn edge at the top. */
static void dual_panel_parchment(Cpu *c)
{
    dual_parchment(c, dual_draw == DRAW_HIST_TOP, dual_panel_top(), 192 - dual_panel, dual_panel, TRUE);
}

static u32 dual_hist_opening(Cpu *c) /* 0x020A2534: the other list draws the window */
{
    (void)c;
    return dual_draw == DRAW_HIST_TOP ? 0x020A2554u : 0;
}

static u32 dual_hist_frame(Cpu *c) /* 0x0209ED58: the DS frame */
{
    if (dual_draw != DRAW_HIST_TOP) return 0;
    dual_panel_parchment(c);
    return 0x0209EDB0u;
}

static u32 dual_camp_panel(Cpu *c) /* 0x0208B110: draws the parchment before the panel */
{
    u32 r0 = c->r[0];
    if (dual_draw != DRAW_CAMP_TOP) return 0;
    dual_panel_parchment(c);
    c->r[0] = r0; /* the argument of the patched call */
    return 0;
}

static u32 dual_camp_frame(Cpu *c) /* 0x0208B110: skips the DS frame */
{
    (void)c;
    return dual_draw == DRAW_CAMP_TOP ? 0x0208B13Cu : 0;
}

static u32 dual_plate(Cpu *c) /* the chapter plate */
{
    if (dual_top_on()) dual_set_uv(c->r[0], PLATE_X, dual_panel_top() + PANEL_EDGE);
    return 0;
}

static u32 dual_bar(Cpu *c) /* the title bar, drawn as two halves (r5) */
{
    u32 q = c->r[0];
    s32 i = (s32)c->r[5];
    if (!dual_top_on()) return 0;
    GW16(q + Q_X, 0);
    GW16(q + Q_Y, 0);
    GW16(q + Q_W, (u32)(i == 0 ? 94 : -94));
    GW16(q + Q_H, 32);
    dual_set_uv(q, TITLE_X + i * 94, dual_panel_top() + PANEL_EDGE);
    GW16(q + Q_Z, dual_draw == DRAW_HIST_TOP ? 103 : 51);
    GW16(q + Q_SUB_W, 94);
    GW16(q + Q_SUB_H, 32);
    return 0;
}

static u32 dual_mark(Cpu *c) /* a finished quest's mark, in the bottom right corner */
{
    u32 q = c->r[0];
    if (dual_top_on()) dual_set_uv(q, RIGHT - GRS16(q + Q_SUB_W) - 4, BOTTOM - GRS16(q + Q_SUB_H) - 2);
    return 0;
}

void TvChron_CampTop(void)
{
    if (!dual_camp_up()) return;
    dual_draw = DRAW_CAMP_TOP;
    tv_call0(&rt_cpu9, 0x0208B110u);
    dual_draw = DRAW_NONE;
}

void TvChron_HistTop(void)
{
    if (!dual_hist_up()) return;
    dual_draw = DRAW_HIST_TOP;
    tv_call0(&rt_cpu9, 0x020A2534u);
    dual_draw = DRAW_NONE;
}

/* ---- the bottom screen's part, the chart ---- */

/* In place of the DS frame: updates the panel's height and how far up the chart moves for the
 * pointer's row, and draws the parchment down to the panel. The parchment is turned over, so that
 * its torn edge is along the top. */
static void dual_chart_frame(Cpu *c, BOOL hist)
{
    s32 top, k;
    dual_panel = dual_toward(dual_panel, dual_panel_want(hist));
    top = dual_panel_top();
    k = TM_TOUCH_Y(TM()) + ROW_CLEAR - top;
    dual_shift = dual_toward(dual_shift, k > 0 ? k : 0);
    dual_limit = top + OVERLAP;
    k = top - TOP;
    dual_parchment(c, hist, TOP, k < 192 ? 192 - k : 0, k < 192 ? k : 192, TRUE);
    dual_parchment(c, hist, TOP + 192, 0, k - 192, FALSE);
}

static u32 dual_hist_chart_frame(Cpu *c) /* 0x0209EDC8: the DS frame */
{
    if (dual_draw != DRAW_HIST_CHART) return 0;
    dual_chart_frame(c, TRUE);
    return 0x0209EE20u;
}

static u32 dual_camp_chart_frame(Cpu *c) /* 0x0208B144: the DS frame */
{
    if (dual_draw != DRAW_CAMP_CHART) return 0;
    dual_chart_frame(c, FALSE);
    return 0x0208B164u;
}

/* Moves the chart up. Its position is in one register, x in the low half and y in the high half. */
static void dual_chart_pos(Cpu *c, int r)
{
    s32 y = TM_CHART_Y(TM()) - dual_shift;
    c->r[r] = (c->r[r] & 0xFFFFu) | (u32)(u16)y << 16;
}

static u32 dual_hist_chart_pos(Cpu *c)
{
    if (dual_draw == DRAW_HIST_CHART) dual_chart_pos(c, 1);
    return 0;
}

static u32 dual_camp_chart_pos(Cpu *c)
{
    if (dual_draw == DRAW_CAMP_CHART) dual_chart_pos(c, 0);
    return 0;
}

/* Historia's opening and closing windows (list C-alt), over the whole tv screen */
static u32 dual_hist_window(Cpu *c, u32 next)
{
    u32 arg = c->r[0];
    if (dual_draw != DRAW_HIST_CHART) return 0;
    Tv_PushFullScreen();
    tv_call(c, 0x0209F010u, arg);
    Tv_Pop();
    return next;
}

static u32 dual_hist_open(Cpu *c) { return dual_hist_window(c, 0x020A2594u); }
static u32 dual_hist_close(Cpu *c) { return dual_hist_window(c, 0x020A25C0u); }

static u32 dual_pointer(Cpu *c) /* the pointer moves up with the chart */
{
    u32 q = c->r[0];
    if (dual_chart_on()) GW16(q + Q_V, (u32)(TM_TOUCH_Y(TM()) - dual_shift));
    return 0;
}

/* The plates beside the back button: Y (the text's next page) and, in Historia, A. */
static u32 dual_plate_a(Cpu *c)
{
    if (dual_chart_on()) {
        c->r[1] = (u32)(RIGHT + 16);
        c->r[2] = (u32)(RIGHT - 86);
        c->r[3] = (u32)(TOP + 21);
    }
    return 0;
}

static u32 dual_plate_y(Cpu *c)
{
    if (dual_chart_on()) {
        c->r[1] = (u32)(RIGHT + 16);
        c->r[2] = (u32)(RIGHT - 108);
        c->r[3] = (u32)(TOP + 3);
    }
    return 0;
}

/* The scroll arrows, at y 80 on the DS: at the tv's left and right edges, halfway between the
 * counter and the panel. */
static u32 dual_arrows(Cpu *c, u32 fn, u32 next)
{
    u32 right = c->r[0], left = c->r[1];
    s32 k;
    if (!dual_chart_on()) return 0;
    k = ((TOP + 36 + dual_panel_top()) >> 1) - 87;
    Tv_Push(LEFT, k);
    tv_call(c, fn, 0, left);
    Tv_Pop();
    Tv_Push(RIGHT - 256, k);
    tv_call(c, fn, right, 0);
    Tv_Pop();
    return next;
}

static u32 dual_hist_arrows(Cpu *c) { return dual_arrows(c, 0x020A1564u, 0x0209F824u); }
static u32 dual_camp_arrows(Cpu *c) { return dual_arrows(c, 0x0208C250u, 0x0208B500u); }

static u32 dual_back(Cpu *c) /* the back button, in the top right corner */
{
    u32 q = c->r[0];
    if (dual_chart_on()) dual_set_uv(q, RIGHT - GRS16(q + Q_SUB_W) - 2, TOP + 2);
    return 0;
}

static u32 dual_counter(Cpu *c) /* the counter, in the top left corner; at (0, 155) on the DS */
{
    if (dual_chart_on()) dual_set_uv(c->r[0], LEFT, TOP);
    return 0;
}

static u32 dual_digit(Cpu *c)
{
    u32 q = c->r[0];
    if (dual_chart_on()) dual_set_uv(q, GRS16(q + Q_U) + LEFT, GRS16(q + Q_V) + TOP - 155);
    return 0;
}

/* The nodes' loop: the first and the end column are locals of the game's function. Sets them to
 * every column that reaches the tv screen. */
static u32 dual_columns(Cpu *c)
{
    u32 tm = TM(), sp = c->r[13];
    s32 x = TM_SCROLL(tm), first, end;
    if (!dual_chart_on()) return 0;
    first = (x <= 0 ? -x / 40 : 0) - 2;
    if (first < 0) first = 0;
    end = first + 11;
    if (end >= TM_LAST_COL(tm)) end = TM_LAST_COL(tm) + 1;
    GW32(sp + 0x20, (u32)first);
    GW32(sp + 0x18, (u32)end);
    return 0;
}

/* Skips a node's quad (its mark, frame, bend or link) if it is off the tv screen or in the panel.
 * The game's own culling, to the DS screen, is skipped by the DUAL_PASS patches. */
static u32 dual_cull(Cpu *c, u32 next)
{
    return dual_chart_on() && dual_off(c->r[0]) ? next : 0;
}

#define DUAL_PASS(name, next) \
    static u32 name(Cpu *c) { (void)c; return dual_chart_on() ? (next) : 0; }
#define DUAL_CULL(name, next) \
    static u32 name(Cpu *c) { return dual_cull(c, next); }

/* Historia's chart (0x0209F684) and its links (0x020A00EC) */
DUAL_PASS(dual_hp1, 0x0209FCB4u)
DUAL_PASS(dual_hp2, 0x0209FD24u)
DUAL_PASS(dual_hp3, 0x0209FD94u)
DUAL_PASS(dual_hp4, 0x0209FDF4u)
DUAL_PASS(dual_hp5, 0x0209FE44u)
DUAL_PASS(dual_hp8, 0x0209FE90u)
DUAL_PASS(dual_hp9, 0x0209FEDCu)
DUAL_PASS(dual_hp10, 0x0209FF54u)
DUAL_PASS(dual_hp11, 0x0209FF90u)
DUAL_PASS(dual_hp12, 0x0209FFCCu)
DUAL_PASS(dual_hp13, 0x020A0014u)
DUAL_PASS(dual_hl0, 0x020A01FCu)
DUAL_PASS(dual_hl1, 0x020A028Cu)
DUAL_PASS(dual_hl2, 0x020A031Cu)
DUAL_CULL(dual_hc_mark, 0x0209FC4Cu)
DUAL_CULL(dual_hc_node, 0x020A0024u)
DUAL_CULL(dual_hc_l0, 0x020A0204u)
DUAL_CULL(dual_hc_l1, 0x020A0294u)
DUAL_CULL(dual_hc_l2, 0x020A0324u)
/* the camp's (0x0208B398) and its links (0x0208BDA0) */
DUAL_PASS(dual_cp1, 0x0208B98Cu)
DUAL_PASS(dual_cp2, 0x0208B9ECu)
DUAL_PASS(dual_cp3, 0x0208BA44u)
DUAL_PASS(dual_cp4, 0x0208BA9Cu)
DUAL_PASS(dual_cp5, 0x0208BAECu)
DUAL_PASS(dual_cp8, 0x0208BB38u)
DUAL_PASS(dual_cp9, 0x0208BB84u)
DUAL_PASS(dual_cp10, 0x0208BBFCu)
DUAL_PASS(dual_cp11, 0x0208BC38u)
DUAL_PASS(dual_cp12, 0x0208BC58u)
DUAL_PASS(dual_cp13, 0x0208BCC8u)
DUAL_PASS(dual_cl0, 0x0208BEB0u)
DUAL_PASS(dual_cl1, 0x0208BF40u)
DUAL_PASS(dual_cl2, 0x0208BFD0u)
DUAL_CULL(dual_cc_mark, 0x0208B924u)
DUAL_CULL(dual_cc_node, 0x0208BCD8u)
DUAL_CULL(dual_cc_l0, 0x0208BEB8u)
DUAL_CULL(dual_cc_l1, 0x0208BF48u)
DUAL_CULL(dual_cc_l2, 0x0208BFD8u)

void TvChron_CampBottom(void)
{
    if (!dual_camp_up()) return;
    dual_draw = DRAW_CAMP_CHART;
    tv_call0(&rt_cpu9, 0x0208B144u);
    dual_draw = DRAW_NONE;
}

/* Historia's part of list C-alt (0x020A2574): the windows and the chart. */
void TvChron_HistBottom(void)
{
    dual_draw = DRAW_HIST_CHART;
    tv_call0(&rt_cpu9, 0x020A2574u);
    dual_draw = DRAW_NONE;
}

const TvHook tv_hooks_dual[] = {
    {0x02108214, dual_apply_active, 0},
    {0x0209E688, dual_info_rows, 0},
    TV_HOOKS_END,
};

const TvHook tv_patches_dual[] = {
    /* Historia's description (list C) */
    {0x020A2550, dual_hist_opening, 0},
    {0x0209EDAC, dual_hist_frame, 0},
    {0x020A1080, dual_plate, 0},
    {0x020A1194, dual_bar, 0},
    {0x020A1210, dual_mark, 0},
    /* the camp's description */
    {0x0208B134, dual_camp_panel, 0},
    {0x0208B138, dual_camp_frame, 0},
    {0x0208C4CC, dual_plate, 0},
    {0x0208C5E0, dual_bar, 0},
    {0x0208C65C, dual_mark, 0},
    /* Historia's chart (list C-alt) */
    {0x020A2590, dual_hist_open, 0},
    {0x020A25BC, dual_hist_close, 0},
    {0x0209EE1C, dual_hist_chart_frame, 0},
    {0x0209EE4C, dual_hist_chart_pos, 0},
    {0x0209F780, dual_pointer, 0},
    {0x0209F79C, dual_plate_a, 0},
    {0x0209F7B4, dual_plate_y, 0},
    {0x0209F820, dual_hist_arrows, 0},
    {0x0209F870, dual_back, 0},
    {0x0209F8C8, dual_counter, 0},
    {0x0209F918, dual_digit, 0},
    {0x0209F958, dual_digit, 0},
    {0x0209F9A0, dual_digit, 0},
    {0x0209F9FC, dual_digit, 0},
    {0x0209FA50, dual_digit, 0},
    {0x0209FAA8, dual_digit, 0},
    {0x0209FAF0, dual_columns, 0},
    {0x0209FC48, dual_hc_mark, 0},
    {0x0209FCA4, dual_hp1, 0},
    {0x0209FD14, dual_hp2, 0},
    {0x0209FD84, dual_hp3, 0},
    {0x0209FDE4, dual_hp4, 0},
    {0x0209FE34, dual_hp5, 0},
    {0x0209FE80, dual_hp8, 0},
    {0x0209FECC, dual_hp9, 0},
    {0x0209FF44, dual_hp10, 0},
    {0x0209FF80, dual_hp11, 0},
    {0x0209FFBC, dual_hp12, 0},
    {0x020A0004, dual_hp13, 0},
    {0x020A0020, dual_hc_node, 0},
    {0x020A01D4, dual_hl0, 0},
    {0x020A0200, dual_hc_l0, 0},
    {0x020A0264, dual_hl1, 0},
    {0x020A0290, dual_hc_l1, 0},
    {0x020A02F4, dual_hl2, 0},
    {0x020A0320, dual_hc_l2, 0},
    /* the camp's chart */
    {0x0208B160, dual_camp_chart_frame, 0},
    {0x0208B18C, dual_camp_chart_pos, 0},
    {0x0208B484, dual_pointer, 0},
    {0x0208B49C, dual_plate_y, 0},
    {0x0208B4FC, dual_camp_arrows, 0},
    {0x0208B54C, dual_back, 0},
    {0x0208B5A4, dual_counter, 0},
    {0x0208B5F4, dual_digit, 0},
    {0x0208B634, dual_digit, 0},
    {0x0208B67C, dual_digit, 0},
    {0x0208B6D8, dual_digit, 0},
    {0x0208B72C, dual_digit, 0},
    {0x0208B784, dual_digit, 0},
    {0x0208B7CC, dual_columns, 0},
    {0x0208B920, dual_cc_mark, 0},
    {0x0208B97C, dual_cp1, 0},
    {0x0208B9DC, dual_cp2, 0},
    {0x0208BA34, dual_cp3, 0},
    {0x0208BA8C, dual_cp4, 0},
    {0x0208BADC, dual_cp5, 0},
    {0x0208BB28, dual_cp8, 0},
    {0x0208BB74, dual_cp9, 0},
    {0x0208BBEC, dual_cp10, 0},
    {0x0208BC28, dual_cp11, 0},
    {0x0208BC48, dual_cp12, 0},
    {0x0208BCB8, dual_cp13, 0},
    {0x0208BCD4, dual_cc_node, 0},
    {0x0208BE88, dual_cl0, 0},
    {0x0208BEB4, dual_cc_l0, 0},
    {0x0208BF18, dual_cl1, 0},
    {0x0208BF44, dual_cc_l1, 0},
    {0x0208BFA8, dual_cl2, 0},
    {0x0208BFD4, dual_cc_l2, 0},
    TV_HOOKS_END,
};

void tv_reset_dual(void)
{
    DualVec zero = {0, 0, 0};
    dual_top = dual_bottom = dual_game = zero;
    dual_haveTop = dual_haveBottom = FALSE;
    dual_blend = 0;
    dual_panning = 0;
    dual_emote = dual_emoteKeep = 0;
    dual_stair = FALSE;
    dual_shot = 0;
    dual_shotFrames = 0;
    dual_shotPan = FALSE;
    dual_world = TV_DUAL_WORLD_NONE;
    dual_close = FALSE;
    dual_screenDy = 0;
    dual_gameCam = 0;
    dual_eyeCam = 0;
    dual_wasOn = FALSE;
    dual_opening = FALSE;
    dual_openDy = 0;
    dual_openWait = 0;
    dual_openLast = 0;
    dual_openMoved = FALSE;
    dual_openStall = 0;
    dual_openView = FALSE;
    dual_pan = -1;
    dual_panel = 0;
    dual_shift = 0;
    dual_limit = 0;
    dual_draw = DRAW_NONE;
}
