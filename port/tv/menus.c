/*
 * The camp menu, save / load, the shop and the battle result.
 *
 * All are dual 3D: the DS screens draw on alternate frames, and both are shown in one tv frame. The
 * game's draw tasks still run. Each group of what they draw is moved with the geometry engine's
 * matrix (Tv_Push) or drawn with changed arguments, and its text follows (*_CanvasShift).
 *
 * Hooks on shared drawing helpers check the return address and leave other callers alone.
 */
#include "tv_parts.h"
#include "tv_screens.h"

/* The main loop's work area: nonzero while both DS screens draw 3D on alternate frames. */
#define MN_DUAL_3D() (GR32(0x0216280Cu + 0x58) != 0)

#define MN_HIDE_Y 1024 /* moves a group below the tv screen, out of sight */

#define REG_POLYGON_ATTR 0x040004A4u

/* TRUE if the hooked helper was called from the draw task at [lo, hi). */
static BOOL mn_from(Cpu *c, u32 lo, u32 hi)
{
    u32 lr = c->r[14] & ~1u;
    return lr >= lo && lr < hi;
}

static void mn_w16(u32 a, s32 v) { GW16(a, (u32)v & 0xFFFF); }

typedef struct MnOff {
    s16 x, y;
} MnOff;

static void mn_push(MnOff o) { Tv_Push(o.x, o.y); }

/* ======================================================================================
 * The camp menu, pages 0-5. Page 6, the White Chronicle, is in dual.c.
 *
 * Draw tasks: 0x02083078 (top screen, list C), 0x02083580 (bottom, list C-alt). On the tv
 * screen:
 * - top page: the header, the six buttons, the help and quest boxes under them, the party and
 *   gold at the right edge
 * - other pages: the bottom screen's panels at the left, the top screen's stats and help beside
 *   or under them, no header
 * - the top screen's background covers everything; the bottom screen's background, strips and
 *   side cursor are not drawn. The close button is in the top right corner.
 * ====================================================================================== */

#define CAMP_TOP 0x02083078u
#define CAMP_TOP_END 0x02083580u
#define CAMP_BOTTOM 0x02083580u
#define CAMP_BOTTOM_END 0x0208480Cu

static u32 mn_camp(void) { return GR32(0x0216010Cu); }
static u32 mn_campPage(void) { return GR8(mn_camp() + 0x3F); }

/* The page's state byte. The equipment page keeps it at 0x0E of its work, the others at 0. */
static s32 mn_campState(void)
{
    u32 pw = GR32(mn_camp() + 0x44);
    if (!pw) return 0;
    return mn_campPage() == 2 ? (s32)GR8(pw + 0x0E) : (s32)GR8(pw);
}

typedef struct MnCampLayout {
    MnOff head;  /* the header and the top strip */
    MnOff quest; /* the quest box, text slot 10 */
    MnOff help;  /* the help box, text slots 8 and 9 */
    MnOff stats; /* the member's stats (top screen) */
    MnOff face;  /* the member's portrait */
    MnOff list;  /* the bottom screen's panels, text slots 0-7 */
    MnOff ok;    /* OK / Use / Remove */
    s16 infoDy;  /* moves the item or skill box from its place in the list */
    BOOL helpHead; /* show the help box's heading bar and text slot 9 */
} MnCampLayout;

static const MnOff mn_campHide = {0, MN_HIDE_Y};
static const MnOff mn_campClose = {28, -20}; /* close button: tv (292, 6) */
static const MnOff mn_campGold = {32, 99};   /* gold plate: tv (231, 223) */

#define MN_CAMP_NARROW 14 /* how much narrower the top page's help and quest boxes are */
#define MN_CAMP_LONG 6    /* how far left the Spanish help text starts, to fit the narrower box */
#define MN_CAMP_WIDEN 64  /* extends the header's bars to the tv screen's right edge */

static void mn_campLayout(MnCampLayout *l)
{
    static const MnOff listDs = {-24, -22}; /* bottom (0, 27) -> tv (8, 29) */
    static const MnOff okDs = {-129, 19};   /* OK under the party list */
    u32 page = mn_campPage();
    s32 state = mn_campState();
    MnOff list = listDs, ok = okDs;

    l->head = l->quest = l->help = l->stats = l->face = mn_campHide;
    l->infoDy = 0;
    l->helpHead = TRUE;
    if (page == 0) {
        l->head.x = -32, l->head.y = -24;   /* from the tv's top left corner */
        l->quest.x = -32, l->quest.y = 110; /* flush with the left edge, at the bottom */
        l->help.x = -34, l->help.y = -21;
        l->list.x = l->list.y = 0;
        l->ok = l->list;
        return;
    }
    switch (page) {
    case 1: /* items: the list or the party at the left, help under it */
        l->help.x = -32, l->help.y = 25;
        ok.x = -30, ok.y = -5;
        l->infoDy = -8;
        break;
    case 2:
        if (state >= 8) { /* the item list at the top left, the stats and help under it */
            list.y = -31;
            l->stats.x = -32, l->stats.y = 52;
            l->help.x = -32, l->help.y = 33;
            l->helpHead = FALSE; /* the list already highlights the item */
            l->face.x = 30, l->face.y = 46;
            ok.x = -29, ok.y = -152; /* at the top, right of the list */
            break;
        }
        if (state >= 4) { /* the slots at the top left, the stats and help under them */
            list.y = -42;
            ok.x = -29, ok.y = -152;
            l->stats.x = -32, l->stats.y = 26;
            l->help.x = -32, l->help.y = 27;
            l->face.x = 30, l->face.y = 46;
            break;
        }
        /* states 0-3, choosing the member, look the same as on pages 3 and 5 */
    case 3:
    case 5:
        if (page == 3 && state >= 7) { /* choosing a skill's target, as on the items page */
            l->help.x = -32, l->help.y = 25;
            ok.x = -30, ok.y = -5;
            l->infoDy = -8;
            break;
        }
        if (page != 2 && state >= 4) { /* the skill list at the left, help under it */
            list.y = -31;
            ok.x = -30, ok.y = -24;
            l->help.x = -32, l->help.y = 29;
            l->face.x = 30, l->face.y = 26;
            break;
        }
        /* the party at the left, the member's stats at the right, the portrait under them */
        list.y = -42;
        ok.y = -1;
        l->stats.x = 112, l->stats.y = -66;
        l->face.x = 36, l->face.y = 88;
        break;
    case 4: /* the party page: the bottom screen's layout in the middle */
        list.x = 0, list.y = -10;
        ok = list;
        break;
    }
    l->list = list;
    l->ok = ok;
}

BOOL TvCamp_On(void)
{
    u32 w = mn_camp();
    return w != 0 && MN_DUAL_3D() && GR8(w + 0x3F) < 6;
}

