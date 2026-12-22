#ifndef RH_FRONTEND_H
#define RH_FRONTEND_H

/*
 * rh_pc's launcher, settings and pause menu (Dear ImGui over the SDL2 backend). PC only.
 */
#include <stddef.h>
#include <types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Installs the menus' hooks into the backend; after Port_Init. */
BOOL Frontend_Init(void);
void Frontend_Shutdown(void);

/* The launcher, until Start Game (TRUE, the ROM's path in rom, also kept in the settings) or
 * Exit (FALSE). The settings file is written when they change. */
BOOL Frontend_RunLauncher(char *rom, size_t size);

enum { FRONTEND_RESUME = 0, FRONTEND_QUIT_TO_LAUNCHER, FRONTEND_EXIT };
/* The pause menu over the stopped game, until it is closed: FRONTEND_* */
int Frontend_PauseMenu(void);

/* The menus' language in use: PORT_LANGUAGE_ENGLISH or _SPANISH (lang.c) */
int Frontend_Language(void);
/* A menu text (or printf format) in that language, from its English */
const char *Frontend_Text(const char *en);
/* Why a save state failed (rt/savestate.c), its known beginnings in that language */
const char *Frontend_Reason(const char *err);
/* A key's name in that language, from SDL's */
const char *Frontend_KeyText(const char *name);

/* A message kept in English, to be shown in the language then in use */
typedef struct {
    const char *fmt; /* with at most one %s: arg */
    char arg[80];
} FrontendMsg;
void Frontend_MsgText(const FrontendMsg *m, char *out, size_t n);

/* ROM check: FRONTEND_ROM_VERIFIED (the SHA-1 of a dump it knows: the USA cartridge, or a patched
 * image it covers, game_data/variants.txt), FRONTEND_ROM_HEADER (its game code
 * BRJE: another dump, or not hashed: full FALSE), FRONTEND_ROM_BAD. msg: what to show. */
enum { FRONTEND_ROM_BAD = 0, FRONTEND_ROM_HEADER, FRONTEND_ROM_VERIFIED };
int Frontend_CheckRom(const char *path, BOOL full, FrontendMsg *msg);
/* Checks the ROM and copies it into the app's folder on a thread. Start, then Poll each frame
 * (-1 while running, then FRONTEND_ROM_* with msg set), then Finish. Finish with keep: `use` is
 * the copy's path. Otherwise, or if there was nothing to copy, `use` is the file that was
 * checked. Starting again or Finish(FALSE) stops one that is running. */
void Frontend_RomJobStart(const char *path);
int Frontend_RomJobPoll(float *progress, FrontendMsg *msg);
void Frontend_RomJobFinish(BOOL keep, char *use, size_t n);
/* The app's own folder, made if missing: %LOCALAPPDATA%\RadiantHistoria (Windows), else
 * $XDG_DATA_HOME/RadiantHistoria or ~/.local/share/RadiantHistoria; NULL if there is none */
const char *Frontend_UserDir(void);
/* The settings file there (rh_port.ini); a ./rh_port.ini of a build before is copied there
 * the first time. NULL if there is no folder (or the copy failed: the old one is used). */
const char *Frontend_SettingsPath(void);
/* Paths in the app's folder: the game's save (rh.sav; a ./rh.sav is taken over), the quick save
 * of older versions (rh.state, now slot 1) and the screenshots' folder (made if missing).
 * Nothing is kept beside the program, so a new release can replace the old one. */
const char *Frontend_SavePath(void);
const char *Frontend_StatePath(void);
const char *Frontend_ScreenshotDir(void);
/* ---- Save states (states.c): the menu's slots and the autosaves, in the app's folder's
 * states (or --states-dir), each with its picture (the same name, .png) ---- */
enum { FRONTEND_AUTO_BATTLE = 1, FRONTEND_AUTO_AREA = 2 }; /* why an autosave was made */
typedef struct FrontendAutosave {
    char path[1100];
    unsigned seq;   /* made in this order */
    int reason;     /* FRONTEND_AUTO_* */
    long long time; /* the file's, seconds since 1970 */
    char area[48];  /* the area's name as the game shows it ("" not known) */
} FrontendAutosave;
/* The folder, made if missing; NULL if there is none. The first time, a build before's quick
 * save state (Frontend_StatePath) becomes slot 1. */
