#ifndef PORT_PORT_H
#define PORT_PORT_H

#include <types.h>

#include "port/compositor.h"
#include "port/input.h"

/* The port's window, compositor, frame timing and input. rt/main.c ends each frame with
 * Port_VBlank(), which presents, waits for the next frame and reads input. */

/* DS frame: 560190 cycles at 33.513982 MHz = 16.715 ms (59.826 Hz). */
#define PORT_DS_FRAME_NS 16715124ull
#define PORT_60HZ_FRAME_NS 16666667ull

/* PortConfig.renderer (rh_pc; docs/pc_runtime.md, "Renderers") */
#define PORT_RENDERER_SOFTWARE 0 /* the 2D and 3D engines drawn on the CPU */
#define PORT_RENDERER_HARDWARE 1 /* the 3D engine drawn by OpenGL 3.3 (port/sdl2/gl_gpu.c) */

typedef struct PortConfig {
    char dataRoot[1024]; /* ROM file root: the folder holding Data/ and Snd/ */
    CompositorLayout layout;
    PortScreen mainScreen;
    int scale;           /* initial window size, x DS resolution */
    BOOL fullscreen;
    BOOL vsync;
    BOOL linearFilter;
    BOOL integerScale;
    int tvScale;         /* tv layout: the tv screen is rendered at 320x240 times this (1, or 2 with
                          * --hires; the PC: 1 to 3, 0 = from the window's size) */
    u64 frameNs;         /* frame period */
    long maxFrames;      /* quit after this many frames (0 = run until closed) */
    BOOL noDataRoot;     /* the caller reads the ROM itself: don't mount or ask for Data.bin */
    int renderer;        /* PORT_RENDERER_*: renderer=hardware|software, --renderer NAME */
    int textureFilter;   /* 3D textures bilinear, either renderer (texture_filter=): PORT_TEXFILTER_* */
    int internalScale;   /* hardware renderer: 3D at this multiple of the DS / tv pixels; 0 = from the window
                          * (the settings' Resolution sets it with tvScale) */

    /* rh_pc's settings (the launcher's settings screen; docs/port_internals.md lists the ini keys) */
    char rom[1024];        /* the ROM the launcher was given (rom =) */
    BOOL overlayVisible;   /* single layout: the other screen as an inset */
    int downsample;        /* tv layout: rendered at tvScale x this and filtered down (1, 2, 4) */
    int msaa;              /* hardware renderer: the 3D multisampled, this many samples (0 off, 2, 4, 8) */
    BOOL fxaa;             /* hardware renderer: FXAA over the 3D picture */
    int fsr;               /* hardware renderer: the 3D rendered smaller and scaled up with AMD FSR
                            * (0 off, 1 quality: 1.5 times a side, 2 performance: 2 times) */
    int fsrVersion;        /* which FSR: 0 the best there is (FSR 4 or 3.1 with Vulkan and AMD's libraries
                            * beside the program, else FSR 1), 1 FSR 1 */
    int api;               /* hardware renderer: drawn with OpenGL (0) or Vulkan (1, where the build and
                            * the machine have it; OpenGL where not) */
    BOOL backgroundInput;  /* the pad keeps working with the window in the background */
    BOOL pauseUnfocused;   /* the game waits while the window is in the background */
    BOOL fastForwardToggle; /* the fast-forward key switches it on and off, not held */
    int volume, musicVolume, sfxVolume; /* 0 to 100 */
    BOOL xboxButtons;      /* Xbox face buttons (A bottom) and the game's X/Y labels to match */
    PortBindings bind;
#ifdef PORT_PC
    BOOL dsRounding;       /* the DS's matrix rounding and whole-pixel vertices, not finer (ds_rounding=1) */
    BOOL guardBand;        /* the renderer cuts the frame's sides, not the engine (guard_band=1) */
    int frameRate;         /* hardware renderer: frames shown a second, the 3D interpolated between the
                            * game's (frame_rate=): 0 the game's own, PORT_FRAMERATE_DISPLAY the display's */
    int aspect;            /* tv layout: PORT_ASPECT_* (aspect = 4:3, 16:9, 21:9 or auto) */
    int ui;                /* PORT_UI_* (ui = standard or expanded) */
    int stateSlot;         /* the quick save state's slot, F5 and F7 (state_slot = 1 to PORT_STATE_SLOTS) */
    BOOL autosave;         /* a save state at each battle's start and each new area (autosave = 1) */
    int language;          /* the menus' language: PORT_LANGUAGE_* (language = auto, en or es) */
    BOOL showFps;          /* the pictures shown a second, in a corner of the window (show_fps) */
    int autosaveMax;       /* autosaves kept, the oldest deleted past it (autosave_max = 1 to PORT_AUTOSAVE_MAX) */
#endif
} PortConfig;