BOOL TvCamp_CanvasShift(u32 canvas, s32 *dx, s32 *dy)
{
    MnCampLayout l;
    MnOff o;
    u32 w = mn_camp();
    int i;
    if (!TvCamp_On()) return FALSE;
    for (i = 0; i < 12; i++)
        if (canvas == GR32(w + 0x70 + 0x50 * (u32)i)) break; /* the text slots */
    if (i == 12) return FALSE;
    mn_campLayout(&l);
    /* slot 11, the member's name, is not shown */
    o = i < 8 ? l.list : i == 8 || (i == 9 && l.helpHead) ? l.help : i == 10 ? l.quest : mn_campHide;
    *dx = o.x;
    *dy = o.y;
    if (TV_SPANISH() && mn_campPage() == 0 && (i == 8 || i == 9)) *dx -= MN_CAMP_LONG;
    return TRUE;
}

BOOL TvCamp_FaceShift(s32 *dx, s32 *dy)
{
    MnCampLayout l;
    if (!TvCamp_On()) return FALSE;
    mn_campLayout(&l);
    *dx = l.face.x;
    *dy = l.face.y;
    return TRUE;
}

/* ---- the top screen (0x02083078) ---- */

static u32 mn_campTop(Cpu *c)
{
    u32 page = mn_campPage();
    if (page >= 7) return 0;
    if (page == 6) {
        TvChron_CampTop();
        return tv_return(c, 0);
    }
    if (!TvCamp_On()) return tv_return(c, 0);
    return 0;
}

/* The top strip moves with the header and spans the tv screen. */
static u32 mn_campStrip(Cpu *c)
{
    MnCampLayout l;
    u32 q = c->r[13] + 4;
    mn_campLayout(&l);
    mn_w16(q + 0x10, Tv_Width());
    mn_w16(q + 0x0A, GRS16(q + 0x0A) + l.head.x);
    mn_w16(q + 0x0C, GRS16(q + 0x0C) + l.head.y);
    return 0;
}

/* The background (0x02084A70) is a list of quads. Only the top screen's is drawn, with its flat
 * quads stretched. Its tile is recorded once and repeated every 42x44 out to the edges. */
#define MN_TILE_DX 42
#define MN_TILE_DY 44

static int mn_bgOn, mn_bgTile;
static u16 mn_tileQuad[10];
static u32 mn_tileAlpha, mn_tileTex;

static s32 mn_div(s32 n, s32 d) { return n < 0 ? 0 : (n / d) & 0xFFFF; }

static u32 mn_campBg(Cpu *c)
{
    s32 mx = TV_MARGIN_X, my = TV_MARGIN_Y, x0, y0, x, y;
    u32 sp;
    int i;
    if (mn_from(c, CAMP_BOTTOM, CAMP_BOTTOM_END)) return tv_return(c, 0);
    if (!mn_from(c, CAMP_TOP, CAMP_TOP_END)) return 0;
    mn_bgOn = 1;
    mn_bgTile = 0;
    tv_call_orig(c, 0x02084A70u, c->r[0]);
    mn_bgOn = 0;
    if (mn_bgTile) {
        GW32(REG_POLYGON_ATTR, mn_tileAlpha << 16 | 0xC0);
        tv_call(c, 0x020A3BBCu, mn_tileTex);
        x0 = (s16)mn_tileQuad[5];
        y0 = (s16)mn_tileQuad[6];
        while (x0 > -mx) x0 -= MN_TILE_DX;
        while (y0 > -my) y0 -= MN_TILE_DY;
        sp = c->r[13] - 0x20;
        c->r[13] = sp;
        for (y = y0; y < 192 + my; y += MN_TILE_DY)
            for (x = x0; x < 256 + mx; x += MN_TILE_DX) {
                for (i = 0; i < 10; i++) GW16(sp + 2 * (u32)i, mn_tileQuad[i]);
                mn_w16(sp + 0x0A, x);
                mn_w16(sp + 0x0C, y);
                tv_call(c, 0x021098ACu, sp);
            }
        c->r[13] = sp + 0x20;
    }
    return tv_return(c, 0);
}

/* Hooked where the game draws one quad: r6 is the list entry, the quad is at sp. */
static u32 mn_campBgQuad(Cpu *c)
{
    u32 s = c->r[6], q = c->r[13];
    s32 w, h, dw, dh;
    int i;
    if (!mn_bgOn) return 0;
    if (GRS16(s + 0x10) + ((s32)GR32(s + 0x1C) >> 12) < 256) {
        if (!mn_bgTile) {
            for (i = 0; i < 10; i++) mn_tileQuad[i] = (u16)GR16(q + 2 * (u32)i);
            mn_tileAlpha = GR8(s + 0x26);
            mn_tileTex = GR8(s + 3);
            mn_bgTile = 1;
        }
        return 0x02084B3Cu; /* skip it; mn_campBg draws the tiles */
    }
    w = GRS16(q + 6), h = GRS16(q + 8), dw = GRS16(q + 0x10), dh = GRS16(q + 0x12);
    if (dw > 0 && dh > 0) {
        mn_w16(q + 6, mn_div(w * Tv_Width(), dw));
        mn_w16(q + 8, mn_div(h * Tv_Height(), dh));
        mn_w16(q + 0x0A, -TV_MARGIN_X);
        mn_w16(q + 0x0C, -TV_MARGIN_Y);
        mn_w16(q + 0x10, Tv_Width());
        mn_w16(q + 0x12, Tv_Height());
    }
    return 0;
}

/* The header (0x0208C8B8). Its two long bars are extended to the tv screen's right edge. */
static int mn_widen;

static u32 mn_campHeader(Cpu *c)
{
    MnCampLayout l;
    if (!mn_from(c, CAMP_TOP, CAMP_TOP_END)) return 0;
    mn_campLayout(&l);
    mn_push(l.head);
    mn_widen = 1;
    tv_call_orig(c, 0x0208C8B8u, c->r[0]);
    mn_widen = 0;
    Tv_Pop();
    return tv_return(c, 0);
}

static u32 mn_campHeaderBar1(Cpu *c)
{
    u32 dw = c->r[13] + 0x38;
    if (mn_widen) mn_w16(dw, GRS16(dw) + MN_CAMP_WIDEN);
    return 0;
}

static u32 mn_campHeaderBar2(Cpu *c)
{
    if (mn_widen) mn_w16(c->r[13] + 0x38, 0xC8 + MN_CAMP_WIDEN);
    return 0;
}

/* The quest box (0x0208CB1C) and the help box (0x0208CBCC). */
static s32 mn_narrow;
static int mn_helpOn, mn_helpHead;

static u32 mn_campQuest(Cpu *c)
{
    MnCampLayout l;
    if (!mn_from(c, CAMP_TOP, CAMP_TOP_END)) return 0;
    mn_campLayout(&l);
    mn_push(l.quest);
    mn_narrow = MN_CAMP_NARROW;
    tv_call_orig(c, 0x0208CB1Cu, c->r[0]);
    mn_narrow = 0;
    Tv_Pop();
    return tv_return(c, 0);
}