const char *Frontend_StatesDir(void);
void Frontend_SetStatesDir(const char *dir); /* --states-dir: this one instead */
BOOL Frontend_SlotPath(int slot, char *out, size_t n); /* slot 1 to PORT_STATE_SLOTS */
BOOL Frontend_AutosaveNextPath(int reason, char *out, size_t n);
/* The name of the area an autosave is made in, kept beside it (the same name, .txt) */
void Frontend_AutosaveSetArea(const char *statePath, const char *area);
int Frontend_ListAutosaves(FrontendAutosave *out, int max); /* newest first */
void Frontend_PruneAutosaves(int keep); /* all but the newest keep of this ROM's deleted */
void Frontend_ThumbPath(const char *statePath, char *out, size_t n);
long long Frontend_FileTime(const char *path); /* 0: no file */
void Frontend_DeleteState(const char *path);   /* and its picture and area name */
/* The ROM a state was made with, by its header's checksum (0: not known). One of another ROM than
 * the running one (SetGameRom) is kept but not loaded: Frontend_OtherRom has that ROM's name, or
 * NULL if the state is this ROM's. */
void Frontend_SetGameRom(unsigned rom);
unsigned Frontend_StateRom(const char *path);
const char *Frontend_OtherRom(const char *path);

/* ---- Save states: the runtime's side (rt/main.c) ---- */
/* save: written now (1), failed (0), or at the next frame where it can be (-1; the runtime
 * then calls Frontend_StateSaved). load: at the end of the frame (the menu closes first). */
typedef int (*FrontendStateSaveFn)(const char *path);
typedef void (*FrontendStateLoadFn)(const char *path);
void Frontend_SetStateHooks(FrontendStateSaveFn save, FrontendStateLoadFn load);
/* The runtime wrote or read a save state: its picture asked for (taken from the next frame
 * shown), autosaves past autosave_max deleted, and a notice shown (for an autosave, only if it
 * failed). err: why it failed. */
void Frontend_StateSaved(const char *path, int autoReason, BOOL ok, const char *err);
void Frontend_StateLoaded(const char *path, BOOL ok, const char *err);
/* F5 and F7's file: the quick slot's (state_slot) */
BOOL Frontend_QuickSlotPath(char *out, size_t n);
/* FALSE, with a notice, if the quick slot has a state of another ROM: F5 does not ask first */
BOOL Frontend_MayQuickSave(void);
/* F8 / F9: the quick slot moved by delta (round from 10 to 1), kept in the settings */
void Frontend_ChangeQuickSlot(int delta);
/* A line at the top left of the window for a few seconds (not in screenshots) */
void Frontend_Notice(const char *fmt, ...);
/* RH_KEY_AT=FRAME:Name,... (tests): the keys of that game frame pressed or let go */
void Frontend_TestKeysAt(long frame);

/* ---- The game module (gamebuild.c): only in a program that holds no translated code
 * (RH_GAME_MODULE, docs/build_from_rom.md), which makes it from the player's ROM ---- */
#ifdef RH_GAME_MODULE
/* Where the module of this ROM is kept: the app's folder's game/<the ROM's code>-<this
 * release>/. FALSE with why: the ROM is not read, or the release's game_build folder is not
 * beside the program. */
BOOL Frontend_GameModulePath(const char *rom, char *out, size_t n, char *why, size_t wn);
BOOL Frontend_GameModuleReady(const char *modulePath);
/* The module built on a thread (gamebuild.c: the ROM's code translated by port/translate, then
 * compiled): Start, then Poll each frame (-1 while it runs, progress 0-1 and text what it is
 * doing; then 1, or 0 with why in text), then Finish, which also stops one still running. */
void Frontend_GameBuildStart(const char *rom, const char *modulePath);
int Frontend_GameBuildPoll(float *progress, char *text, size_t n);
void Frontend_GameBuildFinish(void);
/* A message the player must see before the program ends (also on stderr) */
void Frontend_ErrorBox(const char *text);
#endif

/* The system's file dialog: 1 picked, 0 cancelled, -1 there is none (type the path) */
int Frontend_PickRomFile(char *out, size_t n);
/* Starts this program again (the launcher), with --config FILE if given */
void Frontend_Relaunch(const char *configPath);

#ifdef __cplusplus
}
#endif

#endif /* RH_FRONTEND_H */