#define PORT_LANGUAGE_AUTO 0     /* the system's: Spanish, or else English */
#define PORT_LANGUAGE_ENGLISH 1
#define PORT_LANGUAGE_SPANISH 2

#define PORT_STATE_SLOTS 10      /* the save state menu's numbered slots */
#define PORT_AUTOSAVE_DEFAULT 10
#define PORT_AUTOSAVE_MAX 99

#define PORT_FRAMERATE_DISPLAY (-1)

/* PortConfig.aspect (rh_pc): the tv screen's shape. The field, battles and the world map are
 * drawn wider (more of the world at each side, the HUD where it is in the middle); the menus
 * stay 4:3, with bars at their sides. */
#define PORT_ASPECT_4_3 0  /* 320x240, the default */
#define PORT_ASPECT_16_9 1 /* 426x240 */
#define PORT_ASPECT_AUTO 2 /* as wide as the window, up to the renderer's widest (574x240) */
#define PORT_ASPECT_21_9 3 /* 568x240: 64:27, an ultrawide display's shape */

/* PortConfig.ui (rh_pc): where a wide tv screen's HUD goes in the field, battles and on the
 * world map. Standard: in the middle 320, as at 4:3. Expanded: what stands at the 320's left
 * or right edge stands at the wide view's. Menus shown 4:3 are the same either way. */
#define PORT_UI_STANDARD 0
#define PORT_UI_EXPANDED 1

/* Fills cfg from the defaults, rh_port.ini (or --config FILE), the environment (RH_DATA_DIR) and
 * the command line, in that order. Unknown arguments are left for the caller. */
void Port_DefaultConfig(PortConfig *cfg);
BOOL Port_ParseConfig(PortConfig *cfg, int argc, char **argv);
void Port_PrintUsage(const char *exe);
/* The settings file Port_ParseConfig read (or would have): --config FILE, else ./rh_port.ini */
const char *Port_ConfigPath(void);
#ifdef PORT_PC
/* Before Port_ParseConfig: the settings file read when there is no --config (rh_pc: the app's
 * folder, %LOCALAPPDATA%\RadiantHistoria\rh_port.ini) */
void Port_SetDefaultConfigPath(const char *path);
/* F12's screenshots in dir (rh_pc: the app's folder's screenshots), numbered after those there */
void Port_SetScreenshotDir(const char *dir);
#endif
/* Writes cfg's settings to path: lines of known keys are replaced, other lines (comments,
 * keys of other builds) kept, missing keys added at the end. */
BOOL Port_SaveConfig(const PortConfig *cfg, const char *path);
/* The settings in use (after Port_Init) */
const PortConfig *Port_GetConfig(void);
/* PC: puts settings into use while running (layout, scaling, input, audio, vsync...) */
void Port_ApplyConfig(const PortConfig *cfg);
/* PC: draws the last frame again (a menu over the paused game) */
void Port_Redraw(void);
/* PC: the largest tv scale the renderer supports (HW_TV_MAX_SCALE), set by the runtime */
void Port_SetTvScaleMax(int max);
#ifdef PORT_PC
/* PC: the widest side the renderer supports (HW_TV_SIDE_MAX), set by the runtime */
void Port_SetTvSideMax(int max);
/* The tv pixels a wide tv screen adds at each side for PortConfig.aspect (0: 4:3), from the
 * window's shape with PORT_ASPECT_AUTO */