static u32 mn_campQuestBox(Cpu *c)
{
    if (mn_narrow) GW32(c->r[13], 0xEF - mn_narrow);
    return 0;
}

static u32 mn_campHelp(Cpu *c)
{
    MnCampLayout l;
    BOOL top = mn_campPage() == 0;
    if (!mn_from(c, CAMP_TOP, CAMP_TOP_END)) return 0;
    mn_campLayout(&l);
    mn_push(l.help);
    mn_helpOn = 1;
    mn_helpHead = top || l.helpHead;
    mn_narrow = top ? MN_CAMP_NARROW : 0;
    tv_call_orig0(c, 0x0208CBCCu);
    mn_helpOn = 0;
    mn_narrow = 0;
    Tv_Pop();
    return tv_return(c, 0);
}

/* The heading's three quads. They are skipped when the heading is hidden; on the top page
 * the bar and its end are narrowed with the box. */
static u32 mn_campHelpHead1(Cpu *c)
{
    return mn_helpOn && !mn_helpHead ? 0x0208CC50u : 0;
}

static u32 mn_campHelpHead2(Cpu *c)
{
    if (mn_helpOn && !mn_helpHead) return 0x0208CC58u;
    if (mn_narrow) mn_w16(c->r[13] + 0x48, GRS16(c->r[13] + 0x48) - mn_narrow);
    return 0;
}

static u32 mn_campHelpHead3(Cpu *c)
{
    if (mn_helpOn && !mn_helpHead) return 0x0208CC60u;
    if (mn_narrow) mn_w16(c->r[13] + 0x2E, GRS16(c->r[13] + 0x2E) - mn_narrow);
    return 0;
}

static u32 mn_campHelpBox(Cpu *c)
{
    if (mn_narrow) GW32(c->r[13], 0xEE - mn_narrow);
    return 0;
}

/* The member's stats (0x0208FA4C). */
static u32 mn_campStats(Cpu *c)
{
    MnCampLayout l;
    if (!mn_from(c, CAMP_TOP, CAMP_TOP_END)) return 0;
    mn_campLayout(&l);
    mn_push(l.stats);
    tv_call_orig(c, 0x0208FA4Cu, c->r[0], c->r[1], c->r[2], c->r[3], tv_arg(c, 4));
    Tv_Pop();
    return tv_return(c, 0);
}

/* ---- the bottom screen (0x02083580) ---- */

static int mn_campBottomOn, mn_campDepth;

static u32 mn_campBottom(Cpu *c)
{
    u32 page = mn_campPage();
    if (page >= 7) return 0;
    if (page == 6) {
        TvChron_CampBottom();
        return tv_return(c, 0);
    }
    if (!TvCamp_On()) return tv_return(c, 0);
    mn_campBottomOn = 1;
    mn_campDepth = 0;
    tv_call_orig0(c, CAMP_BOTTOM);
    for (; mn_campDepth > 0; mn_campDepth--) Tv_Pop(); /* undo mn_campCloseButton's push */
    mn_campBottomOn = 0;
    return tv_return(c, 0);
}

/* The bottom strip and the side cursor are moved out of sight. */
static u32 mn_campBottomStrip(Cpu *c)
{
    (void)c;
    if (mn_campBottomOn) mn_push(mn_campHide);
    return 0;
}

static u32 mn_campBottomStripEnd(Cpu *c)
{
    (void)c;
    if (mn_campBottomOn) Tv_Pop();
    return 0;
}

/* The top page: the buttons under the header, the party in a column at the right edge. */
static u32 mn_campButton(Cpu *c)
{
    s32 i = (s32)c->r[6], j = (s32)c->r[9];
    c->r[1] = (u32)(i * 75 - 27); /* tv (5 + 75i, 47 + 43j) */
    c->r[2] = (u32)(j * 43 + 23);
    return 0;
}

static u32 mn_campMemberPanel(Cpu *c)
{
    c->r[2] = 206; /* tv (238, 51 + 58i) */
    c->r[3] = (u32)((s32)c->r[6] * 58 + 27);
    return 0;
}

static u32 mn_campMember(Cpu *c)
{
    c->r[1] = 206;
    c->r[2] = (u32)((s32)c->r[6] * 58 + 27);
    return 0;
}

static u32 mn_campPartyPanel(Cpu *c)
{
    c->r[2] = 203; /* tv (235, 48), 85x173 */
    c->r[3] = 24;
    GW32(c->r[13], 85);
    GW32(c->r[13] + 4, 173);
    return 0;
}

/* gold (0x0208CEF8) */
static u32 mn_campGoldPlate(Cpu *c)
{
    if (!mn_from(c, CAMP_BOTTOM, CAMP_BOTTOM_END)) return 0;
    mn_push(mn_campGold);
    tv_call_orig(c, 0x0208CEF8u, c->r[0]);
    Tv_Pop();
    return tv_return(c, 0);
}

/* The close button (0x0208CE74). It is drawn before the panels, so on every page but the
 * top one this is also where the list's offset starts to apply. */
static u32 mn_campCloseButton(Cpu *c)
{
    MnCampLayout l;
    if (!mn_from(c, CAMP_BOTTOM, CAMP_BOTTOM_END)) return 0;
    mn_push(mn_campClose);
    tv_call_orig0(c, 0x0208CE74u);
    Tv_Pop();
    if (mn_campPage() != 0) {
        mn_campLayout(&l);
        mn_push(l.list);
        mn_campDepth++;
    }
    return tv_return(c, 0);
}

/* OK / Use / Remove (0x0208DEA4) has its own offset, except on the party page, where it
 * stays with the list. */
static void mn_campOkSwap(BOOL ok)
{
    MnCampLayout l;
    mn_campLayout(&l);
    Tv_Pop();
    mn_push(ok ? l.ok : l.list);
}

static u32 mn_campOk(Cpu *c)
{
    u32 page;
    if (!mn_from(c, CAMP_BOTTOM, CAMP_BOTTOM_END)) return 0;
    page = mn_campPage();
    if (page == 0 || page == 4) return 0;
    mn_campOkSwap(TRUE);
    tv_call_orig(c, 0x0208DEA4u, c->r[0], c->r[1], c->r[2], c->r[3], tv_arg(c, 4), tv_arg(c, 5));
    mn_campOkSwap(FALSE);
    return tv_return(c, 0);
}

/* Moves the item or skill box by the layout's infoDy. */
static u32 mn_campInfo(Cpu *c)
{
    MnCampLayout l;
    mn_campLayout(&l);
    c->r[1] = (u32)((s32)c->r[1] + l.infoDy);
    return 0;
}

/* The equipment page's item list is drawn without its OK button. mn_campEquipOk draws the
 * button afterwards at the OK position, lit under the same conditions as on the other
 * pages. */
