#ifndef PORT_TV_SCREENS_H
#define PORT_TV_SCREENS_H

/* Which screen is up, and how far each part of the tv layer moves what it draws. `canvas` is a
 * text canvas's address in the game's memory. */
#include "tv_layer.h"

/* ---- battle.c: the 2D camera and the world's projection ---- */
BOOL TvBattle_On(void);
void TvBattle_HideSub(void);
BOOL TvMenu_On(void);
u32 TvMenu_Screen(void);
BOOL TvMenu_CanvasShift(u32 canvas, s32 *dx, s32 *dy);

/* ---- battle_hud.c ---- */
BOOL TvBattle_CanvasShift(u32 canvas, s32 *dx, s32 *dy);
void TvBattle_DimSub(s32 alpha);
void TvBattle_CutSub(s32 x, s32 y, s32 w, s32 h);

/* ---- field.c ---- */
BOOL TvField_On(void);
BOOL TvField_Ui(void);
void TvField_Tick(void);
BOOL TvField_CanvasShift(u32 canvas, s32 *dx, s32 *dy);
void TvField_DrawPlate(void);

/* ---- dual.c: an event on both DS screens ---- */
BOOL TvFieldDual_On(void);
#define TV_DUAL_WORLD_NONE 0
#define TV_DUAL_WORLD_ON 1
#define TV_DUAL_WORLD_WIDE 2
#define TV_DUAL_WORLD_HIDDEN 3
#define TV_DUAL_WORLD_CLOSE 4
s32 TvFieldDual_World(void);
s32 TvFieldDual_ScreenDy(void);
BOOL TvFieldDual_Close(void);
BOOL TvFieldDual_Shown(void);   /* its world is what the tv screen shows: no chart, no list over it */
BOOL TvFieldDual_Panning(void); /* the view is going from one screen's to the other's */
void TvFieldDual_EndWorld(void);

/* ---- menus.c and dual.c: the camp menu, the White Chronicle, save / load ---- */
BOOL TvCamp_On(void);
BOOL TvCamp_CanvasShift(u32 canvas, s32 *dx, s32 *dy);
BOOL TvCamp_FaceShift(s32 *dx, s32 *dy);
BOOL TvChron_On(void);
BOOL TvChron_CoversWorld(void);
BOOL TvChron_CanvasShift(u32 canvas, s32 *dx, s32 *dy);
s32 TvChron_MsgDy(s32 lines);
void TvChron_CampTop(void);
void TvChron_CampBottom(void);
void TvChron_HistTop(void);
void TvChron_HistBottom(void);
BOOL TvSave_On(void);
BOOL TvSave_CanvasShift(u32 canvas, s32 *dx, s32 *dy);

/* ---- menus.c and places.c: the shop, the battle result, the world map ---- */
BOOL TvShop_On(void);
BOOL TvShop_CanvasShift(u32 canvas, s32 *dx, s32 *dy);
BOOL TvResult_On(void);
BOOL TvResult_CanvasShift(u32 canvas, s32 *dx, s32 *dy);
BOOL TvWorld_On(void);
BOOL TvWorld_Overview(void);
u32 TvWorld_Screen(void);
BOOL TvWorld_CanvasShift(u32 canvas, s32 *dx, s32 *dy);

/* ---- places.c: the logos, the intro and title, chapter cards ---- */
BOOL TvLogo_On(void);
BOOL TvTitle_On(void);
BOOL TvCard_On(void);
BOOL TvCheck_On(void);
s32 TvTitle_ProjectionDy(void);
BOOL TvTitle_DsView(void);
BOOL TvTitle_LookAt(s32 *at); /* fx32 x, y, z */
BOOL TvCard_CanvasShift(u32 canvas, s32 *dx, s32 *dy);
BOOL TvCard_PictureShift(s32 *dx, s32 *dy);

#endif /* PORT_TV_SCREENS_H */