int Port_GetTvSide(void);
#endif
/* The caller handles PORT_HOTKEY_MENU (Esc) with a menu; otherwise it quits */
void Port_SetPauseMenu(BOOL has);
/* The tv screen's render scale divided by the shown one (downsampling), 1 without */
int Port_GetTvDownsample(void);

/* Starts the backend, opens the window and mounts dataRoot. */
BOOL Port_Init(const PortConfig *cfg);
void Port_Shutdown(void);

/* 256x192 BGR555 framebuffer for a screen. */
/* The tv screen shown by the TV layout (w x h, kept by pointer), or NULL: the DS screens. */
void Port_SetTvFrame(const u16 *pixels, int w, int h);
/* With no tv screen: nothing shown (black) rather than the DS screens. */
void Port_SetTvBlank(BOOL blank);
/* The scale the tv screen should be rendered at: PortConfig.tvScale, switched by F4. */
int Port_GetTvScale(void);
/* Graphics settings that can change while the game runs. A new renderer is used from the next
 * frame. If it cannot start, Port_GetRenderer returns PORT_RENDERER_SOFTWARE again. */
void Port_SetRenderer(int renderer);
void Port_NextRenderer(void); /* the hotkey: software, OpenGL, Vulkan, Direct3D (those built) in turn */
int Port_GetRenderer(void);
/* bilinear filtering of the 3D textures: none (the DS's nearest), the world's repeating ones
 * (floors, walls, ground; the default), or every 3D texture (sprites, portraits and text drawn
 * as 3D too). The 2D engines are never filtered (the picture's scaling is --linear). */
enum { PORT_TEXFILTER_OFF = 0, PORT_TEXFILTER_WORLD = 1, PORT_TEXFILTER_ALL = 2 };
void Port_SetTextureFilter(int mode);
int Port_GetTextureFilter(void);
void Port_SetInternalScale(int scale); /* 0: from the window size, else 1 to 8 */
int Port_GetInternalScale(void);
#ifndef PORT_PC
/* The display refresh the frame whose picture is being presented began at; FALSE where the
 * frames are not timed by the refreshes */
BOOL Port_PictureTurn(u32 *turn);
#endif
u64 Port_FrameDueNs(void); /* host time (Platform_TicksNs) the frame being made is due at */
u16 *Port_GetFramebuffer(PortScreen screen);

/* End of frame: present, pace, poll input, run V-blank handlers. */
void Port_VBlank(void);

/* FALSE once the user closed the window (or --frames ran out). */
BOOL Port_IsRunning(void);
void Port_RequestQuit(void);

u64 Port_GetFrameCount(void);
Compositor *Port_GetCompositor(void);
/* Re-fits the window to the current layout (call after changing the compositor). */
void Port_ApplyLayout(void);
const PortHostInput *Port_GetHostInput(void);
const PortTouch *Port_GetTouch(void);
const char *Port_GetDataRoot(void);

/* Extra V-blank callback for port code (tools, debug overlays); the game uses OS_SetIrqFunction. */
#ifdef PORT_PC
/* Called before each present with how far (0 to 1) the present is from this frame's V-blank
 * to the next (PortConfig.frameRate: presents in between): the hardware renderer's frame in
 * between (gpu3d_interp_present) */
typedef void (*PortPresentHook)(double frac);
void Port_SetPresentHook(PortPresentHook hook);
#endif
typedef void (*PortVBlankHook)(void *user);
void Port_SetVBlankHook(PortVBlankHook hook, void *user);

#endif /* PORT_PORT_H */