static u32 mn_campEquipList(Cpu *c)
{
    c->r[0] = 10;
    return 0;
}

static u32 mn_campEquipOk(Cpu *c)
{
    u32 w = mn_camp();
    u32 flags = GR16(w + 0x5382);
    if (GRS16(w + 0x50D4) < 1) return 0;
    mn_campOkSwap(TRUE);
    tv_call(c, 0x0208DEA4u, 1, 0, 0xC5, 0x89, 0x8E, (flags & 2) || (flags & 4) ? 1 : 0);
    mn_campOkSwap(FALSE);
    return 0;
}

/* ======================================================================================
 * Save / load (0x020CD0B0, the bottom screen's draw task; the top screen draws nothing).
 *
 * The title bar and message bar start at the left edge, the back button is top right, Erase and
 * Yes / No bottom right, the three slots in the middle.
 * ====================================================================================== */

static u32 mn_save(void) { return GR32(0x02160238u); }
static u32 mn_saveNotice(void) { return GR8(GR32(0x02160204u) + 0x14C); }

/* Slot row j: DS y 28 + 48j becomes tv y 42 + 56j. Row 3, the detail row, takes row 1's
 * place. */
static MnOff mn_saveRow(s32 j)
{
    MnOff o;
    if (j == 3) j = 1;
    o.x = 29;
    o.y = (s16)(j * 8 - 10);
    return o;
}

/* An object's offset by its id: 0-9 and 201 belong to the page, 301-311 + 100j to row j. */
static MnOff mn_saveObjOff(u32 id)
{
    static const MnOff none = {0, 0}, title = {-32, -18}, back = {27, -20}, erase = {28, 43},
                       msg = {-32, 0}, yesNo = {32, 33};
    if (id >= 300 && id < 700) return mn_saveRow(id >= 600 ? 3 : id >= 500 ? 2 : id >= 400 ? 1 : 0);
    switch (id) {
    case 1: return back;
    case 2:
    case 3:
    case 4: return erase;
    case 5: return title;
    case 6:
    case 9: return msg;
    case 7:
    case 8: return yesNo;
    }
    return none;
}

BOOL TvSave_On(void) { return mn_save() != 0 && MN_DUAL_3D(); }

BOOL TvSave_CanvasShift(u32 canvas, s32 *dx, s32 *dy)
{
    static const MnOff title = {-32, -18}, msg = {-32, 0}, yesNo = {32, 33};
    u32 w = mn_save();
    MnOff o;
    u32 i;
    if (!TvSave_On() || mn_saveNotice() >= 1) return FALSE; /* a notice's lines stay in the middle */
    for (i = 0; i < 4; i++)
        if (canvas == GR32(w + 0x560 + 0x64 * i)) { /* row i's chapter name */
            o = mn_saveRow((s32)i);
            *dx = o.x;
            *dy = o.y;
            return TRUE;
        }
    for (i = 0; i < 4; i++)
        if (canvas == GR32(w + 0x60 + 0x50 * i)) {
            o = i == 0 ? msg : i == 3 ? title : yesNo;
            *dx = o.x;
            *dy = o.y;
            return TRUE;
        }
    return FALSE;
}

static int mn_savePushed;

static void mn_saveObjPush(u32 o)
{
    mn_push(mn_saveObjOff(GR16(o)));
    mn_savePushed = 1;
}

static u32 mn_saveNoticeObj(Cpu *c)
{
    mn_saveObjPush(c->r[5]);
    return 0;
}

static u32 mn_saveListObj(Cpu *c)
{
    mn_saveObjPush(c->r[9]);
    return 0;
}

/* The background and the dimmer (ids 0 and 201) cover the whole tv screen. */
static void mn_saveFull(u32 o, u32 d)
{
    u32 id = GR16(o);
    if (id != 0 && id != 201) return;
    mn_w16(d + 0x0A, -TV_MARGIN_X);
    mn_w16(d + 0x0C, -TV_MARGIN_Y);
    mn_w16(d + 0x10, Tv_Width());
    mn_w16(d + 0x12, Tv_Height());
}

static u32 mn_saveNoticeFull(Cpu *c)
{
    mn_saveFull(c->r[5], c->r[13] + 0x40);
    return 0;
}

static u32 mn_saveListFull(Cpu *c)
{
    mn_saveFull(c->r[9], c->r[13] + 0x40);
    return 0;
}

static u32 mn_savePop(Cpu *c)
{
    (void)c;
    if (mn_savePushed) Tv_Pop();
    mn_savePushed = 0;
    return 0;
}

/* the rows' text widgets */
static u32 mn_saveWidget(Cpu *c)
{
    mn_push(mn_saveRow((s32)c->r[5]));
    return 0;
}

static u32 mn_saveWidgetEnd(Cpu *c)
{
    (void)c;
    Tv_Pop();
    return 0;
}

/* The rows' levels and play times. The row is found from the y coordinate, 0x20 + 0x30j. */
static u32 mn_saveNumber(Cpu *c)
{
    s32 y = GRS16(c->r[5] + 0x0A), row = 0;
    while (row < 2 && y >= 0x20 + 0x30 * (row + 1)) row++;
    mn_push(mn_saveRow(row));
    mn_savePushed = 1;
    return 0;
}

/* ======================================================================================
 * The battle result: the EXP page (0x0209A548, list C) and the FOUND page (0x0209A8D0, list
 * C-alt).
 *
 * The FOUND window is at the top, shortened to its item rows (two at least), with the three EXP
 * panels under it. The "Result" bars are not drawn. The "seen" notices are at the bottom edge.
 * ====================================================================================== */

static u32 mn_battle(void) { return GR32(0x02160120u); }

/* Sprite group member ids: 1-3 are a page's background, bar and title, 4-69 the EXP panels,
 * 70-153 the FOUND window, 154-156 the notice. */
#define MN_ID_BG 1
#define MN_ID_PANEL 4
#define MN_ID_WINDOW 70
#define MN_ID_NOTICE 154

#define MN_FOUND_DY (-25) /* puts the FOUND window at tv (58, 6) */
#define MN_NOTICE_DY 24   /* puts the notice strip at the bottom edge */
#define MN_ROW_H 19       /* the window has 7 item rows from y 32 */
#define MN_ROWS 7
#define MN_ROW_Y 32

/* EXP panel n: DS y 30 + 56n becomes tv y 97 + 48n. */
static s32 mn_panelDy(s32 n) { return 43 - 8 * n; }

/* How many of the FOUND window's rows are shown: those with an item, at least two. */
static s32 mn_foundRows(void)
{
    u32 b = mn_battle();
    s32 n = (s32)GR16(b + 0x714) - (s32)GR16(b + 0x734);
    return n < 2 ? 2 : n > MN_ROWS ? MN_ROWS : n;
}

BOOL TvResult_On(void)
{
    return mn_battle() != 0 && GR32(0x02160A74u) == 0 && MN_DUAL_3D();
}

BOOL TvResult_CanvasShift(u32 canvas, s32 *dx, s32 *dy)
{
    u32 b = mn_battle(), chr;
    u32 i;
    if (!TvResult_On()) return FALSE;
    if (canvas == GR32(b + 0x79C) || canvas == GR32(b + 0x7A0) || canvas == GR32(b + 0x7A4)) {
        *dx = 0;
        *dy = MN_NOTICE_DY;
        return TRUE;
    }
    for (chr = GR32(b + 0x6D4); chr; chr = GR32(chr + 0x38))
        if (canvas == GR32(chr + 0x30)) { /* a member's line moves with the panel */
            *dx = 0;
            *dy = mn_panelDy((s32)GR8(chr));
            return TRUE;
        }
    for (i = 0; i < 7; i++)
        if (canvas == GR32(b + 0x718 + 4 * i)) { /* the item names */
            *dx = 0;
            *dy = MN_FOUND_DY;
            return TRUE;
        }
    return FALSE;
}

static int mn_resPushed;

static u32 mn_resPop(Cpu *c)
{
    (void)c;
    if (mn_resPushed) Tv_Pop();
    mn_resPushed = 0;
    return 0;
}

/* A member of the EXP page. The hooks find it in r6, and its quad at sp + 0x16. */
static s32 mn_expMemberDy(u32 m)
{
    s32 id = (s32)GR16(m);
    if (id >= MN_ID_PANEL && id < MN_ID_WINDOW) return mn_panelDy((id - MN_ID_PANEL) % 3);
    if (id >= MN_ID_NOTICE) return MN_NOTICE_DY;
    return id == MN_ID_BG ? 0 : MN_HIDE_Y; /* the bar and the title are not shown */
}

static u32 mn_expSprite(Cpu *c)
{
    u32 m = c->r[6], q = c->r[13] + 0x16;
    Tv_Push(0, mn_expMemberDy(m));
    mn_resPushed = 1;
    if (GR16(m) == MN_ID_BG) { /* the background: over the tv screen */
        mn_w16(q + 0x0A, -TV_MARGIN_X);
        mn_w16(q + 0x0C, -TV_MARGIN_Y);
        mn_w16(q + 0x10, Tv_Width());
        mn_w16(q + 0x12, Tv_Height());
    }
    return 0;
}

static u32 mn_expRect(Cpu *c)
{
    Tv_Push(0, mn_expMemberDy(c->r[6]));
    mn_resPushed = 1;
    return 0;
}

/* A character's numbers and gauge move with the panel. */
static u32 mn_expChr(Cpu *c)
{
    Tv_Push(0, mn_panelDy((s32)GR8(c->r[7])));
    return 0;
}

static u32 mn_expChrEnd(Cpu *c)
{
    (void)c;
    Tv_Pop();
    return 0;
}

/* the FOUND page */
static int mn_foundPushed;

static u32 mn_found(Cpu *c)
{
    mn_foundPushed = 0;
    tv_call_orig0(c, 0x0209A8D0u);
    if (mn_foundPushed) Tv_Pop();
    mn_foundPushed = 0;
    return tv_return(c, 0);
}

/* Returns how far a member of the FOUND page moves and sets *cut to how much shorter it is
 * drawn: parts below the empty rows move up by the height of those rows, parts that span
 * them shrink. */
static s32 mn_foundMember(u32 m, s32 *cut)
{
    s32 id = (s32)GR16(m), rows = mn_foundRows();
    s32 cutTop = MN_ROW_Y + MN_ROW_H * rows, gap = MN_ROW_H * (MN_ROWS - rows);
    s32 top = (s32)GR32(m + 0x14), subH = GRS16(m + 0x1E);
    *cut = 0;
    if (id < MN_ID_WINDOW || id >= MN_ID_NOTICE) return MN_HIDE_Y; /* the page's background, bar and title */
    if (top >= cutTop) return MN_FOUND_DY - gap;
    if (top + subH > cutTop && subH > gap) *cut = gap;
    return MN_FOUND_DY;
}

static u32 mn_foundSprite(Cpu *c)
{
    s32 cut, dy = mn_foundMember(c->r[6], &cut);
    u32 h = c->r[13] + 0x28;
    if (cut) mn_w16(h, GRS16(h) - cut);
    Tv_Push(0, dy);
    mn_resPushed = 1;
    return 0;
}

static u32 mn_foundRect(Cpu *c)
{
    s32 cut, dy = mn_foundMember(c->r[6], &cut);
    u32 h = c->r[13] + 0x12;
    if (cut) mn_w16(h, GRS16(h) - cut);
    Tv_Push(0, dy);
    mn_resPushed = 1;
    return 0;
}

/* the item rows, the scroll bar and the counters */
static u32 mn_foundItems(Cpu *c)
{
    (void)c;
    Tv_Push(0, MN_FOUND_DY);
    mn_foundPushed = 1;
    return 0;
}

/* The scroll bar's track for a list that does not scroll: as short as the window. */
static u32 mn_foundBar(Cpu *c)
{
    s32 h = 0x5F - MN_ROW_H * (MN_ROWS - mn_foundRows());
    c->r[2] = (u32)(h < 0 ? 0 : h);
    return 0;
}

/* The battle's sprite pass (0x020EAAE0). Sprites are culled against the tv screen, with the
 * margin the game leaves around the DS screen. On the result the party stands by its EXP
 * panels. */
static u32 mn_spriteCull(Cpu *c)
{
    s32 sx = (s32)c->r[0], sy = (s32)c->r[3], side = Tv_Side();
    BOOL off = sx < -0x50 - side || sx > 0x150 + side || sy < -0x28 || sy > 0x108;
    return off ? 0x020EAD48u : 0x020EAD58u;
}

static u32 mn_spritePlace(Cpu *c)
{
    s32 y;
    if (!(GR8(c->r[8] + 0xA1) & 1) || !TvResult_On()) return 0;
    y = (s32)c->r[1] >> 12;
    y += mn_panelDy(y < 86 ? 0 : y < 142 ? 1 : 2); /* the panel it stands by: DS y 30 + 56n */
    c->r[1] = (u32)(y << 12);
    return 0;
}

/* ======================================================================================
 * The shop. Draw tasks: 0x020B0CFC (top screen, list C), 0x020B35E8 (bottom, list C-alt).
 * - Shop menu (Buy / Sell / Cancel): the shop's picture at the right edge, its curtain repeated
 *   to the left. The header is at the top with the money and back button, the three rows at the
 *   right edge, the message at the bottom.
 * - Item list: keeps the picture. The L / R switch, the member's name, money and back button at
 *   the top, then the list with OK, the six stats with their changes, and the item's
 *   description.
 * - Windows over the list (quantity, confirm, equip now, not enough money) are in the middle.
 *
 * The bottom screen's background, black strips and page tab are not drawn.
 * ====================================================================================== */

#define SHOP_TOP 0x020B0CFCu
#define SHOP_TOP_END 0x020B0E08u
#define SHOP_BOTTOM 0x020B35E8u
#define SHOP_BOTTOM_END 0x020B3744u

static const MnOff mn_shopHide = {0, 512};
/* the shop menu */
static const MnOff mn_shopMenuHeader = {-32, -24}; /* from the tv's top left corner */
static const MnOff mn_shopMenuMoney = {34, 8};     /* on the header's band */
static const MnOff mn_shopMenuRows = {32, -15};    /* at the right edge */
static const MnOff mn_shopMenuMsg = {0, 24};
/* the item list */
static const MnOff mn_shopList = {-40, -27};     /* tv (2, 22); L / R tv (1, 1) */
static const MnOff mn_shopListMoney = {31, -27};
static const MnOff mn_shopListOk = {30, -46};    /* beside the list's bottom */
static const MnOff mn_shopListName = {-18, -59};
static const MnOff mn_shopListStats = {-40, 39};
static const MnOff mn_shopListMsg = {-40, 32};
static const MnOff mn_shopEquipped = {-33, 53};
static const MnOff mn_shopPopup = {0, 0};        /* the windows over the list */

#define MN_NAME_PLATE_X 130 /* the member's name plate in the list's top row */
#define MN_NAME_PLATE_W 76

static u32 mn_shopWork(void) { return GR32(0x021601E0u + 4); }
static u32 mn_shopGfx(void) { return mn_shopWork() + 0x3C; }
static u32 mn_shopObj(u32 gfx, u32 i) { return GR32(gfx + 4 * i); }

/* TRUE on the item list (Buy or Sell), FALSE on the shop menu. */
static BOOL mn_shopListPage(void)
{
    u32 p = GR32(mn_shopWork() + 0x3434);
    return p == 3 || p == 4;
}

BOOL TvShop_On(void) { return mn_shopWork() != 0 && MN_DUAL_3D(); }

BOOL TvShop_CanvasShift(u32 canvas, s32 *dx, s32 *dy)
{
    u32 gfx;
    MnOff o;
    BOOL list;
    u32 i;
    if (!TvShop_On()) return FALSE;
    gfx = mn_shopGfx();
    list = mn_shopListPage();
#define MN_LABEL(k) GR32(gfx + 0x16C + 0x50 * (k))
    if (canvas == GR32(gfx + 0x57C) || canvas == GR32(gfx + 0x5CC)) o = list ? mn_shopListMsg : mn_shopMenuMsg;
    else if (canvas == MN_LABEL(0)) o = list ? mn_shopHide : mn_shopMenuHeader; /* the plate's mode word */
    else if (canvas == MN_LABEL(3)) o = list ? mn_shopListName : mn_shopMenuHeader;
    else if (canvas == MN_LABEL(4)) o = mn_shopList; /* Change, between L and R */
    else if (canvas == MN_LABEL(5)) o = mn_shopEquipped;
    else if (canvas == MN_LABEL(6) || canvas == MN_LABEL(7)) o = mn_shopPopup;
    else {
        for (i = 0; i < 5; i++)
            if (canvas == GR32(gfx + 0x3EC + 0x50 * i)) break;
        if (i == 5) return FALSE;
        /* the equip-now window's slots share these canvases with the list's rows */
        o = GR8(mn_shopWork() + 0x3442) == 2 ? mn_shopPopup : mn_shopList;
    }
#undef MN_LABEL
    *dx = o.x;
    *dy = o.y;
    return TRUE;
}

/* Draws one of the shop's quads with 0x020AE004. */
static void mn_shopQuad(Cpu *c, s32 z, s32 u, s32 v, s32 uw, s32 vh, s32 x, s32 y, s32 w, s32 h)
{
    tv_call(c, 0x020AE004u, (u32)z, (u32)u, (u32)v, (u32)uw, (u32)vh, (u32)x, (u32)y, (u32)w, (u32)h);
}

/* ---- the top screen ---- */

/* While 0x020AEDC0 draws the picture and the header: 1 in the menu, 2 in the list, which
 * has the picture alone. */
static int mn_shopTopMode;

static u32 mn_shopBack(Cpu *c)
{
    if (!mn_from(c, SHOP_TOP, SHOP_TOP_END)) return 0;
    mn_shopTopMode = mn_shopListPage() ? 2 : 1;
    tv_call_orig(c, 0x020AEDC0u, c->r[0], c->r[1]);
    mn_shopTopMode = 0;
    return tv_return(c, 0);
}

/* The picture (texture rows 21-212) at one texel a pixel against the right edge. The 64 columns
 * left of it repeat its first 32, the curtain, the second time mirrored. The rows above and
 * below mirror its top and bottom rows. A negative texel size flips the texture. */
static u32 mn_shopPicture(Cpu *c)
{
    s32 mx = TV_MARGIN_X, my = TV_MARGIN_Y;
    s32 x[3], w[3], u[3], uw[3], y[3], h[3], v[3], vh[3];
    int i, j;
    if (!mn_shopTopMode) return 0;
    x[0] = -mx, w[0] = mx, u[0] = 0, uw[0] = mx;
    x[1] = 0, w[1] = mx, u[1] = 0, uw[1] = -mx;
    x[2] = mx, w[2] = 0x100, u[2] = 0, uw[2] = 0x100;
    y[0] = -my, h[0] = my, v[0] = 0x15, vh[0] = -my;
    y[1] = 0, h[1] = 0xC0, v[1] = 0x15, vh[1] = 0xC0;
    y[2] = 0xC0, h[2] = my, v[2] = 0x15 + 0xC0 - my, vh[2] = -my;
    for (j = 0; j < 3; j++)
        for (i = 0; i < 3; i++) mn_shopQuad(c, 0x64, u[i], v[j], uw[i], vh[j], x[i], y[j], w[i], h[j]);
    if (mn_shopTopMode == 2) return 0x020AF168u; /* the list: no header */
    mn_push(mn_shopMenuHeader);
    return 0x020AEE08u;
}

/* The header's strip, rule and band are extended to the tv screen's right edge, and the
 * page tab moves to their end. */
static s32 mn_shopMore(void) { return Tv_Width() - 256; }

static void mn_shopWiden(Cpu *c, u32 off, s32 v)
{
    if (mn_shopTopMode == 1) GW32(c->r[13] + off, (u32)(v + mn_shopMore()));
}

static u32 mn_shopStrip(Cpu *c) { mn_shopWiden(c, 0xC, 0x100); return 0; }
static u32 mn_shopTitleBar(Cpu *c) { mn_shopWiden(c, 0xC, 0xCF); return 0; }
static u32 mn_shopRule(Cpu *c) { mn_shopWiden(c, 0xC, 0xC4); return 0; }
static u32 mn_shopTab(Cpu *c) { mn_shopWiden(c, 0x4, 0xC6); return 0; }
static u32 mn_shopBand(Cpu *c) { mn_shopWiden(c, 0xC, 0x80); return 0; }

static u32 mn_shopHeaderEnd(Cpu *c)
{
    (void)c;
    if (mn_shopTopMode == 1) Tv_Pop();
    return 0;
}

/* the message window (0x020AF170) */
static u32 mn_shopMessage(Cpu *c)
{
    if (!mn_from(c, SHOP_TOP, SHOP_TOP_END)) return 0;
    mn_push(mn_shopListPage() ? mn_shopListMsg : mn_shopMenuMsg);
    tv_call_orig(c, 0x020AF170u, c->r[0]);
    Tv_Pop();
    return tv_return(c, 0);
}

/* the member's stats (0x020AF2DC) without the level, HP and MP rows */
static int mn_shopStatsOn;

static u32 mn_shopStats(Cpu *c)
{
    if (!mn_from(c, SHOP_TOP, SHOP_TOP_END)) return 0;
    mn_push(mn_shopListStats);
    mn_shopStatsOn = 1;
    tv_call_orig(c, 0x020AF2DCu, c->r[0]);
    mn_shopStatsOn = 0;
    Tv_Pop();
    return tv_return(c, 0);
}

/* Skips the level, HP and MP numbers. r8 is the running y, set to the row above the first
 * of the six stats. */
static u32 mn_shopStatsNumbers(Cpu *c)
{
    if (!mn_shopStatsOn) return 0;
    c->r[8] = 0x1A;
    return 0x020AFE74u;
}

/* The dimmer (0x020B0CA0) covers the whole tv screen. */
static u32 mn_shopDimmer(Cpu *c)
{
    if (!mn_from(c, SHOP_TOP, SHOP_TOP_END) && !mn_from(c, SHOP_BOTTOM, SHOP_BOTTOM_END)) return 0;
    Tv_PushFullScreen();
    tv_call_orig0(c, 0x020B0CA0u);
    Tv_Pop();
    return tv_return(c, 0);
}

/* the "equipped" frame (0x020B0B78) */
static u32 mn_shopEquippedFrame(Cpu *c)
{
    if (!mn_from(c, SHOP_TOP, SHOP_TOP_END)) return 0;
    mn_push(mn_shopEquipped);
    tv_call_orig(c, 0x020B0B78u, c->r[0]);
    Tv_Pop();
    return tv_return(c, 0);
}

/* The member's name plate in the list's top row, as wide as the name needs. Drawn before
 * the name. */
static u32 mn_shopNamePlate(Cpu *c)
{
    u32 gfx = c->r[4];
    Tv_Push(-32, -24);
    tv_call(c, 0x02076380u, mn_shopObj(gfx, 39));
    mn_shopQuad(c, 0x6A, 0, 0, 0xC, 0x10, MN_NAME_PLATE_X, 1, 0xC, 0x10);
    mn_shopQuad(c, 0x6A, 0xD, 0, 1, 0x10, MN_NAME_PLATE_X + 0xC, 1, MN_NAME_PLATE_W - 0xC, 0x10);
    Tv_Pop();
    tv_call(c, 0x020ADFE8u, 0x1F, 0);
    return 0;
}

/* ---- the bottom screen ---- */

/* 0x020B0E08 draws the background, the black strips, the page tab, the money and the back
 * button. Only the last two are kept: the money has its own plate in the list, and sits on
 * the header's band in the menu. */
static int mn_shopMoneyMode; /* 1 in the menu, 2 in the list */

static u32 mn_shopMoney(Cpu *c)
{
    BOOL list;
    if (!mn_from(c, SHOP_BOTTOM, SHOP_BOTTOM_END)) return 0;
    list = mn_shopListPage();
    mn_push(list ? mn_shopListMoney : mn_shopMenuMoney);
    mn_shopMoneyMode = list ? 2 : 1;
    tv_call_orig(c, 0x020B0E08u, c->r[0], c->r[1]);
    mn_shopMoneyMode = 0;
    Tv_Pop();
    return tv_return(c, 0);
}

static u32 mn_shopMoneyStart(Cpu *c)
{
    if (mn_shopMoneyMode == 2) return 0x020B0F80u; /* from the money's plate on */
    if (mn_shopMoneyMode == 1) {
        c->r[5] = 0;
        return 0x020B0FF0u; /* from the money itself on */
    }
    return 0;
}

/* The item's details (0x020B1254) move with the list, but the OK button goes beside it. */
static int mn_shopDetailsOn;

static u32 mn_shopDetails(Cpu *c)
{
    if (!mn_from(c, SHOP_BOTTOM, SHOP_BOTTOM_END)) return 0;
    mn_push(mn_shopList);
    mn_shopDetailsOn = 1;
    tv_call_orig(c, 0x020B1254u, c->r[0]);
    mn_shopDetailsOn = 0;
    Tv_Pop();
    return tv_return(c, 0);
}

static u32 mn_shopDetailsOk(Cpu *c)
{
    (void)c;
    if (mn_shopDetailsOn) {
        Tv_Pop();
        mn_push(mn_shopListOk);
    }
    return 0;
}

static u32 mn_shopDetailsRest(Cpu *c)
{
    (void)c;
    if (mn_shopDetailsOn) {
        Tv_Pop();
        mn_push(mn_shopList);
    }
    return 0;
}

/* the menu's rows (0x020B10F0) and the item list (0x020B1790) */
static u32 mn_shopRows(Cpu *c)
{
    if (!mn_from(c, SHOP_BOTTOM, SHOP_BOTTOM_END)) return 0;
    mn_push(mn_shopMenuRows);
    tv_call_orig(c, 0x020B10F0u, c->r[0], c->r[1]);
    Tv_Pop();
    return tv_return(c, 0);
}

static u32 mn_shopItems(Cpu *c)
{
    if (!mn_from(c, SHOP_BOTTOM, SHOP_BOTTOM_END)) return 0;
    mn_push(mn_shopList);
    tv_call_orig(c, 0x020B1790u, c->r[0], c->r[1], c->r[2]);
    Tv_Pop();
    return tv_return(c, 0);
}

/* The quantity window's item and total bars ran off the DS screen's right edge. Here they
 * are continued to the tv screen's. */
static u32 mn_shopQuantityBars(Cpu *c)
{
    u32 gfx = c->r[5];
    if (GR8(c->r[4] + 0x3442) != 1) return 0;
    tv_call(c, 0x02076380u, mn_shopObj(gfx, 37));
    mn_shopQuad(c, 0x6A, 8, 0, 1, 0x11, 0x100, 0x3A, TV_MARGIN_X, 0x11);
    mn_shopQuad(c, 0x6A, 8, 0, 1, 0x11, 0x100, 0x4E, TV_MARGIN_X, 0x11);
    tv_call(c, 0x020ADFE8u, 0x1F, 0);
    return 0;
}

/* With the shop's stats on, skips the call at each of these addresses: the frames of the
 * level, HP and MP rows. */
#define MN_SKIP_AT(name, at) \
    static u32 name(Cpu *c) { (void)c; return mn_shopStatsOn ? (at) + 4 : 0; }
MN_SKIP_AT(mn_shopRow0, 0x020AF348u)
MN_SKIP_AT(mn_shopRow1, 0x020AF398u)
MN_SKIP_AT(mn_shopRow2, 0x020AF3D8u)
MN_SKIP_AT(mn_shopRow3, 0x020AF418u)
MN_SKIP_AT(mn_shopRow4, 0x020AF454u)
MN_SKIP_AT(mn_shopRow5, 0x020AF4A4u)
MN_SKIP_AT(mn_shopRow6, 0x020AF4E0u)
MN_SKIP_AT(mn_shopRow7, 0x020AF520u)
MN_SKIP_AT(mn_shopRow8, 0x020AF55Cu)
#undef MN_SKIP_AT

const TvHook tv_hooks_menus[] = {
    {0x02083078u, mn_campTop, 0},
    {0x02083580u, mn_campBottom, 0},
    {0x02084A70u, mn_campBg, 0},
    {0x0208C8B8u, mn_campHeader, 0},
    {0x0208CB1Cu, mn_campQuest, 0},
    {0x0208CBCCu, mn_campHelp, 0},
    {0x0208CE74u, mn_campCloseButton, 0},
    {0x0208CEF8u, mn_campGoldPlate, 0},
    {0x0208DEA4u, mn_campOk, 0},
    {0x0208FA4Cu, mn_campStats, 0},
    {0x0209A8D0u, mn_found, 0},
    {0x020AEDC0u, mn_shopBack, 0},
    {0x020AF170u, mn_shopMessage, 0},
    {0x020AF2DCu, mn_shopStats, 0},
    {0x020B0B78u, mn_shopEquippedFrame, 0},
    {0x020B0CA0u, mn_shopDimmer, 0},
    {0x020B0E08u, mn_shopMoney, 0},
    {0x020B10F0u, mn_shopRows, 0},
    {0x020B1254u, mn_shopDetails, 0},
    {0x020B1790u, mn_shopItems, 0},
    TV_HOOKS_END,
};

const TvHook tv_patches_menus[] = {
    /* the camp's top screen */
    {0x020830ECu, mn_campStrip, 0},
    {0x02084B38u, mn_campBgQuad, 0},
    {0x0208C984u, mn_campHeaderBar1, 0},
    {0x0208CAACu, mn_campHeaderBar2, 0},
    {0x0208CB78u, mn_campQuestBox, 0},
    {0x0208CC4Cu, mn_campHelpHead1, 0},
    {0x0208CC54u, mn_campHelpHead2, 0},
    {0x0208CC5Cu, mn_campHelpHead3, 0},
    {0x0208CCACu, mn_campHelpBox, 0},
    /* the camp's bottom screen */
    {0x02083604u, mn_campBottomStrip, 0},
    {0x0208360Cu, mn_campBottomStripEnd, 0},
    {0x02083680u, mn_campButton, 0},
    {0x020836F4u, mn_campMemberPanel, 0},
    {0x02083734u, mn_campMember, 0},
    {0x020837A0u, mn_campPartyPanel, 0},
    {0x02083AE8u, mn_campInfo, 0},
    {0x02083D48u, mn_campInfo, 0},
    {0x020840E0u, mn_campEquipList, 0},
    {0x020840E4u, mn_campEquipOk, 0},
    /* the battle result */
    {0x0209A658u, mn_expSprite, 0},
    {0x0209A694u, mn_expRect, 0},
    {0x0209A698u, mn_resPop, 0},
    {0x0209A6C4u, mn_expChr, 0},
    {0x0209A8ACu, mn_expChrEnd, 0},
    {0x0209A9E0u, mn_foundSprite, 0},
    {0x0209AA1Cu, mn_foundRect, 0},
    {0x0209AA20u, mn_resPop, 0},
    {0x0209AA2Cu, mn_foundItems, 0},
    {0x0209AB04u, mn_foundBar, 0},
    {0x020EAD2Cu, mn_spriteCull, 0},
    {0x020EB0A4u, mn_spritePlace, 0},
    /* the shop */
    {0x020AEE04u, mn_shopPicture, 0},
    {0x020AEE40u, mn_shopStrip, 0},
    {0x020AEEA4u, mn_shopTitleBar, 0},
    {0x020AEF0Cu, mn_shopRule, 0},
    {0x020AEFFCu, mn_shopTab, 0},
    {0x020AF068u, mn_shopBand, 0},
    {0x020AF164u, mn_shopHeaderEnd, 0},
    {0x020AF348u, mn_shopRow0, 0},
    {0x020AF398u, mn_shopRow1, 0},
    {0x020AF3D8u, mn_shopRow2, 0},
    {0x020AF418u, mn_shopRow3, 0},
    {0x020AF454u, mn_shopRow4, 0},
    {0x020AF4A4u, mn_shopRow5, 0},
    {0x020AF4E0u, mn_shopRow6, 0},
    {0x020AF520u, mn_shopRow7, 0},
    {0x020AF55Cu, mn_shopRow8, 0},
    {0x020AF9F4u, mn_shopStatsNumbers, 0},
    {0x020B0DD8u, mn_shopNamePlate, 0},
    {0x020B0E28u, mn_shopMoneyStart, 0},
    {0x020B157Cu, mn_shopDetailsOk, 0},
    {0x020B1654u, mn_shopDetailsRest, 0},
    {0x020B36C0u, mn_shopQuantityBars, 0},
    /* save / load */
    {0x020CD100u, mn_saveNoticeObj, 0},
    {0x020CD284u, mn_saveNoticeFull, 0},
    {0x020CD288u, mn_savePop, 0},
    {0x020CD790u, mn_saveListObj, 0},
    {0x020CD904u, mn_saveListFull, 0},
    {0x020CD908u, mn_savePop, 0},
    {0x020CD92Cu, mn_saveWidget, 0},
    {0x020CD930u, mn_saveWidgetEnd, 0},
    {0x020CD9D8u, mn_saveNumber, 0},
    {0x020CD9DCu, mn_savePop, 0},
    TV_HOOKS_END,
};

void tv_reset_menus(void)
{
    mn_bgOn = mn_bgTile = 0;
    mn_widen = 0;
    mn_narrow = 0;
    mn_helpOn = mn_helpHead = 0;
    mn_campBottomOn = mn_campDepth = 0;
    mn_savePushed = 0;
    mn_resPushed = mn_foundPushed = 0;
    mn_shopTopMode = mn_shopStatsOn = mn_shopMoneyMode = mn_shopDetailsOn = 0;
}
